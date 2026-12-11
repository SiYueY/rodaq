#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include <rodaq/data/data_service.hpp>

#include "commit_reservation.hpp"
#include "manifest.hpp"

namespace rodaq::data {

// One Commit-lane frame owns Volume capacity and sealed staging files.
// Validates sealed files, writes manifest.json, optionally runs power-loss
// fsync hardening, and performs same-parent atomic no-replace publication
// (<id>.tmp -> <id>).
class SegmentCommitter {
public:
    static Result<std::unique_ptr<SegmentCommitter>> create(
        std::unique_ptr<SealedFiles>& files, const SegmentManifest& manifest,
        const ManifestLimits& limits, CommitReservation& reservation,
        DurabilityProfile durability = DurabilityProfile::Normal);
    SegmentCommitter(const SegmentCommitter&) = delete;
    SegmentCommitter& operator=(const SegmentCommitter&) = delete;

    Result<void> commit();
    Result<DataCharge> take_committed_charge();
    // For a failed post-rename operation, only after independent final-tree
    // verification has proved physical existence. Does not assert durability.
    Result<DataCharge> take_verified_published_charge();
    Result<void> abort_after_cleanup();
    std::uint64_t storage_bytes() const noexcept { return files_->storage_bytes(); }
    std::uint64_t manifest_bytes() const noexcept { return encoded_manifest_.size(); }
    bool committed() const noexcept { return committed_; }
    bool rename_published() const noexcept { return files_ && files_->rename_published(); }

private:
    SegmentCommitter(
        std::unique_ptr<SealedFiles> files, std::string encoded, CommitReservation reservation,
        DurabilityProfile durability) noexcept;
    std::unique_ptr<SealedFiles> files_;
    std::string encoded_manifest_;
    CommitReservation reservation_;
    DurabilityProfile durability_{DurabilityProfile::Normal};
    bool attempted_{false};
    bool committed_{false};
};

}  // namespace rodaq::data
