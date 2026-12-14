#include "task_service_state.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../data/data_catalog.hpp"
#include "../data/volume_capacity.hpp"
#include "../uuid.hpp"
#include "identity.hpp"

namespace rodaq {
namespace {

DataImpact combine_impact(DataImpact left, DataImpact right) noexcept {
    return static_cast<DataImpact>(
        std::max(static_cast<unsigned>(left), static_cast<unsigned>(right)));
}

void commit_sealed_segment(
    const task::RunExecutionOptions& exec_opts, const std::shared_ptr<task::TaskEntry>& entry,
    const std::shared_ptr<pipeline::PipelineController>& controller,
    std::optional<data::SealedSegment>& sealed, StatusCode& failure, DataImpact& impact) {
    const auto work_id = sealed->work_id;
    const auto seg_id = sealed->segment_id;
    controller->begin_commit(sealed->files.total_physical_bytes);
    auto ack = [controller, work_id, seg_id]() noexcept {
        (void)controller->acknowledge_data(work_id, seg_id);
    };
    Result<void> committed = Status(StatusCode::ResourceExhausted, {});
    try {
        sealed->on_committed = [controller, weak_entry = std::weak_ptr<task::TaskEntry>(entry)](
                                   const DataSummary& summary) {
            controller->observe_committed(summary);
            if (auto owner = weak_entry.lock()) {
                std::lock_guard<std::mutex> lock(owner->control_mutex);
                if (!(owner->id == summary.task_id) || owner->retired) {
                    return;
                }
                // Publication is the only event that grows the process watermark;
                // an absent slot is a removed Pipeline and must not be recreated.
                for (auto& watermark : owner->retention_watermarks) {
                    if (watermark.pipeline_id == summary.pipeline_id) {
                        watermark.recording_end_ns =
                            std::max(watermark.recording_end_ns, summary.recording_range.end_ns);
                    }
                }
                owner->committed_recording_end_ns =
                    std::max(owner->committed_recording_end_ns, summary.recording_range.end_ns);
            }
        };
        committed = exec_opts.commit_with_ack(sealed, ack);
    } catch (const std::bad_alloc&) {
        // The caller still owns the handoff if the callback could not be allocated.
    } catch (...) {
        committed = Status(StatusCode::Internal, {});
    }
    if (sealed) {
        auto aborted = exec_opts.abort_sealed(*sealed);
        if (aborted.ok()) {
            ack();
        } else {
            committed = aborted.status();
        }
        sealed.reset();
    }
    if (!committed.ok()) {
        if (failure == StatusCode::Ok) {
            failure = committed.status().code();
        }
        impact = combine_impact(impact, DataImpact::PersistenceUnknown);
    }
}

void settle_pipeline_close(
    const task::RunExecutionOptions& exec_opts, const std::shared_ptr<task::TaskEntry>& entry,
    const std::shared_ptr<pipeline::PipelineController>& controller, ControlGeneration generation,
    plugin::Deadline deadline, storage::SealReason reason, StatusCode& failure, DataImpact& impact,
    std::uint64_t& max_recording_boundary) noexcept {
    try {
        (void)controller->close_admission(generation, reason);
        auto boundary = controller->recording_time_boundary();
        if (boundary.ok() && boundary.value().has_value()) {
            max_recording_boundary = std::max(max_recording_boundary, *boundary.value());
        }
        // The frozen accepted set is finite. Settle every actual handoff under
        // the original deadline, including more than two hard-limit segments.
        for (;;) {
            auto drained = controller->drain(deadline, reason, exec_opts.allocate_segment_id);
            if (!drained.ok()) {
                if (failure == StatusCode::Ok) {
                    failure = drained.status().code();
                }
                if (drained.status().code() == StatusCode::DataLoss) {
                    impact = combine_impact(impact, DataImpact::PersistenceUnknown);
                }
                break;
            }
            if (!drained.value().has_value()) {
                break;
            }
            // A failed Commit can still settle the handoff by aborting it.
            // If ownership remains outstanding, the next drain rejects it.
            commit_sealed_segment(exec_opts, entry, controller, drained.value(), failure, impact);
        }
        auto cleaned = controller->cleanup(deadline);
        if (!cleaned.ok()) {
            if (failure == StatusCode::Ok) {
                failure = cleaned.status().code();
            }
        }
        auto snap = controller->snapshot();
        if (snap.ok()) {
            // Writer confirmation alone is not final Data publication.
            // An unclosed Segment or outstanding handoff after Close cannot
            // prove that its accepted records reached persistent Data.
            if (snap.value().records.unknown != 0 ||
                (snap.value().records.accepted != 0 &&
                 (!snap.value().quiescence.segment_resources_settled ||
                  snap.value().quiescence.commit_inflight != 0))) {
                impact = combine_impact(impact, DataImpact::PersistenceUnknown);
            } else if (
                snap.value().failure != StatusCode::Ok && snap.value().records.consumed != 0) {
                impact = combine_impact(impact, DataImpact::OutputFailure);
            } else if (snap.value().records.known_unconsumed != 0) {
                impact = combine_impact(impact, DataImpact::AcceptedKnownUnconsumed);
            }
        }
    } catch (...) {
        if (failure == StatusCode::Ok) {
            failure = StatusCode::Internal;
        }
    }
}

}  // namespace

namespace task {

void RunExecution::fence(std::optional<std::uint64_t> monotonic_ns) noexcept {
    std::size_t count = 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        fenced = true;
        count = pipelines.size();
    }
    for (std::size_t index = 0; index < count; ++index) {
        std::shared_ptr<pipeline::PipelineController> controller;
        {
            std::lock_guard<std::mutex> lock(mutex);
            controller = pipelines[index].controller;
        }
        if (controller) {
            (void)controller->establish_control_fence(monotonic_ns);
        }
    }
}

bool RunExecution::resources_settled(bool own_close) {
    std::vector<RunPipeline> snapshot;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!preparation_returned || (closing && !own_close) || rotating || boundary_jobs != 0) {
            return false;
        }
        snapshot = pipelines;
    }
    for (const auto& pipe : snapshot) {
        if (!pipe.controller) {
            continue;
        }
        auto snap = pipe.controller->snapshot();
        if (!snap.ok() || !snap.value().quiescence.settled) {
            return false;
        }
    }
    return true;
}

ExecutionCondition RunExecution::condition(DesiredState desired) {
    std::vector<RunPipeline> snapshot;
    bool is_preparing = false;
    bool is_closing = false;
    bool is_degraded = false;
    bool is_protected = false;
    StatusCode fail = StatusCode::Ok;
    {
        std::lock_guard<std::mutex> lock(mutex);
        snapshot = pipelines;
        is_preparing = preparing;
        is_closing = closing;
        is_degraded = degraded;
        is_protected = volume_protected;
        fail = failure;
    }
    if (is_protected) {
        return ExecutionCondition::Protected;
    }
    if (is_closing) {
        return ExecutionCondition::Draining;
    }
    if (is_preparing) {
        return ExecutionCondition::Preparing;
    }
    bool any_open = false;
    bool any_failed = fail != StatusCode::Ok;
    bool all_settled = true;
    for (const auto& pipe : snapshot) {
        if (!pipe.controller) {
            continue;
        }
        auto snap = pipe.controller->snapshot();
        if (!snap.ok()) {
            any_failed = true;
            all_settled = false;
            continue;
        }
        if (snap.value().gate.open && !snap.value().gate.control_fence) {
            any_open = true;
        }
        if (snap.value().failure != StatusCode::Ok) {
            any_failed = true;
        }
        if (!snap.value().quiescence.settled) {
            all_settled = false;
        }
    }
    if (desired == DesiredState::Running) {
        if (any_open) {
            return (is_degraded || any_failed) ? ExecutionCondition::Degraded
                                               : ExecutionCondition::Active;
        }
        if (any_failed) {
            return all_settled ? ExecutionCondition::Failed : ExecutionCondition::Protected;
        }
        return all_settled ? ExecutionCondition::Idle : ExecutionCondition::Draining;
    }
    if (!all_settled) {
        return any_failed ? ExecutionCondition::Protected : ExecutionCondition::Draining;
    }
    return ExecutionCondition::Idle;
}

}  // namespace task

void TaskService::State::fail_operation(
    const std::shared_ptr<task::TaskEntry>& entry, std::optional<OperationId> id,
    StatusCode failure, std::shared_ptr<task::RunExecution> unstarted_prepare) noexcept {
    std::lock_guard<std::mutex> lock(entry->control_mutex);
    if (unstarted_prepare) {
        std::lock_guard<std::mutex> run_lock(unstarted_prepare->mutex);
        unstarted_prepare->preparing = false;
        unstarted_prepare->preparation_returned = true;
        unstarted_prepare->failure = failure;
        unstarted_prepare->changed.notify_all();
        if (entry->execution == unstarted_prepare && entry->current_operation &&
            entry->current_operation->operation_id == unstarted_prepare->start_operation_id) {
            entry->execution.reset();
        }
    }
    if (id && entry->current_operation && entry->current_operation->operation_id == *id &&
        !task::is_terminal(entry->current_operation->state)) {
        auto& operation = *entry->current_operation;
        if (operation.kind == OperationKind::Reset) {
            entry->data_mutation_active = false;
        } else if (operation.kind == OperationKind::Retire) {
            entry->retiring = false;
        }
        operation.state = OperationState::Failed;
        operation.terminal_at = task::control_wall_now();
        operation.status_code = failure;
        operation.failure_domain = FailureDomain::TaskControl;
        operation.retryability = Retryability::AfterConditionChange;
        entry->operations.update(operation);
    }
    publish_locked(*entry);
}

void TaskService::State::start_prepare(
    const std::shared_ptr<task::TaskEntry>& entry,
    const std::shared_ptr<task::RunExecution>& execution) noexcept {
    struct PrepareJob final : Work {
        std::shared_ptr<State> owner;
        std::shared_ptr<task::TaskEntry> entry;
        std::shared_ptr<task::RunExecution> execution;

        void run() noexcept override {
            struct ActiveGuard {
                std::atomic<std::size_t>& counter;
                ~ActiveGuard() noexcept { counter.fetch_sub(1, std::memory_order_release); }
            } active{owner->active_jobs};

            try {
                prepare();
            } catch (const std::bad_alloc&) {
                fail(StatusCode::ResourceExhausted);
            } catch (...) {
                fail(StatusCode::Internal);
            }
        }

        void fail(StatusCode code) noexcept {
            execution->fence();
            {
                std::lock_guard<std::mutex> lock(execution->mutex);
                execution->preparing = false;
                execution->preparation_returned = true;
                execution->failure = code;
                execution->changed.notify_all();
            }
            owner->fail_operation(entry, execution->start_operation_id, code);
        }

        void prepare() {
            const auto& exec_opts = *owner->options->execution;
            auto deadline = plugin::Deadline::after(exec_opts.native_timeout);
            StatusCode fail_code = StatusCode::Ok;
            std::string fail_msg;

            // 1. Resolve closed PipelineControllers from Composition.
            Result<task::RunInputs> resolved(Status(StatusCode::Internal, {}));
            if (!deadline.ok()) {
                fail_code = deadline.status().code();
            } else {
                try {
                    resolved = exec_opts.resolve(
                        execution->task_id, execution->config_version,
                        execution->control_generation, *execution->config);
                } catch (...) {
                    resolved = Status(StatusCode::Internal, "Exception in resolve");
                }
                if (!resolved.ok()) {
                    fail_code = resolved.status().code();
                    fail_msg = resolved.status().message();
                }
            }

            if (fail_code == StatusCode::Ok) {
                std::lock_guard<std::mutex> elock(execution->mutex);
                execution->pipelines = std::move(resolved.value().pipelines);
            }

            // 2. Prepare all Pipelines (Fixed Required/Optional Prepare Barrier).
            std::vector<std::optional<pipeline::PreparedPipeline>> prepared_results;
            std::vector<StatusCode> prepare_statuses;
            bool any_required_failed = false;
            bool any_optional_failed = false;
            std::size_t ready_count = 0;

            if (fail_code == StatusCode::Ok) {
                std::vector<task::RunPipeline> pipes;
                {
                    std::lock_guard<std::mutex> elock(execution->mutex);
                    pipes = execution->pipelines;
                }
                prepared_results.resize(pipes.size());
                prepare_statuses.assign(pipes.size(), StatusCode::Ok);

                for (std::size_t i = 0; i < pipes.size(); ++i) {
                    bool is_fenced = false;
                    {
                        std::lock_guard<std::mutex> elock(execution->mutex);
                        is_fenced = execution->fenced;
                    }
                    if (is_fenced) {
                        prepare_statuses[i] = StatusCode::Conflict;
                        if (pipes[i].required) {
                            any_required_failed = true;
                        }
                        continue;
                    }
                    auto res = pipes[i].controller->prepare(deadline.value());
                    if (res.ok()) {
                        prepared_results[i] = res.value();
                        prepare_statuses[i] = StatusCode::Ok;
                        ++ready_count;
                    } else {
                        prepare_statuses[i] = res.status().code();
                        if (pipes[i].required) {
                            any_required_failed = true;
                            if (fail_code == StatusCode::Ok) {
                                fail_code = res.status().code();
                                fail_msg = res.status().message();
                            }
                        } else {
                            any_optional_failed = true;
                        }
                    }
                }
                {
                    std::lock_guard<std::mutex> elock(execution->mutex);
                    for (std::size_t i = 0; i < execution->pipelines.size(); ++i) {
                        execution->pipelines[i].prepare_status = prepare_statuses[i];
                        execution->pipelines[i].active = prepared_results[i].has_value();
                    }
                }
            }

            if (fail_code == StatusCode::Ok && (any_required_failed || ready_count == 0)) {
                fail_code = StatusCode::Unavailable;
                fail_msg = "Prepare barrier failed";
            }

            Result<time::ClockSample> sample = Status(StatusCode::Unavailable, {});
            if (fail_code == StatusCode::Ok) {
                try {
                    sample = exec_opts.sample();
                } catch (const std::bad_alloc&) {
                    sample = Status(StatusCode::ResourceExhausted, {});
                } catch (...) {
                    sample = Status(StatusCode::Internal, {});
                }
            }

            // 3. Evaluate barrier under Task control lock and Open Admission if current.
            bool opened_all = false;
            bool superseded = false;
            bool need_cleanup = false;
            std::vector<std::shared_ptr<pipeline::PipelineController>> optional_failed_cleanup;

            {
                std::lock_guard<std::mutex> lock(entry->control_mutex);
                bool fenced = false;
                {
                    std::lock_guard<std::mutex> elock(execution->mutex);
                    execution->preparing = false;
                    fenced = execution->fenced;
                }
                if (entry->control_generation != execution->control_generation || fenced) {
                    superseded = true;
                    need_cleanup = true;
                } else if (fail_code == StatusCode::Ok) {
                    if (!sample.ok()) {
                        fail_code = sample.status().code();
                        need_cleanup = true;
                    } else {
                        std::lock_guard<std::mutex> elock(execution->mutex);
                        auto open_mono = sample.value().monotonic_ns;
                        for (const auto& prepared : prepared_results) {
                            if (prepared) {
                                open_mono = std::max(open_mono, prepared->prepared_monotonic);
                            }
                        }
                        for (std::size_t i = 0; i < execution->pipelines.size(); ++i) {
                            if (!prepared_results[i]) {
                                optional_failed_cleanup.push_back(
                                    execution->pipelines[i].controller);
                                continue;
                            }
                            const auto& prep = *prepared_results[i];
                            pipeline::OpenAuthorization auth{execution->task_id,
                                                             prep.pipeline_id,
                                                             prep.instance_id,
                                                             prep.control_generation,
                                                             prep.prepared_monotonic,
                                                             open_mono,
                                                             execution->recording_base_ns};
                            const auto open_res =
                                execution->pipelines[i].controller->open_admission(auth);
                            if (open_res != pipeline::GateOpenResult::Opened) {
                                execution->pipelines[i].active = false;
                                if (execution->pipelines[i].required) {
                                    fail_code = StatusCode::Conflict;
                                    need_cleanup = true;
                                    break;
                                }
                                any_optional_failed = true;
                                optional_failed_cleanup.push_back(
                                    execution->pipelines[i].controller);
                            }
                        }
                        if (!need_cleanup) {
                            execution->opened = true;
                            execution->degraded = any_optional_failed;
                            opened_all = true;
                        }
                    }
                } else {
                    need_cleanup = true;
                }

                if (opened_all) {
                    if (entry->current_operation &&
                        entry->current_operation->operation_id == execution->start_operation_id) {
                        entry->current_operation->state = any_optional_failed
                                                              ? OperationState::PartiallySucceeded
                                                              : OperationState::Succeeded;
                        entry->current_operation->terminal_at = task::control_wall_now();
                        entry->current_operation->status_code = StatusCode::Ok;
                        entry->operations.update(*entry->current_operation);
                    }
                    owner->publish_locked(*entry);
                } else if (!superseded) {
                    {
                        std::lock_guard<std::mutex> elock(execution->mutex);
                        execution->failure = fail_code;
                    }
                    if (entry->current_operation &&
                        entry->current_operation->operation_id == execution->start_operation_id) {
                        entry->current_operation->state = OperationState::Failed;
                        entry->current_operation->terminal_at = task::control_wall_now();
                        entry->current_operation->status_code = fail_code;
                        entry->current_operation->failure_domain = FailureDomain::Pipeline;
                        entry->current_operation->retryability = Retryability::AfterConditionChange;
                        entry->current_operation->diagnostic = fail_msg;
                        entry->operations.update(*entry->current_operation);
                    }
                    owner->publish_locked(*entry);
                }
            }

            // Clean up any failed optional pipelines in background.
            for (const auto& opt_ctrl : optional_failed_cleanup) {
                if (!opt_ctrl) {
                    continue;
                }
                auto clean_dl = plugin::Deadline::after(exec_opts.native_timeout);
                if (clean_dl.ok()) {
                    (void)opt_ctrl->establish_control_fence();
                    (void)opt_ctrl->close_admission(execution->control_generation);
                    (void)opt_ctrl->cleanup(clean_dl.value());
                }
            }

            // Start can be terminal while its worker still owns optional Pipeline cleanup.
            {
                std::lock_guard<std::mutex> elock(execution->mutex);
                execution->preparation_returned = true;
                execution->changed.notify_all();
            }

            if (need_cleanup) {
                execution->fence();
                if (!superseded) {
                    owner->start_close(
                        entry, execution, std::nullopt, execution->control_generation);
                }
            }
        }
    };

    try {
        active_jobs.fetch_add(1, std::memory_order_acq_rel);
        auto job = std::make_shared<PrepareJob>();
        job->owner = shared_from_this();
        job->entry = entry;
        job->execution = execution;
        auto submitted = options->execution->preparation_lane->submit(std::move(job));
        if (submitted.ok()) {
            return;
        }
        active_jobs.fetch_sub(1, std::memory_order_release);
        fail_operation(entry, execution->start_operation_id, submitted.status().code(), execution);
    } catch (const std::bad_alloc&) {
        active_jobs.fetch_sub(1, std::memory_order_release);
        fail_operation(
            entry, execution->start_operation_id, StatusCode::ResourceExhausted, execution);
    } catch (...) {
        active_jobs.fetch_sub(1, std::memory_order_release);
        fail_operation(entry, execution->start_operation_id, StatusCode::Internal, execution);
    }
}

void TaskService::State::start_close(
    const std::shared_ptr<task::TaskEntry>& entry,
    const std::shared_ptr<task::RunExecution>& execution, std::optional<OperationId> operation_id,
    ControlGeneration generation, storage::SealReason reason) noexcept {
    struct CloseJob final : Work {
        std::shared_ptr<State> owner;
        std::shared_ptr<task::TaskEntry> entry;
        std::shared_ptr<task::RunExecution> execution;
        std::optional<OperationId> operation_id;
        ControlGeneration generation{0};
        bool owns_close{false};
        storage::SealReason reason{RODAQ_SEAL_REASON_SHUTDOWN};

        void run() noexcept override {
            struct ActiveGuard {
                std::atomic<std::size_t>& counter;
                ~ActiveGuard() noexcept { counter.fetch_sub(1, std::memory_order_release); }
            } active{owner->active_jobs};

            try {
                close();
            } catch (const std::bad_alloc&) {
                release_close();
                owner->fail_operation(entry, operation_id, StatusCode::ResourceExhausted);
            } catch (...) {
                release_close();
                owner->fail_operation(entry, operation_id, StatusCode::Internal);
            }
        }

        void release_close() noexcept {
            if (owns_close) {
                std::lock_guard<std::mutex> lock(execution->mutex);
                execution->closing = false;
                owns_close = false;
                execution->changed.notify_all();
            }
        }

        void close() {
            const auto& exec_opts = *owner->options->execution;
            execution->fence();

            // Wait until Prepare and Rotation release their controllers.
            {
                std::unique_lock<std::mutex> elock(execution->mutex);
                const auto ready = [&] {
                    return !execution->closing && execution->preparation_returned &&
                           !execution->rotating && execution->boundary_jobs == 0;
                };
                if (!ready() && (!operation_id || !execution->changed.wait_for(
                                                      elock, exec_opts.native_timeout, ready))) {
                    elock.unlock();
                    owner->fail_operation(entry, operation_id, StatusCode::DeadlineExceeded);
                    return;
                }
                execution->closing = true;
                owns_close = true;
            }

            std::vector<task::RunPipeline> pipes;
            {
                std::lock_guard<std::mutex> elock(execution->mutex);
                pipes = execution->pipelines;
            }

            auto deadline = plugin::Deadline::after(exec_opts.native_timeout);
            StatusCode aggregate_failure = StatusCode::Ok;
            DataImpact aggregate_impact = DataImpact::None;
            std::uint64_t max_boundary = execution->recording_base_ns;

            if (!deadline.ok()) {
                aggregate_failure = deadline.status().code();
            } else if (pipes.size() > 1 && exec_opts.pipeline_cleanup_lane) {
                // Parallel multi-Pipeline drain/seal/commit/cleanup (IC-T04).
                struct Latch {
                    std::mutex mutex;
                    std::condition_variable done;
                    std::size_t remaining{0};
                    StatusCode failure{StatusCode::Ok};
                    DataImpact impact{DataImpact::None};
                    std::uint64_t max_boundary{0};
                };
                auto latch = std::make_shared<Latch>();
                latch->remaining = pipes.size();
                latch->max_boundary = max_boundary;

                struct PipeCloseWork final : Work {
                    std::shared_ptr<const task::RunExecutionOptions> exec_opts;
                    std::shared_ptr<task::TaskEntry> entry;
                    std::shared_ptr<pipeline::PipelineController> controller;
                    ControlGeneration generation{0};
                    plugin::Deadline deadline{plugin::Deadline::infinite()};
                    storage::SealReason reason{RODAQ_SEAL_REASON_SHUTDOWN};
                    std::shared_ptr<Latch> latch;

                    void run() noexcept override {
                        StatusCode local_fail = StatusCode::Ok;
                        DataImpact local_impact = DataImpact::None;
                        std::uint64_t local_boundary = 0;
                        if (controller) {
                            settle_pipeline_close(
                                *exec_opts, entry, controller, generation, deadline, reason,
                                local_fail, local_impact, local_boundary);
                        }
                        std::lock_guard<std::mutex> lock(latch->mutex);
                        if (local_fail != StatusCode::Ok && latch->failure == StatusCode::Ok) {
                            latch->failure = local_fail;
                        }
                        latch->impact = combine_impact(latch->impact, local_impact);
                        latch->max_boundary = std::max(latch->max_boundary, local_boundary);
                        if (--latch->remaining == 0) {
                            latch->done.notify_all();
                        }
                    }
                };

                // Allocate every child before admitting any work.
                std::vector<std::shared_ptr<PipeCloseWork>> children;
                children.reserve(pipes.size());
                for (const auto& pipe : pipes) {
                    auto sub = std::make_shared<PipeCloseWork>();
                    sub->exec_opts = owner->options->execution;
                    sub->entry = entry;
                    sub->controller = pipe.controller;
                    sub->generation = generation;
                    sub->reason = reason;
                    sub->deadline = deadline.value();
                    sub->latch = latch;
                    children.push_back(std::move(sub));
                }
                std::size_t submitted_count = 0;
                for (const auto& sub : children) {
                    auto queued = exec_opts.pipeline_cleanup_lane->submit(sub);
                    if (!queued.ok()) {
                        if (sub->controller) {
                            settle_pipeline_close(
                                exec_opts, entry, sub->controller, generation, deadline.value(),
                                reason, aggregate_failure, aggregate_impact, max_boundary);
                        }
                        std::lock_guard<std::mutex> lock(latch->mutex);
                        if (--latch->remaining == 0) {
                            latch->done.notify_all();
                        }
                    } else {
                        ++submitted_count;
                    }
                }
                if (submitted_count > 0) {
                    std::unique_lock<std::mutex> lock(latch->mutex);
                    if (!latch->done.wait_for(lock, exec_opts.native_timeout * 2, [&] {
                            return latch->remaining == 0;
                        })) {
                        if (aggregate_failure == StatusCode::Ok) {
                            aggregate_failure = StatusCode::DeadlineExceeded;
                        }
                        // Settle the observer, retaining the Close owner until every child returns.
                        lock.unlock();
                        owner->fail_operation(entry, operation_id, aggregate_failure);
                        lock.lock();
                        latch->done.wait(lock, [&] { return latch->remaining == 0; });
                    }
                    if (latch->failure != StatusCode::Ok && aggregate_failure == StatusCode::Ok) {
                        aggregate_failure = latch->failure;
                    }
                    aggregate_impact = combine_impact(aggregate_impact, latch->impact);
                    max_boundary = std::max(max_boundary, latch->max_boundary);
                }
            } else {
                for (const auto& pipe : pipes) {
                    if (pipe.controller) {
                        settle_pipeline_close(
                            exec_opts, entry, pipe.controller, generation, deadline.value(), reason,
                            aggregate_failure, aggregate_impact, max_boundary);
                    }
                }
            }

            bool timeline_verified = true;
            for (const auto& pipe : pipes) {
                if (pipe.controller) {
                    const auto boundary = pipe.controller->recording_time_boundary();
                    if (!boundary.ok()) {
                        timeline_verified = false;
                        if (aggregate_failure == StatusCode::Ok) {
                            aggregate_failure = boundary.status().code();
                        }
                    }
                }
            }
            std::lock_guard<std::mutex> lock(entry->control_mutex);
            if (!timeline_verified) {
                entry->retention_baseline_verified = false;
            }
            {
                std::lock_guard<std::mutex> elock(execution->mutex);
                if (aggregate_failure != StatusCode::Ok && execution->failure == StatusCode::Ok) {
                    execution->failure = aggregate_failure;
                }
                execution->data_impact = combine_impact(execution->data_impact, aggregate_impact);
                aggregate_impact = execution->data_impact;
            }
            const bool settled = execution->resources_settled(true);
            release_close();
            if (entry->execution == execution) {
                entry->last_data_impact = combine_impact(entry->last_data_impact, aggregate_impact);
                if (settled) {
                    entry->recording_base_ns = std::max(entry->recording_base_ns, max_boundary);
                    entry->execution.reset();
                }
            }
            if (aggregate_failure == StatusCode::Ok && aggregate_impact != DataImpact::None) {
                aggregate_failure = StatusCode::DataLoss;
            }
            if (operation_id && entry->current_operation &&
                entry->current_operation->operation_id == *operation_id &&
                task::is_terminal(entry->current_operation->state)) {
                entry->current_operation->data_impact =
                    combine_impact(entry->current_operation->data_impact, aggregate_impact);
                entry->operations.update(*entry->current_operation);
            }
            if (operation_id && entry->current_operation &&
                entry->current_operation->operation_id == *operation_id &&
                !task::is_terminal(entry->current_operation->state)) {
                entry->current_operation->terminal_at = task::control_wall_now();
                entry->current_operation->data_impact =
                    combine_impact(entry->current_operation->data_impact, aggregate_impact);
                if (aggregate_failure == StatusCode::Ok && settled) {
                    entry->current_operation->state = OperationState::Succeeded;
                    entry->current_operation->status_code = StatusCode::Ok;
                } else if (
                    settled && (aggregate_impact == DataImpact::AcceptedKnownUnconsumed ||
                                aggregate_impact == DataImpact::OutputFailure)) {
                    entry->current_operation->state = OperationState::PartiallySucceeded;
                    entry->current_operation->status_code = aggregate_failure;
                } else {
                    entry->current_operation->state = OperationState::Failed;
                    entry->current_operation->status_code = aggregate_failure != StatusCode::Ok
                                                                ? aggregate_failure
                                                                : StatusCode::Unavailable;
                    entry->current_operation->failure_domain = FailureDomain::Pipeline;
                    entry->current_operation->retryability = Retryability::AfterProcessRestart;
                }
                entry->operations.update(*entry->current_operation);
            }
            owner->publish_locked(*entry);
        }
    };

    try {
        active_jobs.fetch_add(1, std::memory_order_acq_rel);
        auto job = std::make_shared<CloseJob>();
        job->owner = shared_from_this();
        job->entry = entry;
        job->execution = execution;
        job->operation_id = operation_id;
        job->generation = generation;
        job->reason = reason;
        auto submitted = options->execution->cleanup_lane->submit(std::move(job));
        if (submitted.ok()) {
            return;
        }
        active_jobs.fetch_sub(1, std::memory_order_release);
        fail_operation(entry, operation_id, submitted.status().code());
    } catch (const std::bad_alloc&) {
        active_jobs.fetch_sub(1, std::memory_order_release);
        fail_operation(entry, operation_id, StatusCode::ResourceExhausted);
    } catch (...) {
        active_jobs.fetch_sub(1, std::memory_order_release);
        fail_operation(entry, operation_id, StatusCode::Internal);
    }
}

void TaskService::State::start_reset(
    const std::shared_ptr<task::TaskEntry>& entry, OperationId operation_id,
    ControlGeneration generation) noexcept {
    struct ResetJob final : Work {
        std::shared_ptr<State> owner;
        std::shared_ptr<task::TaskEntry> entry;
        OperationId operation_id;
        ControlGeneration generation{0};

        void run() noexcept override {
            struct ActiveGuard {
                std::atomic<std::size_t>& counter;
                ~ActiveGuard() noexcept { counter.fetch_sub(1, std::memory_order_release); }
            } active{owner->active_jobs};

            const auto& data = owner->options->execution->data;
            StatusCode fail = StatusCode::Ok;
            std::size_t deleted_count = 0;
            std::size_t failed_count = 0;
            std::string diagnostic;
            const auto remember = [&](StatusCode code, std::string_view message) noexcept {
                if (fail != StatusCode::Ok) {
                    return;
                }
                fail = code;
                try {
                    diagnostic.assign(message.substr(0, 512));
                } catch (...) {
                    // Preserve the first status even if diagnostic allocation fails.
                }
            };

            try {
                if (!task::wait_maintenance(
                        *entry, std::chrono::steady_clock::now() +
                                    owner->options->execution->native_timeout)) {
                    remember(
                        StatusCode::DeadlineExceeded,
                        "Reset waiting for previous maintenance timed out");
                    ++failed_count;
                } else if (!data.reset_targets || !data.delete_for_reset) {
                    remember(StatusCode::Unavailable, "Reset backend unavailable");
                } else {
                    auto targets = data.reset_targets(entry->id);
                    if (!targets.ok()) {
                        remember(
                            targets.status().code(), targets.status().message().empty()
                                                         ? "Reset target selection failed"
                                                         : targets.status().message());
                    } else {
                        const auto deadline = std::chrono::steady_clock::now() +
                                              owner->options->execution->native_timeout;
                        for (const auto id : targets.value()) {
                            auto res = data.delete_for_reset(id, deadline);
                            if (res.ok() || res.status().code() == StatusCode::NotFound) {
                                ++deleted_count;
                            } else {
                                ++failed_count;
                                remember(
                                    res.status().code(), res.status().message().empty()
                                                             ? "Reset target deletion failed"
                                                             : res.status().message());
                            }
                        }
                    }
                }
            } catch (const std::bad_alloc&) {
                remember(StatusCode::ResourceExhausted, "Reset resource exhausted");
                ++failed_count;
            } catch (...) {
                remember(StatusCode::Internal, "Reset internal failure");
                ++failed_count;
            }

            std::lock_guard<std::mutex> lock(entry->control_mutex);
            entry->data_mutation_active = false;
            if (entry->current_operation &&
                entry->current_operation->operation_id == operation_id &&
                !task::is_terminal(entry->current_operation->state)) {
                entry->current_operation->terminal_at = task::control_wall_now();
                entry->current_operation->data_impact = DataImpact::None;
                entry->current_operation->diagnostic = std::move(diagnostic);
                if (fail == StatusCode::Ok && failed_count == 0) {
                    entry->recording_base_ns = 0;
                    entry->committed_recording_end_ns = 0;
                    for (auto& watermark : entry->retention_watermarks) {
                        watermark.recording_end_ns = 0;
                        watermark.verified = true;
                    }
                    entry->retention_baseline_verified = true;
                    entry->last_data_impact = DataImpact::None;
                    entry->current_operation->state = OperationState::Succeeded;
                    entry->current_operation->status_code = StatusCode::Ok;
                } else if (deleted_count > 0 && failed_count > 0) {
                    entry->current_operation->state = OperationState::PartiallySucceeded;
                    entry->current_operation->status_code = fail;
                    entry->current_operation->failure_domain = FailureDomain::Volume;
                    entry->current_operation->retryability = Retryability::AfterConditionChange;
                } else {
                    entry->current_operation->state = OperationState::Failed;
                    entry->current_operation->status_code =
                        fail != StatusCode::Ok ? fail : StatusCode::Unavailable;
                    entry->current_operation->failure_domain = FailureDomain::Volume;
                    entry->current_operation->retryability = Retryability::AfterConditionChange;
                }
                entry->operations.update(*entry->current_operation);
            }
            owner->publish_locked(*entry);
        }
    };

    try {
        active_jobs.fetch_add(1, std::memory_order_acq_rel);
        auto job = std::make_shared<ResetJob>();
        job->owner = shared_from_this();
        job->entry = entry;
        job->operation_id = operation_id;
        job->generation = generation;
        auto submitted = options->execution->cleanup_lane->submit(std::move(job));
        if (submitted.ok()) {
            return;
        }
        active_jobs.fetch_sub(1, std::memory_order_release);
        fail_operation(entry, operation_id, submitted.status().code());
    } catch (const std::bad_alloc&) {
        active_jobs.fetch_sub(1, std::memory_order_release);
        fail_operation(entry, operation_id, StatusCode::ResourceExhausted);
    } catch (...) {
        active_jobs.fetch_sub(1, std::memory_order_release);
        fail_operation(entry, operation_id, StatusCode::Internal);
    }
}

void TaskService::State::start_retire(
    const std::shared_ptr<task::TaskEntry>& entry, OperationId operation_id,
    ControlGeneration generation) noexcept {
    struct RetireJob final : Work {
        std::shared_ptr<State> owner;
        std::shared_ptr<task::TaskEntry> entry;
        OperationId operation_id;
        ControlGeneration generation{0};

        void run() noexcept override {
            struct ActiveGuard {
                std::atomic<std::size_t>& counter;
                ~ActiveGuard() noexcept { counter.fetch_sub(1, std::memory_order_release); }
            } active{owner->active_jobs};

            const auto& exec_opts = *owner->options->execution;
            StatusCode fail = StatusCode::Ok;
            try {
                if (!task::wait_maintenance(
                        *entry, std::chrono::steady_clock::now() + exec_opts.native_timeout)) {
                    fail = StatusCode::DeadlineExceeded;
                } else if (!exec_opts.data.retire_eligible) {
                    fail = StatusCode::Unavailable;
                } else {
                    auto eligible = exec_opts.data.retire_eligible(entry->id);
                    if (!eligible.ok()) {
                        fail = eligible.status().code();
                    } else if (!eligible.value()) {
                        fail = StatusCode::Conflict;
                    }
                }
                if (fail == StatusCode::Ok) {
                    std::lock_guard<std::mutex> slock(owner->store_mutex);
                    auto removed = owner->store->remove_task(entry->id);
                    if (!removed.ok()) {
                        fail = removed.status().code();
                    }
                }
            } catch (const std::bad_alloc&) {
                fail = StatusCode::ResourceExhausted;
            } catch (...) {
                fail = StatusCode::Internal;
            }

            if (fail == StatusCode::Ok) {
                {
                    std::lock_guard<std::mutex> lock(entry->control_mutex);
                    entry->retiring = false;
                    entry->retired = true;
                    if (entry->current_operation &&
                        entry->current_operation->operation_id == operation_id) {
                        entry->current_operation->state = OperationState::Succeeded;
                        entry->current_operation->terminal_at = task::control_wall_now();
                        entry->current_operation->status_code = StatusCode::Ok;
                        entry->operations.update(*entry->current_operation);
                    }
                    owner->publish_locked(*entry);
                }
                {
                    std::lock_guard<std::mutex> clock(owner->catalog_mutex);
                    owner->entries.erase(
                        std::remove(owner->entries.begin(), owner->entries.end(), entry),
                        owner->entries.end());
                }
                // Release per-Task Writer lane slice (IC-T01).
                if (exec_opts.release_task_resources) {
                    exec_opts.release_task_resources(entry->id);
                }
            } else {
                std::lock_guard<std::mutex> lock(entry->control_mutex);
                entry->retiring = false;
                if (entry->current_operation &&
                    entry->current_operation->operation_id == operation_id) {
                    entry->current_operation->state = OperationState::Failed;
                    entry->current_operation->terminal_at = task::control_wall_now();
                    entry->current_operation->status_code = fail;
                    entry->current_operation->failure_domain = FailureDomain::TaskControl;
                    entry->current_operation->retryability = Retryability::AfterConditionChange;
                    entry->operations.update(*entry->current_operation);
                }
                owner->publish_locked(*entry);
            }
        }
    };

    try {
        active_jobs.fetch_add(1, std::memory_order_acq_rel);
        auto job = std::make_shared<RetireJob>();
        job->owner = shared_from_this();
        job->entry = entry;
        job->operation_id = operation_id;
        job->generation = generation;
        auto submitted = options->execution->cleanup_lane->submit(std::move(job));
        if (submitted.ok()) {
            return;
        }
        active_jobs.fetch_sub(1, std::memory_order_release);
        fail_operation(entry, operation_id, submitted.status().code());
    } catch (const std::bad_alloc&) {
        active_jobs.fetch_sub(1, std::memory_order_release);
        fail_operation(entry, operation_id, StatusCode::ResourceExhausted);
    } catch (...) {
        active_jobs.fetch_sub(1, std::memory_order_release);
        fail_operation(entry, operation_id, StatusCode::Internal);
    }
}

Result<void> TaskService::close_admission() {
    state_->accepting.store(false, std::memory_order_release);
    std::vector<std::shared_ptr<task::TaskEntry>> snapshot;
    {
        std::lock_guard<std::mutex> lock(state_->catalog_mutex);
        snapshot = state_->entries;
    }
    for (const auto& entry : snapshot) {
        std::shared_ptr<task::RunExecution> exec;
        {
            std::lock_guard<std::mutex> lock(entry->control_mutex);
            exec = entry->execution;
        }
        if (exec) {
            exec->fence();
        }
    }
    return {};
}

Result<void> TaskService::drain_shutdown(bool pending_only) {
    std::vector<std::shared_ptr<task::TaskEntry>> snapshot;
    {
        std::lock_guard<std::mutex> lock(state_->catalog_mutex);
        snapshot = state_->entries;
    }
    for (const auto& entry : snapshot) {
        std::shared_ptr<task::RunExecution> exec;
        ControlGeneration gen = 0;
        storage::SealReason reason = RODAQ_SEAL_REASON_SHUTDOWN;
        {
            std::lock_guard<std::mutex> lock(entry->control_mutex);
            if (!entry->execution) {
                continue;
            }
            std::lock_guard<std::mutex> elock(entry->execution->mutex);
            if (pending_only && !entry->execution->fenced) {
                continue;
            }
            if (entry->execution->closing) {
                continue;
            }
            exec = entry->execution;
            gen = entry->control_generation;
            // Observation may enqueue cleanup before an accepted lifecycle
            // worker starts. Its retry must preserve that control's real reason.
            if (entry->current_operation && entry->current_operation->control_generation == gen) {
                if (entry->current_operation->kind == OperationKind::Pause) {
                    reason = RODAQ_SEAL_REASON_PAUSE;
                } else if (entry->current_operation->kind == OperationKind::Stop) {
                    reason = RODAQ_SEAL_REASON_STOP;
                }
            }
        }
        if (exec) {
            exec->fence();
            state_->start_close(entry, exec, std::nullopt, gen, reason);
        }
    }
    return {};
}

bool TaskService::shutdown_settled() const {
    if (state_->requests.load(std::memory_order_acquire) != 0 ||
        state_->active_jobs.load(std::memory_order_acquire) != 0) {
        return false;
    }
    std::vector<std::shared_ptr<task::TaskEntry>> snapshot;
    {
        std::lock_guard<std::mutex> lock(state_->catalog_mutex);
        snapshot = state_->entries;
    }
    for (const auto& entry : snapshot) {
        std::lock_guard<std::mutex> lock(entry->control_mutex);
        if (entry->configuring || entry->data_mutation_active || entry->retiring) {
            return false;
        }
        if (entry->execution && !entry->execution->resources_settled()) {
            return false;
        }
    }
    return true;
}

Result<void> TaskService::refresh_execution_facts(
    bool protect, std::optional<std::uint64_t> fence_monotonic_ns) {
    std::vector<std::shared_ptr<task::TaskEntry>> snapshot;
    {
        std::lock_guard<std::mutex> lock(state_->catalog_mutex);
        snapshot = state_->entries;
    }
    for (const auto& entry : snapshot) {
        std::shared_ptr<task::RunExecution> exec;
        {
            std::lock_guard<std::mutex> lock(entry->control_mutex);
            exec = entry->execution;
            if (protect && exec) {
                std::lock_guard<std::mutex> elock(exec->mutex);
                exec->volume_protected = true;
            }
        }
        if (protect && exec) {
            exec->fence(fence_monotonic_ns);
        }
        std::lock_guard<std::mutex> lock(entry->control_mutex);
        if (entry->execution && entry->execution->resources_settled() &&
            entry->desired_state != DesiredState::Running) {
            entry->execution.reset();
        }
        state_->publish_locked(*entry);
    }
    return {};
}

Result<OperationId> TaskService::trigger_boundary(
    TaskId task_id, const BoundaryRequest& boundary, const RequestIdentity& request,
    const ControlPrecondition& precondition) {
    auto slot = state_->enter_request();
    if (!slot.ok()) {
        return slot.status();
    }
    auto valid = task::validate_request_identity(request);
    if (!valid.ok()) {
        return valid.status();
    }
    if (!uuid::nonzero(task_id.value) || boundary.pipeline_id == 0) {
        return Status(StatusCode::InvalidArgument, {});
    }
    constexpr std::size_t kMaxBoundaryMetadataBytes = 64U * 1024U;
    if (boundary.metadata_json.size() > kMaxBoundaryMetadataBytes ||
        boundary.metadata_format.size() > kMaxBoundaryMetadataBytes) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    storage::BoundaryAction action = 0;
    switch (boundary.action) {
        case BoundaryAction::BeginUnit:
            action = RODAQ_BOUNDARY_BEGIN_UNIT;
            break;
        case BoundaryAction::FinishUnit:
            action = RODAQ_BOUNDARY_FINISH_UNIT;
            break;
        case BoundaryAction::DiscardUnit:
            action = RODAQ_BOUNDARY_DISCARD_UNIT;
            break;
        default:
            return Status(StatusCode::InvalidArgument, {});
    }
    auto metadata = data::normalize_descriptor_metadata(
        boundary.metadata_format, boundary.metadata_json, kMaxBoundaryMetadataBytes);
    if (!metadata.ok()) {
        return metadata.status();
    }
    auto entry = state_->find(task_id);
    if (!entry) {
        return Status(StatusCode::NotFound, {});
    }
    if (!state_->options->execution || !state_->options->execution->cleanup_lane) {
        return Status(StatusCode::Unavailable, {});
    }
    struct BoundaryJob final : Work {
        std::shared_ptr<State> owner;
        std::shared_ptr<task::TaskEntry> entry;
        std::shared_ptr<task::RunExecution> execution;
        std::shared_ptr<pipeline::ControlReply<pipeline::BoundaryControlOutcome>> reply;
        std::shared_ptr<pipeline::PipelineController> controller;
        OperationSnapshot operation;
        plugin::Deadline deadline{plugin::Deadline::infinite()};

        void finish(const Result<pipeline::BoundaryControlOutcome>& result) noexcept {
            std::lock_guard<std::mutex> lock(entry->control_mutex);
            operation.state = result.ok() ? OperationState::Succeeded : OperationState::Failed;
            operation.terminal_at = task::control_wall_now();
            operation.status_code = result.ok() ? StatusCode::Ok : result.status().code();
            if (!result.ok()) {
                operation.failure_domain = FailureDomain::Storage;
                operation.retryability = Retryability::AfterConditionChange;
                if (!reply->dispatched()) {
                    operation.failure_domain = FailureDomain::TaskControl;
                } else if (
                    operation.status_code != StatusCode::InvalidState &&
                    operation.status_code != StatusCode::NotFound) {
                    operation.data_impact = DataImpact::PersistenceUnknown;
                    operation.retryability = Retryability::ManualRecoveryRequired;
                }
            }
            // Recording facts outlive the Operation that observed them. A
            // superseding lifecycle still settles this same Instance's impact.
            if (operation.data_impact != DataImpact::None) {
                std::lock_guard<std::mutex> execution_lock(execution->mutex);
                execution->data_impact =
                    combine_impact(execution->data_impact, operation.data_impact);
            }
            const bool owns_instance = entry->execution == execution;
            if (owns_instance) {
                entry->last_data_impact =
                    combine_impact(entry->last_data_impact, operation.data_impact);
            }
            const bool publish_impact = owns_instance && operation.data_impact != DataImpact::None;
            const bool updated = entry->operations.update_if_pending(operation);
            const bool owns_operation =
                updated && entry->control_generation == operation.control_generation &&
                entry->current_operation &&
                entry->current_operation->operation_id == operation.operation_id;
            if (owns_operation) {
                entry->current_operation = std::move(operation);
            }
            if (owns_operation || publish_impact) {
                owner->publish_locked(*entry);
            }
        }

        void run() noexcept override {
            struct ActualOwner {
                BoundaryJob& job;
                ~ActualOwner() noexcept {
                    {
                        std::lock_guard<std::mutex> lock(job.execution->mutex);
                        --job.execution->boundary_jobs;
                        job.execution->changed.notify_all();
                    }
                    job.owner->active_jobs.fetch_sub(1, std::memory_order_release);
                }
            } actual{*this};
            try {
                auto result = reply->wait(deadline);
                if (!result.ok() && result.status().code() == StatusCode::DeadlineExceeded &&
                    !reply->cancel_undispatched(Status(StatusCode::DeadlineExceeded, {})) &&
                    !reply->settled()) {
                    (void)controller->establish_control_fence();
                    std::lock_guard<std::mutex> lock(execution->mutex);
                    if (execution->failure == StatusCode::Ok) {
                        execution->failure = StatusCode::DeadlineExceeded;
                    }
                }
                finish(result);
                // Observer expiry does not return native execution capacity or
                // the admitted command's owner. Actual completion alone does.
                if (!reply->settled()) {
                    (void)reply->wait(plugin::Deadline::infinite());
                }
            } catch (...) {
                finish(Status(StatusCode::Internal, {}));
                (void)reply->wait(plugin::Deadline::infinite());
            }
        }
    };
    try {
        BoundaryRequest normalized = boundary;
        normalized.metadata_json = std::move(metadata.value());
        task::RequestSignature signature{
            OperationKind::TriggerBoundary, precondition, {}, normalized};
        const auto now = task::control_wall_now();
        std::lock_guard<std::mutex> lock(entry->control_mutex);
        auto replay = entry->operations.find_request(request.request_key, signature, now);
        if (replay.ok() || replay.status().code() != StatusCode::NotFound) {
            return replay;
        }
        if (entry->retired) {
            return Status(StatusCode::NotFound, {});
        }
        if (precondition.has_expected_control_generation &&
            precondition.expected_control_generation != entry->control_generation) {
            return Status(StatusCode::Conflict, "Stale control_generation");
        }
        if (entry->configuring || entry->data_mutation_active || entry->retiring ||
            entry->config_authority != task::ConfigAuthority::Known ||
            entry->desired_state != DesiredState::Running || !entry->execution) {
            return Status(StatusCode::InvalidState, {});
        }
        auto execution = entry->execution;
        const auto condition = execution->condition(entry->desired_state);
        if (condition != ExecutionCondition::Active && condition != ExecutionCondition::Degraded) {
            return Status(StatusCode::InvalidState, {});
        }
        std::unique_lock<std::mutex> execution_lock(execution->mutex);
        if (!execution->opened || execution->fenced || execution->closing || execution->rotating ||
            execution->failure != StatusCode::Ok) {
            return Status(StatusCode::InvalidState, {});
        }
        std::shared_ptr<pipeline::PipelineController> target;
        for (const auto& pipe : execution->pipelines) {
            if (pipe.active && pipe.controller) {
                auto snapshot = pipe.controller->snapshot();
                if (!snapshot.ok()) {
                    return snapshot.status();
                }
                if (snapshot->identity.pipeline_id == normalized.pipeline_id) {
                    if (target ||
                        snapshot->identity.control_generation != execution->control_generation) {
                        return Status(StatusCode::Conflict, {});
                    }
                    if (!snapshot->gate.open || snapshot->failure != StatusCode::Ok) {
                        return Status(StatusCode::InvalidState, {});
                    }
                    target = pipe.controller;
                }
            }
        }
        if (!target) {
            return Status(StatusCode::NotFound, "Boundary target is not active");
        }
        auto reservation = target->reserve_boundary_control();
        if (!reservation.ok()) {
            return reservation.status();
        }
        auto deadline = plugin::Deadline::after(state_->options->execution->native_timeout);
        auto id = task::new_operation_id();
        if (!deadline.ok() || !id.ok()) {
            return deadline.ok() ? id.status() : deadline.status();
        }
        OperationSnapshot op;
        op.operation_id = id.value();
        op.kind = OperationKind::TriggerBoundary;
        op.state = OperationState::InProgress;
        op.control_generation = entry->control_generation;
        op.accepted_at = now;
        op.boundary_target = BoundaryTarget{normalized.pipeline_id, normalized.action};
        auto history = entry->operations;
        auto recorded = history.record(request.request_key, signature, op, now);
        if (!recorded.ok()) {
            return recorded.status();
        }
        auto job = std::make_shared<BoundaryJob>();
        job->owner = state_;
        job->entry = entry;
        job->execution = execution;
        job->controller = target;
        job->operation = op;
        job->deadline = deadline.value();
        job->reply = std::make_shared<pipeline::ControlReply<pipeline::BoundaryControlOutcome>>();
        pipeline::BoundaryControlItem command{
            action,
            std::move(normalized.metadata_format),
            std::move(normalized.metadata_json),
            deadline.value(),
            execution->control_generation,
            job->reply,
            {}};
        command.publish = [options = state_->options->execution, owner = state_, entry, execution,
                           target](data::SealedSegment work) -> Result<DataId> {
            const auto segment_id = work.segment_id;
            std::optional<data::SealedSegment> sealed(std::move(work));
            StatusCode failure = StatusCode::Ok;
            DataImpact impact = DataImpact::None;
            commit_sealed_segment(*options, entry, target, sealed, failure, impact);
            if (impact != DataImpact::None) {
                // Match Rotation Commit: retain the actual Data outcome before
                // Operation completion, including a superseded/late observer.
                {
                    std::lock_guard<std::mutex> lock(execution->mutex);
                    execution->data_impact = combine_impact(execution->data_impact, impact);
                }
                std::lock_guard<std::mutex> lock(entry->control_mutex);
                if (entry->execution == execution) {
                    entry->last_data_impact = combine_impact(entry->last_data_impact, impact);
                    owner->publish_locked(*entry);
                }
            }
            if (failure != StatusCode::Ok) {
                return Status(failure, {});
            }
            auto observed = target->snapshot();
            if (!observed.ok()) {
                return observed.status();
            }
            if (!observed->last_committed_data ||
                observed->last_committed_data->value != segment_id) {
                return Status(StatusCode::Internal, "Missing Boundary Publication fact");
            }
            return *observed->last_committed_data;
        };
        ++execution->boundary_jobs;
        state_->active_jobs.fetch_add(1, std::memory_order_release);
        auto submitted = state_->options->execution->cleanup_lane->submit(job);
        if (!submitted.ok()) {
            --execution->boundary_jobs;
            state_->active_jobs.fetch_sub(1, std::memory_order_release);
            return submitted.status();
        }
        auto published =
            target->publish_boundary(std::move(reservation.value()), std::move(command));
        if (!published.ok()) {
            job->reply->complete(published.status());
            return published.status();
        }
        entry->operations.swap(history);
        entry->current_operation = op;
        execution_lock.unlock();
        state_->publish_locked(*entry);
        return id.value();
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<void> TaskService::schedule_rotation(std::uint64_t now_monotonic) {
    if (!state_->options->execution || !state_->options->execution->allocate_segment_id) {
        return {};
    }
    std::vector<std::shared_ptr<task::TaskEntry>> snapshot;
    {
        std::lock_guard<std::mutex> lock(state_->catalog_mutex);
        snapshot = state_->entries;
    }
    for (const auto& entry : snapshot) {
        std::shared_ptr<task::RunExecution> exec;
        {
            std::lock_guard<std::mutex> lock(entry->control_mutex);
            if (entry->desired_state != DesiredState::Running || !entry->execution) {
                continue;
            }
            exec = entry->execution;
        }
        bool due = false;
        {
            std::lock_guard<std::mutex> elock(exec->mutex);
            if (!exec->opened || exec->fenced || exec->closing || exec->rotating) {
                continue;
            }
            for (const auto& pipe : exec->pipelines) {
                if (!pipe.active || !pipe.controller) {
                    continue;
                }
                (void)pipe.controller->maintenance(now_monotonic);
                auto check = pipe.controller->rotation_due(now_monotonic);
                if (check.ok() && check.value() &&
                    (exec->boundary_jobs == 0 || pipe.controller->input_cut_required())) {
                    due = true;
                    break;
                }
            }
            if (due) {
                exec->rotating = true;
            }
        }
        if (!due) {
            continue;
        }

        struct RotateJob final : Work {
            std::shared_ptr<State> owner;
            std::shared_ptr<task::TaskEntry> entry;
            std::shared_ptr<task::RunExecution> execution;
            std::uint64_t now_monotonic{0};

            void run() noexcept override {
                struct ActiveGuard {
                    std::atomic<std::size_t>& counter;
                    std::shared_ptr<task::RunExecution> exec;
                    ~ActiveGuard() noexcept {
                        {
                            std::lock_guard<std::mutex> elock(exec->mutex);
                            exec->rotating = false;
                            exec->changed.notify_all();
                        }
                        counter.fetch_sub(1, std::memory_order_release);
                    }
                } guard{owner->active_jobs, execution};

                try {
                    rotate();
                } catch (const std::bad_alloc&) {
                    protect(StatusCode::ResourceExhausted);
                } catch (...) {
                    protect(StatusCode::Internal);
                }
            }

            void protect(StatusCode code) noexcept {
                execution->fence();
                {
                    std::lock_guard<std::mutex> lock(execution->mutex);
                    execution->failure = code;
                }
                std::lock_guard<std::mutex> lock(entry->control_mutex);
                if (entry->execution == execution) {
                    owner->publish_locked(*entry);
                }
            }

            void rotate() {
                const auto& exec_opts = *owner->options->execution;
                std::vector<task::RunPipeline> pipes;
                {
                    std::lock_guard<std::mutex> elock(execution->mutex);
                    pipes = execution->pipelines;
                }
                for (const auto& pipe : pipes) {
                    if (!pipe.active || !pipe.controller) {
                        continue;
                    }
                    auto check = pipe.controller->rotation_due(now_monotonic);
                    if (!check.ok() || !check.value()) {
                        continue;
                    }
                    // A post-cut retry must complete the already-reserved
                    // successor, not allocate a different Segment identity.
                    auto facts = pipe.controller->snapshot();
                    if (!facts.ok()) {
                        continue;
                    }
                    const auto pending = facts.value().successor_segment_id;
                    auto next_id = pending != 0 ? Result<std::uint64_t>(pending)
                                                : exec_opts.allocate_segment_id();
                    if (!next_id.ok()) {
                        continue;
                    }
                    auto dl = plugin::Deadline::after(exec_opts.native_timeout);
                    if (!dl.ok()) {
                        continue;
                    }
                    auto rotated = pipe.controller->rotate(
                        next_id.value(), dl.value(),
                        pipeline::PipelineController::RotationTrigger::Scheduled);
                    if (rotated.ok() && rotated.value().has_value()) {
                        StatusCode fail = StatusCode::Ok;
                        DataImpact impact = DataImpact::None;
                        commit_sealed_segment(
                            exec_opts, entry, pipe.controller, rotated.value(), fail, impact);
                        if (impact != DataImpact::None) {
                            // Preserve failed rotated Data in this Instance's final
                            // Pause/Stop settlement, not only its published Task summary.
                            {
                                std::lock_guard<std::mutex> lock(execution->mutex);
                                execution->data_impact =
                                    combine_impact(execution->data_impact, impact);
                            }
                            std::lock_guard<std::mutex> lock(entry->control_mutex);
                            if (entry->execution == execution) {
                                entry->last_data_impact =
                                    combine_impact(entry->last_data_impact, impact);
                            }
                        }
                    }
                }
                std::lock_guard<std::mutex> lock(entry->control_mutex);
                owner->publish_locked(*entry);
            }
        };

        try {
            state_->active_jobs.fetch_add(1, std::memory_order_acq_rel);
            auto job = std::make_shared<RotateJob>();
            job->owner = state_;
            job->entry = entry;
            job->execution = exec;
            job->now_monotonic = now_monotonic;
            auto submitted = state_->options->execution->preparation_lane->submit(std::move(job));
            if (!submitted.ok()) {
                std::lock_guard<std::mutex> elock(exec->mutex);
                exec->rotating = false;
                exec->changed.notify_all();
                state_->active_jobs.fetch_sub(1, std::memory_order_release);
            }
        } catch (...) {
            std::lock_guard<std::mutex> elock(exec->mutex);
            exec->rotating = false;
            exec->changed.notify_all();
            state_->active_jobs.fetch_sub(1, std::memory_order_release);
        }
    }
    return {};
}

Result<void> TaskService::reconcile_volume(
    data::VolumeSpaceCondition condition, std::uint64_t now_monotonic) {
    const bool stopped = condition == data::VolumeSpaceCondition::Stopped ||
                         condition == data::VolumeSpaceCondition::Unknown;
    if (!stopped) {
        return {};
    }
    (void)refresh_execution_facts(true, now_monotonic);
    return drain_shutdown(true);
}

Result<void> TaskService::apply_retention(data::DataCatalog& catalog) {
    if (!state_->accepting.load(std::memory_order_acquire)) {
        return {};
    }
    const auto execution = state_->options->execution;
    if (!execution || !execution->maintenance_lane || !execution->retention_catalog ||
        execution->retention_catalog.get() != &catalog) {
        return Status(StatusCode::Unavailable, "Task maintenance execution is unavailable");
    }
    struct MaintenanceJob final : Work {
        std::shared_ptr<State> owner;
        std::shared_ptr<task::TaskEntry> entry;
        std::shared_ptr<data::DataCatalog> catalog;
        std::uint64_t generation{0};
        std::shared_ptr<const TaskConfig> config;

        bool eligible() {
            std::lock_guard<std::mutex> lock(entry->control_mutex);
            return owner->accepting.load(std::memory_order_acquire) &&
                   entry->maintenance_generation == generation &&
                   entry->config_authority == task::ConfigAuthority::Known && !entry->configuring &&
                   !entry->data_mutation_active && !entry->retiring && !entry->retired;
        }

        void run() noexcept override {
            struct Guard {
                task::TaskEntry& entry;
                ~Guard() {
                    std::lock_guard<std::mutex> lock(entry.control_mutex);
                    entry.maintenance_active = false;
                    entry.maintenance_settled.notify_all();
                }
            } guard{*entry};
            try {
                if (!eligible()) {
                    return;
                }
                const auto deadline =
                    std::chrono::steady_clock::now() + owner->options->execution->native_timeout;
                // A failed object remains charged and has its own bounded retry delay.
                // Continue selection so that it cannot starve other eligible Data.
                auto retried = catalog->retry_pending_delete(
                    entry->id, std::chrono::steady_clock::now(), deadline);
                constexpr std::size_t kMaxDeletesPerPass = 16;
                const auto active = config;
                if (!active) {
                    return;
                }
                std::size_t steps = (!retried.ok() || retried.value()) ? 1 : 0;
                for (const auto& pipe : active->pipelines) {
                    if (steps >= kMaxDeletesPerPass) {
                        break;
                    }
                    const auto pid = pipe.pipeline_id;
                    if (pid == 0 || pipe.retention_policy.mode != RetentionMode::Rolling) {
                        continue;
                    }
                    // Per-Pipeline high-watermark: max(process watermark, actual catalog end).
                    // Only real publication facts feed this; an unknown baseline disables
                    // automatic deletion for this scope rather than substituting zero.
                    std::uint64_t floor = 0;
                    bool have_floor = false;
                    {
                        std::lock_guard<std::mutex> lock(entry->control_mutex);
                        for (const auto& watermark : entry->retention_watermarks) {
                            if (watermark.pipeline_id == pid) {
                                floor = watermark.recording_end_ns;
                                have_floor = watermark.verified;
                            }
                        }
                    }
                    auto end = catalog->recording_end(entry->id, pid);
                    if (end.ok()) {
                        floor = std::max(floor, end.value());
                        have_floor = true;
                    } else {
                        have_floor = false;
                    }
                    if (!have_floor) {
                        continue;
                    }
                    for (; steps < kMaxDeletesPerPass && eligible() &&
                           std::chrono::steady_clock::now() < deadline;
                         ++steps) {
                        Result<data::RetentionSelection> selection(
                            Status(StatusCode::InvalidState, {}));
                        {
                            // Selection is memory-only and linearizes before a Configure/Reset
                            // fence.
                            std::lock_guard<std::mutex> lock(entry->control_mutex);
                            if (entry->maintenance_generation != generation ||
                                entry->config_authority != task::ConfigAuthority::Known ||
                                entry->configuring || entry->data_mutation_active ||
                                entry->retiring || entry->retired ||
                                !owner->accepting.load(std::memory_order_acquire)) {
                                break;
                            }
                            const auto watermark = std::find_if(
                                entry->retention_watermarks.begin(),
                                entry->retention_watermarks.end(),
                                [&](const auto& value) { return value.pipeline_id == pid; });
                            if (watermark == entry->retention_watermarks.end()) {
                                break;
                            }
                            floor = std::max(floor, watermark->recording_end_ns);
                            selection = catalog->select_retention(
                                entry->id, pid, pipe.retention_policy, floor);
                            if (!selection.ok()) {
                                break;
                            }
                            floor = std::max(floor, selection.value().committed_recording_end_ns);
                            watermark->recording_end_ns =
                                std::max(watermark->recording_end_ns, floor);
                            watermark->verified = true;
                            entry->committed_recording_end_ns =
                                std::max(entry->committed_recording_end_ns, floor);
                        }
                        if (!selection.value().candidate || !eligible()) {
                            break;
                        }
                        (void)catalog->delete_data(*selection.value().candidate, deadline);
                    }
                }
            } catch (...) {
                // Catalog keeps failed physical work and its charge; never release on observer
                // failure.
            }
        }
    };
    try {
        std::vector<std::shared_ptr<task::TaskEntry>> snapshot;
        {
            std::lock_guard<std::mutex> lock(state_->catalog_mutex);
            snapshot = state_->entries;
        }
        for (const auto& entry : snapshot) {
            auto job = std::make_shared<MaintenanceJob>();
            job->owner = state_;
            job->entry = entry;
            job->catalog = execution->retention_catalog;
            {
                std::lock_guard<std::mutex> lock(entry->control_mutex);
                if (!entry->config || entry->config_authority != task::ConfigAuthority::Known ||
                    entry->configuring || entry->data_mutation_active || entry->retiring ||
                    entry->retired || !entry->retention_baseline_verified ||
                    entry->maintenance_active) {
                    continue;
                }
                job->config = entry->config;
                job->generation = entry->maintenance_generation;
                entry->maintenance_active = true;
            }
            auto submitted = execution->maintenance_lane->submit(job);
            if (!submitted.ok()) {
                std::lock_guard<std::mutex> lock(entry->control_mutex);
                entry->maintenance_active = false;
                entry->maintenance_settled.notify_all();
                return submitted.status();
            }
        }
        return {};
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

}  // namespace rodaq
