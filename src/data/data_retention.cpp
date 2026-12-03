#include "catalog_state.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <new>

#include "../uuid.hpp"

namespace rodaq::data {

Result<bool> DataCatalog::retry_pending_delete(
    TaskId task, std::chrono::steady_clock::time_point now,
    std::chrono::steady_clock::time_point deadline) {
    std::optional<DataId> target;
    {
        std::lock_guard<std::mutex> lock(state_->index);
        for (const auto& slot : state_->slots) {
            if ((slot.deleting_pending || slot.delete_failure != StatusCode::Ok) && slot.entry &&
                slot.entry->info.summary.task_id == task && slot.work == CatalogWork::None &&
                now >= slot.delete_retry_after) {
                target = DataId{slot.segment_id};
                break;
            }
        }
    }
    if (!target) {
        return false;
    }
    auto deleted = delete_data(*target, deadline);
    if (!deleted.ok()) {
        return deleted.status();
    }
    return true;
}

Result<std::uint64_t> DataCatalog::recording_end(TaskId task) const {
    if (!uuid::nonzero(task.value)) {
        return Status(StatusCode::InvalidArgument, "Invalid Task identity");
    }
    std::lock_guard<std::mutex> lock(state_->index);
    if (state_->scanning || state_->startup_health != StatusCode::Ok ||
        state_->startup_corrupt_count != 0) {
        return Status(
            StatusCode::Unavailable, "Cannot prove Task retention baseline; inspect volume");
    }
    std::uint64_t end = 0;
    for (const auto& slot : state_->slots) {
        if (slot.entry && slot.entry->info.summary.task_id == task) {
            if (slot.failure == StatusCode::DataLoss) {
                return Status(StatusCode::Unavailable, "Task contains unverified Data");
            }
            if (slot.visible || slot.deleting_pending) {
                end = std::max(end, slot.entry->info.summary.recording_range.end_ns);
            }
        }
    }
    return end;
}

Result<RetentionSelection> DataCatalog::select_retention(
    TaskId task, const RetentionPolicy& policy, std::uint64_t committed_recording_floor_ns) const {
    if (!uuid::nonzero(task.value) || (policy.max_duration && policy.max_duration->count() <= 0) ||
        (policy.max_physical_bytes && *policy.max_physical_bytes == 0)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    if (policy.mode == RetentionMode::KeepAll) {
        return !policy.max_duration && !policy.max_physical_bytes
                   ? Result<RetentionSelection>(RetentionSelection{})
                   : Result<RetentionSelection>(Status(StatusCode::InvalidArgument, {}));
    }
    if (policy.mode != RetentionMode::Rolling ||
        (!policy.max_duration && !policy.max_physical_bytes)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    try {
        RetentionSelection result;
        result.committed_recording_end_ns = committed_recording_floor_ns;
        std::vector<std::shared_ptr<CatalogEntry>> selected;
        selected.reserve(state_->slots.size());
        {
            std::lock_guard<std::mutex> lock(state_->index);
            if (state_->options.volume->protection() != StatusCode::Ok) {
                return Status(state_->options.volume->protection(), {});
            }
            if (state_->startup_corrupt_count != 0 || state_->startup_health != StatusCode::Ok) {
                return Status(StatusCode::Unavailable, "Retention baseline is not verified");
            }
            for (const auto& slot : state_->slots) {
                if (slot.entry && slot.entry->info.summary.task_id == task &&
                    slot.failure == StatusCode::DataLoss) {
                    return Status(StatusCode::Unavailable, "Task contains unverified Data");
                }
                if ((!slot.visible && !slot.deleting_pending) || !slot.entry ||
                    !(slot.entry->info.summary.task_id == task)) {
                    continue;
                }
                const auto& summary = slot.entry->info.summary;
                result.committed_recording_end_ns =
                    std::max(result.committed_recording_end_ns, summary.recording_range.end_ns);
                if (summary.physical_bytes >
                    std::numeric_limits<std::uint64_t>::max() - result.retained_physical_bytes) {
                    return Status(StatusCode::ResourceExhausted, {});
                }
                result.retained_physical_bytes += summary.physical_bytes;
                if (slot.visible && slot.work == CatalogWork::None && !slot.frame &&
                    std::chrono::steady_clock::now() >= slot.delete_retry_after &&
                    slot.entry->readers == 0 && !slot.entry->read_blocked) {
                    selected.push_back(slot.entry);
                }
            }
        }
        result.byte_target_satisfied = !policy.max_physical_bytes ||
                                       result.retained_physical_bytes <= *policy.max_physical_bytes;
        const auto duration_ns =
            policy.max_duration
                ? static_cast<std::uint64_t>(
                      std::chrono::duration_cast<std::chrono::nanoseconds>(*policy.max_duration)
                          .count())
                : 0;
        const auto left = result.committed_recording_end_ns > duration_ns
                              ? result.committed_recording_end_ns - duration_ns
                              : 0;
        const CatalogEntry* oldest = nullptr;
        for (const auto& entry : selected) {
            const auto& summary = entry->info.summary;
            // Duration protects every data touching/crossing the left edge.
            // An unmet byte target never authorizes deleting inside that window.
            if ((policy.max_duration && summary.recording_range.end_ns >= left) ||
                (!policy.max_duration && result.byte_target_satisfied)) {
                continue;
            }
            if (!oldest ||
                summary.recording_range.end_ns < oldest->info.summary.recording_range.end_ns ||
                (summary.recording_range.end_ns == oldest->info.summary.recording_range.end_ns &&
                 summary.segment_id < oldest->info.summary.segment_id)) {
                oldest = entry.get();
            }
        }
        if (oldest) {
            result.candidate = oldest->info.summary.data_id;
        }
        return result;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

}  // namespace rodaq::data
