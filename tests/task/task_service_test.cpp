#include <fstream>
#include <iterator>
#include "service_config.hpp"
#include "daq/composition.hpp"
#include "task/identity.hpp"
#include "task/task_service_state.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <memory>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace rodaq {

struct TaskServiceContractAccess {
    static Result<void> refresh(TaskService& service) { return service.refresh_execution_facts(); }
};

}  // namespace rodaq

namespace {

TEST(RuntimeRatesTest, IndependentCountersUnknownZeroAndInstanceBoundary) {
    rodaq::task::PublishedTask old;
    old.observed_at = std::chrono::steady_clock::now();
    old.runtime.freshness = rodaq::SnapshotFreshness::Fresh;
    rodaq::PipelineRuntimeSnapshot row;
    row.pipeline_id = 1;
    row.facts.emplace();
    row.facts->instance_id = "instance-a";
    row.facts->writer_progress_observed = true;
    row.facts->storage_physical_observed = true;
    row.facts->consumed_logical_bytes = 100;
    row.facts->storage_physical_bytes = 400;
    old.runtime.pipelines.push_back(row);
    auto next = old;
    next.observed_at += std::chrono::seconds{2};
    auto& facts = *next.runtime.pipelines[0].facts;
    facts.accepted_records = 1000;
    facts.consumed_logical_bytes += 20;
    facts.storage_physical_bytes += 60;
    facts.committed_physical_bytes += 80;
    rodaq::task::project_runtime_rates(next, &old);
    EXPECT_EQ(facts.consumed_logical_bytes_per_second.state(), rodaq::RateState::Known);
    EXPECT_DOUBLE_EQ(facts.consumed_logical_bytes_per_second.per_second(), 10.0);
    EXPECT_EQ(facts.storage_physical_bytes_per_second.state(), rodaq::RateState::Known);
    EXPECT_DOUBLE_EQ(facts.storage_physical_bytes_per_second.per_second(), 30.0);
    EXPECT_EQ(facts.durable_bytes_per_second.state(), rodaq::RateState::Known);
    EXPECT_DOUBLE_EQ(facts.durable_bytes_per_second.per_second(), 40.0);
    auto idle = old;
    idle.observed_at += std::chrono::seconds{2};
    rodaq::task::project_runtime_rates(idle, &old);
    EXPECT_EQ(
        idle.runtime.pipelines[0].facts->consumed_logical_bytes_per_second.state(),
        rodaq::RateState::Known);
    EXPECT_DOUBLE_EQ(
        idle.runtime.pipelines[0].facts->consumed_logical_bytes_per_second.per_second(), 0.0);
    auto fresh_instance = old;
    fresh_instance.observed_at += std::chrono::seconds{2};
    fresh_instance.runtime.pipelines[0].facts->instance_id = "instance-b";
    rodaq::task::project_runtime_rates(fresh_instance, &old);
    EXPECT_EQ(
        fresh_instance.runtime.pipelines[0].facts->consumed_logical_bytes_per_second.state(),
        rodaq::RateState::NotObserved);
    auto unknown = old;
    unknown.observed_at += std::chrono::seconds{2};
    unknown.runtime.pipelines[0].facts->storage_physical_observed = false;
    rodaq::task::project_runtime_rates(unknown, &old);
    EXPECT_EQ(
        unknown.runtime.pipelines[0].facts->storage_physical_bytes_per_second.state(),
        rodaq::RateState::NotObserved);
}

TEST(RuntimeValueTest, OutputStatesBorrowOnlyKnownPayloadAndPreserveKnownZero) {
    using namespace rodaq;
    EXPECT_EQ(CurrentSegmentOutput{}.state(), CurrentOutputState::NoSegment);
    EXPECT_EQ(CurrentSegmentOutput{}.known_snapshot(), nullptr);
    EXPECT_EQ(CurrentSegmentOutput::not_observed().state(), CurrentOutputState::NotObserved);
    EXPECT_EQ(CurrentSegmentOutput::not_observed().known_snapshot(), nullptr);
    EXPECT_EQ(CurrentSegmentOutput::unknown().state(), CurrentOutputState::Unknown);
    EXPECT_EQ(CurrentSegmentOutput::unknown().known_snapshot(), nullptr);
    auto current = CurrentSegmentOutput::observed({9, {"record", 0, 0, 0}});
    ASSERT_EQ(current.state(), CurrentOutputState::Known);
    ASSERT_NE(current.known_snapshot(), nullptr);
    EXPECT_EQ(current.known_snapshot()->segment_id, 9U);
    EXPECT_EQ(current.known_snapshot()->output.output_units, 0U);
    const auto copied = current;
    EXPECT_NE(current.known_snapshot(), copied.known_snapshot());
    EXPECT_EQ(copied.known_snapshot()->output.unit_name, "record");
    EXPECT_EQ(EndedSegmentOutput{}.state(), EndedOutputState::NoEndedSegment);
    EXPECT_EQ(EndedSegmentOutput{}.known_summary(), nullptr);
    EXPECT_EQ(EndedSegmentOutput::unknown().state(), EndedOutputState::Unknown);
    EXPECT_EQ(EndedSegmentOutput::unknown().known_summary(), nullptr);
    auto ended = EndedSegmentOutput::observed({"record", 0, 0, 0});
    ASSERT_EQ(ended.state(), EndedOutputState::Known);
    ASSERT_NE(ended.known_summary(), nullptr);
    EXPECT_EQ(ended.known_summary()->output_units, 0U);
}

TEST(RuntimeValueTest, ReceiveWindowUsesOneValidDeltaAndTimeForBothRates) {
    using namespace rodaq;
    using namespace std::chrono_literals;
    EXPECT_EQ(StreamReceiveWindow{}.state(), ReceivingState::NotObserved);
    for (const auto elapsed : {0ns, -1ns}) {
        EXPECT_EQ(
            StreamReceiveWindow::from_delta(1, 4, elapsed).state(), ReceivingState::NotObserved);
    }
    EXPECT_EQ(StreamReceiveWindow::from_delta(0, 4, 1s).state(), ReceivingState::NotObserved);
    const auto idle = StreamReceiveWindow::from_delta(0, 0, 2s);
    ASSERT_EQ(idle.state(), ReceivingState::Inactive);
    EXPECT_DOUBLE_EQ(idle.records_per_second(), 0);
    EXPECT_DOUBLE_EQ(idle.logical_bytes_per_second(), 0);
    const auto active = StreamReceiveWindow::from_delta(3, 12, 2s);
    ASSERT_EQ(active.state(), ReceivingState::Active);
    EXPECT_DOUBLE_EQ(active.records_per_second(), 1.5);
    EXPECT_DOUBLE_EQ(active.logical_bytes_per_second(), 6);
    const auto empty_payload = StreamReceiveWindow::from_delta(3, 0, 2s);
    ASSERT_EQ(empty_payload.state(), ReceivingState::Active);
    EXPECT_DOUBLE_EQ(empty_payload.records_per_second(), 1.5);
    EXPECT_DOUBLE_EQ(empty_payload.logical_bytes_per_second(), 0);
    EXPECT_EQ(RateFacts{}.state(), RateState::NotObserved);
    EXPECT_EQ(RateFacts::unknown().state(), RateState::Unknown);
    for (const auto bad :
         {-1.0, std::numeric_limits<double>::infinity(),
          std::numeric_limits<double>::quiet_NaN()}) {
        EXPECT_EQ(RateFacts::from_sample(bad).state(), RateState::Unknown);
    }
    const auto zero = RateFacts::from_sample(0);
    ASSERT_EQ(zero.state(), RateState::Known);
    EXPECT_DOUBLE_EQ(zero.per_second(), 0);
}

TEST(RuntimeRatesTest, RollbackTrustAndGenerationAreIndependentAndNeverReuseOldRates) {
    using namespace rodaq;
    task::PublishedTask old;
    old.observed_at = std::chrono::steady_clock::now();
    old.runtime.freshness = SnapshotFreshness::Fresh;
    old.runtime.control_generation = 7;
    PipelineRuntimeSnapshot row;
    row.pipeline_id = 1;
    row.facts.emplace();
    row.facts->instance_id = "instance-a";
    row.facts->control_generation = 7;
    row.facts->writer_progress_observed = true;
    row.facts->storage_physical_observed = true;
    row.facts->consumed_logical_bytes = 100;
    row.facts->storage_physical_bytes = 100;
    row.facts->committed_physical_bytes = 100;
    row.streams.push_back({1, "first", {}, StreamRuntimeFacts{}});
    row.streams[0].facts->received_records = 5;
    row.streams[0].facts->received_logical_bytes = 20;
    old.runtime.pipelines.push_back(row);
    auto next = old;
    next.observed_at += std::chrono::seconds{2};
    auto& facts = *next.runtime.pipelines[0].facts;
    facts.consumed_logical_bytes = 80;
    facts.storage_physical_bytes = 140;
    facts.committed_physical_bytes = 160;
    auto& stream = *next.runtime.pipelines[0].streams[0].facts;
    stream.received_records = 7;
    stream.received_logical_bytes = 28;
    task::project_runtime_rates(next, &old);
    EXPECT_EQ(facts.consumed_logical_bytes_per_second.state(), RateState::Unknown);
    ASSERT_EQ(facts.storage_physical_bytes_per_second.state(), RateState::Known);
    EXPECT_DOUBLE_EQ(facts.storage_physical_bytes_per_second.per_second(), 20);
    ASSERT_EQ(facts.durable_bytes_per_second.state(), RateState::Known);
    EXPECT_DOUBLE_EQ(facts.durable_bytes_per_second.per_second(), 30);
    ASSERT_EQ(stream.receive_window.state(), ReceivingState::Active);
    EXPECT_DOUBLE_EQ(stream.receive_window.records_per_second(), 1);
    EXPECT_DOUBLE_EQ(stream.receive_window.logical_bytes_per_second(), 4);
    for (unsigned change = 0; change < 4; ++change) {
        auto changed = next;
        switch (change) {
            case 0:
                ++changed.runtime.control_generation;
                break;
            case 1:
                ++changed.runtime.pipelines[0].facts->control_generation;
                break;
            case 2:
                changed.runtime.pipelines[0].facts->instance_id = "instance-b";
                break;
            case 3:
                changed.observed_at = old.observed_at;
                break;
        }
        task::project_runtime_rates(changed, &old);
        EXPECT_EQ(
            changed.runtime.pipelines[0].facts->storage_physical_bytes_per_second.state(),
            RateState::NotObserved);
        EXPECT_EQ(
            changed.runtime.pipelines[0].streams[0].facts->receive_window.state(),
            ReceivingState::NotObserved);
    }
}

namespace fs = std::filesystem;
namespace task = rodaq::task;
using rodaq::ControlPrecondition;
using rodaq::DesiredState;
using rodaq::OperationKind;
using rodaq::OperationState;
using rodaq::RequestIdentity;
using rodaq::StatusCode;
using namespace std::chrono_literals;

class TaskServiceTest : public testing::Test {
protected:
    void SetUp() override {
        std::array<char, 40> pattern{};
        const std::string prefix = "/tmp/rodaq-service-XXXXXX";
        std::copy(prefix.begin(), prefix.end(), pattern.begin());
        const auto* created = mkdtemp(pattern.data());
        ASSERT_NE(created, nullptr);
        root_ = created;
        ASSERT_TRUE(fs::create_directory(root_ / "state"));
        ASSERT_TRUE(fs::create_directory(root_ / "packages"));
        fs::copy(
            RODAQ_SERVICE_ACQUISITION_PACKAGE, root_ / "packages/acquisition",
            fs::copy_options::recursive);
        fs::copy(
            RODAQ_SERVICE_STORAGE_PACKAGE, root_ / "packages/storage", fs::copy_options::recursive);
        auto manager = rodaq::test::service_plugins(root_ / "packages");
        ASSERT_TRUE(manager.ok());
        manager_ = std::move(manager.value());
        auto lane = rodaq::ExecutionLane::create(1, 8);
        ASSERT_TRUE(lane.ok());
        lane_ = std::move(lane.value());
        auto control = rodaq::ExecutionLane::create(2, 8);
        ASSERT_TRUE(control.ok());
        control_lane_ = std::move(control.value());
        options_ = rodaq::test::service_options(root_ / "state", manager_, lane_, control_lane_);
        auto config = rodaq::test::service_config();
        ASSERT_TRUE(config.ok());
        config_ = std::move(config.value());
    }

    void TearDown() override {
        service_.reset();
        if (lane_) {
            EXPECT_TRUE(lane_->shutdown(std::chrono::steady_clock::now() + 2s).ok());
        }
        if (control_lane_) {
            EXPECT_TRUE(control_lane_->shutdown(std::chrono::steady_clock::now() + 2s).ok());
        }
        if (manager_) {
            EXPECT_TRUE(manager_->shutdown(rodaq::plugin::Deadline::after(2s).value()).ok());
        }
        manager_.reset();
        std::error_code ignored;
        fs::remove_all(root_, ignored);
    }

    void open_service() {
        auto service = rodaq::daq::Composition::open_task_service(options_);
        ASSERT_TRUE(service.ok()) << static_cast<int>(service.status().code());
        service_ = std::move(service.value());
    }

    void restart() {
        service_.reset();
        ASSERT_TRUE(lane_->shutdown(std::chrono::steady_clock::now() + 2s).ok());
        ASSERT_TRUE(control_lane_->shutdown(std::chrono::steady_clock::now() + 2s).ok());
        auto next = rodaq::ExecutionLane::create(1, 8);
        ASSERT_TRUE(next.ok());
        lane_ = std::move(next.value());
        options_.create_lane = lane_;
        auto control = rodaq::ExecutionLane::create(2, 8);
        ASSERT_TRUE(control.ok());
        control_lane_ = std::move(control.value());
        options_.control_lane = control_lane_;
        open_service();
    }

    fs::path root_;
    std::shared_ptr<rodaq::plugin::PluginManager> manager_;
    std::shared_ptr<rodaq::ExecutionLane> lane_;
    std::shared_ptr<rodaq::ExecutionLane> control_lane_;
    task::ServiceOptions options_;
    rodaq::TaskConfig config_;
    std::unique_ptr<rodaq::TaskService> service_;
};

TEST_F(TaskServiceTest, CreateAssignsStableIdsAndSurvivesRestartAsStoppedWithEmptyOperations) {
    open_service();
    auto created = service_->create_task(config_, RequestIdentity{"create-1"});
    ASSERT_TRUE(created.ok()) << created.status().message();
    const auto task_id = created.value();

    // Same request_key + same config returns same task_id (in-process idempotency).
    auto dup = service_->create_task(config_, RequestIdentity{"create-1"});
    ASSERT_TRUE(dup.ok());
    EXPECT_EQ(dup.value(), task_id);

    // Same request_key + different config -> Conflict.
    auto changed = config_;
    changed.name = "changed";
    EXPECT_EQ(
        service_->create_task(changed, RequestIdentity{"create-1"}).status().code(),
        StatusCode::Conflict);

    auto detail = service_->get_task(task_id);
    ASSERT_TRUE(detail.ok());
    EXPECT_EQ(detail.value().desired_state, DesiredState::Stopped);
    EXPECT_EQ(detail.value().control_generation, 1ULL);
    auto active_cfg = service_->get_active_config(task_id);
    ASSERT_TRUE(active_cfg.ok());
    EXPECT_EQ(active_cfg.value().pipelines[0].pipeline_id, 1ULL);
    EXPECT_EQ(active_cfg.value().pipelines[0].streams[0].stream_id, 1ULL);

    // Configure updates active_config_version and advances control_generation.
    auto cfg_update = active_cfg.value();
    cfg_update.name = "renamed";
    auto op = service_->configure(
        task_id, cfg_update, RequestIdentity{"cfg-1"}, ControlPrecondition{true, 1});
    ASSERT_TRUE(op.ok()) << op.status().message();

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
        auto snap = service_->get_operation(task_id, op.value());
        if (snap.ok() && snap.value().state == OperationState::Succeeded) {
            break;
        }
        std::this_thread::sleep_for(5ms);
    }
    auto op_snap = service_->get_operation(task_id, op.value());
    ASSERT_TRUE(op_snap.ok());
    EXPECT_EQ(op_snap.value().state, OperationState::Succeeded);

    // Restart: Task survives as Stopped with updated config; in-memory Operation returns NotFound!
    restart();
    auto after_restart = service_->get_task(task_id);
    ASSERT_TRUE(after_restart.ok());
    EXPECT_EQ(after_restart.value().desired_state, DesiredState::Stopped);
    EXPECT_EQ(after_restart.value().control_generation, 1ULL);
    auto after_cfg = service_->get_active_config(task_id);
    ASSERT_TRUE(after_cfg.ok());
    EXPECT_EQ(after_cfg.value().name, "renamed");
    EXPECT_EQ(service_->get_operation(task_id, op.value()).status().code(), StatusCode::NotFound);
    auto ops_page = service_->list_operations(task_id, {"", 10});
    ASSERT_TRUE(ops_page.ok());
    EXPECT_TRUE(ops_page.value().items.empty());
}

TEST_F(TaskServiceTest, CreateSyncFailureRollsBackAndPreservesPreviousRequestIdentity) {
    using rodaq::persistence::FileStep;
    int syncs = 0;
    bool fail = false;
    options_.max_tasks = 2;
    options_.store.history.max_entries = 1;
    options_.file_faults = [&](FileStep step) {
        if (fail && step == FileStep::SyncDirectory && ++syncs == 3) {
            return EIO;
        }
        return 0;
    };
    open_service();
    ASSERT_TRUE(service_);
    auto first = service_->create_task(config_, {"first"});
    ASSERT_TRUE(first.ok());
    fail = true;
    auto rejected = service_->create_task(config_, {"second"});
    EXPECT_EQ(rejected.status().code(), StatusCode::Unavailable);
    EXPECT_EQ(syncs, 4);
    fail = false;
    EXPECT_EQ(service_->create_task(config_, {"first"}).value(), first.value());
    auto page = service_->list_tasks({"", 10});
    ASSERT_TRUE(page.ok());
    EXPECT_EQ(page.value().items.size(), 1U);
    EXPECT_EQ(
        std::distance(fs::directory_iterator(root_ / "state/tasks"), fs::directory_iterator{}), 1);
    auto retry = service_->create_task(config_, {"second"});
    ASSERT_TRUE(retry.ok());
    EXPECT_TRUE(service_->get_task(retry.value()).ok());
    EXPECT_TRUE(service_->get_runtime_snapshot(retry.value()).ok());
    EXPECT_EQ(service_->create_task(config_, {"second"}).value(), retry.value());
    restart();
    auto restored = service_->list_tasks({"", 10});
    ASSERT_TRUE(restored.ok());
    EXPECT_EQ(restored.value().items.size(), 2U);
    EXPECT_TRUE(service_->get_task(first.value()).ok());
    EXPECT_TRUE(service_->get_task(retry.value()).ok());
}

TEST_F(TaskServiceTest, UncertainCreateRollbackBlocksFurtherCreatesUntilRestart) {
    using rodaq::persistence::FileStep;
    int syncs = 0;
    bool fail = false;
    options_.file_faults = [&](FileStep step) {
        return fail && step == FileStep::SyncDirectory && ++syncs >= 3 ? EIO : 0;
    };
    open_service();
    ASSERT_TRUE(service_);
    fail = true;
    auto rejected = service_->create_task(config_, {"uncertain"});
    EXPECT_EQ(rejected.status().code(), StatusCode::Unavailable);
    EXPECT_EQ(syncs, 4);
    fail = false;
    EXPECT_EQ(
        service_->create_task(config_, {"uncertain"}).status().code(), StatusCode::Unavailable);
    EXPECT_EQ(
        service_->create_task(config_, {"different"}).status().code(), StatusCode::Unavailable);
    auto page = service_->list_tasks({"", 10});
    ASSERT_TRUE(page.ok());
    EXPECT_TRUE(page.value().items.empty());
    restart();
    auto restored = service_->list_tasks({"", 10});
    ASSERT_TRUE(restored.ok());
    EXPECT_TRUE(restored.value().items.empty());
    EXPECT_TRUE(service_->create_task(config_, {"uncertain"}).ok());
}

TEST_F(TaskServiceTest, MaxTasksLimitAndAdmissionValidationRejectInvalidConfigs) {
    options_.max_tasks = 1;
    open_service();

    auto bad_plugin = config_;
    bad_plugin.pipelines[0].acquisition.plugin_id = "com.unknown.acq";
    EXPECT_EQ(
        service_->create_task(bad_plugin, RequestIdentity{"bad-1"}).status().code(),
        StatusCode::PermissionDenied);

    auto first = service_->create_task(config_, RequestIdentity{"ok-1"});
    ASSERT_TRUE(first.ok());
    EXPECT_EQ(
        service_->create_task(config_, RequestIdentity{"ok-2"}).status().code(),
        StatusCode::ResourceExhausted);
}

TEST_F(TaskServiceTest, ProfileLimitsApplyToSegmentTargetsButNotRetentionTargets) {
    options_.resource_profiles = {{"basic", 128, 1}};
    open_service();
    ASSERT_TRUE(service_);
    auto candidate = config_;
    auto& pipeline = candidate.pipelines.front();
    pipeline.segment_policy.targets = rodaq::LimitTargets::physical_bytes(129).value();
    EXPECT_EQ(
        service_->create_task(candidate, {"over-hard-limit"}).status().code(),
        StatusCode::InvalidArgument);
    pipeline.segment_policy.targets = rodaq::LimitTargets::physical_bytes(128).value();
    auto extra = pipeline.streams.front();
    extra.stream_key = "extra";
    pipeline.streams.push_back(extra);
    EXPECT_EQ(
        service_->create_task(candidate, {"over-stream-limit"}).status().code(),
        StatusCode::ResourceExhausted);
    pipeline.streams.pop_back();
    pipeline.retention_policy.mode = rodaq::RetentionMode::Rolling;
    pipeline.retention_policy.targets = rodaq::LimitTargets::physical_bytes(129).value();
    const auto created = service_->create_task(candidate, {"at-hard-limit"});
    ASSERT_TRUE(created.ok());
    const auto active = service_->get_active_config(created.value());
    ASSERT_TRUE(active.ok());
    EXPECT_EQ(active.value().pipelines.front().segment_policy.targets.physical_bytes_value(), 128U);
    EXPECT_EQ(
        active.value().pipelines.front().retention_policy.targets.physical_bytes_value(), 129U);
    auto changed = active.value();
    changed.pipelines.front().segment_policy.targets =
        rodaq::LimitTargets::physical_bytes(129).value();
    EXPECT_EQ(
        service_->configure(created.value(), changed, {"configure-over-limit"}, {true, 1})
            .status()
            .code(),
        StatusCode::InvalidArgument);
    EXPECT_TRUE(service_->create_task(candidate, {"at-hard-limit"}).value() == created.value());
}

TEST_F(TaskServiceTest, ConcurrentCreateRequestsRespectSlotLimits) {
    options_.max_tasks = 2;
    open_service();
    std::vector<std::future<rodaq::Result<rodaq::TaskId>>> calls;
    for (int i = 0; i < 6; ++i) {
        calls.push_back(std::async(std::launch::async, [&, i] {
            return service_->create_task(config_, RequestIdentity{"conc-" + std::to_string(i)});
        }));
    }
    std::vector<rodaq::TaskId> succeeded;
    for (auto& fut : calls) {
        auto result = fut.get();
        if (result.ok()) {
            succeeded.push_back(result.value());
        } else {
            EXPECT_EQ(result.status().code(), StatusCode::ResourceExhausted);
        }
    }
    ASSERT_EQ(succeeded.size(), 2U);
    EXPECT_NE(succeeded[0], succeeded[1]);
    restart();
    auto page = service_->list_tasks({"", 10});
    ASSERT_TRUE(page.ok());
    ASSERT_EQ(page.value().items.size(), succeeded.size());
    for (const auto& id : succeeded) {
        EXPECT_TRUE(service_->get_task(id).ok());
    }
}

TEST_F(TaskServiceTest, RejectedResetAndRetireDispatchCompleteAndReleaseControl) {
    auto cleanup = rodaq::ExecutionLane::create(1, 1);
    ASSERT_TRUE(cleanup.ok());
    ASSERT_TRUE(cleanup.value()->shutdown(std::chrono::steady_clock::now() + 2s).ok());
    auto execution = std::make_shared<task::RunExecutionOptions>();
    execution->cleanup_lane = cleanup.value();
    options_.execution = execution;
    open_service();
    ASSERT_TRUE(service_);
    auto id = service_->create_task(config_, {"create"});
    ASSERT_TRUE(id.ok());

    auto reset = service_->reset(id.value(), {"reset"}, {true, 1});
    ASSERT_TRUE(reset.ok());
    const auto reset_result = service_->get_operation(id.value(), reset.value());
    ASSERT_TRUE(reset_result.ok());
    EXPECT_EQ(reset_result.value().state, OperationState::Failed);
    EXPECT_EQ(reset_result.value().status_code, StatusCode::InvalidState);
    EXPECT_EQ(service_->reset(id.value(), {"reset"}, {true, 1}).value(), reset.value());

    auto retire = service_->retire(id.value(), {"retire"}, {true, 2});
    ASSERT_TRUE(retire.ok());
    const auto retire_result = service_->get_operation(id.value(), retire.value());
    ASSERT_TRUE(retire_result.ok());
    EXPECT_EQ(retire_result.value().state, OperationState::Failed);
    EXPECT_EQ(retire_result.value().status_code, StatusCode::InvalidState);
    EXPECT_TRUE(service_->reset(id.value(), {"retry"}, {true, 3}).ok());
}

TEST_F(TaskServiceTest, ThrowingDataCallbacksCompleteResetAndRetire) {
    auto execution = std::make_shared<task::RunExecutionOptions>();
    execution->cleanup_lane = control_lane_;
    execution->data.reset_targets = [](rodaq::TaskId) -> rodaq::Result<std::vector<rodaq::DataId>> {
        throw std::bad_alloc();
    };
    execution->data.delete_for_reset = [](rodaq::DataId, auto) -> rodaq::Result<void> {
        return {};
    };
    execution->data.retire_eligible = [](rodaq::TaskId) -> rodaq::Result<bool> {
        throw std::runtime_error("data eligibility");
    };
    options_.execution = execution;
    open_service();
    ASSERT_TRUE(service_);
    auto id = service_->create_task(config_, {"create"});
    ASSERT_TRUE(id.ok());

    const auto check_failure = [&](rodaq::OperationId operation, StatusCode failure) {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        auto result = service_->get_operation(id.value(), operation);
        while (result.ok() && result.value().state == OperationState::InProgress &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
            result = service_->get_operation(id.value(), operation);
        }
        ASSERT_TRUE(result.ok());
        EXPECT_EQ(result.value().state, OperationState::Failed);
        EXPECT_EQ(result.value().status_code, failure);
    };
    const auto reset = service_->reset(id.value(), {"reset"}, {true, 1});
    ASSERT_TRUE(reset.ok());
    check_failure(reset.value(), StatusCode::ResourceExhausted);
    const auto retire = service_->retire(id.value(), {"retire"}, {true, 2});
    ASSERT_TRUE(retire.ok());
    check_failure(retire.value(), StatusCode::Internal);
    EXPECT_TRUE(service_->get_task(id.value()).ok());
}

TEST_F(TaskServiceTest, ActiveConfigUncertainRenameFencesReadsAndMutationsUntilRestart) {
    using rodaq::persistence::FileStep;
    int syncs = 0;
    bool fail = false;
    options_.file_faults = [&](FileStep step) {
        return fail && step == FileStep::SyncDirectory && ++syncs == 2 ? EIO : 0;
    };
    open_service();
    ASSERT_TRUE(service_);
    auto id = service_->create_task(config_, {"create"});
    ASSERT_TRUE(id.ok());
    const auto old = service_->get_active_config_document(id.value());
    ASSERT_TRUE(old.ok());
    auto config = service_->get_active_config(id.value()).value();
    config.name = "published-but-uncertain";
    fail = true;
    auto result = service_->configure(id.value(), config, {"configure"}, {true, 1});
    fail = false;
    EXPECT_EQ(result.status().code(), StatusCode::Unavailable);
    EXPECT_EQ(syncs, 2);
    EXPECT_EQ(service_->get_active_config(id.value()).status().code(), StatusCode::Unavailable);
    EXPECT_EQ(
        service_->get_active_config_document(id.value()).status().code(), StatusCode::Unavailable);
    const auto snapshot = service_->get_task(id.value());
    ASSERT_TRUE(snapshot.ok());
    EXPECT_EQ(snapshot.value().execution_condition, rodaq::ExecutionCondition::Protected);
    EXPECT_TRUE(snapshot.value().active_config_version.empty());
    EXPECT_EQ(
        service_->configure(id.value(), config, {"retry"}, {}).status().code(),
        StatusCode::Unavailable);
    EXPECT_EQ(service_->start(id.value(), {"start"}, {}).status().code(), StatusCode::Unavailable);
    EXPECT_EQ(service_->reset(id.value(), {"reset"}, {}).status().code(), StatusCode::Unavailable);
    EXPECT_EQ(
        service_->retire(id.value(), {"retire"}, {}).status().code(), StatusCode::Unavailable);
    restart();
    auto current = service_->get_active_config_document(id.value());
    ASSERT_TRUE(current.ok());
    EXPECT_NE(current.value().config_version, old.value().config_version);
    auto decoded = rodaq::parse_task_config(current.value().json);
    ASSERT_TRUE(decoded.ok());
    EXPECT_EQ(decoded.value().name, config.name);
    EXPECT_EQ(decoded.value().pipelines[0].pipeline_id, config.pipelines[0].pipeline_id);
    EXPECT_EQ(
        decoded.value().pipelines[0].streams[0].stream_id,
        config.pipelines[0].streams[0].stream_id);
}

TEST_F(TaskServiceTest, ActiveConfigDocumentUsesOneImmutableSnapshotDuringConfigure) {
    using rodaq::persistence::FileStep;
    std::promise<void> entered, release;
    auto entered_future = entered.get_future();
    auto release_future = release.get_future();
    std::atomic<bool> block{false};
    int syncs = 0;
    options_.file_faults = [&](FileStep step) {
        if (block && step == FileStep::SyncDirectory && ++syncs == 2) {
            entered.set_value();
            release_future.wait();
        }
        return 0;
    };
    open_service();
    ASSERT_TRUE(service_);
    auto id = service_->create_task(config_, {"create"});
    ASSERT_TRUE(id.ok());
    auto old = service_->get_active_config_document(id.value());
    ASSERT_TRUE(old.ok());
    auto config = service_->get_active_config(id.value()).value();
    config.name = "next";
    block = true;
    auto update = std::async(std::launch::async, [&] {
        return service_->configure(id.value(), config, {"configure"}, {true, 1});
    });
    const bool reached = entered_future.wait_for(2s) == std::future_status::ready;
    EXPECT_TRUE(reached);
    // Do not strand the persistence lane if a check fails.
    auto during = service_->get_active_config_document(id.value());
    release.set_value();
    auto applied = update.get();
    block = false;
    ASSERT_TRUE(applied.ok()) << applied.status().message();
    ASSERT_TRUE(during.ok());
    EXPECT_EQ(during.value().config_version, old.value().config_version);
    EXPECT_EQ(during.value().json, old.value().json);
    auto now = service_->get_active_config_document(id.value());
    ASSERT_TRUE(now.ok());
    EXPECT_NE(now.value().config_version, old.value().config_version);
    auto parsed = rodaq::parse_task_config(now.value().json);
    ASSERT_TRUE(parsed.ok());
    EXPECT_EQ(parsed.value().name, "next");
    EXPECT_EQ(parsed.value().pipelines[0].pipeline_id, config.pipelines[0].pipeline_id);
    EXPECT_EQ(
        parsed.value().pipelines[0].streams[0].stream_id, config.pipelines[0].streams[0].stream_id);
    const auto path = root_ / "state/tasks" / rodaq::to_string(id.value()) / "configs" /
                      (now.value().config_version + ".json");
    std::ifstream bytes(path, std::ios::binary);
    EXPECT_EQ(now.value().json, std::string(std::istreambuf_iterator<char>(bytes), {}));
}

TEST_F(TaskServiceTest, TwoPipelinePolicyReplayPreservesIdsAndRestartAuthority) {
    auto second = config_.pipelines.front();
    second.streams.front().stream_key = "other";
    second.acquisition.json = R"({"streams":["other"]})";
    config_.pipelines.push_back(second);
    open_service();
    auto id = service_->create_task(config_, {"two-pipelines"});
    ASSERT_TRUE(id.ok());
    const auto before = service_->get_active_config(id.value()).value();
    auto changed = before;
    changed.pipelines[1].segment_policy.targets = rodaq::LimitTargets::physical_bytes(128).value();
    const auto op = service_->configure(id.value(), changed, {"change-b"}, {true, 1});
    ASSERT_TRUE(op.ok());
    EXPECT_EQ(
        service_->configure(id.value(), changed, {"change-b"}, {true, 1}).value(), op.value());
    auto conflict = changed;
    conflict.pipelines[1].segment_policy.targets = rodaq::LimitTargets::physical_bytes(129).value();
    EXPECT_EQ(
        service_->configure(id.value(), conflict, {"change-b"}, {true, 1}).status().code(),
        StatusCode::Conflict);
    const auto active = service_->get_active_config(id.value()).value();
    ASSERT_EQ(active.pipelines.size(), 2U);
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(active.pipelines[i].pipeline_id, before.pipelines[i].pipeline_id);
        EXPECT_EQ(
            active.pipelines[i].streams.front().stream_id,
            before.pipelines[i].streams.front().stream_id);
    }
    EXPECT_EQ(
        active.pipelines[0].segment_policy.targets.duration_value(),
        before.pipelines[0].segment_policy.targets.duration_value());
    EXPECT_EQ(active.pipelines[1].segment_policy.targets.physical_bytes_value(), 128U);
    const auto doc = service_->get_active_config_document(id.value()).value();
    restart();
    EXPECT_EQ(service_->get_active_config_document(id.value()).value().json, doc.json);
    EXPECT_EQ(
        service_->get_active_config_document(id.value()).value().config_version,
        doc.config_version);
    EXPECT_EQ(
        service_->get_operation(id.value(), op.value()).status().code(), StatusCode::NotFound);
}

TEST_F(TaskServiceTest, ConfigureObserverTimeoutRetainsPublicationOwnerAndReplay) {
    using rodaq::persistence::FileStep;
    std::promise<void> entered, release;
    auto entered_future = entered.get_future();
    auto released = release.get_future().share();
    std::atomic<bool> armed{false};
    options_.request_wait = 100ms;
    options_.file_faults = [&](FileStep step) {
        if (armed && step == FileStep::Publish) {
            armed = false;
            entered.set_value();
            (void)released.wait_for(2s);
        }
        return 0;
    };
    open_service();
    auto id = service_->create_task(config_, {"create"});
    ASSERT_TRUE(id.ok());
    const auto old = service_->get_active_config_document(id.value()).value();
    auto changed = service_->get_active_config(id.value()).value();
    changed.name = "actual-late-publication";
    armed = true;
    auto call = std::async(std::launch::async, [&] {
        return service_->configure(id.value(), changed, {"late"}, {true, 1});
    });
    EXPECT_EQ(entered_future.wait_for(1s), std::future_status::ready);
    const auto observed = call.get();
    EXPECT_EQ(observed.status().code(), StatusCode::DeadlineExceeded);
    EXPECT_EQ(service_->get_active_config_document(id.value()).value().json, old.json);
    EXPECT_EQ(
        service_->configure(id.value(), changed, {"overlap"}, {true, 1}).status().code(),
        StatusCode::InvalidState);
    release.set_value();
    ASSERT_TRUE(control_lane_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    const auto replay = service_->configure(id.value(), changed, {"late"}, {true, 1});
    ASSERT_TRUE(replay.ok()) << replay.status().message();
    const auto actual = service_->get_active_config_document(id.value()).value();
    EXPECT_NE(actual.config_version, old.config_version);
    const auto path = root_ / "state/tasks" / rodaq::to_string(id.value()) / "configs" /
                      (actual.config_version + ".json");
    std::ifstream bytes(path, std::ios::binary);
    EXPECT_EQ(actual.json, std::string(std::istreambuf_iterator<char>(bytes), {}));
    EXPECT_EQ(
        service_->get_operation(id.value(), replay.value()).value().state,
        OperationState::Succeeded);
}

class ConfigurePublicationSequenceTest : public TaskServiceTest,
                                         public testing::WithParamInterface<bool> {};

TEST_P(
    ConfigurePublicationSequenceTest,
    IndependentConfigurePublicationDoesNotRegressSnapshotSequence) {
    using rodaq::persistence::FileStep;
    std::promise<void> entered, release;
    auto reached = entered.get_future();
    auto released = release.get_future().share();
    std::atomic<bool> armed{false};
    std::atomic<bool> configuring{false};
    unsigned syncs = 0;
    options_.request_wait = 2s;
    options_.file_faults = [&](FileStep step) {
        if (step == FileStep::Publish && armed.exchange(false)) {
            entered.set_value();
            (void)released.wait_for(3s);
        }
        if (configuring && step == FileStep::SyncDirectory && ++syncs == 2 && GetParam()) {
            return EIO;
        }
        return 0;
    };
    open_service();
    ASSERT_TRUE(service_);
    auto id = service_->create_task(config_, {"independent-create"});
    ASSERT_TRUE(id.ok());
    auto changed = service_->get_active_config(id.value()).value();
    changed.name = "independent-config";
    configuring = true;
    armed = true;
    auto update = std::async(std::launch::async, [&] {
        return service_->configure(id.value(), changed, {"independent-config"}, {true, 1});
    });
    const bool ready = reached.wait_for(1s) == std::future_status::ready;
    EXPECT_TRUE(ready);
    // Same production observation path as Composition::observe().
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(rodaq::TaskServiceContractAccess::refresh(*service_).ok());
    }
    const auto before = service_->get_task(id.value());
    const auto runtime_before = service_->get_runtime_snapshot(id.value());
    release.set_value();
    auto result = update.get();
    configuring = false;
    if (GetParam()) {
        EXPECT_EQ(result.status().code(), StatusCode::Unavailable);
    } else {
        ASSERT_TRUE(result.ok()) << result.status().message();
    }
    ASSERT_TRUE(before.ok());
    ASSERT_TRUE(runtime_before.ok());
    const auto after = service_->get_task(id.value());
    const auto runtime_after = service_->get_runtime_snapshot(id.value());
    ASSERT_TRUE(after.ok());
    ASSERT_TRUE(runtime_after.ok());
    EXPECT_EQ(after.value().control_generation, 2U);
    EXPECT_GT(after.value().snapshot_sequence, before.value().snapshot_sequence);
    EXPECT_GT(runtime_after.value().snapshot_sequence, runtime_before.value().snapshot_sequence);
    EXPECT_EQ(after.value().snapshot_sequence, runtime_after.value().snapshot_sequence);
    EXPECT_EQ(after.value().control_generation, runtime_after.value().control_generation);
    if (GetParam()) {
        EXPECT_EQ(after.value().execution_condition, rodaq::ExecutionCondition::Protected);
        EXPECT_EQ(
            service_->get_active_config_document(id.value()).status().code(),
            StatusCode::Unavailable);
    }
    EXPECT_TRUE(rodaq::TaskServiceContractAccess::refresh(*service_).ok());
    const auto final_task = service_->get_task(id.value()).value();
    const auto final_runtime = service_->get_runtime_snapshot(id.value()).value();
    EXPECT_EQ(final_task.snapshot_sequence, final_runtime.snapshot_sequence);
    EXPECT_EQ(final_task.control_generation, final_runtime.control_generation);
    if (GetParam()) {
        EXPECT_EQ(final_task.snapshot_sequence, after.value().snapshot_sequence);
    } else {
        EXPECT_GT(final_task.snapshot_sequence, after.value().snapshot_sequence);
    }
}

INSTANTIATE_TEST_SUITE_P(ActiveAuthority, ConfigurePublicationSequenceTest, testing::Bool());

}  // namespace
