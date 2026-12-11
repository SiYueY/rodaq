#include "safe_tree.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <linux/openat2.h>
#include <memory>
#include <new>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>

#include <rodaq/storage/validation.hpp>

namespace rodaq::persistence {
namespace {

std::atomic<int> g_probe_fault_errno{0};

constexpr std::uint64_t kStrictResolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_XDEV;

int sys_openat2(int dir_fd, const char* pathname, std::uint64_t flags, std::uint64_t resolve) {
    struct open_how how {};
    how.flags = flags;
    how.mode = 0;
    how.resolve = resolve;
    int fd = -1;
    do {
        fd = static_cast<int>(syscall(SYS_openat2, dir_fd, pathname, &how, sizeof(how)));
    } while (fd < 0 && errno == EINTR);
    return fd;
}

Status map_open_errno(int err) noexcept {
    if (err == ENOENT || err == ELOOP || err == EXDEV || err == ENOTDIR || err == EISDIR) {
        return Status(StatusCode::DataLoss, {});
    }
    if (err == EACCES || err == EPERM) {
        return Status(StatusCode::PermissionDenied, {});
    }
    return Status(StatusCode::Unavailable, {});
}

bool valid_limits(const SafeTreeLimits& limits) noexcept {
    return limits.max_files > 0 && limits.max_files <= 4096 && limits.max_dirs <= 4096 &&
           limits.max_tree_depth > 0 && limits.max_tree_depth <= 64 &&
           limits.max_relative_path_bytes > 0 && limits.max_relative_path_bytes <= 4096 &&
           limits.max_total_path_bytes >= limits.max_relative_path_bytes &&
           limits.max_total_path_bytes <= 16u * 1024u * 1024u;
}

std::size_t path_depth(std::string_view path) noexcept {
    if (path.empty()) {
        return 0;
    }
    std::size_t count = 1;
    for (const char ch : path) {
        if (ch == '/') {
            ++count;
        }
    }
    return count;
}

Result<std::size_t> scan_directory_recursive(
    int root_fd, int dir_fd, const std::string& prefix, std::uint32_t current_depth,
    const SafeTreeLimits& limits, bool allow_root_manifest, SafeTreeScan& out) {
    const int dup_fd = sys_openat2(dir_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC, kStrictResolve);
    if (dup_fd < 0) {
        return map_open_errno(errno);
    }
    const auto close_dir = [](DIR* ptr) noexcept { (void)closedir(ptr); };
    std::unique_ptr<DIR, decltype(close_dir)> entries(fdopendir(dup_fd), close_dir);
    if (!entries) {
        close(dup_fd);
        return Status(StatusCode::Unavailable, {});
    }

    std::size_t regular_descendants = 0;
    std::vector<std::string> child_names;
    errno = 0;
    while (const auto* item = readdir(entries.get())) {
        const std::string_view name(item->d_name);
        if (name == "." || name == "..") {
            continue;
        }
        const std::size_t total_budget =
            static_cast<std::size_t>(limits.max_files) + limits.max_dirs + 2;
        if (child_names.size() >= total_budget) {
            return Status(StatusCode::DataLoss, "Directory entry count exceeds safe tree budget");
        }
        child_names.emplace_back(name);
        errno = 0;
    }
    if (errno != 0) {
        return Status(StatusCode::Unavailable, {});
    }
    entries.reset();

    std::sort(child_names.begin(), child_names.end());

    for (const auto& name : child_names) {
        const std::string rel_path = prefix.empty() ? name : (prefix + "/" + name);
        if (prefix.empty() && name == "manifest.json") {
            if (!allow_root_manifest) {
                return Status(StatusCode::DataLoss, "Unexpected root manifest.json");
            }
            struct stat st {};
            auto fd = open_beneath_regular(root_fd, "manifest.json", 1, &st);
            if (!fd.ok()) {
                return fd.status();
            }
            out.root_manifest = st;
            continue;
        }
        if (rel_path.size() > limits.max_relative_path_bytes ||
            !storage::abi::valid_relative_path(rel_path, limits.max_tree_depth)) {
            return Status(StatusCode::DataLoss, "Invalid or oversized relative path");
        }
        // Reject root-level manifest.json prefix (e.g. manifest.json/child).
        if (rel_path.size() > 13 && rel_path.compare(0, 14, "manifest.json/") == 0) {
            return Status(StatusCode::DataLoss, "Reserved manifest.json prefix");
        }

        struct stat linfo {};
        if (fstatat(dir_fd, name.c_str(), &linfo, AT_SYMLINK_NOFOLLOW) != 0) {
            return map_open_errno(errno);
        }
        if (S_ISLNK(linfo.st_mode)) {
            return Status(StatusCode::DataLoss, "Symlink rejected in safe tree");
        }
        if (S_ISDIR(linfo.st_mode)) {
            if (current_depth + 1 > limits.max_tree_depth) {
                return Status(StatusCode::DataLoss, "Directory depth exceeds max_tree_depth");
            }
            if (out.dirs_deepest_first.size() >= limits.max_dirs) {
                return Status(StatusCode::DataLoss, "Directory count exceeds max_dirs");
            }
            if (rel_path.size() > limits.max_total_path_bytes - out.total_path_bytes) {
                return Status(StatusCode::DataLoss, "Total path bytes exceed limit");
            }
            out.total_path_bytes += rel_path.size();
            struct stat child_dir_stat {};
            auto child_fd =
                open_beneath_dir(root_fd, rel_path, limits.max_tree_depth, &child_dir_stat);
            if (!child_fd.ok()) {
                return child_fd.status();
            }
            if (child_dir_stat.st_dev != linfo.st_dev || child_dir_stat.st_ino != linfo.st_ino) {
                return Status(StatusCode::DataLoss, "Directory identity changed during scan");
            }
            out.dirs_deepest_first.push_back(SafeTreeDir{rel_path, child_dir_stat});
            auto sub = scan_directory_recursive(
                root_fd, child_fd.value().get(), rel_path, current_depth + 1, limits, false, out);
            if (!sub.ok()) {
                return sub.status();
            }
            if (sub.value() == 0) {
                return Status(StatusCode::DataLoss, "Empty directory rejected in final tree");
            }
            regular_descendants += sub.value();
            continue;
        }
        if (S_ISREG(linfo.st_mode)) {
            if (out.files.size() >= limits.max_files) {
                return Status(StatusCode::DataLoss, "File count exceeds max_files");
            }
            if (rel_path.size() > limits.max_total_path_bytes - out.total_path_bytes) {
                return Status(StatusCode::DataLoss, "Total path bytes exceed limit");
            }
            out.total_path_bytes += rel_path.size();
            struct stat file_stat {};
            auto file_fd =
                open_beneath_regular(root_fd, rel_path, limits.max_tree_depth, &file_stat);
            if (!file_fd.ok()) {
                return file_fd.status();
            }
            if (file_stat.st_dev != linfo.st_dev || file_stat.st_ino != linfo.st_ino ||
                file_stat.st_size < 0) {
                return Status(StatusCode::DataLoss, "File identity mismatch during scan");
            }
            const auto sz = static_cast<std::uint64_t>(file_stat.st_size);
            if (sz > std::numeric_limits<std::uint64_t>::max() - out.total_file_bytes) {
                return Status(StatusCode::DataLoss, "Total file bytes overflow");
            }
            out.total_file_bytes += sz;
            out.files.push_back(SafeTreeFile{rel_path, file_stat});
            ++regular_descendants;
            continue;
        }
        // Reject FIFO, socket, block/char device, or any non-regular/non-dir entry.
        return Status(StatusCode::DataLoss, "Special file type rejected in safe tree");
    }
    return regular_descendants;
}

Result<void> remove_recursive(
    int parent_fd, const char* name, std::uint32_t depth_left, std::uint32_t& remaining) {
    if (remaining == 0) {
        return Status(StatusCode::ResourceExhausted, "Delete entry budget exceeded");
    }
    --remaining;
    struct stat info {};
    if (fstatat(parent_fd, name, &info, AT_SYMLINK_NOFOLLOW) != 0) {
        return errno == ENOENT ? Result<void>{} : Result<void>(map_open_errno(errno));
    }
    if (!S_ISDIR(info.st_mode)) {
        // Unlink regular files, symlinks, FIFOs directly in the pinned parent without opening them.
        if (unlinkat(parent_fd, name, 0) != 0 && errno != ENOENT) {
            return map_open_errno(errno);
        }
        return {};
    }
    if (depth_left == 0) {
        return Status(StatusCode::DataLoss, "Delete tree depth exceeded");
    }
    // Strictly enforce RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_XDEV so bind mounts
    // (including same-filesystem bind mounts) are NEVER descended into or deleted!
    const int child_raw =
        sys_openat2(parent_fd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC, kStrictResolve);
    if (child_raw < 0) {
        return errno == ENOENT ? Result<void>{} : Result<void>(map_open_errno(errno));
    }
    FileDescriptor child_fd(child_raw);
    struct stat opened_stat {};
    if (fstat(child_fd.get(), &opened_stat) != 0 || !S_ISDIR(opened_stat.st_mode) ||
        opened_stat.st_dev != info.st_dev || opened_stat.st_ino != info.st_ino) {
        return Status(StatusCode::DataLoss, "Directory identity changed during safe delete");
    }
    const auto close_dir = [](DIR* ptr) noexcept { (void)closedir(ptr); };
    std::unique_ptr<DIR, decltype(close_dir)> entries(fdopendir(child_fd.get()), close_dir);
    if (!entries) {
        return Status(StatusCode::Unavailable, {});
    }
    (void)child_fd.release();
    const int dir_fd = dirfd(entries.get());
    std::vector<std::string> children;
    errno = 0;
    while (const auto* item = readdir(entries.get())) {
        const std::string_view child(item->d_name);
        if (child == "." || child == "..") {
            continue;
        }
        children.emplace_back(child);
        if (children.size() > remaining) {
            return Status(StatusCode::ResourceExhausted, "Delete directory entries exceeded");
        }
        errno = 0;
    }
    if (errno != 0) {
        return Status(StatusCode::Unavailable, {});
    }
    for (const auto& child : children) {
        auto removed = remove_recursive(dir_fd, child.c_str(), depth_left - 1, remaining);
        if (!removed.ok()) {
            return removed.status();
        }
    }
    entries.reset();
    // Re-verify target identity before removing directory.
    struct stat before_rmdir {};
    if (fstatat(parent_fd, name, &before_rmdir, AT_SYMLINK_NOFOLLOW) != 0) {
        return errno == ENOENT ? Result<void>{} : Result<void>(map_open_errno(errno));
    }
    if (!S_ISDIR(before_rmdir.st_mode) || before_rmdir.st_dev != info.st_dev ||
        before_rmdir.st_ino != info.st_ino) {
        return Status(StatusCode::DataLoss, "Directory swapped before rmdir");
    }
    if (unlinkat(parent_fd, name, AT_REMOVEDIR) != 0 && errno != ENOENT) {
        return map_open_errno(errno);
    }
    return {};
}

}  // namespace

void set_openat2_probe_fault_for_test(int forced_errno) noexcept {
    g_probe_fault_errno.store(forced_errno, std::memory_order_release);
}

Result<void> probe_openat2_support(int dir_fd) {
    if (dir_fd < 0) {
        return Status(
            StatusCode::InvalidArgument, "Invalid directory descriptor for openat2 probe");
    }
    const int forced = g_probe_fault_errno.load(std::memory_order_acquire);
    if (forced != 0) {
        return Status(
            StatusCode::Unavailable,
            "Linux openat2(RESOLVE_BENEATH|NO_SYMLINKS|NO_XDEV) unavailable (probed fault)");
    }
    const int fd = sys_openat2(dir_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC, kStrictResolve);
    if (fd < 0) {
        return Status(
            StatusCode::Unavailable,
            "Linux openat2(RESOLVE_BENEATH|NO_SYMLINKS|NO_XDEV) is required and unsupported");
    }
    close(fd);
    return {};
}

Result<FileDescriptor> open_beneath_regular(
    int root_fd, std::string_view relative_path, std::uint32_t max_depth, struct stat* out_stat) {
    if (root_fd < 0 || relative_path.empty() || relative_path.size() > 4096) {
        return Status(StatusCode::InvalidArgument, {});
    }
    if (relative_path != "manifest.json" &&
        !storage::abi::valid_relative_path(relative_path, max_depth)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    try {
        const std::string path(relative_path);
        const int fd =
            sys_openat2(root_fd, path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC, kStrictResolve);
        if (fd < 0) {
            return map_open_errno(errno);
        }
        FileDescriptor owned(fd);
        struct stat st {};
        if (fstat(owned.get(), &st) != 0) {
            return Status(StatusCode::Unavailable, {});
        }
        if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size < 0) {
            return Status(StatusCode::DataLoss, "Target is not an unshared regular file");
        }
        if (out_stat != nullptr) {
            *out_stat = st;
        }
        return owned;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<FileDescriptor> open_beneath_dir(
    int root_fd, std::string_view relative_path, std::uint32_t max_depth, struct stat* out_stat) {
    if (root_fd < 0 || relative_path.empty() || relative_path.size() > 4096) {
        return Status(StatusCode::InvalidArgument, {});
    }
    if (relative_path != "." && !storage::abi::valid_relative_path(relative_path, max_depth)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    try {
        const std::string path(relative_path);
        const int fd =
            sys_openat2(root_fd, path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC, kStrictResolve);
        if (fd < 0) {
            return map_open_errno(errno);
        }
        FileDescriptor owned(fd);
        struct stat st {};
        if (fstat(owned.get(), &st) != 0) {
            return Status(StatusCode::Unavailable, {});
        }
        if (!S_ISDIR(st.st_mode)) {
            return Status(StatusCode::DataLoss, "Target is not a directory");
        }
        if (out_stat != nullptr) {
            *out_stat = st;
        }
        return owned;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<SafeTreeScan> scan_safe_tree(
    int root_fd, const SafeTreeLimits& limits, bool allow_root_manifest) {
    if (root_fd < 0 || !valid_limits(limits)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    try {
        SafeTreeScan scan;
        auto count =
            scan_directory_recursive(root_fd, root_fd, "", 0, limits, allow_root_manifest, scan);
        if (!count.ok()) {
            return count.status();
        }
        std::sort(scan.files.begin(), scan.files.end(), [](const auto& a, const auto& b) {
            return a.relative_path < b.relative_path;
        });
        std::sort(
            scan.dirs_deepest_first.begin(), scan.dirs_deepest_first.end(),
            [](const auto& a, const auto& b) {
                const auto da = path_depth(a.relative_path);
                const auto db = path_depth(b.relative_path);
                if (da != db) {
                    return da > db;
                }
                return a.relative_path > b.relative_path;
            });
        return scan;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<void> remove_safe_tree_bounded(
    int parent_fd, const char* name, const SafeTreeLimits& limits) {
    if (parent_fd < 0 || name == nullptr || name[0] == '\0' || !valid_limits(limits)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    try {
        // Total entry cap: target root + max_files + max_dirs + manifest + transient staging slack.
        std::uint32_t remaining = limits.max_files + limits.max_dirs + 8;
        return remove_recursive(parent_fd, name, limits.max_tree_depth + 1, remaining);
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

}  // namespace rodaq::persistence
