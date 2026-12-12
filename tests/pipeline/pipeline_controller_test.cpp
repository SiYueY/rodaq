#include "pipeline/pipeline_controller.hpp"
#include "daq/composition.hpp"
#include "task/task_service_state.hpp"
#include "data/data_catalog.hpp"
#include "data/startup_scan.hpp"
#include "persistence/atomic_file.hpp"
#include "../data/manifest_fixture.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <string>
#include <thread>

namespace {

namespace pipeline = rodaq::pipeline;
namespace data = rodaq::data;
namespace plugin = rodaq::plugin;
namespace fs = std::filesystem;
using rodaq::StatusCode;
using namespace std::chrono_literals;

std::atomic<std::uint64_t> mono_clock{1000};
thread_local const std::function<void()>* clock_hook = nullptr;

rodaq::Result<rodaq::time::ClockSample> test_clock() {
    if (clock_hook) {
        (*clock_hook)();
    }
    const auto now = mono_clock.fetch_add(1000000);
    return rodaq::time::ClockSample{now, static_cast<std::int64_t>(1700000000000000000LL + now), 1};
}

plugin::Deadline soon() { return plugin::Deadline::after(2s).value(); }

// Independent reader for the fake Storage record file format. Used as a real
// oracle for multi-stream manifests and payload bytes, not the production code.
struct FakeRecordView {
    std::uint64_t stream_id{0};
    std::uint64_t descriptor_id{0};
    std::vector<std::uint8_t> payload;
};

std::uint64_t read_le(const std::vector<std::uint8_t>& bytes, std::size_t& pos, std::size_t width) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < width; ++i) {
        value |= static_cast<std::uint64_t>(bytes[pos + i]) << (8 * i);
    }
    pos += width;
    return value;
}

std::vector<FakeRecordView> read_fake_records(const fs::path& path) {
    std::ifstream stream(path, std::ios::binary);
    std::vector<std::uint8_t> bytes(
        (std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    std::vector<FakeRecordView> records;
    std::size_t pos = 8U + 8U;  // magic + segment id
    while (pos < bytes.size()) {
        const auto tag = read_le(bytes, pos, 1);
        const auto length = read_le(bytes, pos, 4);
        const auto end = pos + length;
        if (tag == 2) {
            FakeRecordView record;
            record.stream_id = read_le(bytes, pos, 8);
            record.descriptor_id = read_le(bytes, pos, 8);
            (void)read_le(bytes, pos, 8);
            (void)read_le(bytes, pos, 8);
            (void)read_le(bytes, pos, 1);
            const auto payload_size = read_le(bytes, pos, 4);
            record.payload.assign(
                bytes.begin() + static_cast<std::ptrdiff_t>(pos),
                bytes.begin() + static_cast<std::ptrdiff_t>(pos + payload_size));
            records.push_back(std::move(record));
        } else if (tag == 3) {
            break;
        }
        pos = end;
    }
    return records;
}

bool wait_until(const std::function<bool()>& predicate) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(2ms);
    }
    return predicate();
}

std::atomic<bool> clock_failed{false};

struct Blocker final : rodaq::Work {
    std::promise<void> entered;
    std::shared_future<void> release;

    void run() noexcept override {
        entered.set_value();
        release.wait();
    }
};

class PipelineControllerTest : public testing::Test {
protected:
    void SetUp() override {
        mono_clock = 1000;
        std::array<char, 40> pattern{};
        const std::string prefix = "/tmp/rodaq-pipeline-XXXXXX";
        std::copy(prefix.begin(), prefix.end(), pattern.begin());
        const auto* created = mkdtemp(pattern.data());
        ASSERT_NE(created, nullptr);
        root_ = created;
        fs::create_directory(root_ / "packages");
        fs::copy(
            RODAQ_PIPELINE_STORAGE_PACKAGE, root_ / "packages/storage",
            fs::copy_options::recursive);
        fs::copy(
            RODAQ_PIPELINE_ACQUISITION_PACKAGE, root_ / "packages/acquisition",
            fs::copy_options::recursive);
#ifdef RODAQ_PIPELINE_MCAP_PACKAGE
        fs::copy(RODAQ_PIPELINE_MCAP_PACKAGE, root_ / "packages/mcap", fs::copy_options::recursive);
#endif
        plugin::PluginManagerOptions plugins;
        plugins.search_paths = {root_ / "packages"};
        plugins.max_loaded_plugins = 3;
        plugins.max_instances = 8;
        plugins.max_config_size = 4096;
        plugins.shutdown_timeout = 2s;
        auto manager = plugin::PluginManager::create(std::move(plugins));
        ASSERT_TRUE(manager.ok());
        manager_ = std::make_shared<plugin::PluginManager>(std::move(manager.value()));

        fs::create_directory(root_ / "volume");
        auto volume = data::ManagedVolume::open(root_ / "volume", data::VolumeOpenMode::Initialize);
        ASSERT_TRUE(volume.ok());
        volume_ = std::move(volume.value());

        capacity_ = std::make_shared<data::VolumeCapacity>(
            data::VolumeCapacity::create(
                {10000000, 4000000, 100, 100000000000ULL, 16, 16, 32, 200, 400, 1000})
                .value());
        auto probe = capacity_->begin_space_sample(100).value();
        ASSERT_TRUE(capacity_->finish_space_sample(probe, 10000000, 100).ok());

        data::CatalogOptions cat_opts;
        cat_opts.volume = volume_;
        cat_opts.capacity = capacity_;
        cat_opts.max_data = 32;
        auto catalog = data::DataCatalog::create(cat_opts);
        ASSERT_TRUE(catalog.ok());
        catalog_ = std::move(catalog.value());
        ASSERT_TRUE(catalog_->startup_scan().ok());

        auto lane = rodaq::ExecutionLane::create(1, 16);
        ASSERT_TRUE(lane.ok());
        lane_ = std::move(lane.value());
    }

    void TearDown() override {
        if (lane_) {
            (void)lane_->shutdown(std::chrono::steady_clock::now() + 2s);
        }
        lane_.reset();
        catalog_.reset();
        if (manager_) {
            (void)manager_->shutdown(soon());
        }
        manager_.reset();
        volume_.reset();
        capacity_.reset();
        std::error_code ignored;
        fs::remove_all(root_, ignored);
    }

    pipeline::PipelineOptions make_options(
        std::uint64_t segment_id, rodaq::PipelineId pipeline_id, std::string storage_config = "{}",
        std::string acq_config =
            R"({"streams":["first","second"],"period_us":1000,"payload_bytes":4})") {
        pipeline::PipelineOptions opts;
        opts.manifest = rodaq::test::manifest_identity(segment_id);
        opts.manifest.pipeline_id = pipeline_id;
        opts.manifest.volume_id = volume_->identity();
        opts.identity = {
            opts.manifest.task_id, pipeline_id,
            pipeline::parse_instance_id(opts.manifest.instance_id).value(), 7};
        opts.definition.pipeline_id = pipeline_id;
        opts.definition.required = true;
        opts.definition.resource_profile = "default";
        opts.definition.output_root = "default";
        opts.definition.acquisition = {"rodaq.fake.acquisition", "1.0.0", std::move(acq_config)};
        opts.definition.storage = {"rodaq.fake.storage", "1.0.0", std::move(storage_config)};
        opts.definition.streams = {
            {1, "first", {}, rodaq::ReadinessPolicy::EntryReady},
            {2, "second", {}, rodaq::ReadinessPolicy::EntryReady}};
        opts.streams = {{1, "first", 16}, {2, "second", 16}};
        opts.limits.records = 64;
        opts.limits.logical_bytes = 1024;
        opts.limits.payloads = {32768, 256, 16, 64};
        opts.limits.queue_capacity = 32;
        opts.limits.callback_concurrency = 2;
        opts.envelope = {};
        opts.envelope.header.struct_size = sizeof(rodaq::storage::PrepareConfig);
        opts.envelope.max_record_bytes = 16;
        opts.envelope.max_batch_bytes = 128;
        opts.envelope.max_segment_file_bytes = 1000000;
        opts.envelope.max_segment_input_bytes = 16384;
        opts.envelope.max_segment_records = 1000;
        opts.envelope.max_schema_bytes = 1024 * 1024;
        opts.envelope.max_descriptor_metadata_bytes = 128 * 1024;
        opts.envelope.max_batch_records = 8;
        opts.envelope.max_descriptors_per_segment = 8;
        opts.envelope.max_prepared_descriptors = 16;
        opts.envelope.max_files = 2;
        opts.envelope.max_dirs = 2;
        opts.envelope.max_tree_depth = 2;
        opts.envelope.max_relative_path_bytes = 64;
        opts.envelope.max_total_path_bytes = 256;
        opts.segment_reservation_bytes = 1000000 + 65536;
        opts.manifest_limits.max_bytes = 65536;
        opts.max_prepared_descriptors = 16;
        opts.plugins = manager_;
        opts.writer_lane = lane_;
        opts.volume = volume_;
        opts.capacity = capacity_;
        opts.receive_clock = &test_clock;
        opts.capacity_clock = &test_clock;
        return opts;
    }

    rodaq::daq::CompositionOptions composition_options() {
        auto pipeline = make_options(7, 1);
        rodaq::daq::CompositionOptions options;
        options.task_root = root_ / "composed-state";
        fs::create_directories(options.task_root);
        options.plugins = manager_;
        options.volume = volume_;
        options.capacity = std::make_shared<data::VolumeCapacity>(
            data::VolumeCapacity::create(capacity_->policy().value()).value());
        options.settings.qualified_runtime_profile_id = "maintenance-test";
        options.settings.output_root = "default";
        options.settings.max_tasks = 2;
        options.settings.tasks.config.max_pipelines = 2;
        options.settings.max_data_per_volume = 32;
        options.settings.native_timeout = 100ms;
        rodaq::daq::ResourceProfile profile;
        profile.name = "default";
        profile.instance = pipeline.limits;
        profile.storage = pipeline.envelope;
        profile.segment_reservation_bytes = pipeline.segment_reservation_bytes;
        profile.manifest = pipeline.manifest_limits;
        profile.max_prepared_descriptors = 16;
        options.settings.profiles = {profile};
        options.settings.storage = {{"rodaq.fake.storage", "1.0.0", "fake"}};
        options.settings.allowed_plugins = {
            {"rodaq.fake.acquisition", "1.0.0", rodaq::task::AdmissionRole::Acquisition},
            {"rodaq.fake.storage", "1.0.0", rodaq::task::AdmissionRole::Storage}};
        return options;
    }

    rodaq::Result<std::unique_ptr<rodaq::TaskService>> open_test_task_service(
        const std::shared_ptr<rodaq::ExecutionLane>& control,
        std::shared_ptr<pipeline::PipelineController>& controller) {
        rodaq::task::ServiceOptions options;
        options.root = root_ / "state";
        fs::create_directory(options.root);
        options.plugin_manager = manager_;
        options.create_lane = lane_;
        options.control_lane = control;
        options.resource_profiles = {{"default", 1000000}};
        options.output_roots = {"default"};
        options.allowed_plugins = {
            {"rodaq.fake.acquisition", "1.0.0", rodaq::task::AdmissionRole::Acquisition},
            {"rodaq.fake.storage", "1.0.0", rodaq::task::AdmissionRole::Storage}};
        auto execution = std::make_shared<rodaq::task::RunExecutionOptions>();
        execution->preparation_lane = control;
        execution->cleanup_lane = control;
        execution->sample = test_clock;
        execution->native_timeout = 2s;
        execution->resolve = [this, &controller](
                                 auto id, auto version, auto generation,
                                 const auto& config) -> rodaq::Result<rodaq::task::RunInputs> {
            auto opts = make_options(7, config.pipelines.front().pipeline_id);
            opts.definition = config.pipelines.front();
            opts.streams = {
                {opts.definition.streams[0].stream_id, "first", 16},
                {opts.definition.streams[1].stream_id, "second", 16}};
            opts.identity.task_id = id;
            opts.identity.control_generation = generation;
            opts.manifest.task_id = id;
            opts.manifest.config_version = version;
            opts.manifest.control_generation = generation;
            auto created = pipeline::PipelineController::create(std::move(opts));
            if (!created.ok()) {
                return created.status();
            }
            controller = created.value();
            rodaq::task::RunInputs inputs;
            inputs.pipelines.push_back({controller, true, {}, false});
            return inputs;
        };
        execution->commit_with_ack = [this](auto& sealed, auto ack) -> rodaq::Result<void> {
            auto committed = catalog_->commit(std::move(*sealed));
            sealed.reset();
            if (!committed.ok()) {
                return committed.status();
            }
            ack();
            return {};
        };
        execution->abort_sealed = [this](auto& sealed) { return catalog_->abort(sealed); };
        execution->data.volume_id = volume_->identity();
        execution->data.reset_targets = [this](auto task) { return catalog_->reset_targets(task); };
        execution->data.delete_for_reset = [this](auto id, auto deadline) {
            return catalog_->delete_data(id, deadline);
        };
        execution->allocate_segment_id = []() -> rodaq::Result<std::uint64_t> { return 8; };
        options.execution = execution;
        return rodaq::daq::Composition::open_task_service(std::move(options));
    }

    fs::path root_;
    std::shared_ptr<plugin::PluginManager> manager_;
    std::shared_ptr<data::ManagedVolume> volume_;
    std::shared_ptr<data::VolumeCapacity> capacity_;
    std::shared_ptr<data::DataCatalog> catalog_;
    std::shared_ptr<rodaq::ExecutionLane> lane_;
};

TEST_F(PipelineControllerTest, UnverifiedClosingTimelineBlocksStartUntilCompleteReset) {
    auto control_result = rodaq::ExecutionLane::create(2, 16);
    ASSERT_TRUE(control_result.ok());
    auto control = std::move(control_result.value());
    struct LaneGuard {
        std::shared_ptr<rodaq::ExecutionLane> lane;
        ~LaneGuard() { (void)lane->shutdown(std::chrono::steady_clock::now() + 3s); }
    } guard{control};
    std::shared_ptr<pipeline::PipelineController> controller;
    auto opened = open_test_task_service(control, controller);
    ASSERT_TRUE(opened.ok());
    auto service = std::move(opened.value());
    rodaq::TaskConfig config;
    config.name = "unsafe-closing-time";
    config.segment_policy.max_duration = 1s;
    config.pipelines = {make_options(7, 1).definition};
    config.pipelines[0].pipeline_id = 0;
    for (auto& stream : config.pipelines[0].streams) {
        stream.stream_id = 0;
    }
    const auto created = service->create_task(config, {"create"});
    ASSERT_TRUE(created.ok());
    const auto id = created.value();
    const auto started = service->start(id, {"start"}, {true, 1});
    ASSERT_TRUE(started.ok());
    ASSERT_TRUE(wait_until([&] {
        return service->get_operation(id, started.value()).value().state ==
               rodaq::OperationState::Succeeded;
    }));
    const std::function<void()> fail_clock = [] { throw std::runtime_error("clock failure"); };
    struct HookGuard {
        ~HookGuard() { clock_hook = nullptr; }
    } hook_guard;
    clock_hook = &fail_clock;
    const auto stopped = service->stop(id, {"stop"}, {true, 2});
    clock_hook = nullptr;
    ASSERT_TRUE(stopped.ok());
    ASSERT_TRUE(wait_until([&] {
        return service->get_operation(id, stopped.value()).value().terminal_at.has_value();
    }));
    EXPECT_EQ(
        service->get_operation(id, stopped.value()).value().state, rodaq::OperationState::Failed);
    EXPECT_EQ(
        service->start(id, {"unsafe-start"}, {true, 3}).status().code(), StatusCode::Unavailable);
    const auto reset = service->reset(id, {"reset"}, {true, 3});
    ASSERT_TRUE(reset.ok()) << reset.status().message();
    ASSERT_TRUE(wait_until(
        [&] { return service->get_operation(id, reset.value()).value().terminal_at.has_value(); }));
    EXPECT_EQ(
        service->get_operation(id, reset.value()).value().state, rodaq::OperationState::Succeeded);
    const auto restarted = service->start(id, {"start-after-reset"}, {true, 4});
    ASSERT_TRUE(restarted.ok());
    ASSERT_TRUE(wait_until([&] {
        return service->get_operation(id, restarted.value()).value().terminal_at.has_value();
    }));
    EXPECT_EQ(
        service->get_operation(id, restarted.value()).value().state,
        rodaq::OperationState::Succeeded);
    const auto final_stop = service->stop(id, {"final-stop"}, {true, 5});
    ASSERT_TRUE(final_stop.ok());
    EXPECT_TRUE(wait_until([&] {
        return service->get_operation(id, final_stop.value()).value().terminal_at.has_value();
    }));
}

TEST_F(PipelineControllerTest, FailedSamplingRetainsPreviousRuntimeAndMarksStale) {
    clock_failed.store(false);
    auto options = make_options(7, 1);
    const auto definition = options.definition;
    options.receive_clock = &test_clock;
    auto created = pipeline::PipelineController::create(std::move(options));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;

    // Freeze consumption so the initial publication must account for queued
    // records even though no physical segment has attributed them yet.
    std::promise<void> release;
    auto blocker = std::make_shared<Blocker>();
    blocker->release = release.get_future().share();
    auto entered = blocker->entered.get_future();
    ASSERT_TRUE(lane_->submit(blocker).ok());
    EXPECT_EQ(entered.wait_for(1s), std::future_status::ready);

    EXPECT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    EXPECT_TRUE(
        wait_until([&] { return controller->snapshot().value().gate.accepted_records >= 2; }));
    EXPECT_TRUE(controller->close_admission(7).ok());
    rodaq::task::TaskEntry entry({});
    entry.id = auth.task_id;
    entry.execution = std::make_shared<rodaq::task::RunExecution>();
    entry.execution->pipelines.push_back({controller, true, StatusCode::Ok, true});
    entry.execution->preparation_returned = true;
    entry.execution->preparing = false;
    entry.desired_state = rodaq::DesiredState::Stopped;
    auto config = std::make_shared<rodaq::TaskConfig>();
    config->pipelines.push_back(definition);
    auto first = rodaq::task::make_task_publication(entry, config, 1);
    const auto cut = controller->snapshot();
    release.set_value();

    ASSERT_TRUE(cut.ok());
    EXPECT_EQ(cut.value().records.accepted, cut.value().gate.accepted_records);
    EXPECT_EQ(cut.value().quiescence.unsettled_records, cut.value().gate.accepted_records);
    ASSERT_TRUE(first.ok());
    ASSERT_TRUE(first.value()->runtime.pipelines[0].facts);
    const auto accepted = first.value()->runtime.pipelines[0].facts->accepted_records;
    EXPECT_EQ(accepted, cut.value().gate.accepted_records);
    EXPECT_EQ(first.value()->runtime.pipelines[0].facts->pending_records, accepted);
    EXPECT_GE(accepted, 2U);
    const std::function<void()> fail_clock = [] { throw std::runtime_error("sample failure"); };
    clock_hook = &fail_clock;
    auto stale = rodaq::task::make_task_publication(entry, config, 2, first.value().get());
    clock_hook = nullptr;
    ASSERT_TRUE(stale.ok());
    EXPECT_EQ(stale.value()->runtime.freshness, rodaq::SnapshotFreshness::Stale);
    EXPECT_EQ(stale.value()->runtime.pipelines[0].facts->accepted_records, accepted);
    EXPECT_EQ(
        stale.value()->runtime.pipelines[0].facts->queue_high_water_records,
        first.value()->runtime.pipelines[0].facts->queue_high_water_records);
    EXPECT_GE(stale.value()->runtime.age, first.value()->runtime.age);
    auto drained = controller->drain(soon());
    ASSERT_TRUE(drained.ok()) << static_cast<int>(drained.status().code()) << " "
                              << drained.status().message();
    ASSERT_TRUE(drained.value());
    const auto work = drained.value()->work_id;
    ASSERT_TRUE(catalog_->commit(std::move(*drained.value())).ok());
    EXPECT_TRUE(controller->acknowledge_data(work, 7).ok());
    EXPECT_TRUE(controller->cleanup(soon()).ok());
}

TEST_F(PipelineControllerTest, SlowVolumeProbeDoesNotBlockObservationAndShutdownRetainsOwner) {
    std::atomic<bool> armed{false};
    std::atomic<bool> entered{false};
    std::atomic<bool> released{false};
    auto options = composition_options();
    options.space_probe = [&]() -> rodaq::Result<data::ManagedVolume::SpaceStats> {
        if (armed.load()) {
            entered.store(true);
            const auto until = std::chrono::steady_clock::now() + 2s;
            while (!released.load() && std::chrono::steady_clock::now() < until) {
                std::this_thread::sleep_for(1ms);
            }
        }
        return volume_->space_stats();
    };
    auto created = rodaq::daq::Composition::create(std::move(options));
    ASSERT_TRUE(created.ok()) << created.status().message();
    auto composition = std::move(created.value());
    armed.store(true);
    EXPECT_TRUE(composition->observe().ok());
    EXPECT_TRUE(wait_until([&] { return entered.load(); }));
    const auto started = std::chrono::steady_clock::now();
    for (unsigned i = 0; i < 10; ++i) {
        EXPECT_TRUE(composition->observe().ok());
    }
    EXPECT_LT(std::chrono::steady_clock::now() - started, 100ms);
    const auto stop = composition->shutdown(std::chrono::steady_clock::now() + 20ms);
    EXPECT_EQ(stop.status().code(), StatusCode::DeadlineExceeded);
    released.store(true);
    EXPECT_TRUE(composition->shutdown(std::chrono::steady_clock::now() + 2s).ok());
}

TEST_F(PipelineControllerTest, ConfigureWaitsForOldDeletionAndTimeoutCannotPublishLater) {
    std::atomic<bool> deleting{false};
    std::atomic<bool> released{false};
    auto options = composition_options();
    options.delete_faults = [&](data::DeleteStep step) {
        if (step == data::DeleteStep::RemoveTree) {
            deleting.store(true);
            const auto until = std::chrono::steady_clock::now() + 2s;
            while (!released.load() && std::chrono::steady_clock::now() < until) {
                std::this_thread::sleep_for(1ms);
            }
        }
        return 0;
    };
    auto created = rodaq::daq::Composition::create(std::move(options));
    ASSERT_TRUE(created.ok()) << created.status().message();
    auto composition = std::move(created.value());
    struct ShutdownGuard {
        rodaq::daq::Composition& composition;
        std::atomic<bool>& released;
        ~ShutdownGuard() {
            released.store(true);
            (void)composition.shutdown(std::chrono::steady_clock::now() + 3s);
        }
    } shutdown_guard{*composition, released};
    rodaq::TaskConfig config;
    config.segment_policy.max_duration = 100ms;
    config.name = "maintenance";
    auto definition = make_options(7, 1).definition;
    definition.pipeline_id = 0;
    for (auto& stream : definition.streams) {
        stream.stream_id = 0;
    }
    config.pipelines = {definition};
    const auto task = composition->tasks().create_task(config, {"create"});
    ASSERT_TRUE(task.ok()) << task.status().message();
    const auto id = task.value();
    auto start = composition->tasks().start(id, {"start"}, {true, 1});
    ASSERT_TRUE(start.ok());
    EXPECT_TRUE(wait_until([&] {
        (void)composition->observe();
        auto runtime = composition->tasks().get_runtime_snapshot(id);
        return runtime.ok() && !runtime.value().pipelines.empty() &&
               runtime.value().pipelines[0].facts &&
               runtime.value().pipelines[0].facts->consumed_records >= 4;
    }));
    const auto start_result = composition->tasks().get_operation(id, start.value());
    EXPECT_EQ(start_result.value().state, rodaq::OperationState::Succeeded)
        << start_result.value().diagnostic
        << " code=" << static_cast<int>(start_result.value().status_code);
    auto stop = composition->tasks().stop(id, {"stop"}, {true, 2});
    EXPECT_TRUE(stop.ok());
    EXPECT_TRUE(wait_until([&] {
        (void)composition->observe();
        return composition->tasks().get_task(id).value().execution_condition ==
               rodaq::ExecutionCondition::Idle;
    }));
    auto rolling = composition->tasks().get_active_config(id).value();
    rolling.retention_policy.mode = rodaq::RetentionMode::Rolling;
    rolling.retention_policy.max_physical_bytes = 1;
    auto changed = composition->tasks().configure(id, rolling, {"rolling"}, {true, 3});
    EXPECT_TRUE(changed.ok()) << changed.status().message();
    EXPECT_TRUE(composition->observe().ok());
    EXPECT_TRUE(wait_until([&] { return deleting.load(); }));
    auto replacement = rolling;
    replacement.name = "late-config-must-not-publish";
    const auto timed_out = composition->tasks().configure(id, replacement, {"timeout"}, {true, 4});
    EXPECT_EQ(timed_out.status().code(), StatusCode::DeadlineExceeded);
    EXPECT_EQ(composition->tasks().get_active_config(id).value().name, rolling.name);
    // Reset and Retire also fence the same in-flight deletion before touching durable state.
    auto reset = composition->tasks().reset(id, {"reset-during-delete"}, {true, 4});
    EXPECT_TRUE(reset.ok());
    if (reset.ok()) {
        EXPECT_TRUE(wait_until([&] {
            return composition->tasks().get_operation(id, reset.value()).value().state ==
                   rodaq::OperationState::Failed;
        }));
        EXPECT_EQ(
            composition->tasks().get_operation(id, reset.value()).value().status_code,
            StatusCode::DeadlineExceeded);
    }
    auto retire = composition->tasks().retire(id, {"retire-during-delete"}, {true, 5});
    EXPECT_TRUE(retire.ok());
    if (retire.ok()) {
        EXPECT_TRUE(wait_until([&] {
            return composition->tasks().get_operation(id, retire.value()).value().state ==
                   rodaq::OperationState::Failed;
        }));
        EXPECT_EQ(
            composition->tasks().get_operation(id, retire.value()).value().status_code,
            StatusCode::DeadlineExceeded);
    }
    auto healthy = config;
    healthy.name = "independent-task";
    const auto other = composition->tasks().create_task(healthy, {"healthy-create"});
    EXPECT_TRUE(other.ok());
    if (other.ok()) {
        const auto query_started = std::chrono::steady_clock::now();
        EXPECT_TRUE(composition->tasks().get_task(other.value()).ok());
        EXPECT_LT(std::chrono::steady_clock::now() - query_started, 50ms);
    }
    released.store(true);
    std::this_thread::sleep_for(30ms);
    EXPECT_EQ(composition->tasks().get_active_config(id).value().name, rolling.name);
    EXPECT_EQ(composition->tasks().get_task(id).value().control_generation, 6U);
    EXPECT_TRUE(composition->shutdown(std::chrono::steady_clock::now() + 2s).ok());
}

TEST_F(PipelineControllerTest, FullPrepareOpenRotateDrainCommitAndCleanupLifecycle) {
    auto created = pipeline::PipelineController::create(make_options(7, 1));
    ASSERT_TRUE(created.ok()) << created.status().message();
    auto controller = std::move(created.value());

    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok()) << prepared.status().message();
    EXPECT_EQ(prepared.value().pipeline_id, 1ULL);

    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    auth.recording_base = 0;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);

    // Wait for records to be accepted, then rotate to segment 8.
    const auto until = std::chrono::steady_clock::now() + 2s;
    while ((controller->snapshot().value().gate.accepted_records < 2 ||
            controller->snapshot().value().segment_id != 7U) &&
           std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(2ms);
    }
    ASSERT_GE(controller->snapshot().value().gate.accepted_records, 2ULL);

    // A cut may leave an old-Segment candidate temporarily in flight. The
    // production rotation driver retries the same successor after Unavailable.
    const auto rotation_retry_until = std::chrono::steady_clock::now() + 2s;
    const auto rotation_deadline = soon();
    auto rotated = [&] {
        for (;;) {
            auto result = controller->rotate(8, rotation_deadline);
            if (result.ok() || result.status().code() != StatusCode::Unavailable ||
                std::chrono::steady_clock::now() >= rotation_retry_until) {
                return result;
            }
            auto snapshot = controller->snapshot();
            if (!snapshot.ok() || snapshot.value().successor_segment_id != 8ULL) {
                return result;
            }
            std::this_thread::sleep_for(2ms);
        }
    }();
    ASSERT_TRUE(rotated.ok()) << static_cast<int>(rotated.status().code()) << ": "
                              << rotated.status().message();
    ASSERT_TRUE(rotated.value().has_value());
    const auto rotated_work = rotated.value()->work_id;
    EXPECT_EQ(rotated.value()->segment_id, 7ULL);
    ASSERT_TRUE(catalog_->commit(std::move(*rotated.value())).ok());
    ASSERT_TRUE(controller->acknowledge_data(rotated_work, 7).ok());

    // Wait for new admissions after rotation, not the cumulative count.
    const auto accepted_before_successor = controller->snapshot().value().gate.accepted_records;
    const auto until2 = std::chrono::steady_clock::now() + 2s;
    while (controller->snapshot().value().gate.accepted_records < accepted_before_successor + 2 &&
           std::chrono::steady_clock::now() < until2) {
        std::this_thread::sleep_for(2ms);
    }
    ASSERT_GE(controller->snapshot().value().gate.accepted_records, accepted_before_successor + 2);
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    ASSERT_TRUE(drained.ok()) << static_cast<int>(drained.status().code()) << " "
                              << drained.status().message();
    ASSERT_TRUE(drained.value().has_value());
    const auto drained_work = drained.value()->work_id;
    EXPECT_EQ(drained.value()->segment_id, 8ULL);
    ASSERT_TRUE(catalog_->commit(std::move(*drained.value())).ok());
    ASSERT_TRUE(controller->acknowledge_data(drained_work, 8).ok());

    ASSERT_TRUE(controller->quiesce(soon()).ok());
    ASSERT_TRUE(controller->cleanup(soon()).ok());
    EXPECT_TRUE(controller->snapshot().value().quiescence.settled);
    EXPECT_EQ(catalog_->snapshot().visible, 2U);
    EXPECT_TRUE(catalog_->get(rodaq::DataId{7}).ok());
    EXPECT_TRUE(catalog_->get(rodaq::DataId{8}).ok());
}

TEST_F(PipelineControllerTest, TaskStopReportsImpactWhenWrittenSegmentCannotSeal) {
    auto control = rodaq::ExecutionLane::create(2, 8).value();
    struct LaneGuard {
        std::shared_ptr<rodaq::ExecutionLane> lane;
        ~LaneGuard() { (void)lane->shutdown(std::chrono::steady_clock::now() + 2s); }
    } control_guard{control};
    std::shared_ptr<pipeline::PipelineController> controller;
    auto opened = open_test_task_service(control, controller);
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    auto service = std::move(opened.value());

    rodaq::TaskConfig config;
    config.name = "failed-seal";
    config.segment_policy.max_duration = 60s;
    config.pipelines = {make_options(7, 1, R"({"mode":"fail_seal"})").definition};
    config.pipelines.front().pipeline_id = 0;
    for (auto& stream : config.pipelines.front().streams) {
        stream.stream_id = 0;
    }
    auto task = service->create_task(config, {"create"});
    ASSERT_TRUE(task.ok()) << task.status().message();
    const auto id = task.value();
    const auto wait_terminal = [&](auto operation) {
        auto result = service->get_operation(id, operation).value();
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while ((result.state == rodaq::OperationState::Accepted ||
                result.state == rodaq::OperationState::InProgress) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
            result = service->get_operation(id, operation).value();
        }
        return result;
    };
    auto start = service->start(id, {"start"}, {true, 1});
    ASSERT_TRUE(start.ok());
    ASSERT_EQ(wait_terminal(start.value()).state, rodaq::OperationState::Succeeded);
    const auto wait_until = [](auto predicate) {
        const auto end = std::chrono::steady_clock::now() + 2s;
        while (!predicate() && std::chrono::steady_clock::now() < end) {
            std::this_thread::sleep_for(1ms);
        }
        return predicate();
    };
    EXPECT_TRUE(wait_until([&] { return controller->snapshot().value().records.consumed >= 2; }));

    auto stop = service->stop(id, {"stop"}, {true, 2});
    ASSERT_TRUE(stop.ok());
    const auto terminal = wait_terminal(stop.value());
    const auto facts = controller->snapshot().value();
    EXPECT_EQ(terminal.state, rodaq::OperationState::PartiallySucceeded);
    EXPECT_NE(terminal.status_code, StatusCode::Ok);
    EXPECT_EQ(terminal.data_impact, rodaq::DataImpact::OutputFailure);
    EXPECT_EQ(service->get_task(id).value().data_impact, rodaq::DataImpact::OutputFailure);
    EXPECT_EQ(
        service->get_runtime_snapshot(id).value().data_impact, rodaq::DataImpact::OutputFailure);
    EXPECT_GT(facts.records.consumed, 0U);
    EXPECT_EQ(facts.records.accepted, facts.records.consumed);
    EXPECT_TRUE(facts.quiescence.settled);
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    EXPECT_TRUE(facts.quiescence.storage_closed);
    EXPECT_TRUE(facts.quiescence.source_quiesced);
    EXPECT_EQ(facts.data_work_id, 0U);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7.tmp"));
    ASSERT_TRUE(controller->cleanup(soon()).ok());
}

TEST_F(PipelineControllerTest, TaskStopSettlesBothSegmentsAfterInterruptedRotation) {
    auto control = rodaq::ExecutionLane::create(2, 8).value();
    struct LaneGuard {
        std::shared_ptr<rodaq::ExecutionLane> lane;
        ~LaneGuard() { (void)lane->shutdown(std::chrono::steady_clock::now() + 2s); }
    } control_guard{control};
    std::shared_ptr<pipeline::PipelineController> controller;
    auto opened = open_test_task_service(control, controller);
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    auto service = std::move(opened.value());

    rodaq::TaskConfig config;
    config.name = "interrupted-rotation";
    config.segment_policy.max_duration = 60s;
    config.pipelines = {make_options(7, 1).definition};
    config.pipelines.front().pipeline_id = 0;
    for (auto& stream : config.pipelines.front().streams) {
        stream.stream_id = 0;
    }
    auto task = service->create_task(config, {"create"});
    ASSERT_TRUE(task.ok()) << task.status().message();
    const auto id = task.value();
    const auto wait_terminal = [&](auto operation) {
        auto result = service->get_operation(id, operation).value();
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while ((result.state == rodaq::OperationState::Accepted ||
                result.state == rodaq::OperationState::InProgress) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
            result = service->get_operation(id, operation).value();
        }
        return result;
    };
    auto start = service->start(id, {"start"}, {true, 1});
    ASSERT_TRUE(start.ok());
    ASSERT_EQ(wait_terminal(start.value()).state, rodaq::OperationState::Succeeded);
    const auto wait_until = [](auto predicate) {
        const auto end = std::chrono::steady_clock::now() + 2s;
        while (!predicate() && std::chrono::steady_clock::now() < end) {
            std::this_thread::sleep_for(1ms);
        }
        return predicate();
    };
    EXPECT_TRUE(wait_until([&] { return controller->snapshot().value().records.consumed >= 2; }));

    // Block the actual Writer lane after successor descriptor preparation, before
    // the Segment cut. A producer schedules the pump behind the blocker. The
    // real wait_idle deadline then leaves a valid post-cut successor in place.
    std::promise<void> release;
    auto blocker = std::make_shared<Blocker>();
    blocker->release = release.get_future().share();
    auto entered = blocker->entered.get_future();
    unsigned samples = 0;
    const std::function<void()> hook = [&] {
        if (++samples == 2) {
            EXPECT_TRUE(lane_->submit(blocker).ok());
            EXPECT_EQ(entered.wait_for(1s), std::future_status::ready);
            EXPECT_TRUE(wait_until(
                [&] { return controller->snapshot().value().quiescence.writer_inflight != 0; }));
        }
    };
    clock_hook = &hook;
    auto rotated = controller->rotate(8, plugin::Deadline::after(250ms).value());
    clock_hook = nullptr;
    const auto interrupted = controller->snapshot().value();
    release.set_value();
    EXPECT_FALSE(rotated.ok());
    if (!rotated.ok()) {
        EXPECT_EQ(rotated.status().code(), StatusCode::DeadlineExceeded);
    }
    EXPECT_EQ(interrupted.successor_segment_id, 8ULL);
    EXPECT_TRUE(wait_until([&] {
        return controller->snapshot().value().records.accepted > interrupted.records.accepted;
    }));
    auto stop = service->stop(id, {"stop"}, {true, 2});
    ASSERT_TRUE(stop.ok());
    const auto terminal = wait_terminal(stop.value());
    const auto facts = controller->snapshot().value();
    EXPECT_EQ(terminal.state, rodaq::OperationState::Succeeded)
        << "Stop status=" << static_cast<int>(terminal.status_code)
        << " accepted=" << facts.records.accepted << " consumed=" << facts.records.consumed
        << " queued=" << facts.queue.queued_records;
    EXPECT_EQ(terminal.status_code, StatusCode::Ok);
    EXPECT_EQ(terminal.data_impact, rodaq::DataImpact::None);
    EXPECT_TRUE(facts.quiescence.settled);
    EXPECT_EQ(facts.records.accepted, facts.records.consumed);
    EXPECT_EQ(facts.records.known_unconsumed, 0ULL);
    EXPECT_EQ(facts.records.unknown, 0ULL);
    EXPECT_EQ(catalog_->snapshot().visible, 2U);
    std::uint64_t persisted = 0;
    for (const auto segment : {7ULL, 8ULL}) {
        auto data = catalog_->get(rodaq::DataId{segment});
        EXPECT_TRUE(data.ok());
        if (!data.ok()) {
            continue;
        }
        std::uint64_t segment_records = 0;
        for (const auto& coverage : data.value().coverage) {
            EXPECT_EQ(coverage.accepted, coverage.consumed);
            EXPECT_EQ(coverage.known_unconsumed, 0ULL);
            EXPECT_EQ(coverage.unknown, 0ULL);
            segment_records += coverage.consumed;
        }
        EXPECT_GT(segment_records, 0ULL);
        persisted += segment_records;
    }
    EXPECT_EQ(persisted, facts.records.accepted);

    // Preserve test teardown even on the pre-fix red path.
    if (!facts.quiescence.settled) {
        auto remaining = controller->drain(soon());
        if (remaining.ok() && remaining.value()) {
            const auto work = remaining.value()->work_id;
            const auto segment = remaining.value()->segment_id;
            auto committed = catalog_->commit(std::move(*remaining.value()));
            if (committed.ok()) {
                (void)controller->acknowledge_data(work, segment);
            }
        }
        (void)controller->cleanup(soon());
    }
}

#ifdef RODAQ_PIPELINE_MCAP_PACKAGE
TEST_F(PipelineControllerTest, GenericAcquisitionThroughMcapAndDataCommit) {
    auto options = make_options(15, 1);
    options.definition.storage = {
        "com.rodaq.storage.mcap", "1.0.0", R"({"format_version":"1.0","profile":"generic"})"};
    options.manifest.storage = {"com.rodaq.storage.mcap", "RoDAQ MCAP Storage", "1.0.0"};
    options.manifest.format = "mcap";
    auto created = pipeline::PipelineController::create(std::move(options));
    ASSERT_TRUE(created.ok()) << created.status().message();
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok()) << prepared.status().message();
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    const auto until = std::chrono::steady_clock::now() + 2s;
    while ((controller->snapshot().value().gate.accepted_records < 2 ||
            controller->snapshot().value().segment_id != 7U) &&
           std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(2ms);
    }
    ASSERT_GE(controller->snapshot().value().gate.accepted_records, 2ULL);
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    ASSERT_TRUE(drained.ok()) << static_cast<int>(drained.status().code()) << " "
                              << drained.status().message();
    ASSERT_TRUE(drained.value());
    const auto work = drained.value()->work_id;
    const auto physical = drained.value()->files.total_physical_bytes;
    controller->begin_commit(physical);
    drained.value()->on_committed = [controller](const rodaq::DataSummary& summary) {
        controller->observe_committed(summary);
    };
    EXPECT_EQ(controller->snapshot().value().pending_commit_bytes, physical);
    EXPECT_EQ(controller->snapshot().value().committed_bytes, 0U);
    ASSERT_TRUE(catalog_->commit(std::move(*drained.value())).ok());
    const auto committed = catalog_->get(rodaq::DataId{15}).value().summary;
    EXPECT_EQ(controller->snapshot().value().committed_bytes, committed.physical_bytes);
    controller->observe_committed(committed);
    EXPECT_EQ(controller->snapshot().value().committed_bytes, committed.physical_bytes);
    ASSERT_TRUE(controller->acknowledge_data(work, 15).ok());
    EXPECT_EQ(controller->snapshot().value().pending_commit_bytes, 0U);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
    EXPECT_TRUE(controller->snapshot().value().quiescence.settled);
    auto info = catalog_->get(rodaq::DataId{15});
    ASSERT_TRUE(info.ok());
    ASSERT_EQ(info.value().files.size(), 1U);
    EXPECT_EQ(info.value().files[0].display_name, "15.mcap");
    const auto dir = volume_->data_directory() / "15";
    const auto bytes = rodaq::persistence::read_file(dir, "15.mcap", 65536);
    ASSERT_TRUE(bytes.ok());
    ASSERT_GE(bytes.value().size(), 16U);
    EXPECT_EQ(bytes.value().substr(0, 8), std::string("\x89MCAP0\r\n", 8));
    const auto manifest = rodaq::persistence::read_file(dir, "manifest.json", 65536);
    ASSERT_TRUE(manifest.ok());
    auto decoded = data::decode_manifest(manifest.value(), {});
    ASSERT_TRUE(decoded.ok());
    ASSERT_FALSE(decoded.value().descriptors.empty());
    EXPECT_EQ(decoded.value().descriptors[0].message_encoding, "raw");
    EXPECT_GT(decoded.value().input_coverage[0].consumed, 0U);
}
#endif

TEST_F(PipelineControllerTest, StorageUnknownFailurePreventsNormalDataCommit) {
    auto created = pipeline::PipelineController::create(
        make_options(11, 1, R"({"mode":"prefix_unknown","prefix":0})"));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());

    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);

    // Trigger an unknown tail for any batch size, including one record.
    const auto until = std::chrono::steady_clock::now() + 2s;
    while (controller->snapshot().value().gate.accepted_records == 0 &&
           std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(2ms);
    }
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    // Storage Unknown failure refuses normal commit and returns DataLoss.
    EXPECT_EQ(drained.status().code(), StatusCode::DataLoss);
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    const auto facts = controller->snapshot().value();
    EXPECT_EQ(facts.data_work_id, 0U);
    EXPECT_GT(facts.records.unknown, 0U);
    EXPECT_EQ(facts.records.unknown + facts.records.known_unconsumed, facts.gate.accepted_records);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "11.tmp"));
    ASSERT_TRUE(controller->cleanup(soon()).ok());
    EXPECT_TRUE(controller->snapshot().value().quiescence.settled);
}

}  // namespace

TEST_F(PipelineControllerTest, TaskCloseTimeoutRetainsQueuedPipelineOwnership) {
    for (const auto child_capacity : {1U, 8U}) {
        auto cleanup = rodaq::ExecutionLane::create(2, 8).value();
        auto children = rodaq::ExecutionLane::create(1, child_capacity).value();
        std::promise<void> release;
        auto blocker = std::make_shared<Blocker>();
        blocker->release = release.get_future().share();
        struct ReleaseGuard {
            std::promise<void>& signal;
            ~ReleaseGuard() { signal.set_value(); }
        };
        // Lanes are drained after release even if a test assertion returns early.
        std::vector<std::shared_ptr<pipeline::PipelineController>> controllers;
        struct LaneGuard {
            std::vector<std::shared_ptr<pipeline::PipelineController>>& controllers;
            std::shared_ptr<rodaq::ExecutionLane> cleanup;
            std::shared_ptr<rodaq::ExecutionLane> children;
            ~LaneGuard() {
                (void)children->shutdown(std::chrono::steady_clock::now() + 2s);
                (void)cleanup->shutdown(std::chrono::steady_clock::now() + 2s);
                for (const auto& controller : controllers) {
                    (void)controller->establish_control_fence();
                    (void)controller->drain(soon());
                    (void)controller->cleanup(soon());
                }
            }
        } lanes{controllers, cleanup, children};
        ReleaseGuard unblock{release};
        ASSERT_TRUE(children->submit(blocker).ok());
        ASSERT_EQ(blocker->entered.get_future().wait_for(2s), std::future_status::ready);

        rodaq::task::ServiceOptions options;
        fs::create_directory(root_ / "state");
        options.root = root_ / ("state-" + std::to_string(child_capacity));
        fs::create_directory(options.root);
        options.plugin_manager = manager_;
        options.create_lane = lane_;
        options.control_lane = cleanup;
        options.resource_profiles = {{"default", 1000000}};
        options.output_roots = {"default"};
        options.allowed_plugins = {
            {"rodaq.fake.acquisition", "1.0.0", rodaq::task::AdmissionRole::Acquisition},
            {"rodaq.fake.storage", "1.0.0", rodaq::task::AdmissionRole::Storage}};
        auto execution = std::make_shared<rodaq::task::RunExecutionOptions>();
        execution->preparation_lane = cleanup;
        execution->cleanup_lane = cleanup;
        execution->pipeline_cleanup_lane = children;
        execution->sample = test_clock;
        execution->native_timeout = 50ms;
        execution->resolve = [this, &controllers](
                                 auto id, auto version, auto generation,
                                 const auto& config) -> rodaq::Result<rodaq::task::RunInputs> {
            rodaq::task::RunInputs inputs;
            for (const auto& definition : config.pipelines) {
                auto opts = make_options(definition.pipeline_id, definition.pipeline_id);
                opts.definition = definition;
                opts.streams = {
                    {definition.streams[0].stream_id, "first", 16},
                    {definition.streams[1].stream_id, "second", 16}};
                opts.identity.task_id = id;
                opts.identity.control_generation = generation;
                opts.manifest.task_id = id;
                opts.manifest.config_version = version;
                opts.manifest.control_generation = generation;
                auto controller = pipeline::PipelineController::create(std::move(opts));
                if (!controller.ok()) {
                    return controller.status();
                }
                controllers.push_back(controller.value());
                inputs.pipelines.push_back({std::move(controller.value()), true, {}, false});
            }
            return inputs;
        };
        options.execution = execution;
        auto opened = rodaq::daq::Composition::open_task_service(std::move(options));
        ASSERT_TRUE(opened.ok()) << opened.status().message();
        auto service = std::move(opened.value());
        rodaq::TaskConfig config;
        config.name = "close-ownership";
        config.segment_policy.max_duration = 60s;
        config.pipelines = {make_options(1, 1).definition, make_options(2, 2).definition};
        for (auto& definition : config.pipelines) {
            definition.pipeline_id = 0;
            definition.acquisition.json = R"({"streams":["first","second"],"mode":"silent"})";
            for (auto& stream : definition.streams) {
                stream.stream_id = 0;
            }
        }
        auto created = service->create_task(config, {"create"});
        ASSERT_TRUE(created.ok()) << created.status().message();
        const auto id = created.value();
        auto start = service->start(id, {"start"}, {true, 1});
        ASSERT_TRUE(start.ok());
        const auto wait_terminal = [&](auto operation) {
            auto result = service->get_operation(id, operation).value();
            const auto deadline = std::chrono::steady_clock::now() + 2s;
            while ((result.state == rodaq::OperationState::Accepted ||
                    result.state == rodaq::OperationState::InProgress) &&
                   std::chrono::steady_clock::now() < deadline) {
                std::this_thread::yield();
                result = service->get_operation(id, operation).value();
            }
            return result;
        };
        ASSERT_EQ(wait_terminal(start.value()).state, rodaq::OperationState::Succeeded);
        auto stop = service->stop(id, {"stop"}, {true, 2});
        ASSERT_TRUE(stop.ok());
        EXPECT_EQ(wait_terminal(stop.value()).status_code, StatusCode::DeadlineExceeded);
        EXPECT_EQ(
            service->get_task(id).value().execution_condition, rodaq::ExecutionCondition::Draining);
        EXPECT_EQ(children->snapshot().queued, std::min(child_capacity, 2U));
        auto retry = service->stop(id, {"stop-again"}, {true, 3});
        ASSERT_TRUE(retry.ok());
        EXPECT_EQ(wait_terminal(retry.value()).status_code, StatusCode::DeadlineExceeded);
        EXPECT_EQ(children->snapshot().queued, std::min(child_capacity, 2U));
    }
}

TEST_F(PipelineControllerTest, LazySegmentReservationWaitsForFirstAcceptedRecord) {
    auto created = pipeline::PipelineController::create(make_options(7, 1));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7.tmp"));
    EXPECT_EQ(controller->snapshot().value().segment_id, 0U);

    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] {
        const auto snap = controller->snapshot();
        return snap.ok() && capacity_->snapshot().segment_slots == 1 &&
               snap.value().segment_id == 7ULL && fs::exists(volume_->data_directory() / "7.tmp");
    }));
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    ASSERT_TRUE(drained.ok());
    ASSERT_TRUE(drained.value());
    const auto work = drained.value()->work_id;
    drained.value()->on_committed = [controller](const rodaq::DataSummary& summary) {
        controller->observe_committed(summary);
    };
    ASSERT_TRUE(catalog_->commit(std::move(*drained.value())).ok());
    ASSERT_TRUE(controller->acknowledge_data(work, 7).ok());
    EXPECT_EQ(controller->snapshot().value().committed_data_count, 1U);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
    EXPECT_TRUE(catalog_->get(rodaq::DataId{7}).ok());
}

TEST_F(PipelineControllerTest, ReservationFailureSettlesAcceptedInputAsKnownUnconsumed) {
    auto options = make_options(13, 1);
    auto limited = data::VolumeCapacity::create(
        {500000, 1000, 100, 100000000000ULL, 16, 1, 32, 200, 400, 1000});
    ASSERT_TRUE(limited.ok());
    auto probe = limited.value().begin_space_sample(100);
    ASSERT_TRUE(probe.ok());
    ASSERT_TRUE(limited.value().finish_space_sample(probe.value(), 10000000, 100).ok());
    auto limited_capacity = std::make_shared<data::VolumeCapacity>(std::move(limited.value()));
    options.capacity = limited_capacity;

    auto created = pipeline::PipelineController::create(std::move(options));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    EXPECT_EQ(limited_capacity->snapshot().segment_slots, 0U);

    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] {
        const auto snap = controller->snapshot();
        return snap.ok() && snap.value().gate.accepted_records != 0 &&
               snap.value().failure != StatusCode::Ok;
    }));
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    EXPECT_EQ(drained.status().code(), StatusCode::ResourceExhausted);
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().segment_id, 0U);
    EXPECT_EQ(facts.value().records.consumed, 0U);
    EXPECT_EQ(facts.value().records.unknown, 0U);
    EXPECT_EQ(facts.value().records.known_unconsumed, facts.value().gate.accepted_records);
    // A Segment that was never opened has no native side effect and owns no
    // ended output fact.
    EXPECT_FALSE(facts.value().ended_output.has_value());
    EXPECT_FALSE(facts.value().ended_output_unknown);
    EXPECT_EQ(limited_capacity->snapshot().segment_slots, 0U);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "13.tmp"));
    ASSERT_TRUE(controller->cleanup(soon()).ok());
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
}

TEST_F(PipelineControllerTest, OutputFailureDoesNotRollbackConsumedInputAndOldDataSurvives) {
    {
        auto created = pipeline::PipelineController::create(make_options(11, 1));
        ASSERT_TRUE(created.ok());
        auto controller = std::move(created.value());
        auto prepared = controller->prepare(soon());
        ASSERT_TRUE(prepared.ok());
        pipeline::OpenAuthorization auth;
        auth.task_id = rodaq::test::manifest_identity().task_id;
        auth.pipeline_id = 1;
        auth.instance_id = prepared.value().instance_id;
        auth.control_generation = 7;
        auth.prepared_monotonic = prepared.value().prepared_monotonic;
        auth.opened_monotonic = prepared.value().prepared_monotonic;
        ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
        ASSERT_TRUE(
            wait_until([&] { return controller->snapshot().value().records.consumed >= 2; }));
        ASSERT_TRUE(controller->close_admission(7).ok());
        auto drained = controller->drain(soon());
        ASSERT_TRUE(drained.ok());
        ASSERT_TRUE(drained.value());
        const auto work = drained.value()->work_id;
        ASSERT_TRUE(catalog_->commit(std::move(*drained.value())).ok());
        ASSERT_TRUE(controller->acknowledge_data(work, 11).ok());
        ASSERT_TRUE(controller->cleanup(soon()).ok());
    }
    ASSERT_EQ(catalog_->snapshot().visible, 1U);
    const auto old = catalog_->get(rodaq::DataId{11});
    ASSERT_TRUE(old.ok());

    auto options = make_options(
        12, 2, R"({"mode":"output_failure_after","output_cap":90,"fail_after_records":100})",
        R"({"streams":["first","second"],"period_us":200,"payload_bytes":4})");
    options.envelope.max_batch_records = 10;
    auto created = pipeline::PipelineController::create(std::move(options));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 2;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] {
        const auto snap = controller->snapshot();
        return snap.ok() && snap.value().records.consumed >= 100 &&
               snap.value().failure != StatusCode::Ok;
    }));
    const auto observed = controller->snapshot();
    ASSERT_TRUE(observed.ok());
    const auto consumed = observed.value().records.consumed;
    EXPECT_GE(consumed, 100U);
    ASSERT_TRUE(observed.value().current_output);
    EXPECT_EQ(observed.value().current_output->output_units, 90U);
    EXPECT_EQ(observed.value().current_output->output_failures, 1U);
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    EXPECT_FALSE(drained.ok());
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().records.consumed, consumed);
    EXPECT_GE(facts.value().records.consumed, 100U);
    EXPECT_EQ(facts.value().records.unknown, 0U);
    EXPECT_EQ(
        facts.value().records.accepted,
        facts.value().records.consumed + facts.value().records.known_unconsumed);
    EXPECT_TRUE(facts.value().ended_output);
    EXPECT_EQ(facts.value().ended_output->output_failures, 1U);
    EXPECT_EQ(catalog_->snapshot().visible, 1U);
    EXPECT_TRUE(catalog_->get(rodaq::DataId{11}).ok());
    EXPECT_FALSE(catalog_->get(rodaq::DataId{12}).ok());
    EXPECT_EQ(facts.value().data_work_id, 0U);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
}

TEST_F(PipelineControllerTest, PolicyUnusedAndOutputUnitsRemainStorageFacts) {
    auto created = pipeline::PipelineController::create(
        make_options(17, 1, R"({"mode":"policy_unused","policy_unused":1})"));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] { return controller->snapshot().value().records.consumed >= 3; }));
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    ASSERT_TRUE(drained.ok());
    ASSERT_TRUE(drained.value());
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().records.accepted, facts.value().records.consumed);
    EXPECT_EQ(facts.value().ended_output->policy_unused, 1U);
    EXPECT_EQ(facts.value().ended_output->output_failures, 0U);
    EXPECT_EQ(drained.value()->manifest.output_summary.policy_unused, 1U);
    EXPECT_EQ(
        drained.value()->manifest.output_summary.output_units + 1U, facts.value().records.consumed);
    const auto work = drained.value()->work_id;
    ASSERT_TRUE(catalog_->commit(std::move(*drained.value())).ok());
    ASSERT_TRUE(controller->acknowledge_data(work, 17).ok());
    ASSERT_TRUE(controller->cleanup(soon()).ok());
}

TEST_F(PipelineControllerTest, DiscardOnlySegmentClosesWithoutDataAndRetainsConsumption) {
    auto created =
        pipeline::PipelineController::create(make_options(18, 1, R"({"mode":"discard_all"})"));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] { return controller->snapshot().value().records.consumed >= 2; }));
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    ASSERT_TRUE(drained.ok());
    EXPECT_FALSE(drained.value().has_value());
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().records.unknown, 0U);
    EXPECT_EQ(facts.value().records.known_unconsumed, 0U);
    EXPECT_EQ(facts.value().records.accepted, facts.value().records.consumed);
    EXPECT_EQ(facts.value().committed_data_count, 0U);
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
    EXPECT_TRUE(controller->snapshot().value().quiescence.settled);
}

TEST_F(PipelineControllerTest, CommitBacklogBoundsNextSegmentReservation) {
    auto options = make_options(19, 1);
    auto limited = data::VolumeCapacity::create(
        {10000000, 4000000, 100, 100000000000ULL, 1, 1, 32, 200, 400, 1000});
    ASSERT_TRUE(limited.ok());
    auto probe = limited.value().begin_space_sample(100);
    ASSERT_TRUE(probe.ok());
    ASSERT_TRUE(limited.value().finish_space_sample(probe.value(), 10000000, 100).ok());
    auto limited_capacity = std::make_shared<data::VolumeCapacity>(std::move(limited.value()));
    options.capacity = limited_capacity;
    auto created = pipeline::PipelineController::create(std::move(options));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] { return controller->snapshot().value().records.consumed >= 2; }));
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    ASSERT_TRUE(drained.ok());
    ASSERT_TRUE(drained.value());
    // The sealed handoff retains the only Segment/commit slot until actual
    // publication acknowledgement. A successor must not oversubscribe it.
    EXPECT_EQ(controller->snapshot().value().data_work_id, drained.value()->work_id);
    auto blocked = controller->rotate(20, soon());
    EXPECT_EQ(blocked.status().code(), StatusCode::ResourceExhausted);
    const auto work = drained.value()->work_id;
    ASSERT_TRUE(catalog_->commit(std::move(*drained.value())).ok());
    ASSERT_TRUE(controller->acknowledge_data(work, 19).ok());
    ASSERT_TRUE(controller->cleanup(soon()).ok());
    EXPECT_TRUE(catalog_->get(rodaq::DataId{19}).ok());
}

TEST_F(PipelineControllerTest, LegalPartialTailIsConsumedBeforeLaterInputAfterRotation) {
    auto created = pipeline::PipelineController::create(
        make_options(22, 1, R"({"mode":"legal_partial_once","prefix":1})"));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] { return controller->snapshot().value().records.consumed >= 1; }));

    auto rotated = controller->rotate(23, soon());
    ASSERT_TRUE(rotated.ok()) << rotated.status().message();
    ASSERT_TRUE(rotated.value());
    EXPECT_EQ(rotated.value()->segment_id, 22U);
    const auto old_work = rotated.value()->work_id;
    ASSERT_TRUE(catalog_->commit(std::move(*rotated.value())).ok());
    ASSERT_TRUE(controller->acknowledge_data(old_work, 22).ok());

    // The untouched suffix from the legal boundary is now consumed on segment
    // 23 before newly admitted records.
    ASSERT_TRUE(wait_until([&] { return controller->snapshot().value().records.consumed >= 2; }));
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    ASSERT_TRUE(drained.ok()) << drained.status().message();
    ASSERT_TRUE(drained.value());
    EXPECT_EQ(drained.value()->segment_id, 23U);
    const auto new_work = drained.value()->work_id;
    ASSERT_TRUE(catalog_->commit(std::move(*drained.value())).ok());
    ASSERT_TRUE(controller->acknowledge_data(new_work, 23).ok());
    ASSERT_TRUE(controller->cleanup(soon()).ok());
    EXPECT_TRUE(catalog_->get(rodaq::DataId{22}).ok());
    EXPECT_TRUE(catalog_->get(rodaq::DataId{23}).ok());
}

TEST_F(PipelineControllerTest, OpenFailureSettlesInputsWithoutAnyPublishedSegment) {
    auto created =
        pipeline::PipelineController::create(make_options(24, 1, R"({"mode":"fail_open"})"));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] {
        const auto snap = controller->snapshot();
        return snap.ok() && snap.value().failure != StatusCode::Ok &&
               snap.value().gate.accepted_records != 0;
    }));
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    EXPECT_FALSE(drained.ok());
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().records.consumed, 0U);
    EXPECT_EQ(facts.value().records.unknown, 0U);
    EXPECT_EQ(facts.value().records.known_unconsumed, facts.value().gate.accepted_records);
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "24.tmp"));
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
}

TEST_F(PipelineControllerTest, IdleMaintenanceDetectsAsynchronousOutputFailure) {
    auto created = pipeline::PipelineController::create(make_options(
        25, 1, R"({"mode":"async_output_failure","delay_ms":20})",
        R"({"streams":["first","second"],"period_us":500000,"payload_bytes":4})"));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] { return controller->snapshot().value().records.consumed >= 1; }));
    EXPECT_EQ(controller->snapshot().value().failure, StatusCode::Ok);
    ASSERT_TRUE(wait_until([&] {
        (void)controller->maintenance();
        std::this_thread::sleep_for(5ms);
        return controller->snapshot().value().failure != StatusCode::Ok;
    }));
    const auto detected = controller->snapshot();
    ASSERT_TRUE(detected.ok());
    EXPECT_TRUE(detected.value().gate.control_fence);
    ASSERT_TRUE(detected.value().current_output);
    EXPECT_EQ(detected.value().current_output->output_failures, 1U);
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    EXPECT_FALSE(drained.ok());
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
}

TEST_F(PipelineControllerTest, NextSegmentReservationFailureStillPublishesLegalPredecessor) {
    auto options = make_options(
        26, 1, "{}",
        R"({"streams":["first","second"],"period_us":1000,"payload_bytes":4,"record_limit":40})");
    options.envelope.max_segment_records = 8;
    auto limited = data::VolumeCapacity::create(
        {10000000, 4000000, 100, 100000000000ULL, 1, 1, 32, 200, 400, 1000});
    ASSERT_TRUE(limited.ok());
    auto probe = limited.value().begin_space_sample(100);
    ASSERT_TRUE(probe.ok());
    ASSERT_TRUE(limited.value().finish_space_sample(probe.value(), 10000000, 100).ok());
    auto limited_capacity = std::make_shared<data::VolumeCapacity>(std::move(limited.value()));
    options.capacity = limited_capacity;
    auto created = pipeline::PipelineController::create(std::move(options));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] {
        const auto snap = controller->snapshot();
        return snap.ok() && snap.value().records.consumed >= 8 &&
               snap.value().gate.accepted_records >= 20;
    }));
    ASSERT_TRUE(controller->close_admission(7).ok());

    auto drained = controller->drain(
        soon(), RODAQ_SEAL_REASON_STOP, [] { return rodaq::Result<std::uint64_t>(30); });
    ASSERT_TRUE(drained.ok()) << drained.status().message();
    ASSERT_TRUE(drained.value());
    EXPECT_EQ(drained.value()->segment_id, 26U);
    const auto work = drained.value()->work_id;
    ASSERT_TRUE(catalog_->commit(std::move(*drained.value())).ok());
    ASSERT_TRUE(controller->acknowledge_data(work, 26).ok());
    EXPECT_TRUE(catalog_->get(rodaq::DataId{26}).ok());

    auto remaining = controller->drain(
        soon(), RODAQ_SEAL_REASON_STOP, [] { return rodaq::Result<std::uint64_t>(30); });
    EXPECT_EQ(remaining.status().code(), StatusCode::ResourceExhausted);
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().segment_id, 0U);
    EXPECT_EQ(facts.value().records.unknown, 0U);
    EXPECT_EQ(
        facts.value().records.accepted,
        facts.value().records.consumed + facts.value().records.known_unconsumed);
    EXPECT_EQ(catalog_->snapshot().visible, 1U);
    EXPECT_EQ(limited_capacity->snapshot().segment_slots, 0U);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
}

TEST_F(PipelineControllerTest, IdleInstancePublishesNothingAndSettlesWithoutSegment) {
    auto created = pipeline::PipelineController::create(
        make_options(27, 1, "{}", R"({"mode":"silent","streams":["first","second"]})"));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    ASSERT_TRUE(drained.ok());
    EXPECT_FALSE(drained.value().has_value());
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().records.accepted, 0U);
    EXPECT_EQ(facts.value().segment_id, 0U);
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "27.tmp"));
    ASSERT_TRUE(controller->cleanup(soon()).ok());
    EXPECT_TRUE(controller->snapshot().value().quiescence.settled);
}

TEST_F(PipelineControllerTest, BufferedStorageProducesOutputOnlyAtSeal) {
    auto created = pipeline::PipelineController::create(make_options(
        28, 1, R"({"mode":"buffered"})",
        R"({"streams":["first","second"],"period_us":1000,"payload_bytes":4})"));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] {
        const auto snap = controller->snapshot();
        return snap.ok() && snap.value().records.consumed >= 2;
    }));
    const auto before = controller->snapshot();
    ASSERT_TRUE(before.ok());
    EXPECT_GE(before.value().records.consumed, 2U);
    ASSERT_TRUE(before.value().current_output_known);
    EXPECT_EQ(before.value().current_output->output_units, 0U);
    EXPECT_GT(before.value().current_buffered_bytes, 0U);
    EXPECT_FALSE(before.value().current_has_output_data);

    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    ASSERT_TRUE(drained.ok()) << drained.status().message();
    ASSERT_TRUE(drained.value());
    const auto settled = controller->snapshot();
    ASSERT_TRUE(settled.ok());
    EXPECT_EQ(
        drained.value()->manifest.output_summary.output_units, settled.value().records.consumed);
    const auto work = drained.value()->work_id;
    ASSERT_TRUE(catalog_->commit(std::move(*drained.value())).ok());
    ASSERT_TRUE(controller->acknowledge_data(work, 28).ok());
    ASSERT_TRUE(controller->cleanup(soon()).ok());
    EXPECT_TRUE(catalog_->get(rodaq::DataId{28}).ok());
}

TEST_F(PipelineControllerTest, BufferedStorageLegalEmptySealPublishesNothing) {
    auto created = pipeline::PipelineController::create(make_options(
        29, 1, R"({"mode":"buffered_empty"})",
        R"({"streams":["first","second"],"period_us":1000,"payload_bytes":4})"));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] { return controller->snapshot().value().records.consumed >= 2; }));
    const auto before = controller->snapshot();
    ASSERT_TRUE(before.ok());
    ASSERT_TRUE(before.value().current_output_known);
    EXPECT_EQ(before.value().current_output->output_units, 0U);
    EXPECT_GT(before.value().current_buffered_bytes, 0U);

    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    ASSERT_TRUE(drained.ok()) << drained.status().message();
    EXPECT_FALSE(drained.value().has_value());
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().records.accepted, facts.value().records.consumed);
    EXPECT_EQ(facts.value().records.unknown, 0U);
    EXPECT_EQ(facts.value().records.known_unconsumed, 0U);
    ASSERT_TRUE(facts.value().ended_output.has_value());
    EXPECT_EQ(facts.value().ended_output->output_units, 0U);
    EXPECT_EQ(facts.value().ended_output->policy_unused, facts.value().records.consumed);
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
    EXPECT_TRUE(controller->snapshot().value().quiescence.settled);
}

TEST_F(PipelineControllerTest, AbortFinalOutputFactsAreSampledAfterReturn) {
    auto created = pipeline::PipelineController::create(make_options(
        30, 1,
        R"({"mode":"output_failure_after","output_cap":1,"fail_after_records":2,"abort_facts_unknown":1})",
        R"({"streams":["first","second"],"period_us":1000,"payload_bytes":4,"record_limit":2})"));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] {
        const auto snap = controller->snapshot();
        return snap.ok() && snap.value().records.consumed >= 1 &&
               snap.value().failure != StatusCode::Ok;
    }));
    const auto consumed = controller->snapshot().value().records.consumed;
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    EXPECT_FALSE(drained.ok());
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().records.consumed, consumed);
    EXPECT_EQ(facts.value().records.unknown, 0U);
    EXPECT_TRUE(facts.value().ended_output_unknown);
    EXPECT_FALSE(facts.value().ended_output.has_value());
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
}

TEST_F(PipelineControllerTest, FakeFormatReaderVerifiesMultiStreamManifestAndBytes) {
    auto created = pipeline::PipelineController::create(make_options(
        31, 1, "{}", R"({"streams":["first","second"],"period_us":1000,"payload_bytes":4})"));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(
        wait_until([&] { return controller->snapshot().value().gate.accepted_records >= 6; }));
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    ASSERT_TRUE(drained.ok()) << drained.status().message();
    ASSERT_TRUE(drained.value());
    const auto work = drained.value()->work_id;
    ASSERT_TRUE(catalog_->commit(std::move(*drained.value())).ok());
    ASSERT_TRUE(controller->acknowledge_data(work, 31).ok());
    ASSERT_TRUE(controller->cleanup(soon()).ok());

    const auto data = catalog_->get(rodaq::DataId{31});
    ASSERT_TRUE(data.ok());
    const auto final_facts = controller->snapshot();
    ASSERT_TRUE(final_facts.ok());
    EXPECT_EQ(data.value().coverage.size(), 2U);
    EXPECT_EQ(data.value().output_summary.output_units, final_facts.value().records.consumed);
    for (const auto& coverage : data.value().coverage) {
        EXPECT_EQ(coverage.accepted, coverage.consumed);
        EXPECT_GT(coverage.consumed, 0U);
        EXPECT_EQ(coverage.known_unconsumed, 0U);
        EXPECT_EQ(coverage.unknown, 0U);
    }
    ASSERT_EQ(data.value().files.size(), 1U);
    const auto records = read_fake_records(
        volume_->data_directory() / "31" / data.value().files.front().relative_path);
    EXPECT_EQ(records.size(), final_facts.value().records.consumed);
    bool saw_stream_1 = false;
    bool saw_stream_2 = false;
    for (const auto& record : records) {
        saw_stream_1 = saw_stream_1 || record.stream_id == 1;
        saw_stream_2 = saw_stream_2 || record.stream_id == 2;
        ASSERT_EQ(record.payload.size(), 4U);
        EXPECT_EQ(
            static_cast<std::uint8_t>(record.payload[1]),
            static_cast<std::uint8_t>(record.payload[0] + 1));
        EXPECT_EQ(
            static_cast<std::uint8_t>(record.payload[2]),
            static_cast<std::uint8_t>(record.payload[0] + 2));
        EXPECT_EQ(
            static_cast<std::uint8_t>(record.payload[3]),
            static_cast<std::uint8_t>(record.payload[0] + 3));
    }
    EXPECT_TRUE(saw_stream_1);
    EXPECT_TRUE(saw_stream_2);
}

TEST_F(PipelineControllerTest, BufferedEmptyRotationPromotesSuccessorWithoutPhantomCommit) {
    auto created = pipeline::PipelineController::create(make_options(
        32, 1, R"({"mode":"buffered_empty"})",
        R"({"streams":["first","second"],"period_us":1000,"payload_bytes":4})"));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] {
        const auto snap = controller->snapshot();
        return snap.ok() && snap.value().records.consumed >= 2;
    }));

    const auto rotation_deadline = soon();
    const auto rotation_retry_until = std::chrono::steady_clock::now() + 2s;
    auto rotated = [&] {
        for (;;) {
            auto result = controller->rotate(8, rotation_deadline);
            if (result.ok() || result.status().code() != StatusCode::Unavailable ||
                std::chrono::steady_clock::now() >= rotation_retry_until) {
                return result;
            }
            auto snapshot = controller->snapshot();
            if (!snapshot.ok() || snapshot.value().successor_segment_id != 8ULL) {
                return result;
            }
            std::this_thread::sleep_for(2ms);
        }
    }();
    ASSERT_TRUE(rotated.ok()) << static_cast<int>(rotated.status().code()) << ": "
                              << rotated.status().message();
    // A legal empty predecessor publishes no Data and retains no commit slot.
    EXPECT_FALSE(rotated.value().has_value());
    {
        const auto snap = controller->snapshot();
        ASSERT_TRUE(snap.ok());
        EXPECT_EQ(snap.value().segment_id, 8ULL);
        EXPECT_EQ(snap.value().successor_segment_id, 0ULL);
        EXPECT_EQ(snap.value().quiescence.commit_inflight, 0U);
    }
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    ASSERT_TRUE(drained.ok()) << static_cast<int>(drained.status().code()) << " "
                              << drained.status().message();
    EXPECT_FALSE(drained.value().has_value());
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
    EXPECT_TRUE(controller->snapshot().value().quiescence.settled);
}

TEST_F(PipelineControllerTest, OpenedZeroConsumedFailureStillProducesEndedOutput) {
    auto created = pipeline::PipelineController::create(make_options(
        40, 1, R"({"mode":"prefix_unknown","prefix":0,"fail_on_non_ok":1})",
        R"({"streams":["first","second"],"period_us":200000,"payload_bytes":4})"));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] {
        const auto snap = controller->snapshot();
        return snap.ok() && snap.value().records.unknown >= 1;
    }));
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    EXPECT_FALSE(drained.ok());

    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_GE(facts.value().records.accepted, 1U);
    EXPECT_EQ(facts.value().records.consumed, 0U);
    EXPECT_GE(facts.value().records.unknown, 1U);
    EXPECT_EQ(
        facts.value().records.accepted,
        facts.value().records.known_unconsumed + facts.value().records.unknown);
    EXPECT_NE(facts.value().failure, StatusCode::Ok);
    // Opened with a K=0 non-OK tail: the Segment owns a trustworthy final fact
    // set, so ended output must be accumulated even though consumed == 0.
    EXPECT_FALSE(facts.value().ended_output_unknown);
    ASSERT_TRUE(facts.value().ended_output.has_value());
    EXPECT_EQ(facts.value().ended_output->output_units, 0U);
    EXPECT_EQ(facts.value().ended_output->policy_unused, 0U);
    EXPECT_EQ(facts.value().ended_output->output_failures, 1U);
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
}

TEST_F(PipelineControllerTest, ZeroConsumedUnknownFinalLatchesEndedOutputUnknown) {
    auto created = pipeline::PipelineController::create(make_options(
        42, 1, R"({"mode":"prefix_unknown","prefix":0,"fail_on_non_ok":1,"abort_facts_unknown":1})",
        R"({"streams":["first","second"],"period_us":200000,"payload_bytes":4})"));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] {
        const auto snap = controller->snapshot();
        return snap.ok() && snap.value().records.unknown >= 1;
    }));
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    EXPECT_FALSE(drained.ok());

    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_GE(facts.value().records.accepted, 1U);
    EXPECT_EQ(facts.value().records.consumed, 0U);
    EXPECT_GE(facts.value().records.unknown, 1U);
    EXPECT_EQ(
        facts.value().records.accepted,
        facts.value().records.known_unconsumed + facts.value().records.unknown);
    EXPECT_NE(facts.value().failure, StatusCode::Ok);
    // An opened Segment whose final query cannot be trusted latches ended
    // Unknown even with zero consumed.
    EXPECT_TRUE(facts.value().ended_output_unknown);
    EXPECT_FALSE(facts.value().ended_output.has_value());
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
}

TEST_F(PipelineControllerTest, StorageUnitDriftFencesWithoutPublication) {
    auto opts = make_options(
        41, 1, R"({"mode":"normal","unit_drift_call":1})",
        R"({"streams":["first","second"],"period_us":1000,"payload_bytes":4,"record_limit":6})");
    opts.envelope.max_batch_records = 1;
    auto created = pipeline::PipelineController::create(std::move(opts));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] {
        const auto snap = controller->snapshot();
        return snap.ok() && snap.value().failure != StatusCode::Ok;
    }));
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    EXPECT_FALSE(drained.ok());
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_NE(facts.value().failure, StatusCode::Ok);
    EXPECT_TRUE(facts.value().ended_output_unknown);
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
}

TEST_F(PipelineControllerTest, SealResultUnitMismatchIsRejectedWithoutPublication) {
    auto created = pipeline::PipelineController::create(make_options(
        43, 1, R"({"mode":"seal_drift"})",
        R"({"streams":["first","second"],"period_us":200000,"payload_bytes":4})"));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth;
    auth.task_id = rodaq::test::manifest_identity().task_id;
    auth.pipeline_id = 1;
    auth.instance_id = prepared.value().instance_id;
    auth.control_generation = 7;
    auth.prepared_monotonic = prepared.value().prepared_monotonic;
    auth.opened_monotonic = prepared.value().prepared_monotonic;
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(wait_until([&] {
        const auto snap = controller->snapshot();
        return snap.ok() && snap.value().records.consumed >= 1;
    }));
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    EXPECT_FALSE(drained.ok());
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().records.consumed, facts.value().records.accepted);
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
}
