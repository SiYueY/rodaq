#include <nlohmann/json.hpp>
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
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace rodaq {

struct TaskServiceContractAccess {
    static Result<void> close_admission(TaskService& service) { return service.close_admission(); }
    static Result<void> drain_shutdown(TaskService& service) { return service.drain_shutdown(); }
    static bool shutdown_settled(TaskService& service) { return service.shutdown_settled(); }

    static Result<void> schedule_rotation(TaskService& service, std::uint64_t now) {
        return service.schedule_rotation(now);
    }

    static Result<void> apply_retention(TaskService& service, data::DataCatalog& catalog) {
        return service.apply_retention(catalog);
    }

    static std::shared_ptr<data::DataCatalog> retention_catalog(TaskService& service) {
        return service.state_->options->execution->retention_catalog;
    }

    static std::shared_ptr<ExecutionLane> maintenance_lane(TaskService& service) {
        return service.state_->options->execution->maintenance_lane;
    }

    static std::shared_ptr<ExecutionLane> control_lane(TaskService& service) {
        return service.state_->options->control_lane;
    }

    static std::shared_ptr<ExecutionLane> cleanup_lane(TaskService& service) {
        return service.state_->options->execution->cleanup_lane;
    }

    static std::shared_ptr<task::TaskEntry> retained_entry(TaskService& service, TaskId id) {
        return service.state_->find(id);
    }

    static bool configuring(TaskService& service, TaskId id) {
        const auto entry = service.state_->find(id);
        std::lock_guard<std::mutex> lock(entry->control_mutex);
        return entry->configuring;
    }

    static bool rotation_settled(TaskService& service, TaskId id) {
        const auto entry = service.state_->find(id);
        std::lock_guard<std::mutex> lock(entry->control_mutex);
        if (!entry->execution) {
            return true;
        }
        std::lock_guard<std::mutex> execution_lock(entry->execution->mutex);
        return !entry->execution->rotating;
    }

    static bool maintenance_active(TaskService& service, TaskId id) {
        const auto entry = service.state_->find(id);
        std::lock_guard<std::mutex> lock(entry->control_mutex);
        return entry->maintenance_active;
    }

    static Result<void> wait_maintenance(TaskService& service, TaskId id) {
        const auto lane = service.state_->options->execution->maintenance_lane;
        auto idle = lane->wait_idle(std::chrono::steady_clock::now() + std::chrono::seconds{2});
        if (!idle.ok()) {
            return idle.status();
        }
        const auto entry = service.state_->find(id);
        if (!entry) {
            return Status(StatusCode::NotFound, {});
        }
        std::lock_guard<std::mutex> lock(entry->control_mutex);
        return entry->maintenance_active ? Result<void>(Status(StatusCode::InvalidState, {}))
                                         : Result<void>{};
    }
};

}  // namespace rodaq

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

std::vector<std::uint8_t> read_file_bytes(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

std::vector<FakeRecordView> read_fake_records(const fs::path& path) {
    const auto bytes = read_file_bytes(path);
    if (bytes.size() < 16 || std::string(bytes.begin(), bytes.begin() + 8) != "RDAQFK2\n") {
        ADD_FAILURE() << "Invalid Fake Format header";
        return {};
    }
    std::vector<FakeRecordView> records;
    std::size_t pos = 8U + 8U;  // magic + segment id
    bool footer = false;
    while (pos < bytes.size()) {
        if (bytes.size() - pos < 5) {
            ADD_FAILURE() << "Truncated frame header";
            return {};
        }
        const auto tag = read_le(bytes, pos, 1);
        if (tag == 3) {
            if (bytes.size() - pos != 8 || read_le(bytes, pos, 8) != records.size()) {
                ADD_FAILURE() << "Invalid Fake Format footer";
                return {};
            }
            footer = true;
            break;
        }
        const auto length = read_le(bytes, pos, 4);
        if (length > bytes.size() - pos) {
            ADD_FAILURE() << "Truncated frame";
            return {};
        }
        const auto end = pos + length;
        if (tag == 2) {
            if (length < 37) {
                ADD_FAILURE() << "Truncated record";
                return {};
            }
            FakeRecordView record;
            record.stream_id = read_le(bytes, pos, 8);
            record.descriptor_id = read_le(bytes, pos, 8);
            (void)read_le(bytes, pos, 8);
            (void)read_le(bytes, pos, 8);
            (void)read_le(bytes, pos, 1);
            const auto payload_size = read_le(bytes, pos, 4);
            if (payload_size != end - pos) {
                ADD_FAILURE() << "Invalid payload length";
                return {};
            }
            record.payload.assign(
                bytes.begin() + static_cast<std::ptrdiff_t>(pos),
                bytes.begin() + static_cast<std::ptrdiff_t>(pos + payload_size));
            records.push_back(std::move(record));
        } else if (tag != 1) {
            ADD_FAILURE() << "Unknown Fake Format frame";
            return {};
        }
        pos = end;
    }
    EXPECT_TRUE(footer);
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
        opts.definition.segment_policy.mode = rodaq::SegmentMode::AutoRotation;
        opts.definition.segment_policy.targets = rodaq::LimitTargets::duration(60s).value();
        opts.definition.retention_policy.mode = rodaq::RetentionMode::KeepAll;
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
        std::shared_ptr<pipeline::PipelineController>& controller,
        std::shared_ptr<rodaq::task::RunExecutionOptions>* retained_execution = nullptr) {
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
        if (retained_execution) {
            *retained_execution = execution;
        }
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

class OrderedBoundaryTest : public PipelineControllerTest {
protected:
    void TearDown() override {
        std::ofstream(root_ / "boundary-release").put('1');
        std::ofstream(root_ / "write-release").put('1');
        std::ofstream(root_ / "source-release").put('1');
        if (service_) {
            auto snapshot = service_->get_task(task_);
            if (snapshot.ok() && snapshot->desired_state != rodaq::DesiredState::Stopped) {
                auto stop = service_->stop(task_, {"teardown-stop"}, {});
                if (stop.ok()) {
                    (void)terminal(stop.value());
                }
            }
        }
        if (control_) {
            EXPECT_TRUE(control_->wait_idle(std::chrono::steady_clock::now() + 3s).ok());
        }
        if (controller_) {
            (void)controller_->establish_control_fence();
            (void)controller_->close_admission(2);
            auto drained = controller_->drain(soon());
            if (drained.ok() && drained.value()) {
                auto& sealed = *drained.value();
                const auto work = sealed.work_id;
                const auto segment = sealed.segment_id;
                EXPECT_TRUE(catalog_->abort(sealed).ok());
                EXPECT_TRUE(controller_->acknowledge_data(work, segment).ok());
            }
            EXPECT_TRUE(controller_->cleanup(soon()).ok());
        }
        service_.reset();
        controller_.reset();
        if (control_) {
            EXPECT_TRUE(control_->shutdown(std::chrono::steady_clock::now() + 3s).ok());
        }
        control_.reset();
        PipelineControllerTest::TearDown();
    }

    void start(
        std::string mode, bool latch = false, std::chrono::nanoseconds timeout = 2s,
        unsigned record_limit = 4, bool per_record = false, std::string extra_storage = {}) {
        control_ = rodaq::ExecutionLane::create(2, 32).value();
        auto opened = open_test_task_service(control_, controller_, &execution_);
        ASSERT_TRUE(opened.ok());
        service_ = std::move(opened.value());
        execution_->native_timeout = timeout;
        const auto json_path = [&](const char* name) { return (root_ / name).string(); };
        std::string storage =
            "{\"boundary_mode\":\"" + mode + "\",\"event_log\":\"" + json_path("events") + "\"";
        if (latch) {
            storage += ",\"boundary_entered_path\":\"" + json_path("boundary-entered") +
                       "\",\"boundary_release_path\":\"" + json_path("boundary-release") + "\"";
            std::ofstream(root_ / "boundary-release").put('1');
        }
        if (!extra_storage.empty()) {
            storage += "," + extra_storage;
        }
        storage += "}";
        const auto source =
            "{\"streams\":[\"first\",\"second\"],\"mode\":\"scripted\",\"record_limit\":" +
            std::to_string(record_limit) +
            ",\"script_per_record\":" + (per_record ? "true" : "false") +
            ","
            "\"payload_bytes\":4,\"period_us\":1000,\"script_release_path\":\"" +
            json_path("source-release") + "\"}";
        rodaq::TaskConfig config;
        config.pipelines = {make_options(7, 1, storage, source).definition};
        config.pipelines[0].pipeline_id = 0;
        for (auto& stream : config.pipelines[0].streams) {
            stream.stream_id = 0;
        }
        auto created = service_->create_task(config, {"create"});
        ASSERT_TRUE(created.ok()) << created.status().message();
        task_ = created.value();
        pipeline_ = service_->get_active_config(task_).value().pipelines[0].pipeline_id;
        auto running = service_->start(task_, {"start"}, {true, 1});
        ASSERT_TRUE(running.ok());
        ASSERT_EQ(terminal(running.value()).state, rodaq::OperationState::Succeeded);
    }

    rodaq::OperationSnapshot terminal(rodaq::OperationId operation) {
        rodaq::OperationSnapshot result;
        const auto until = std::chrono::steady_clock::now() + 3s;
        do {
            result = service_->get_operation(task_, operation).value();
            if (rodaq::task::is_terminal(result.state)) {
                break;
            }
            std::this_thread::sleep_for(1ms);
        } while (std::chrono::steady_clock::now() < until);
        return result;
    }

    template <typename Predicate>
    bool wait(Predicate predicate) {
        const auto until = std::chrono::steady_clock::now() + 2s;
        while (!predicate() && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(1ms);
        }
        return predicate();
    }

    rodaq::Result<rodaq::OperationId> boundary(
        rodaq::BoundaryAction action, std::string key, rodaq::ControlPrecondition generation = {}) {
        return service_->trigger_boundary(task_, {pipeline_, action, {}, {}}, {key}, generation);
    }

    void emit_four() {
        std::ofstream(root_ / "source-release").put('1');
        ASSERT_TRUE(wait([&] { return controller_->snapshot().value().records.consumed == 4; }));
    }

    std::string events() {
        const auto bytes = read_file_bytes(root_ / "events");
        return {bytes.begin(), bytes.end()};
    }

    std::shared_ptr<rodaq::ExecutionLane> control_;
    std::shared_ptr<pipeline::PipelineController> controller_;
    std::shared_ptr<rodaq::task::RunExecutionOptions> execution_;
    std::unique_ptr<rodaq::TaskService> service_;
    rodaq::TaskId task_;
    rodaq::PipelineId pipeline_{0};
};

TEST_F(OrderedBoundaryTest, TypedReplayAndInvalidCommandsPreserveActualOutput) {
    start("continued");
    auto idle = boundary(rodaq::BoundaryAction::FinishUnit, "idle");
    ASSERT_TRUE(idle.ok());
    EXPECT_EQ(terminal(idle.value()).status_code, StatusCode::InvalidState);
    EXPECT_TRUE(events().empty());
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7.tmp"));
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);

    rodaq::BoundaryRequest request{
        pipeline_, rodaq::BoundaryAction::BeginUnit, "test/1.0", "{\"b\":2, \"a\":1}"};
    auto begin = service_->trigger_boundary(task_, request, {"begin"}, {true, 2});
    ASSERT_TRUE(begin.ok());
    const auto began = terminal(begin.value());
    ASSERT_EQ(began.state, rodaq::OperationState::Succeeded);
    ASSERT_TRUE(began.boundary_target);
    EXPECT_EQ(began.boundary_target->pipeline_id, pipeline_);
    EXPECT_EQ(began.boundary_target->action, rodaq::BoundaryAction::BeginUnit);
    request.metadata_json = "{\"a\":1,\"b\":2}";
    EXPECT_EQ(
        service_->trigger_boundary(task_, request, {"begin"}, {true, 2}).value(), begin.value());
    request.action = rodaq::BoundaryAction::FinishUnit;
    EXPECT_EQ(
        service_->trigger_boundary(task_, request, {"begin"}, {true, 2}).status().code(),
        StatusCode::Conflict);
    EXPECT_EQ(
        boundary(rodaq::BoundaryAction::FinishUnit, "stale", {true, 1}).status().code(),
        StatusCode::Conflict);
    emit_four();
    auto finish = boundary(rodaq::BoundaryAction::FinishUnit, "finish");
    ASSERT_TRUE(finish.ok());
    EXPECT_EQ(terminal(finish.value()).state, rodaq::OperationState::Succeeded);
    const auto path = volume_->data_directory() / "7.tmp/records.fake";
    const auto before = read_file_bytes(path);
    auto invalid = boundary(rodaq::BoundaryAction::DiscardUnit, "invalid-discard");
    ASSERT_TRUE(invalid.ok());
    EXPECT_EQ(terminal(invalid.value()).status_code, StatusCode::InvalidState);
    EXPECT_EQ(read_file_bytes(path), before);
    EXPECT_EQ(
        events(),
        "boundary enter 3\nboundary return 1\nboundary enter 1\n"
        "boundary return 1\nboundary enter 2\nboundary return error 2\n");
    EXPECT_EQ(service_->get_task(task_).value().control_generation, 2U);
    auto stop = service_->stop(task_, {"stop"}, {true, 2});
    ASSERT_TRUE(stop.ok());
    EXPECT_EQ(terminal(stop.value()).state, rodaq::OperationState::Succeeded);
    EXPECT_EQ(
        service_
            ->trigger_boundary(
                task_,
                {pipeline_, rodaq::BoundaryAction::BeginUnit, "test/1.0", "{\"a\":1,\"b\":2}"},
                {"begin"}, {true, 2})
            .value(),
        begin.value());
    EXPECT_EQ(read_fake_records(volume_->data_directory() / "7/records.fake").size(), 4U);
}

TEST_F(OrderedBoundaryTest, SealSuccessWaitsForActualCatalogPublication) {
    start("seal");
    auto begin = boundary(rodaq::BoundaryAction::BeginUnit, "begin");
    ASSERT_TRUE(begin.ok());
    ASSERT_EQ(terminal(begin.value()).state, rodaq::OperationState::Succeeded);
    emit_four();
    auto entered = std::make_shared<std::promise<void>>();
    auto entered_future = entered->get_future();
    auto release = std::make_shared<std::promise<void>>();
    auto released = release->get_future().share();
    const auto commit = execution_->commit_with_ack;
    execution_->commit_with_ack = [commit, entered, released](auto& work, auto ack) {
        entered->set_value();
        released.wait();
        return commit(work, std::move(ack));
    };
    auto finish = boundary(rodaq::BoundaryAction::FinishUnit, "finish");
    ASSERT_TRUE(finish.ok());
    const auto arrived = entered_future.wait_for(2s);
    EXPECT_EQ(arrived, std::future_status::ready);
    EXPECT_EQ(
        service_->get_operation(task_, finish.value()).value().state,
        rodaq::OperationState::InProgress);
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    EXPECT_TRUE(fs::exists(volume_->data_directory() / "7.tmp/records.fake"));
    release->set_value();
    EXPECT_EQ(terminal(finish.value()).state, rodaq::OperationState::Succeeded);
    EXPECT_EQ(catalog_->snapshot().visible, 1U);
    EXPECT_TRUE(fs::exists(volume_->data_directory() / "7/manifest.json"));
    const auto records = read_fake_records(volume_->data_directory() / "7/records.fake");
    ASSERT_EQ(records.size(), 4U);
    for (std::size_t i = 0; i < records.size(); ++i) {
        EXPECT_EQ(
            records[i].payload,
            (std::vector<std::uint8_t>{
                static_cast<std::uint8_t>(i + 1), static_cast<std::uint8_t>(i + 2),
                static_cast<std::uint8_t>(i + 3), static_cast<std::uint8_t>(i + 4)}));
    }
    EXPECT_EQ(controller_->snapshot().value().data_work_id, 0U);
    EXPECT_EQ(controller_->snapshot().value().segment_id, 0U);
    EXPECT_EQ(
        events(), "boundary enter 3\nboundary return 1\nboundary enter 1\nboundary return 2\n");
}

TEST_F(OrderedBoundaryTest, AbortCompletesPhysicalCleanupAndReturnsReservation) {
    start("abort");
    auto begin = boundary(rodaq::BoundaryAction::BeginUnit, "begin");
    ASSERT_TRUE(begin.ok());
    ASSERT_EQ(terminal(begin.value()).state, rodaq::OperationState::Succeeded);
    emit_four();
    auto discard = boundary(rodaq::BoundaryAction::DiscardUnit, "discard");
    ASSERT_TRUE(discard.ok());
    EXPECT_EQ(terminal(discard.value()).state, rodaq::OperationState::Succeeded);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7.tmp"));
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7"));
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
    EXPECT_EQ(controller_->snapshot().value().records.consumed, 4U);
    auto next_begin = boundary(rodaq::BoundaryAction::BeginUnit, "next-begin");
    ASSERT_TRUE(next_begin.ok());
    EXPECT_EQ(terminal(next_begin.value()).state, rodaq::OperationState::Succeeded);
    EXPECT_NE(controller_->snapshot().value().segment_id, 7U);
    auto next_discard = boundary(rodaq::BoundaryAction::DiscardUnit, "next-discard");
    ASSERT_TRUE(next_discard.ok());
    EXPECT_EQ(terminal(next_discard.value()).state, rodaq::OperationState::Succeeded);
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);
}

TEST_F(OrderedBoundaryTest, NativeTimeoutRetainsActualWorkerAndLateReturnCannotWin) {
    start("continued", true, 100ms);
    auto begin = boundary(rodaq::BoundaryAction::BeginUnit, "begin");
    ASSERT_TRUE(begin.ok());
    ASSERT_EQ(terminal(begin.value()).state, rodaq::OperationState::Succeeded);
    emit_four();
    fs::remove(root_ / "boundary-entered");
    fs::remove(root_ / "boundary-release");
    auto finish = boundary(rodaq::BoundaryAction::FinishUnit, "finish");
    ASSERT_TRUE(finish.ok());
    ASSERT_TRUE(wait([&] { return fs::exists(root_ / "boundary-entered"); }));
    const auto timed_out = terminal(finish.value());
    EXPECT_EQ(timed_out.state, rodaq::OperationState::Failed);
    EXPECT_EQ(timed_out.status_code, StatusCode::DeadlineExceeded);
    EXPECT_EQ(events(), "boundary enter 3\nboundary return 1\nboundary enter 1\n");
    EXPECT_GE(control_->snapshot().running, 1U);
    EXPECT_GE(controller_->snapshot().value().quiescence.writer_inflight, 1U);
    EXPECT_GE(capacity_->snapshot().segment_slots, 1U);
    auto stop = service_->stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    const auto stop_timeout = terminal(stop.value());
    EXPECT_EQ(stop_timeout.status_code, StatusCode::DeadlineExceeded);
    std::ofstream(root_ / "boundary-release").put('1');
    EXPECT_TRUE(control_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    EXPECT_EQ(
        service_->get_operation(task_, finish.value()).value().state,
        rodaq::OperationState::Failed);
    EXPECT_EQ(
        service_->get_operation(task_, finish.value()).value().status_code,
        StatusCode::DeadlineExceeded);
    EXPECT_EQ(service_->get_task(task_).value().current_operation->operation_id, stop.value());
    EXPECT_EQ(
        events(), "boundary enter 3\nboundary return 1\nboundary enter 1\nboundary return 1\n");
    auto retry_stop = service_->stop(task_, {"retry-stop"}, {});
    ASSERT_TRUE(retry_stop.ok());
    EXPECT_TRUE(rodaq::task::is_terminal(terminal(retry_stop.value()).state));
}

TEST_F(OrderedBoundaryTest, FullOrdinarySlotsDoNotPreventStopAndOnlyNativeOwnerReturnsLate) {
    start("continued", true);
    auto begin = boundary(rodaq::BoundaryAction::BeginUnit, "begin");
    ASSERT_TRUE(begin.ok());
    ASSERT_EQ(terminal(begin.value()).state, rodaq::OperationState::Succeeded);
    emit_four();
    fs::remove(root_ / "boundary-entered");
    fs::remove(root_ / "boundary-release");
    auto finish = boundary(rodaq::BoundaryAction::FinishUnit, "finish");
    ASSERT_TRUE(finish.ok());
    ASSERT_TRUE(wait([&] { return fs::exists(root_ / "boundary-entered"); }));
    std::vector<rodaq::OperationId> queued;
    for (unsigned i = 0; i < 16; ++i) {
        auto operation = boundary(rodaq::BoundaryAction::BeginUnit, "queued-" + std::to_string(i));
        ASSERT_TRUE(operation.ok()) << i << ": " << operation.status().message();
        queued.push_back(operation.value());
    }
    EXPECT_EQ(controller_->snapshot().value().queue.queued_controls, 16U);
    EXPECT_EQ(
        boundary(rodaq::BoundaryAction::BeginUnit, "overflow").status().code(),
        StatusCode::ResourceExhausted);
    auto stop = service_->stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    EXPECT_TRUE(wait([&] { return controller_->snapshot().value().queue.queued_controls == 0; }));
    EXPECT_EQ(
        service_->get_operation(task_, stop.value()).value().state,
        rodaq::OperationState::InProgress);
    EXPECT_EQ(events(), "boundary enter 3\nboundary return 1\nboundary enter 1\n");
    std::ofstream(root_ / "boundary-release").put('1');
    EXPECT_EQ(terminal(stop.value()).state, rodaq::OperationState::Succeeded);
    for (const auto id : queued) {
        const auto result = terminal(id);
        EXPECT_TRUE(
            result.state == rodaq::OperationState::Superseded ||
            (result.state == rodaq::OperationState::Failed &&
             result.status_code == StatusCode::InvalidState));
    }
    EXPECT_EQ(
        events(), "boundary enter 3\nboundary return 1\nboundary enter 1\nboundary return 1\n");
    EXPECT_EQ(read_fake_records(volume_->data_directory() / "7/records.fake").size(), 4U);
}

TEST_F(OrderedBoundaryTest, ExpiredUndispatchedBoundaryCannotEnterNativeAfterActualReturn) {
    start("continued", true);
    auto begin = boundary(rodaq::BoundaryAction::BeginUnit, "begin");
    ASSERT_TRUE(begin.ok());
    ASSERT_EQ(terminal(begin.value()).state, rodaq::OperationState::Succeeded);
    emit_four();
    fs::remove(root_ / "boundary-entered");
    fs::remove(root_ / "boundary-release");
    auto finish = boundary(rodaq::BoundaryAction::FinishUnit, "finish");
    ASSERT_TRUE(finish.ok());
    ASSERT_TRUE(wait([&] { return fs::exists(root_ / "boundary-entered"); }));
    // The admitted first command already owns its 2s deadline. This later
    // command gets a shorter observer/native dispatch deadline.
    execution_->native_timeout = 50ms;
    auto expired = boundary(rodaq::BoundaryAction::BeginUnit, "expired");
    ASSERT_TRUE(expired.ok());
    const auto canceled = terminal(expired.value());
    EXPECT_EQ(canceled.state, rodaq::OperationState::Failed);
    EXPECT_EQ(canceled.status_code, StatusCode::DeadlineExceeded);
    EXPECT_EQ(canceled.data_impact, rodaq::DataImpact::None);
    EXPECT_EQ(events(), "boundary enter 3\nboundary return 1\nboundary enter 1\n");
    std::ofstream(root_ / "boundary-release").put('1');
    EXPECT_EQ(terminal(finish.value()).state, rodaq::OperationState::Succeeded);
    EXPECT_TRUE(control_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    EXPECT_TRUE(lane_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    EXPECT_EQ(
        events(), "boundary enter 3\nboundary return 1\nboundary enter 1\nboundary return 1\n");
    EXPECT_EQ(
        service_->get_operation(task_, expired.value()).value().state,
        rodaq::OperationState::Failed);
    EXPECT_TRUE(controller_->snapshot().value().gate.open);
    execution_->native_timeout = 2s;
}

TEST_F(OrderedBoundaryTest, UnsupportedTargetMetadataAndRejectedBeginHaveNoPublishedEffects) {
    start("reject_begin");
    EXPECT_EQ(
        service_
            ->trigger_boundary(task_, {0, rodaq::BoundaryAction::BeginUnit, {}, {}}, {"zero"}, {})
            .status()
            .code(),
        StatusCode::InvalidArgument);
    EXPECT_EQ(
        service_
            ->trigger_boundary(
                task_, {pipeline_ + 1, rodaq::BoundaryAction::BeginUnit, {}, {}}, {"foreign"}, {})
            .status()
            .code(),
        StatusCode::NotFound);
    EXPECT_EQ(
        service_
            ->trigger_boundary(
                task_, {pipeline_, rodaq::BoundaryAction::BeginUnit, "test/1", "{"}, {"bad-json"},
                {})
            .status()
            .code(),
        StatusCode::InvalidArgument);
    EXPECT_TRUE(events().empty());
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);
    auto rejected = boundary(rodaq::BoundaryAction::BeginUnit, "rejected");
    ASSERT_TRUE(rejected.ok());
    EXPECT_EQ(terminal(rejected.value()).status_code, StatusCode::InvalidState);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7.tmp"));
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    EXPECT_TRUE(controller_->snapshot().value().gate.open);
    EXPECT_EQ(controller_->snapshot().value().failure, StatusCode::Ok);
}

TEST_F(OrderedBoundaryTest, IdleAndDiscardedInputsSettleWithoutInventingOutputOrEmptyData) {
    start("unit_policy", false, 2s, 10, true);
    const auto emit_to = [&](unsigned count) {
        std::ofstream(root_ / "source-release").put('1');
        for (unsigned i = 1; i <= count; ++i) {
            std::ofstream(root_ / ("source-release." + std::to_string(i))).put('1');
        }
        EXPECT_TRUE(
            wait([&] { return controller_->snapshot().value().records.consumed == count; }));
    };
    emit_to(2);  // Idle, before BEGIN.
    auto begin = boundary(rodaq::BoundaryAction::BeginUnit, "begin");
    ASSERT_TRUE(begin.ok());
    ASSERT_EQ(terminal(begin.value()).state, rodaq::OperationState::Succeeded);
    emit_to(4);
    auto discard = boundary(rodaq::BoundaryAction::DiscardUnit, "discard");
    ASSERT_TRUE(discard.ok());
    ASSERT_EQ(terminal(discard.value()).state, rodaq::OperationState::Succeeded);
    emit_to(6);  // Idle after DISCARD.
    auto again = boundary(rodaq::BoundaryAction::BeginUnit, "again");
    ASSERT_TRUE(again.ok());
    ASSERT_EQ(terminal(again.value()).state, rodaq::OperationState::Succeeded);
    auto finish = boundary(rodaq::BoundaryAction::FinishUnit, "empty-finish");
    ASSERT_TRUE(finish.ok());
    ASSERT_EQ(terminal(finish.value()).state, rodaq::OperationState::Succeeded);
    emit_to(10);  // Idle after FINISH.
    auto stop = service_->stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    EXPECT_EQ(terminal(stop.value()).state, rodaq::OperationState::Succeeded);
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7.tmp"));
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7"));
    const auto final = controller_->snapshot().value();
    EXPECT_EQ(final.records.consumed, 10U);
    ASSERT_TRUE(final.ended_output.known_summary());
    EXPECT_EQ(final.ended_output.known_summary()->output_units, 0U);
    EXPECT_EQ(final.ended_output.known_summary()->policy_unused, 10U);
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
}

TEST_F(OrderedBoundaryTest, StorageExplicitlyRejectsOldUnitSamplesAndPreservesCompletedPrefix) {
    start("unit_policy", false, 2s, 10, true);
    const auto emit_to = [&](unsigned count) {
        std::ofstream(root_ / "source-release").put('1');
        for (unsigned i = 1; i <= count; ++i) {
            std::ofstream(root_ / ("source-release." + std::to_string(i))).put('1');
        }
        EXPECT_TRUE(
            wait([&] { return controller_->snapshot().value().records.consumed == count; }));
    };
    emit_to(2);
    auto begin = boundary(rodaq::BoundaryAction::BeginUnit, "begin");
    ASSERT_TRUE(begin.ok());
    ASSERT_EQ(terminal(begin.value()).state, rodaq::OperationState::Succeeded);
    emit_to(4);
    auto finish = boundary(rodaq::BoundaryAction::FinishUnit, "finish");
    ASSERT_TRUE(finish.ok());
    ASSERT_EQ(terminal(finish.value()).state, rodaq::OperationState::Succeeded);
    emit_to(6);
    // This test Storage profile defines sample tag as its explicit domain
    // ordering fact. Core transports the metadata and records without parsing it.
    auto reset = service_->trigger_boundary(
        task_,
        {pipeline_, rodaq::BoundaryAction::BeginUnit, "fake-unit/1.0", "{\"minimum_sample\":9}"},
        {"reset-unit"}, {});
    ASSERT_TRUE(reset.ok());
    ASSERT_EQ(terminal(reset.value()).state, rodaq::OperationState::Succeeded);
    emit_to(10);  // Tags 7/8 are explicitly rejected by Storage; 9/10 are current.
    auto finish2 = boundary(rodaq::BoundaryAction::FinishUnit, "finish2");
    ASSERT_TRUE(finish2.ok());
    ASSERT_EQ(terminal(finish2.value()).state, rodaq::OperationState::Succeeded);
    auto stop = service_->stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    EXPECT_EQ(terminal(stop.value()).state, rodaq::OperationState::Succeeded);
    const auto records = read_fake_records(volume_->data_directory() / "7/records.fake");
    ASSERT_EQ(records.size(), 4U);
    constexpr std::uint8_t expected[]{3, 4, 9, 10};
    for (std::size_t i = 0; i < records.size(); ++i) {
        EXPECT_EQ(
            records[i].payload, (std::vector<std::uint8_t>{
                                    expected[i], static_cast<std::uint8_t>(expected[i] + 1),
                                    static_cast<std::uint8_t>(expected[i] + 2),
                                    static_cast<std::uint8_t>(expected[i] + 3)}));
    }
    const auto final = controller_->snapshot().value();
    ASSERT_TRUE(final.ended_output.known_summary());
    EXPECT_EQ(final.records.consumed, 10U);
    EXPECT_EQ(final.ended_output.known_summary()->output_units, 4U);
    EXPECT_EQ(final.ended_output.known_summary()->policy_unused, 6U);
}

TEST_F(OrderedBoundaryTest, PendingOriginalTailPrecedesBoundaryAndDoesNotDeadlockRequiredRotation) {
    const auto extra =
        "\"mode\":\"legal_partial_once\",\"prefix\":1,\"trace_native\":true,"
        "\"write_entered_path\":\"" +
        (root_ / "write-entered").string() + "\",\"write_release_path\":\"" +
        (root_ / "write-release").string() + "\"";
    start("continued", false, 2s, 4, true, extra);
    std::ofstream(root_ / "source-release").put('1');
    std::ofstream(root_ / "source-release.1").put('1');
    ASSERT_TRUE(wait([&] { return fs::exists(root_ / "write-entered"); }));
    for (unsigned i = 2; i <= 4; ++i) {
        std::ofstream(root_ / ("source-release." + std::to_string(i))).put('1');
    }
    ASSERT_TRUE(wait([&] { return controller_->snapshot().value().gate.accepted_records == 4; }));
    auto begin = boundary(rodaq::BoundaryAction::BeginUnit, "after-tail");
    ASSERT_TRUE(begin.ok());
    std::ofstream(root_ / "write-release").put('1');
    ASSERT_TRUE(wait([&] { return controller_->input_cut_required(); }));
    const auto pending = controller_->snapshot().value();
    EXPECT_EQ(pending.records.consumed, 2U);
    EXPECT_EQ(pending.gate.accepted_records, 4U);
    EXPECT_EQ(pending.queue.queued_controls, 1U);
    EXPECT_EQ(events().find("boundary enter"), std::string::npos);
    ASSERT_TRUE(
        rodaq::TaskServiceContractAccess::schedule_rotation(*service_, mono_clock.load()).ok());
    EXPECT_EQ(terminal(begin.value()).state, rodaq::OperationState::Succeeded);
    const auto log = events();
    const auto first = log.find("consume enter 1\n");
    const auto partial = log.find("consume enter 2 3 4\n");
    const auto tail = log.find("consume enter 3 4\n");
    const auto boundary_enter = log.find("boundary enter 3\n");
    ASSERT_NE(first, std::string::npos);
    ASSERT_NE(partial, std::string::npos);
    ASSERT_NE(tail, std::string::npos);
    ASSERT_NE(boundary_enter, std::string::npos);
    EXPECT_LT(first, partial);
    EXPECT_LT(partial, tail);
    EXPECT_LT(tail, boundary_enter);
    EXPECT_LT(log.find("consume return 2\n", tail), boundary_enter);
    EXPECT_TRUE(control_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    // The fake independently compares the retained payload backing addresses
    // before reading the tail in the successor. Real reader checks all bytes.
    auto finish = boundary(rodaq::BoundaryAction::FinishUnit, "finish");
    ASSERT_TRUE(finish.ok());
    EXPECT_EQ(terminal(finish.value()).state, rodaq::OperationState::Succeeded);
    auto stop = service_->stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    EXPECT_EQ(terminal(stop.value()).state, rodaq::OperationState::Succeeded);
    const auto old = read_fake_records(volume_->data_directory() / "7/records.fake");
    const auto next = read_fake_records(volume_->data_directory() / "8/records.fake");
    ASSERT_EQ(old.size(), 2U);
    ASSERT_EQ(next.size(), 2U);
    std::vector<FakeRecordView> all = old;
    all.insert(all.end(), next.begin(), next.end());
    for (std::size_t i = 0; i < all.size(); ++i) {
        EXPECT_EQ(
            all[i].payload,
            (std::vector<std::uint8_t>{
                static_cast<std::uint8_t>(i + 1), static_cast<std::uint8_t>(i + 2),
                static_cast<std::uint8_t>(i + 3), static_cast<std::uint8_t>(i + 4)}));
    }
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
}

TEST_F(OrderedBoundaryTest, GateCommitOrderDefinesMultistreamBarrierWithoutBatchCrossing) {
    const auto extra = "\"trace_native\":true,\"write_entered_path\":\"" +
                       (root_ / "write-entered").string() + "\",\"write_release_path\":\"" +
                       (root_ / "write-release").string() + "\"";
    start("continued", false, 2s, 4, true, extra);
    std::ofstream(root_ / "source-release").put('1');
    std::ofstream(root_ / "source-release.1").put('1');
    ASSERT_TRUE(wait([&] { return fs::exists(root_ / "write-entered"); }));
    auto begin = boundary(rodaq::BoundaryAction::BeginUnit, "barrier");
    ASSERT_TRUE(begin.ok());
    // The control has committed while native consume #1 is blocked. Only now
    // release subsequent external inputs, across both streams.
    for (unsigned i = 2; i <= 4; ++i) {
        std::ofstream(root_ / ("source-release." + std::to_string(i))).put('1');
    }
    ASSERT_TRUE(wait([&] { return controller_->snapshot().value().gate.accepted_records == 4; }));
    std::ofstream(root_ / "write-release").put('1');
    EXPECT_EQ(terminal(begin.value()).state, rodaq::OperationState::Succeeded);
    ASSERT_TRUE(wait([&] { return controller_->snapshot().value().records.consumed == 4; }));
    const auto log = events();
    const auto before = log.find("consume return 1\n");
    const auto command = log.find("boundary enter 3\n");
    const auto after = log.find("consume enter 2 3 4\n");
    ASSERT_NE(before, std::string::npos);
    ASSERT_NE(command, std::string::npos);
    ASSERT_NE(after, std::string::npos);
    EXPECT_LT(before, command);
    EXPECT_LT(log.find("boundary return 1\n", command), after);
    EXPECT_EQ(log.find("consume enter 1 2"), std::string::npos);
}

TEST_F(OrderedBoundaryTest, PauseCancelsQueuedBoundaryAndWaitsForActualNativeReturn) {
    start("continued", true);
    auto begin = boundary(rodaq::BoundaryAction::BeginUnit, "begin");
    ASSERT_TRUE(begin.ok());
    ASSERT_EQ(terminal(begin.value()).state, rodaq::OperationState::Succeeded);
    emit_four();
    fs::remove(root_ / "boundary-entered");
    fs::remove(root_ / "boundary-release");
    auto finish = boundary(rodaq::BoundaryAction::FinishUnit, "finish");
    ASSERT_TRUE(finish.ok());
    ASSERT_TRUE(wait([&] { return fs::exists(root_ / "boundary-entered"); }));
    auto queued = boundary(rodaq::BoundaryAction::BeginUnit, "queued");
    ASSERT_TRUE(queued.ok());
    auto pause = service_->pause(task_, {"pause"}, {true, 2});
    ASSERT_TRUE(pause.ok());
    EXPECT_EQ(
        service_->get_operation(task_, pause.value()).value().state,
        rodaq::OperationState::InProgress);
    EXPECT_EQ(terminal(queued.value()).state, rodaq::OperationState::Superseded);
    EXPECT_TRUE(fs::exists(volume_->data_directory() / "7.tmp/records.fake"));
    EXPECT_GE(capacity_->snapshot().segment_slots, 1U);
    std::ofstream(root_ / "boundary-release").put('1');
    EXPECT_EQ(terminal(pause.value()).state, rodaq::OperationState::Succeeded);
    EXPECT_EQ(service_->get_task(task_).value().desired_state, rodaq::DesiredState::Paused);
    EXPECT_EQ(service_->get_task(task_).value().control_generation, 3U);
    EXPECT_EQ(
        events(), "boundary enter 3\nboundary return 1\nboundary enter 1\nboundary return 1\n");
    EXPECT_EQ(read_fake_records(volume_->data_directory() / "7/records.fake").size(), 4U);
}

TEST_F(
    OrderedBoundaryTest,
    ShutdownFencesBoundaryWithoutInventingStopOperationOrReleasingNativeOwner) {
    start("continued", true);
    auto begin = boundary(rodaq::BoundaryAction::BeginUnit, "begin");
    ASSERT_TRUE(begin.ok());
    ASSERT_EQ(terminal(begin.value()).state, rodaq::OperationState::Succeeded);
    emit_four();
    fs::remove(root_ / "boundary-entered");
    fs::remove(root_ / "boundary-release");
    auto finish = boundary(rodaq::BoundaryAction::FinishUnit, "finish");
    ASSERT_TRUE(finish.ok());
    ASSERT_TRUE(wait([&] { return fs::exists(root_ / "boundary-entered"); }));
    const auto history_before = service_->list_operations(task_, {}).value().items.size();
    ASSERT_TRUE(rodaq::TaskServiceContractAccess::close_admission(*service_).ok());
    ASSERT_TRUE(rodaq::TaskServiceContractAccess::drain_shutdown(*service_).ok());
    EXPECT_FALSE(rodaq::TaskServiceContractAccess::shutdown_settled(*service_));
    EXPECT_EQ(service_->list_operations(task_, {}).value().items.size(), history_before);
    EXPECT_GE(control_->snapshot().running, 1U);
    EXPECT_GE(controller_->snapshot().value().quiescence.writer_inflight, 1U);
    EXPECT_GE(capacity_->snapshot().segment_slots, 1U);
    std::ofstream(root_ / "boundary-release").put('1');
    EXPECT_TRUE(control_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    ASSERT_TRUE(rodaq::TaskServiceContractAccess::drain_shutdown(*service_).ok());
    EXPECT_TRUE(control_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    EXPECT_TRUE(rodaq::TaskServiceContractAccess::shutdown_settled(*service_));
    EXPECT_EQ(service_->list_operations(task_, {}).value().items.size(), history_before);
    EXPECT_TRUE(controller_->snapshot().value().quiescence.settled);
    EXPECT_EQ(
        events(), "boundary enter 3\nboundary return 1\nboundary enter 1\nboundary return 1\n");
    EXPECT_EQ(read_fake_records(volume_->data_directory() / "7/records.fake").size(), 4U);
}

TEST_F(OrderedBoundaryTest, PublicationFailureIsNotReportedAsSuccessfulSeal) {
    start("seal");
    auto begin = boundary(rodaq::BoundaryAction::BeginUnit, "begin");
    ASSERT_TRUE(begin.ok());
    ASSERT_EQ(terminal(begin.value()).state, rodaq::OperationState::Succeeded);
    emit_four();
    execution_->commit_with_ack = [](auto&, auto) -> rodaq::Result<void> {
        return rodaq::Status(StatusCode::Unavailable, "Injected pre-publication refusal");
    };
    auto finish = boundary(rodaq::BoundaryAction::FinishUnit, "finish");
    ASSERT_TRUE(finish.ok());
    const auto result = terminal(finish.value());
    EXPECT_EQ(result.state, rodaq::OperationState::Failed);
    EXPECT_EQ(result.status_code, StatusCode::Unavailable);
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7"));
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7.tmp"));
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
    EXPECT_EQ(
        events(), "boundary enter 3\nboundary return 1\nboundary enter 1\nboundary return 2\n");
}

TEST_F(OrderedBoundaryTest, BoundaryPostRenameFailureImpactSurvivesStop) {
    std::atomic<unsigned> injected{0};
    data::CatalogOptions opts;
    opts.volume = volume_;
    opts.capacity = capacity_;
    opts.max_data = 32;
    opts.durability = rodaq::DurabilityProfile::PowerLossHardened;
    opts.commit_faults = [&](rodaq::persistence::FileStep step) {
        if (step == rodaq::persistence::FileStep::SyncDirectory &&
            fs::exists(volume_->data_directory() / "7")) {
            ++injected;
            return EIO;
        }
        return 0;
    };
    auto made = data::DataCatalog::create(opts);
    ASSERT_TRUE(made.ok());
    catalog_ = std::move(made.value());
    ASSERT_TRUE(catalog_->startup_scan().ok());
    start("seal");
    execution_->commit_with_ack = [this](auto& work, auto ack) {
        bool settled = false;
        auto result = catalog_->commit(std::move(*work), &settled);
        work.reset();
        if (settled) {
            ack();
        }
        return result;
    };
    auto begin = boundary(rodaq::BoundaryAction::BeginUnit, "begin");
    ASSERT_TRUE(begin.ok());
    ASSERT_EQ(terminal(begin.value()).state, rodaq::OperationState::Succeeded);
    emit_four();
    auto finish = boundary(rodaq::BoundaryAction::FinishUnit, "finish");
    ASSERT_TRUE(finish.ok());
    const auto failed = terminal(finish.value());
    ASSERT_EQ(failed.state, rodaq::OperationState::Failed);
    ASSERT_EQ(failed.data_impact, rodaq::DataImpact::PersistenceUnknown);
    ASSERT_GT(injected.load(), 0U);
    const auto final = volume_->data_directory() / "7";
    ASSERT_TRUE(fs::exists(final / "manifest.json"));
    ASSERT_FALSE(fs::exists(volume_->data_directory() / "7.tmp"));
    ASSERT_EQ(catalog_->snapshot().visible, 0U);
    const auto before = read_file_bytes(final / "records.fake");
    ASSERT_EQ(read_fake_records(final / "records.fake").size(), 4U);
    auto stop = service_->stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok()) << stop.status().message();
    const auto stopped = terminal(stop.value());
    ASSERT_TRUE(rodaq::task::is_terminal(stopped.state));
    EXPECT_EQ(stopped.data_impact, rodaq::DataImpact::PersistenceUnknown);
    EXPECT_EQ(service_->get_task(task_).value().data_impact, rodaq::DataImpact::PersistenceUnknown);
    EXPECT_EQ(read_file_bytes(final / "records.fake"), before);
    EXPECT_EQ(capacity_->snapshot().data_slots, 1U);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
}

TEST_F(OrderedBoundaryTest, UnsupportedCapabilityIsRejectedBeforeOperationOrStaging) {
    start("");
    const auto history = service_->list_operations(task_, {}).value().items.size();
    EXPECT_EQ(
        boundary(rodaq::BoundaryAction::BeginUnit, "unsupported").status().code(),
        StatusCode::NotFound);
    EXPECT_EQ(service_->list_operations(task_, {}).value().items.size(), history);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7.tmp"));
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);
    EXPECT_TRUE(events().empty());
    rodaq::BoundaryRequest oversize{
        pipeline_, rodaq::BoundaryAction::BeginUnit, "fake-unit/1.0", std::string(65537, ' ')};
    EXPECT_EQ(
        service_->trigger_boundary(task_, oversize, {"oversize"}, {}).status().code(),
        StatusCode::ResourceExhausted);
}

TEST_F(OrderedBoundaryTest, EmptySealEffectCannotSucceedAndDoesNotIssueSecondNativeAbort) {
    start("seal", false, 2s, 4, false, "\"trace_native\":true");
    auto begin = boundary(rodaq::BoundaryAction::BeginUnit, "begin");
    ASSERT_TRUE(begin.ok());
    ASSERT_EQ(terminal(begin.value()).state, rodaq::OperationState::Succeeded);
    auto finish = boundary(rodaq::BoundaryAction::FinishUnit, "invalid-empty-seal");
    ASSERT_TRUE(finish.ok());
    const auto result = terminal(finish.value());
    EXPECT_EQ(result.state, rodaq::OperationState::Failed);
    EXPECT_NE(result.status_code, StatusCode::Ok);
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    auto stop = service_->stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    EXPECT_TRUE(rodaq::task::is_terminal(terminal(stop.value()).state));
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7.tmp"));
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
    const auto log = events();
    const auto seal = log.find("seal enter 2\n");
    ASSERT_NE(seal, std::string::npos);
    EXPECT_EQ(log.find("seal enter", seal + 1), std::string::npos);
    EXPECT_EQ(log.find("abort enter"), std::string::npos);
}

TEST_F(OrderedBoundaryTest, FailedActualAbortRetainsStagingAndReservationUntilSafeRetry) {
    start("abort", false, 2s, 4, false, "\"mode\":\"fail_abort_once\",\"trace_native\":true");
    auto begin = boundary(rodaq::BoundaryAction::BeginUnit, "begin");
    ASSERT_TRUE(begin.ok());
    ASSERT_EQ(terminal(begin.value()).state, rodaq::OperationState::Succeeded);
    emit_four();
    auto discard = boundary(rodaq::BoundaryAction::DiscardUnit, "discard");
    ASSERT_TRUE(discard.ok());
    EXPECT_EQ(terminal(discard.value()).state, rodaq::OperationState::Failed);
    EXPECT_TRUE(fs::exists(volume_->data_directory() / "7.tmp/records.fake"));
    EXPECT_GE(capacity_->snapshot().segment_slots, 1U);
    EXPECT_GE(capacity_->snapshot().commit_slots, 1U);
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    auto stop = service_->stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    EXPECT_TRUE(rodaq::task::is_terminal(terminal(stop.value()).state));
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7.tmp"));
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
    const auto log = events();
    const auto failed = log.find("abort enter\n");
    ASSERT_NE(failed, std::string::npos);
    const auto retry = log.find("abort enter\n", failed + 1);
    ASSERT_NE(retry, std::string::npos);
    EXPECT_EQ(log.find("abort enter\n", retry + 1), std::string::npos);
    EXPECT_LT(retry, log.find("abort return 0\n"));
}

TEST_F(OrderedBoundaryTest, BoundaryRetirementOverflowSettlesClosedOwnerWithoutWriterSelfWait) {
    start("seal", false, 2s, 8, true, "\"mode\":\"output_overflow\",\"trace_native\":true");
    const auto emit_to = [&](unsigned count) {
        std::ofstream(root_ / "source-release").put('1');
        for (unsigned i = 1; i <= count; ++i) {
            std::ofstream(root_ / ("source-release." + std::to_string(i))).put('1');
        }
        EXPECT_TRUE(
            wait([&] { return controller_->snapshot().value().records.consumed == count; }));
    };
    auto first = boundary(rodaq::BoundaryAction::BeginUnit, "first");
    ASSERT_TRUE(first.ok());
    ASSERT_EQ(terminal(first.value()).state, rodaq::OperationState::Succeeded);
    emit_to(4);
    auto seal_first = boundary(rodaq::BoundaryAction::FinishUnit, "seal-first");
    ASSERT_TRUE(seal_first.ok());
    ASSERT_EQ(terminal(seal_first.value()).state, rodaq::OperationState::Succeeded);
    const auto before = read_file_bytes(volume_->data_directory() / "7/records.fake");
    auto second = boundary(rodaq::BoundaryAction::BeginUnit, "second");
    ASSERT_TRUE(second.ok());
    ASSERT_EQ(terminal(second.value()).state, rodaq::OperationState::Succeeded);
    const auto second_id = controller_->snapshot().value().segment_id;
    emit_to(8);
    auto overflow = boundary(rodaq::BoundaryAction::FinishUnit, "overflow");
    ASSERT_TRUE(overflow.ok());
    const auto rejected = terminal(overflow.value());
    EXPECT_EQ(rejected.state, rodaq::OperationState::Failed);
    EXPECT_EQ(rejected.status_code, StatusCode::ResourceExhausted);
    EXPECT_EQ(catalog_->snapshot().visible, 1U);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / (std::to_string(second_id) + ".tmp")));
    EXPECT_FALSE(fs::exists(volume_->data_directory() / std::to_string(second_id)));
    EXPECT_EQ(read_file_bytes(volume_->data_directory() / "7/records.fake"), before);
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
    const auto facts = controller_->snapshot().value();
    EXPECT_EQ(facts.records.consumed, 8U);
    EXPECT_TRUE(facts.ended_output.state() == rodaq::EndedOutputState::Unknown);
    EXPECT_FALSE(facts.ended_output.known_summary());
    EXPECT_EQ(events().find("abort enter"), std::string::npos);
}

enum class BoundaryCommitFault { None, BeforePublication, AfterRename };

struct BoundaryImpactCase {
    BoundaryCommitFault fault;
    bool pause;
    bool concurrent;
    bool late;
};

class BoundaryCommitImpactTest : public OrderedBoundaryTest,
                                 public testing::WithParamInterface<BoundaryImpactCase> {
protected:
    void TearDown() override {
        release_commit();
        if (control_) {
            EXPECT_TRUE(control_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
        }
        const auto* evidence = std::getenv("RODAQ_D2_CLOSURE_EVIDENCE");
        if (evidence && *evidence && controller_) {
            const auto* info = testing::UnitTest::GetInstance()->current_test_info();
            const auto destination = fs::path(evidence) / info->name();
            fs::create_directories(destination);
            if (fs::exists(root_ / "events")) {
                fs::copy_file(
                    root_ / "events", destination / "native-events.log",
                    fs::copy_options::overwrite_existing);
            }
            if (!observed_manifest_.empty()) {
                std::ofstream manifest(destination / "observed-manifest.json", std::ios::binary);
                manifest.write(
                    reinterpret_cast<const char*>(observed_manifest_.data()),
                    static_cast<std::streamsize>(observed_manifest_.size()));
                std::ofstream file(destination / "observed-records.fake", std::ios::binary);
                file.write(
                    reinterpret_cast<const char*>(observed_file_.data()),
                    static_cast<std::streamsize>(observed_file_.size()));
            }
            const auto final = volume_->data_directory() / "7";
            if (fs::exists(final)) {
                fs::copy(
                    final, destination / "final",
                    fs::copy_options::recursive | fs::copy_options::overwrite_existing);
            }
            const auto charge = capacity_->snapshot();
            std::ofstream facts(destination / "settled-facts.txt");
            facts << "actual_bytes=" << charge.actual_bytes << "\n"
                  << "data_slots=" << charge.data_slots << "\n"
                  << "commit_slots=" << charge.commit_slots << "\n"
                  << "visible=" << catalog_->snapshot().visible << "\n";
        }
        OrderedBoundaryTest::TearDown();
    }

    void release_commit() {
        if (!released_.exchange(true)) {
            release_.set_value();
        }
    }

    void prepare_commit() {
        const auto scenario = GetParam();
        data::CatalogOptions options;
        options.volume = volume_;
        options.capacity = capacity_;
        options.max_data = 32;
        options.durability = rodaq::DurabilityProfile::PowerLossHardened;
        options.commit_faults = [this, scenario](rodaq::persistence::FileStep step) {
            const auto directory = volume_->data_directory();
            const bool before_publication =
                scenario.fault == BoundaryCommitFault::BeforePublication &&
                step == rodaq::persistence::FileStep::Publish &&
                fs::exists(directory / "7.tmp/manifest.json");
            const bool after_rename = scenario.fault == BoundaryCommitFault::AfterRename &&
                                      step == rodaq::persistence::FileStep::SyncDirectory &&
                                      fs::exists(directory / "7");
            if (!before_publication && !after_rename) {
                return 0;
            }
            const auto actual = directory / (after_rename ? "7" : "7.tmp");
            observed_manifest_ = read_file_bytes(actual / "manifest.json");
            observed_file_ = read_file_bytes(actual / "records.fake");
            observed_records_ = read_fake_records(actual / "records.fake");
            if (fault_calls_.fetch_add(1) == 0 && scenario.concurrent) {
                entered_.set_value();
                released_future_.wait();
            }
            return EIO;
        };
        auto made = data::DataCatalog::create(std::move(options));
        ASSERT_TRUE(made.ok());
        catalog_ = std::move(made.value());
        ASSERT_TRUE(catalog_->startup_scan().ok());
        start("seal", false, scenario.late ? 200ms : 2s, 4, false, "\"trace_native\":true");
        execution_->commit_with_ack = [this](auto& work, auto ack) {
            bool settled = false;
            auto result = catalog_->commit(std::move(*work), &settled);
            work.reset();
            if (settled) {
                ack();
            }
            return result;
        };
    }

    std::vector<std::uint8_t> observed_manifest_;
    std::vector<std::uint8_t> observed_file_;
    std::vector<FakeRecordView> observed_records_;
    std::atomic<unsigned> fault_calls_{0};
    std::promise<void> entered_;
    std::promise<void> release_;
    std::shared_future<void> released_future_{release_.get_future().share()};
    std::atomic<bool> released_{false};
};

TEST_P(BoundaryCommitImpactTest, ActualCommitImpactSurvivesOperationReplacementAndLifecycle) {
    const auto scenario = GetParam();
    prepare_commit();
    ASSERT_NE(service_, nullptr);
    const auto expected = scenario.fault == BoundaryCommitFault::None
                              ? rodaq::DataImpact::None
                              : rodaq::DataImpact::PersistenceUnknown;
    auto begin = boundary(rodaq::BoundaryAction::BeginUnit, "begin");
    ASSERT_TRUE(begin.ok());
    ASSERT_EQ(terminal(begin.value()).state, rodaq::OperationState::Succeeded);
    EXPECT_EQ(service_->get_task(task_).value().data_impact, rodaq::DataImpact::None);
    emit_four();
    auto entered = entered_.get_future();
    auto finish = boundary(rodaq::BoundaryAction::FinishUnit, "finish");
    ASSERT_TRUE(finish.ok());
    if (scenario.concurrent) {
        ASSERT_EQ(entered.wait_for(2s), std::future_status::ready);
        EXPECT_EQ(fault_calls_.load(), 1U);
        EXPECT_EQ(capacity_->snapshot().commit_slots, 1U);
        EXPECT_EQ(catalog_->snapshot().visible, 0U);
        EXPECT_GE(controller_->snapshot().value().quiescence.writer_inflight, 1U);
    } else {
        const auto finished = terminal(finish.value());
        EXPECT_EQ(
            finished.state, scenario.fault == BoundaryCommitFault::None
                                ? rodaq::OperationState::Succeeded
                                : rodaq::OperationState::Failed);
        EXPECT_EQ(finished.data_impact, expected);
        EXPECT_EQ(service_->get_task(task_).value().data_impact, expected);
        EXPECT_EQ(service_->get_runtime_snapshot(task_).value().data_impact, expected);
        if (scenario.fault == BoundaryCommitFault::None) {
            // Replace the successful Boundary with an actual no-effect failure.
            auto idle = boundary(rodaq::BoundaryAction::DiscardUnit, "idle-discard");
            ASSERT_TRUE(idle.ok());
            const auto invalid = terminal(idle.value());
            EXPECT_EQ(invalid.status_code, StatusCode::InvalidState);
            EXPECT_EQ(invalid.data_impact, rodaq::DataImpact::None);
            EXPECT_EQ(service_->get_task(task_).value().data_impact, rodaq::DataImpact::None);
        }
    }
    const auto final = volume_->data_directory() / "7";
    const auto staging = volume_->data_directory() / "7.tmp";
    std::vector<std::uint8_t> manifest_before;
    std::vector<std::uint8_t> file_before;
    if (fs::exists(final)) {
        manifest_before = read_file_bytes(final / "manifest.json");
        file_before = read_file_bytes(final / "records.fake");
        const auto records = read_fake_records(final / "records.fake");
        ASSERT_EQ(records.size(), 4U);
        for (std::size_t i = 0; i < records.size(); ++i) {
            EXPECT_EQ(
                records[i].payload,
                (std::vector<std::uint8_t>{
                    static_cast<std::uint8_t>(i + 1), static_cast<std::uint8_t>(i + 2),
                    static_cast<std::uint8_t>(i + 3), static_cast<std::uint8_t>(i + 4)}));
        }
    }
    // The Boundary retains its accepted deadline; lifecycle has its own wait.
    // No native/commit owner is released by the Boundary observer expiring.
    execution_->native_timeout = 2s;
    auto closing = scenario.pause ? service_->pause(task_, {"pause"}, {true, 2})
                                  : service_->stop(task_, {"stop"}, {true, 2});
    ASSERT_TRUE(closing.ok());
    std::optional<rodaq::OperationSnapshot> superseded;
    if (scenario.concurrent) {
        superseded = service_->get_operation(task_, finish.value()).value();
        EXPECT_EQ(superseded->state, rodaq::OperationState::Superseded);
        EXPECT_EQ(service_->get_task(task_).value().control_generation, 3U);
        if (scenario.late) {
            // Wait for the original Boundary deadline to actually settle its
            // uncertainty while the real filesystem Commit is still blocked.
            EXPECT_TRUE(
                wait([&] { return service_->get_task(task_).value().data_impact == expected; }));
            EXPECT_EQ(capacity_->snapshot().commit_slots, 1U);
            EXPECT_EQ(catalog_->snapshot().visible, 0U);
            EXPECT_GE(control_->snapshot().running, 1U);
            EXPECT_EQ(
                service_->get_operation(task_, closing.value()).value().state,
                rodaq::OperationState::InProgress);
        }
        release_commit();
    }
    const auto closed = terminal(closing.value());
    EXPECT_EQ(
        closed.state, scenario.fault == BoundaryCommitFault::None ? rodaq::OperationState::Succeeded
                                                                  : rodaq::OperationState::Failed);
    EXPECT_EQ(closed.data_impact, expected);
    EXPECT_TRUE(control_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    const auto snapshot = service_->get_task(task_).value();
    EXPECT_EQ(snapshot.data_impact, expected);
    EXPECT_EQ(service_->get_runtime_snapshot(task_).value().data_impact, expected);
    EXPECT_EQ(snapshot.control_generation, 3U);
    ASSERT_TRUE(snapshot.current_operation);
    EXPECT_EQ(snapshot.current_operation->operation_id, closing.value());
    EXPECT_EQ(
        snapshot.desired_state,
        scenario.pause ? rodaq::DesiredState::Paused : rodaq::DesiredState::Stopped);
    if (superseded) {
        const auto unchanged = service_->get_operation(task_, finish.value()).value();
        EXPECT_EQ(unchanged.state, superseded->state);
        EXPECT_EQ(unchanged.terminal_at, superseded->terminal_at);
        EXPECT_EQ(unchanged.status_code, superseded->status_code);
        EXPECT_EQ(unchanged.data_impact, superseded->data_impact);
        EXPECT_EQ(unchanged.control_generation, 2U);
    }
    EXPECT_EQ(fault_calls_.load(), scenario.fault == BoundaryCommitFault::None ? 0U : 1U);
    if (scenario.fault != BoundaryCommitFault::None) {
        EXPECT_FALSE(observed_manifest_.empty());
        ASSERT_EQ(observed_records_.size(), 4U);
        for (std::size_t i = 0; i < observed_records_.size(); ++i) {
            EXPECT_EQ(
                observed_records_[i].payload,
                (std::vector<std::uint8_t>{
                    static_cast<std::uint8_t>(i + 1), static_cast<std::uint8_t>(i + 2),
                    static_cast<std::uint8_t>(i + 3), static_cast<std::uint8_t>(i + 4)}));
        }
    }
    EXPECT_FALSE(fs::exists(staging));
    const auto capacity = capacity_->snapshot();
    EXPECT_EQ(capacity.segment_slots, 0U);
    EXPECT_EQ(capacity.commit_slots, 0U);
    EXPECT_EQ(capacity.commit_bytes, 0U);
    EXPECT_EQ(capacity.future_bytes, 0U);
    EXPECT_EQ(capacity.orphaned_reservations, 0U);
    if (scenario.fault == BoundaryCommitFault::BeforePublication) {
        EXPECT_FALSE(fs::exists(final));
        EXPECT_EQ(catalog_->snapshot().visible, 0U);
        EXPECT_EQ(capacity.data_slots, 0U);
        EXPECT_EQ(capacity.actual_bytes, 0U);
    } else {
        EXPECT_EQ(read_file_bytes(final / "manifest.json"), manifest_before);
        EXPECT_EQ(read_file_bytes(final / "records.fake"), file_before);
        EXPECT_EQ(capacity.data_slots, 1U);
        EXPECT_EQ(capacity.actual_bytes, manifest_before.size() + file_before.size());
        const bool normally_published = scenario.fault == BoundaryCommitFault::None;
        EXPECT_EQ(catalog_->snapshot().visible, normally_published ? 1U : 0U);
        EXPECT_EQ(catalog_->get({7}).ok(), normally_published);
    }
    const auto native = events();
    const auto seal = native.find("seal enter 2\n");
    ASSERT_NE(seal, std::string::npos);
    EXPECT_EQ(native.find("seal enter", seal + 1), std::string::npos);
    EXPECT_EQ(native.find("abort enter"), std::string::npos);
    if (scenario.pause) {
        auto stopped = service_->stop(task_, {"stop-after-pause"}, {true, 3});
        ASSERT_TRUE(stopped.ok());
        (void)terminal(stopped.value());
        EXPECT_EQ(service_->get_task(task_).value().data_impact, expected);
    }
}

INSTANTIATE_TEST_SUITE_P(
    CommitImpact, BoundaryCommitImpactTest,
    testing::Values(
        BoundaryImpactCase{BoundaryCommitFault::AfterRename, false, false, false},
        BoundaryImpactCase{BoundaryCommitFault::AfterRename, true, false, false},
        BoundaryImpactCase{BoundaryCommitFault::BeforePublication, false, false, false},
        BoundaryImpactCase{BoundaryCommitFault::BeforePublication, true, false, false},
        BoundaryImpactCase{BoundaryCommitFault::None, false, false, false},
        BoundaryImpactCase{BoundaryCommitFault::None, true, false, false},
        BoundaryImpactCase{BoundaryCommitFault::AfterRename, false, true, false},
        BoundaryImpactCase{BoundaryCommitFault::AfterRename, true, true, false},
        BoundaryImpactCase{BoundaryCommitFault::BeforePublication, false, true, false},
        BoundaryImpactCase{BoundaryCommitFault::BeforePublication, true, true, false},
        BoundaryImpactCase{BoundaryCommitFault::AfterRename, false, true, true},
        BoundaryImpactCase{BoundaryCommitFault::AfterRename, true, true, true},
        BoundaryImpactCase{BoundaryCommitFault::BeforePublication, false, true, true},
        BoundaryImpactCase{BoundaryCommitFault::BeforePublication, true, true, true}),
    [](const testing::TestParamInfo<BoundaryImpactCase>& info) {
        const auto& p = info.param;
        const std::string fault = p.fault == BoundaryCommitFault::AfterRename ? "PostRename"
                                  : p.fault == BoundaryCommitFault::BeforePublication
                                      ? "PrePublication"
                                      : "Normal";
        return fault + (p.pause ? "Pause" : "Stop") +
               (p.late         ? "Late"
                : p.concurrent ? "Concurrent"
                               : "After");
    });

class WatermarkLifecycleTest : public PipelineControllerTest,
                               public testing::WithParamInterface<bool> {};

TEST_P(WatermarkLifecycleTest, PublicationDeletionConfigureAndRestartUseCorrectFloor) {
    auto made = rodaq::ExecutionLane::create(2, 16);
    ASSERT_TRUE(made.ok());
    auto control = made.value();
    struct Guard {
        std::shared_ptr<rodaq::ExecutionLane> lane;
        ~Guard() { (void)lane->shutdown(std::chrono::steady_clock::now() + 3s); }
    } guard{control};
    std::shared_ptr<pipeline::PipelineController> controller;
    std::shared_ptr<rodaq::task::RunExecutionOptions> execution;
    auto opened = open_test_task_service(control, controller, &execution);
    ASSERT_TRUE(opened.ok());
    auto service = std::move(opened.value());
    execution->maintenance_lane = control;
    execution->retention_catalog = catalog_;
    std::promise<void> publication_entered, publication_release;
    auto publication_reached = publication_entered.get_future();
    auto publication_released = publication_release.get_future().share();
    const auto commit = execution->commit_with_ack;
    std::atomic<unsigned> commit_count{0};
    execution->commit_with_ack = [&, commit](auto& sealed, auto ack) -> rodaq::Result<void> {
        if (++commit_count == 2) {
            publication_entered.set_value();
            (void)publication_released.wait_for(2s);
        }
        return commit(sealed, ack);
    };
    std::uint64_t next_segment = 50;
    execution->resolve = [&](auto id, auto version, auto generation,
                             const auto& config) -> rodaq::Result<rodaq::task::RunInputs> {
        auto options = make_options(next_segment++, config.pipelines.front().pipeline_id);
        options.definition = config.pipelines.front();
        options.streams = {
            {options.definition.streams[0].stream_id, "first", 16},
            {options.definition.streams[1].stream_id, "second", 16}};
        options.identity.task_id = id;
        options.identity.control_generation = generation;
        options.manifest.task_id = id;
        options.manifest.config_version = version;
        options.manifest.control_generation = generation;
        auto created = pipeline::PipelineController::create(std::move(options));
        if (!created.ok()) {
            return created.status();
        }
        controller = created.value();
        rodaq::task::RunInputs inputs;
        inputs.pipelines.push_back({controller, true, {}, false});
        return inputs;
    };
    rodaq::TaskConfig config;
    config.pipelines = {make_options(7, 1).definition};
    const auto release_file = root_ / "watermark-finite.release";
    config.pipelines.front().acquisition.json =
        R"({"mode":"scripted","streams":["first","second"],"record_limit":4,"period_us":1000,"payload_bytes":4,"script_release_path":")" +
        release_file.string() + R"("})";
    config.pipelines.front().pipeline_id = 0;
    for (auto& stream : config.pipelines.front().streams) {
        stream.stream_id = 0;
    }
    auto created = service->create_task(config, {"create"});
    ASSERT_TRUE(created.ok());
    for (unsigned epoch = 0; epoch < 2; ++epoch) {
        auto started = service->start(
            created.value(), {"start-" + std::to_string(epoch)}, {true, 1 + 2 * epoch});
        ASSERT_TRUE(started.ok());
        ASSERT_TRUE(wait_until([&] {
            return service->get_operation(created.value(), started.value()).value().state ==
                   rodaq::OperationState::Succeeded;
        }));
        if (epoch == 1) {
            // Explicitly establish the pre-Reset timeline gap, independent
            // of scheduler polling and the number of incidental clock reads.
            mono_clock.fetch_add(1000000000ULL);
        }
        std::ofstream(release_file).put('1');
        ASSERT_TRUE(
            wait_until([&] { return controller->snapshot().value().records.consumed == 4; }));
        auto stopped = service->stop(
            created.value(), {"stop-" + std::to_string(epoch)}, {true, 2 + 2 * epoch});
        ASSERT_TRUE(stopped.ok());
        if (epoch == 1) {
            EXPECT_EQ(publication_reached.wait_for(1s), std::future_status::ready);
            EXPECT_EQ(catalog_->get({51}).status().code(), StatusCode::NotFound);
            auto replacement = service->get_active_config(created.value()).value();
            replacement.name = "must-not-replace-live-publication";
            EXPECT_EQ(
                service->configure(created.value(), replacement, {"late-replacement"}, {true, 5})
                    .status()
                    .code(),
                StatusCode::InvalidState);
            publication_release.set_value();
        }
        ASSERT_TRUE(wait_until([&] {
            return service->get_operation(created.value(), stopped.value())
                .value()
                .terminal_at.has_value();
        }));
        ASSERT_EQ(
            service->get_operation(created.value(), stopped.value()).value().state,
            rodaq::OperationState::Succeeded);
        ASSERT_TRUE(fs::remove(release_file));
    }
    const auto older = catalog_->get({50});
    const auto newest = catalog_->get({51});
    ASSERT_TRUE(older.ok());
    ASSERT_TRUE(newest.ok());
    ASSERT_GT(
        newest.value().summary.recording_range.end_ns,
        older.value().summary.recording_range.end_ns + 1000000);
    ASSERT_TRUE(catalog_->delete_data({51}, std::chrono::steady_clock::now() + 2s).ok());
    ASSERT_FALSE(fs::exists(volume_->data_directory() / "51"));
    if (GetParam()) {
        ASSERT_TRUE(control->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
        service.reset();
        opened = open_test_task_service(control, controller, &execution);
        ASSERT_TRUE(opened.ok());
        service = std::move(opened.value());
        execution->maintenance_lane = control;
        execution->retention_catalog = catalog_;
    }
    auto rolling = service->get_active_config(created.value()).value();
    rolling.pipelines.front().retention_policy.mode = rodaq::RetentionMode::Rolling;
    rolling.pipelines.front().retention_policy.targets = rodaq::LimitTargets::duration(1ms).value();
    const auto generation = service->get_task(created.value()).value().control_generation;
    ASSERT_TRUE(service->configure(created.value(), rolling, {"rolling"}, {true, generation}).ok());
    ASSERT_TRUE(rodaq::TaskServiceContractAccess::apply_retention(*service, *catalog_).ok());
    ASSERT_TRUE(control->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    // This physical directory is removed only when the process retains the later
    // published end. Restart reconstructs from the remaining legitimate final.
    EXPECT_EQ(fs::exists(volume_->data_directory() / "50"), GetParam());
    EXPECT_EQ(catalog_->get({50}).ok(), GetParam());
    if (!GetParam()) {
        const auto reset_generation = service->get_task(created.value()).value().control_generation;
        auto reset = service->reset(created.value(), {"reset"}, {true, reset_generation});
        ASSERT_TRUE(reset.ok());
        ASSERT_TRUE(wait_until([&] {
            return service->get_operation(created.value(), reset.value())
                .value()
                .terminal_at.has_value();
        }));
        ASSERT_EQ(
            service->get_operation(created.value(), reset.value()).value().state,
            rodaq::OperationState::Succeeded);
        auto start =
            service->start(created.value(), {"post-reset-start"}, {true, reset_generation + 1});
        ASSERT_TRUE(start.ok());
        ASSERT_TRUE(wait_until([&] {
            return service->get_operation(created.value(), start.value()).value().state ==
                   rodaq::OperationState::Succeeded;
        }));
        std::ofstream(release_file).put('1');
        ASSERT_TRUE(
            wait_until([&] { return controller->snapshot().value().records.consumed == 4; }));
        auto stop =
            service->stop(created.value(), {"post-reset-stop"}, {true, reset_generation + 2});
        ASSERT_TRUE(stop.ok());
        ASSERT_TRUE(wait_until([&] {
            return service->get_operation(created.value(), stop.value())
                .value()
                .terminal_at.has_value();
        }));
        ASSERT_EQ(
            service->get_operation(created.value(), stop.value()).value().state,
            rodaq::OperationState::Succeeded);
        const auto fresh = catalog_->get({52});
        ASSERT_TRUE(fresh.ok());
        ASSERT_GT(
            newest.value().summary.recording_range.end_ns,
            fresh.value().summary.recording_range.end_ns + 1000000);
        ASSERT_TRUE(rodaq::TaskServiceContractAccess::apply_retention(*service, *catalog_).ok());
        ASSERT_TRUE(control->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
        EXPECT_TRUE(fs::exists(volume_->data_directory() / "52"));
    }
    service.reset();
}

INSTANTIATE_TEST_SUITE_P(ProcessLifetime, WatermarkLifecycleTest, testing::Bool());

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
    config.name = "maintenance";
    auto definition = make_options(7, 1).definition;
    definition.segment_policy.targets = rodaq::LimitTargets::duration(100ms).value();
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
    for (auto& definition : rolling.pipelines) {
        definition.retention_policy.mode = rodaq::RetentionMode::Rolling;
        definition.retention_policy.targets = rodaq::LimitTargets::physical_bytes(1).value();
    }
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

TEST_F(PipelineControllerTest, KeepAllSwitchRevokesFailedPreRenameRetentionCandidate) {
    std::promise<void> entered, release;
    auto reached = entered.get_future();
    auto released = release.get_future().share();
    std::atomic<bool> fail_once{true};
    std::atomic<bool> reject_rename{true};
    std::atomic<unsigned> rename_calls{0};
    auto options = composition_options();
    options.delete_faults = [&](data::DeleteStep step) {
        if (step == data::DeleteStep::RenameToDeleting) {
            ++rename_calls;
            if (fail_once.exchange(false)) {
                entered.set_value();
                (void)released.wait_for(2s);
            }
            if (reject_rename) {
                return EIO;
            }
        }
        return 0;
    };
    auto opened = rodaq::daq::Composition::create(std::move(options));
    ASSERT_TRUE(opened.ok());
    auto composition = std::move(opened.value());
    struct Guard {
        rodaq::daq::Composition& owner;
        std::promise<void>& release;
        bool done{false};
        ~Guard() {
            if (!done) {
                release.set_value();
            }
            (void)owner.shutdown(std::chrono::steady_clock::now() + 3s);
        }
    } guard{*composition, release};
    rodaq::TaskConfig config;
    auto definition = make_options(7, 1).definition;
    definition.pipeline_id = 0;
    definition.segment_policy.targets = rodaq::LimitTargets::duration(100ms).value();
    for (auto& stream : definition.streams) {
        stream.stream_id = 0;
    }
    config.pipelines = {definition};
    const auto task = composition->tasks().create_task(config, {"create"});
    ASSERT_TRUE(task.ok());
    auto start = composition->tasks().start(task.value(), {"start"}, {true, 1});
    ASSERT_TRUE(start.ok());
    ASSERT_TRUE(wait_until([&] {
        (void)composition->observe();
        auto state = composition->tasks().get_runtime_snapshot(task.value());
        return state.ok() && !state.value().pipelines.empty() &&
               state.value().pipelines.front().facts &&
               state.value().pipelines.front().facts->consumed_records >= 4;
    }));
    auto stop = composition->tasks().stop(task.value(), {"stop"}, {true, 2});
    ASSERT_TRUE(stop.ok());
    ASSERT_TRUE(wait_until([&] {
        (void)composition->observe();
        return composition->tasks().get_task(task.value()).value().execution_condition ==
               rodaq::ExecutionCondition::Idle;
    }));
    rodaq::DataQuery query;
    ASSERT_TRUE(query.set_task_id(task.value()).ok());
    const auto before = composition->data().query_data(query);
    ASSERT_TRUE(before.ok());
    ASSERT_FALSE(before.value().items.empty());
    const auto inventory = [&] {
        std::vector<std::pair<std::string, std::string>> result;
        for (const auto& file : fs::recursive_directory_iterator(volume_->data_directory())) {
            if (file.is_regular_file()) {
                std::ifstream bytes(file.path(), std::ios::binary);
                result.emplace_back(
                    file.path().lexically_relative(volume_->data_directory()).string(),
                    std::string(std::istreambuf_iterator<char>(bytes), {}));
            }
        }
        std::sort(result.begin(), result.end());
        return result;
    };
    const auto original_files = inventory();
    auto rolling = composition->tasks().get_active_config(task.value()).value();
    rolling.pipelines.front().retention_policy.mode = rodaq::RetentionMode::Rolling;
    rolling.pipelines.front().retention_policy.targets =
        rodaq::LimitTargets::physical_bytes(1).value();
    ASSERT_TRUE(composition->tasks().configure(task.value(), rolling, {"rolling"}, {true, 3}).ok());
    const auto catalog = rodaq::TaskServiceContractAccess::retention_catalog(composition->tasks());
    const auto pipeline_id = rolling.pipelines.front().pipeline_id;
    const auto original_candidate = catalog->select_retention(
        task.value(), pipeline_id, rolling.pipelines.front().retention_policy);
    ASSERT_TRUE(original_candidate.ok());
    ASSERT_TRUE(original_candidate.value().candidate);
    ASSERT_TRUE(composition->observe().ok());
    EXPECT_EQ(reached.wait_for(1s), std::future_status::ready);
    auto keep = rolling;
    keep.pipelines.front().retention_policy = {};
    auto update = std::async(std::launch::async, [&] {
        return composition->tasks().configure(task.value(), keep, {"keep"}, {true, 4});
    });
    release.set_value();
    guard.done = true;
    ASSERT_TRUE(update.get().ok());
    ASSERT_TRUE(
        rodaq::TaskServiceContractAccess::wait_maintenance(composition->tasks(), task.value())
            .ok());
    ASSERT_EQ(rename_calls.load(), 1U);
    // Probe the real Catalog eligibility predicate under the old Rolling policy.
    // This is read-only. A positive selection proves the actual retry backoff
    // expired for the failed candidate, without advancing a synthetic clock.
    ASSERT_TRUE(wait_until([&] {
        const auto eligible = catalog->select_retention(
            task.value(), pipeline_id, rolling.pipelines.front().retention_policy);
        return eligible.ok() && eligible.value().candidate == original_candidate.value().candidate;
    }));
    reject_rename = false;
    // Each KeepAll maintenance pass must actually return before its effects
    // are checked. Successful syscalls are now permitted if an old retry leaks.
    const auto maintenance_lane =
        rodaq::TaskServiceContractAccess::maintenance_lane(composition->tasks());
    for (int i = 0; i < 3; ++i) {
        std::promise<void> unblock;
        auto unblocked = unblock.get_future().share();
        struct ReleaseWorkers {
            std::promise<void>& unblock;
            bool released{false};
            ~ReleaseWorkers() {
                if (!released) {
                    unblock.set_value();
                }
            }
        } release_workers{unblock};
        // Hold every worker to witness admission of the actual maintenance job.
        for (std::size_t worker = 0; worker < maintenance_lane->snapshot().worker_count; ++worker) {
            auto blocker = std::make_shared<Blocker>();
            blocker->release = unblocked;
            auto entered_worker = blocker->entered.get_future();
            ASSERT_TRUE(maintenance_lane->submit(blocker).ok());
            ASSERT_EQ(entered_worker.wait_for(1s), std::future_status::ready);
        }
        ASSERT_TRUE(composition->observe().ok());
        EXPECT_TRUE(rodaq::TaskServiceContractAccess::maintenance_active(
            composition->tasks(), task.value()));
        unblock.set_value();
        release_workers.released = true;
        ASSERT_TRUE(
            rodaq::TaskServiceContractAccess::wait_maintenance(composition->tasks(), task.value())
                .ok());
        EXPECT_EQ(rename_calls.load(), 1U);
    }
    EXPECT_EQ(inventory(), original_files);
    const auto after = composition->data().query_data(query);
    ASSERT_TRUE(after.ok());
    ASSERT_EQ(after.value().items.size(), before.value().items.size());
    for (const auto& item : before.value().items) {
        EXPECT_TRUE(composition->data().get_data(item.data_id).ok());
    }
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

TEST_F(PipelineControllerTest, TwoPipelineControllersRetainIndependentImmutablePolicies) {
    std::vector<std::shared_ptr<pipeline::PipelineController>> controllers;
    std::vector<std::uint64_t> started;
    const auto release = root_ / "two-policy.release";
    const auto source = R"({"mode":"scripted","streams":["first","second"],"record_limit":1,)"
                        R"("period_us":1000,"payload_bytes":4,"script_release_path":")" +
                        release.string() + R"("})";
    for (unsigned index = 0; index < 2; ++index) {
        auto options = make_options(90 + index, 1 + index, "{}", source);
        options.definition.segment_policy.targets =
            index == 0 ? rodaq::LimitTargets::duration(100ms).value()
                       : rodaq::LimitTargets::physical_bytes(1).value();
        if (index == 1) {
            for (std::size_t stream = 0; stream < options.streams.size(); ++stream) {
                options.streams[stream].stream_id += 2;
                options.definition.streams[stream].stream_id += 2;
            }
        }
        auto created = pipeline::PipelineController::create(options);
        ASSERT_TRUE(created.ok());
        // The caller's mutable draft is no longer the running definition owner.
        options.definition.segment_policy.mode = rodaq::SegmentMode::BoundaryOnly;
        options.definition.segment_policy.targets = {};
        auto controller = created.value();
        auto prepared = controller->prepare(soon());
        ASSERT_TRUE(prepared.ok());
        pipeline::OpenAuthorization auth{
            options.identity.task_id,
            1 + index,
            prepared.value().instance_id,
            7,
            prepared.value().prepared_monotonic,
            prepared.value().prepared_monotonic,
            0};
        ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
        controllers.push_back(controller);
    }
    std::ofstream(release).put('1');
    for (const auto& controller : controllers) {
        ASSERT_TRUE(wait_until([&] {
            const auto snapshot = controller->snapshot();
            return snapshot.ok() && snapshot.value().records.consumed == 1 &&
                   snapshot.value().current_output.known_snapshot()->seal_ready;
        }));
        started.push_back(controller->snapshot().value().segment_started_monotonic);
    }
    EXPECT_FALSE(controllers[0]->rotation_due(started[0] + 99000000).value());
    EXPECT_TRUE(controllers[0]->rotation_due(started[0] + 100000000).value());
    EXPECT_TRUE(controllers[1]->rotation_due(started[1]).value());
    for (unsigned index = 0; index < 2; ++index) {
        auto& controller = controllers[index];
        ASSERT_TRUE(controller->close_admission(7).ok());
        auto drained = controller->drain(soon());
        ASSERT_TRUE(drained.ok());
        ASSERT_TRUE(drained.value());
        const auto work = drained.value()->work_id;
        ASSERT_TRUE(catalog_->commit(std::move(*drained.value())).ok());
        ASSERT_TRUE(controller->acknowledge_data(work, 90 + index).ok());
        ASSERT_TRUE(controller->cleanup(soon()).ok());
    }
}

TEST_F(PipelineControllerTest, EffectiveRotationPolicyDistinguishesSoftTargetAndHardEnvelope) {
    // Each run uses a fresh immutable definition with a known finite input.
    // The exact elapsed-time oracle does not depend on scheduler wall time.
    std::uint64_t reference_bytes = 0;
    for (unsigned scenario = 0; scenario < 6; ++scenario) {
        SCOPED_TRACE(scenario);
        const auto release = root_ / ("policy-" + std::to_string(scenario) + ".release");
        const unsigned count = scenario == 2 ? 2 : 1;
        const std::string source =
            R"({"mode":"scripted","streams":["first","second"],"record_limit":)" +
            std::to_string(count) +
            R"(,"period_us":1000,"payload_bytes":4,"script_release_path":")" + release.string() +
            R"("})";
        const std::uint64_t segment = 70 + 2 * scenario;
        auto options = make_options(segment, 1, "{}", source);
        if (scenario == 0) {
            options.definition.segment_policy.mode = rodaq::SegmentMode::AutoRotation;
            options.definition.segment_policy.targets =
                rodaq::LimitTargets::duration(100ms).value();
        } else if (scenario >= 3) {
            ASSERT_GT(reference_bytes, 1U);
            options.definition.segment_policy.mode = rodaq::SegmentMode::AutoRotation;
            const auto target = scenario == 3   ? reference_bytes + 1
                                : scenario == 4 ? reference_bytes
                                                : reference_bytes - 1;
            options.definition.segment_policy.targets =
                rodaq::LimitTargets::physical_bytes(target).value();
        } else {
            options.definition.segment_policy.mode = rodaq::SegmentMode::BoundaryOnly;
            options.definition.segment_policy.targets = {};
        }
        if (scenario == 2) {
            options.envelope.max_segment_records = 1;
        }
        auto made = pipeline::PipelineController::create(std::move(options));
        ASSERT_TRUE(made.ok());
        auto controller = std::move(made.value());
        auto prepared = controller->prepare(soon());
        ASSERT_TRUE(prepared.ok());
        pipeline::OpenAuthorization auth{
            rodaq::test::manifest_identity().task_id,
            1,
            prepared.value().instance_id,
            7,
            prepared.value().prepared_monotonic,
            prepared.value().prepared_monotonic,
            0};
        ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
        std::ofstream(release).put('1');
        ASSERT_TRUE(wait_until([&] {
            auto snap = controller->snapshot();
            return snap.ok() && snap.value().records.consumed >= 1 &&
                   snap.value().gate.accepted_records == count &&
                   snap.value().current_output.known_snapshot()->seal_ready;
        }));
        const auto snap = controller->snapshot().value();
        const auto started = snap.segment_started_monotonic;
        if (scenario == 0 || scenario >= 3) {
            const auto bytes = fs::file_size(
                volume_->data_directory() / (std::to_string(segment) + ".tmp") / "records.fake");
            if (scenario == 0) {
                reference_bytes = bytes;
            } else {
                ASSERT_EQ(bytes, reference_bytes);
                EXPECT_EQ(controller->rotation_due(started).value(), scenario != 3);
            }
        }
        if (scenario == 0) {
            EXPECT_FALSE(controller->rotation_due(started + 99000000).value());
            EXPECT_TRUE(controller->rotation_due(started + 100000000).value());
            EXPECT_TRUE(controller->rotation_due(started + 101000000).value());
        } else if (scenario == 1) {
            EXPECT_FALSE(controller->rotation_due(started + 100000000000ULL).value());
        } else if (scenario == 2) {
            EXPECT_TRUE(wait_until([&] { return controller->rotation_due(started).value(); }))
                << "BoundaryOnly must still cut at a hard input envelope";
        }
        if (scenario == 2) {
            auto rotated = controller->rotate(
                segment + 1, soon(), pipeline::PipelineController::RotationTrigger::Scheduled);
            ASSERT_TRUE(rotated.ok()) << rotated.status().message();
            ASSERT_TRUE(rotated.value());
            const auto work = rotated.value()->work_id;
            ASSERT_TRUE(catalog_->commit(std::move(*rotated.value())).ok());
            ASSERT_TRUE(controller->acknowledge_data(work, segment).ok());
            ASSERT_TRUE(wait_until([&] {
                auto value = controller->snapshot();
                return value.ok() && value.value().records.consumed == 2;
            }));
        }
        ASSERT_TRUE(controller->close_admission(7).ok());
        for (;;) {
            auto drained = controller->drain(soon());
            ASSERT_TRUE(drained.ok()) << drained.status().message();
            if (!drained.value()) {
                break;
            }
            const auto work = drained.value()->work_id;
            const auto sid = drained.value()->manifest.identity.segment_id;
            ASSERT_TRUE(catalog_->commit(std::move(*drained.value())).ok());
            ASSERT_TRUE(controller->acknowledge_data(work, sid).ok());
        }
        ASSERT_TRUE(controller->cleanup(soon()).ok());
    }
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
    EXPECT_FALSE(facts.value().ended_output.known_summary());
    EXPECT_FALSE(facts.value().ended_output.state() == rodaq::EndedOutputState::Unknown);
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

    const auto old_dir = volume_->data_directory() / "11";
    const auto old_bytes = read_file_bytes(old_dir / "records.fake");
    const auto old_manifest = read_file_bytes(old_dir / "manifest.json");
    ASSERT_FALSE(old_bytes.empty());
    ASSERT_FALSE(old_manifest.empty());
    const auto release = root_ / "failure.release";
    const std::string source =
        R"({"mode":"scripted","streams":["first","second"],"record_limit":100,"period_us":1000,"payload_bytes":4,"script_release_path":")" +
        release.string() + R"("})";
    auto options = make_options(
        12, 2, R"({"mode":"output_failure_after","output_cap":90,"fail_after_records":100})",
        source);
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
    std::ofstream(release).put('1');
    ASSERT_TRUE(wait_until([&] {
        const auto snap = controller->snapshot();
        return snap.ok() && snap.value().records.consumed >= 100 &&
               snap.value().failure != StatusCode::Ok;
    }));
    const auto observed = controller->snapshot();
    ASSERT_TRUE(observed.ok());
    const auto consumed = observed.value().records.consumed;
    EXPECT_EQ(consumed, 100U);
    ASSERT_TRUE(observed.value().current_output.known_snapshot());
    EXPECT_EQ(observed.value().current_output.known_snapshot()->output.output_units, 90U);
    EXPECT_EQ(observed.value().current_output.known_snapshot()->output.output_failures, 1U);
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    EXPECT_FALSE(drained.ok());
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().records.consumed, consumed);
    EXPECT_EQ(facts.value().records.consumed, 100U);
    EXPECT_EQ(facts.value().records.unknown, 0U);
    EXPECT_EQ(
        facts.value().records.accepted,
        facts.value().records.consumed + facts.value().records.known_unconsumed);
    ASSERT_TRUE(facts.value().ended_output.known_summary());
    EXPECT_EQ(facts.value().ended_output.known_summary()->output_units, 0U);
    EXPECT_EQ(facts.value().ended_output.known_summary()->policy_unused, 0U);
    EXPECT_EQ(facts.value().ended_output.known_summary()->output_failures, 1U);
    EXPECT_EQ(facts.value().quiescence.unsettled_records, 0U);
    EXPECT_EQ(read_file_bytes(old_dir / "records.fake"), old_bytes);
    EXPECT_EQ(read_file_bytes(old_dir / "manifest.json"), old_manifest);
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
    EXPECT_EQ(facts.value().ended_output.known_summary()->policy_unused, 1U);
    EXPECT_EQ(facts.value().ended_output.known_summary()->output_failures, 0U);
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
    ASSERT_TRUE(detected.value().current_output.known_snapshot());
    EXPECT_EQ(detected.value().current_output.known_snapshot()->output.output_failures, 1U);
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
    ASSERT_TRUE(before.value().current_output.known_snapshot());
    EXPECT_EQ(before.value().current_output.known_snapshot()->output.output_units, 0U);
    EXPECT_GT(before.value().current_output.known_snapshot()->buffered_bytes, 0U);
    EXPECT_FALSE(before.value().current_output.known_snapshot()->has_output_data);
    EXPECT_FALSE(before.value().current_output.known_snapshot()->seal_ready);
    auto due = controller->rotation_due(std::numeric_limits<std::uint64_t>::max());
    ASSERT_TRUE(due.ok());
    EXPECT_FALSE(due.value()) << "elapsed soft target cannot authorize a buffered seal";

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
    ASSERT_TRUE(before.value().current_output.known_snapshot());
    EXPECT_EQ(before.value().current_output.known_snapshot()->output.output_units, 0U);
    EXPECT_GT(before.value().current_output.known_snapshot()->buffered_bytes, 0U);

    ASSERT_TRUE(controller->close_admission(7).ok());
    auto drained = controller->drain(soon());
    ASSERT_TRUE(drained.ok()) << drained.status().message();
    EXPECT_FALSE(drained.value().has_value());
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().records.accepted, facts.value().records.consumed);
    EXPECT_EQ(facts.value().records.unknown, 0U);
    EXPECT_EQ(facts.value().records.known_unconsumed, 0U);
    ASSERT_TRUE(facts.value().ended_output.known_summary());
    EXPECT_EQ(facts.value().ended_output.known_summary()->output_units, 0U);
    EXPECT_EQ(
        facts.value().ended_output.known_summary()->policy_unused, facts.value().records.consumed);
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
    EXPECT_TRUE(facts.value().ended_output.state() == rodaq::EndedOutputState::Unknown);
    EXPECT_FALSE(facts.value().ended_output.known_summary());
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
}

TEST_F(PipelineControllerTest, FakeFormatReaderVerifiesMultiStreamManifestAndBytes) {
    const auto release = root_ / "script.release";
    const std::string source =
        R"({"mode":"scripted","streams":["first","second"],"record_limit":8,"period_us":1000,"payload_bytes":4,"script_release_path":")" +
        release.string() + R"("})";
    auto options = make_options(31, 1, "{}", source);
    options.envelope.max_segment_records = 3;
    auto created = pipeline::PipelineController::create(std::move(options));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth{
        rodaq::test::manifest_identity().task_id,
        1,
        prepared.value().instance_id,
        7,
        prepared.value().prepared_monotonic,
        prepared.value().prepared_monotonic,
        0};
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    std::ofstream(release).put('1');
    ASSERT_TRUE(wait_until([&] {
        auto snap = controller->snapshot();
        return snap.ok() && snap.value().gate.accepted_records == 8;
    }));
    ASSERT_TRUE(controller->close_admission(7).ok());

    // Fixed input oracle: events 1..8, alternating streams 1/2, descriptor
    // bound to stream ID, payload bytes [event,event+1,event+2,event+3].
    std::atomic<bool> stop_observer{false};
    std::atomic<bool> invalid_snapshot{false};
    std::thread observer([&] {
        std::uint64_t previous = 0;
        while (!stop_observer.load()) {
            auto snap = controller->snapshot();
            if (!snap.ok()) {
                invalid_snapshot = true;
                continue;
            }
            const auto& value = snap.value();
            if (value.records.consumed < previous || value.records.consumed > 8 ||
                value.records.accepted != 8 ||
                (value.ended_output.known_summary() && value.current_output.known_snapshot() &&
                 value.ended_output.known_summary()->output_units +
                         value.current_output.known_snapshot()->output.output_units >
                     8)) {
                invalid_snapshot = true;
            }
            previous = value.records.consumed;
            std::this_thread::yield();
        }
    });
    struct ObserverGuard {
        std::atomic<bool>& stop;
        std::thread& thread;
        ~ObserverGuard() {
            stop = true;
            if (thread.joinable()) {
                thread.join();
            }
        }
    } observer_guard{stop_observer, observer};

    std::uint64_t next_id = 32;
    std::uint64_t event = 1;
    std::array<std::uint64_t, 2> previous_sequence{};
    for (const auto count : {3U, 3U, 2U}) {
        auto drained = controller->drain(
            soon(), RODAQ_SEAL_REASON_STOP,
            [&]() -> rodaq::Result<std::uint64_t> { return next_id++; });
        ASSERT_TRUE(drained.ok()) << drained.status().message();
        ASSERT_TRUE(drained.value());
        const auto segment_id = drained.value()->segment_id;
        const auto work = drained.value()->work_id;
        ASSERT_TRUE(catalog_->commit(std::move(*drained.value())).ok());
        ASSERT_TRUE(controller->acknowledge_data(work, segment_id).ok());
        auto data = catalog_->get(rodaq::DataId{segment_id});
        ASSERT_TRUE(data.ok());
        ASSERT_EQ(data.value().files.size(), 1U);
        const auto directory = volume_->data_directory() / std::to_string(segment_id);
        const auto path = directory / data.value().files.front().relative_path;
        const auto bytes_before = read_file_bytes(path);
        const auto manifest_before = read_file_bytes(directory / "manifest.json");
        ASSERT_FALSE(bytes_before.empty());
        ASSERT_FALSE(manifest_before.empty());
        const auto records = read_fake_records(path);
        ASSERT_EQ(records.size(), count);
        std::array<std::uint64_t, 2> first_sequence{};
        std::array<std::uint64_t, 2> stream_counts{};
        for (const auto& record : records) {
            const auto stream = (event - 1) % 2;
            EXPECT_EQ(record.stream_id, stream + 1);
            EXPECT_EQ(record.descriptor_id, stream + 1);
            const auto byte = static_cast<std::uint8_t>(event);
            EXPECT_EQ(
                record.payload,
                (std::vector<std::uint8_t>{
                    byte, static_cast<std::uint8_t>(byte + 1), static_cast<std::uint8_t>(byte + 2),
                    static_cast<std::uint8_t>(byte + 3)}));
            const auto sequence = ++previous_sequence[stream];
            if (stream_counts[stream]++ == 0) {
                first_sequence[stream] = sequence;
            }
            ++event;
        }
        EXPECT_EQ(data.value().output_summary.output_units, count);
        ASSERT_EQ(data.value().coverage.size(), 2U);
        for (const auto& coverage : data.value().coverage) {
            ASSERT_GE(coverage.stream_id, 1U);
            ASSERT_LE(coverage.stream_id, 2U);
            const auto stream = coverage.stream_id - 1;
            EXPECT_EQ(coverage.consumed, stream_counts[stream]);
            EXPECT_EQ(coverage.accepted, stream_counts[stream]);
            EXPECT_EQ(coverage.first_sequence, first_sequence[stream]);
            EXPECT_EQ(coverage.last_sequence, previous_sequence[stream]);
            EXPECT_EQ(coverage.known_unconsumed, 0U);
            EXPECT_EQ(coverage.unknown, 0U);
        }
        EXPECT_EQ(read_file_bytes(path), bytes_before);
        EXPECT_EQ(read_file_bytes(directory / "manifest.json"), manifest_before);
    }
    ASSERT_TRUE(controller->drain(soon()).ok());
    ASSERT_TRUE(controller->cleanup(soon()).ok());
    stop_observer = true;
    observer.join();
    EXPECT_FALSE(invalid_snapshot.load());
    EXPECT_EQ(event, 9U);
    EXPECT_EQ(catalog_->snapshot().visible, 3U);
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().records.consumed, 8U);
    ASSERT_TRUE(facts.value().ended_output.known_summary());
    EXPECT_EQ(facts.value().ended_output.known_summary()->output_units, 8U);
    EXPECT_FALSE(facts.value().current_output.known_snapshot());
    EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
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
    EXPECT_FALSE(facts.value().ended_output.state() == rodaq::EndedOutputState::Unknown);
    ASSERT_TRUE(facts.value().ended_output.known_summary());
    EXPECT_EQ(facts.value().ended_output.known_summary()->output_units, 0U);
    EXPECT_EQ(facts.value().ended_output.known_summary()->policy_unused, 0U);
    EXPECT_EQ(facts.value().ended_output.known_summary()->output_failures, 1U);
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
    EXPECT_TRUE(facts.value().ended_output.state() == rodaq::EndedOutputState::Unknown);
    EXPECT_FALSE(facts.value().ended_output.known_summary());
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
    EXPECT_TRUE(facts.value().ended_output.state() == rodaq::EndedOutputState::Unknown);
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

TEST_F(PipelineControllerTest, AcrossSegmentUnitDriftClearsPreviouslyKnownAggregate) {
    const auto release = root_ / "drift.release";
    const std::string source =
        R"({"mode":"scripted","streams":["first","second"],"record_limit":4,"period_us":1000,"payload_bytes":4,"script_release_path":")" +
        release.string() + R"("})";
    auto options = make_options(51, 1, R"({"mode":"unit_drift_segment"})", source);
    options.envelope.max_segment_records = 3;
    auto created = pipeline::PipelineController::create(std::move(options));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth{
        rodaq::test::manifest_identity().task_id,
        1,
        prepared.value().instance_id,
        7,
        prepared.value().prepared_monotonic,
        prepared.value().prepared_monotonic,
        0};
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    std::ofstream(release).put('1');
    ASSERT_TRUE(wait_until([&] {
        const auto snap = controller->snapshot();
        return snap.ok() && snap.value().gate.accepted_records == 4;
    }));
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto first = controller->drain(
        soon(), RODAQ_SEAL_REASON_STOP, []() -> rodaq::Result<std::uint64_t> { return 52; });
    ASSERT_TRUE(first.ok()) << first.status().message();
    ASSERT_TRUE(first.value());
    const auto work = first.value()->work_id;
    ASSERT_TRUE(catalog_->commit(std::move(*first.value())).ok());
    ASSERT_TRUE(controller->acknowledge_data(work, 51).ok());
    const auto before = read_file_bytes(volume_->data_directory() / "51" / "records.fake");
    ASSERT_FALSE(before.empty());
    const auto failed = controller->drain(soon());
    ASSERT_FALSE(failed.ok());
    EXPECT_EQ(failed.status().code(), StatusCode::DataLoss);
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().records.consumed, 3U);
    EXPECT_EQ(facts.value().records.known_unconsumed, 1U);
    EXPECT_TRUE(facts.value().ended_output.state() == rodaq::EndedOutputState::Unknown);
    EXPECT_FALSE(facts.value().ended_output.known_summary());
    EXPECT_FALSE(facts.value().current_output.known_snapshot());
    EXPECT_EQ(catalog_->snapshot().visible, 1U);
    EXPECT_EQ(read_file_bytes(volume_->data_directory() / "51" / "records.fake"), before);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
}

TEST_F(PipelineControllerTest, SealCountMismatchAndEmptyResidueCannotPublish) {
    for (const auto* mode : {"seal_count_drift", "empty_residue"}) {
        SCOPED_TRACE(mode);
        const auto release = root_ / mode;
        const std::string source =
            R"({"mode":"scripted","streams":["first","second"],"record_limit":2,"period_us":1000,"payload_bytes":4,"script_release_path":")" +
            release.string() + R"("})";
        auto created = pipeline::PipelineController::create(
            make_options(53, 1, std::string("{\"mode\":\"") + mode + "\"}", source));
        ASSERT_TRUE(created.ok());
        auto controller = std::move(created.value());
        auto prepared = controller->prepare(soon());
        ASSERT_TRUE(prepared.ok());
        pipeline::OpenAuthorization auth{
            rodaq::test::manifest_identity().task_id,
            1,
            prepared.value().instance_id,
            7,
            prepared.value().prepared_monotonic,
            prepared.value().prepared_monotonic,
            0};
        ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
        std::ofstream(release).put('1');
        ASSERT_TRUE(wait_until([&] {
            auto snap = controller->snapshot();
            return snap.ok() && snap.value().records.consumed == 2;
        }));
        ASSERT_TRUE(controller->close_admission(7).ok());
        const auto result = controller->drain(soon());
        ASSERT_FALSE(result.ok());
        EXPECT_EQ(result.status().code(), StatusCode::DataLoss);
        EXPECT_EQ(catalog_->snapshot().visible, 0U);
        EXPECT_FALSE(fs::exists(volume_->data_directory() / "53.tmp"));
        ASSERT_TRUE(controller->cleanup(soon()).ok());
        EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
    }
}

TEST_F(PipelineControllerTest, ConsumeDeadlineRetainsActualLaneAndReservationUntilReturn) {
    const auto source_release = root_ / "source.release";
    const auto entered = root_ / "consume.entered";
    const auto release = root_ / "consume.release";
    const auto abort_entered = root_ / "abort.entered";
    const auto abort_release = root_ / "abort.release";
    const std::string source =
        R"({"mode":"scripted","streams":["first","second"],"record_limit":1,"period_us":1000,"payload_bytes":4,"script_release_path":")" +
        source_release.string() + R"("})";
    const std::string storage = R"({"mode":"normal","write_entered_path":")" + entered.string() +
                                R"(","write_release_path":")" + release.string() +
                                R"(","abort_entered_path":")" + abort_entered.string() +
                                R"(","abort_release_path":")" + abort_release.string() + R"("})";
    auto created = pipeline::PipelineController::create(make_options(54, 1, storage, source));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth{
        rodaq::test::manifest_identity().task_id,
        1,
        prepared.value().instance_id,
        7,
        prepared.value().prepared_monotonic,
        prepared.value().prepared_monotonic,
        0};
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    std::ofstream(source_release).put('1');
    const bool native_entered = wait_until([&] { return fs::exists(entered); });
    EXPECT_TRUE(native_entered);
    EXPECT_TRUE(controller->close_admission(7).ok());
    const auto timeout = controller->drain(plugin::Deadline::after(30ms).value());
    EXPECT_FALSE(timeout.ok());
    EXPECT_EQ(timeout.status().code(), StatusCode::DeadlineExceeded);
    const auto blocked = controller->snapshot();
    EXPECT_TRUE(blocked.ok());
    if (blocked.ok()) {
        EXPECT_EQ(blocked.value().gate.accepted_records, 1U);
        EXPECT_EQ(blocked.value().records.consumed, 0U);
        EXPECT_EQ(blocked.value().quiescence.unsettled_records, 1U);
        EXPECT_EQ(blocked.value().quiescence.buffered_records, 1U);
        EXPECT_GT(blocked.value().quiescence.writer_inflight, 0U);
        EXPECT_FALSE(blocked.value().quiescence.storage_closed);
    }
    EXPECT_EQ(lane_->snapshot().running, 1U);
    EXPECT_EQ(capacity_->snapshot().segment_slots, 1U);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 1U);
    EXPECT_TRUE(fs::exists(volume_->data_directory() / "54.tmp"));
    EXPECT_FALSE(fs::exists(abort_entered));
    EXPECT_EQ(catalog_->snapshot().visible, 0U);

    // The timed-out observer did not cancel native execution or unload the DSO.
    // Releasing the real latch must allow the original borrowed Record to finish.
    std::ofstream(abort_release).put('1');
    std::ofstream(release).put('1');
    auto drained = controller->drain(soon());
    ASSERT_TRUE(drained.ok()) << drained.status().message();
    ASSERT_TRUE(drained.value());
    const auto work = drained.value()->work_id;
    ASSERT_TRUE(catalog_->commit(std::move(*drained.value())).ok());
    ASSERT_TRUE(controller->acknowledge_data(work, 54).ok());
    ASSERT_TRUE(controller->cleanup(soon()).ok());
    const auto after = controller->snapshot();
    ASSERT_TRUE(after.ok());
    EXPECT_EQ(after.value().records.consumed, 1U);
    EXPECT_EQ(after.value().quiescence.unsettled_records, 0U);
    EXPECT_EQ(after.value().quiescence.buffered_records, 0U);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
    EXPECT_EQ(catalog_->snapshot().visible, 1U);
    const auto records = read_fake_records(volume_->data_directory() / "54" / "records.fake");
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records.front().payload, (std::vector<std::uint8_t>{1, 2, 3, 4}));
}

TEST_F(PipelineControllerTest, FailedFullSegmentSettlesUncalledQueueAtInstanceScope) {
    const auto source_release = root_ / "source.release";
    const auto entered = root_ / "consume.entered";
    const auto release = root_ / "consume.release";
    const std::string source =
        R"({"mode":"scripted","streams":["first","second"],"record_limit":8,"period_us":1000,"payload_bytes":4,"script_release_path":")" +
        source_release.string() + R"("})";
    const std::string storage =
        R"({"mode":"output_failure_after","output_cap":2,"fail_after_records":3,"write_entered_path":")" +
        entered.string() + R"(","write_release_path":")" + release.string() + R"("})";
    auto options = make_options(55, 1, storage, source);
    options.envelope.max_segment_records = 3;
    auto created = pipeline::PipelineController::create(std::move(options));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth{
        rodaq::test::manifest_identity().task_id,
        1,
        prepared.value().instance_id,
        7,
        prepared.value().prepared_monotonic,
        prepared.value().prepared_monotonic,
        0};
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    std::ofstream(source_release).put('1');
    EXPECT_TRUE(wait_until([&] { return fs::exists(entered); }));
    EXPECT_TRUE(wait_until([&] {
        auto snap = controller->snapshot();
        return snap.ok() && snap.value().gate.accepted_records == 8;
    }));
    EXPECT_TRUE(controller->close_admission(7).ok());
    std::ofstream(release).put('1');
    const auto drained = controller->drain(soon());
    EXPECT_FALSE(drained.ok());
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().records.accepted, 8U);
    EXPECT_EQ(facts.value().records.consumed, 3U);
    EXPECT_EQ(facts.value().records.known_unconsumed, 5U);
    EXPECT_EQ(facts.value().records.unknown, 0U);
    EXPECT_EQ(facts.value().quiescence.unsettled_records, 0U);
    EXPECT_EQ(facts.value().quiescence.buffered_records, 0U);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "55.tmp"));
    ASSERT_TRUE(controller->cleanup(soon()).ok());
}

TEST_F(PipelineControllerTest, EndedOutputOverflowPreservesInputAndDoesNotLoseReservation) {
    const auto release = root_ / "overflow.release";
    const std::string source =
        R"({"mode":"scripted","streams":["first","second"],"record_limit":4,"period_us":1000,"payload_bytes":4,"script_release_path":")" +
        release.string() + R"("})";
    auto options = make_options(56, 1, R"({"mode":"output_overflow"})", source);
    options.envelope.max_segment_records = 3;
    auto created = pipeline::PipelineController::create(std::move(options));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth{
        rodaq::test::manifest_identity().task_id,
        1,
        prepared.value().instance_id,
        7,
        prepared.value().prepared_monotonic,
        prepared.value().prepared_monotonic,
        0};
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    std::ofstream(release).put('1');
    ASSERT_TRUE(wait_until([&] {
        auto snap = controller->snapshot();
        return snap.ok() && snap.value().gate.accepted_records == 4;
    }));
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto first = controller->drain(
        soon(), RODAQ_SEAL_REASON_STOP, []() -> rodaq::Result<std::uint64_t> { return 57; });
    ASSERT_TRUE(first.ok()) << first.status().message();
    ASSERT_TRUE(first.value());
    const auto work = first.value()->work_id;
    ASSERT_TRUE(catalog_->commit(std::move(*first.value())).ok());
    ASSERT_TRUE(controller->acknowledge_data(work, 56).ok());
    auto original = catalog_->get(rodaq::DataId{56});
    ASSERT_TRUE(original.ok());
    EXPECT_EQ(
        original.value().output_summary.output_units, std::numeric_limits<std::uint64_t>::max());

    auto failed = controller->drain(soon());
    ASSERT_FALSE(failed.ok());
    EXPECT_EQ(failed.status().code(), StatusCode::ResourceExhausted);
    const auto facts = controller->snapshot();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().records.consumed, 4U);
    EXPECT_TRUE(facts.value().ended_output.state() == rodaq::EndedOutputState::Unknown);
    EXPECT_FALSE(facts.value().ended_output.known_summary());
    EXPECT_EQ(facts.value().data_work_id, 0U);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
    EXPECT_EQ(capacity_->snapshot().orphaned_reservations, 0U);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "57.tmp"));
    EXPECT_EQ(catalog_->snapshot().visible, 1U);
    ASSERT_TRUE(controller->cleanup(soon()).ok());
}

TEST_F(PipelineControllerTest, AbortLaneRetainsReservationAndRejectsSecondMutation) {
    const auto source_release = root_ / "source.release";
    const auto entered = root_ / "abort.entered";
    const auto release = root_ / "abort.release";
    const std::string source =
        R"({"mode":"scripted","streams":["first","second"],"record_limit":1,"period_us":1000,"payload_bytes":4,"script_release_path":")" +
        source_release.string() + R"("})";
    const std::string storage =
        R"({"mode":"output_failure_after","output_cap":0,"fail_after_records":1,"abort_entered_path":")" +
        entered.string() + R"(","abort_release_path":")" + release.string() + R"("})";
    auto created = pipeline::PipelineController::create(make_options(58, 1, storage, source));
    ASSERT_TRUE(created.ok());
    auto controller = std::move(created.value());
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth{
        rodaq::test::manifest_identity().task_id,
        1,
        prepared.value().instance_id,
        7,
        prepared.value().prepared_monotonic,
        prepared.value().prepared_monotonic,
        0};
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    std::ofstream(source_release).put('1');
    ASSERT_TRUE(wait_until([&] {
        auto snap = controller->snapshot();
        return snap.ok() && snap.value().records.consumed == 1 &&
               snap.value().failure != StatusCode::Ok;
    }));
    ASSERT_TRUE(controller->close_admission(7).ok());
    auto pending = std::async(std::launch::async, [&] { return controller->drain(soon()); });
    EXPECT_TRUE(wait_until([&] { return fs::exists(entered); }));
    // The caller may stop observing, but the control owner still owns the
    // actual Abort; a second mutation cannot enter the same Writer lane.
    EXPECT_EQ(pending.wait_for(20ms), std::future_status::timeout);
    const auto second = controller->cleanup(plugin::Deadline::after(10ms).value());
    EXPECT_FALSE(second.ok());
    EXPECT_EQ(second.status().code(), StatusCode::Conflict);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 1U);
    EXPECT_TRUE(fs::exists(volume_->data_directory() / "58.tmp"));
    const auto blocked = controller->snapshot();
    EXPECT_TRUE(blocked.ok());
    if (blocked.ok()) {
        EXPECT_EQ(blocked.value().records.consumed, 1U);
        EXPECT_FALSE(blocked.value().ended_output.known_summary());
        EXPECT_GT(blocked.value().quiescence.writer_inflight, 0U);
    }
    std::ofstream(release).put('1');
    EXPECT_FALSE(pending.get().ok());
    const auto after = controller->snapshot();
    ASSERT_TRUE(after.ok());
    EXPECT_EQ(after.value().records.consumed, 1U);
    ASSERT_TRUE(after.value().ended_output.known_summary());
    EXPECT_EQ(after.value().ended_output.known_summary()->output_units, 0U);
    EXPECT_EQ(after.value().ended_output.known_summary()->output_failures, 1U);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "58.tmp"));
    ASSERT_TRUE(controller->cleanup(soon()).ok());
}

// Real composition: unique Instance/Segment allocation, ordinary Task publication,
// native DSO calls and actual Catalog commits. Domain rules live only in the
// conditional test Storage; these are not native-format qualification profiles.
class LifecycleProfileTest : public PipelineControllerTest {
protected:
    void TearDown() override {
        touch("soft-release");
        touch("write-release");
        if (composition_) {
            EXPECT_TRUE(composition_->shutdown(std::chrono::steady_clock::now() + 4s).ok());
        }
        composition_.reset();
        if (const auto* archive = std::getenv("RODAQ_D3_ARTIFACT_ROOT")) {
            const auto* info = testing::UnitTest::GetInstance()->current_test_info();
            auto name = std::string(info->test_suite_name()) + "_" + info->name();
            std::replace(name.begin(), name.end(), '/', '_');
            const auto destination = fs::path(archive) / name;
            fs::create_directories(destination);
            fs::copy(root_ / "volume", destination / "volume", fs::copy_options::recursive);
            if (fs::exists(root_ / "events")) {
                fs::copy_file(root_ / "events", destination / "events");
            }
        }
        PipelineControllerTest::TearDown();
    }

    void touch(const std::string& name) { std::ofstream(root_ / name).put('1'); }

    void start(
        std::string profile, unsigned count, bool automatic = false, std::string extra = {},
        unsigned hard_records = 1000, std::chrono::nanoseconds native_timeout = 2s,
        std::function<int(data::DeleteStep)> delete_faults = {},
        rodaq::persistence::FileFaultHook task_file_faults = {}) {
        auto options = composition_options();
        options.settings.native_timeout = native_timeout;
        options.delete_faults = std::move(delete_faults);
        options.task_file_faults = std::move(task_file_faults);
        capacity_ = options.capacity;
        options.settings.profiles[0].storage.max_segment_records = hard_records;
        options.settings.profiles[0].storage.max_batch_records = 1;
        auto made = rodaq::daq::Composition::create(std::move(options));
        ASSERT_TRUE(made.ok()) << made.status().message();
        composition_ = std::move(made.value());
        const auto storage =
            "{\"lifecycle_profile\":\"" + profile + "\",\"trace_native\":true,\"event_log\":\"" +
            (root_ / "events").string() + "\"" + (extra.empty() ? "" : "," + extra) + "}";
        const auto source =
            "{\"mode\":\"scripted\",\"streams\":[\"first\",\"second\"],"
            "\"record_limit\":" +
            std::to_string(std::max(1U, count)) +
            ",\"script_per_record\":true,\"payload_bytes\":4,\"period_us\":1000,"
            "\"script_release_path\":\"" +
            (root_ / "source-release").string() + "\"}";
        auto definition = make_options(7, 1, storage, source).definition;
        definition.pipeline_id = 0;
        for (auto& stream : definition.streams) {
            stream.stream_id = 0;
        }
        definition.segment_policy.mode =
            automatic ? rodaq::SegmentMode::AutoRotation : rodaq::SegmentMode::BoundaryOnly;
        definition.segment_policy.targets =
            automatic ? rodaq::LimitTargets::physical_bytes(1).value() : rodaq::LimitTargets{};
        rodaq::TaskConfig config;
        config.pipelines = {definition};
        auto created = tasks().create_task(config, {"create"});
        ASSERT_TRUE(created.ok()) << created.status().message();
        task_ = created.value();
        pipeline_ = tasks().get_active_config(task_).value().pipelines[0].pipeline_id;
        auto running = tasks().start(task_, {"start"}, {});
        ASSERT_TRUE(running.ok());
        const auto started = terminal(running.value());
        ASSERT_EQ(started.state, rodaq::OperationState::Succeeded)
            << static_cast<int>(started.status_code) << " " << started.diagnostic;
    }

    rodaq::TaskService& tasks() { return composition_->tasks(); }

    rodaq::OperationSnapshot terminal(rodaq::OperationId id) {
        EXPECT_TRUE(wait_until([&] {
            (void)composition_->observe();
            return rodaq::task::is_terminal(tasks().get_operation(task_, id).value().state);
        }));
        return tasks().get_operation(task_, id).value();
    }

    void begin(std::string key = "begin") {
        auto operation = tasks().trigger_boundary(
            task_, {pipeline_, rodaq::BoundaryAction::BeginUnit, {}, {}}, {key}, {});
        ASSERT_TRUE(operation.ok()) << operation.status().message();
        ASSERT_EQ(terminal(operation.value()).state, rodaq::OperationState::Succeeded);
    }

    void release(unsigned count) {
        touch("source-release");
        for (unsigned i = 1; i <= count; ++i) {
            touch("source-release." + std::to_string(i));
        }
        ASSERT_TRUE(wait_until([&] {
            (void)composition_->observe();
            auto snapshot = tasks().get_runtime_snapshot(task_);
            return snapshot.ok() && snapshot.value().pipelines[0].facts &&
                   snapshot.value().pipelines[0].facts->consumed_records >= count;
        }));
    }

    std::string events() {
        const auto bytes = read_file_bytes(root_ / "events");
        return {bytes.begin(), bytes.end()};
    }

    std::vector<fs::path> published() {
        std::vector<fs::path> result;
        for (const auto& entry : fs::directory_iterator(volume_->data_directory())) {
            const auto name = entry.path().filename().string();
            const auto final_name =
                !name.empty() &&
                std::all_of(name.begin(), name.end(), [](char c) { return c >= '0' && c <= '9'; });
            // Commit writes Manifest in staging before the authoritative rename.
            // A staging/deleting tree is never a published Data oracle.
            if (final_name && fs::exists(entry.path() / "manifest.json")) {
                result.push_back(entry.path());
            }
        }
        return result;
    }

    std::unique_ptr<rodaq::daq::Composition> composition_;
    rodaq::TaskId task_;
    rodaq::PipelineId pipeline_{0};
};

TEST_F(LifecycleProfileTest, SoftAdvisoryPrecedesLegalSealAndSucceedsOncePerSegment) {
    start("units", 3, true, "\"unit_end_tag\":3");
    ASSERT_TRUE(composition_);
    begin();
    // A lazy BEGIN opened the Segment; a soft target is already reached by its
    // real header, but this advisory cannot complete the active domain unit.
    ASSERT_TRUE(wait_until([&] {
        (void)composition_->observe();
        return events().find("soft return\n") != std::string::npos;
    }));
    release(1);
    for (unsigned i = 0; i < 20; ++i) {
        ASSERT_TRUE(composition_->observe().ok());
    }
    EXPECT_TRUE(published().empty());
    EXPECT_EQ(events().find("seal enter"), std::string::npos);
    release(2);
    EXPECT_TRUE(published().empty());
    release(3);
    ASSERT_TRUE(wait_until([&] {
        (void)composition_->observe();
        return published().size() == 1;
    }));
    const auto log = events();
    const auto soft = log.find("soft return\n");
    const auto complete = log.find("domain complete\n");
    const auto seal = log.find("seal enter ");
    EXPECT_LT(soft, complete);
    EXPECT_LT(complete, seal);
    EXPECT_EQ(log.find("soft enter\n", log.find("soft enter\n") + 1), std::string::npos);
    const auto directories = published();
    const auto records = read_fake_records(directories[0] / "records.fake");
    ASSERT_EQ(records.size(), 3U);
    for (unsigned i = 0; i < 3; ++i) {
        EXPECT_EQ(records[i].payload[0], i + 1);
    }
    const auto metadata =
        nlohmann::json::parse(read_file_bytes(directories[0] / "unit-facts.json"));
    EXPECT_EQ(metadata.at("completed_units"), 1);
    EXPECT_EQ(metadata.at("discarded_units"), 0);
    const auto immutable_bytes = read_file_bytes(directories[0] / "records.fake");
    ASSERT_TRUE(wait_until(
        [&] { return rodaq::TaskServiceContractAccess::rotation_settled(tasks(), task_); }));
    begin("next-segment");
    ASSERT_TRUE(wait_until([&] {
        (void)composition_->observe();
        const auto latest = events();
        const auto first = latest.find("soft return\n");
        return latest.find("soft return\n", first + 1) != std::string::npos;
    }));
    for (unsigned i = 0; i < 20; ++i) {
        ASSERT_TRUE(composition_->observe().ok());
    }
    const auto twice = events();
    const auto second = twice.find("soft enter\n", twice.find("soft enter\n") + 1);
    EXPECT_NE(second, std::string::npos);
    EXPECT_EQ(twice.find("soft enter\n", second + 1), std::string::npos);
    EXPECT_EQ(read_file_bytes(directories[0] / "records.fake"), immutable_bytes);
    auto stop = tasks().stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    EXPECT_EQ(terminal(stop.value()).state, rodaq::OperationState::Succeeded);
}

TEST_F(LifecycleProfileTest, StopDrainsEightHardSegmentsWithoutFutureInputOrAdvisory) {
    start("raw", 8, false, {}, 1);
    ASSERT_TRUE(composition_);
    // All eight records are admitted to the immutable terminal prefix. No
    // future input is available to nudge each hard cut through finalization.
    touch("source-release");
    for (unsigned i = 1; i <= 8; ++i) {
        touch("source-release." + std::to_string(i));
    }
    ASSERT_TRUE(wait_until([&] {
        (void)composition_->observe();
        const auto snapshot = tasks().get_runtime_snapshot(task_).value();
        return snapshot.pipelines[0].facts && snapshot.pipelines[0].facts->accepted_records == 8;
    }));
    auto stop = tasks().stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    const auto result = terminal(stop.value());
    ASSERT_EQ(result.state, rodaq::OperationState::Succeeded) << result.diagnostic;
    const auto directories = published();
    ASSERT_EQ(directories.size(), 8U);
    std::vector<unsigned> payloads;
    for (const auto& directory : directories) {
        const auto records = read_fake_records(directory / "records.fake");
        ASSERT_EQ(records.size(), 1U);
        payloads.push_back(records[0].payload[0]);
        EXPECT_TRUE(fs::file_size(directory / "manifest.json") > 0);
    }
    std::sort(payloads.begin(), payloads.end());
    EXPECT_EQ(payloads, (std::vector<unsigned>{1, 2, 3, 4, 5, 6, 7, 8}));
    EXPECT_EQ(events().find("soft enter"), std::string::npos);
    EXPECT_EQ(events().find("abort enter"), std::string::npos);
}

struct LifecycleCase {
    const char* profile;
    const char* phase;
    unsigned input;
    unsigned output;
    unsigned terminal;
    unsigned truncated;
};

class LifecycleMatrixTest
: public LifecycleProfileTest,
  public testing::WithParamInterface<std::tuple<LifecycleCase, unsigned>> {};

TEST_P(LifecycleMatrixTest, FiniteNativeFinalizationPreservesOnlyActualDomainFacts) {
    const auto [scenario, cut] = GetParam();
    const auto units = std::string(scenario.profile) == "units";
    const auto raw = std::string(scenario.profile) == "raw";
    const auto phase = std::string(scenario.phase);
    // Pipeline's default Pause matrix discards an unfinished Dataset unit.
    // A real final observation authorizes truncation only for other force cuts.
    const auto output = !units && !raw && phase == "final" && cut == 0 ? 0U : scenario.output;
    const auto extra =
        units ? "\"unit_end_tag\":3"
              : (phase == "final"
                     ? "\"terminal_tag\":0,\"final_observation_tag\":4"
                     : (phase == "prefix" ? "\"final_observation_tag\":255" : std::string{}));
    start(scenario.profile, scenario.input, false, extra);
    ASSERT_TRUE(composition_);
    if (!raw && phase != "idle") {
        begin();
    }
    if (phase == "prefix") {
        release(3);
        begin("next-unit");
    }
    if (scenario.input != 0) {
        release(scenario.input);
    }
    const auto old = tasks().get_runtime_snapshot(task_).value();
    ASSERT_TRUE(old.pipelines[0].facts);
    const auto old_instance = old.pipelines[0].facts->instance_id;
    ASSERT_FALSE(old_instance.empty());
    const auto old_operation = tasks().get_task(task_).value().current_operation;
    if (cut == 2) {
        ASSERT_TRUE(composition_->shutdown(std::chrono::steady_clock::now() + 3s).ok());
    } else {
        auto operation =
            cut == 0 ? tasks().pause(task_, {"cut"}, {}) : tasks().stop(task_, {"cut"}, {});
        ASSERT_TRUE(operation.ok());
        const auto completed = terminal(operation.value());
        ASSERT_EQ(completed.state, rodaq::OperationState::Succeeded) << completed.diagnostic;
    }
    if (cut == 2) {
        const auto operation = tasks().get_task(task_).value().current_operation;
        ASSERT_EQ(operation.has_value(), old_operation.has_value());
        if (operation) {
            EXPECT_EQ(operation->operation_id, old_operation->operation_id);
            EXPECT_EQ(operation->kind, old_operation->kind);
        }
    }
    const auto directories = published();
    ASSERT_EQ(directories.size(), output == 0 ? 0U : 1U);
    const auto log = events();
    EXPECT_EQ(log.find("soft enter"), std::string::npos);
    EXPECT_EQ(log.find("abort enter"), std::string::npos);
    if (scenario.input != 0) {
        const auto reason = cut == 0
                                ? RODAQ_SEAL_REASON_PAUSE
                                : (cut == 1 ? RODAQ_SEAL_REASON_STOP : RODAQ_SEAL_REASON_SHUTDOWN);
        EXPECT_NE(log.find("seal enter " + std::to_string(reason) + "\n"), std::string::npos);
        EXPECT_NE(log.find("seal return 0\n"), std::string::npos);
    }
    if (output != 0) {
        const auto records = read_fake_records(directories[0] / "records.fake");
        ASSERT_EQ(records.size(), output);
        for (unsigned i = 0; i < output; ++i) {
            EXPECT_EQ(
                records[i].payload,
                (std::vector<std::uint8_t>{
                    static_cast<std::uint8_t>(i + 1), static_cast<std::uint8_t>(i + 2),
                    static_cast<std::uint8_t>(i + 3), static_cast<std::uint8_t>(i + 4)}));
        }
        if (!raw) {
            const auto metadata =
                nlohmann::json::parse(read_file_bytes(directories[0] / "unit-facts.json"));
            EXPECT_EQ(metadata.at("completed_units"), 1);
            EXPECT_EQ(metadata.at("terminal_units"), scenario.terminal);
            EXPECT_EQ(metadata.at("truncated_units"), scenario.truncated);
            EXPECT_EQ(metadata.at("discarded_units"), phase == "prefix" ? 1 : 0);
        }
    }
    if (cut == 0) {
        // Restart the finite source under the same immutable configuration.
        // No release token from the old Source may manufacture new input.
        fs::remove(root_ / "source-release");
        for (unsigned i = 1; i <= scenario.input; ++i) {
            fs::remove(root_ / ("source-release." + std::to_string(i)));
        }
        auto resumed = tasks().resume(task_, {"resume"}, {});
        ASSERT_TRUE(resumed.ok());
        ASSERT_EQ(terminal(resumed.value()).state, rodaq::OperationState::Succeeded);
        const auto current = tasks().get_runtime_snapshot(task_).value();
        ASSERT_TRUE(current.pipelines[0].facts);
        const auto& facts = *current.pipelines[0].facts;
        EXPECT_NE(facts.instance_id, old_instance);
        EXPECT_EQ(facts.accepted_records, 0U);
        EXPECT_EQ(facts.consumed_records, 0U);
        EXPECT_EQ(facts.current_output.state(), rodaq::CurrentOutputState::NoSegment);
        EXPECT_EQ(facts.ended_output.state(), rodaq::EndedOutputState::NoEndedSegment);
        EXPECT_EQ(old.pipelines[0].facts->instance_id, old_instance);
        EXPECT_EQ(old.pipelines[0].facts->consumed_records, scenario.input);
        auto stop = tasks().stop(task_, {"stop-resumed"}, {});
        ASSERT_TRUE(stop.ok());
        EXPECT_EQ(terminal(stop.value()).state, rodaq::OperationState::Succeeded);
        EXPECT_EQ(published().size(), directories.size());
    }
}

INSTANTIATE_TEST_SUITE_P(
    RawUnitsSteps, LifecycleMatrixTest,
    testing::Combine(
        testing::Values(
            LifecycleCase{"raw", "idle", 0, 0, 0, 0}, LifecycleCase{"raw", "active", 4, 4, 0, 0},
            LifecycleCase{"units", "idle", 2, 0, 0, 0},
            LifecycleCase{"units", "active", 2, 0, 0, 0},
            LifecycleCase{"units", "complete", 3, 3, 0, 0},
            LifecycleCase{"units", "prefix", 4, 3, 0, 0},
            LifecycleCase{"steps", "idle", 2, 0, 0, 0},
            LifecycleCase{"steps", "active", 2, 0, 0, 0},
            LifecycleCase{"steps", "terminal", 3, 3, 1, 0},
            LifecycleCase{"steps", "final", 4, 4, 0, 1},
            LifecycleCase{"steps", "prefix", 4, 3, 1, 0}),
        testing::Values(0U, 1U, 2U)));

TEST_F(PipelineControllerTest, LateSoftAdvisoryRetainsNativeOwnerAndReservationUntilReturn) {
    const auto release = root_ / "source-release";
    const auto entered = root_ / "soft-entered";
    const auto returned = root_ / "soft-release";
    auto options = make_options(
        61, 1,
        "{\"trace_native\":true,\"event_log\":\"" + (root_ / "events").string() +
            "\",\"soft_entered_path\":\"" + entered.string() + "\",\"soft_release_path\":\"" +
            returned.string() + "\"}",
        "{\"mode\":\"scripted\",\"streams\":[\"first\",\"second\"],\"record_limit\":1,"
        "\"payload_bytes\":4,\"period_us\":1000,\"script_release_path\":\"" +
            release.string() + "\"}");
    options.native_timeout = 40ms;
    options.definition.segment_policy.targets = rodaq::LimitTargets::physical_bytes(1).value();
    auto made = pipeline::PipelineController::create(std::move(options));
    ASSERT_TRUE(made.ok());
    auto controller = std::move(made.value());
    struct ReleaseGuard {
        fs::path release;
        std::shared_ptr<pipeline::PipelineController> controller;
        ~ReleaseGuard() {
            std::ofstream(release).put('1');
            (void)controller->close_admission(7);
            auto drained = controller->drain(soon());
            (void)controller->cleanup(soon());
        }
    } guard{returned, controller};
    auto prepared = controller->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth{
        rodaq::test::manifest_identity().task_id,
        1,
        prepared.value().instance_id,
        7,
        prepared.value().prepared_monotonic,
        prepared.value().prepared_monotonic,
        0};
    ASSERT_EQ(controller->open_admission(auth), pipeline::GateOpenResult::Opened);
    // No opened native Segment, therefore no advisory, even at a future target.
    ASSERT_TRUE(controller->maintenance(std::numeric_limits<std::uint64_t>::max()).ok());
    ASSERT_TRUE(lane_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    EXPECT_FALSE(fs::exists(entered));
    std::ofstream(release).put('1');
    ASSERT_TRUE(wait_until([&] { return controller->snapshot().value().records.consumed == 1; }));
    ASSERT_TRUE(controller->maintenance(std::numeric_limits<std::uint64_t>::max()).ok());
    ASSERT_TRUE(wait_until([&] { return fs::exists(entered); }));
    const auto held = capacity_->snapshot();
    ASSERT_EQ(held.segment_slots, 1U);
    ASSERT_TRUE(controller->close_admission(7, RODAQ_SEAL_REASON_STOP).ok());
    auto timed_out =
        controller->drain(plugin::Deadline::after(20ms).value(), RODAQ_SEAL_REASON_STOP, {});
    EXPECT_EQ(timed_out.status().code(), StatusCode::DeadlineExceeded);
    EXPECT_EQ(capacity_->snapshot().segment_slots, held.segment_slots);
    EXPECT_EQ(
        lane_->wait_idle(std::chrono::steady_clock::now() + 60ms).status().code(),
        StatusCode::DeadlineExceeded);
    EXPECT_FALSE(controller->snapshot().value().quiescence.settled);
    const auto before = read_file_bytes(root_ / "events");
    const auto log = std::string(before.begin(), before.end());
    EXPECT_EQ(log.find("soft return"), std::string::npos);
    EXPECT_EQ(log.find("seal enter"), std::string::npos);
    EXPECT_EQ(log.find("abort enter"), std::string::npos);
    std::ofstream(returned).put('1');
    ASSERT_TRUE(lane_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    auto drained = controller->drain(soon(), RODAQ_SEAL_REASON_STOP, {});
    EXPECT_FALSE(drained.ok());
    ASSERT_TRUE(controller->cleanup(soon()).ok());
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);
    EXPECT_EQ(catalog_->snapshot().visible, 0U);
    const auto bytes = read_file_bytes(root_ / "events");
    const auto after = std::string(bytes.begin(), bytes.end());
    EXPECT_LT(after.find("soft return\n"), after.find("abort enter\n"));
    EXPECT_EQ(after.find("soft enter\n", after.find("soft enter\n") + 1), std::string::npos);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "61"));
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "61.tmp"));
}

TEST_F(LifecycleProfileTest, HardCutFinalizesActiveUnitWithoutDeletingCompletedPrefix) {
    start("units", 8, false, "\"unit_end_tag\":3", 5);
    ASSERT_TRUE(composition_);
    begin();
    release(3);
    begin("next-unit");
    release(8);
    auto stop = tasks().stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    const auto result = terminal(stop.value());
    ASSERT_EQ(result.state, rodaq::OperationState::Succeeded) << result.diagnostic;
    const auto directories = published();
    ASSERT_EQ(directories.size(), 1U);
    const auto records = read_fake_records(directories[0] / "records.fake");
    ASSERT_EQ(records.size(), 3U);
    for (unsigned i = 0; i < 3; ++i) {
        EXPECT_EQ(records[i].payload[0], i + 1);
    }
    const auto metadata =
        nlohmann::json::parse(read_file_bytes(directories[0] / "unit-facts.json"));
    EXPECT_EQ(metadata.at("completed_units"), 1);
    EXPECT_EQ(metadata.at("discarded_units"), 1);
    EXPECT_EQ(events().find("soft enter"), std::string::npos);
    EXPECT_EQ(events().find("abort enter"), std::string::npos);
    EXPECT_NE(events().find("domain discard\nseal return 0\n"), std::string::npos);
}

TEST_F(LifecycleProfileTest, TaskPipelinesKeepIndependentRetentionAndRemovedPipelineData) {
    auto options = composition_options();
    options.settings.native_timeout = 2s;
    // Two Pipelines may each hold predecessor + successor reservations.
    // Four 1,065,536-byte envelopes must fit independently of Commit timing.
    auto capacity_policy = options.capacity->policy().value();
    capacity_policy.max_managed_bytes = 20000000;
    capacity_policy.max_commit_bytes = 8000000;
    options.capacity = std::make_shared<data::VolumeCapacity>(
        data::VolumeCapacity::create(capacity_policy).value());
    options.settings.profiles[0].storage.max_segment_records = 1;
    options.settings.profiles[0].storage.max_batch_records = 1;
    auto made = rodaq::daq::Composition::create(std::move(options));
    ASSERT_TRUE(made.ok());
    composition_ = std::move(made.value());
    const auto source =
        "{\"mode\":\"scripted\",\"streams\":[\"first\",\"second\"],"
        "\"record_limit\":4,\"payload_bytes\":4,\"period_us\":10000,"
        "\"script_release_path\":\"" +
        (root_ / "source-release").string() + "\"}";
    rodaq::TaskConfig config;
    for (unsigned i = 0; i < 2; ++i) {
        auto definition = make_options(7, 1, "{}", source).definition;
        definition.pipeline_id = 0;
        for (auto& stream : definition.streams) {
            stream.stream_id = 0;
        }
        definition.segment_policy.mode = rodaq::SegmentMode::BoundaryOnly;
        definition.segment_policy.targets = {};
        if (i == 0) {
            definition.retention_policy.mode = rodaq::RetentionMode::Rolling;
            definition.retention_policy.targets = rodaq::LimitTargets::both(1ms, 1).value();
        }
        config.pipelines.push_back(definition);
    }
    auto created = tasks().create_task(config, {"create"});
    ASSERT_TRUE(created.ok());
    task_ = created.value();
    const auto active = tasks().get_active_config(task_).value();
    auto started = tasks().start(task_, {"start"}, {});
    ASSERT_TRUE(started.ok());
    ASSERT_EQ(terminal(started.value()).state, rodaq::OperationState::Succeeded);
    touch("source-release");
    ASSERT_TRUE(wait_until([&] {
        (void)composition_->observe();
        const auto runtime = tasks().get_runtime_snapshot(task_).value();
        return std::all_of(runtime.pipelines.begin(), runtime.pipelines.end(), [](const auto& row) {
            return row.facts && row.facts->accepted_records == 4;
        });
    }));
    auto stop = tasks().stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    const auto stopped = terminal(stop.value());
    ASSERT_EQ(stopped.state, rodaq::OperationState::Succeeded)
        << static_cast<int>(stopped.status_code)
        << " impact=" << static_cast<int>(stopped.data_impact) << " " << stopped.diagnostic;
    rodaq::DataQuery query;
    ASSERT_TRUE(query.set_task_id(task_).ok());
    ASSERT_TRUE(wait_until([&] {
        (void)composition_->observe();
        return composition_->data().query_data(query).value().items.size() == 5;
    }));
    ASSERT_TRUE(rodaq::TaskServiceContractAccess::wait_maintenance(tasks(), task_).ok());
    unsigned rolling = 0;
    std::vector<unsigned> kept;
    for (const auto& directory : published()) {
        const auto manifest_bytes = read_file_bytes(directory / "manifest.json");
        const auto manifest =
            data::decode_manifest(std::string(manifest_bytes.begin(), manifest_bytes.end()), {});
        ASSERT_TRUE(manifest.ok());
        const auto records = read_fake_records(directory / "records.fake");
        ASSERT_EQ(records.size(), 1U);
        if (manifest.value().identity.pipeline_id == active.pipelines[0].pipeline_id) {
            ++rolling;
            EXPECT_EQ(records[0].payload[0], 4U);
        } else {
            EXPECT_EQ(manifest.value().identity.pipeline_id, active.pipelines[1].pipeline_id);
            kept.push_back(records[0].payload[0]);
        }
    }
    EXPECT_EQ(rolling, 1U);
    std::sort(kept.begin(), kept.end());
    EXPECT_EQ(kept, (std::vector<unsigned>{1, 2, 3, 4}));
    std::vector<std::pair<fs::path, std::vector<std::uint8_t>>> files;
    for (const auto& entry : fs::recursive_directory_iterator(volume_->data_directory())) {
        if (entry.is_regular_file()) {
            files.emplace_back(entry.path(), read_file_bytes(entry.path()));
        }
    }
    auto replacement = active;
    replacement.pipelines.pop_back();
    auto configured = tasks().configure(task_, replacement, {"remove-keep-all"}, {});
    ASSERT_TRUE(configured.ok()) << configured.status().message();
    EXPECT_EQ(terminal(configured.value()).state, rodaq::OperationState::Succeeded);
    ASSERT_TRUE(composition_->observe().ok());
    ASSERT_TRUE(rodaq::TaskServiceContractAccess::wait_maintenance(tasks(), task_).ok());
    EXPECT_EQ(composition_->data().query_data(query).value().items.size(), 5U);
    for (const auto& file : files) {
        EXPECT_EQ(read_file_bytes(file.first), file.second);
    }
}

TEST_F(LifecycleProfileTest, BackgroundCloseRetryPreservesAcceptedPauseReasonAndFirstTerminal) {
    start("raw", 4);
    ASSERT_TRUE(composition_);
    release(4);
    const auto cleanup = rodaq::TaskServiceContractAccess::cleanup_lane(tasks());
    std::promise<void> unblock;
    const auto released = unblock.get_future().share();
    struct ReleaseWorkers {
        std::promise<void>& unblock;
        bool released{false};
        ~ReleaseWorkers() {
            if (!released) {
                unblock.set_value();
            }
        }
    } release_workers{unblock};
    const auto limits = cleanup->snapshot();
    for (std::size_t i = 0; i < limits.worker_count; ++i) {
        auto blocker = std::make_shared<Blocker>();
        blocker->release = released;
        auto entered = blocker->entered.get_future();
        ASSERT_TRUE(cleanup->submit(blocker).ok());
        ASSERT_EQ(entered.wait_for(1s), std::future_status::ready);
    }
    for (std::size_t i = 0; i < limits.capacity; ++i) {
        auto blocker = std::make_shared<Blocker>();
        blocker->release = released;
        ASSERT_TRUE(cleanup->submit(blocker).ok());
    }
    auto pause = tasks().pause(task_, {"pause"}, {});
    ASSERT_TRUE(pause.ok());
    const auto first = tasks().get_operation(task_, pause.value()).value();
    ASSERT_EQ(first.state, rodaq::OperationState::Failed);
    EXPECT_EQ(first.status_code, StatusCode::ResourceExhausted);
    EXPECT_EQ(events().find("seal enter"), std::string::npos);
    unblock.set_value();
    release_workers.released = true;
    ASSERT_TRUE(cleanup->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    // Observation now owns the retry. No user Operation is created or rewritten.
    ASSERT_TRUE(wait_until([&] {
        (void)composition_->observe();
        return tasks().get_task(task_).value().execution_condition ==
               rodaq::ExecutionCondition::Idle;
    }));
    const auto log = events();
    EXPECT_NE(
        log.find("seal enter " + std::to_string(RODAQ_SEAL_REASON_PAUSE) + "\n"),
        std::string::npos);
    EXPECT_EQ(
        log.find("seal enter " + std::to_string(RODAQ_SEAL_REASON_SHUTDOWN) + "\n"),
        std::string::npos);
    EXPECT_EQ(tasks().get_task(task_).value().desired_state, rodaq::DesiredState::Paused);
    const auto final = tasks().get_operation(task_, pause.value()).value();
    EXPECT_EQ(final.state, first.state);
    EXPECT_EQ(final.status_code, first.status_code);
    EXPECT_EQ(final.control_generation, first.control_generation);
    const auto directories = published();
    ASSERT_EQ(directories.size(), 1U);
    ASSERT_EQ(read_fake_records(directories[0] / "records.fake").size(), 4U);
}

// Native legal prefix is a mandatory Segment cut even with no retained suffix.
// Matrix input and expected physical placement do not depend on runtime counters.
class NativeLegalCutTest
: public PipelineControllerTest,
  public testing::WithParamInterface<std::tuple<unsigned, bool, unsigned>> {
protected:
    void TearDown() override {
        if (controller_) {
            (void)controller_->close_admission(7);
            for (unsigned i = 0; i < 8; ++i) {
                auto drained = controller_->drain(
                    soon(), RODAQ_SEAL_REASON_STOP,
                    [&]() -> rodaq::Result<std::uint64_t> { return next_id_++; });
                if (!drained.ok() || !drained.value()) {
                    break;
                }
                const auto work = drained.value()->work_id;
                const auto id = drained.value()->segment_id;
                (void)catalog_->commit(std::move(*drained.value()));
                (void)controller_->acknowledge_data(work, id);
            }
            EXPECT_TRUE(controller_->cleanup(soon()).ok());
        }
        controller_.reset();
        if (const auto* archive = std::getenv("RODAQ_LEGAL_CUT_ARTIFACT_ROOT")) {
            const auto [shape, automatic, ending] = GetParam();
            const auto name = std::to_string(shape) + "_" + std::to_string(automatic) + "_" +
                              std::to_string(ending);
            const auto destination = fs::path(archive) / name;
            fs::create_directories(destination);
            fs::copy(root_ / "volume", destination / "volume", fs::copy_options::recursive);
            if (fs::exists(root_ / "events")) {
                fs::copy_file(root_ / "events", destination / "events");
            }
        }
        PipelineControllerTest::TearDown();
    }

    void commit(rodaq::Result<std::optional<data::SealedSegment>>& handoff) {
        ASSERT_TRUE(handoff.ok()) << handoff.status().message();
        ASSERT_TRUE(handoff.value());
        const auto work = handoff.value()->work_id;
        const auto id = handoff.value()->segment_id;
        ASSERT_TRUE(catalog_->commit(std::move(*handoff.value())).ok());
        ASSERT_TRUE(controller_->acknowledge_data(work, id).ok());
    }

    void touch(unsigned count) {
        std::ofstream(root_ / "source-release").put('1');
        for (unsigned i = 1; i <= count; ++i) {
            std::ofstream(root_ / ("source-release." + std::to_string(i))).put('1');
        }
    }

    void wait_accepted(unsigned count) {
        ASSERT_TRUE(wait_until([&] {
            auto snap = controller_->snapshot();
            return snap.ok() && snap.value().gate.accepted_records == count &&
                   snap.value().quiescence.callbacks == 0;
        }));
    }

    std::shared_ptr<pipeline::PipelineController> controller_;
    std::uint64_t next_id_{72};
};

TEST_P(NativeLegalCutTest, PrefixCutCannotBeCrossedByFreshWakeControlOrTerminalDrain) {
    const auto [shape, automatic, ending] = GetParam();
    // shape: K=0 after one real record; K=1/N=3; K=N=1; K=N=3.
    const unsigned initial = shape == 2 ? 1 : 3;
    const unsigned old_records = shape == 3 ? 3 : 1;
    const bool no_later_input = ending >= 6;
    const unsigned total = initial + (no_later_input ? 0 : 1);
    const bool limited = ending == 4 || ending == 5;
    const auto mode =
        shape == 0 ? "legal_k0_once" : (shape == 1 ? "legal_partial_once" : "legal_full_once");
    const auto storage = "{\"mode\":\"" + std::string(mode) +
                         "\",\"prefix\":1,\"boundary_mode\":\"continued\",\"trace_native\":true,"
                         "\"event_log\":\"" +
                         (root_ / "events").string() + "\"}";
    const auto source =
        "{\"mode\":\"scripted\",\"streams\":[\"first\",\"second\"],"
        "\"record_limit\":" +
        std::to_string(total) +
        ",\"script_per_record\":true,\"payload_bytes\":4,\"period_us\":1000,"
        "\"script_release_path\":\"" +
        (root_ / "source-release").string() + "\"}";
    auto options = make_options(71, 1, storage, source);
    options.envelope.max_batch_records = 3;
    if (!automatic) {
        options.definition.segment_policy.mode = rodaq::SegmentMode::BoundaryOnly;
        options.definition.segment_policy.targets = {};
    }
    if (limited) {
        auto policy = capacity_->policy().value();
        policy.max_segments = 1;
        policy.max_commit_slots = 1;
        capacity_ =
            std::make_shared<data::VolumeCapacity>(data::VolumeCapacity::create(policy).value());
        auto probe = capacity_->begin_space_sample(100).value();
        ASSERT_TRUE(capacity_->finish_space_sample(probe, 10000000, 100).ok());
        options.capacity = capacity_;
        // Catalog must account for the same actual capacity owner.
        data::CatalogOptions catalog_options;
        catalog_options.volume = volume_;
        catalog_options.capacity = capacity_;
        catalog_options.max_data = 32;
        catalog_ = data::DataCatalog::create(catalog_options).value();
        ASSERT_TRUE(catalog_->startup_scan().ok());
    }
    auto made = pipeline::PipelineController::create(std::move(options));
    ASSERT_TRUE(made.ok());
    controller_ = std::move(made.value());
    auto prepared = controller_->prepare(soon());
    ASSERT_TRUE(prepared.ok());
    pipeline::OpenAuthorization auth{
        rodaq::test::manifest_identity().task_id,
        1,
        prepared.value().instance_id,
        7,
        prepared.value().prepared_monotonic,
        prepared.value().prepared_monotonic,
        0};
    ASSERT_EQ(controller_->open_admission(auth), pipeline::GateOpenResult::Opened);
    if (shape == 0) {
        touch(1);
        ASSERT_TRUE(
            wait_until([&] { return controller_->snapshot().value().records.consumed == 1; }));
    }
    // Hold the real Writer lane so the finite initial prefix reaches one batch.
    std::promise<void> unblock;
    auto blocker = std::make_shared<Blocker>();
    blocker->release = unblock.get_future().share();
    auto entered = blocker->entered.get_future();
    struct ReleaseGuard {
        std::promise<void>& unblock;
        bool done{false};
        ~ReleaseGuard() {
            if (!done) {
                unblock.set_value();
            }
        }
    } release_guard{unblock};
    ASSERT_TRUE(lane_->submit(blocker).ok());
    ASSERT_EQ(entered.wait_for(1s), std::future_status::ready);
    touch(initial);
    wait_accepted(initial);
    unblock.set_value();
    release_guard.done = true;
    ASSERT_TRUE(lane_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    ASSERT_TRUE(controller_->input_cut_required());
    ASSERT_TRUE(controller_->rotation_due(0).value());
    EXPECT_EQ(controller_->snapshot().value().records.consumed, old_records);

    if (!no_later_input) {
        auto reply = std::make_shared<pipeline::ControlReply<pipeline::BoundaryControlOutcome>>();
        pipeline::BoundaryControlItem control;
        control.action = RODAQ_BOUNDARY_BEGIN_UNIT;
        control.deadline = plugin::Deadline::infinite();
        control.generation = 7;
        control.reply = reply;
        control.publish = [](data::SealedSegment) -> rodaq::Result<rodaq::DataId> {
            return rodaq::Status(StatusCode::Internal, "CONTINUED cannot publish");
        };
        auto slot = controller_->reserve_boundary_control();
        ASSERT_TRUE(slot.ok());
        ASSERT_TRUE(
            controller_->publish_boundary(std::move(slot.value()), std::move(control)).ok());
        touch(total);
        wait_accepted(total);
        ASSERT_TRUE(lane_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
        EXPECT_FALSE(reply->dispatched());
        EXPECT_FALSE(reply->settled());
        EXPECT_EQ(controller_->snapshot().value().records.consumed, old_records);
        EXPECT_TRUE(controller_->input_cut_required());
        const auto event_bytes = read_file_bytes(root_ / "events");
        EXPECT_EQ(
            std::string(event_bytes.begin(), event_bytes.end()).find("boundary enter"),
            std::string::npos);
    }
    if (ending == 0 || ending == 4) {
        auto rotated = controller_->rotate(
            next_id_++, soon(), pipeline::PipelineController::RotationTrigger::Scheduled);
        commit(rotated);
    }
    const auto reason =
        (ending == 1 || ending == 6)
            ? RODAQ_SEAL_REASON_PAUSE
            : ((ending == 3 || ending == 8) ? RODAQ_SEAL_REASON_SHUTDOWN : RODAQ_SEAL_REASON_STOP);
    ASSERT_TRUE(controller_->close_admission(7, reason).ok());
    unsigned allocations = 0;
    for (unsigned i = 0; i < 8; ++i) {
        auto drained = controller_->drain(soon(), reason, [&]() -> rodaq::Result<std::uint64_t> {
            ++allocations;
            return next_id_++;
        });
        if (!drained.ok()) {
            ASSERT_TRUE(limited) << drained.status().message();
            EXPECT_EQ(drained.status().code(), StatusCode::ResourceExhausted);
            break;
        }
        if (!drained.value()) {
            break;
        }
        commit(drained);
    }
    ASSERT_TRUE(controller_->cleanup(soon()).ok());
    const auto first = read_fake_records(volume_->data_directory() / "71/records.fake");
    ASSERT_EQ(first.size(), old_records);
    for (unsigned i = 0; i < old_records; ++i) {
        EXPECT_EQ(first[i].payload[0], i + 1);
    }
    const auto snap = controller_->snapshot().value();
    EXPECT_TRUE(snap.quiescence.settled);
    EXPECT_EQ(snap.records.unknown, 0U);
    EXPECT_EQ(snap.records.consumed, limited ? old_records : total);
    EXPECT_EQ(snap.records.known_unconsumed, limited ? total - old_records : 0U);
    EXPECT_EQ(capacity_->snapshot().segment_slots, 0U);
    EXPECT_EQ(capacity_->snapshot().commit_slots, 0U);
    const bool single_segment = no_later_input && shape >= 2;
    EXPECT_EQ(
        capacity_->snapshot().data_slots,
        limited || single_segment ? 1U : (shape == 0 && !no_later_input ? 3U : 2U));
    if (single_segment) {
        EXPECT_EQ(allocations, 0U);
    }
    if (!limited && !single_segment) {
        const auto rest = read_fake_records(volume_->data_directory() / "72/records.fake");
        // legal_k0_once is once per Segment: after the retained 2/3 prefix,
        // Record 4 establishes a second real K=0 cut on Segment 72.
        ASSERT_EQ(rest.size(), shape == 0 && !no_later_input ? 2U : total - old_records);
        for (unsigned i = 0; i < rest.size(); ++i) {
            EXPECT_EQ(rest[i].payload[0], old_records + i + 1);
        }
        if (shape == 0 && !no_later_input) {
            const auto last = read_fake_records(volume_->data_directory() / "73/records.fake");
            ASSERT_EQ(last.size(), 1U);
            EXPECT_EQ(last[0].payload[0], 4U);
        }
    }
    const auto final_bytes = read_file_bytes(root_ / "events");
    const auto events = std::string(final_bytes.begin(), final_bytes.end());
    const auto seal = events.find("seal return 0\n");
    const auto boundary = events.find("boundary enter");
    if (boundary != std::string::npos) {
        EXPECT_LT(seal, boundary);
    }
    EXPECT_EQ(events.find("abort enter"), std::string::npos);
}

INSTANTIATE_TEST_SUITE_P(
    LegalPrefix, NativeLegalCutTest,
    testing::Combine(
        testing::Values(0U, 1U, 2U, 3U), testing::Bool(),
        testing::Values(0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U)));

TEST_F(LifecycleProfileTest, DeleteDataTypedReplayLeaseBarrierAndActualRemoval) {
    start("raw", 4);
    ASSERT_TRUE(composition_);
    release(4);
    auto stop = tasks().stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    ASSERT_EQ(terminal(stop.value()).state, rodaq::OperationState::Succeeded);
    rodaq::DataQuery query;
    ASSERT_TRUE(query.set_task_id(task_).ok());
    const auto page = composition_->data().query_data(query).value();
    ASSERT_EQ(page.items.size(), 1U);
    const auto id = page.items[0].data_id;
    const auto directory = volume_->data_directory() / std::to_string(id.value);
    ASSERT_TRUE(fs::exists(directory / "records.fake"));
    ASSERT_EQ(read_fake_records(directory / "records.fake").size(), 4U);
    const auto original = read_file_bytes(directory / "records.fake");
    const auto charge = capacity_->snapshot().actual_bytes;
    EXPECT_GT(charge, 0U);
    auto tree = composition_->data().acquire_tree_read(id);
    ASSERT_TRUE(tree.ok());
    auto child = tree.value().open_file({1});
    ASSERT_TRUE(child.ok());
    tree = rodaq::Status(StatusCode::Unavailable, "release parent");
    auto busy = tasks().delete_data(task_, id, {"busy"}, {});
    ASSERT_TRUE(busy.ok());
    const auto rejected = terminal(busy.value());
    EXPECT_EQ(rejected.state, rodaq::OperationState::Failed);
    EXPECT_EQ(rejected.status_code, StatusCode::Conflict);
    EXPECT_EQ(rejected.delete_target, id);
    EXPECT_EQ(read_file_bytes(directory / "records.fake"), original);
    EXPECT_EQ(capacity_->snapshot().actual_bytes, charge);
    // Delete must not cancel an active user read, even after parent destruction.
    std::array<std::byte, 8> buffer{};
    EXPECT_TRUE(child.value().read_at(0, {buffer.data(), buffer.size()}).ok());
    child = rodaq::Status(StatusCode::Unavailable, "release last child");
    const auto generation = tasks().get_task(task_).value().control_generation;
    auto remove = tasks().delete_data(task_, id, {"remove"}, {true, generation});
    ASSERT_TRUE(remove.ok());
    const auto result = terminal(remove.value());
    EXPECT_EQ(result.state, rodaq::OperationState::Succeeded);
    EXPECT_EQ(result.delete_target, id);
    EXPECT_FALSE(fs::exists(directory));
    EXPECT_EQ(capacity_->snapshot().actual_bytes, 0U);
    EXPECT_TRUE(composition_->data().query_data(query).value().items.empty());
    EXPECT_EQ(
        tasks().delete_data(task_, id, {"remove"}, {true, generation}).value(), remove.value());
    EXPECT_EQ(
        tasks().delete_data(task_, {id.value + 1}, {"remove"}, {true, generation}).status().code(),
        StatusCode::Conflict);
    EXPECT_EQ(tasks().get_task(task_).value().desired_state, rodaq::DesiredState::Stopped);
}

TEST_F(LifecycleProfileTest, DeleteTimeoutKeepsActualOwnerChargeAndFirstTerminal) {
    std::atomic<bool> entered{false};
    std::atomic<bool> released{false};
    struct ReleaseGuard {
        std::atomic<bool>& value;
        ~ReleaseGuard() { value.store(true); }
    } guard{released};
    start("raw", 4, false, {}, 1000, 200ms, [&](data::DeleteStep step) {
        if (step == data::DeleteStep::RemoveTree) {
            entered.store(true);
            while (!released.load()) {
                std::this_thread::sleep_for(1ms);
            }
        }
        return 0;
    });
    ASSERT_TRUE(composition_);
    release(4);
    auto stop = tasks().stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    ASSERT_EQ(terminal(stop.value()).state, rodaq::OperationState::Succeeded);
    rodaq::DataQuery query;
    ASSERT_TRUE(query.set_task_id(task_).ok());
    const auto id = composition_->data().query_data(query).value().items[0].data_id;
    const auto charge = capacity_->snapshot().actual_bytes;
    auto remove = tasks().delete_data(task_, id, {"late-delete"}, {});
    ASSERT_TRUE(remove.ok());
    ASSERT_TRUE(wait_until([&] { return entered.load(); }));
    const auto timed_out = terminal(remove.value());
    EXPECT_EQ(timed_out.state, rodaq::OperationState::Failed);
    EXPECT_EQ(timed_out.status_code, StatusCode::DeadlineExceeded);
    EXPECT_EQ(capacity_->snapshot().actual_bytes, charge);
    EXPECT_TRUE(fs::exists(volume_->data_directory() / (std::to_string(id.value) + ".deleting")));
    EXPECT_EQ(
        tasks().start(task_, {"start-while-deleting"}, {}).status().code(), StatusCode::Conflict);
    const auto config = tasks().get_active_config(task_).value();
    EXPECT_EQ(
        tasks().configure(task_, config, {"configure-while-deleting"}, {}).status().code(),
        StatusCode::InvalidState);
    EXPECT_EQ(tasks().delete_data(task_, id, {"late-delete"}, {}).value(), remove.value());
    const auto later_generation = tasks().get_task(task_).value().control_generation;
    EXPECT_EQ(
        tasks().stop(task_, {"stop-after-delete-timeout"}, {}).status().code(),
        StatusCode::InvalidState);
    EXPECT_EQ(
        tasks().reset(task_, {"reset-while-delete-owner-alive"}, {}).status().code(),
        StatusCode::Conflict);
    EXPECT_EQ(
        tasks().retire(task_, {"retire-while-delete-owner-alive"}, {}).status().code(),
        StatusCode::Conflict);
    EXPECT_EQ(
        tasks().delete_data(task_, id, {"second-while-delete-owner-alive"}, {}).status().code(),
        StatusCode::InvalidState);
    released.store(true);
    ASSERT_TRUE(wait_until([&] { return capacity_->snapshot().actual_bytes == 0; }));
    const auto after = tasks().get_operation(task_, remove.value()).value();
    EXPECT_EQ(after.state, timed_out.state);
    EXPECT_EQ(after.status_code, timed_out.status_code);
    EXPECT_EQ(tasks().get_task(task_).value().control_generation, later_generation);
    EXPECT_EQ(tasks().get_task(task_).value().current_operation->operation_id, remove.value());
    EXPECT_FALSE(fs::exists(volume_->data_directory() / (std::to_string(id.value) + ".deleting")));
    ASSERT_TRUE(rodaq::TaskServiceContractAccess::cleanup_lane(tasks())
                    ->wait_idle(std::chrono::steady_clock::now() + 2s)
                    .ok());
    auto next_config = config;
    next_config.name = "configured-after-late-delete-return";
    ASSERT_TRUE(tasks().configure(task_, next_config, {"configure-after-return"}, {}).ok());
    const auto historical = tasks().get_operation(task_, remove.value()).value();
    EXPECT_EQ(historical.state, timed_out.state);
    EXPECT_EQ(historical.status_code, timed_out.status_code);
    EXPECT_EQ(historical.terminal_at, timed_out.terminal_at);
    EXPECT_EQ(tasks().delete_data(task_, id, {"late-delete"}, {}).value(), remove.value());
}

TEST_F(LifecycleProfileTest, DeletePreRenameFailureRetainsTargetWithoutAutomaticRetry) {
    std::atomic<unsigned> renames{0};
    start("raw", 4, false, {}, 1000, 2s, [&](data::DeleteStep step) {
        if (step == data::DeleteStep::RenameToDeleting) {
            ++renames;
            return EACCES;
        }
        return 0;
    });
    ASSERT_TRUE(composition_);
    release(4);
    auto stop = tasks().stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    ASSERT_EQ(terminal(stop.value()).state, rodaq::OperationState::Succeeded);
    rodaq::DataQuery query;
    ASSERT_TRUE(query.set_task_id(task_).ok());
    const auto id = composition_->data().query_data(query).value().items[0].data_id;
    const auto directory = volume_->data_directory() / std::to_string(id.value);
    const auto bytes = read_file_bytes(directory / "records.fake");
    ASSERT_FALSE(bytes.empty());
    const auto charge = capacity_->snapshot().actual_bytes;
    auto remove = tasks().delete_data(task_, id, {"reject"}, {});
    ASSERT_TRUE(remove.ok());
    const auto failed = terminal(remove.value());
    EXPECT_EQ(failed.state, rodaq::OperationState::Failed);
    EXPECT_NE(failed.diagnostic.find("target retained"), std::string::npos);
    const auto later = std::chrono::steady_clock::now() + 1100ms;
    while (std::chrono::steady_clock::now() < later) {
        ASSERT_TRUE(composition_->observe().ok());
        std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(rodaq::TaskServiceContractAccess::wait_maintenance(tasks(), task_).ok());
    EXPECT_EQ(renames.load(), 1U);
    EXPECT_EQ(read_file_bytes(directory / "records.fake"), bytes);
    EXPECT_EQ(capacity_->snapshot().actual_bytes, charge);
    EXPECT_TRUE(composition_->data().get_data(id).ok());
}

TEST_F(LifecycleProfileTest, DeletePostRenameFailureRetriesCleanupWithoutChangingFailedOperation) {
    std::atomic<bool> fail_sync{true};
    start("raw", 4, false, {}, 1000, 2s, [&](data::DeleteStep step) {
        return step == data::DeleteStep::SyncParent && fail_sync.load() ? EIO : 0;
    });
    ASSERT_TRUE(composition_);
    release(4);
    auto stop = tasks().stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    ASSERT_EQ(terminal(stop.value()).state, rodaq::OperationState::Succeeded);
    rodaq::DataQuery query;
    ASSERT_TRUE(query.set_task_id(task_).ok());
    const auto id = composition_->data().query_data(query).value().items[0].data_id;
    const auto charge = capacity_->snapshot().actual_bytes;
    auto remove = tasks().delete_data(task_, id, {"failed-sync"}, {});
    ASSERT_TRUE(remove.ok());
    const auto failed = terminal(remove.value());
    EXPECT_EQ(failed.state, rodaq::OperationState::Failed);
    EXPECT_NE(failed.diagnostic.find("cleanup pending"), std::string::npos);
    EXPECT_EQ(capacity_->snapshot().actual_bytes, charge);
    EXPECT_FALSE(composition_->data().get_data(id).ok());
    fail_sync.store(false);
    ASSERT_TRUE(wait_until([&] {
        (void)composition_->observe();
        return capacity_->snapshot().actual_bytes == 0;
    }));
    EXPECT_EQ(tasks().get_operation(task_, remove.value()).value().state, failed.state);
    EXPECT_EQ(tasks().get_operation(task_, remove.value()).value().status_code, failed.status_code);
}

TEST_F(LifecycleProfileTest, DeleteAuthorizationRejectsRunningStaleAndForeignTargets) {
    start("raw", 4);
    ASSERT_TRUE(composition_);
    EXPECT_EQ(
        tasks().delete_data(task_, {1}, {"running"}, {}).status().code(), StatusCode::InvalidState);
    release(4);
    auto stop = tasks().stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    ASSERT_EQ(terminal(stop.value()).state, rodaq::OperationState::Succeeded);
    rodaq::DataQuery query;
    ASSERT_TRUE(query.set_task_id(task_).ok());
    const auto page = composition_->data().query_data(query).value();
    ASSERT_EQ(page.items.size(), 1U);
    const auto id = page.items[0].data_id;
    const auto directory = volume_->data_directory() / std::to_string(id.value);
    const auto original = read_file_bytes(directory / "records.fake");
    ASSERT_FALSE(original.empty());
    const auto charged = capacity_->snapshot().actual_bytes;
    auto config = tasks().get_active_config(task_).value();
    config.name = "foreign-owner";
    config.pipelines[0].pipeline_id = 0;
    for (auto& stream : config.pipelines[0].streams) {
        stream.stream_id = 0;
    }
    auto other = tasks().create_task(config, {"foreign-create"});
    ASSERT_TRUE(other.ok()) << other.status().message();
    auto denied = tasks().delete_data(other.value(), id, {"foreign-delete"}, {});
    ASSERT_TRUE(denied.ok());
    ASSERT_TRUE(wait_until([&] {
        (void)composition_->observe();
        return rodaq::task::is_terminal(
            tasks().get_operation(other.value(), denied.value()).value().state);
    }));
    const auto rejected = tasks().get_operation(other.value(), denied.value()).value();
    EXPECT_EQ(rejected.state, rodaq::OperationState::Failed);
    EXPECT_EQ(rejected.status_code, StatusCode::NotFound);
    const auto generation = tasks().get_task(task_).value().control_generation;
    EXPECT_EQ(
        tasks().delete_data(task_, id, {"stale"}, {true, generation - 1}).status().code(),
        StatusCode::Conflict);
    EXPECT_EQ(
        tasks().delete_data(task_, {}, {"zero"}, {}).status().code(), StatusCode::InvalidArgument);
    EXPECT_EQ(read_file_bytes(directory / "records.fake"), original);
    EXPECT_EQ(capacity_->snapshot().actual_bytes, charged);
    EXPECT_TRUE(composition_->data().get_data(id).ok());
}

TEST_F(LifecycleProfileTest, IndependentCompletedDeleteCannotBeSupersededByStart) {
    start("raw", 4);
    ASSERT_TRUE(composition_);
    release(4);
    auto stop = tasks().stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    ASSERT_EQ(terminal(stop.value()).state, rodaq::OperationState::Succeeded);
    rodaq::DataQuery query;
    ASSERT_TRUE(query.set_task_id(task_).ok());
    const auto page = composition_->data().query_data(query).value();
    ASSERT_EQ(page.items.size(), 1U);
    const auto id = page.items[0].data_id;
    const auto directory = volume_->data_directory() / std::to_string(id.value);
    ASSERT_TRUE(fs::exists(directory / "records.fake"));
    ASSERT_EQ(read_fake_records(directory / "records.fake").size(), 4U);
    ASSERT_GT(capacity_->snapshot().actual_bytes, 0U);

    auto control = rodaq::TaskServiceContractAccess::control_lane(tasks());
    auto cleanup = rodaq::TaskServiceContractAccess::cleanup_lane(tasks());
    std::promise<void> unblock;
    const auto released = unblock.get_future().share();
    struct ReleaseWorkers {
        std::promise<void>& signal;
        bool released{false};
        ~ReleaseWorkers() {
            if (!released) signal.set_value();
        }
    } guard{unblock};
    for (std::size_t i = 0; i < control->snapshot().worker_count; ++i) {
        auto blocker = std::make_shared<Blocker>();
        blocker->release = released;
        auto entered = blocker->entered.get_future();
        ASSERT_TRUE(control->submit(blocker).ok());
        ASSERT_EQ(entered.wait_for(1s), std::future_status::ready);
    }
    auto removed = tasks().delete_data(task_, id, {"delete"}, {});
    ASSERT_TRUE(removed.ok());
    ASSERT_TRUE(cleanup->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    ASSERT_FALSE(fs::exists(directory));
    ASSERT_EQ(capacity_->snapshot().actual_bytes, 0U);
    ASSERT_TRUE(composition_->data().query_data(query).value().items.empty());
    const auto before = tasks().get_operation(task_, removed.value()).value();
    auto next = tasks().start(task_, {"new-start"}, {});
    // A completed physical deletion must not be classified as Superseded just
    // because its observer was delayed. Either finish the result first, or
    // reject the competing lifecycle until its control settlement.
    if (next.ok()) {
        EXPECT_EQ(before.state, rodaq::OperationState::Succeeded);
    } else {
        EXPECT_TRUE(
            next.status().code() == StatusCode::Conflict ||
            next.status().code() == StatusCode::InvalidState);
    }
    unblock.set_value();
    guard.released = true;
    ASSERT_TRUE(control->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    const auto after = tasks().get_operation(task_, removed.value()).value();
    EXPECT_EQ(after.state, rodaq::OperationState::Succeeded);
    EXPECT_EQ(after.status_code, StatusCode::Ok);
    EXPECT_EQ(tasks().delete_data(task_, id, {"delete"}, {}).value(), removed.value());
    if (next.ok()) {
        auto stopped = tasks().stop(task_, {"stop-new"}, {});
        ASSERT_TRUE(stopped.ok());
        (void)terminal(stopped.value());
    }
}

namespace {

class DelayedDeleteSettlementTest
: public LifecycleProfileTest,
  public testing::WithParamInterface<std::tuple<unsigned, unsigned>> {};

TEST_P(DelayedDeleteSettlementTest, ActualResultIsTerminalBeforeCompetingMutation) {
    const auto [failure, mutation] = GetParam();
    start("raw", 4, false, {}, 1000, 2s, [failure](data::DeleteStep step) {
        if (failure == 1 && step == data::DeleteStep::RenameToDeleting) {
            return EACCES;
        }
        return failure == 2 && step == data::DeleteStep::RemoveTree ? EIO : 0;
    });
    ASSERT_TRUE(composition_);
    release(4);
    auto stop = tasks().stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    ASSERT_EQ(terminal(stop.value()).state, rodaq::OperationState::Succeeded);
    rodaq::DataQuery query;
    ASSERT_TRUE(query.set_task_id(task_).ok());
    const auto page = composition_->data().query_data(query).value();
    ASSERT_EQ(page.items.size(), 1U);
    const auto id = page.items[0].data_id;
    const auto directory = volume_->data_directory() / std::to_string(id.value);
    const auto deleting = volume_->data_directory() / (std::to_string(id.value) + ".deleting");
    ASSERT_EQ(read_fake_records(directory / "records.fake").size(), 4U);
    const auto original = read_file_bytes(directory / "records.fake");
    const auto charge = capacity_->snapshot().actual_bytes;
    ASSERT_GT(charge, 0U);
    auto config = tasks().get_active_config(task_).value();
    config.name = "after-actual-delete";
    const auto generation = tasks().get_task(task_).value().control_generation;
    const auto control = rodaq::TaskServiceContractAccess::control_lane(tasks());
    const auto cleanup = rodaq::TaskServiceContractAccess::cleanup_lane(tasks());
    std::promise<void> unblock;
    const auto released = unblock.get_future().share();
    struct ReleaseWorkers {
        std::promise<void>& signal;
        bool released{false};
        ~ReleaseWorkers() {
            if (!released) signal.set_value();
        }
    } guard{unblock};
    for (std::size_t i = 0; i < control->snapshot().worker_count; ++i) {
        auto blocker = std::make_shared<Blocker>();
        blocker->release = released;
        auto entered = blocker->entered.get_future();
        ASSERT_TRUE(control->submit(blocker).ok());
        ASSERT_EQ(entered.wait_for(1s), std::future_status::ready);
    }
    const auto removed = tasks().delete_data(task_, id, {"delete"}, {true, generation});
    ASSERT_TRUE(removed.ok());
    ASSERT_TRUE(cleanup->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    const auto expected =
        failure == 0 ? rodaq::OperationState::Succeeded : rodaq::OperationState::Failed;
    const auto before = tasks().get_operation(task_, removed.value()).value();
    ASSERT_EQ(before.state, expected);
    EXPECT_EQ(before.delete_target, id);
    EXPECT_EQ(before.control_generation, generation + 1);
    EXPECT_EQ(tasks().get_task(task_).value().current_operation->state, expected);
    EXPECT_EQ(fs::exists(directory), failure == 1);
    EXPECT_EQ(fs::exists(deleting), failure == 2);
    EXPECT_EQ(composition_->data().get_data(id).ok(), failure == 1);
    if (failure == 0) {
        EXPECT_EQ(capacity_->snapshot().actual_bytes, 0U);
    } else {
        EXPECT_EQ(capacity_->snapshot().actual_bytes, charge);
        EXPECT_EQ(
            read_file_bytes((failure == 1 ? directory : deleting) / "records.fake"), original);
    }
    EXPECT_EQ(
        tasks().delete_data(task_, id, {"delete"}, {true, generation}).value(), removed.value());
    EXPECT_EQ(
        tasks().delete_data(task_, {id.value + 1}, {"delete"}, {true, generation}).status().code(),
        StatusCode::Conflict);

    const auto original_entry = rodaq::TaskServiceContractAccess::retained_entry(tasks(), task_);
    std::optional<std::future<rodaq::Result<rodaq::OperationId>>> configuring;
    std::optional<rodaq::OperationId> stop_competing_start;
    rodaq::Result<rodaq::OperationId> competing = rodaq::Status(StatusCode::Internal, "not run");
    switch (mutation) {
        case 0:
            competing = tasks().start(task_, {"next"}, {});
            if (competing.ok()) {
                // This oracle covers control settlement, not successful native
                // preparation under a still-failing deletion fault. Fence the
                // new recording before unblocking its observer.
                auto stopped = tasks().stop(task_, {"stop-new"}, {});
                EXPECT_TRUE(stopped.ok());
                if (stopped.ok()) stop_competing_start = stopped.value();
            }
            break;
        case 1:
            configuring.emplace(std::async(std::launch::async, [&] {
                return tasks().configure(task_, config, {"next"}, {});
            }));
            EXPECT_TRUE(wait_until(
                [&] { return rodaq::TaskServiceContractAccess::configuring(tasks(), task_); }));
            break;
        case 2:
            competing = tasks().reset(task_, {"next"}, {});
            break;
        case 3:
            competing = tasks().retire(task_, {"next"}, {});
            break;
        case 4:
            competing = tasks().delete_data(task_, id, {"next"}, {});
            break;
    }
    // Both the copied Configure history and lifecycle supersession must already
    // see a terminal Delete, even while its original observer is still queued.
    EXPECT_EQ(tasks().get_operation(task_, removed.value()).value().state, expected);
    unblock.set_value();
    guard.released = true;
    if (configuring) {
        competing = configuring->get();
    }
    ASSERT_TRUE(competing.ok()) << competing.status().message();
    if (stop_competing_start) {
        (void)terminal(*stop_competing_start);
    }
    ASSERT_TRUE(control->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    ASSERT_TRUE(cleanup->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    if (mutation == 3 && failure == 0) {
        EXPECT_EQ(tasks().get_task(task_).status().code(), StatusCode::NotFound);
        EXPECT_FALSE(fs::exists(root_ / "composed-state/tasks" / rodaq::to_string(task_)));
    }
    std::lock_guard<std::mutex> lock(original_entry->control_mutex);
    const auto after =
        original_entry->operations.get(removed.value(), rodaq::task::control_wall_now());
    ASSERT_TRUE(after.ok());
    EXPECT_EQ(after.value().state, before.state);
    EXPECT_EQ(after.value().status_code, before.status_code);
    EXPECT_EQ(after.value().terminal_at, before.terminal_at);
    EXPECT_EQ(after.value().delete_target, id);
    const auto history =
        original_entry->operations.list(task_, {}, rodaq::task::control_wall_now());
    ASSERT_TRUE(history.ok());
    EXPECT_EQ(
        std::count_if(
            history.value().items.begin(), history.value().items.end(),
            [&](const auto& op) {
                return op.operation_id == removed.value() && op.state == expected;
            }),
        1);
}

INSTANTIATE_TEST_SUITE_P(
    DelayedObserver, DelayedDeleteSettlementTest,
    testing::Combine(testing::Values(0U, 1U, 2U), testing::Values(0U, 1U, 2U, 3U, 4U)));

class DeleteConfigureHistoryTest : public LifecycleProfileTest,
                                   public testing::WithParamInterface<bool> {};

TEST_P(DeleteConfigureHistoryTest, CopiedHistoryPreservesActualTerminalAcrossPublication) {
    const bool uncertain = GetParam();
    std::atomic<bool> arm{false};
    std::promise<void> persisted;
    auto entered = persisted.get_future();
    std::promise<void> release_store;
    auto proceed = release_store.get_future().share();
    struct ReleaseStore {
        std::promise<void>& release;
        bool done{false};
        ~ReleaseStore() {
            if (!done) release.set_value();
        }
    } store_guard{release_store};
    unsigned syncs = 0;
    start("raw", 4, false, {}, 1000, 2s, {}, [&](rodaq::persistence::FileStep step) {
        if (arm.load() && step == rodaq::persistence::FileStep::SyncDirectory && ++syncs == 2) {
            persisted.set_value();
            proceed.wait();
            return uncertain ? EIO : 0;
        }
        return 0;
    });
    ASSERT_TRUE(composition_);
    release(4);
    auto stopped = tasks().stop(task_, {"stop"}, {});
    ASSERT_TRUE(stopped.ok());
    ASSERT_EQ(terminal(stopped.value()).state, rodaq::OperationState::Succeeded);
    rodaq::DataQuery query;
    ASSERT_TRUE(query.set_task_id(task_).ok());
    const auto id = composition_->data().query_data(query).value().items[0].data_id;
    const auto directory = volume_->data_directory() / std::to_string(id.value);
    ASSERT_EQ(read_fake_records(directory / "records.fake").size(), 4U);
    const auto control = rodaq::TaskServiceContractAccess::control_lane(tasks());
    std::promise<void> release_control;
    const auto allowed = release_control.get_future().share();
    struct ReleaseControl {
        std::promise<void>& release;
        bool done{false};
        ~ReleaseControl() {
            if (!done) release.set_value();
        }
    } control_guard{release_control};
    for (std::size_t i = 0; i < control->snapshot().worker_count; ++i) {
        auto blocker = std::make_shared<Blocker>();
        blocker->release = allowed;
        auto ready = blocker->entered.get_future();
        ASSERT_TRUE(control->submit(blocker).ok());
        ASSERT_EQ(ready.wait_for(1s), std::future_status::ready);
    }
    auto removed = tasks().delete_data(task_, id, {"delete"}, {});
    ASSERT_TRUE(removed.ok());
    ASSERT_TRUE(rodaq::TaskServiceContractAccess::cleanup_lane(tasks())
                    ->wait_idle(std::chrono::steady_clock::now() + 2s)
                    .ok());
    const auto actual = tasks().get_operation(task_, removed.value()).value();
    ASSERT_EQ(actual.state, rodaq::OperationState::Succeeded);
    EXPECT_FALSE(fs::exists(directory));
    EXPECT_EQ(capacity_->snapshot().actual_bytes, 0U);
    auto config = tasks().get_active_config(task_).value();
    config.name = uncertain ? "uncertain-after-delete" : "durable-after-delete";
    arm.store(true);
    auto updating = std::async(
        std::launch::async, [&] { return tasks().configure(task_, config, {"configure"}, {}); });
    EXPECT_TRUE(
        wait_until([&] { return rodaq::TaskServiceContractAccess::configuring(tasks(), task_); }));
    EXPECT_EQ(tasks().get_operation(task_, removed.value()).value().state, actual.state);
    release_control.set_value();
    control_guard.done = true;
    const bool reached = entered.wait_for(1s) == std::future_status::ready;
    EXPECT_TRUE(reached);
    const auto during = tasks().get_operation(task_, removed.value()).value();
    EXPECT_EQ(during.state, actual.state);
    EXPECT_EQ(during.terminal_at, actual.terminal_at);
    release_store.set_value();
    // Disarm the scope guard after the synchronous native publication is released.
    store_guard.done = true;
    auto applied = updating.get();
    if (uncertain) {
        EXPECT_EQ(applied.status().code(), StatusCode::Unavailable);
    } else {
        EXPECT_TRUE(applied.ok());
    }
    ASSERT_TRUE(control->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    const auto after = tasks().get_operation(task_, removed.value()).value();
    EXPECT_EQ(after.state, actual.state);
    EXPECT_EQ(after.terminal_at, actual.terminal_at);
    EXPECT_EQ(after.status_code, StatusCode::Ok);
    EXPECT_EQ(tasks().delete_data(task_, id, {"delete"}, {}).value(), removed.value());
    const auto meta = root_ / "composed-state/tasks" / rodaq::to_string(task_) / "meta.json";
    ASSERT_TRUE(fs::exists(meta));
    const auto meta_bytes = read_file_bytes(meta);
    const auto document = nlohmann::json::parse(meta_bytes);
    const auto config_path = meta.parent_path() / "configs" /
                             (document.at("active_config_version").get<std::string>() + ".json");
    const auto persisted_config = nlohmann::json::parse(read_file_bytes(config_path));
    EXPECT_EQ(persisted_config.at("name"), config.name);
    if (uncertain) {
        EXPECT_EQ(tasks().get_active_config(task_).status().code(), StatusCode::Unavailable);
    } else {
        EXPECT_EQ(tasks().get_active_config(task_).value().name, config.name);
    }
}

INSTANTIATE_TEST_SUITE_P(Publication, DeleteConfigureHistoryTest, testing::Bool());

}  // namespace

TEST_F(LifecycleProfileTest, DeleteObserverAdmissionFailureKeepsOwnerAndTerminalUntilActualReturn) {
    std::atomic<bool> entered_delete{false};
    std::atomic<bool> release_delete{false};
    struct ReleaseDelete {
        std::atomic<bool>& release;
        ~ReleaseDelete() { release.store(true); }
    } native_guard{release_delete};
    start("raw", 4, false, {}, 1000, 2s, [&](data::DeleteStep step) {
        if (step == data::DeleteStep::RemoveTree) {
            entered_delete.store(true);
            while (!release_delete.load()) std::this_thread::sleep_for(1ms);
        }
        return 0;
    });
    ASSERT_TRUE(composition_);
    release(4);
    auto stopped = tasks().stop(task_, {"stop"}, {});
    ASSERT_TRUE(stopped.ok());
    ASSERT_EQ(terminal(stopped.value()).state, rodaq::OperationState::Succeeded);
    rodaq::DataQuery query;
    ASSERT_TRUE(query.set_task_id(task_).ok());
    const auto id = composition_->data().query_data(query).value().items[0].data_id;
    const auto directory = volume_->data_directory() / std::to_string(id.value);
    const auto deleting = volume_->data_directory() / (std::to_string(id.value) + ".deleting");
    ASSERT_EQ(read_fake_records(directory / "records.fake").size(), 4U);
    const auto original = read_file_bytes(directory / "records.fake");
    const auto charge = capacity_->snapshot().actual_bytes;
    const auto control = rodaq::TaskServiceContractAccess::control_lane(tasks());
    std::promise<void> release_control;
    const auto allowed = release_control.get_future().share();
    struct ReleaseControl {
        std::promise<void>& release;
        bool done{false};
        ~ReleaseControl() {
            if (!done) release.set_value();
        }
    } guard{release_control};
    for (std::size_t i = 0; i < control->snapshot().worker_count; ++i) {
        auto blocker = std::make_shared<Blocker>();
        blocker->release = allowed;
        auto ready = blocker->entered.get_future();
        ASSERT_TRUE(control->submit(blocker).ok());
        ASSERT_EQ(ready.wait_for(1s), std::future_status::ready);
    }
    for (std::size_t i = 0; i < control->snapshot().capacity; ++i) {
        auto blocker = std::make_shared<Blocker>();
        blocker->release = allowed;
        ASSERT_TRUE(control->submit(blocker).ok());
    }
    const auto removed = tasks().delete_data(task_, id, {"delete"}, {});
    ASSERT_TRUE(removed.ok());
    const auto failed = tasks().get_operation(task_, removed.value()).value();
    EXPECT_EQ(failed.state, rodaq::OperationState::Failed);
    EXPECT_EQ(failed.status_code, StatusCode::ResourceExhausted);
    EXPECT_EQ(failed.failure_domain, rodaq::FailureDomain::TaskControl);
    ASSERT_TRUE(wait_until([&] { return entered_delete.load(); }));
    EXPECT_EQ(capacity_->snapshot().actual_bytes, charge);
    EXPECT_FALSE(fs::exists(directory));
    EXPECT_EQ(read_file_bytes(deleting / "records.fake"), original);
    EXPECT_EQ(tasks().start(task_, {"start-busy"}, {}).status().code(), StatusCode::Conflict);
    EXPECT_EQ(tasks().reset(task_, {"reset-busy"}, {}).status().code(), StatusCode::Conflict);
    EXPECT_EQ(tasks().retire(task_, {"retire-busy"}, {}).status().code(), StatusCode::Conflict);
    EXPECT_EQ(
        tasks().delete_data(task_, id, {"second-busy"}, {}).status().code(),
        StatusCode::InvalidState);
    release_delete.store(true);
    ASSERT_TRUE(rodaq::TaskServiceContractAccess::cleanup_lane(tasks())
                    ->wait_idle(std::chrono::steady_clock::now() + 2s)
                    .ok());
    EXPECT_FALSE(fs::exists(deleting));
    EXPECT_EQ(capacity_->snapshot().actual_bytes, 0U);
    EXPECT_TRUE(composition_->data().query_data(query).value().items.empty());
    EXPECT_EQ(
        tasks().get_operation(task_, removed.value()).value().terminal_at, failed.terminal_at);
    release_control.set_value();
    guard.done = true;
    ASSERT_TRUE(control->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    auto config = tasks().get_active_config(task_).value();
    config.name = "after-observer-admission-failure";
    ASSERT_TRUE(tasks().configure(task_, config, {"configure"}, {}).ok());
    const auto after = tasks().get_operation(task_, removed.value()).value();
    EXPECT_EQ(after.state, failed.state);
    EXPECT_EQ(after.status_code, failed.status_code);
    EXPECT_EQ(after.terminal_at, failed.terminal_at);
    EXPECT_EQ(tasks().delete_data(task_, id, {"delete"}, {}).value(), removed.value());
}

TEST_F(LifecycleProfileTest, RejectedDeleteDispatchSettlesBeforeReleasingMutationAuthority) {
    start("raw", 4);
    ASSERT_TRUE(composition_);
    release(4);
    auto stop = tasks().stop(task_, {"stop"}, {});
    ASSERT_TRUE(stop.ok());
    ASSERT_EQ(terminal(stop.value()).state, rodaq::OperationState::Succeeded);
    rodaq::DataQuery query;
    ASSERT_TRUE(query.set_task_id(task_).ok());
    const auto id = composition_->data().query_data(query).value().items[0].data_id;
    const auto directory = volume_->data_directory() / std::to_string(id.value);
    const auto original = read_file_bytes(directory / "records.fake");
    ASSERT_EQ(read_fake_records(directory / "records.fake").size(), 4U);
    const auto charge = capacity_->snapshot().actual_bytes;
    ASSERT_TRUE(rodaq::TaskServiceContractAccess::cleanup_lane(tasks())
                    ->shutdown(std::chrono::steady_clock::now() + 2s)
                    .ok());
    auto remove = tasks().delete_data(task_, id, {"delete-rejected"}, {});
    ASSERT_TRUE(remove.ok());
    const auto failed = tasks().get_operation(task_, remove.value()).value();
    EXPECT_EQ(failed.state, rodaq::OperationState::Failed);
    EXPECT_EQ(failed.status_code, StatusCode::InvalidState);
    EXPECT_EQ(failed.failure_domain, rodaq::FailureDomain::TaskControl);
    EXPECT_NE(failed.diagnostic.find("not dispatched; target retained"), std::string::npos);
    EXPECT_EQ(tasks().get_task(task_).value().current_operation->state, failed.state);
    EXPECT_EQ(read_file_bytes(directory / "records.fake"), original);
    EXPECT_EQ(capacity_->snapshot().actual_bytes, charge);
    EXPECT_TRUE(composition_->data().get_data(id).ok());
    auto config = tasks().get_active_config(task_).value();
    config.name = "after-rejected-delete";
    ASSERT_TRUE(tasks().configure(task_, config, {"configure"}, {}).ok());
    const auto after = tasks().get_operation(task_, remove.value()).value();
    EXPECT_EQ(after.state, failed.state);
    EXPECT_EQ(after.terminal_at, failed.terminal_at);
    EXPECT_EQ(tasks().delete_data(task_, id, {"delete-rejected"}, {}).value(), remove.value());
}
