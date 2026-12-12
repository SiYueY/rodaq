#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include <rodaq/storage/types.hpp>

#include "../data/commit_reservation.hpp"
#include "../data/volume_capacity.hpp"
#include "instance_id.hpp"
#include "segment_metadata.hpp"

namespace rodaq::pipeline {

struct SegmentCapacitySnapshot {
    std::uint64_t segment_id{0};
    std::uint64_t reserved_bytes{0};
    std::uint64_t actual_bytes{0};
    std::uint64_t input_bytes{0};
    std::uint64_t records{0};
    bool writable{false};
    bool sealed{false};
    StatusCode admission_failure{StatusCode::Ok};
};

// Owns one Segment's coarse VolumeReservation + SegmentMetadata. The Writer
// acquires this owner lazily, before Storage sees a physical staging tree.
class RecordingSegment : public std::enable_shared_from_this<RecordingSegment> {
public:
    static Result<std::shared_ptr<RecordingSegment>> prepare(
        data::ManifestIdentity identity, std::vector<StreamId> streams,
        const storage::PrepareConfig& envelope, data::ManifestLimits manifest_limits,
        data::VolumeCapacity& volume, std::uint64_t reservation_bytes,
        std::uint64_t now_monotonic_ns);

    // Writer-side hard-limit accounting for an already attributed input.
    Result<void> attribute_input(std::uint64_t logical_bytes);
    Result<void> observe_usage(const storage::SegmentUsage& usage);
    void protect_reservation() noexcept;
    // Distinct from filesystem reservation protection: only a native Open
    // attempt can make this Segment own Storage output facts.
    void mark_native_open_attempted() noexcept {
        native_open_attempted_.store(true, std::memory_order_release);
    }

    bool effects_possible() const noexcept {
        return native_open_attempted_.load(std::memory_order_acquire);
    }
    void invalidate_usage();
    void close_admission();
    Result<data::CommitReservation> handoff_sealed(std::uint64_t storage_bytes);
    Result<void> settle_aborted_after_cleanup();
    SegmentCapacitySnapshot capacity_snapshot() const;

    SegmentMetadata metadata;
    const TaskId task_id;
    const PipelineId pipeline_id;
    const InstanceId instance_id;
    const data::VolumeId volume_id;

private:
    RecordingSegment(
        SegmentMetadata facts, storage::PrepareConfig envelope, std::uint64_t manifest_reserve,
        data::VolumeReservation reservation, std::uint64_t reserved_bytes, InstanceId instance,
        data::VolumeId volume, TaskId task, PipelineId pipeline) noexcept;

    mutable std::mutex mutex_;
    std::atomic<bool> native_open_attempted_{false};
    const storage::PrepareConfig envelope_;
    const std::uint64_t manifest_reserve_{0};
    std::optional<data::VolumeReservation> reservation_;
    SegmentCapacitySnapshot capacity_;
};

}  // namespace rodaq::pipeline
