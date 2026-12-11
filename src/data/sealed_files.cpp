#include "sealed_files.hpp"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <new>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>

#include <rodaq/storage/validation.hpp>

#include "../persistence/file_descriptor.hpp"
#include "../persistence/safe_tree.hpp"

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif

namespace rodaq::data {
namespace {

using persistence::FileDescriptor;

bool same_file(const struct stat& before, const struct stat& after) noexcept {
    return S_ISREG(after.st_mode) && after.st_nlink == 1 && before.st_dev == after.st_dev &&
           before.st_ino == after.st_ino && before.st_size == after.st_size &&
           before.st_mtim.tv_sec == after.st_mtim.tv_sec &&
           before.st_mtim.tv_nsec == after.st_mtim.tv_nsec &&
           before.st_ctim.tv_sec == after.st_ctim.tv_sec &&
           before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
}

bool same_dir(const struct stat& before, const struct stat& after) noexcept {
    return S_ISDIR(after.st_mode) && before.st_dev == after.st_dev && before.st_ino == after.st_ino;
}

Result<void> synchronize(
    int fd, persistence::FileStep step, const persistence::FileFaultHook& faults) {
    if (faults) {
        try {
            if (faults(step) != 0) {
                return Status(StatusCode::Unavailable, {});
            }
        } catch (...) {
            return Status(StatusCode::Internal, {});
        }
    }
    int result = 0;
    do {
        result = fsync(fd);
    } while (result != 0 && errno == EINTR);
    return result == 0 ? Result<void>{} : Result<void>{Status(StatusCode::Unavailable, {})};
}

struct OpenedEntry {
    FileDescriptor descriptor;
    struct stat identity {};

    OpenedEntry(FileDescriptor fd, struct stat attributes) noexcept
    : descriptor(std::move(fd)), identity(attributes) {}
};

struct OpenedDir {
    std::string relative_path;
    FileDescriptor descriptor;
    struct stat identity {};

    OpenedDir(std::string path, FileDescriptor fd, struct stat attributes) noexcept
    : relative_path(std::move(path)), descriptor(std::move(fd)), identity(attributes) {}
};

}  // namespace

struct SealedFiles::State {
    std::shared_ptr<ManagedVolume> volume;
    std::filesystem::path staging;
    FileDescriptor directory;
    FileDescriptor parent;
    std::filesystem::path current_directory;
    std::string staging_name;
    std::string final_name;
    std::uint64_t segment_id{0};
    persistence::SafeTreeLimits tree_limits;
    bool publication_attempted{false};
    bool rename_published{false};
    struct stat directory_identity {};
    std::vector<FileEvidence> evidence;
    std::vector<OpenedEntry> files;
    std::vector<OpenedDir> dirs_deepest_first;
    std::unique_ptr<OpenedEntry> manifest;
    persistence::FileFaultHook faults;
    std::uint64_t storage_bytes{0};
    std::uint64_t manifest_bytes{0};
    std::uint64_t manifest_limit{0};
    bool manifest_attempted{false};
    bool synced{false};

    State(
        std::shared_ptr<ManagedVolume> owner, std::filesystem::path path, FileDescriptor fd,
        FileDescriptor parent_fd)
    : volume(std::move(owner)),
      staging(std::move(path)),
      directory(std::move(fd)),
      parent(std::move(parent_fd)) {}
};

SealedFiles::SealedFiles(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {}

SealedFiles::~SealedFiles() noexcept = default;

Result<std::unique_ptr<SealedFiles>> SealedFiles::open(
    std::shared_ptr<ManagedVolume> volume, std::uint64_t segment_id,
    const storage::SegmentSealResult& seal, const storage::PrepareConfig& limits,
    std::uint64_t manifest_byte_limit, persistence::FileFaultHook faults) {
    if (!volume || segment_id == 0 || seal.files.empty() || seal.files.size() > limits.max_files ||
        seal.files.size() > 4096 || limits.max_dirs > 4096 || limits.max_tree_depth == 0 ||
        limits.max_tree_depth > 64 || limits.max_relative_path_bytes == 0 ||
        limits.max_relative_path_bytes > 4096 ||
        limits.max_total_path_bytes < limits.max_relative_path_bytes || manifest_byte_limit == 0 ||
        manifest_byte_limit > 64 * 1024 * 1024 ||
        !storage::abi::valid_sealed_files(seal, limits.max_tree_depth) ||
        seal.total_physical_bytes > limits.max_segment_file_bytes) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto valid = volume->verify();
    if (!valid.ok()) {
        return valid.status();
    }
    try {
        const std::string final_name = std::to_string(segment_id);
        const std::string staging_name = final_name + ".tmp";
        auto staging = volume->data_directory() / staging_name;
        FileDescriptor parent(::open(
            volume->data_directory().c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (parent.get() < 0) {
            return Status(StatusCode::Unavailable, {});
        }
        struct stat dir_identity {};
        auto directory =
            persistence::open_beneath_dir(parent.get(), staging_name, 1, &dir_identity);
        if (!directory.ok()) {
            return directory.status();
        }
        auto state = std::make_unique<State>(
            std::move(volume), std::move(staging), std::move(directory.value()), std::move(parent));
        state->current_directory = state->staging;
        state->segment_id = segment_id;
        state->final_name = final_name;
        state->staging_name = staging_name;
        state->directory_identity = dir_identity;
        state->tree_limits = persistence::SafeTreeLimits{
            limits.max_files, limits.max_dirs, limits.max_tree_depth,
            limits.max_relative_path_bytes, limits.max_total_path_bytes};
        state->faults = std::move(faults);
        state->manifest_limit = manifest_byte_limit;
        state->storage_bytes = seal.total_physical_bytes;

        // Sort declared files bytewise to match Manifest 4.0 and scan_safe_tree ordering.
        std::vector<storage::SealedFile> declared = seal.files;
        std::sort(declared.begin(), declared.end(), [](const auto& a, const auto& b) {
            return a.relative_path < b.relative_path;
        });
        for (const auto& file : declared) {
            if (file.relative_path.size() > limits.max_relative_path_bytes) {
                return Status(StatusCode::InvalidArgument, {});
            }
        }

        auto scanned = persistence::scan_safe_tree(
            state->directory.get(), state->tree_limits, /*allow_root_manifest=*/false);
        if (!scanned.ok()) {
            return scanned.status();
        }
        const auto& tree = scanned.value();
        if (tree.files.size() != declared.size() ||
            tree.total_file_bytes != seal.total_physical_bytes) {
            return Status(StatusCode::DataLoss, {});
        }

        state->files.reserve(declared.size());
        state->evidence.reserve(declared.size());
        for (std::size_t i = 0; i < declared.size(); ++i) {
            const auto& expected = declared[i];
            const auto& actual = tree.files[i];
            if (actual.relative_path != expected.relative_path || actual.identity.st_size < 0 ||
                static_cast<std::uint64_t>(actual.identity.st_size) != expected.physical_size) {
                return Status(StatusCode::DataLoss, {});
            }
            struct stat opened_stat {};
            auto fd = persistence::open_beneath_regular(
                state->directory.get(), expected.relative_path, state->tree_limits.max_tree_depth,
                &opened_stat);
            if (!fd.ok()) {
                return fd.status();
            }
            if (!same_file(actual.identity, opened_stat)) {
                return Status(StatusCode::DataLoss, {});
            }
            state->evidence.push_back({expected.relative_path, expected.physical_size});
            state->files.emplace_back(std::move(fd.value()), opened_stat);
        }

        state->dirs_deepest_first.reserve(tree.dirs_deepest_first.size());
        for (const auto& dir : tree.dirs_deepest_first) {
            struct stat opened_dir_stat {};
            auto dir_fd = persistence::open_beneath_dir(
                state->directory.get(), dir.relative_path, state->tree_limits.max_tree_depth,
                &opened_dir_stat);
            if (!dir_fd.ok()) {
                return dir_fd.status();
            }
            if (!same_dir(dir.identity, opened_dir_stat)) {
                return Status(StatusCode::DataLoss, {});
            }
            state->dirs_deepest_first.emplace_back(
                dir.relative_path, std::move(dir_fd.value()), opened_dir_stat);
        }

        auto result = std::unique_ptr<SealedFiles>(new SealedFiles(std::move(state)));
        valid = result->verify();
        if (!valid.ok()) {
            return valid.status();
        }
        return result;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    } catch (const std::filesystem::filesystem_error&) {
        return Status(StatusCode::Unavailable, {});
    }
}

const std::vector<FileEvidence>& SealedFiles::evidence() const noexcept { return state_->evidence; }

std::uint64_t SealedFiles::storage_bytes() const noexcept { return state_->storage_bytes; }

std::uint64_t SealedFiles::manifest_bytes() const noexcept { return state_->manifest_bytes; }

const std::filesystem::path& SealedFiles::staging_directory() const noexcept {
    return state_->staging;
}

Result<void> SealedFiles::verify() const {
    auto valid = state_->volume->verify();
    if (!valid.ok()) {
        return valid.status();
    }
    struct stat current {};
    if (lstat(state_->current_directory.c_str(), &current) != 0 ||
        !same_dir(state_->directory_identity, current) ||
        fstat(state_->directory.get(), &current) != 0 ||
        !same_dir(state_->directory_identity, current)) {
        return Status(StatusCode::DataLoss, {});
    }
    for (const auto& file : state_->files) {
        if (fstat(file.descriptor.get(), &current) != 0 || !same_file(file.identity, current)) {
            return Status(StatusCode::DataLoss, {});
        }
    }
    for (const auto& dir : state_->dirs_deepest_first) {
        if (fstat(dir.descriptor.get(), &current) != 0 || !same_dir(dir.identity, current)) {
            return Status(StatusCode::DataLoss, {});
        }
    }
    if (state_->manifest && (fstat(state_->manifest->descriptor.get(), &current) != 0 ||
                             !same_file(state_->manifest->identity, current))) {
        return Status(StatusCode::DataLoss, {});
    }
    auto scanned = persistence::scan_safe_tree(
        state_->directory.get(), state_->tree_limits, static_cast<bool>(state_->manifest));
    if (!scanned.ok()) {
        return scanned.status();
    }
    const auto& tree = scanned.value();
    if (tree.files.size() != state_->files.size() ||
        tree.dirs_deepest_first.size() != state_->dirs_deepest_first.size() ||
        static_cast<bool>(tree.root_manifest) != static_cast<bool>(state_->manifest)) {
        return Status(StatusCode::DataLoss, {});
    }
    for (std::size_t i = 0; i < state_->files.size(); ++i) {
        if (tree.files[i].relative_path != state_->evidence[i].relative_path ||
            !same_file(state_->files[i].identity, tree.files[i].identity)) {
            return Status(StatusCode::DataLoss, {});
        }
    }
    for (std::size_t i = 0; i < state_->dirs_deepest_first.size(); ++i) {
        if (tree.dirs_deepest_first[i].relative_path !=
                state_->dirs_deepest_first[i].relative_path ||
            !same_dir(
                state_->dirs_deepest_first[i].identity, tree.dirs_deepest_first[i].identity)) {
            return Status(StatusCode::DataLoss, {});
        }
    }
    if (state_->manifest && !same_file(state_->manifest->identity, *tree.root_manifest)) {
        return Status(StatusCode::DataLoss, {});
    }
    return {};
}

Result<void> SealedFiles::install_manifest(std::string_view encoded_manifest, bool sync) {
    if (encoded_manifest.empty() || encoded_manifest.size() > state_->manifest_limit ||
        state_->manifest_attempted) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto verified = verify();
    if (!verified.ok()) {
        return verified.status();
    }
    state_->manifest_attempted = true;
    auto publication = persistence::publish_file(
        state_->staging, "manifest.json", encoded_manifest, persistence::FilePublishMode::Create,
        static_cast<std::size_t>(state_->manifest_limit), state_->faults, sync);
    if (!publication.status.ok()) {
        return std::move(publication.status);
    }
    try {
        struct stat attributes {};
        auto fd = persistence::open_beneath_regular(
            state_->directory.get(), "manifest.json", 1, &attributes);
        if (!fd.ok()) {
            return fd.status();
        }
        if (attributes.st_size < 0 ||
            static_cast<std::uint64_t>(attributes.st_size) != encoded_manifest.size()) {
            return Status(StatusCode::DataLoss, {});
        }
        state_->manifest = std::make_unique<OpenedEntry>(std::move(fd.value()), attributes);
        state_->manifest_bytes = encoded_manifest.size();
        return verify();
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<void> SealedFiles::sync_tree() {
    state_->synced = false;
    if (!state_->manifest) {
        return Status(StatusCode::InvalidState, {});
    }
    auto verified = verify();
    if (!verified.ok()) {
        return verified.status();
    }
    // PowerLossHardened order (§4.3):
    // 1. fsync each leaf regular file
    for (const auto& file : state_->files) {
        auto synced =
            synchronize(file.descriptor.get(), persistence::FileStep::SyncFile, state_->faults);
        if (!synced.ok()) {
            return synced.status();
        }
    }
    // 2. fsync all child directories bottom-up (deepest first)
    for (const auto& dir : state_->dirs_deepest_first) {
        auto synced =
            synchronize(dir.descriptor.get(), persistence::FileStep::SyncDirectory, state_->faults);
        if (!synced.ok()) {
            return synced.status();
        }
    }
    // 3. fsync Manifest file
    auto synced = synchronize(
        state_->manifest->descriptor.get(), persistence::FileStep::SyncFile, state_->faults);
    if (!synced.ok()) {
        return synced.status();
    }
    // 4. fsync staging root directory
    synced =
        synchronize(state_->directory.get(), persistence::FileStep::SyncDirectory, state_->faults);
    if (!synced.ok()) {
        return synced.status();
    }
    verified = verify();
    if (!verified.ok()) {
        return verified.status();
    }
    state_->synced = true;
    return {};
}

bool SealedFiles::durable_tree() const noexcept { return state_->synced; }

bool SealedFiles::rename_published() const noexcept { return state_->rename_published; }

std::uint64_t SealedFiles::segment_id() const noexcept { return state_->segment_id; }

VolumeId SealedFiles::volume_id() const noexcept { return state_->volume->identity(); }

Result<void> SealedFiles::publish_directory(bool sync_parent) {
    if (!state_->manifest || state_->publication_attempted) {
        return Status(StatusCode::InvalidState, {});
    }
    state_->publication_attempted = true;
    std::filesystem::path final_path;
    try {
        final_path = state_->volume->data_directory() / state_->final_name;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    if (state_->faults) {
        try {
            if (state_->faults(persistence::FileStep::Publish) != 0) {
                return Status(StatusCode::Unavailable, {});
            }
        } catch (...) {
            return Status(StatusCode::Internal, {});
        }
    }
    auto verified = verify();
    if (!verified.ok()) {
        return verified.status();
    }
    struct stat pinned {};
    struct stat named {};
    if (fstat(state_->parent.get(), &pinned) != 0 ||
        lstat(state_->volume->data_directory().c_str(), &named) != 0 || !S_ISDIR(named.st_mode) ||
        pinned.st_dev != named.st_dev || pinned.st_ino != named.st_ino) {
        return Status(StatusCode::DataLoss, {});
    }
    const auto renamed = syscall(
        SYS_renameat2, state_->parent.get(), state_->staging_name.c_str(), state_->parent.get(),
        state_->final_name.c_str(), RENAME_NOREPLACE);
    if (renamed != 0) {
        return Status(errno == EEXIST ? StatusCode::Conflict : StatusCode::Unavailable, {});
    }
    state_->rename_published = true;
    state_->current_directory.swap(final_path);
    if (sync_parent) {
        auto synced =
            synchronize(state_->parent.get(), persistence::FileStep::SyncDirectory, state_->faults);
        if (!synced.ok()) {
            return synced.status();
        }
    }
    return verify();
}

}  // namespace rodaq::data
