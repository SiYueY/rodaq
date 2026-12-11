#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <vector>

#include <rodaq/result.hpp>

#include "file_descriptor.hpp"

namespace rodaq::persistence {

struct SafeTreeLimits {
    std::uint32_t max_files{256};
    std::uint32_t max_dirs{256};
    std::uint32_t max_tree_depth{8};
    std::uint32_t max_relative_path_bytes{1024};
    std::uint32_t max_total_path_bytes{128 * 1024};
};

struct SafeTreeFile {
    std::string relative_path;
    struct stat identity {};
};

struct SafeTreeDir {
    std::string relative_path;
    struct stat identity {};
};

struct SafeTreeScan {
    // Bytewise-sorted regular files (excluding root manifest.json).
    std::vector<SafeTreeFile> files;
    // Subdirectories sorted deepest-first (for bottom-up fsync).
    std::vector<SafeTreeDir> dirs_deepest_first;
    std::optional<struct stat> root_manifest;
    std::optional<SafeTreeFile> core_temporary;
    std::uint64_t total_file_bytes{0};
    std::uint64_t total_path_bytes{0};
};

// Strict startup probe verifying Linux openat2(RESOLVE_BENEATH|NO_SYMLINKS|NO_XDEV).
// Fails closed with StatusCode::Unavailable; never falls back to openat().
Result<void> probe_openat2_support(int dir_fd);

// Deterministic test-only seam to simulate ENOSYS/EPERM on openat2 startup probe.
void set_openat2_probe_fault_for_test(int forced_errno) noexcept;

// Opens a regular file strictly beneath root_fd using openat2 with
// RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_XDEV | O_NONBLOCK | O_CLOEXEC.
// Verifies S_ISREG and st_nlink == 1.
Result<FileDescriptor> open_beneath_regular(
    int root_fd, std::string_view relative_path, std::uint32_t max_depth,
    struct stat* out_stat = nullptr);

// Opens a directory strictly beneath root_fd using openat2 with
// RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_XDEV | O_DIRECTORY | O_CLOEXEC.
// When relative_path == ".", opens root_fd itself safely.
Result<FileDescriptor> open_beneath_dir(
    int root_fd, std::string_view relative_path, std::uint32_t max_depth,
    struct stat* out_stat = nullptr);

// Bounded recursive reverse-completeness scan beneath root_fd using openat2.
// Rejects symlinks, hardlinks (st_nlink != 1), FIFOs, devices, sockets, bind mounts,
// empty subdirectories, invalid relative paths, and any budget overrun.
Result<SafeTreeScan> scan_safe_tree(
    int root_fd, const SafeTreeLimits& limits, bool allow_root_manifest);

enum class CleanupTreeKind { Staging, Deleting };

// Bounded safe deletion of directory `name` under `parent_fd` using openat2
// (RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_XDEV). Never follows
// external symlinks or bind mounts; fails closed if bounds are exceeded.
Result<void> remove_safe_tree_bounded(
    int parent_fd, const char* name, const SafeTreeLimits& limits, CleanupTreeKind kind,
    std::size_t manifest_byte_limit, const struct stat* expected_root = nullptr);

}  // namespace rodaq::persistence
