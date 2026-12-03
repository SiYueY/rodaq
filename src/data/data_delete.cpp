#include "catalog_state.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif

namespace rodaq::data {
namespace {

using persistence::FileDescriptor;

constexpr std::uint32_t kMaxDeleteDepth = 4;
constexpr std::uint32_t kMaxDeleteEntries = 1024;

int rename_noreplace(int dir_fd, const char* from, const char* to) noexcept {
    return static_cast<int>(syscall(SYS_renameat2, dir_fd, from, dir_fd, to, RENAME_NOREPLACE));
}

}  // namespace

Result<void> DataCatalog::delete_data(DataId id, std::chrono::steady_clock::time_point deadline) {
    if (id.value == 0) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto state = state_;
    std::size_t at = 0;
    std::shared_ptr<CatalogEntry> entry;
    bool already_renamed = false;
    {
        std::lock_guard<std::mutex> lock(state->index);
        at = state->find(id.value);
        if (at == state->slots.size() || !state->slots[at].entry) {
            return Status(StatusCode::NotFound, {});
        }
        auto& slot = state->slots[at];
        if (state->scanning || slot.work != CatalogWork::None || slot.frame) {
            return Status(StatusCode::Conflict, {});
        }
        if (!slot.visible && !slot.deleting_pending) {
            return Status(StatusCode::NotFound, {});
        }
        slot.work = CatalogWork::Delete;
        entry = slot.entry;
        entry->read_blocked = true;
        already_renamed = slot.deleting_pending;
    }

    bool renamed = already_renamed;
    bool cleared = false;
    StatusCode failure = StatusCode::Unavailable;
    struct DeleteFlight {
        std::shared_ptr<CatalogState> state;
        std::size_t at;
        std::shared_ptr<CatalogEntry> entry;
        bool& renamed;
        bool& cleared;
        StatusCode& failure;
        ~DeleteFlight() {
            std::lock_guard<std::mutex> lock(state->index);
            if (!cleared) {
                state->slots[at].work = CatalogWork::None;
                auto& slot = state->slots[at];
                slot.delete_failure = failure;
                const auto seconds =
                    std::min<std::uint32_t>(1u << std::min(slot.delete_attempts, 6u), 60u);
                slot.delete_retry_after =
                    std::chrono::steady_clock::now() + std::chrono::seconds{seconds};
                slot.delete_attempts = std::min(slot.delete_attempts + 1, 7u);
                if (!renamed && entry) {
                    // Rename never occurred: data stays intact and readable.
                    entry->read_blocked = false;
                }
            }
        }
    } flight{state, at, entry, renamed, cleared, failure};
    const auto failed = [&](Status status) -> Result<void> {
        failure = status.code();
        return status;
    };

    try {
        auto volume_ok = state->options.volume->verify();
        if (!volume_ok.ok()) {
            return failed(volume_ok.status());
        }
        if (!already_renamed) {
            auto readers = wait_readers(id, deadline);
            if (!readers.ok()) {
                return failed(readers.status());
            }
        }
        FileDescriptor parent(open(
            state->options.volume->data_directory().c_str(),
            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (parent.get() < 0) {
            return failed(Status(StatusCode::Unavailable, "Cannot open Data parent for deletion"));
        }
        const std::string final_name = std::to_string(id.value);
        const std::string deleting_name = final_name + ".deleting";

        if (!already_renamed) {
            int rename_error = state->options.delete_faults
                                   ? state->options.delete_faults(DeleteStep::RenameToDeleting)
                                   : 0;
            if (rename_error == 0 &&
                rename_noreplace(parent.get(), final_name.c_str(), deleting_name.c_str()) != 0) {
                rename_error = errno;
            }
            if (rename_error != 0) {
                if (rename_error == ENOENT) {
                    state->corrupt(id.value);
                    return failed(Status(StatusCode::DataLoss, "Data disappeared before deletion"));
                }
                return failed(Status(StatusCode::Unavailable, "Data rename failed; retry pending"));
            }
            renamed = true;
            {
                std::lock_guard<std::mutex> lock(state->index);
                state->slots[at].visible = false;
                state->slots[at].deleting_pending = true;
            }
        }

        // Physical deletion of <id>.deleting tree.
        if (state->options.delete_faults &&
            state->options.delete_faults(DeleteStep::RemoveTree) != 0) {
            return failed(
                Status(StatusCode::Unavailable, "Physical Data deletion failed; retry pending"));
        }
        std::uint32_t remaining = kMaxDeleteEntries;
        auto removed =
            remove_tree_bounded(parent.get(), deleting_name.c_str(), kMaxDeleteDepth, remaining);
        if (!removed.ok()) {
            return failed(removed.status());
        }
        if ((state->options.delete_faults &&
             state->options.delete_faults(DeleteStep::SyncParent) != 0) ||
            fsync(parent.get()) != 0) {
            return failed(
                Status(StatusCode::Unavailable, "Data parent sync failed; retry pending"));
        }
        volume_ok = state->options.volume->verify();
        if (!volume_ok.ok()) {
            return failed(volume_ok.status());
        }
        if (entry->charge) {
            auto released = entry->charge->release_after_delete();
            if (!released.ok()) {
                return failed(released.status());
            }
        }
        {
            std::lock_guard<std::mutex> lock(state->index);
            state->slots[at] = CatalogSlot{};
            cleared = true;
        }
        return {};
    } catch (const std::bad_alloc&) {
        return failed(Status(StatusCode::ResourceExhausted, "Data deletion allocation failed"));
    } catch (...) {
        return failed(Status(StatusCode::Internal, "Data deletion failed unexpectedly"));
    }
}

}  // namespace rodaq::data
