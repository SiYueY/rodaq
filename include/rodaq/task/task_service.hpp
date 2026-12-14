#pragma once

#include <rodaq/export.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <rodaq/task/runtime.hpp>
#include <rodaq/task/types.hpp>

namespace rodaq {
namespace daq {
class Composition;
}
namespace data {
class DataCatalog;
enum class VolumeSpaceCondition;
}  // namespace data
namespace task {
struct ServiceOptions;
}

struct TaskSnapshot {
    TaskId task_id;
    std::string active_config_version;
    DesiredState desired_state{DesiredState::Stopped};
    ControlGeneration control_generation{0};
    std::optional<OperationSnapshot> current_operation;
    ExecutionCondition execution_condition{ExecutionCondition::Idle};
    std::uint64_t snapshot_sequence{0};
    WallTime captured_at;
    DataImpact data_impact{DataImpact::None};
    std::string name;
    SnapshotFreshness freshness{SnapshotFreshness::NotObserved};
    std::chrono::nanoseconds age{0};
};

struct TaskSummary {
    TaskSnapshot task;
    RateFacts accepted_records_per_second;
    std::optional<std::chrono::nanoseconds> commit_lag;
    SnapshotFreshness freshness{SnapshotFreshness::NotObserved};
    DataImpact data_impact{DataImpact::None};
    std::uint64_t receiving_streams{0};
    std::uint64_t total_streams{0};
};

struct ActiveTaskConfigDocument {
    std::string config_version;
    std::string json;
};

struct TaskPage {
    std::vector<TaskSummary> items;
    bool has_more{false};
    std::string next_cursor;
};

class TaskService {
public:
    TaskService(const TaskService&) = delete;
    TaskService& operator=(const TaskService&) = delete;
    RODAQ_API ~TaskService() noexcept;

    RODAQ_API Result<TaskId> create_task(const TaskConfig& config, const RequestIdentity& request);
    RODAQ_API Result<OperationId> configure(
        TaskId task_id, const TaskConfig& config, const RequestIdentity& request,
        const ControlPrecondition& precondition);
    RODAQ_API Result<OperationId> start(
        TaskId task_id, const RequestIdentity& request, const ControlPrecondition& precondition);
    RODAQ_API Result<OperationId> delete_data(
        TaskId task_id, DataId data_id, const RequestIdentity& request,
        const ControlPrecondition& precondition);
    RODAQ_API Result<OperationId> pause(
        TaskId task_id, const RequestIdentity& request, const ControlPrecondition& precondition);
    RODAQ_API Result<OperationId> resume(
        TaskId task_id, const RequestIdentity& request, const ControlPrecondition& precondition);
    RODAQ_API Result<OperationId> stop(
        TaskId task_id, const RequestIdentity& request, const ControlPrecondition& precondition);
    RODAQ_API Result<OperationId> reset(
        TaskId task_id, const RequestIdentity& request, const ControlPrecondition& precondition);
    RODAQ_API Result<OperationId> retire(
        TaskId task_id, const RequestIdentity& request, const ControlPrecondition& precondition);

    RODAQ_API Result<OperationId> trigger_boundary(
        TaskId task_id, const BoundaryRequest& boundary, const RequestIdentity& request,
        const ControlPrecondition& precondition);

    RODAQ_API Result<TaskSnapshot> get_task(TaskId task_id) const;
    RODAQ_API Result<TaskRuntimeSnapshot> get_runtime_snapshot(TaskId task_id) const;
    RODAQ_API Result<TaskConfig> get_active_config(TaskId task_id) const;
    RODAQ_API Result<ActiveTaskConfigDocument> get_active_config_document(TaskId task_id) const;
    RODAQ_API Result<TaskPage> list_tasks(const PageRequest& request) const;
    RODAQ_API Result<OperationSnapshot> get_operation(
        TaskId task_id, OperationId operation_id) const;
    RODAQ_API Result<OperationPage> list_operations(
        TaskId task_id, const PageRequest& request) const;

private:
    friend class daq::Composition;
    // Contract fixtures drive maintenance against real Catalog publication.
    friend struct TaskServiceContractAccess;
    // Composition supplies immutable Deployment admissions and execution lanes.
    static Result<std::unique_ptr<TaskService>> open(task::ServiceOptions options);
    Result<void> close_admission();
    Result<void> drain_shutdown(bool pending_only = false);
    Result<void> refresh_execution_facts(
        bool protect = false, std::optional<std::uint64_t> fence_monotonic_ns = {});
    Result<void> schedule_rotation(std::uint64_t now_monotonic);
    Result<void> reconcile_volume(
        data::VolumeSpaceCondition condition, std::uint64_t now_monotonic);
    Result<void> apply_retention(data::DataCatalog& catalog);
    bool shutdown_settled() const;
    struct State;
    explicit TaskService(std::shared_ptr<State> state) noexcept;
    Result<OperationId> lifecycle(
        TaskId task_id, OperationKind kind, const RequestIdentity& request,
        const ControlPrecondition& precondition);
    std::shared_ptr<State> state_;
};

}  // namespace rodaq
