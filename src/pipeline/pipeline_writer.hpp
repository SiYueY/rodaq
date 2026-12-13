#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include <rodaq/storage/interface.hpp>

#include "../data/managed_volume.hpp"
#include "admission_gate.hpp"
#include "record_queue.hpp"
#include "recording_segment.hpp"

namespace rodaq::pipeline {

struct WriterProgress {
    bool available{false};
    std::uint64_t consumed_logical_bytes{0};
    std::uint64_t physical_bytes{0};
    bool physical_observed{false};
    std::optional<WallTime> writer_last_progress;
    std::optional<WallTime> storage_last_progress;
    // Latest valid Storage output snapshot. Never fabricated from Core counts.
    std::optional<OutputSummary> current_output;
};

struct UnsegmentedDiscard {
    std::uint64_t records{0};
    std::uint64_t bytes{0};
    std::uint32_t controls{0};
};

struct WriterStep {
    StatusCode failure{StatusCode::Ok};
    std::uint32_t consumed{0};
    std::uint32_t known_unconsumed{0};
    std::uint32_t unknown{0};
    bool control_processed{false};
    // The Segment reached a hard Writer envelope with input still queued.
    bool segment_full{false};
    // Storage accepted a legal domain boundary. Any untouched suffix remains
    // owned by this Writer as pending tail and must be consumed first after the
    // current Segment is handed off.
    bool legal_boundary{false};
    std::optional<QueueItemKind> next_kind;
};

// One mutable execution lane per Pipeline. Composition owns scheduling and
// retains this owner, its Gate and Segment through actual calls/late return.
class PipelineWriter {
public:
    static Result<std::unique_ptr<PipelineWriter>> prepare(
        storage::Handle storage, const storage::PrepareConfig& envelope,
        std::shared_ptr<data::ManagedVolume> volume, AdmissionGate& gate, InstanceId instance,
        std::uint32_t max_prepared_descriptors, plugin::Deadline deadline);
    PipelineWriter(const PipelineWriter&) = delete;
    PipelineWriter& operator=(const PipelineWriter&) = delete;

    // Prepares an immutable Descriptor in Storage without requiring an open Segment.
    Result<void> prepare_descriptor(DescriptorRef descriptor, plugin::Deadline deadline);
    Result<void> prepare_descriptor(
        std::shared_ptr<RecordingSegment> segment, DescriptorRef descriptor,
        plugin::Deadline deadline);

    // Processes one ordered control item if head is non-Record (works without a Segment).
    Result<bool> process_head_control(RecordQueue& queue);

    // Idempotent lazy open for Writer-lane work that must reach Storage before
    // the first Record (a BEGIN boundary in E05 uses the same path).
    Result<void> ensure_opened(
        std::shared_ptr<RecordingSegment> segment, plugin::Deadline deadline);
    Result<void> request_soft_cut(plugin::Deadline deadline);
    bool soft_cut_requested(std::uint64_t segment_id) const noexcept {
        return soft_cut_segment_.load(std::memory_order_acquire) == segment_id;
    }

    void install_boundary(storage::BoundaryHandle handle);
    void install_boundary_dispatch(
        std::function<Result<BoundaryControlOutcome>(const BoundaryControlItem&)> dispatch);
    bool supports_boundary() const noexcept { return boundary_.has_value(); }
    Result<storage::BoundaryEffect> apply_boundary(
        std::shared_ptr<RecordingSegment> segment, const BoundaryControlItem& command);

    bool is_active(const RecordingSegment& segment) const noexcept {
        return active_ != nullptr && active_.get() == &segment;
    }

    bool has_pending_tail() const noexcept { return pending_tail_.load(std::memory_order_acquire); }

    // Segment-local consumed-prefix cut, independent of an unconsumed suffix.
    // Zero means no native legal cut; valid legal boundaries always retain output.
    std::uint64_t legal_cut_records() const noexcept {
        return legal_cut_records_.load(std::memory_order_acquire);
    }

    // Set when queued input exceeds the remaining Segment input envelope, so a
    // rotation is required before the next Record can be consumed. Reset on a
    // successful non-boundary consumption step and at Segment open.
    bool hard_envelope_reached() const noexcept {
        return hard_envelope_.load(std::memory_order_acquire);
    }

    // Aborts the active Segment, discards its staging tree and settles the
    // coarse reservation. Must run on the Writer lane after admission closes.
    Result<void> abort_segment(
        std::shared_ptr<RecordingSegment> segment, plugin::Deadline deadline);

    // Terminates queued work without any writable Segment: pending tail and
    // queued Records become KnownUnconsumed; controls receive `reason`.
    Result<UnsegmentedDiscard> discard_unsegmented(
        RecordQueue& queue, StatusCode reason, std::size_t max_records_per_pop);
    // Settles a retained legal-boundary tail as KnownUnconsumed before an abort.
    Result<UnsegmentedDiscard> discard_pending_tail();

    Result<WriterStep> write_available(
        RecordQueue& queue, std::shared_ptr<RecordingSegment> segment, plugin::Deadline deadline,
        std::size_t max_records_override = 0);
    // Storage output facts are the only asynchronous output-failure source.
    Result<void> check_output_health(RecordingSegment& segment);
    Result<storage::SegmentSealResult> seal(
        std::shared_ptr<RecordingSegment> segment, plugin::Deadline deadline,
        storage::SealReason reason = RODAQ_SEAL_REASON_ROTATION);
    // Clears staging and settles a closed Segment which will not be published.
    // Native Seal or Abort must already have returned successfully.
    Result<void> discard_closed_staging(std::shared_ptr<RecordingSegment> segment);
    Result<void> quiesce(plugin::Deadline deadline);
    WriterProgress progress() const;
    StatusCode failure() const noexcept { return failure_.load(std::memory_order_acquire); }

private:
    PipelineWriter(
        storage::Handle storage, storage::PrepareConfig envelope,
        std::shared_ptr<data::ManagedVolume> volume, AdmissionGate& gate,
        InstanceId instance) noexcept;
    Result<void> open(std::shared_ptr<RecordingSegment> segment, plugin::Deadline deadline);
    Result<void> ensure_segment_descriptors(RecordingSegment& segment);
    Result<void> observe_usage(RecordingSegment& segment);
    void observe_physical_progress(std::uint64_t segment_id, std::uint64_t bytes);
    void fail(StatusCode failure) noexcept;
    Result<void> settle(
        RecordingSegment& segment, WriterStep& step, std::size_t count, RecordSettlementKind kind);
    Result<void> prepare_descriptor_impl(
        DescriptorRef descriptor, plugin::Deadline deadline, bool allow_after_fence);
    Result<void> record_output(RecordingSegment& segment, const storage::OutputFacts& facts);
    Result<void> sample_current_output(RecordingSegment& segment);
    Result<void> validate_instance_unit(const storage::OutputFacts& facts);
    Result<void> validate_empty_staging(const RecordingSegment& segment);
    void set_pending_tail() noexcept;

    storage::Handle storage_;
    std::optional<storage::BoundaryHandle> boundary_;
    std::function<Result<BoundaryControlOutcome>(const BoundaryControlItem&)> boundary_dispatch_;
    const storage::PrepareConfig envelope_;
    std::shared_ptr<data::ManagedVolume> volume_;
    AdmissionGate& gate_;
    const InstanceId instance_;
    std::vector<Record> batch_;
    std::vector<storage::Record> views_;
    std::shared_ptr<RecordingSegment> active_;
    std::vector<DescriptorRef> catalog_;
    std::uint32_t catalog_capacity_{0};
    std::atomic<StatusCode> failure_{StatusCode::Ok};
    // ABI unit token is nonempty and fixed for the entire Writer Instance.
    std::array<char, 32> output_unit_{};
    bool health_failed_{false};
    enum class SealPhase { NotAttempted, Attempted, Completed };
    SealPhase seal_phase_{SealPhase::NotAttempted};
    bool quiescent_{false};
    std::atomic<bool> pending_tail_{false};
    std::atomic<std::uint64_t> legal_cut_records_{0};
    std::atomic<std::uint64_t> soft_cut_segment_{0};
    std::atomic<bool> hard_envelope_{false};
    mutable std::mutex progress_mutex_;
    WriterProgress progress_;
    std::uint64_t observed_segment_{0};
    std::uint64_t observed_segment_bytes_{0};
};

}  // namespace rodaq::pipeline
