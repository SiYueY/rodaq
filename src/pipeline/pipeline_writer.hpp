#pragma once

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
    std::uint64_t written_logical_bytes{0};
    std::uint64_t physical_bytes{0};
    bool physical_observed{false};
    std::optional<WallTime> writer_last_progress;
    std::optional<WallTime> storage_last_progress;
};

struct WriterStep {
    StatusCode failure{StatusCode::Ok};
    std::uint32_t written{0};
    std::uint32_t known_failed{0};
    std::uint32_t unknown{0};
    bool control_processed{false};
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
    // Overload kept for direct segment-scoped tests (registers in SegmentMetadata too).
    Result<void> prepare_descriptor(
        std::shared_ptr<RecordingSegment> segment, DescriptorRef descriptor,
        plugin::Deadline deadline);

    // Processes one ordered control item if head is non-Record (works without a Segment).
    Result<bool> process_head_control(RecordQueue& queue);

    Result<WriterStep> write_available(
        RecordQueue& queue, std::shared_ptr<RecordingSegment> segment, plugin::Deadline deadline,
        std::size_t max_records_override = 0);
    Result<storage::SegmentSealResult> seal(
        std::shared_ptr<RecordingSegment> segment, plugin::Deadline deadline);
    Result<void> quiesce(plugin::Deadline deadline);
    WriterProgress progress() const;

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
        RecordingSegment& segment, WriterStep& progress, std::uint32_t prefix, bool unknown);

    storage::Handle storage_;
    const storage::PrepareConfig envelope_;
    std::shared_ptr<data::ManagedVolume> volume_;
    AdmissionGate& gate_;
    const InstanceId instance_;
    std::vector<Record> batch_;
    std::vector<storage::Record> views_;
    std::shared_ptr<RecordingSegment> active_;
    std::vector<DescriptorRef> catalog_;
    std::uint32_t catalog_capacity_{0};
    StatusCode failure_{StatusCode::Ok};
    bool seal_attempted_{false};
    bool quiescent_{false};
    mutable std::mutex progress_mutex_;
    WriterProgress progress_;
    std::uint64_t observed_segment_{0};
    std::uint64_t observed_segment_bytes_{0};
};

}  // namespace rodaq::pipeline
