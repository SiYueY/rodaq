#pragma once

#include <cstdint>
#include <functional>

#include <rodaq/data/data_service.hpp>
#include <rodaq/storage/types.hpp>

#include "commit_reservation.hpp"
#include "manifest.hpp"

namespace rodaq::data {

// Immutable move-only value handoff from Pipeline to Data after Storage Seal.
// Owns the captured SegmentManifest, sealed file list, Prepare envelope, Manifest
// limits, and a move-only, not-yet-verified reservation. This breaks any reverse
// Data -> Pipeline RecordingSegment dependency.
struct SealedSegment {
    std::uint64_t work_id{0};
    std::uint64_t segment_id{0};
    TaskId task_id{};
    SegmentManifest manifest;
    storage::SegmentSealResult files;
    storage::PrepareConfig envelope{};
    ManifestLimits manifest_limits;
    CommitReservation reservation;
    // Publication observer only; never owns control or Data authority.
    std::function<void(const DataSummary&)> on_committed{};

    SealedSegment(const SealedSegment&) = delete;
    SealedSegment& operator=(const SealedSegment&) = delete;
    SealedSegment(SealedSegment&&) noexcept = default;
    SealedSegment& operator=(SealedSegment&&) = delete;
    ~SealedSegment() = default;
};

}  // namespace rodaq::data
