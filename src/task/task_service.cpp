#include "task_service_state.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../uuid.hpp"
#include "../data/data_catalog.hpp"
#include "config.hpp"
#include "identity.hpp"

namespace rodaq {
namespace {

bool valid_options(const task::ServiceOptions& options) {
    return !options.root.empty() && options.plugin_manager && options.create_lane &&
           options.control_lane && options.create_lane->snapshot().worker_count == 1 &&
           options.max_tasks > 0 && options.max_tasks <= 64 && options.max_requests > 0 &&
           options.max_requests <= 1024 &&
           options.request_wait > std::chrono::nanoseconds::zero() &&
           options.runtime_snapshot_max_age > std::chrono::nanoseconds::zero();
}

std::vector<task::PipelineRetentionWatermark> retention_watermarks(
    TaskId id, const TaskConfig& config, const task::RunExecutionOptions* execution,
    const std::vector<task::PipelineRetentionWatermark>& previous = {}) {
    std::vector<task::PipelineRetentionWatermark> result;
    result.reserve(config.pipelines.size());
    for (const auto& pipe : config.pipelines) {
        task::PipelineRetentionWatermark item{pipe.pipeline_id, 0, true};
        if (execution && execution->retention_catalog) {
            auto end = execution->retention_catalog->recording_end(id, pipe.pipeline_id);
            item.verified = end.ok();
            if (end.ok()) {
                item.recording_end_ns = end.value();
            }
        }
        const auto old = std::find_if(previous.begin(), previous.end(), [&](const auto& value) {
            return value.pipeline_id == pipe.pipeline_id;
        });
        if (old != previous.end()) {
            item.recording_end_ns = std::max(item.recording_end_ns, old->recording_end_ns);
        }
        result.push_back(item);
    }
    return result;
}

TaskSummary build_summary(const task::PublishedTask& pub, std::chrono::nanoseconds max_age) {
    TaskSummary summary;
    summary.task = pub.snapshot;
    const auto now = std::chrono::steady_clock::now();
    if (summary.task.freshness != SnapshotFreshness::NotObserved) {
        auto age = std::chrono::duration_cast<std::chrono::nanoseconds>(now - pub.observed_at);
        if (age < std::chrono::nanoseconds::zero()) {
            age = std::chrono::nanoseconds::zero();
        }
        summary.task.age = age;
        if (summary.task.freshness == SnapshotFreshness::Fresh && age > max_age) {
            summary.task.freshness = SnapshotFreshness::Stale;
        }
    }
    summary.freshness = summary.task.freshness;
    summary.data_impact = summary.task.data_impact;
    summary.accepted_records_per_second = pub.runtime.accepted_records_per_second;
    for (const auto& pipe : pub.runtime.pipelines) {
        for (const auto& stream : pipe.streams) {
            ++summary.total_streams;
            if (stream.facts && stream.facts->receive_window.state() == ReceivingState::Active) {
                ++summary.receiving_streams;
            }
        }
    }
    return summary;
}

}  // namespace

Result<task::RequestSlot> TaskService::State::enter_request() {
    if (!accepting.load(std::memory_order_acquire)) {
        return Status(StatusCode::Unavailable, "TaskService is shutting down");
    }
    auto current = requests.load(std::memory_order_relaxed);
    while (current < options->max_requests) {
        if (requests.compare_exchange_weak(
                current, current + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            if (!accepting.load(std::memory_order_acquire)) {
                requests.fetch_sub(1, std::memory_order_release);
                return Status(StatusCode::Unavailable, "TaskService is shutting down");
            }
            return task::RequestSlot(requests);
        }
    }
    return Status(StatusCode::ResourceExhausted, "Too many concurrent TaskService requests");
}

Result<void> TaskService::State::validate_deployment(const TaskConfig& config) const {
    auto valid = task::validate_task_config(config, options->store.config, false);
    if (!valid.ok()) {
        return valid.status();
    }
    const auto allowed = [&](const PluginConfig& plugin, task::AdmissionRole role) {
        const bool admitted = std::any_of(
            options->allowed_plugins.begin(), options->allowed_plugins.end(),
            [&](const auto& item) {
                return item.role == role && item.plugin_id == plugin.plugin_id &&
                       item.plugin_version == plugin.plugin_version;
            });
        const bool present = std::any_of(installed.begin(), installed.end(), [&](const auto& item) {
            return item.plugin_id == plugin.plugin_id &&
                   item.plugin_version == plugin.plugin_version;
        });
        return admitted && present;
    };
    for (const auto& pipe : config.pipelines) {
        if (!allowed(pipe.acquisition, task::AdmissionRole::Acquisition) ||
            !allowed(pipe.storage, task::AdmissionRole::Storage)) {
            return Status(StatusCode::PermissionDenied, "Plugin not allowed or not installed");
        }
        const auto profile = std::find_if(
            options->resource_profiles.begin(), options->resource_profiles.end(),
            [&](const auto& item) { return item.name == pipe.resource_profile; });
        if (profile == options->resource_profiles.end()) {
            return Status(StatusCode::PermissionDenied, "Unknown resource_profile");
        }
        if (pipe.streams.size() > profile->max_streams) {
            return Status(StatusCode::ResourceExhausted, "Pipeline exceeds profile Stream limit");
        }
        if (pipe.segment_policy.targets.physical_bytes_enabled() &&
            profile->max_segment_physical_bytes != 0 &&
            pipe.segment_policy.targets.physical_bytes_value() >
                profile->max_segment_physical_bytes) {
            return Status(
                StatusCode::InvalidArgument,
                "segment_policy.max_physical_bytes exceeds resource profile limit");
        }
        if (std::find(
                options->output_roots.begin(), options->output_roots.end(), pipe.output_root) ==
            options->output_roots.end()) {
            return Status(StatusCode::PermissionDenied, "Unknown output_root");
        }
    }
    return {};
}

std::shared_ptr<task::TaskEntry> TaskService::State::find(TaskId id) {
    std::lock_guard<std::mutex> lock(catalog_mutex);
    for (const auto& entry : entries) {
        if (entry->id == id) {
            return entry;
        }
    }
    return nullptr;
}

void TaskService::State::publish_locked(task::TaskEntry& entry) noexcept {
    if (entry.config_authority == task::ConfigAuthority::Unknown) {
        // The preallocated protected publication is authoritative until restart.
        return;
    }
    try {
        const auto previous = std::atomic_load(&entry.published);
        auto pub = task::make_task_publication(
            entry, entry.config, entry.snapshot_sequence++, previous.get());
        if (pub.ok()) {
            std::atomic_store(&entry.published, std::move(pub.value()));
        }
    } catch (...) {
    }
}

TaskService::TaskService(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}

TaskService::~TaskService() noexcept = default;

Result<std::unique_ptr<TaskService>> TaskService::open(task::ServiceOptions options) {
    if (!valid_options(options)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    try {
        auto installed = options.plugin_manager->plugins();
        if (!installed.ok()) {
            return installed.status();
        }
        auto store =
            task::TaskConfigStore::open(options.root / "tasks", options.store, options.file_faults);
        if (!store.ok()) {
            return store.status();
        }
        auto loaded = store.value().load_all(options.max_tasks);
        if (!loaded.ok()) {
            return loaded.status();
        }
        if (loaded.value().size() > options.max_tasks) {
            return Status(StatusCode::ResourceExhausted, "Stored tasks exceed max_tasks");
        }
        auto state = std::make_shared<State>();
        state->options = std::make_shared<const task::ServiceOptions>(std::move(options));
        state->installed = std::move(installed.value());
        state->store.emplace(std::move(store.value()));
        state->create_registry = task::CreateRegistry(state->options->store.history);
        state->entries.reserve(state->options->max_tasks);

        for (auto& item : loaded.value()) {
            auto entry = std::make_shared<task::TaskEntry>(state->options->store.history);
            entry->id = item.metadata.task_id;
            entry->metadata = std::move(item.metadata);
            entry->config = std::make_shared<const TaskConfig>(std::move(item.active_config));
            entry->desired_state = DesiredState::Stopped;
            entry->control_generation = 1;
            entry->retention_watermarks =
                retention_watermarks(entry->id, *entry->config, state->options->execution.get());
            if (state->options->execution && state->options->execution->data.recording_end) {
                auto end = state->options->execution->data.recording_end(entry->id);
                if (!end.ok()) {
                    entry->retention_baseline_verified = false;
                    entry->protected_state = true;
                } else {
                    entry->recording_base_ns = end.value();
                    entry->committed_recording_end_ns = end.value();
                }
            }
            auto publication =
                task::make_task_publication(*entry, entry->config, entry->snapshot_sequence++);
            if (!publication.ok()) {
                return publication.status();
            }
            entry->published = std::move(publication).value();
            state->entries.push_back(std::move(entry));
        }
        return std::unique_ptr<TaskService>(new TaskService(std::move(state)));
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<TaskId> TaskService::create_task(const TaskConfig& config, const RequestIdentity& request) {
    auto slot = state_->enter_request();
    if (!slot.ok()) {
        return slot.status();
    }
    auto valid_req = task::validate_request_identity(request);
    if (!valid_req.ok()) {
        return valid_req.status();
    }
    auto valid_cfg = state_->validate_deployment(config);
    if (!valid_cfg.ok()) {
        return valid_cfg.status();
    }

    const auto now = task::control_wall_now();
    {
        std::lock_guard<std::mutex> lock(state_->create_mutex);
        auto existing = state_->create_registry.find(request.request_key, config, now);
        if (existing.ok()) {
            return existing.value();
        }
        if (existing.status().code() != StatusCode::NotFound) {
            return existing.status();
        }
    }

    struct CreateJob final : Work {
        std::shared_ptr<State> owner;
        TaskConfig config;
        RequestIdentity request;
        std::shared_ptr<task::Reply<TaskId>> reply;

        void run() noexcept override {
            try {
                const auto run_now = task::control_wall_now();
                {
                    std::lock_guard<std::mutex> lock(owner->create_mutex);
                    auto existing =
                        owner->create_registry.find(request.request_key, config, run_now);
                    if (existing.ok()) {
                        reply->complete(existing.value());
                        return;
                    }
                    if (existing.status().code() != StatusCode::NotFound) {
                        reply->complete(existing.status());
                        return;
                    }
                }
                {
                    std::lock_guard<std::mutex> lock(owner->catalog_mutex);
                    if (owner->entries.size() >= owner->options->max_tasks) {
                        reply->complete(
                            Status(StatusCode::ResourceExhausted, "Task limit reached"));
                        return;
                    }
                }
                auto id = task::new_task_id();
                if (!id.ok()) {
                    reply->complete(id.status());
                    return;
                }
                // Prepare the complete initial authority before any durable publication.
                auto prepared = owner->store->prepare_create(id.value(), config);
                if (!prepared.ok()) {
                    reply->complete(prepared.status());
                    return;
                }
                auto entry = std::make_shared<task::TaskEntry>(owner->options->store.history);
                entry->id = prepared.value().metadata.task_id;
                entry->metadata = std::move(prepared.value().metadata);
                entry->config =
                    std::make_shared<const TaskConfig>(std::move(prepared.value().active_config));
                entry->retention_watermarks = retention_watermarks(
                    entry->id, *entry->config, owner->options->execution.get());
                auto publication =
                    task::make_task_publication(*entry, entry->config, entry->snapshot_sequence++);
                if (!publication.ok()) {
                    reply->complete(publication.status());
                    return;
                }
                entry->published = std::move(publication).value();
                {
                    std::lock_guard<std::mutex> slock(owner->store_mutex);
                    auto persisted = owner->store->publish_create(entry->metadata, *entry->config);
                    if (!persisted.ok()) {
                        reply->complete(persisted.status());
                        return;
                    }
                }
                // The single Create lane is the only Catalog inserter; Retire only removes.
                // Both vectors are reserved at open, and the request payload is already owned.
                {
                    std::lock_guard<std::mutex> lock(owner->catalog_mutex);
                    owner->entries.push_back(entry);
                }
                {
                    std::lock_guard<std::mutex> lock(owner->create_mutex);
                    owner->create_registry.record(
                        std::move(request.request_key), std::move(config), entry->id,
                        task::control_wall_now());
                }
                reply->complete(entry->id);
            } catch (const std::bad_alloc&) {
                reply->complete(Status(StatusCode::ResourceExhausted, {}));
            } catch (...) {
                reply->complete(Status(StatusCode::Internal, {}));
            }
        }
    };

    try {
        auto job = std::make_shared<CreateJob>();
        job->owner = state_;
        job->config = config;
        job->request = request;
        job->reply = std::make_shared<task::Reply<TaskId>>();
        auto reply = job->reply;
        auto submitted = state_->options->create_lane->submit(std::move(job));
        if (!submitted.ok()) {
            return submitted.status();
        }
        return reply->wait(state_->options->request_wait);
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<OperationId> TaskService::configure(
    TaskId task_id, const TaskConfig& config, const RequestIdentity& request,
    const ControlPrecondition& precondition) {
    auto slot = state_->enter_request();
    if (!slot.ok()) {
        return slot.status();
    }
    if (!uuid::nonzero(task_id.value)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto valid_req = task::validate_request_identity(request);
    if (!valid_req.ok()) {
        return valid_req.status();
    }
    auto valid_cfg = state_->validate_deployment(config);
    if (!valid_cfg.ok()) {
        return valid_cfg.status();
    }
    auto entry = state_->find(task_id);
    if (!entry) {
        return Status(StatusCode::NotFound, {});
    }

    const task::RequestSignature sig{OperationKind::Configure, precondition, config};
    const auto now = task::control_wall_now();

    task::TaskMetadata base_meta;
    OperationSnapshot op;
    {
        std::lock_guard<std::mutex> lock(entry->control_mutex);
        if (entry->retired) {
            return Status(StatusCode::NotFound, {});
        }
        if (entry->config_authority == task::ConfigAuthority::Unknown) {
            return Status(
                StatusCode::Unavailable,
                "Active configuration authority is uncertain; restart required");
        }
        auto dup = entry->operations.find_request(request.request_key, sig, now);
        if (dup.ok()) {
            return dup.value();
        }
        if (dup.status().code() != StatusCode::NotFound) {
            return dup.status();
        }
        if (precondition.has_expected_control_generation &&
            precondition.expected_control_generation != entry->control_generation) {
            return Status(StatusCode::Conflict, "Stale control_generation");
        }
        if (entry->desired_state != DesiredState::Stopped || entry->execution ||
            entry->configuring || entry->data_mutation_active || entry->retiring) {
            return Status(StatusCode::InvalidState, "Task must be Stopped and idle to Configure");
        }
        if (entry->control_generation == std::numeric_limits<ControlGeneration>::max()) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        auto op_id = task::new_operation_id();
        if (!op_id.ok()) {
            return op_id.status();
        }
        op.operation_id = op_id.value();
        op.kind = OperationKind::Configure;
        op.state = OperationState::InProgress;
        op.control_generation = entry->control_generation + 1;
        op.accepted_at = now;
        base_meta = entry->metadata;
        entry->configuring = true;
        ++entry->maintenance_generation;
    }

    struct ConfigureJob final : Work {
        std::shared_ptr<State> owner;
        std::shared_ptr<task::TaskEntry> entry;
        task::TaskMetadata base_meta;
        TaskConfig config;
        RequestIdentity request;
        task::RequestSignature sig;
        OperationSnapshot op;
        std::shared_ptr<task::Reply<OperationId>> reply;
        std::chrono::steady_clock::time_point maintenance_deadline;

        void run() noexcept override {
            auto finish_error = [&](Status status) {
                std::lock_guard<std::mutex> lock(entry->control_mutex);
                entry->configuring = false;
                reply->complete(std::move(status));
            };
            task::ConfigPublication disposition = task::ConfigPublication::NotPublished;
            try {
                if (!task::wait_maintenance(*entry, maintenance_deadline) ||
                    std::chrono::steady_clock::now() >= maintenance_deadline) {
                    finish_error(Status(
                        StatusCode::DeadlineExceeded,
                        "Configure waiting for previous maintenance timed out"));
                    return;
                }

                // The store lane serializes preflight and publication. No Task
                // control lock is held while waiting for filesystem operations.
                std::unique_lock<std::mutex> slock(owner->store_mutex);
                auto prepared = owner->store->prepare_update(base_meta, config);
                if (!prepared.ok()) {
                    finish_error(prepared.status());
                    return;
                }
                auto next_config =
                    std::make_shared<const TaskConfig>(prepared.value().active_config);
                task::OperationRegistry next_history(owner->options->store.history);
                std::shared_ptr<task::PublishedTask> success_pub;
                std::shared_ptr<task::PublishedTask> unknown_pub;
                OperationSnapshot unknown_op;
                std::vector<task::PipelineRetentionWatermark> previous_watermarks;
                {
                    std::lock_guard<std::mutex> lock(entry->control_mutex);
                    next_history = entry->operations;
                    op.state = OperationState::Succeeded;
                    op.terminal_at = task::control_wall_now();
                    op.status_code = StatusCode::Ok;
                    auto recorded =
                        next_history.record(request.request_key, sig, op, *op.terminal_at);
                    if (!recorded.ok()) {
                        entry->configuring = false;
                        reply->complete(recorded.status());
                        return;
                    }
                    // Allocate both possible publications and diagnostics before
                    // touching the active pointer. The preview has no runtime owner.
                    task::TaskEntry preview(owner->options->store.history);
                    preview.id = entry->id;
                    preview.metadata = prepared.value().metadata;
                    preview.config = next_config;
                    preview.control_generation = op.control_generation;
                    preview.desired_state = entry->desired_state;
                    preview.protected_state = entry->protected_state;
                    preview.current_operation = op;
                    preview.last_data_impact = entry->last_data_impact;
                    auto built =
                        task::make_task_publication(preview, next_config, entry->snapshot_sequence);
                    if (!built.ok()) {
                        entry->configuring = false;
                        reply->complete(built.status());
                        return;
                    }
                    success_pub = std::make_shared<task::PublishedTask>(*built.value());
                    unknown_op = op;
                    unknown_op.state = OperationState::Failed;
                    unknown_op.failure_domain = FailureDomain::PersistenceState;
                    unknown_op.status_code = StatusCode::Unavailable;
                    unknown_op.diagnostic =
                        "Active configuration publication uncertain; restart required";
                    unknown_pub = std::make_shared<task::PublishedTask>();
                    unknown_pub->snapshot = success_pub->snapshot;
                    unknown_pub->snapshot.execution_condition = ExecutionCondition::Protected;
                    unknown_pub->snapshot.active_config_version.clear();
                    unknown_pub->snapshot.name.clear();
                    unknown_pub->snapshot.current_operation = unknown_op;
                    unknown_pub->snapshot.freshness = SnapshotFreshness::NotObserved;
                    unknown_pub->runtime.task_id = entry->id;
                    unknown_pub->runtime.control_generation = op.control_generation;
                    unknown_pub->runtime.snapshot_sequence = entry->snapshot_sequence;
                    previous_watermarks = entry->retention_watermarks;
                }
                auto next_watermarks = retention_watermarks(
                    entry->id, *next_config, owner->options->execution.get(), previous_watermarks);
                if (std::chrono::steady_clock::now() >= maintenance_deadline) {
                    finish_error(Status(
                        StatusCode::DeadlineExceeded, "Configure expired before publication"));
                    return;
                }
                auto persisted = owner->store->publish_update(prepared.value(), disposition);
                const auto finished_at = task::control_wall_now();
                std::lock_guard<std::mutex> lock(entry->control_mutex);
                entry->configuring = false;
                if (disposition == task::ConfigPublication::NotPublished) {
                    reply->complete(
                        persisted.ok() ? Status(StatusCode::Internal, {}) : persisted.status());
                    return;
                }
                entry->control_generation = op.control_generation;
                // Observations can publish while persistence runs. Assign the
                // actual sequence only now, under the final control lock, to
                // both preallocated outcomes from the existing counter.
                const auto sequence = entry->snapshot_sequence++;
                success_pub->snapshot.snapshot_sequence = sequence;
                success_pub->runtime.snapshot_sequence = sequence;
                unknown_pub->snapshot.snapshot_sequence = sequence;
                unknown_pub->runtime.snapshot_sequence = sequence;
                // No potentially allocating construction remains on the durable
                // success path. Preserve any later publication watermark.
                if (disposition == task::ConfigPublication::Durable && persisted.ok()) {
                    for (auto& next : next_watermarks) {
                        for (const auto& old : entry->retention_watermarks) {
                            if (old.pipeline_id == next.pipeline_id) {
                                next.recording_end_ns =
                                    std::max(next.recording_end_ns, old.recording_end_ns);
                            }
                        }
                    }
                    op.terminal_at = finished_at;
                    success_pub->snapshot.current_operation->terminal_at = finished_at;
                    success_pub->snapshot.captured_at = finished_at;
                    success_pub->runtime.captured_at = finished_at;
                    success_pub->observed_at = std::chrono::steady_clock::now();
                    next_history.update(op);
                    entry->metadata = std::move(prepared.value().metadata);
                    entry->config = std::move(next_config);
                    entry->retention_watermarks = std::move(next_watermarks);
                    entry->current_operation = std::move(op);
                    entry->operations.swap(next_history);
                    std::atomic_store(
                        &entry->published,
                        std::shared_ptr<const task::PublishedTask>(std::move(success_pub)));
                    reply->complete(entry->current_operation->operation_id);
                    return;
                }

                entry->config_authority = task::ConfigAuthority::Unknown;
                entry->protected_state = true;
                unknown_op.terminal_at = finished_at;
                unknown_pub->snapshot.current_operation->terminal_at = finished_at;
                unknown_pub->snapshot.captured_at = finished_at;
                unknown_pub->runtime.captured_at = finished_at;
                unknown_pub->observed_at = std::chrono::steady_clock::now();
                next_history.update(unknown_op);
                entry->current_operation = std::move(unknown_op);
                entry->operations.swap(next_history);
                std::atomic_store(
                    &entry->published,
                    std::shared_ptr<const task::PublishedTask>(std::move(unknown_pub)));
                reply->complete(
                    Status(StatusCode::Unavailable, "Active configuration authority uncertain"));
            } catch (...) {
                std::lock_guard<std::mutex> lock(entry->control_mutex);
                entry->configuring = false;
                if (disposition != task::ConfigPublication::NotPublished) {
                    // Even an unexpected failure must fence all subsequent
                    // mutation and active-config reads.
                    entry->config_authority = task::ConfigAuthority::Unknown;
                    entry->protected_state = true;
                }
                reply->complete(Status(StatusCode::ResourceExhausted, {}));
            }
        }
    };

    try {
        auto job = std::make_shared<ConfigureJob>();
        job->owner = state_;
        job->entry = entry;
        job->maintenance_deadline =
            std::chrono::steady_clock::now() + state_->options->request_wait;
        if (state_->options->execution) {
            job->maintenance_deadline = std::min(
                job->maintenance_deadline,
                std::chrono::steady_clock::now() + state_->options->execution->native_timeout);
        }
        job->base_meta = std::move(base_meta);
        job->config = config;
        job->request = request;
        job->sig = sig;
        job->op = op;
        job->reply = std::make_shared<task::Reply<OperationId>>();
        auto reply = job->reply;
        auto submitted = state_->options->control_lane->submit(std::move(job));
        if (!submitted.ok()) {
            std::lock_guard<std::mutex> lock(entry->control_mutex);
            entry->configuring = false;
            return submitted.status();
        }
        return reply->wait(state_->options->request_wait);
    } catch (const std::bad_alloc&) {
        std::lock_guard<std::mutex> lock(entry->control_mutex);
        entry->configuring = false;
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<OperationId> TaskService::lifecycle(
    TaskId task_id, OperationKind kind, const RequestIdentity& request,
    const ControlPrecondition& precondition) {
    auto slot = state_->enter_request();
    if (!slot.ok()) {
        return slot.status();
    }
    if (!uuid::nonzero(task_id.value)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto valid_req = task::validate_request_identity(request);
    if (!valid_req.ok()) {
        return valid_req.status();
    }
    auto entry = state_->find(task_id);
    if (!entry) {
        return Status(StatusCode::NotFound, {});
    }

    const task::RequestSignature sig{kind, precondition, std::nullopt};
    const auto now = task::control_wall_now();

    std::shared_ptr<task::RunExecution> to_prepare;
    std::shared_ptr<task::RunExecution> to_close;
    bool launch_reset = false;
    bool launch_retire = false;
    OperationId accepted_op_id;
    ControlGeneration accepted_gen = 0;

    {
        std::lock_guard<std::mutex> lock(entry->control_mutex);
        if (entry->retired) {
            return Status(StatusCode::NotFound, {});
        }
        if (entry->config_authority == task::ConfigAuthority::Unknown) {
            return Status(
                StatusCode::Unavailable,
                "Active configuration authority is uncertain; restart required");
        }
        auto dup = entry->operations.find_request(request.request_key, sig, now);
        if (dup.ok()) {
            return dup.value();
        }
        if (dup.status().code() != StatusCode::NotFound) {
            return dup.status();
        }
        if (precondition.has_expected_control_generation &&
            precondition.expected_control_generation != entry->control_generation) {
            return Status(StatusCode::Conflict, "Stale control_generation");
        }
        if (entry->configuring || entry->retiring) {
            return Status(StatusCode::Conflict, "Task control mutation in flight");
        }
        if (kind != OperationKind::Stop && entry->data_mutation_active) {
            return Status(StatusCode::Conflict, "Task Data mutation in flight");
        }

        // Validate state machine transition.
        switch (kind) {
            case OperationKind::Start:
                if (!entry->retention_baseline_verified) {
                    return Status(
                        StatusCode::Unavailable,
                        "Task retention baseline is unverified; inspect volume and restart");
                }
                if (entry->desired_state != DesiredState::Stopped || entry->execution ||
                    entry->protected_state) {
                    return Status(StatusCode::InvalidState, "Start requires Stopped idle Task");
                }
                break;
            case OperationKind::Pause:
                if (entry->desired_state != DesiredState::Running || !entry->execution) {
                    return Status(StatusCode::InvalidState, "Pause requires Running Task");
                }
                break;
            case OperationKind::Resume:
                if (entry->desired_state != DesiredState::Paused || entry->execution ||
                    entry->protected_state) {
                    return Status(StatusCode::InvalidState, "Resume requires Paused settled Task");
                }
                break;
            case OperationKind::Stop:
                if (entry->desired_state == DesiredState::Stopped && !entry->execution) {
                    return Status(StatusCode::InvalidState, "Task is already Stopped");
                }
                break;
            case OperationKind::Reset:
                if (entry->desired_state != DesiredState::Stopped || entry->execution) {
                    return Status(StatusCode::InvalidState, "Reset requires Stopped idle Task");
                }
                break;
            case OperationKind::Retire:
                if (entry->desired_state != DesiredState::Stopped || entry->execution) {
                    return Status(StatusCode::InvalidState, "Retire requires Stopped idle Task");
                }
                break;
            case OperationKind::Configure:
            case OperationKind::DeleteData:
            case OperationKind::TriggerBoundary:
                return Status(StatusCode::InvalidArgument, {});
        }

        if ((kind == OperationKind::Reset || kind == OperationKind::Retire) &&
            (!state_->options->execution || !state_->options->execution->cleanup_lane)) {
            return Status(StatusCode::Unavailable, "Execution backend unavailable");
        }

        auto op_id = task::new_operation_id();
        if (!op_id.ok()) {
            return op_id.status();
        }
        accepted_op_id = op_id.value();
        if (entry->control_generation == std::numeric_limits<ControlGeneration>::max()) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        accepted_gen = entry->control_generation + 1;

        OperationSnapshot op;
        op.operation_id = accepted_op_id;
        op.kind = kind;
        op.state = OperationState::InProgress;
        op.control_generation = accepted_gen;
        op.accepted_at = now;

        if (kind == OperationKind::Start || kind == OperationKind::Resume) {
            if (!state_->options->execution || !state_->options->execution->resolve) {
                return Status(StatusCode::Unavailable, "Execution backend unavailable");
            }
            try {
                to_prepare = std::make_shared<task::RunExecution>();
                to_prepare->task_id = entry->id;
                to_prepare->config_version = entry->metadata.active_config_version;
                to_prepare->control_generation = accepted_gen;
                to_prepare->start_operation_id = accepted_op_id;
                to_prepare->recording_base_ns = entry->recording_base_ns;
                to_prepare->config = entry->config;
            } catch (const std::bad_alloc&) {
                return Status(StatusCode::ResourceExhausted, {});
            }
        } else if (kind == OperationKind::Pause || kind == OperationKind::Stop) {
            to_close = entry->execution;
            if (!to_close) {
                op.state = OperationState::Succeeded;
                op.terminal_at = now;
            }
        }
        std::optional<OperationId> supersede;
        if (entry->current_operation && !task::is_terminal(entry->current_operation->state)) {
            supersede = entry->current_operation->operation_id;
        }
        try {
            auto recorded = entry->operations.record(request.request_key, sig, op, now, supersede);
            if (!recorded.ok()) {
                return recorded.status();
            }
        } catch (const std::bad_alloc&) {
            return Status(StatusCode::ResourceExhausted, {});
        }

        entry->control_generation = accepted_gen;
        if (to_prepare) {
            entry->recording_base_ns = to_prepare->recording_base_ns;
            entry->desired_state = DesiredState::Running;
            entry->execution = to_prepare;
        } else if (kind == OperationKind::Pause || kind == OperationKind::Stop) {
            entry->desired_state =
                kind == OperationKind::Pause ? DesiredState::Paused : DesiredState::Stopped;
            if (to_close) {
                to_close->fence();
            }
        } else if (kind == OperationKind::Reset) {
            entry->data_mutation_active = true;
            ++entry->maintenance_generation;
            launch_reset = true;
        } else if (kind == OperationKind::Retire) {
            entry->retiring = true;
            ++entry->maintenance_generation;
            launch_retire = true;
        }
        entry->current_operation = std::move(op);
        state_->publish_locked(*entry);
    }

    if (to_prepare) {
        state_->start_prepare(entry, to_prepare);
    } else if (to_close) {
        state_->start_close(
            entry, to_close, accepted_op_id, accepted_gen,
            kind == OperationKind::Pause ? RODAQ_SEAL_REASON_PAUSE : RODAQ_SEAL_REASON_STOP);
    } else if (launch_reset) {
        state_->start_reset(entry, accepted_op_id, accepted_gen);
    } else if (launch_retire) {
        state_->start_retire(entry, accepted_op_id, accepted_gen);
    }

    return accepted_op_id;
}

Result<OperationId> TaskService::start(
    TaskId task_id, const RequestIdentity& request, const ControlPrecondition& precondition) {
    return lifecycle(task_id, OperationKind::Start, request, precondition);
}

Result<OperationId> TaskService::pause(
    TaskId task_id, const RequestIdentity& request, const ControlPrecondition& precondition) {
    return lifecycle(task_id, OperationKind::Pause, request, precondition);
}

Result<OperationId> TaskService::resume(
    TaskId task_id, const RequestIdentity& request, const ControlPrecondition& precondition) {
    return lifecycle(task_id, OperationKind::Resume, request, precondition);
}

Result<OperationId> TaskService::stop(
    TaskId task_id, const RequestIdentity& request, const ControlPrecondition& precondition) {
    return lifecycle(task_id, OperationKind::Stop, request, precondition);
}

Result<OperationId> TaskService::reset(
    TaskId task_id, const RequestIdentity& request, const ControlPrecondition& precondition) {
    return lifecycle(task_id, OperationKind::Reset, request, precondition);
}

Result<OperationId> TaskService::retire(
    TaskId task_id, const RequestIdentity& request, const ControlPrecondition& precondition) {
    return lifecycle(task_id, OperationKind::Retire, request, precondition);
}

Result<TaskSnapshot> TaskService::get_task(TaskId task_id) const {
    if (!uuid::nonzero(task_id.value)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto entry = state_->find(task_id);
    if (!entry) {
        return Status(StatusCode::NotFound, {});
    }
    const auto pub = std::atomic_load(&entry->published);
    if (!pub) {
        return Status(StatusCode::Unavailable, {});
    }
    auto snap = pub->snapshot;
    {
        std::lock_guard<std::mutex> lock(entry->control_mutex);
        if (entry->config_authority == task::ConfigAuthority::Unknown) {
            snap.execution_condition = ExecutionCondition::Protected;
            snap.active_config_version.clear();
            snap.name.clear();
            snap.freshness = SnapshotFreshness::NotObserved;
            return snap;
        }
    }
    if (snap.freshness != SnapshotFreshness::NotObserved) {
        auto age = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - pub->observed_at);
        if (age < std::chrono::nanoseconds::zero()) {
            age = std::chrono::nanoseconds::zero();
        }
        snap.age = age;
        if (snap.freshness == SnapshotFreshness::Fresh &&
            age > state_->options->runtime_snapshot_max_age) {
            snap.freshness = SnapshotFreshness::Stale;
        }
    }
    return snap;
}

Result<TaskRuntimeSnapshot> TaskService::get_runtime_snapshot(TaskId task_id) const {
    if (!uuid::nonzero(task_id.value)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto entry = state_->find(task_id);
    if (!entry) {
        return Status(StatusCode::NotFound, {});
    }
    const auto pub = std::atomic_load(&entry->published);
    if (!pub) {
        return Status(StatusCode::Unavailable, {});
    }
    auto runtime = pub->runtime;
    if (runtime.freshness != SnapshotFreshness::NotObserved) {
        auto age = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - pub->observed_at);
        if (age < std::chrono::nanoseconds::zero()) {
            age = std::chrono::nanoseconds::zero();
        }
        runtime.age = age;
        if (runtime.freshness == SnapshotFreshness::Fresh &&
            age > state_->options->runtime_snapshot_max_age) {
            runtime.freshness = SnapshotFreshness::Stale;
        }
    }
    return runtime;
}

Result<TaskConfig> TaskService::get_active_config(TaskId task_id) const {
    if (!uuid::nonzero(task_id.value)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto entry = state_->find(task_id);
    if (!entry) {
        return Status(StatusCode::NotFound, {});
    }
    std::lock_guard<std::mutex> lock(entry->control_mutex);
    const auto pub = std::atomic_load(&entry->published);
    if (entry->config_authority != task::ConfigAuthority::Known || !pub || !pub->config) {
        return Status(StatusCode::Unavailable, {});
    }
    return *pub->config;
}

Result<ActiveTaskConfigDocument> TaskService::get_active_config_document(TaskId task_id) const {
    if (!uuid::nonzero(task_id.value)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto entry = state_->find(task_id);
    if (!entry) {
        return Status(StatusCode::NotFound, {});
    }
    try {
        std::shared_ptr<const task::PublishedTask> pub;
        {
            std::lock_guard<std::mutex> lock(entry->control_mutex);
            if (entry->config_authority != task::ConfigAuthority::Known) {
                return Status(StatusCode::Unavailable, "Active configuration authority uncertain");
            }
            pub = std::atomic_load(&entry->published);
        }
        if (!pub || !pub->config) {
            return Status(StatusCode::Unavailable, {});
        }
        auto encoded = task::encode_id_complete_config(*pub->config, state_->options->store.config);
        if (!encoded.ok()) {
            return encoded.status();
        }
        return ActiveTaskConfigDocument{
            pub->snapshot.active_config_version, std::move(encoded.value())};
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<TaskPage> TaskService::list_tasks(const PageRequest& request) const {
    if (request.limit == 0 || request.limit > 256 || request.cursor.size() > 256) {
        return Status(StatusCode::InvalidArgument, {});
    }
    std::optional<TaskId> after_id;
    if (!request.cursor.empty()) {
        constexpr std::string_view kPrefix = "tk1:";
        if (request.cursor.size() <= kPrefix.size() ||
            std::string_view(request.cursor).substr(0, kPrefix.size()) != kPrefix) {
            return Status(StatusCode::InvalidArgument, {});
        }
        auto parsed = parse_task_id(std::string_view(request.cursor).substr(kPrefix.size()));
        if (!parsed.ok()) {
            return Status(StatusCode::InvalidArgument, {});
        }
        after_id = parsed.value();
    }
    try {
        std::vector<std::shared_ptr<task::TaskEntry>> snapshot_entries;
        {
            std::lock_guard<std::mutex> lock(state_->catalog_mutex);
            snapshot_entries = state_->entries;
        }
        std::sort(
            snapshot_entries.begin(), snapshot_entries.end(),
            [](const auto& a, const auto& b) { return a->id < b->id; });

        std::vector<TaskSummary> matched;
        matched.reserve(snapshot_entries.size());
        for (const auto& entry : snapshot_entries) {
            if (after_id && !(*after_id < entry->id)) {
                continue;
            }
            const auto pub = std::atomic_load(&entry->published);
            if (!pub) {
                continue;
            }
            matched.push_back(build_summary(*pub, state_->options->runtime_snapshot_max_age));
        }

        TaskPage page;
        const std::size_t count = std::min<std::size_t>(matched.size(), request.limit);
        page.items.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            page.items.push_back(std::move(matched[i]));
        }
        page.has_more = matched.size() > count;
        if (page.has_more && count > 0) {
            page.next_cursor = "tk1:" + to_string(page.items.back().task.task_id);
        }
        return page;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<OperationSnapshot> TaskService::get_operation(
    TaskId task_id, OperationId operation_id) const {
    if (!uuid::nonzero(task_id.value) || !uuid::nonzero(operation_id.value)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto entry = state_->find(task_id);
    if (!entry) {
        return Status(StatusCode::NotFound, {});
    }
    std::lock_guard<std::mutex> lock(entry->control_mutex);
    return entry->operations.get(operation_id, task::control_wall_now());
}

Result<OperationPage> TaskService::list_operations(
    TaskId task_id, const PageRequest& request) const {
    if (!uuid::nonzero(task_id.value)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto entry = state_->find(task_id);
    if (!entry) {
        return Status(StatusCode::NotFound, {});
    }
    std::lock_guard<std::mutex> lock(entry->control_mutex);
    return entry->operations.list(task_id, request, task::control_wall_now());
}

}  // namespace rodaq
