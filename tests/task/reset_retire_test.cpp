#include <rodaq/daq/runtime.hpp>
#include <rodaq/task/config.hpp>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;
using namespace std::chrono_literals;
using rodaq::ControlPrecondition;
using rodaq::DesiredState;
using rodaq::OperationId;
using rodaq::OperationState;
using rodaq::RequestIdentity;
using rodaq::StatusCode;
using rodaq::TaskConfig;
using rodaq::TaskId;

class ResetRetireTest : public testing::Test {
protected:
    void SetUp() override {
        root_ = fs::temp_directory_path() /
                ("rodaq-reset-retire-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(root_ / "packages");
        fs::create_directories(root_ / "state");
        fs::create_directories(root_ / "volume");
        fs::copy(
            fs::path(RODAQ_RESET_STORAGE_PACKAGE) / "rodaq.fake.storage",
            root_ / "packages/rodaq.fake.storage", fs::copy_options::recursive);
        fs::copy(
            fs::path(RODAQ_RESET_ACQUISITION_PACKAGE) / "rodaq.fake.acquisition",
            root_ / "packages/rodaq.fake.acquisition", fs::copy_options::recursive);
    }

    void TearDown() override {
        if (runtime_) {
            (void)runtime_->shutdown(std::chrono::steady_clock::now() + 5s);
            runtime_.reset();
        }
        std::error_code ignored;
        fs::remove_all(root_, ignored);
    }

    rodaq::DaqOpenOptions make_options(rodaq::DaqOpenMode mode) {
        rodaq::DaqOpenOptions opts;
        opts.state_root = root_ / "state";
        opts.volume_root = root_ / "volume";
        opts.mode = mode;
        opts.plugin_search_paths = {root_ / "packages"};
        opts.qualified_runtime_profile_id = "test-reset-retire";
        opts.max_tasks = 1;
        opts.max_pipelines_per_task = 2;
        opts.volume.name = "local";
        opts.volume.max_managed_bytes = 256ull * 1024 * 1024;
        opts.volume.max_commit_bytes = 32ull * 1024 * 1024;
        opts.volume.stop_free_bytes = 1024;
        opts.volume.low_free_bytes = 2048;
        opts.volume.recovery_free_bytes = 4096;
        opts.volume.max_segments = 8;
        opts.volume.max_commit_slots = 4;
        opts.volume.max_data_per_volume = 64;

        rodaq::DaqResourceProfile profile;
        profile.name = "basic";
        profile.max_records = 64;
        profile.max_logical_bytes = 4096;
        profile.payload_pool_bytes = 32768;
        profile.max_payload_bytes = 256;
        profile.payload_min_chunk_bytes = 256;
        profile.payload_max_chunks = 64;
        profile.queue_capacity = 32;
        profile.callback_concurrency = 2;
        profile.max_segment_physical_bytes = 1024 * 1024;
        profile.segment_reservation_bytes = 2 * 1024 * 1024;
        profile.max_segment_records = 1000;
        profile.max_segment_input_bytes = 256 * 1024;
        profile.max_batch_records = 16;
        profile.max_batch_input_bytes = 4096;
        profile.max_streams = 8;
        profile.max_descriptors = 16;
        profile.max_segment_file_count = 4;
        profile.max_manifest_bytes = 65536;
        profile.max_prepared_descriptors = 16;
        opts.profiles.push_back(std::move(profile));

        opts.allowed_backends = {
            {"rodaq.fake.acquisition", "1.0.0", rodaq::BackendRole::Acquisition, "",
             rodaq::SupportStatus::QualifiedCandidate, rodaq::QualificationStatus::Qualified},
            {"rodaq.fake.storage", "1.0.0", rodaq::BackendRole::Storage, "fake",
             rodaq::SupportStatus::Required, rodaq::QualificationStatus::Qualified}};
        return opts;
    }

    TaskConfig make_task_config(std::string name = "reset-retire-task") {
        TaskConfig config;
        config.name = std::move(name);
        rodaq::PipelineConfig pipe;
        pipe.segment_policy.mode = rodaq::SegmentMode::AutoRotation;
        pipe.segment_policy.targets = rodaq::LimitTargets::duration(60s).value();
        pipe.retention_policy.mode = rodaq::RetentionMode::KeepAll;
        pipe.required = true;
        pipe.resource_profile = "basic";
        pipe.output_root = "local";
        pipe.acquisition = {
            "rodaq.fake.acquisition", "1.0.0", R"({"streams":["sample"],"period_us":1000})"};
        pipe.storage = {"rodaq.fake.storage", "1.0.0", "{}"};
        pipe.streams.push_back({0, "sample", "sample", rodaq::ReadinessPolicy::EntryReady});
        config.pipelines.push_back(std::move(pipe));
        return config;
    }

    OperationState wait_operation(const TaskId& task_id, const OperationId& op_id) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (std::chrono::steady_clock::now() < deadline) {
            auto op = runtime_->tasks().get_operation(task_id, op_id);
            if (op.ok() && (op.value().state == OperationState::Succeeded ||
                            op.value().state == OperationState::PartiallySucceeded ||
                            op.value().state == OperationState::Failed ||
                            op.value().state == OperationState::Superseded)) {
                return op.value().state;
            }
            if (!op.ok() && op.status().code() == StatusCode::NotFound &&
                runtime_->tasks().get_task(task_id).status().code() == StatusCode::NotFound) {
                return OperationState::Succeeded;
            }
            (void)runtime_->observe();
            std::this_thread::sleep_for(15ms);
        }
        return OperationState::Accepted;
    }

    fs::path root_;
    std::unique_ptr<rodaq::DaqRuntime> runtime_;
};

TEST_F(ResetRetireTest, RejectsImpossibleRotationCapacityBeforeInitializing) {
    for (unsigned mode = 0; mode < 5; ++mode) {
        auto opts = make_options(rodaq::DaqOpenMode::Initialize);
        const auto& p = opts.profiles.front();
        const auto required = 2 * (p.max_segment_physical_bytes + p.max_manifest_bytes);
        if (mode == 0) {
            opts.volume.max_commit_bytes = required - 1;
        } else if (mode == 1) {
            opts.volume.max_managed_bytes = required - 1;
        } else if (mode == 2) {
            opts.volume.max_segments = 1;
        } else if (mode == 3) {
            opts.volume.max_commit_slots = 1;
        } else {
            opts.volume.max_data_per_volume = 1;
        }
        auto opened = rodaq::DaqRuntime::open(std::move(opts));
        EXPECT_EQ(opened.status().code(), StatusCode::InvalidArgument) << mode;
        EXPECT_FALSE(fs::exists(root_ / "volume/.rodaq"));
        if (opened.ok()) {
            ASSERT_TRUE(opened.value()->shutdown(std::chrono::steady_clock::now() + 5s).ok());
            return;
        }
    }
}

TEST_F(ResetRetireTest, RejectsReservationThatCannotCoverBackendAndManifest) {
    auto opts = make_options(rodaq::DaqOpenMode::Initialize);
    auto& profile = opts.profiles.front();
    profile.segment_reservation_bytes =
        profile.max_segment_physical_bytes + profile.max_manifest_bytes - 1;
    auto opened = rodaq::DaqRuntime::open(std::move(opts));
    EXPECT_EQ(opened.status().code(), StatusCode::InvalidArgument);
}

TEST_F(ResetRetireTest, RollingTimelineSurvivesStopStartAndDaemonRestart) {
    auto opened = rodaq::DaqRuntime::open(make_options(rodaq::DaqOpenMode::Initialize));
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    runtime_ = std::move(opened.value());
    auto config = make_task_config();
    for (auto& definition : config.pipelines) {
        definition.segment_policy.targets = rodaq::LimitTargets::duration(20ms).value();
        definition.retention_policy.mode = rodaq::RetentionMode::Rolling;
        definition.retention_policy.targets = rodaq::LimitTargets::duration(80ms).value();
    }
    auto created = runtime_->tasks().create_task(config, {"timeline-create"});
    ASSERT_TRUE(created.ok());
    const auto task = created.value();
    std::uint64_t previous_end = 0;
    for (unsigned epoch = 0; epoch < 3; ++epoch) {
        if (epoch == 2) {
            ASSERT_TRUE(runtime_->shutdown(std::chrono::steady_clock::now() + 5s).ok());
            runtime_.reset();
            auto restarted = rodaq::DaqRuntime::open(make_options(rodaq::DaqOpenMode::Existing));
            ASSERT_TRUE(restarted.ok()) << restarted.status().message();
            runtime_ = std::move(restarted.value());
        }
        const auto before = runtime_->data().query_data({}).value().items;
        const auto key = std::to_string(epoch);
        const auto generation = runtime_->tasks().get_task(task).value().control_generation;
        auto start = runtime_->tasks().start(task, {"timeline-start-" + key}, {true, generation});
        ASSERT_TRUE(start.ok());
        ASSERT_EQ(wait_operation(task, start.value()), OperationState::Succeeded);
        const auto until = std::chrono::steady_clock::now() + (epoch == 0 ? 240ms : 60ms);
        while (std::chrono::steady_clock::now() < until) {
            ASSERT_TRUE(runtime_->observe().ok());
            std::this_thread::sleep_for(5ms);
        }
        auto stop = runtime_->tasks().stop(
            task, {"timeline-stop-" + key},
            {true, runtime_->tasks().get_task(task).value().control_generation});
        ASSERT_TRUE(stop.ok());
        ASSERT_EQ(wait_operation(task, stop.value()), OperationState::Succeeded);
        ASSERT_TRUE(runtime_->observe().ok());
        const auto after = runtime_->data().query_data({}).value().items;
        unsigned new_data = 0;
        for (const auto& item : after) {
            const auto old = std::find_if(before.begin(), before.end(), [&](const auto& prior) {
                return prior.data_id == item.data_id;
            });
            if (old == before.end()) {
                ++new_data;
                EXPECT_GE(item.recording_range.begin_ns, previous_end);
            }
        }
        ASSERT_GT(new_data, 0u) << "Retention deleted the newly committed recording epoch";
        for (const auto& item : after) {
            previous_end = std::max(previous_end, item.recording_range.end_ns);
        }
    }
}

TEST_F(ResetRetireTest, PipelinesShareTimelineAndPauseDoesNotAccumulateRecordingTime) {
    auto opened = rodaq::DaqRuntime::open(make_options(rodaq::DaqOpenMode::Initialize));
    ASSERT_TRUE(opened.ok());
    runtime_ = std::move(opened.value());
    auto config = make_task_config();
    config.pipelines.push_back(config.pipelines.front());
    auto created = runtime_->tasks().create_task(config, {"shared-create"});
    ASSERT_TRUE(created.ok());
    const auto task = created.value();
    const auto control = [&](bool resume) {
        const auto gen = runtime_->tasks().get_task(task).value().control_generation;
        return resume ? runtime_->tasks().resume(task, {"shared-resume"}, {true, gen})
                      : runtime_->tasks().start(task, {"shared-start"}, {true, gen});
    };
    const auto receive = [&] {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (std::chrono::steady_clock::now() < deadline) {
            (void)runtime_->observe();
            const auto rt = runtime_->tasks().get_runtime_snapshot(task);
            if (rt.ok() && rt.value().pipelines.size() == 2 &&
                std::all_of(
                    rt.value().pipelines.begin(), rt.value().pipelines.end(),
                    [](const auto& p) { return p.facts && p.facts->accepted_records >= 20; })) {
                return true;
            }
            std::this_thread::sleep_for(5ms);
        }
        return false;
    };
    auto started = control(false);
    ASSERT_TRUE(started.ok());
    ASSERT_EQ(wait_operation(task, started.value()), OperationState::Succeeded);
    ASSERT_TRUE(receive());
    auto paused = runtime_->tasks().pause(
        task, {"shared-pause"},
        {true, runtime_->tasks().get_task(task).value().control_generation});
    ASSERT_TRUE(paused.ok());
    ASSERT_EQ(wait_operation(task, paused.value()), OperationState::Succeeded);
    const auto before = runtime_->data().query_data({}).value().items;
    ASSERT_EQ(before.size(), 2u);
    std::uint64_t old_end = 0;
    std::uint64_t old_receive = 0;
    const auto manifest = [&](rodaq::DataId id) {
        std::ifstream input(
            root_ / "volume/.rodaq/data" / std::to_string(id.value) / "manifest.json");
        return nlohmann::json::parse(input);
    };
    for (const auto& item : before) {
        old_end = std::max(old_end, item.recording_range.end_ns);
        const std::uint64_t last_receive =
            std::stoull(manifest(item.data_id)["last_receive_monotonic"].get<std::string>());
        old_receive = std::max(old_receive, last_receive);
    }
    std::this_thread::sleep_for(250ms);
    started = control(true);
    ASSERT_TRUE(started.ok());
    ASSERT_EQ(wait_operation(task, started.value()), OperationState::Succeeded);
    ASSERT_TRUE(receive());
    auto stopped = runtime_->tasks().stop(
        task, {"shared-stop"}, {true, runtime_->tasks().get_task(task).value().control_generation});
    ASSERT_TRUE(stopped.ok());
    ASSERT_EQ(wait_operation(task, stopped.value()), OperationState::Succeeded);
    std::optional<std::uint64_t> origin;
    unsigned new_data = 0;
    const auto after = runtime_->data().query_data({}).value().items;
    for (const auto& item : after) {
        if (std::any_of(before.begin(), before.end(), [&](const auto& prior) {
                return prior.data_id == item.data_id;
            })) {
            continue;
        }
        ++new_data;
        const std::uint64_t received =
            std::stoull(manifest(item.data_id)["first_receive_monotonic"].get<std::string>());
        const auto actual_origin = received - item.recording_range.begin_ns;
        if (origin) {
            EXPECT_EQ(actual_origin, *origin);
        }
        origin = actual_origin;
        EXPECT_GE(item.recording_range.begin_ns, old_end);
        const auto excluded = static_cast<std::int64_t>(received - old_receive) -
                              static_cast<std::int64_t>(item.recording_range.begin_ns - old_end);
        EXPECT_GE(excluded, 200000000);
    }
    EXPECT_EQ(new_data, 2u);
}

TEST_F(ResetRetireTest, ResetDeletesDataRetireFreesTaskSlotAndRestartRebuildsCatalog) {
    auto opened = rodaq::DaqRuntime::open(make_options(rodaq::DaqOpenMode::Initialize));
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    runtime_ = std::move(opened.value());

    auto created = runtime_->tasks().create_task(make_task_config(), RequestIdentity{"create-1"});
    ASSERT_TRUE(created.ok()) << created.status().message();
    const auto task_id = created.value();

    // Start, record, stop -> produces at least 1 committed data.
    auto gen = runtime_->tasks().get_task(task_id).value().control_generation;
    auto start_op = runtime_->tasks().start(
        task_id, RequestIdentity{"start-1"}, ControlPrecondition{true, gen});
    ASSERT_TRUE(start_op.ok());
    ASSERT_EQ(wait_operation(task_id, start_op.value()), OperationState::Succeeded);
    const auto record_deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < record_deadline) {
        (void)runtime_->observe();
        const auto rt = runtime_->tasks().get_runtime_snapshot(task_id);
        if (rt.ok() && !rt.value().pipelines.empty() && rt.value().pipelines[0].facts &&
            rt.value().pipelines[0].facts->accepted_records > 0) {
            break;
        }
        std::this_thread::sleep_for(20ms);
    }
    (void)runtime_->observe();

    gen = runtime_->tasks().get_task(task_id).value().control_generation;
    auto stop_op =
        runtime_->tasks().stop(task_id, RequestIdentity{"stop-1"}, ControlPrecondition{true, gen});
    ASSERT_TRUE(stop_op.ok());
    ASSERT_EQ(wait_operation(task_id, stop_op.value()), OperationState::Succeeded);

    rodaq::DataQuery query;
    ASSERT_TRUE(query.set_task_id(task_id).ok());
    auto data = runtime_->data().query_data(query);
    ASSERT_TRUE(data.ok());
    ASSERT_FALSE(data.value().items.empty());

    // Retire must fail while committed data still exist.
    gen = runtime_->tasks().get_task(task_id).value().control_generation;
    auto retire_blocked = runtime_->tasks().retire(
        task_id, RequestIdentity{"retire-blocked"}, ControlPrecondition{true, gen});
    if (retire_blocked.ok()) {
        EXPECT_EQ(wait_operation(task_id, retire_blocked.value()), OperationState::Failed);
    } else {
        EXPECT_NE(retire_blocked.status().code(), StatusCode::Ok);
    }

    // Restart: Task returns as Stopped, Data are synchronously rebuilt and visible.
    ASSERT_TRUE(runtime_->shutdown(std::chrono::steady_clock::now() + 5s).ok());
    runtime_.reset();
    auto reopened = rodaq::DaqRuntime::open(make_options(rodaq::DaqOpenMode::Existing));
    ASSERT_TRUE(reopened.ok()) << reopened.status().message();
    runtime_ = std::move(reopened.value());
    EXPECT_EQ(runtime_->tasks().get_task(task_id).value().desired_state, DesiredState::Stopped);
    EXPECT_FALSE(runtime_->data().query_data(query).value().items.empty());

    // Reset removes all data belonging to the Task.
    gen = runtime_->tasks().get_task(task_id).value().control_generation;
    auto reset_op = runtime_->tasks().reset(
        task_id, RequestIdentity{"reset-1"}, ControlPrecondition{true, gen});
    ASSERT_TRUE(reset_op.ok()) << reset_op.status().message();
    ASSERT_EQ(wait_operation(task_id, reset_op.value()), OperationState::Succeeded);
    EXPECT_TRUE(runtime_->data().query_data(query).value().items.empty());

    // Retire succeeds after Reset and frees the max_tasks=1 slot.
    gen = runtime_->tasks().get_task(task_id).value().control_generation;
    auto retire_op = runtime_->tasks().retire(
        task_id, RequestIdentity{"retire-1"}, ControlPrecondition{true, gen});
    ASSERT_TRUE(retire_op.ok()) << retire_op.status().message();
    ASSERT_EQ(wait_operation(task_id, retire_op.value()), OperationState::Succeeded);
    EXPECT_EQ(runtime_->tasks().get_task(task_id).status().code(), StatusCode::NotFound);

    // New Task can now be created in the freed slot.
    auto replacement =
        runtime_->tasks().create_task(make_task_config("second"), RequestIdentity{"create-2"});
    ASSERT_TRUE(replacement.ok()) << replacement.status().message();
}

TEST_F(ResetRetireTest, UnattributedCorruptDataBlocksResetAndRetireWithoutDeletion) {
    auto opened = rodaq::DaqRuntime::open(make_options(rodaq::DaqOpenMode::Initialize));
    ASSERT_TRUE(opened.ok());
    runtime_ = std::move(opened.value());
    auto created = runtime_->tasks().create_task(make_task_config(), {"create"});
    ASSERT_TRUE(created.ok());
    const auto id = created.value();
    ASSERT_TRUE(runtime_->shutdown(std::chrono::steady_clock::now() + 5s).ok());
    runtime_.reset();

    const auto corrupt = root_ / "volume/.rodaq/data/42";
    ASSERT_TRUE(fs::create_directory(corrupt));
    std::ofstream(corrupt / "manifest.json") << R"({"format_version":"4.0","invalid":true})";
    std::ofstream(corrupt / "data.mcap") << "preserve";
    opened = rodaq::DaqRuntime::open(make_options(rodaq::DaqOpenMode::Existing));
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    runtime_ = std::move(opened.value());

    const auto gen = runtime_->tasks().get_task(id).value().control_generation;
    auto reset = runtime_->tasks().reset(id, {"reset"}, {true, gen});
    ASSERT_TRUE(reset.ok());
    EXPECT_EQ(wait_operation(id, reset.value()), OperationState::Failed);
    EXPECT_EQ(
        runtime_->tasks().get_operation(id, reset.value()).value().status_code,
        StatusCode::DataLoss);
    EXPECT_NE(
        runtime_->tasks()
            .get_operation(id, reset.value())
            .value()
            .diagnostic.find("Unattributed corrupt Data"),
        std::string::npos);

    const auto next = runtime_->tasks().get_task(id).value().control_generation;
    auto retire = runtime_->tasks().retire(id, {"retire"}, {true, next});
    if (retire.ok()) {
        EXPECT_EQ(wait_operation(id, retire.value()), OperationState::Failed);
    } else {
        EXPECT_EQ(retire.status().code(), StatusCode::Conflict);
    }
    EXPECT_TRUE(runtime_->tasks().get_task(id).ok());
    EXPECT_TRUE(fs::exists(corrupt / "manifest.json"));
    EXPECT_EQ(fs::file_size(corrupt / "data.mcap"), 8U);
}

TEST_F(ResetRetireTest, RotationCommitFailureRemainsVisibleInFinalStop) {
    auto opts = make_options(rodaq::DaqOpenMode::Initialize);
    opts.native_timeout = 500ms;
    auto opened = rodaq::DaqRuntime::open(std::move(opts));
    ASSERT_TRUE(opened.ok());
    runtime_ = std::move(opened.value());
    auto cfg = make_task_config();
    for (auto& definition : cfg.pipelines) {
        definition.segment_policy.targets = rodaq::LimitTargets::duration(300ms).value();
    }
    auto task = runtime_->tasks().create_task(cfg, {"create"});
    ASSERT_TRUE(task.ok());
    const auto id = task.value();
    auto start = runtime_->tasks().start(id, {"start"}, {true, 1});
    ASSERT_TRUE(start.ok());
    ASSERT_EQ(wait_operation(id, start.value()), OperationState::Succeeded);

    // Find the actual staging Segment before calling observe() to schedule
    // rotation. An unexpected file is a real file-set verification failure.
    const auto data_root = root_ / "volume/.rodaq/data";
    fs::path staging;
    const auto ready = std::chrono::steady_clock::now() + 2s;
    while (staging.empty() && std::chrono::steady_clock::now() < ready) {
        for (const auto& item : fs::directory_iterator(data_root)) {
            if (item.path().extension() == ".tmp" && fs::exists(item.path() / "records.fake")) {
                staging = item.path();
                break;
            }
        }
        std::this_thread::sleep_for(1ms);
    }
    ASSERT_FALSE(staging.empty());
    const auto rejected = staging.stem().string();
    std::ofstream(staging / "unexpected") << "invalid file set";

    const auto deadline = std::chrono::steady_clock::now() + 3s;
    bool failed_commit_observed = false;
    while (std::chrono::steady_clock::now() < deadline) {
        (void)runtime_->observe();
        const auto snapshot = runtime_->tasks().get_task(id).value();
        if (snapshot.data_impact == rodaq::DataImpact::PersistenceUnknown && !fs::exists(staging)) {
            failed_commit_observed = true;
            break;
        }
        std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(failed_commit_observed);
    EXPECT_FALSE(fs::exists(data_root / rejected));
    rodaq::DataQuery before_stop;
    ASSERT_TRUE(before_stop.set_task_id(id).ok());
    const auto remaining_deadline = std::chrono::steady_clock::now() + 3s;
    while (runtime_->data().query_data(before_stop).value().items.size() < 2 &&
           std::chrono::steady_clock::now() < remaining_deadline) {
        (void)runtime_->observe();
        std::this_thread::sleep_for(10ms);
    }

    auto stop = runtime_->tasks().stop(
        id, {"stop"}, {true, runtime_->tasks().get_task(id).value().control_generation});
    ASSERT_TRUE(stop.ok());
    EXPECT_EQ(wait_operation(id, stop.value()), OperationState::Failed);
    auto terminal = runtime_->tasks().get_operation(id, stop.value());
    ASSERT_TRUE(terminal.ok());
    EXPECT_EQ(terminal.value().data_impact, rodaq::DataImpact::PersistenceUnknown);
    EXPECT_NE(terminal.value().status_code, StatusCode::Ok);
    EXPECT_EQ(
        runtime_->tasks().get_task(id).value().data_impact, rodaq::DataImpact::PersistenceUnknown);
    EXPECT_EQ(
        runtime_->tasks().get_runtime_snapshot(id).value().data_impact,
        rodaq::DataImpact::PersistenceUnknown);
    EXPECT_FALSE(fs::exists(data_root / rejected));

    rodaq::DataQuery query;
    ASSERT_TRUE(query.set_task_id(id).ok());
    auto page = runtime_->data().query_data(query);
    ASSERT_TRUE(page.ok());
    ASSERT_GE(page.value().items.size(), 2U);
    std::vector<rodaq::DataReadHandle> readers;
    for (const auto& item : page.value().items) {
        auto info = runtime_->data().get_data(item.data_id);
        ASSERT_TRUE(info.ok());
        ASSERT_FALSE(info.value().files.empty());
        auto read = runtime_->data().acquire_read(item.data_id, info.value().files.front().file_id);
        ASSERT_TRUE(read.ok());
        readers.push_back(std::move(read.value()));
    }
    const auto reset_and_check = [&](const char* key, OperationState expected,
                                     rodaq::DataImpact impact) {
        const auto gen = runtime_->tasks().get_task(id).value().control_generation;
        auto reset = runtime_->tasks().reset(id, {key}, {true, gen});
        ASSERT_TRUE(reset.ok());
        EXPECT_EQ(wait_operation(id, reset.value()), expected);
        auto result = runtime_->tasks().get_operation(id, reset.value());
        ASSERT_TRUE(result.ok());
        EXPECT_EQ(result.value().data_impact, rodaq::DataImpact::None);
        if (expected != OperationState::Succeeded) {
            EXPECT_FALSE(result.value().diagnostic.empty());
        }
        EXPECT_EQ(runtime_->tasks().get_task(id).value().data_impact, impact);
        EXPECT_EQ(runtime_->tasks().get_runtime_snapshot(id).value().data_impact, impact);
    };
    reset_and_check("reset-failed", OperationState::Failed, rodaq::DataImpact::PersistenceUnknown);
    EXPECT_EQ(runtime_->data().query_data(query).value().items.size(), page.value().items.size());
    readers.pop_back();
    reset_and_check(
        "reset-partial", OperationState::PartiallySucceeded, rodaq::DataImpact::PersistenceUnknown);
    EXPECT_EQ(
        runtime_->data().query_data(query).value().items.size(), page.value().items.size() - 1);
    readers.clear();
    reset_and_check("reset-ok", OperationState::Succeeded, rodaq::DataImpact::None);
    EXPECT_TRUE(runtime_->data().query_data(query).value().items.empty());
    ASSERT_TRUE(runtime_->shutdown(std::chrono::steady_clock::now() + 5s).ok());
    runtime_.reset();
}

TEST_F(ResetRetireTest, FixedRequiredOptionalPrepareBarrierAllowsOptionalFailure) {
    auto opened = rodaq::DaqRuntime::open(make_options(rodaq::DaqOpenMode::Initialize));
    ASSERT_TRUE(opened.ok());
    runtime_ = std::move(opened.value());

    auto cfg = make_task_config("required-optional");
    rodaq::PipelineConfig optional_pipe = cfg.pipelines[0];
    optional_pipe.required = false;
    optional_pipe.acquisition.json = R"({"streams":["opt"],"mode":"fail_prepare"})";
    optional_pipe.streams[0].stream_key = "opt";
    cfg.pipelines.push_back(std::move(optional_pipe));

    auto created = runtime_->tasks().create_task(cfg, RequestIdentity{"create-opt"});
    ASSERT_TRUE(created.ok()) << created.status().message();
    const auto task_id = created.value();
    const auto gen = runtime_->tasks().get_task(task_id).value().control_generation;
    auto start_op = runtime_->tasks().start(
        task_id, RequestIdentity{"start-opt"}, ControlPrecondition{true, gen});
    ASSERT_TRUE(start_op.ok());
    ASSERT_EQ(wait_operation(task_id, start_op.value()), OperationState::PartiallySucceeded);

    const auto detail = runtime_->tasks().get_task(task_id);
    ASSERT_TRUE(detail.ok());
    EXPECT_EQ(detail.value().desired_state, DesiredState::Running);

    auto stop_op = runtime_->tasks().stop(
        task_id, RequestIdentity{"stop-opt"},
        ControlPrecondition{true, detail.value().control_generation});
    ASSERT_TRUE(stop_op.ok());
    ASSERT_EQ(wait_operation(task_id, stop_op.value()), OperationState::Succeeded);
}

TEST_F(ResetRetireTest, ExistingStartupPreflightsBothRootsBeforeAnyRecoveryMutation) {
    auto opened = rodaq::DaqRuntime::open(make_options(rodaq::DaqOpenMode::Initialize));
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    runtime_ = std::move(opened.value());
    auto id = runtime_->tasks().create_task(make_task_config(), {"create"});
    ASSERT_TRUE(id.ok());
    auto doc = runtime_->tasks().get_active_config_document(id.value());
    ASSERT_TRUE(doc.ok());
    ASSERT_TRUE(runtime_->shutdown(std::chrono::steady_clock::now() + 5s).ok());
    runtime_.reset();

    const auto state = root_ / "state";
    const auto volume = root_ / "volume";
    const auto tasks = state / "service/tasks";
    const auto data = volume / ".rodaq/data";
    const auto config_dir = tasks / rodaq::to_string(id.value()) / "configs";
    const auto active = config_dir / (doc.value().config_version + ".json");
    const auto inactive = config_dir / "01234567-89ab-4cde-8fab-0123456789ab.json";
    const auto state_tmp = tasks / "pending.tmp";
    const auto volume_tmp = data / "81.tmp";
    const auto deleting = data / "82.deleting";
    for (const auto& path : {state_tmp, volume_tmp, deleting}) {
        ASSERT_TRUE(fs::create_directory(path));
        std::ofstream(path / "sentinel", std::ios::binary) << "preserve until global preflight";
    }
    auto read = [](const fs::path& path) {
        std::ifstream bytes(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(bytes), {});
    };
    auto write = [](const fs::path& path, const std::string& bytes) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << bytes;
    };
    // Independent inventory includes every directory and file's exact bytes.
    // No production parser or digest implementation is used as the oracle.
    auto inventory = [&] {
        std::map<std::string, std::pair<fs::file_type, std::string>> result;
        for (const auto& root : {state, volume}) {
            for (const auto& entry : fs::recursive_directory_iterator(root)) {
                const auto type = entry.symlink_status().type();
                result.emplace(
                    entry.path().lexically_relative(root_).string(),
                    std::make_pair(
                        type, type == fs::file_type::regular ? read(entry.path()) : std::string{}));
            }
        }
        return result;
    };
    auto reject_without_mutation = [&](StatusCode expected) {
        const auto before = inventory();
        auto rejected = rodaq::DaqRuntime::open(make_options(rodaq::DaqOpenMode::Existing));
        EXPECT_FALSE(rejected.ok());
        EXPECT_EQ(rejected.status().code(), expected) << rejected.status().message();
        if (rejected.ok()) {
            EXPECT_TRUE(rejected.value()->shutdown(std::chrono::steady_clock::now() + 5s).ok());
        }
        EXPECT_EQ(inventory(), before);
    };

    const auto original = read(active);
    auto legacy = nlohmann::json::parse(original);
    legacy["format_version"] = "1.0";
    write(active, legacy.dump());
    reject_without_mutation(StatusCode::Unavailable);
    write(active, original);

    write(inactive, legacy.dump());
    reject_without_mutation(StatusCode::Unavailable);
    ASSERT_TRUE(fs::remove(inactive));

    const auto final = data / "83";
    ASSERT_TRUE(fs::create_directory(final));
    for (const auto* version : {"1.0", "2.0", "3.0"}) {
        SCOPED_TRACE(version);
        write(final / "manifest.json", nlohmann::json{{"format_version", version}}.dump());
        reject_without_mutation(StatusCode::Unavailable);
    }
    write(final / "manifest.json", "unreadable format version");
    reject_without_mutation(StatusCode::DataLoss);
    ASSERT_TRUE(fs::remove(final / "manifest.json"));
    ASSERT_TRUE(fs::remove(final));

    const auto marker = volume / ".rodaq/volume.json";
    const auto marker_bytes = read(marker);
    auto old_marker = nlohmann::json::parse(marker_bytes);
    old_marker["format_version"] = "2.0";
    write(marker, old_marker.dump());
    reject_without_mutation(StatusCode::Unavailable);
    write(marker, marker_bytes);

    // Use a second legitimately initialized marker, including its valid digest.
    // A forged digest would only exercise corruption, not cross-root identity.
    const auto other_state = root_ / "other-state";
    const auto other_volume = root_ / "other-volume";
    ASSERT_TRUE(fs::create_directory(other_state));
    ASSERT_TRUE(fs::create_directory(other_volume));
    auto other_options = make_options(rodaq::DaqOpenMode::Initialize);
    other_options.state_root = other_state;
    other_options.volume_root = other_volume;
    auto other = rodaq::DaqRuntime::open(std::move(other_options));
    ASSERT_TRUE(other.ok()) << other.status().message();
    ASSERT_TRUE(other.value()->shutdown(std::chrono::steady_clock::now() + 5s).ok());
    other.value().reset();
    write(marker, read(other_volume / ".rodaq/volume.json"));
    reject_without_mutation(StatusCode::Conflict);
    write(marker, marker_bytes);

    for (const auto& lock : {state / ".daq.lock", volume / ".rodaq/.volume.lock"}) {
        SCOPED_TRACE(lock.string());
        const auto bytes = read(lock);
        ASSERT_TRUE(fs::remove(lock));
        reject_without_mutation(StatusCode::DataLoss);
        write(lock, bytes);
    }

    // Successful recovery is allowed only after the same roots pass preflight.
    opened = rodaq::DaqRuntime::open(make_options(rodaq::DaqOpenMode::Existing));
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    runtime_ = std::move(opened.value());
    EXPECT_FALSE(fs::exists(state_tmp));
    EXPECT_FALSE(fs::exists(volume_tmp));
    EXPECT_FALSE(fs::exists(deleting));
    EXPECT_EQ(runtime_->tasks().get_active_config_document(id.value()).value().json, original);
}

}  // namespace
