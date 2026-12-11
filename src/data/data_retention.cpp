#include "catalog_state.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <new>
#include <optional>

#include "../uuid.hpp"

namespace rodaq::data {
namespace {

bool matches_scope(
    const DataSummary& summary, TaskId task, std::optional<PipelineId> pipeline) noexcept {
    return summary.task_id == task && (!pipeline || summary.pipeline_id == *pipeline);
}

Result<std::uint64_t> recording_end_impl(
    const std::shared_ptr<CatalogState>& state, TaskId task, std::optional<PipelineId> pipeline) {
    if (!uuid::nonzero(task.value) || (pipeline && *pipeline == 0)) {
        return Status(StatusCode::InvalidArgument, "Invalid retention scope identity");
    }
    std::lock_guard<std::mutex> lock(state->index);
    if (state->scanning || state->startup_health != StatusCode::Ok ||
        state->startup_corrupt_count != 0) {
        return Status(
            StatusCode::Unavailable, "Cannot prove Task retention baseline; inspect volume");
    }
    std::uint64_t end = 0;
    for (const auto& slot : state->slots) {
        if (slot.frame && slot.frame->sealed.task_id == task &&
            (!pipeline || slot.frame->sealed.manifest.identity.pipeline_id == *pipeline) &&
            slot.failure != StatusCode::Ok) {
            return Status(StatusCode::Unavailable, "Task contains unresolved published Data");
        }
        if (slot.entry && matches_scope(slot.entry->info.summary, task, pipeline)) {
            if (slot.failure != StatusCode::Ok) {
                return Status(StatusCode::Unavailable, "Task contains unverified Data");
            }
            if (slot.visible || slot.deleting_pending) {
                end = std::max(end, slot.entry->info.summary.recording_range.end_ns);
            }
        }
    }
    return end;
}

Result<RetentionSelection> select_retention_impl(
    const std::shared_ptr<CatalogState>& state, TaskId task, std::optional<PipelineId> pipeline,
    const RetentionPolicy& policy, std::uint64_t committed_recording_floor_ns) {
    if (!uuid::nonzero(task.value) || (pipeline && *pipeline == 0) ||
        (policy.max_duration && policy.max_duration->count() <= 0) ||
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
        selected.reserve(state->slots.size());
        {
            std::lock_guard<std::mutex> lock(state->index);
            if (state->options.volume->protection() != StatusCode::Ok) {
                return Status(state->options.volume->protection(), {});
            }
            if (state->startup_corrupt_count != 0 || state->startup_health != StatusCode::Ok) {
                return Status(StatusCode::Unavailable, "Retention baseline is not verified");
            }
            for (const auto& slot : state->slots) {
                if (slot.frame && slot.frame->sealed.task_id == task &&
                    (!pipeline || slot.frame->sealed.manifest.identity.pipeline_id == *pipeline) &&
                    slot.failure != StatusCode::Ok) {
                    return Status(
                        StatusCode::Unavailable, "Task contains unresolved published Data");
                }
                if (slot.entry && matches_scope(slot.entry->info.summary, task, pipeline) &&
                    slot.failure != StatusCode::Ok) {
                    return Status(StatusCode::Unavailable, "Task contains unverified Data");
                }
                if ((!slot.visible && !slot.deleting_pending) || !slot.entry ||
                    !matches_scope(slot.entry->info.summary, task, pipeline)) {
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

}  // namespace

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
    return recording_end_impl(state_, task, std::nullopt);
}

Result<std::uint64_t> DataCatalog::recording_end(TaskId task, PipelineId pipeline) const {
    return recording_end_impl(state_, task, pipeline);
}

Result<RetentionSelection> DataCatalog::select_retention(
    TaskId task, const RetentionPolicy& policy, std::uint64_t committed_recording_floor_ns) const {
    return select_retention_impl(state_, task, std::nullopt, policy, committed_recording_floor_ns);
}

Result<RetentionSelection> DataCatalog::select_retention(
    TaskId task, PipelineId pipeline, const RetentionPolicy& policy,
    std::uint64_t committed_recording_floor_ns) const {
    return select_retention_impl(state_, task, pipeline, policy, committed_recording_floor_ns);
}

}  // namespace rodaq::data
