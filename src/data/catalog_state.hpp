#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <vector>

#include "../persistence/file_descriptor.hpp"
#include "../persistence/safe_tree.hpp"
#include "data_catalog.hpp"
#include "segment_committer.hpp"

namespace rodaq::data {

struct CatalogFile {
    std::string path;
    struct stat identity {};
};

struct CatalogEntry {
    DataInfo info;
    std::string config_version;
    std::vector<CatalogFile> files;
    struct stat directory {};
    struct stat manifest {};
    std::optional<DataCharge> charge;
    bool read_blocked{false};
    std::uint32_t readers{0};
};

struct CommitFrame {
    explicit CommitFrame(SealedSegment value) : sealed(std::move(value)) {}

    SealedSegment sealed;
    std::unique_ptr<SealedFiles> files;
    std::unique_ptr<SegmentCommitter> committer;
};

enum class CatalogWork { None, Commit, Delete };

struct CatalogSlot {
    std::uint64_t segment_id{0};
    std::uint64_t work_id{0};
    std::shared_ptr<CatalogEntry> entry;
    std::shared_ptr<CommitFrame> frame;
    CatalogWork work{CatalogWork::None};
    bool visible{false};
    bool deleting_pending{false};
    bool physical_delete_complete{false};
    StatusCode failure{StatusCode::Ok};
    StatusCode delete_failure{StatusCode::Ok};
    std::uint32_t delete_attempts{0};
    std::chrono::steady_clock::time_point delete_retry_after{};
};

struct DataLeaseBacking;

struct ReadSlot {
    bool busy{false};
    std::uint64_t generation{0};
    std::weak_ptr<DataLeaseBacking> lease;
};

struct CatalogState {
    CatalogOptions options;
    mutable std::mutex index;
    // Acquired only before index during reader cancellation so pre-allocated
    // scratch slots keep cancel_readers() strictly non-allocating / noexcept.
    std::mutex cancel_mutex;
    std::condition_variable reader_changed;
    std::vector<CatalogSlot> slots;
    std::vector<ReadSlot> readers;
    std::vector<std::shared_ptr<DataLeaseBacking>> cancel_scratch;
    bool accepting_reads{true};
    bool scanning{false};
    std::uint32_t read_leases{0};
    std::uint32_t startup_corrupt_count{0};
    std::atomic<std::uint32_t> active_reads{0};
    std::atomic<std::uint32_t> open_read_files{0};
    StatusCode startup_health{StatusCode::Ok};

    std::size_t find(std::uint64_t id) const noexcept;
    void corrupt(std::uint64_t id) noexcept;
};

// Shared Data-level ReadLease held by a standalone DataReadHandle or shared
// between a DataTreeReadHandle and all child DataReadHandles opened from it.
struct DataLeaseBacking {
    std::shared_ptr<CatalogState> owner;
    std::shared_ptr<CatalogEntry> entry;
    std::size_t slot{0};
    std::uint64_t generation{0};
    bool registered{false};
    std::chrono::steady_clock::time_point deadline;
    std::atomic<bool> cancelled{false};
    std::atomic<std::uint32_t> open_files{0};
    ~DataLeaseBacking() noexcept;
};

struct ReadBacking {
    std::shared_ptr<DataLeaseBacking> lease;
    std::optional<persistence::FileDescriptor> file;
    struct stat identity {};
    std::uint64_t length{0};
    bool file_credit{false};
    std::atomic<bool> cancelled{false};
    std::atomic<bool> active{false};
    ~ReadBacking() noexcept;
};

struct TreeReadBacking {
    std::shared_ptr<DataLeaseBacking> lease;
    std::optional<persistence::FileDescriptor> root_dir;
    std::vector<DataFileInfo> files;
    ~TreeReadBacking() noexcept;
};

inline persistence::SafeTreeLimits safe_tree_limits_from(const ManifestLimits& limits) noexcept {
    return persistence::SafeTreeLimits{
        limits.max_files, limits.max_dirs, limits.max_tree_depth, limits.max_relative_path_bytes,
        limits.max_total_path_bytes};
}

bool same_regular_file(const struct stat& expected, const struct stat& actual) noexcept;
bool same_segment_directory(const struct stat& expected, const struct stat& actual) noexcept;
Result<persistence::FileDescriptor> open_final_directory(
    const std::shared_ptr<ManagedVolume>& volume, std::uint64_t segment);
Result<std::shared_ptr<CatalogEntry>> verify_final_data(
    const CatalogOptions& options, std::uint64_t segment_id);

}  // namespace rodaq::data
