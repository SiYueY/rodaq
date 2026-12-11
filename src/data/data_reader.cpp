#include <rodaq/data/data_service.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "../persistence/safe_tree.hpp"
#include "catalog_state.hpp"

namespace rodaq::data {
namespace {

Result<std::shared_ptr<DataLeaseBacking>> acquire_lease(
    const std::shared_ptr<CatalogState>& state, DataId id, std::optional<std::size_t> file_index) {
    auto lease = std::make_shared<DataLeaseBacking>();
    lease->owner = state;
    std::lock_guard<std::mutex> lock(state->index);
    if (!state->accepting_reads) {
        return Status(StatusCode::InvalidState, {});
    }
    if (state->options.volume->protection() != StatusCode::Ok) {
        return Status(state->options.volume->protection(), {});
    }
    const auto at = state->find(id.value);
    if (at == state->slots.size() || !state->slots[at].visible || !state->slots[at].entry) {
        return Status(StatusCode::NotFound, {});
    }
    auto entry = state->slots[at].entry;
    if (entry->read_blocked) {
        return Status(StatusCode::InvalidState, {});
    }
    if (file_index && *file_index >= entry->files.size()) {
        return Status(StatusCode::NotFound, {});
    }
    const auto available =
        std::find_if(state->readers.begin(), state->readers.end(), [](const auto& slot) {
            return !slot.busy && slot.generation != std::numeric_limits<std::uint64_t>::max();
        });
    if (available == state->readers.end()) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    lease->entry = std::move(entry);
    lease->slot = static_cast<std::size_t>(available - state->readers.begin());
    lease->generation = ++available->generation;
    lease->deadline = std::chrono::steady_clock::now() + state->options.read_lease_duration;
    available->lease = lease;
    available->busy = true;
    lease->registered = true;
    ++lease->entry->readers;
    ++state->read_leases;
    return lease;
}

bool try_take_credit(std::atomic<std::uint32_t>& count, std::uint32_t limit) noexcept {
    auto current = count.load();
    while (current < limit) {
        if (count.compare_exchange_weak(current, current + 1)) {
            return true;
        }
    }
    return false;
}

Result<void> reserve_read_file(ReadBacking& backing) {
    auto& lease = *backing.lease;
    const auto limit = lease.owner->options.max_read_leases;
    const auto file_limit = static_cast<std::uint32_t>(lease.entry->files.size());
    if (!try_take_credit(lease.open_files, std::min(limit, file_limit))) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    if (!try_take_credit(lease.owner->open_read_files, limit)) {
        lease.open_files.fetch_sub(1);
        return Status(StatusCode::ResourceExhausted, {});
    }
    backing.file_credit = true;
    return {};
}

Result<void> verify_directory_and_manifest(
    int dir_fd, const CatalogEntry& entry, const std::shared_ptr<CatalogState>& state) {
    struct stat actual_directory {};
    if (fstat(dir_fd, &actual_directory) != 0 ||
        !same_segment_directory(entry.directory, actual_directory)) {
        state->corrupt(entry.info.summary.segment_id);
        return Status(StatusCode::DataLoss, {});
    }
    struct stat actual_manifest {};
    auto manifest_fd =
        persistence::open_beneath_regular(dir_fd, "manifest.json", 1, &actual_manifest);
    if (!manifest_fd.ok() || !same_regular_file(entry.manifest, actual_manifest)) {
        state->corrupt(entry.info.summary.segment_id);
        return Status(StatusCode::DataLoss, {});
    }
    return {};
}

}  // namespace

DataLeaseBacking::~DataLeaseBacking() noexcept {
    if (!registered || !owner) {
        return;
    }
    std::lock_guard<std::mutex> lock(owner->index);
    auto& borrowed = owner->readers[slot];
    if (borrowed.busy && borrowed.generation == generation) {
        borrowed.busy = false;
        borrowed.lease.reset();
        --entry->readers;
        --owner->read_leases;
        owner->reader_changed.notify_all();
    } else {
        owner->accepting_reads = false;
    }
}

ReadBacking::~ReadBacking() noexcept {
    // Close the leaf file descriptor BEFORE releasing the shared lease backing,
    // never while holding the Catalog index lock.
    file.reset();
    if (file_credit) {
        lease->open_files.fetch_sub(1);
        lease->owner->open_read_files.fetch_sub(1);
    }
    lease.reset();
}

TreeReadBacking::~TreeReadBacking() noexcept {
    // Close the pinned root directory descriptor BEFORE releasing the shared lease backing.
    root_dir.reset();
    lease.reset();
}

Result<DataReadHandle> DataCatalog::acquire(DataId id, DataFileId file) {
    if (id.value == 0 || file.value == 0) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto state = state_;
    try {
        const std::size_t file_index = static_cast<std::size_t>(file.value - 1);
        auto lease = acquire_lease(state, id, file_index);
        if (!lease.ok()) {
            return lease.status();
        }
        if (state->options.read_faults && state->options.read_faults(ReadStep::Opening) != 0) {
            return Status(StatusCode::Unavailable, {});
        }
        auto directory = open_final_directory(state->options.volume, id.value);
        if (!directory.ok()) {
            if (directory.status().code() == StatusCode::DataLoss) {
                state->corrupt(id.value);
            }
            return directory.status();
        }
        auto dir_ok =
            verify_directory_and_manifest(directory.value().get(), *lease.value()->entry, state);
        if (!dir_ok.ok()) {
            return dir_ok.status();
        }
        const auto& expected = lease.value()->entry->files[file_index];
        auto backing = std::make_shared<ReadBacking>();
        backing->lease = std::move(lease.value());
        backing->length = backing->lease->entry->info.files[file_index].size;
        auto credit = reserve_read_file(*backing);
        if (!credit.ok()) {
            return credit.status();
        }
        auto opened = persistence::open_beneath_regular(
            directory.value().get(), expected.path, state->options.manifest.max_tree_depth,
            &backing->identity);
        if (!opened.ok()) {
            if (opened.status().code() == StatusCode::DataLoss) {
                state->corrupt(id.value);
            }
            return opened.status();
        }
        if (!same_regular_file(expected.identity, backing->identity)) {
            state->corrupt(id.value);
            return Status(StatusCode::DataLoss, {});
        }
        backing->file.emplace(std::move(opened.value()));
        if (backing->lease->cancelled.load()) {
            return Status(StatusCode::InvalidState, {});
        }
        return DataReadHandle(std::move(backing));
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    } catch (...) {
        return Status(StatusCode::Internal, {});
    }
}

Result<DataTreeReadHandle> DataCatalog::acquire_tree(DataId id) {
    if (id.value == 0) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto state = state_;
    try {
        auto lease = acquire_lease(state, id, std::nullopt);
        if (!lease.ok()) {
            return lease.status();
        }
        if (state->options.read_faults && state->options.read_faults(ReadStep::Opening) != 0) {
            return Status(StatusCode::Unavailable, {});
        }
        auto directory = open_final_directory(state->options.volume, id.value);
        if (!directory.ok()) {
            if (directory.status().code() == StatusCode::DataLoss) {
                state->corrupt(id.value);
            }
            return directory.status();
        }
        auto dir_ok =
            verify_directory_and_manifest(directory.value().get(), *lease.value()->entry, state);
        if (!dir_ok.ok()) {
            return dir_ok.status();
        }
        auto backing = std::make_shared<TreeReadBacking>();
        backing->lease = std::move(lease.value());
        backing->files = backing->lease->entry->info.files;
        backing->root_dir.emplace(std::move(directory.value()));
        if (backing->lease->cancelled.load()) {
            return Status(StatusCode::InvalidState, {});
        }
        return DataTreeReadHandle(std::move(backing));
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    } catch (...) {
        return Status(StatusCode::Internal, {});
    }
}

Result<void> DataCatalog::block_reads(DataId id) {
    auto state = state_;
    std::lock_guard<std::mutex> lock(state->index);
    const auto at = state->find(id.value);
    if (at == state->slots.size() || !state->slots[at].entry) {
        return Status(StatusCode::NotFound, {});
    }
    if (state->slots[at].work != CatalogWork::None) {
        return Status(StatusCode::Conflict, {});
    }
    state->slots[at].entry->read_blocked = true;
    return {};
}

void DataCatalog::cancel_readers(std::optional<DataId> id) noexcept {
    auto state = state_;
    std::lock_guard<std::mutex> cancel_lock(state->cancel_mutex);
    std::size_t count = 0;
    {
        std::lock_guard<std::mutex> lock(state->index);
        if (!id) {
            state->accepting_reads = false;
        }
        for (const auto& slot : state->readers) {
            auto lease = slot.lease.lock();
            if (lease && count < state->cancel_scratch.size()) {
                state->cancel_scratch[count++] = std::move(lease);
            }
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        auto& lease = state->cancel_scratch[i];
        if (!id || lease->entry->info.summary.data_id == *id) {
            lease->cancelled.store(true);
        }
        lease.reset();
    }
}

Result<void> DataCatalog::wait_readers(DataId id, std::chrono::steady_clock::time_point deadline) {
    auto state = state_;
    std::unique_lock<std::mutex> lock(state->index);
    const auto at = state->find(id.value);
    if (at == state->slots.size() || !state->slots[at].entry) {
        return Status(StatusCode::NotFound, {});
    }
    const auto entry = state->slots[at].entry;
    if (!state->reader_changed.wait_until(lock, deadline, [&] { return entry->readers == 0; })) {
        return Status(StatusCode::DeadlineExceeded, {});
    }
    return {};
}

}  // namespace rodaq::data

namespace rodaq {

DataReadHandle::DataReadHandle(std::shared_ptr<data::ReadBacking> backing) noexcept
: backing_(std::move(backing)) {}

DataReadHandle::DataReadHandle(DataReadHandle&& other) noexcept
: backing_(std::move(other.backing_)) {}

DataReadHandle& DataReadHandle::operator=(DataReadHandle&& other) noexcept {
    if (this != &other) {
        request_cancel();
        backing_ = std::move(other.backing_);
    }
    return *this;
}

DataReadHandle::~DataReadHandle() noexcept { request_cancel(); }

std::uint64_t DataReadHandle::size() const noexcept { return backing_ ? backing_->length : 0; }

void DataReadHandle::request_cancel() noexcept {
    if (backing_) {
        backing_->cancelled.store(true);
    }
}

Result<std::size_t> DataReadHandle::read_at(std::uint64_t offset, MutableBytes output) {
    // The wrapper may be released after actual entry (e.g. disconnect). No
    // access to the wrapper follows this copy; fd and lease self-retain below.
    auto backing = backing_;
    if (!backing || !backing->lease || backing->cancelled.load() ||
        backing->lease->cancelled.load() ||
        std::chrono::steady_clock::now() >= backing->lease->deadline) {
        return Status(StatusCode::InvalidState, {});
    }
    auto& owner = backing->lease->owner;
    if ((!output.data && output.size != 0) || output.size > owner->options.max_read_bytes ||
        offset > backing->length ||
        offset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
        return Status(StatusCode::InvalidArgument, {});
    }
    bool idle = false;
    if (!backing->active.compare_exchange_strong(idle, true)) {
        return Status(StatusCode::Conflict, {});
    }
    owner->active_reads.fetch_add(1);
    struct ActualRead {
        std::shared_ptr<data::ReadBacking> backing;
        ~ActualRead() {
            backing->lease->owner->active_reads.fetch_sub(1);
            backing->active.store(false);
        }
    } actual{backing};
    try {
        if (owner->options.read_faults &&
            owner->options.read_faults(data::ReadStep::Reading) != 0) {
            return Status(StatusCode::Unavailable, {});
        }
        auto volume = owner->options.volume->verify();
        if (!volume.ok()) {
            return volume.status();
        }
        struct stat before {};
        if (!backing->file || fstat(backing->file->get(), &before) != 0 ||
            !data::same_regular_file(backing->identity, before)) {
            owner->corrupt(backing->lease->entry->info.summary.segment_id);
            return Status(StatusCode::DataLoss, {});
        }
        const auto count = static_cast<std::size_t>(
            std::min<std::uint64_t>(output.size, backing->length - offset));
        ssize_t received = 0;
        if (count != 0) {
            do {
                received =
                    pread(backing->file->get(), output.data, count, static_cast<off_t>(offset));
            } while (received < 0 && errno == EINTR);
        }
        if (received < 0) {
            return Status(StatusCode::Unavailable, {});
        }
        struct stat after {};
        if ((received == 0 && count != 0) || fstat(backing->file->get(), &after) != 0 ||
            !data::same_regular_file(backing->identity, after)) {
            owner->corrupt(backing->lease->entry->info.summary.segment_id);
            return Status(StatusCode::DataLoss, {});
        }
        if (backing->cancelled.load() || backing->lease->cancelled.load()) {
            return Status(StatusCode::InvalidState, {});
        }
        return static_cast<std::size_t>(received);
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    } catch (...) {
        return Status(StatusCode::Internal, {});
    }
}

DataTreeReadHandle::DataTreeReadHandle(std::shared_ptr<data::TreeReadBacking> backing) noexcept
: backing_(std::move(backing)) {}

DataTreeReadHandle::DataTreeReadHandle(DataTreeReadHandle&& other) noexcept
: backing_(std::move(other.backing_)) {}

DataTreeReadHandle& DataTreeReadHandle::operator=(DataTreeReadHandle&& other) noexcept {
    if (this != &other) {
        // Destroying a tree handle does not cancel already-opened child handles (§6.3).
        backing_ = std::move(other.backing_);
    }
    return *this;
}

DataTreeReadHandle::~DataTreeReadHandle() noexcept = default;

const std::vector<DataFileInfo>& DataTreeReadHandle::files() const noexcept {
    static const std::vector<DataFileInfo> kEmpty;
    return backing_ ? backing_->files : kEmpty;
}

void DataTreeReadHandle::request_cancel() noexcept {
    if (backing_ && backing_->lease) {
        // Cancelling the tree handle blocks new opens and propagates to all child handles.
        backing_->lease->cancelled.store(true);
    }
}

Result<DataReadHandle> DataTreeReadHandle::open_file(DataFileId file_id) {
    auto backing = backing_;
    if (!backing || !backing->lease || !backing->root_dir || backing->lease->cancelled.load() ||
        std::chrono::steady_clock::now() >= backing->lease->deadline) {
        return Status(StatusCode::InvalidState, {});
    }
    if (file_id.value == 0) {
        return Status(StatusCode::InvalidArgument, {});
    }
    const std::size_t file_index = static_cast<std::size_t>(file_id.value - 1);
    if (file_index >= backing->files.size()) {
        return Status(StatusCode::NotFound, {});
    }
    auto& owner = backing->lease->owner;
    auto& entry = backing->lease->entry;
    try {
        if (owner->options.read_faults &&
            owner->options.read_faults(data::ReadStep::Opening) != 0) {
            return Status(StatusCode::Unavailable, {});
        }
        auto volume = owner->options.volume->verify();
        if (!volume.ok()) {
            return volume.status();
        }
        auto dir_ok = data::verify_directory_and_manifest(backing->root_dir->get(), *entry, owner);
        if (!dir_ok.ok()) {
            return dir_ok.status();
        }
        const auto& expected = entry->files[file_index];
        auto child = std::make_shared<data::ReadBacking>();
        child->lease = backing->lease;
        child->length = backing->files[file_index].size;
        auto credit = data::reserve_read_file(*child);
        if (!credit.ok()) {
            return credit.status();
        }
        auto opened = persistence::open_beneath_regular(
            backing->root_dir->get(), expected.path, owner->options.manifest.max_tree_depth,
            &child->identity);
        if (!opened.ok()) {
            if (opened.status().code() == StatusCode::DataLoss) {
                owner->corrupt(entry->info.summary.segment_id);
            }
            return opened.status();
        }
        if (!data::same_regular_file(expected.identity, child->identity)) {
            owner->corrupt(entry->info.summary.segment_id);
            return Status(StatusCode::DataLoss, {});
        }
        child->file.emplace(std::move(opened.value()));
        if (backing->lease->cancelled.load()) {
            return Status(StatusCode::InvalidState, {});
        }
        return DataReadHandle(std::move(child));
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    } catch (...) {
        return Status(StatusCode::Internal, {});
    }
}

}  // namespace rodaq
