#include "task_service_state.hpp"

#include <limits>
#include <new>
#include <type_traits>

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

    struct Observer final : Work {
        std::shared_ptr<State> owner;
        std::shared_ptr<task::TaskEntry> entry;
        std::shared_ptr<task::Reply<void>> reply;
        // Immutable admission facts shared with the actual cleanup owner.
        OperationSnapshot operation;

        // Caller holds the Task control lock. Publish the first terminal result
        // before releasing mutation authority; an observer cannot release it.
        void settle_locked(
            const Result<void>& result, bool release_owner,
            FailureDomain failure_domain = FailureDomain::Volume) noexcept {
            static_assert(std::is_nothrow_assignable_v<
                          decltype(entry->current_operation)&, OperationSnapshot&&>);
            OperationSnapshot completed;
            completed.operation_id = operation.operation_id;
            completed.kind = OperationKind::DeleteData;
            completed.control_generation = operation.control_generation;
            completed.accepted_at = operation.accepted_at;
            completed.delete_target = operation.delete_target;
            completed.data_impact = operation.data_impact;
            completed.state = result.ok() ? OperationState::Succeeded : OperationState::Failed;
            completed.status_code = result.status().code();
            completed.terminal_at = task::control_wall_now();
            if (!result.ok()) {
                completed.failure_domain = failure_domain;
                completed.retryability = Retryability::AfterConditionChange;
                try {
                    if (failure_domain == FailureDomain::TaskControl) {
                        completed.diagnostic = release_owner
                                                   ? "Delete was not dispatched; target retained"
                                                   : "Delete dispatched; observer unavailable; "
                                                     "actual owner retained until return";
                    } else {
                        completed.diagnostic =
                            result.status().code() == StatusCode::DeadlineExceeded &&
                                    result.status().message().empty()
                                ? "Delete observer timed out; actual owner and resources retained "
                                  "until return"
                            : result.status().message().empty()
                                ? "Delete rejected or cleanup not confirmed; query target/Volume "
                                  "state"
                                : result.status().message();
                    }
                } catch (const std::bad_alloc&) {
                    // Diagnostic allocation cannot discard actual terminal facts.
                }
            }
            const bool updated = entry->operations.update_if_pending(completed);
            const bool current = updated && entry->current_operation &&
                                 entry->current_operation->operation_id == operation.operation_id &&
                                 entry->control_generation == operation.control_generation;
            if (current) {
                entry->current_operation = std::move(completed);
            }
            if (release_owner) {
                entry->data_mutation_active = false;
            }
            if (current || release_owner) {
                owner->publish_locked(*entry);
            }
        }

        void run() noexcept override {
            try {
                auto result = reply->wait(owner->options->execution->native_timeout);
                std::lock_guard<std::mutex> lock(entry->control_mutex);
                settle_locked(result, false);
            } catch (...) {
                owner->fail_operation(entry, operation.operation_id, StatusCode::Internal);
            }
            owner->active_jobs.fetch_sub(1, std::memory_order_release);
        }
    };

    struct DeleteWork final : Work {
        std::shared_ptr<Observer> observer;
        DataId target;

        void run() noexcept override {
            const auto& owner = observer->owner;
            const auto& entry = observer->entry;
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
                observer->settle_locked(result, true);
            }
            observer->reply->complete(std::move(result));
            owner->active_jobs.fetch_sub(1, std::memory_order_release);
        }
    };

    try {
        auto work = std::make_shared<DeleteWork>();
        auto observer = std::make_shared<Observer>();
        auto reply = std::make_shared<task::Reply<void>>();
        work->observer = observer;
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
            observer->settle_locked(admitted.status(), true, FailureDomain::TaskControl);
            return id.value();
        }
        state_->active_jobs.fetch_add(1);
        auto observed = state_->options->control_lane->submit(observer);
        if (!observed.ok()) {
            state_->active_jobs.fetch_sub(1);
            observer->settle_locked(observed.status(), false, FailureDomain::TaskControl);
        }
        state_->publish_locked(*entry);
        return id.value();
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

}  // namespace rodaq
