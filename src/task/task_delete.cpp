#include "task_service_state.hpp"

#include <limits>
#include <new>

#include "../data/data_catalog.hpp"
#include "../uuid.hpp"
#include "identity.hpp"

namespace rodaq {

Result<OperationId> TaskService::delete_data(
    TaskId task_id, DataId data_id, const RequestIdentity& request,
    const ControlPrecondition& precondition) {
    auto slot = state_->enter_request();
    if (!slot.ok()) {
        return slot.status();
    }
    auto valid = task::validate_request_identity(request);
    if (!valid.ok()) {
        return valid.status();
    }
    if (!uuid::nonzero(task_id.value) || data_id.value == 0) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto entry = state_->find(task_id);
    if (!entry) {
        return Status(StatusCode::NotFound, {});
    }
    const auto execution = state_->options->execution;
    if (!execution || !execution->cleanup_lane || !execution->retention_catalog) {
        return Status(StatusCode::Unavailable, "Data deletion backend unavailable");
    }

    struct DeleteWork final : Work {
        std::shared_ptr<State> owner;
        std::shared_ptr<task::TaskEntry> entry;
        std::shared_ptr<task::Reply<void>> reply;
        DataId target;

        void run() noexcept override {
            Result<void> result = Status(StatusCode::Internal, "Delete did not run");
            try {
                const auto deadline =
                    std::chrono::steady_clock::now() + owner->options->execution->native_timeout;
                if (!task::wait_maintenance(*entry, deadline)) {
                    result = Status(
                        StatusCode::DeadlineExceeded,
                        "Delete waiting for old maintenance; target retained");
                } else {
                    result = owner->options->execution->retention_catalog->delete_user_data(
                        entry->id, target, deadline);
                }
            } catch (const std::bad_alloc&) {
                result = Status(StatusCode::ResourceExhausted, "Delete allocation failed");
            } catch (...) {
                result = Status(StatusCode::Internal, "Delete execution failed");
            }
            {
                std::lock_guard<std::mutex> lock(entry->control_mutex);
                entry->data_mutation_active = false;
                owner->publish_locked(*entry);
            }
            reply->complete(std::move(result));
            owner->active_jobs.fetch_sub(1, std::memory_order_release);
        }
    };

    struct Observer final : Work {
        std::shared_ptr<State> owner;
        std::shared_ptr<task::TaskEntry> entry;
        std::shared_ptr<task::Reply<void>> reply;
        OperationSnapshot operation;

        void run() noexcept override {
            try {
                auto result = reply->wait(owner->options->execution->native_timeout);
                operation.state = result.ok() ? OperationState::Succeeded : OperationState::Failed;
                operation.status_code = result.status().code();
                operation.terminal_at = task::control_wall_now();
                if (!result.ok()) {
                    operation.failure_domain = FailureDomain::Volume;
                    operation.retryability = Retryability::AfterConditionChange;
                    operation.diagnostic =
                        result.status().code() == StatusCode::DeadlineExceeded &&
                                result.status().message().empty()
                            ? "Delete observer timed out; actual owner and resources retained "
                              "until return"
                        : result.status().message().empty()
                            ? "Delete rejected or cleanup not confirmed; query target/Volume state"
                            : result.status().message();
                }
                std::lock_guard<std::mutex> lock(entry->control_mutex);
                if (entry->operations.update_if_pending(operation) && entry->current_operation &&
                    entry->current_operation->operation_id == operation.operation_id &&
                    entry->control_generation == operation.control_generation) {
                    entry->current_operation = operation;
                    owner->publish_locked(*entry);
                }
            } catch (...) {
                owner->fail_operation(entry, operation.operation_id, StatusCode::Internal);
            }
            owner->active_jobs.fetch_sub(1, std::memory_order_release);
        }
    };

    try {
        auto work = std::make_shared<DeleteWork>();
        auto observer = std::make_shared<Observer>();
        auto reply = std::make_shared<task::Reply<void>>();
        work->owner = state_;
        work->entry = entry;
        work->reply = reply;
        work->target = data_id;
        observer->owner = state_;
        observer->entry = entry;
        observer->reply = reply;
        const task::RequestSignature signature{
            OperationKind::DeleteData, precondition, {}, {}, data_id};
        std::lock_guard<std::mutex> lock(entry->control_mutex);
        const auto now = task::control_wall_now();
        auto replay = entry->operations.find_request(request.request_key, signature, now);
        if (replay.ok() || replay.status().code() != StatusCode::NotFound) {
            return replay;
        }
        if (precondition.has_expected_control_generation &&
            precondition.expected_control_generation != entry->control_generation) {
            return Status(StatusCode::Conflict, "Stale control_generation");
        }
        if (entry->retired) {
            return Status(StatusCode::NotFound, {});
        }
        if (entry->config_authority != task::ConfigAuthority::Known || entry->configuring ||
            entry->data_mutation_active || entry->retiring || entry->execution ||
            entry->desired_state != DesiredState::Stopped) {
            return Status(StatusCode::InvalidState, "Delete requires Stopped idle Task");
        }
        if (entry->control_generation == std::numeric_limits<ControlGeneration>::max() ||
            entry->maintenance_generation == std::numeric_limits<std::uint64_t>::max()) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        auto id = task::new_operation_id();
        if (!id.ok()) {
            return id.status();
        }
        auto& operation = observer->operation;
        operation.operation_id = id.value();
        operation.kind = OperationKind::DeleteData;
        operation.state = OperationState::InProgress;
        operation.control_generation = entry->control_generation + 1;
        operation.accepted_at = now;
        operation.delete_target = data_id;
        operation.data_impact = entry->last_data_impact;
        auto recorded = entry->operations.record(request.request_key, signature, operation, now);
        if (!recorded.ok()) {
            return recorded.status();
        }
        entry->control_generation = operation.control_generation;
        entry->current_operation = operation;
        entry->data_mutation_active = true;
        ++entry->maintenance_generation;
        state_->active_jobs.fetch_add(1);
        auto admitted = execution->cleanup_lane->submit(work);
        if (!admitted.ok()) {
            state_->active_jobs.fetch_sub(1);
            entry->data_mutation_active = false;
            reply->complete(admitted.status());
        }
        state_->active_jobs.fetch_add(1);
        auto observed = state_->options->control_lane->submit(observer);
        if (!observed.ok()) {
            state_->active_jobs.fetch_sub(1);
            operation.state = OperationState::Failed;
            operation.status_code = observed.status().code();
            operation.failure_domain = FailureDomain::TaskControl;
            operation.retryability = Retryability::AfterConditionChange;
            operation.diagnostic =
                admitted.ok()
                    ? "Delete dispatched; observer unavailable; actual owner retained until return"
                    : "Delete was not dispatched; target retained";
            operation.terminal_at = task::control_wall_now();
            entry->operations.update_if_pending(operation);
            entry->current_operation = operation;
        }
        state_->publish_locked(*entry);
        return id.value();
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

}  // namespace rodaq
