#include "safe_tree.hpp"

#include "atomic_file.hpp"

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
    const SafeTreeLimits& limits, bool allow_root_manifest, SafeTreeScan& out,
    bool allow_empty_dirs = false, bool allow_core_temporary = false,
    std::size_t manifest_byte_limit = 0) {
    struct stat before {};
    if (fstat(dir_fd, &before) != 0) {
        return Status(StatusCode::Unavailable, {});
    }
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
            if (manifest_byte_limit != 0 &&
                static_cast<std::uint64_t>(st.st_size) > manifest_byte_limit) {
                return Status(StatusCode::DataLoss, "Manifest exceeds cleanup budget");
            }
            out.root_manifest = st;
            continue;
        }
        if (prefix.empty() && allow_core_temporary && is_temporary_file_name(name)) {
            if (out.core_temporary) {
                return Status(StatusCode::DataLoss, "Multiple Core temporary files");
            }
            struct stat st {};
            auto fd = open_beneath_regular(root_fd, name, 1, &st);
            if (!fd.ok()) {
                return fd.status();
            }
            if (static_cast<std::uint64_t>(st.st_size) > manifest_byte_limit) {
                return Status(StatusCode::DataLoss, "Core temporary exceeds Manifest budget");
            }
            out.core_temporary = SafeTreeFile{name, st};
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
                root_fd, child_fd.value().get(), rel_path, current_depth + 1, limits, false, out,
                allow_empty_dirs, false, manifest_byte_limit);
            if (!sub.ok()) {
                return sub.status();
            }
            if (!allow_empty_dirs && sub.value() == 0) {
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
    struct stat after {};
    if (fstat(dir_fd, &after) != 0 || before.st_dev != after.st_dev ||
        before.st_ino != after.st_ino || before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
        before.st_mtim.tv_nsec != after.st_mtim.tv_nsec ||
        before.st_ctim.tv_sec != after.st_ctim.tv_sec ||
        before.st_ctim.tv_nsec != after.st_ctim.tv_nsec) {
        return Status(StatusCode::DataLoss, "Directory changed during enumeration");
    }
    return regular_descendants;
}

bool same_identity(const struct stat& expected, const struct stat& actual) noexcept {
    return expected.st_dev == actual.st_dev && expected.st_ino == actual.st_ino &&
           (expected.st_mode & S_IFMT) == (actual.st_mode & S_IFMT);
}

bool same_leaf(const struct stat& expected, const struct stat& actual) noexcept {
    return same_identity(expected, actual) && S_ISREG(actual.st_mode) && actual.st_nlink == 1 &&
           expected.st_size == actual.st_size && expected.st_mtim.tv_sec == actual.st_mtim.tv_sec &&
           expected.st_mtim.tv_nsec == actual.st_mtim.tv_nsec &&
           expected.st_ctim.tv_sec == actual.st_ctim.tv_sec &&
           expected.st_ctim.tv_nsec == actual.st_ctim.tv_nsec;
}

Result<void> check_named_root(int parent_fd, const char* name, const struct stat& expected) {
    struct stat actual {};
    auto opened = open_beneath_dir(parent_fd, name, 1, &actual);
    if (!opened.ok()) {
        return opened.status();
    }
    if (!same_identity(expected, actual)) {
        return Status(StatusCode::DataLoss, "Cleanup root identity changed");
    }
    return {};
}

Result<void> remove_checked_entry(
    int parent_fd, const char* root_name, int root_fd, const struct stat& root_identity,
    const SafeTreeScan& scan, std::string_view path, const struct stat& expected,
    const SafeTreeLimits& limits, bool directory) {
    auto checked = check_named_root(parent_fd, root_name, root_identity);
    if (!checked.ok()) {
        return checked.status();
    }

    const auto slash = path.rfind('/');
    const auto parent_path =
        slash == std::string_view::npos ? std::string_view(".") : path.substr(0, slash);
    const std::string name(path.substr(slash == std::string_view::npos ? 0 : slash + 1));
    struct stat parent_identity {};
    auto parent = open_beneath_dir(root_fd, parent_path, limits.max_tree_depth, &parent_identity);
    if (!parent.ok()) {
        return parent.status();
    }
    if (parent_path == ".") {
        if (!same_identity(root_identity, parent_identity)) {
            return Status(StatusCode::DataLoss, "Cleanup parent identity changed");
        }
    } else {
        const auto found = std::find_if(
            scan.dirs_deepest_first.begin(), scan.dirs_deepest_first.end(),
            [&](const auto& item) { return item.relative_path == parent_path; });
        if (found == scan.dirs_deepest_first.end() ||
            !same_identity(found->identity, parent_identity)) {
            return Status(StatusCode::DataLoss, "Cleanup parent identity changed");
        }
    }

    struct stat actual {};
    auto target = directory ? open_beneath_dir(parent.value().get(), name, 1, &actual)
                            : open_beneath_regular(parent.value().get(), name, 1, &actual);
    if (!target.ok()) {
        return target.status();
    }
    if (directory ? !same_identity(expected, actual) : !same_leaf(expected, actual)) {
        return Status(StatusCode::DataLoss, "Cleanup target identity changed");
    }
    struct stat named {};
    if (fstatat(parent.value().get(), name.c_str(), &named, AT_SYMLINK_NOFOLLOW) != 0 ||
        (directory ? !same_identity(actual, named) : !same_leaf(actual, named))) {
        return Status(StatusCode::DataLoss, "Cleanup target changed before removal");
    }
    if (unlinkat(parent.value().get(), name.c_str(), directory ? AT_REMOVEDIR : 0) != 0) {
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
    int parent_fd, const char* name, const SafeTreeLimits& limits, CleanupTreeKind kind,
    std::size_t manifest_byte_limit, const struct stat* expected_root) {
    if (parent_fd < 0 || name == nullptr || !storage::abi::valid_relative_path(name, 1) ||
        !valid_limits(limits) || manifest_byte_limit == 0) {
        return Status(StatusCode::InvalidArgument, {});
    }
    try {
        struct stat named {};
        if (fstatat(parent_fd, name, &named, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT && !expected_root) {
                return {};
            }
            return map_open_errno(errno);
        }
        struct stat root_identity {};
        auto root = open_beneath_dir(parent_fd, name, 1, &root_identity);
        if (!root.ok()) {
            return root.status();
        }
        if (!same_identity(named, root_identity) ||
            (expected_root && !same_identity(*expected_root, root_identity))) {
            return Status(StatusCode::DataLoss, "Cleanup root identity mismatch");
        }

        // Prove the complete bounded tree before the first mutation. Incomplete
        // staging and interrupted deletion may contain empty directories.
        SafeTreeScan scan;
        auto count = scan_directory_recursive(
            root.value().get(), root.value().get(), "", 0, limits, true, scan, true,
            kind == CleanupTreeKind::Staging, manifest_byte_limit);
        if (!count.ok()) {
            return count.status();
        }
        if (scan.root_manifest && scan.core_temporary) {
            return Status(StatusCode::DataLoss, "Manifest and Core temporary coexist");
        }
        std::sort(
            scan.dirs_deepest_first.begin(), scan.dirs_deepest_first.end(),
            [](const auto& a, const auto& b) {
                return path_depth(a.relative_path) > path_depth(b.relative_path);
            });
        const auto remove = [&](std::string_view path, const struct stat& identity,
                                bool directory) {
            return remove_checked_entry(
                parent_fd, name, root.value().get(), root_identity, scan, path, identity, limits,
                directory);
        };
        for (const auto& file : scan.files) {
            auto removed = remove(file.relative_path, file.identity, false);
            if (!removed.ok()) {
                return removed.status();
            }
        }
        if (scan.core_temporary) {
            auto removed =
                remove(scan.core_temporary->relative_path, scan.core_temporary->identity, false);
            if (!removed.ok()) {
                return removed.status();
            }
        }
        if (scan.root_manifest) {
            auto removed = remove("manifest.json", *scan.root_manifest, false);
            if (!removed.ok()) {
                return removed.status();
            }
        }
        for (const auto& dir : scan.dirs_deepest_first) {
            auto removed = remove(dir.relative_path, dir.identity, true);
            if (!removed.ok()) {
                return removed.status();
            }
        }
        auto checked = check_named_root(parent_fd, name, root_identity);
        if (!checked.ok()) {
            return checked.status();
        }
        if (unlinkat(parent_fd, name, AT_REMOVEDIR) != 0) {
            return map_open_errno(errno);
        }
        return {};
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

}  // namespace rodaq::persistence
