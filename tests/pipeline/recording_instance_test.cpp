#include "pipeline/recording_instance.hpp"
#include "execution_lane.hpp"
#include "pipeline/pipeline_writer.hpp"
#include "../data/manifest_fixture.hpp"

#include <rodaq/acquisition/interface.hpp>
#include <rodaq/plugin/instance.hpp>
#include <rodaq/plugin/library.hpp>
#include <rodaq/plugin/manager.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <optional>
#include <ostream>
#include <string>
#include <thread>

namespace {

namespace pipeline = rodaq::pipeline;
namespace data = rodaq::data;
namespace plugin = rodaq::plugin;
namespace acquisition = rodaq::acquisition;
namespace fs = std::filesystem;
using rodaq::StatusCode;
using namespace std::chrono_literals;

std::atomic<std::uint64_t> receive_mono{200};
std::atomic<std::int64_t> receive_real{1100};
std::atomic<bool> sample_failed{false};

rodaq::Result<rodaq::time::ClockSample> sample() {
    if (sample_failed.load()) {
        return rodaq::Status(StatusCode::Unavailable, {});
    }
    return rodaq::time::ClockSample{receive_mono.load(), receive_real.load(), 1};
}

plugin::Deadline soon() { return plugin::Deadline::after(2s).value(); }

class RecordingInstanceTest : public testing::Test {
protected:
    void SetUp() override {
        sample_failed = false;
        receive_mono = 200;
        receive_real = 1100;
        std::array<char, 40> pattern{};
        const std::string prefix = "/tmp/rodaq-instance-XXXXXX";
        std::copy(prefix.begin(), prefix.end(), pattern.begin());
        const auto* created = mkdtemp(pattern.data());
        ASSERT_NE(created, nullptr);
        root_ = created;
        fs::create_directory(root_ / "packages");
        fs::copy(
            RODAQ_INSTANCE_STORAGE_PACKAGE, root_ / "packages" / "storage",
            fs::copy_options::recursive);
        fs::copy(
            RODAQ_INSTANCE_ACQUISITION_PACKAGE, root_ / "packages" / "acquisition",
            fs::copy_options::recursive);
        plugin::PluginManagerOptions options;
        options.search_paths = {root_ / "packages"};
        options.max_loaded_plugins = 2;
        options.max_instances = 2;
        options.max_config_size = 4096;
        options.shutdown_timeout = 2s;
        auto manager = plugin::PluginManager::create(std::move(options));
        ASSERT_TRUE(manager.ok());
        manager_.emplace(std::move(manager.value()));
        auto storage = manager_->load("rodaq.fake.storage", "1.0.0");
        auto acquisition = manager_->load("rodaq.fake.acquisition", "1.0.0");
        ASSERT_TRUE(storage.ok());
        ASSERT_TRUE(acquisition.ok());
        storage_.emplace(std::move(storage.value()));
        acquisition_.emplace(std::move(acquisition.value()));
        fs::create_directory(root_ / "volume");
        auto volume = data::ManagedVolume::open(root_ / "volume", data::VolumeOpenMode::Initialize);
        ASSERT_TRUE(volume.ok());
        volume_ = std::move(volume.value());
        capacity_.emplace(std::move(
            data::VolumeCapacity::create({1000000, 1000000, 100, 10000, 8, 8, 16}).value()));
        auto probe = capacity_->begin_space_sample(100);
        ASSERT_TRUE(probe.ok());
        ASSERT_TRUE(capacity_->finish_space_sample(probe.value(), 1000000, 100).ok());
    }

    void TearDown() override {
        if (source_) {
            (void)source_->quiesce(soon());
        }
        source_.reset();
        if (source_instance_) {
            (void)source_instance_->close(soon());
        }
        source_instance_.reset();
        if (lane_) {
            (void)lane_->shutdown(std::chrono::steady_clock::now() + 2s);
        }
        lane_.reset();
        if (writer_) {
            (void)writer_->quiesce(soon());
        }
        writer_.reset();
        if (storage_instance_) {
            (void)storage_instance_->close(soon());
        }
        storage_instance_.reset();
        acquisition_.reset();
        storage_.reset();
        if (manager_) {
            (void)manager_->shutdown(soon());
        }
        manager_.reset();
        segment_.reset();
        state_.reset();
        volume_.reset();
        std::error_code error;
        fs::remove_all(root_, error);
    }

    rodaq::storage::PrepareConfig envelope() const {
        rodaq::storage::PrepareConfig cfg{};
        cfg.header.struct_size = sizeof(cfg);
        cfg.max_record_bytes = 20;
        cfg.max_batch_bytes = 60;
        cfg.max_segment_file_bytes = 100000;
        cfg.max_segment_input_bytes = 800;
        cfg.max_segment_records = 100;
        cfg.max_schema_bytes = 1024 * 1024;
        cfg.max_descriptor_metadata_bytes = 128 * 1024;
        cfg.max_batch_records = 3;
        cfg.max_descriptors_per_segment = 8;
        cfg.max_prepared_descriptors = 8;
        cfg.max_files = 1;
        cfg.max_dirs = 0;
        cfg.max_tree_depth = 1;
        cfg.max_relative_path_bytes = 32;
        cfg.max_total_path_bytes = 32;
        return cfg;
    }

    void prepare(std::uint32_t callbacks = 2, std::string_view storage_config = "{}") {
        const auto identity = rodaq::test::manifest_identity();
        auto lane = rodaq::ExecutionLane::create(1, 32);
        ASSERT_TRUE(lane.ok());
        lane_ = std::move(lane.value());
        pipeline::InstanceLimits limits;
        limits.records = 32;
        limits.logical_bytes = 256;
        limits.payloads = {16384, 256, 20, 32};
        limits.queue_capacity = 16;
        limits.control_queue_capacity = 16;
        limits.callback_concurrency = callbacks;
        auto state = pipeline::RecordingInstance::create(
            {identity.task_id, identity.pipeline_id,
             pipeline::parse_instance_id(identity.instance_id).value(), 7},
            {{1, "/first", 20}, {2, "/second", 20}}, limits, &sample, [this] {
                if (!lane_ || !writer_ || !state_) {
                    return;
                }
                struct PumpControl final : rodaq::Work {
                    RecordingInstanceTest* self;
                    explicit PumpControl(RecordingInstanceTest* owner) : self(owner) {}
                    void run() noexcept override {
                        if (!self->writer_ || !self->state_) {
                            return;
                        }
                        auto head = self->state_->queue.peek_kind();
                        while (head) {
                            if (*head != pipeline::QueueItemKind::Record) {
                                auto res = self->writer_->process_head_control(self->state_->queue);
                                if (res.ok() && res.value()) {
                                    ++self->native_prepares_;
                                }
                            } else if (self->pump_records_.load(std::memory_order_acquire)) {
                                (void)self->writer_->write_available(
                                    self->state_->queue, self->segment_, soon());
                            } else {
                                break;
                            }
                            head = self->state_->queue.peek_kind();
                        }
                    }
                };
                (void)lane_->submit(std::make_shared<PumpControl>(this));
            });
        ASSERT_TRUE(state.ok());
        state_ = std::move(state.value());

        auto storage = storage_->create_instance(storage_config);
        ASSERT_TRUE(storage.ok());
        storage_instance_.emplace(std::move(storage.value()));
        auto handle = storage_instance_->query<rodaq::storage::Interface>();
        ASSERT_TRUE(handle.ok());
        auto writer = pipeline::PipelineWriter::prepare(
            std::move(handle.value()), envelope(), volume_, state_->gate,
            state_->identity.instance_id, 16, soon());
        ASSERT_TRUE(writer.ok());
        writer_ = std::move(writer.value());

        auto manifest = identity;
        manifest.volume_id = volume_->identity();
        manifest.playback_anchor = state_->playback_anchor();
        manifest.acquisition = acquisition_->info();
        manifest.storage = storage_->info();
        data::ManifestLimits manifest_limits;
        manifest_limits.max_bytes = 16384;
        auto segment = pipeline::RecordingSegment::prepare(
            std::move(manifest), {1, 2}, envelope(), manifest_limits, *capacity_, 116384, 100);
        ASSERT_TRUE(segment.ok());
        segment_ = std::move(segment.value());
    }

    acquisition::Descriptor make_descriptor(
        std::uint64_t stream = 1, std::string_view schema = "{}") const {
        acquisition::Descriptor result{};
        result.header.struct_size = sizeof(result);
        result.stream_id = stream;
        result.channel_name = {"/data", 5};
        result.message_encoding = {"raw", 3};
        result.schema_encoding = {"jsonschema", 10};
        result.schema_name = {"schema", 6};
        result.schema = {
            reinterpret_cast<const std::uint8_t*>(schema.data()),
            static_cast<std::uint32_t>(schema.size())};
        return result;
    }

    acquisition::RecordAttempt make_attempt(
        rodaq_descriptor_id_t descriptor_id, std::uint64_t stream = 1) const {
        acquisition::RecordAttempt result{};
        result.header.struct_size = sizeof(result);
        result.stream_id = stream;
        result.descriptor_id = descriptor_id;
        result.payload = {payload_.data(), static_cast<std::uint32_t>(payload_.size())};
        return result;
    }

    fs::path root_;
    std::optional<plugin::PluginManager> manager_;
    std::optional<plugin::PluginLibrary> storage_;
    std::optional<plugin::PluginLibrary> acquisition_;
    std::optional<plugin::PluginInstance> storage_instance_;
    std::optional<plugin::PluginInstance> source_instance_;
    std::optional<acquisition::Handle> source_;
    std::shared_ptr<data::ManagedVolume> volume_;
    std::optional<data::VolumeCapacity> capacity_;
    std::shared_ptr<rodaq::ExecutionLane> lane_;
    std::shared_ptr<pipeline::RecordingInstance> state_;
    std::unique_ptr<pipeline::PipelineWriter> writer_;
    std::shared_ptr<pipeline::RecordingSegment> segment_;
    std::array<std::uint8_t, 4> payload_{1, 2, 3, 4};
    std::atomic<std::uint32_t> native_prepares_{0};
    std::atomic<bool> pump_records_{false};
};

TEST_F(RecordingInstanceTest, BackendUsageBeyondHardLimitFailsBeforeReservationExhausted) {
    prepare();
    rodaq::storage::SegmentUsage usage{};
    usage.header.struct_size = sizeof(usage);
    usage.file_count = 1;
    usage.file_bytes = envelope().max_segment_file_bytes;
    ASSERT_TRUE(segment_->observe_usage(usage).ok());
    ++usage.file_bytes;
    ASSERT_LT(usage.file_bytes, segment_->capacity_snapshot().reserved_bytes);
    EXPECT_EQ(segment_->observe_usage(usage).status().code(), StatusCode::DataLoss);
    EXPECT_EQ(segment_->capacity_snapshot().admission_failure, StatusCode::DataLoss);
    EXPECT_EQ(capacity_->snapshot().protection, StatusCode::DataLoss);
    segment_->close_admission();
    EXPECT_TRUE(segment_->settle_aborted_after_cleanup().ok());
}

TEST_F(RecordingInstanceTest, WriterRejectsObsoleteOrExpiredDescriptorBeforeDispatch) {
    prepare();
    auto descriptor = pipeline::Descriptor::create(make_descriptor(), 42);
    ASSERT_TRUE(descriptor.ok());
    const auto check = [&](std::uint64_t generation, plugin::Deadline deadline, StatusCode code) {
        auto reply = std::make_shared<pipeline::ControlReply<void>>();
        state_->queue.publish_control(
            state_->queue.reserve_control().value(),
            pipeline::DescriptorControlItem{descriptor.value(), deadline, generation, reply});
        ASSERT_TRUE(writer_->process_head_control(state_->queue).value());
        EXPECT_EQ(reply->wait(soon()).status().code(), code);
    };
    check(6, soon(), StatusCode::InvalidState);
    check(7, plugin::Deadline::from_native({0}).value(), StatusCode::DeadlineExceeded);
    segment_->close_admission();
}

TEST_F(RecordingInstanceTest, NativeDescriptorSuccessAfterDeadlineCannotSettleAsSuccess) {
    prepare(2, R"({"mode":"late_descriptor","delay_ms":200})");
    auto reply = std::make_shared<pipeline::ControlReply<void>>();
    auto descriptor = pipeline::Descriptor::create(make_descriptor(), 42);
    ASSERT_TRUE(descriptor.ok());
    const auto deadline = plugin::Deadline::after(100ms).value();
    state_->queue.publish_control(
        state_->queue.reserve_control().value(),
        pipeline::DescriptorControlItem{descriptor.value(), deadline, 7, reply});
    // Observe after native return, without a waiter to initiate the timeout fence.
    const auto dispatched = writer_->process_head_control(state_->queue);
    EXPECT_EQ(dispatched.status().code(), StatusCode::DeadlineExceeded);
    EXPECT_EQ(reply->wait(soon()).status().code(), StatusCode::DeadlineExceeded);
    EXPECT_TRUE(state_->gate.admission_fenced());
    segment_->close_admission();
}

TEST_F(RecordingInstanceTest, TimeoutRetainsBorrowedDescriptorUntilNativeReturn) {
    prepare(2, R"({"mode":"late_descriptor","delay_ms":350})");
    {
        std::string schema(4096, 'a');
        const auto result = state_->prepare_descriptor(
            1, make_descriptor(1, schema), plugin::Deadline::after(100ms).value());
        EXPECT_EQ(result.status().code(), StatusCode::DeadlineExceeded);
        EXPECT_TRUE(state_->gate.admission_fenced());
        EXPECT_EQ(lane_->snapshot().running, 1U);
        EXPECT_EQ(state_->queue.snapshot().queued_controls, 0U);
    }
    ASSERT_TRUE(lane_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    const auto facts = state_->callback_facts();
    ASSERT_TRUE(facts.ok());
    EXPECT_FALSE(facts.value().streams.front().descriptor_ready);
    EXPECT_EQ(
        state_->prepare_descriptor(1, make_descriptor(), soon()).status().code(),
        StatusCode::InvalidState);
    segment_->close_admission();
}

TEST_F(RecordingInstanceTest, StopDuringNativeBindDoesNotPublishOrReportSourceFailure) {
    prepare(2, R"({"mode":"late_descriptor","delay_ms":350})");
    auto source = acquisition_->create_instance(
        R"({"streams":["/first"],"deferred_bind":true,"payload_bytes":4})");
    ASSERT_TRUE(source.ok());
    source_instance_.emplace(std::move(source.value()));
    auto handle = source_instance_->query<acquisition::Interface>();
    ASSERT_TRUE(handle.ok());
    source_.emplace(std::move(handle.value()));

    const auto& bindings = state_->streams.bindings();
    acquisition::PrepareConfig config{{sizeof(config)}, bindings.data(), 1, 2};
    // Prepare is over. Even an expired Prepare deadline must allow runtime binding.
    const auto callbacks = state_->callbacks_table(plugin::Deadline::from_native({0}).value());
    ASSERT_TRUE(source_->prepare(config, callbacks, soon()).ok());
    ASSERT_TRUE(state_->freeze_open_timeline(200, 0).ok());
    ASSERT_EQ(
        state_->gate.open_admission(state_->identity.instance_id, 7),
        pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(source_->start(soon()).ok());
    const auto until = std::chrono::steady_clock::now() + 1s;
    while (std::chrono::steady_clock::now() < until &&
           (!lane_->snapshot().running || state_->queue.snapshot().queued_controls)) {
        std::this_thread::sleep_for(1ms);
    }
    ASSERT_EQ(lane_->snapshot().running, 1U);
    ASSERT_TRUE(state_->establish_control_fence().ok());
    EXPECT_EQ(
        source_->quiesce(plugin::Deadline::after(10ms).value()).status().code(),
        StatusCode::DeadlineExceeded);
    ASSERT_TRUE(source_->quiesce(soon()).ok());
    ASSERT_TRUE(lane_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    const auto facts = state_->callback_facts();
    ASSERT_TRUE(facts.ok());
    EXPECT_FALSE(facts.value().terminal_failure);
    EXPECT_FALSE(facts.value().streams.front().descriptor_ready);
    EXPECT_FALSE(facts.value().streams.front().stream_ready);
    EXPECT_EQ(facts.value().callbacks, 0U);
    EXPECT_EQ(state_->gate.snapshot().accepted_records, 0U);
    segment_->close_admission();
}

class PendingBindingTest : public RecordingInstanceTest,
                           public testing::WithParamInterface<bool> {};

TEST_P(PendingBindingTest, SingleOwnerWhileWriterIsBlocked) {
    prepare();
    struct Pause final : rodaq::Work {
        std::promise<void> release;
        void run() noexcept override { (void)release.get_future().wait_for(3s); }
    };
    auto pause = std::make_shared<Pause>();
    ASSERT_TRUE(lane_->submit(pause).ok());
    auto owner = std::async(std::launch::async, [this] {
        return state_->prepare_descriptor(1, make_descriptor(), soon());
    });
    const auto until = std::chrono::steady_clock::now() + 1s;
    while (!state_->queue.snapshot().queued_controls && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(state_->queue.snapshot().queued_controls, 1U);
    const bool conflict = GetParam();
    const auto contender =
        state_->prepare_descriptor(1, make_descriptor(1, conflict ? "[]" : "{}"), soon());
    EXPECT_EQ(contender.status().code(), conflict ? StatusCode::Conflict : StatusCode::Unavailable);
    EXPECT_EQ(state_->queue.snapshot().queued_controls, conflict ? 0U : 1U);
    if (conflict) {
        EXPECT_EQ(owner.wait_for(500ms), std::future_status::ready);
    }
    pause->release.set_value();
    const auto result = owner.get();
    ASSERT_TRUE(lane_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    EXPECT_EQ(state_->gate.admission_fenced(), conflict);
    const auto facts = state_->callback_facts();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().terminal_failure, conflict);
    EXPECT_EQ(facts.value().streams.front().descriptor_ready, !conflict);
    if (conflict) {
        EXPECT_EQ(result.status().code(), StatusCode::InvalidState);
    } else {
        ASSERT_TRUE(result.ok());
        EXPECT_EQ(state_->prepare_descriptor(1, make_descriptor(), soon()).value(), result.value());
    }
    EXPECT_EQ(native_prepares_.load(), conflict ? 0U : 1U);
    segment_->close_admission();
}

INSTANTIATE_TEST_SUITE_P(DescriptorFacts, PendingBindingTest, testing::Bool());

TEST_F(RecordingInstanceTest, BindOnceDescriptorIsIdempotentOnSameFactsAndFencesOnConflict) {
    prepare();
    const auto d1 = state_->prepare_descriptor(1, make_descriptor(1), soon());
    ASSERT_TRUE(d1.ok()) << d1.status().message();
    EXPECT_GT(d1.value(), 0ULL);
    EXPECT_EQ(native_prepares_.load(), 1U);

    // Same full facts are idempotent and return the exact same descriptor token without re-calling.
    const auto d1_again = state_->prepare_descriptor(1, make_descriptor(1), soon());
    ASSERT_TRUE(d1_again.ok());
    EXPECT_EQ(d1_again.value(), d1.value());
    EXPECT_EQ(native_prepares_.load(), 1U);

    // Before gate open, submissions are rejected with GATE_CLOSED.
    ASSERT_TRUE(state_->freeze_open_timeline(200, 0).ok());
    EXPECT_EQ(state_->submit_record(make_attempt(d1.value(), 1)).value(), RODAQ_SUBMIT_GATE_CLOSED);

    ASSERT_EQ(
        state_->gate.open_admission(state_->identity.instance_id, 7),
        pipeline::GateOpenResult::Opened);

    // Unbound stream 2 rejects records until deferred first-bind succeeds after Gate Open!
    EXPECT_EQ(
        state_->submit_record(make_attempt(99, 2)).value(), RODAQ_SUBMIT_DESCRIPTOR_NOT_READY);
    const auto d2 = state_->prepare_descriptor(2, make_descriptor(2), soon());
    ASSERT_TRUE(d2.ok()) << d2.status().message();
    EXPECT_NE(d2.value(), d1.value());
    EXPECT_EQ(native_prepares_.load(), 2U);

    EXPECT_EQ(state_->submit_record(make_attempt(d1.value(), 1)).value(), RODAQ_SUBMIT_ACCEPTED);
    EXPECT_EQ(state_->submit_record(make_attempt(d2.value(), 2)).value(), RODAQ_SUBMIT_ACCEPTED);
    EXPECT_EQ(state_->queue.snapshot().queued_records, 2U);

    // Wrong descriptor_id is rejected as STALE_DESCRIPTOR.
    EXPECT_EQ(
        state_->submit_record(make_attempt(d1.value() + 99, 1)).value(),
        RODAQ_SUBMIT_STALE_DESCRIPTOR);

    // Conflicting facts on bound stream 1 return Conflict AND fence admission!
    EXPECT_EQ(
        state_->prepare_descriptor(1, make_descriptor(1, "{\"v\":2}"), soon()).status().code(),
        StatusCode::Conflict);
    EXPECT_TRUE(state_->gate.admission_fenced());
    EXPECT_EQ(state_->submit_record(make_attempt(d1.value(), 1)).value(), RODAQ_SUBMIT_GATE_CLOSED);
    auto boundary = state_->recording_time_boundary();
    ASSERT_TRUE(boundary.ok());
    ASSERT_TRUE(boundary.value().has_value());
}

TEST_F(RecordingInstanceTest, SilentOpenTimeAccumulatesIndependentlyOfWallClockJumps) {
    prepare();
    ASSERT_TRUE(state_->freeze_open_timeline(200, 5000).ok());
    ASSERT_EQ(
        state_->gate.open_admission(state_->identity.instance_id, 7),
        pipeline::GateOpenResult::Opened);
    const auto playback = state_->playback_anchor();
    receive_mono = 900;
    receive_real = -9000000000000LL;
    ASSERT_TRUE(state_->establish_control_fence().ok());
    const auto boundary = state_->recording_time_boundary();
    ASSERT_TRUE(boundary.ok());
    ASSERT_TRUE(boundary.value());
    EXPECT_EQ(*boundary.value(), 5700U);
    EXPECT_EQ(
        rodaq::time::project_recording_time(playback, 900).value(),
        static_cast<std::uint64_t>(playback.realtime_ns) + 900 - playback.monotonic_ns);
    receive_mono = 1900;
    receive_real = 9000000000000LL;
    ASSERT_TRUE(state_->establish_control_fence().ok());
    EXPECT_EQ(*state_->recording_time_boundary().value(), 5700U);
}

TEST_F(RecordingInstanceTest, MissingFenceClockNeverFallsBackToZeroElapsedTime) {
    prepare();
    ASSERT_TRUE(state_->freeze_open_timeline(200, 5000).ok());
    ASSERT_EQ(
        state_->gate.open_admission(state_->identity.instance_id, 7),
        pipeline::GateOpenResult::Opened);
    sample_failed = true;
    (void)state_->establish_control_fence();
    sample_failed = false;
    EXPECT_EQ(state_->recording_time_boundary().status().code(), StatusCode::Unavailable);
}

TEST_F(RecordingInstanceTest, ReadinessPoliciesDistinguishEntryReadyAndSourceReady) {
    prepare();
    const std::vector<rodaq::ReadinessPolicy> entry_policies{
        rodaq::ReadinessPolicy::EntryReady, rodaq::ReadinessPolicy::EntryReady};
    const std::vector<rodaq::ReadinessPolicy> source_policies{
        rodaq::ReadinessPolicy::SourceReady, rodaq::ReadinessPolicy::EntryReady};
    EXPECT_FALSE(state_->ready(entry_policies));

    acquisition::AcquisitionEvent transport{};
    transport.header.struct_size = sizeof(transport);
    transport.kind = RODAQ_ACQUISITION_EVENT_TRANSPORT_READY;
    ASSERT_TRUE(state_->report_acquisition_event(transport).ok());

    // U1: EntryReady does NOT require descriptor_ready or stream_ready during Prepare barrier!
    EXPECT_TRUE(state_->ready(entry_policies));
    EXPECT_FALSE(state_->ready(source_policies));

    ASSERT_TRUE(state_->prepare_descriptor(1, make_descriptor(1), soon()).ok());
    EXPECT_FALSE(state_->ready(source_policies));

    acquisition::AcquisitionEvent stream_ready{};
    stream_ready.header.struct_size = sizeof(stream_ready);
    stream_ready.kind = RODAQ_ACQUISITION_EVENT_STREAM_READY;
    stream_ready.has_stream_id = 1;
    stream_ready.stream_id = 1;
    ASSERT_TRUE(state_->report_acquisition_event(stream_ready).ok());
    EXPECT_TRUE(state_->ready(source_policies));
}

TEST_F(RecordingInstanceTest, DdsDeferredBindWritesKeyedSamplesAfterGateOpen) {
    // 1. DDS keyed profile: deferred first-bind after start() + dispose filtering + EntryReady.
    prepare();
    pump_records_.store(true, std::memory_order_release);
    auto acq_inst = acquisition_->create_instance(
        R"({"streams":["/first","/second"],"profile":"dds_keyed","deferred_bind":true,)"
        R"("filter_non_data_every":2,"period_us":1000,"payload_bytes":20,"record_limit":6})");
    ASSERT_TRUE(acq_inst.ok()) << acq_inst.status().message();
    source_instance_.emplace(std::move(acq_inst.value()));
    auto acq_handle = source_instance_->query<acquisition::Interface>();
    ASSERT_TRUE(acq_handle.ok());
    source_.emplace(std::move(acq_handle.value()));

    const auto& bindings = state_->streams.bindings();
    acquisition::PrepareConfig cfg{
        {sizeof(cfg)}, bindings.data(), static_cast<std::uint32_t>(bindings.size()), 2};
    // Pass an ALREADY-SHORT Prepare deadline to verify runtime deferred bind uses native_timeout!
    const auto callbacks = state_->callbacks_table(plugin::Deadline::after(200ms).value());
    ASSERT_TRUE(source_->prepare(cfg, callbacks, soon()).ok());
    const std::vector<rodaq::ReadinessPolicy> entry_policies{
        rodaq::ReadinessPolicy::EntryReady, rodaq::ReadinessPolicy::EntryReady};
    EXPECT_TRUE(state_->ready(entry_policies));
    EXPECT_EQ(native_prepares_.load(), 0U);
    ASSERT_TRUE(state_->freeze_open_timeline(200, 0).ok());
    ASSERT_EQ(
        state_->gate.open_admission(state_->identity.instance_id, 7),
        pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(source_->start(soon()).ok());

    const auto until = std::chrono::steady_clock::now() + 2s;
    while (segment_->metadata.snapshot().consumed < 4 && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(2ms);
    }
    ASSERT_TRUE(source_->quiesce(soon()).ok());
    ASSERT_TRUE(lane_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    EXPECT_EQ(native_prepares_.load(), 2U);
    EXPECT_GE(segment_->metadata.snapshot().consumed, 4U);
    ASSERT_TRUE(state_->gate.close_and_capture(state_->identity.instance_id).ok());
    segment_->close_admission();
}

TEST_F(RecordingInstanceTest, FakeAcquisitionCallbacksDriveEndToEndIngestion) {
    prepare();
    auto acq_inst = acquisition_->create_instance(
        R"({"streams":["/first","/second"],"period_us":1000,"payload_bytes":4})");
    ASSERT_TRUE(acq_inst.ok()) << acq_inst.status().message();
    source_instance_.emplace(std::move(acq_inst.value()));
    auto acq_handle = source_instance_->query<acquisition::Interface>();
    ASSERT_TRUE(acq_handle.ok());
    source_.emplace(std::move(acq_handle.value()));

    const auto& bindings = state_->streams.bindings();
    acquisition::PrepareConfig cfg{
        {sizeof(cfg)}, bindings.data(), static_cast<std::uint32_t>(bindings.size()), 2};
    const auto callbacks = state_->callbacks_table(soon());
    ASSERT_TRUE(source_->prepare(cfg, callbacks, soon()).ok());
    ASSERT_TRUE(state_->freeze_open_timeline(200, 0).ok());
    ASSERT_EQ(
        state_->gate.open_admission(state_->identity.instance_id, 7),
        pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(source_->start(soon()).ok());

    const auto until = std::chrono::steady_clock::now() + 2s;
    while (state_->queue.snapshot().queued_records < 2 &&
           std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(2ms);
    }
    ASSERT_TRUE(source_->quiesce(soon()).ok());
    EXPECT_GE(state_->queue.snapshot().queued_records, 2U);

    // Drain & settle everything cleanly.
    auto step = writer_->write_available(state_->queue, segment_, soon());
    ASSERT_TRUE(step.ok());
    EXPECT_GE(step.value().consumed, 2U);
    ASSERT_TRUE(state_->gate.close_and_capture(state_->identity.instance_id).ok());
    segment_->close_admission();
}

class CdrProfileTest : public RecordingInstanceTest, public testing::WithParamInterface<bool> {};

TEST_P(CdrProfileTest, CopiedSamplesMatchDeclaredSchemaAfterNativeBufferReuse) {
    prepare();
    const bool dds = GetParam();
    const auto config =
        dds ? R"({"streams":["/first"],"profile":"dds_keyed","filter_non_data_every":2,"record_limit":5})"
            : R"({"streams":["/first"],"profile":"ros2_cdr","record_limit":3})";
    auto instance = acquisition_->create_instance(config);
    ASSERT_TRUE(instance.ok());
    source_instance_.emplace(std::move(instance.value()));
    auto handle = source_instance_->query<acquisition::Interface>();
    ASSERT_TRUE(handle.ok());
    source_.emplace(std::move(handle.value()));
    acquisition::PrepareConfig cfg{{sizeof(cfg)}, state_->streams.bindings().data(), 1, 2};
    ASSERT_TRUE(source_->prepare(cfg, state_->callbacks_table(soon()), soon()).ok());
    ASSERT_TRUE(state_->freeze_open_timeline(200, 0).ok());
    ASSERT_EQ(
        state_->gate.open_admission(state_->identity.instance_id, 7),
        pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(source_->start(soon()).ok());
    const auto until = std::chrono::steady_clock::now() + 2s;
    while (state_->queue.snapshot().queued_records < 3 &&
           std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(1ms);
    }
    ASSERT_TRUE(source_->quiesce(soon()).ok());
    ASSERT_TRUE(lane_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    for (unsigned i = 0; i < 3; ++i) {
        auto record = state_->queue.pop();
        ASSERT_TRUE(record);
        const auto& facts = record->descriptor->facts;
        EXPECT_EQ(facts.message_encoding, "cdr");
        EXPECT_EQ(facts.schema_encoding, dds ? "omgidl" : "ros2msg");
        EXPECT_EQ(facts.schema_name, dds ? "dds::KeyedSample" : "std_msgs/msg/UInt32");
        EXPECT_EQ(
            std::string(facts.schema.begin(), facts.schema.end()),
            dds ? "module dds { struct KeyedSample { @key uint32 id; uint64 value; }; };"
                : "uint32 data\n");
        // Fast CDR 1.x DDS_CDR reference vectors. Alignment starts after encapsulation.
        std::array<unsigned, 20> expected{0, 1, 0, 0, 1, 0, 0, 0, 0, 0,
                                          0, 0, 1, 0, 0, 0, 0, 0, 0, 0};
        expected[dds ? 12 : 4] = dds ? 2 * i + 1 : i + 1;
        ASSERT_EQ(record->payload.size(), dds ? 20U : 8U);
        for (std::size_t j = 0; j < record->payload.size(); ++j) {
            EXPECT_EQ(std::to_integer<unsigned>(record->payload.data()[j]), expected[j]) << j;
        }
    }
    EXPECT_FALSE(state_->queue.pop());
    const auto facts = state_->callback_facts();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().streams.front().received_records, 3U);
    EXPECT_EQ(
        facts.value().streams.front().acquisition_events[RODAQ_ACQUISITION_EVENT_DROPPED], 0U);
    ASSERT_TRUE(state_->establish_control_fence().ok());
    segment_->close_admission();
}

INSTANTIATE_TEST_SUITE_P(Protocol, CdrProfileTest, testing::Bool());

struct SourceClockCase {
    const char* name;
    const char* options;
    std::optional<std::uint64_t> first_ms_ns;
    std::optional<std::uint64_t> second_ms_ns;
};

std::ostream& operator<<(std::ostream& output, const SourceClockCase& clock) {
    return output << clock.name;
}

class ZenohClockTest : public RecordingInstanceTest,
                       public testing::WithParamInterface<SourceClockCase> {};

TEST_P(ZenohClockTest, ProjectsPhysicalTimeAndCopiesOnlyValidPuts) {
    prepare();
    const auto& clock = GetParam();
    const std::string config =
        std::string(R"({"streams":["/first"],"profile":"zenoh_kv","emit_empty_put":true,)") +
        R"("filter_non_data_every":3,"hlc_publish_time":true,"period_us":400,)" +
        R"("payload_bytes":4,"record_limit":6)" + clock.options + "}";
    auto acq_inst = acquisition_->create_instance(config);
    ASSERT_TRUE(acq_inst.ok()) << acq_inst.status().message();
    source_instance_.emplace(std::move(acq_inst.value()));
    auto acq_handle = source_instance_->query<acquisition::Interface>();
    ASSERT_TRUE(acq_handle.ok());
    source_.emplace(std::move(acq_handle.value()));

    const auto& bindings = state_->streams.bindings();
    acquisition::PrepareConfig cfg{{sizeof(cfg)}, bindings.data(), 1u, 2};
    const auto callbacks = state_->callbacks_table(soon());
    ASSERT_TRUE(source_->prepare(cfg, callbacks, soon()).ok());
    ASSERT_TRUE(state_->freeze_open_timeline(200, 0).ok());
    ASSERT_EQ(
        state_->gate.open_admission(state_->identity.instance_id, 7),
        pipeline::GateOpenResult::Opened);
    ASSERT_TRUE(source_->start(soon()).ok());

    const auto until = std::chrono::steady_clock::now() + 2s;
    while (state_->queue.snapshot().queued_records < 4 &&
           std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(2ms);
    }
    ASSERT_TRUE(source_->quiesce(soon()).ok());
    ASSERT_TRUE(lane_->wait_idle(std::chrono::steady_clock::now() + 2s).ok());

    // PUTs at 0/400 and 1200/1600 microseconds share physical timestamps in pairs. Logical ordering
    // must not leak into epoch nanoseconds. DELETEs 3 and 6 do not become empty PUTs.
    for (const auto sequence : {1U, 2U, 4U, 5U}) {
        auto rec = state_->queue.pop();
        ASSERT_TRUE(rec);
        EXPECT_TRUE(rec->descriptor->facts.schema.empty());
        EXPECT_TRUE(rec->descriptor->facts.schema_name.empty());
        EXPECT_TRUE(rec->descriptor->facts.schema_encoding.empty());
        EXPECT_EQ(rec->descriptor->facts.metadata_format, "zenoh/1.0");
        const auto expected = sequence < 3 ? clock.first_ms_ns : clock.second_ms_ns;
        EXPECT_EQ(rec->has_publish_time, expected.has_value());
        EXPECT_EQ(rec->publish_time_ns, expected.value_or(0));
        if (sequence % 2 == 0) {
            EXPECT_EQ(rec->payload.size(), 0U);
        } else {
            ASSERT_EQ(rec->payload.size(), 4U);
            for (std::size_t i = 0; i < rec->payload.size(); ++i) {
                EXPECT_EQ(std::to_integer<unsigned>(rec->payload.data()[i]), sequence + i);
            }
        }
    }
    EXPECT_FALSE(state_->queue.pop());

    const auto facts = state_->callback_facts();
    ASSERT_TRUE(facts.ok());
    EXPECT_EQ(facts.value().invalid_events, 0U);
    ASSERT_FALSE(facts.value().streams.empty());
    const auto& stream = facts.value().streams.front();
    EXPECT_EQ(stream.received_records, 4U);
    EXPECT_EQ(
        stream.reported_counts[RODAQ_ACQUISITION_EVENT_SOURCE_TIMESTAMP_DISCONTINUITY],
        (clock.first_ms_ns ? 0U : 2U) + (clock.second_ms_ns ? 0U : 2U));
    ASSERT_TRUE(state_->gate.close_and_capture(state_->identity.instance_id).ok());
    segment_->close_admission();
}

INSTANTIATE_TEST_SUITE_P(
    PhysicalProjection, ZenohClockTest,
    testing::Values(
        SourceClockCase{"Default", "", 1700000000000000000ULL, 1700000000001000000ULL},
        SourceClockCase{"EpochZero", R"(,"hlc_physical_ms":0)", 0, 1000000},
        SourceClockCase{"UnknownClock", R"(,"hlc_unix_epoch":false)", std::nullopt, std::nullopt},
        SourceClockCase{
            "LastMillis", R"(,"hlc_physical_ms":18446744073709)", 18446744073709000000ULL,
            std::nullopt},
        SourceClockCase{
            "Overflow", R"(,"hlc_physical_ms":18446744073710)", std::nullopt, std::nullopt}));

}  // namespace
