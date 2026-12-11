#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include <rodaq/data/data_service.hpp>
#include <rodaq/task/config.hpp>

#include "manifest.hpp"
#include "sealed_segment.hpp"
#include "volume_capacity.hpp"

namespace rodaq::data {

enum class ReadStep { Opening, Reading };
enum class DeleteStep { RenameToDeleting, RemoveTree, SyncParent };

struct CatalogOptions {
    std::shared_ptr<ManagedVolume> volume;
    std::shared_ptr<VolumeCapacity> capacity;
    ManifestLimits manifest;
    std::uint32_t max_data{10000};
    std::uint32_t max_read_leases{64};
    std::size_t max_read_bytes{1024 * 1024};
    std::chrono::nanoseconds read_lease_duration{std::chrono::seconds{30}};
    DurabilityProfile durability{DurabilityProfile::Normal};
    // Private deterministic fault seams, executed outside the index lock.
    std::function<int(ReadStep)> read_faults;
    std::function<int(DeleteStep)> delete_faults;
    persistence::FileFaultHook commit_faults;
};

struct CatalogSnapshot {
    StatusCode protection{StatusCode::Ok};
    std::uint32_t visible{0};
    std::uint32_t commit_inflight{0};
    std::uint32_t delete_inflight{0};
    std::uint32_t read_leases{0};
    std::uint32_t reads_inflight{0};
    std::uint32_t corrupt_data{0};
    std::uint32_t pending_deletes{0};
    std::uint64_t pending_delete_bytes{0};
    StatusCode delete_failure{StatusCode::Ok};
};

struct CatalogState;
struct StartupScanReport;

struct RetentionSelection {
    std::optional<DataId> candidate;
    std::uint64_t committed_recording_end_ns{0};
    std::uint64_t retained_physical_bytes{0};
    bool byte_target_satisfied{true};
};

// In-memory index rebuilt synchronously from final Data directories +
// manifest.json on startup. No second durable Ledger authority or quarantine.
class DataCatalog {
public:
    static Result<std::shared_ptr<DataCatalog>> create(CatalogOptions options);
    // Synchronous startup scan before Server enters Ready.
    Result<StartupScanReport> startup_scan();
    // Publishes a sealed Pipeline segment into a final Data and Catalog.
    Result<void> commit(SealedSegment sealed, bool* settled = nullptr);
    // Caller still owns a sealed handoff rejected before queue admission.
    Result<void> abort(SealedSegment& sealed);
    Result<DataPage> query(const DataQuery& query) const;
    Result<DataInfo> get(DataId id) const;
    Result<DataReadHandle> acquire(DataId id, DataFileId file);
    Result<DataTreeReadHandle> acquire_tree(DataId id);
    Result<void> block_reads(DataId id);
    void cancel_readers(std::optional<DataId> id = {}) noexcept;
    Result<void> wait_readers(DataId id, std::chrono::steady_clock::time_point deadline);
    // Rename-then-delete execution for Retention/Reset: blocks new reads, waits
    // for active leases, atomically renames <id> -> <id>.deleting, removes from
    // Catalog, and runs bounded safe physical tree deletion.
    Result<void> delete_data(DataId id, std::chrono::steady_clock::time_point deadline);
    // User single-Data deletion (PA R1 / §6.2 & §7): atomically verifies task
    // ownership, visibility, readers == 0, and no conflicting work under index
    // lock; immediately returns Conflict on active reader without waiting or
    // cancelling; does not register background retry on pre-rename failure.
    Result<void> delete_user_data(
        TaskId task, DataId id, std::chrono::steady_clock::time_point deadline);
    // Read-only data-side predicate for Task retirement.
    Result<bool> retire_eligible(TaskId task) const;
    // Snapshot of currently visible final Data IDs belonging to task.
    Result<std::vector<DataId>> reset_targets(TaskId task) const;
    // Selects the oldest eligible data violating the Task's current policy.
    Result<RetentionSelection> select_retention(
        TaskId task, const RetentionPolicy& policy,
        std::uint64_t committed_recording_floor_ns = 0) const;
    // Per-(TaskId, PipelineId) retention selection (§7).
    Result<RetentionSelection> select_retention(
        TaskId task, PipelineId pipeline, const RetentionPolicy& policy,
        std::uint64_t committed_recording_floor_ns = 0) const;
    // Rebuilds the Task retention baseline from verified final Data only.
    Result<std::uint64_t> recording_end(TaskId task) const;
    // Rebuilds the per-(TaskId, PipelineId) retention baseline from verified final Data only.
    Result<std::uint64_t> recording_end(TaskId task, PipelineId pipeline) const;
    Result<bool> retry_pending_delete(
        TaskId task, std::chrono::steady_clock::time_point now,
        std::chrono::steady_clock::time_point deadline);
    CatalogSnapshot snapshot() const;

private:
    explicit DataCatalog(std::shared_ptr<CatalogState> state) noexcept;
    std::shared_ptr<CatalogState> state_;
};

}  // namespace rodaq::data
