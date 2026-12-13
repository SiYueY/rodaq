#include "pipeline/pipeline_writer.hpp"
#include "data/segment_committer.hpp"
#include "pipeline/admission.hpp"
#include "pipeline/descriptor.hpp"
#include "pipeline/stream_table.hpp"
#include "../data/manifest_fixture.hpp"

#include <rodaq/plugin/instance.hpp>
#include <rodaq/plugin/library.hpp>
#include <rodaq/plugin/manager.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <optional>
#include <string>
#include <thread>

namespace {

namespace fs = std::filesystem;
namespace pipeline = rodaq::pipeline;
namespace data = rodaq::data;
namespace plugin = rodaq::plugin;
using rodaq::StatusCode;
using namespace std::chrono_literals;

plugin::Deadline soon() { return plugin::Deadline::after(2s).value(); }

class PipelineWriterTest : public testing::Test {
protected:
    void SetUp() override {
        std::array<char, 40> pattern{};
        const std::string prefix = "/tmp/rodaq-writer-XXXXXX";
        std::copy(prefix.begin(), prefix.end(), pattern.begin());
        const auto* created = mkdtemp(pattern.data());
        ASSERT_NE(created, nullptr);
        root_ = created;
        fs::copy(RODAQ_WRITER_STORAGE_PACKAGE, root_ / "package", fs::copy_options::recursive);
        plugin::PluginManagerOptions options;
        options.search_paths = {root_ / "package"};
        options.max_loaded_plugins = 1;
        options.max_instances = 1;
        options.max_config_size = 1024;
        options.shutdown_timeout = 2s;
        auto manager = plugin::PluginManager::create(std::move(options));
        ASSERT_TRUE(manager.ok());
        manager_.emplace(std::move(manager.value()));
        auto library = manager_->load("rodaq.fake.storage", "1.0.0");
        ASSERT_TRUE(library.ok());
        library_.emplace(std::move(library.value()));
        fs::create_directory(root_ / "volume");
        auto managed =
            data::ManagedVolume::open(root_ / "volume", data::VolumeOpenMode::Initialize);
        ASSERT_TRUE(managed.ok());
        volume_ = std::move(managed.value());
        auto capacity = data::VolumeCapacity::create({32000000, 8000000, 100, 10000, 8, 8, 16});
        ASSERT_TRUE(capacity.ok());
        capacity_.emplace(std::move(capacity.value()));
        auto probe = capacity_->begin_space_sample(100);
        ASSERT_TRUE(probe.ok());
        ASSERT_TRUE(capacity_->finish_space_sample(probe.value(), 32000000, 100).ok());

        id_ = pipeline::parse_instance_id("21234567-89ab-4cde-8fab-0123456789ab").value();
        gate_.emplace(id_, 7);
        auto streams = pipeline::StreamTable::create({{1, "/first", 8}, {2, "/second", 8}});
        ASSERT_TRUE(streams.ok());
        streams_.emplace(std::move(streams.value()));
        first_ = streams_->find(1);
        second_ = streams_->find(2);
        queue_.emplace(std::move(pipeline::RecordQueue::create(16).value()));
        budget_.emplace(std::move(pipeline::RecordBudget::create(32, 256).value()));
        pool_.emplace(std::move(pipeline::PayloadPool::create({16384, 256, 8, 32}).value()));
        const auto task = rodaq::test::manifest_identity().task_id;
        domain_.emplace(pipeline::AdmissionDomain{
            task, 3, id_, 7, *gate_, *budget_, *pool_, *queue_, {100, 1000}, 0, 200});
    }

    void TearDown() override {
        if (writer_) {
            (void)writer_->quiesce(soon());
        }
        writer_.reset();
        if (instance_) {
            (void)instance_->close(soon());
        }
        instance_.reset();
        library_.reset();
        if (manager_) {
            (void)manager_->shutdown(soon());
        }
        manager_.reset();
        segment_.reset();
        volume_.reset();
        std::error_code error;
        fs::remove_all(root_, error);
    }

    rodaq::storage::PrepareConfig envelope() const {
        rodaq::storage::PrepareConfig cfg{};
        cfg.header.struct_size = sizeof(cfg);
        cfg.max_record_bytes = 8;
        cfg.max_batch_bytes = 12;
        cfg.max_segment_file_bytes = 1000000;
        cfg.max_segment_input_bytes = 800;
        cfg.max_segment_records = 100;
        cfg.max_schema_bytes = 1024 * 1024;
        cfg.max_descriptor_metadata_bytes = 128 * 1024;
        cfg.max_batch_records = 3;
        cfg.max_descriptors_per_segment = 4;
        cfg.max_prepared_descriptors = 4;
        cfg.max_files = 1;
        cfg.max_dirs = 0;
        cfg.max_tree_depth = 1;
        cfg.max_relative_path_bytes = 32;
        cfg.max_total_path_bytes = 32;
        return cfg;
    }

    rodaq::Result<std::shared_ptr<pipeline::RecordingSegment>> new_segment(std::uint64_t id) {
        return new_segment_with(id, envelope());
    }

    rodaq::Result<std::shared_ptr<pipeline::RecordingSegment>> new_segment_with(
        std::uint64_t id, const rodaq::storage::PrepareConfig& cfg) {
        auto identity = rodaq::test::manifest_identity(id);
        identity.volume_id = volume_->identity();
        identity.storage = library_->info();
        identity.playback_anchor = {100, 1000};
        data::ManifestLimits limits;
        limits.max_bytes = 16384;
        limits.max_files = 1;
        limits.max_streams = 2;
        limits.max_descriptors = 4;
        return pipeline::RecordingSegment::prepare(
            std::move(identity), {1, 2}, cfg, limits, *capacity_, 1016384, 100);
    }

    pipeline::DescriptorRef make_descriptor(rodaq::StreamId stream, std::uint64_t id) {
        rodaq::acquisition::Descriptor proposal{};
        proposal.header.struct_size = sizeof(proposal);
        proposal.stream_id = stream;
        proposal.channel_name = {"/fake", 5};
        proposal.message_encoding = {"json", 4};
        auto result = pipeline::Descriptor::create(proposal, id);
        EXPECT_TRUE(result.ok());
        return result.ok() ? std::move(result.value()) : nullptr;
    }

    void prepare(std::string_view config = "{}", std::uint32_t catalog_capacity = 8) {
        prepare_with(envelope(), config, catalog_capacity);
    }

    void prepare_with(
        const rodaq::storage::PrepareConfig& cfg, std::string_view config = "{}",
        std::uint32_t catalog_capacity = 8) {
        auto instance = library_->create_instance(config);
        ASSERT_TRUE(instance.ok()) << instance.status().message();
        instance_.emplace(std::move(instance.value()));
        auto handle = instance_->query<rodaq::storage::Interface>();
        ASSERT_TRUE(handle.ok());
        auto writer = pipeline::PipelineWriter::prepare(
            std::move(handle.value()), cfg, volume_, *gate_, id_, catalog_capacity, soon());
        ASSERT_TRUE(writer.ok()) << writer.status().message();
        writer_ = std::move(writer.value());
        auto boundary = instance_->query<rodaq::storage::BoundaryInterface>();
        if (boundary.ok()) {
            writer_->install_boundary(std::move(boundary.value()));
        } else {
            ASSERT_EQ(boundary.status().code(), StatusCode::NotFound);
        }
        auto segment = new_segment_with(7, cfg);
        ASSERT_TRUE(segment.ok());
        segment_ = std::move(segment.value());
        first_->active_descriptor = make_descriptor(1, 1);
        first_->bind_state = pipeline::DescriptorBindState::Bound;
        second_->active_descriptor = make_descriptor(2, 2);
        second_->bind_state = pipeline::DescriptorBindState::Bound;
        ASSERT_TRUE(writer_->prepare_descriptor(segment_, first_->active_descriptor, soon()).ok());
        ASSERT_TRUE(writer_->prepare_descriptor(segment_, second_->active_descriptor, soon()).ok());
        ASSERT_EQ(gate_->open_admission(id_, 7), pipeline::GateOpenResult::Opened);
    }

    void submit(pipeline::StreamAdmission& stream, std::size_t bytes = 4) {
        std::array<std::uint8_t, 8> payload{1, 2, 3, 4, 5, 6, 7, 8};
        rodaq::acquisition::RecordAttempt attempt{};
        attempt.header.struct_size = sizeof(attempt);
        attempt.stream_id = stream.stream_id;
        attempt.descriptor_id = stream.active_descriptor->descriptor_id;
        attempt.payload = {payload.data(), static_cast<std::uint32_t>(bytes)};
        const rodaq::time::ClockSample received{200, 1100, 1};
        const auto accepted = pipeline::submit_record(*domain_, stream, attempt, received);
        ASSERT_TRUE(accepted.ok());
        ASSERT_EQ(accepted.value(), RODAQ_SUBMIT_ACCEPTED);
        payload.fill(9);
    }

    void close_segment() {
        ASSERT_TRUE(gate_->close_and_capture(id_).ok());
        segment_->close_admission();
    }

    fs::path root_;
    std::optional<plugin::PluginManager> manager_;
    std::optional<plugin::PluginLibrary> library_;
    std::optional<plugin::PluginInstance> instance_;
    std::shared_ptr<data::ManagedVolume> volume_;
    std::optional<data::VolumeCapacity> capacity_;
    pipeline::InstanceId id_;
    std::optional<pipeline::AdmissionGate> gate_;
    std::optional<pipeline::StreamTable> streams_;
    pipeline::StreamAdmission* first_{nullptr};
    pipeline::StreamAdmission* second_{nullptr};
    std::optional<pipeline::RecordQueue> queue_;
    std::optional<pipeline::RecordBudget> budget_;
    std::optional<pipeline::PayloadPool> pool_;
    std::optional<pipeline::AdmissionDomain> domain_;
    std::unique_ptr<pipeline::PipelineWriter> writer_;
    std::shared_ptr<pipeline::RecordingSegment> segment_;
};

TEST_F(PipelineWriterTest, BoundaryLazyBeginAndInvalidExistingCommandsPreserveNativeOutput) {
    const auto log = root_ / "boundary.log";
    prepare(std::string(R"({"boundary_mode":"continued","event_log":")") + log.string() + R"("})");
    ASSERT_TRUE(writer_->supports_boundary());
    const auto command = [&](rodaq_boundary_action_t action) {
        return writer_->apply_boundary(
            segment_, pipeline::BoundaryControlItem{action, "", "", soon(), 7, {}});
    };
    EXPECT_EQ(command(RODAQ_BOUNDARY_FINISH_UNIT).status().code(), StatusCode::InvalidState);
    EXPECT_FALSE(fs::exists(log));
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7.tmp"));
    ASSERT_TRUE(command(RODAQ_BOUNDARY_BEGIN_UNIT).ok());
    EXPECT_TRUE(fs::exists(volume_->data_directory() / "7.tmp/records.fake"));
    EXPECT_EQ(command(RODAQ_BOUNDARY_BEGIN_UNIT).status().code(), StatusCode::InvalidState);
    EXPECT_TRUE(writer_->is_active(*segment_));
    submit(*first_);
    ASSERT_TRUE(writer_->write_available(*queue_, segment_, soon()).ok());
    const auto file = volume_->data_directory() / "7.tmp/records.fake";
    const auto before = fs::file_size(file);
    ASSERT_TRUE(command(RODAQ_BOUNDARY_FINISH_UNIT).ok());
    EXPECT_EQ(command(RODAQ_BOUNDARY_DISCARD_UNIT).status().code(), StatusCode::InvalidState);
    EXPECT_EQ(fs::file_size(file), before);
    EXPECT_TRUE(writer_->is_active(*segment_));
    std::ifstream input(log);
    const std::string events(std::istreambuf_iterator<char>(input), {});
    EXPECT_EQ(
        events,
        "boundary enter 3\nboundary return 1\nboundary enter 3\n"
        "boundary return error 2\nboundary enter 1\nboundary return 1\n"
        "boundary enter 2\nboundary return error 2\n");
    segment_->close_admission();
    auto sealed = writer_->seal(segment_, soon(), RODAQ_SEAL_REASON_USER_BOUNDARY);
    ASSERT_TRUE(sealed.ok());
}

TEST_F(PipelineWriterTest, RejectedBeginActuallyAbortsOnlyItsNewEmptyStaging) {
    prepare(R"({"boundary_mode":"reject_begin"})");
    const auto before = capacity_->snapshot();
    const auto applied = writer_->apply_boundary(
        segment_, pipeline::BoundaryControlItem{RODAQ_BOUNDARY_BEGIN_UNIT, "", "", soon(), 7, {}});
    EXPECT_EQ(applied.status().code(), StatusCode::InvalidState);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7.tmp"));
    EXPECT_FALSE(writer_->is_active(*segment_));
    EXPECT_EQ(capacity_->snapshot().segment_slots + 1, before.segment_slots);
    EXPECT_EQ(capacity_->snapshot().commit_slots + 1, before.commit_slots);
    EXPECT_EQ(writer_->failure(), StatusCode::Ok);
}

TEST_F(PipelineWriterTest, WritesDrainsSealsAndCommitsCleanSegment) {
    prepare();
    submit(*first_, 4);
    submit(*second_, 4);
    auto step = writer_->write_available(*queue_, segment_, soon());
    ASSERT_TRUE(step.ok()) << static_cast<int>(step.status().code()) << " "
                           << step.status().message();
    EXPECT_EQ(step.value().failure, StatusCode::Ok);
    EXPECT_EQ(step.value().consumed, 2U);
    EXPECT_EQ(step.value().known_unconsumed, 0U);
    EXPECT_EQ(step.value().unknown, 0U);
    EXPECT_EQ(budget_->snapshot().records, 0U);
    EXPECT_EQ(pool_->snapshot().live_buffers, 0U);
    const auto progress = writer_->progress();
    EXPECT_TRUE(progress.available);
    EXPECT_EQ(progress.consumed_logical_bytes, 8U);
    EXPECT_TRUE(progress.physical_observed);
    EXPECT_GT(progress.physical_bytes, 0U);
    EXPECT_TRUE(progress.writer_last_progress);
    const auto queue = queue_->snapshot();
    EXPECT_EQ(queue.queued_records, 0U);
    EXPECT_GE(queue.high_water_records, 2U);

    close_segment();
    auto sealed = writer_->seal(segment_, soon());
    ASSERT_TRUE(sealed.ok()) << sealed.status().message();
    ASSERT_EQ(sealed.value().files.size(), 1U);

    auto files = data::SealedFiles::open(
        volume_, segment_->metadata.segment_id(), sealed.value(), envelope(), 16384);
    ASSERT_TRUE(files.ok());
    const auto& final = sealed.value().final_output;
    auto manifest = segment_->metadata.capture_manifest(
        files.value()->evidence(), rodaq::WallTime{std::chrono::nanoseconds{1700000000000000000LL}},
        rodaq::OutputSummary{
            final.unit_name, final.output_units, final.policy_unused, final.output_failures});
    ASSERT_TRUE(manifest.ok());
    EXPECT_EQ(manifest.value().input_coverage.size(), 2U);
    EXPECT_EQ(manifest.value().logical_bytes, 8ULL);
    auto reservation = segment_->handoff_sealed(files.value()->storage_bytes());
    ASSERT_TRUE(reservation.ok());
    auto committer =
        data::SegmentCommitter::create(files.value(), manifest.value(), {}, reservation.value());
    ASSERT_TRUE(committer.ok());
    ASSERT_TRUE(committer.value()->commit().ok());
    EXPECT_TRUE(fs::is_directory(volume_->data_directory() / "7"));
}

TEST_F(PipelineWriterTest, PartialUnknownWriteClassifiesConfirmedPrefixAndBlocksNormalCommit) {
    prepare(R"({"mode":"prefix_unknown","prefix":1})");
    submit(*first_, 4);
    submit(*first_, 4);
    submit(*first_, 4);
    auto step = writer_->write_available(*queue_, segment_, soon());
    ASSERT_TRUE(step.ok()) << step.status().message();
    EXPECT_NE(step.value().failure, StatusCode::Ok);
    EXPECT_EQ(step.value().consumed, 1U);
    EXPECT_EQ(step.value().unknown, 2U);

    close_segment();
    // Storage with Unknown tail refuses normal seal_segment (fail-closed).
    EXPECT_FALSE(writer_->seal(segment_, soon()).ok());
    const auto snap = segment_->metadata.snapshot();
    EXPECT_EQ(snap.consumed, 1ULL);
    EXPECT_EQ(snap.unknown, 2ULL);
}

TEST_F(PipelineWriterTest, PartialDefinitelyUnwrittenPreservesConfirmedPrefixAndCommits) {
    prepare(R"({"mode":"prefix_unwritten","prefix":1})");
    submit(*first_, 4);
    submit(*first_, 4);
    auto step = writer_->write_available(*queue_, segment_, soon());
    ASSERT_TRUE(step.ok()) << step.status().message();
    EXPECT_NE(step.value().failure, StatusCode::Ok);
    EXPECT_EQ(step.value().consumed, 1U);
    EXPECT_EQ(step.value().known_unconsumed, 1U);
    EXPECT_EQ(step.value().unknown, 0U);
}

}  // namespace

TEST_F(PipelineWriterTest, LegalPartialKeepsOriginalPendingTailAcrossSegments) {
    prepare(R"({"mode":"legal_partial_once","prefix":1})");
    submit(*first_, 4);
    submit(*second_, 4);
    submit(*first_, 4);

    auto first_step = writer_->write_available(*queue_, segment_, soon());
    ASSERT_TRUE(first_step.ok()) << first_step.status().message();
    EXPECT_EQ(first_step.value().failure, StatusCode::Ok);
    EXPECT_TRUE(first_step.value().legal_boundary);
    EXPECT_EQ(first_step.value().consumed, 1U);
    EXPECT_EQ(first_step.value().known_unconsumed, 0U);
    EXPECT_EQ(first_step.value().unknown, 0U);
    EXPECT_TRUE(writer_->has_pending_tail());
    EXPECT_EQ(queue_->snapshot().queued_records, 0U);
    EXPECT_EQ(budget_->snapshot().records, 2U);
    EXPECT_EQ(pool_->snapshot().live_buffers, 2U);
    EXPECT_EQ(segment_->metadata.snapshot().accepted, 1U);
    EXPECT_EQ(segment_->metadata.snapshot().consumed, 1U);

    auto slot = queue_->reserve_terminal_cut();
    ASSERT_TRUE(slot.ok());
    auto reply = std::make_shared<pipeline::ControlReply<void>>();
    queue_->publish_terminal_cut(
        std::move(slot.value()), pipeline::DrainCutItem{RODAQ_SEAL_REASON_STOP, 7, 3, reply});
    // Another wake while the predecessor is active must not consume the
    // original suffix or execute the ordered cut.
    auto repeated = writer_->write_available(*queue_, segment_, soon());
    ASSERT_TRUE(repeated.ok());
    EXPECT_TRUE(repeated.value().legal_boundary);
    EXPECT_EQ(repeated.value().consumed, 0U);
    EXPECT_TRUE(queue_->snapshot().terminal_cut_queued);
    EXPECT_EQ(budget_->snapshot().records, 2U);
    EXPECT_EQ(
        reply->wait(plugin::Deadline::after(1ms).value()).status().code(),
        StatusCode::DeadlineExceeded);

    // The original tail, not a re-queued copy, is consumed first on the next
    // Segment after the legal boundary hands off the old Segment.
    close_segment();
    auto sealed_old = writer_->seal(segment_, soon());
    ASSERT_TRUE(sealed_old.ok()) << sealed_old.status().message();
    auto successor = new_segment(8);
    ASSERT_TRUE(successor.ok());
    ASSERT_TRUE(
        writer_->prepare_descriptor(successor.value(), first_->active_descriptor, soon()).ok());
    ASSERT_TRUE(
        writer_->prepare_descriptor(successor.value(), second_->active_descriptor, soon()).ok());
    successor.value()->close_admission();
    auto second_step = writer_->write_available(*queue_, successor.value(), soon());
    ASSERT_TRUE(second_step.ok()) << second_step.status().message();
    EXPECT_EQ(second_step.value().consumed, 2U);
    EXPECT_FALSE(second_step.value().legal_boundary);
    EXPECT_FALSE(writer_->has_pending_tail());
    EXPECT_EQ(budget_->snapshot().records, 0U);
    EXPECT_EQ(pool_->snapshot().live_buffers, 0U);
    EXPECT_EQ(successor.value()->metadata.snapshot().accepted, 2U);
    EXPECT_EQ(successor.value()->metadata.snapshot().consumed, 2U);
    EXPECT_TRUE(queue_->snapshot().terminal_cut_queued);
    EXPECT_EQ(
        reply->wait(plugin::Deadline::after(1ms).value()).status().code(),
        StatusCode::DeadlineExceeded);
    auto cut = writer_->write_available(*queue_, successor.value(), soon());
    ASSERT_TRUE(cut.ok());
    EXPECT_TRUE(cut.value().control_processed);
    EXPECT_TRUE(reply->wait(soon()).ok());
    EXPECT_FALSE(queue_->snapshot().terminal_cut_queued);
}

TEST_F(PipelineWriterTest, LegalK0BoundaryRequiresExistingOutputAndRetainsTail) {
    prepare(R"({"mode":"legal_k0_once"})");
    submit(*first_, 4);
    submit(*second_, 4);

    auto first_step = writer_->write_available(*queue_, segment_, soon());
    ASSERT_TRUE(first_step.ok()) << first_step.status().message();
    EXPECT_EQ(first_step.value().consumed, 2U);
    ASSERT_EQ(segment_->metadata.snapshot().consumed, 2U);

    submit(*first_, 4);
    submit(*second_, 4);
    auto zero_step = writer_->write_available(*queue_, segment_, soon());
    ASSERT_TRUE(zero_step.ok()) << zero_step.status().message();
    EXPECT_TRUE(zero_step.value().legal_boundary);
    EXPECT_EQ(zero_step.value().consumed, 0U);
    EXPECT_TRUE(writer_->has_pending_tail());
    EXPECT_EQ(segment_->metadata.snapshot().consumed, 2U);
    EXPECT_EQ(budget_->snapshot().records, 2U);
}

TEST_F(PipelineWriterTest, EmptyK0BoundaryIsRejectedWithoutReplay) {
    prepare(R"({"mode":"legal_k0_empty"})");
    submit(*first_, 4);
    auto step = writer_->write_available(*queue_, segment_, soon());
    ASSERT_TRUE(step.ok()) << step.status().message();
    EXPECT_NE(step.value().failure, StatusCode::Ok);
    EXPECT_EQ(step.value().consumed, 0U);
    EXPECT_EQ(step.value().unknown, 1U);
    EXPECT_FALSE(writer_->has_pending_tail());
    EXPECT_EQ(budget_->snapshot().records, 0U);
    EXPECT_EQ(queue_->snapshot().queued_records, 0U);
}

TEST_F(PipelineWriterTest, InvalidProviderOutcomeMarksWholeBatchUnknown) {
    prepare(R"({"mode":"invalid_output"})");
    submit(*first_, 4);
    submit(*second_, 4);
    auto step = writer_->write_available(*queue_, segment_, soon());
    ASSERT_TRUE(step.ok()) << step.status().message();
    EXPECT_NE(step.value().failure, StatusCode::Ok);
    EXPECT_EQ(step.value().consumed, 0U);
    EXPECT_EQ(step.value().unknown, 2U);
    EXPECT_EQ(segment_->metadata.snapshot().unknown, 2U);
    EXPECT_FALSE(writer_->has_pending_tail());
}

TEST_F(PipelineWriterTest, FullNonOkStillPreservesConsumptionButForbidsSeal) {
    prepare(R"({"mode":"full_failed"})");
    submit(*first_, 4);
    submit(*second_, 4);
    auto step = writer_->write_available(*queue_, segment_, soon());
    ASSERT_TRUE(step.ok()) << step.status().message();
    EXPECT_NE(step.value().failure, StatusCode::Ok);
    EXPECT_EQ(step.value().consumed, 2U);
    EXPECT_EQ(step.value().unknown, 0U);
    close_segment();
    EXPECT_FALSE(writer_->seal(segment_, soon()).ok());
    EXPECT_EQ(segment_->metadata.snapshot().consumed, 2U);
}

TEST_F(PipelineWriterTest, LateNativeReturnSettlesTheOriginalBatchOnce) {
    prepare(R"({"mode":"late_write","delay_ms":20})");
    submit(*first_, 4);
    const auto short_deadline = plugin::Deadline::after(1ms).value();
    auto step = writer_->write_available(*queue_, segment_, short_deadline);
    ASSERT_TRUE(step.ok()) << step.status().message();
    EXPECT_EQ(step.value().failure, StatusCode::Ok);
    EXPECT_EQ(step.value().consumed, 1U);
    EXPECT_EQ(segment_->metadata.snapshot().consumed, 1U);
    EXPECT_EQ(budget_->snapshot().records, 0U);
    EXPECT_EQ(pool_->snapshot().live_buffers, 0U);
}

TEST_F(PipelineWriterTest, ActualNextRecordControlsTheInputHardEnvelope) {
    auto cfg = envelope();
    cfg.max_record_bytes = 8;
    cfg.max_batch_bytes = 12;
    cfg.max_batch_records = 1;
    cfg.max_segment_input_bytes = 12;
    prepare_with(cfg);

    submit(*first_, 8);
    auto first = writer_->write_available(*queue_, segment_, soon());
    ASSERT_TRUE(first.ok()) << first.status().message();
    EXPECT_EQ(first.value().consumed, 1U);
    EXPECT_FALSE(first.value().segment_full);
    EXPECT_FALSE(writer_->hard_envelope_reached());
    EXPECT_EQ(segment_->capacity_snapshot().input_bytes, 8U);

    submit(*second_, 4);
    auto second = writer_->write_available(*queue_, segment_, soon());
    ASSERT_TRUE(second.ok()) << second.status().message();
    EXPECT_EQ(second.value().consumed, 1U);
    EXPECT_FALSE(second.value().segment_full);
    EXPECT_FALSE(writer_->hard_envelope_reached());
    EXPECT_EQ(segment_->capacity_snapshot().input_bytes, 12U);

    submit(*first_, 4);
    auto third = writer_->write_available(*queue_, segment_, soon());
    ASSERT_TRUE(third.ok()) << third.status().message();
    EXPECT_TRUE(third.value().segment_full);
    EXPECT_TRUE(writer_->hard_envelope_reached());
    EXPECT_EQ(third.value().consumed, 0U);
    EXPECT_EQ(segment_->capacity_snapshot().input_bytes, 12U);
}

TEST_F(PipelineWriterTest, ObserverDeadlineRetainsOwnerUntilActualNativeReturn) {
    prepare(R"({"mode":"late_write","delay_ms":200})");
    submit(*first_, 4);
    const auto short_deadline = plugin::Deadline::after(1ms).value();
    auto pending = std::async(std::launch::async, [&] {
        return writer_->write_available(*queue_, segment_, short_deadline);
    });
    for (int i = 0; i < 50 && budget_->snapshot().records != 1; ++i) {
        std::this_thread::sleep_for(2ms);
    }
    EXPECT_EQ(budget_->snapshot().records, 1U);
    EXPECT_EQ(pool_->snapshot().live_buffers, 1U);
    EXPECT_EQ(segment_->metadata.snapshot().consumed, 0U);
    auto step = pending.get();
    ASSERT_TRUE(step.ok()) << step.status().message();
    EXPECT_EQ(step.value().consumed, 1U);
    EXPECT_EQ(segment_->metadata.snapshot().consumed, 1U);
    EXPECT_EQ(budget_->snapshot().records, 0U);
    EXPECT_EQ(pool_->snapshot().live_buffers, 0U);
}

TEST_F(PipelineWriterTest, AbortRetainsActualBufferedBytesUntilRealReturn) {
    const auto entered = root_ / "abort.entered";
    const auto release = root_ / "abort.release";
    const std::string config = std::string(R"({"mode":"buffered","abort_entered_path":")") +
                               entered.string() + R"(","abort_release_path":")" + release.string() +
                               R"("})";
    prepare(config);

    for (int i = 0; i < 4; ++i) {
        submit(*first_, 4);
    }
    for (int i = 0; i < 8 && segment_->metadata.snapshot().consumed < 4; ++i) {
        auto step = writer_->write_available(*queue_, segment_, soon());
        ASSERT_TRUE(step.ok()) << step.status().message();
        if (step.value().consumed == 0 && !step.value().control_processed) {
            break;
        }
    }
    const auto buffered = segment_->metadata.snapshot();
    ASSERT_EQ(buffered.consumed, 4U);
    ASSERT_TRUE(buffered.current_output.has_value());
    EXPECT_EQ(buffered.buffered_bytes, 16U);

    // The Abort native call blocks after the Writer sampled current facts.
    auto pending =
        std::async(std::launch::async, [&] { return writer_->abort_segment(segment_, soon()); });
    for (int i = 0; i < 2000 && !fs::exists(entered); ++i) {
        std::this_thread::sleep_for(1ms);
    }
    ASSERT_TRUE(fs::exists(entered));

    const auto during = segment_->metadata.snapshot();
    EXPECT_EQ(during.consumed, 4U);
    EXPECT_EQ(during.buffered_bytes, 16U);  // actual Storage buffered state, not zeroed
    EXPECT_EQ(during.first_failure_status, StatusCode::Ok);
    EXPECT_FALSE(during.final_output.has_value());
    EXPECT_FALSE(during.final_output_unknown);

    { std::ofstream(release).put('1'); }
    auto aborted = pending.get();
    ASSERT_TRUE(aborted.ok()) << aborted.status().message();
    const auto done = segment_->metadata.snapshot();
    EXPECT_EQ(done.consumed, 4U);
    ASSERT_TRUE(done.final_output.has_value());
    EXPECT_EQ(done.final_output->output_units, 0U);
    EXPECT_FALSE(done.final_output_unknown);
}

TEST_F(PipelineWriterTest, ConsumeLatchRetainsOwnerUntilRealNativeReturn) {
    const auto entered = root_ / "write.entered";
    const auto release = root_ / "write.release";
    const std::string config = std::string(R"({"mode":"normal","write_entered_path":")") +
                               entered.string() + R"(","write_release_path":")" + release.string() +
                               R"("})";
    prepare(config);
    submit(*first_, 4);
    const auto short_deadline = plugin::Deadline::after(1ms).value();
    auto pending = std::async(std::launch::async, [&] {
        return writer_->write_available(*queue_, segment_, short_deadline);
    });
    for (int i = 0; i < 2000 && !fs::exists(entered); ++i) {
        std::this_thread::sleep_for(1ms);
    }
    ASSERT_TRUE(fs::exists(entered));

    // Observer deadline expires while the native consume is still in flight: the
    // owner, budget and payload backing must remain pinned.
    EXPECT_EQ(budget_->snapshot().records, 1U);
    EXPECT_EQ(pool_->snapshot().live_buffers, 1U);
    EXPECT_EQ(segment_->metadata.snapshot().consumed, 0U);

    { std::ofstream(release).put('1'); }
    auto step = pending.get();
    ASSERT_TRUE(step.ok()) << step.status().message();
    EXPECT_EQ(step.value().consumed, 1U);
    EXPECT_EQ(segment_->metadata.snapshot().consumed, 1U);
    EXPECT_EQ(budget_->snapshot().records, 0U);
    EXPECT_EQ(pool_->snapshot().live_buffers, 0U);
}

TEST_F(PipelineWriterTest, FullLegalPrefixRetainsCutAndBlocksEveryQueuedControlUntilRealSeal) {
    prepare(R"({"mode":"legal_full_once"})");
    submit(*first_, 4);
    auto step = writer_->write_available(*queue_, segment_, soon());
    ASSERT_TRUE(step.ok());
    ASSERT_TRUE(step.value().legal_boundary);
    EXPECT_EQ(step.value().consumed, 1U);
    EXPECT_FALSE(writer_->has_pending_tail());
    EXPECT_EQ(writer_->legal_cut_records(), 1U);
    EXPECT_EQ(budget_->snapshot().records, 0U);
    auto descriptor_reply = std::make_shared<pipeline::ControlReply<void>>();
    auto descriptor_slot = queue_->reserve_control();
    ASSERT_TRUE(descriptor_slot.ok());
    queue_->publish_control(
        std::move(descriptor_slot.value()),
        pipeline::DescriptorControlItem{first_->active_descriptor, soon(), 7, descriptor_reply});
    auto boundary_reply =
        std::make_shared<pipeline::ControlReply<pipeline::BoundaryControlOutcome>>();
    auto boundary_slot = queue_->reserve_control();
    ASSERT_TRUE(boundary_slot.ok());
    pipeline::BoundaryControlItem boundary;
    boundary.reply = boundary_reply;
    unsigned effects = 0;
    writer_->install_boundary_dispatch(
        [&](const auto&) -> rodaq::Result<pipeline::BoundaryControlOutcome> {
            ++effects;
            return pipeline::BoundaryControlOutcome{};
        });
    queue_->publish_control(std::move(boundary_slot.value()), std::move(boundary));
    submit(*second_, 4);
    auto terminal_reply = std::make_shared<pipeline::ControlReply<void>>();
    auto terminal = queue_->reserve_terminal_cut();
    ASSERT_TRUE(terminal.ok());
    queue_->publish_terminal_cut(
        std::move(terminal.value()),
        pipeline::DrainCutItem{RODAQ_SEAL_REASON_STOP, 7, 2, terminal_reply});
    for (unsigned i = 0; i < 3; ++i) {
        EXPECT_FALSE(writer_->process_head_control(*queue_).value());
        const auto repeated = writer_->write_available(*queue_, segment_, soon());
        ASSERT_TRUE(repeated.ok());
        EXPECT_TRUE(repeated.value().legal_boundary);
        EXPECT_EQ(repeated.value().consumed, 0U);
    }
    EXPECT_FALSE(descriptor_reply->settled());
    EXPECT_FALSE(boundary_reply->dispatched());
    EXPECT_FALSE(terminal_reply->settled());
    EXPECT_EQ(effects, 0U);
    EXPECT_EQ(queue_->snapshot().queued_records, 1U);
    EXPECT_EQ(budget_->snapshot().records, 1U);
    EXPECT_EQ(pool_->snapshot().live_buffers, 1U);
    close_segment();
    auto sealed = writer_->seal(segment_, soon());
    ASSERT_TRUE(sealed.ok()) << sealed.status().message();
    EXPECT_EQ(writer_->legal_cut_records(), 0U);
    EXPECT_TRUE(writer_->process_head_control(*queue_).value());
    // The terminal close fenced this generation. Its queued descriptor is
    // cancelled only after the old native cut has actually been sealed.
    EXPECT_EQ(descriptor_reply->wait(soon()).status().code(), StatusCode::InvalidState);
    EXPECT_TRUE(writer_->process_head_control(*queue_).value());
    EXPECT_EQ(effects, 1U);
    EXPECT_FALSE(writer_->process_head_control(*queue_).value());
    EXPECT_FALSE(terminal_reply->settled());
    auto next = new_segment(8);
    ASSERT_TRUE(next.ok());
    ASSERT_TRUE(writer_->prepare_descriptor(next.value(), second_->active_descriptor, soon()).ok());
    auto consumed = writer_->write_available(*queue_, next.value(), soon());
    ASSERT_TRUE(consumed.ok());
    EXPECT_EQ(consumed.value().consumed, 1U);
    EXPECT_FALSE(consumed.value().legal_boundary);
    EXPECT_TRUE(writer_->process_head_control(*queue_).value());
    EXPECT_TRUE(terminal_reply->wait(soon()).ok());
    EXPECT_EQ(budget_->snapshot().records, 0U);
    EXPECT_EQ(pool_->snapshot().live_buffers, 0U);
    next.value()->close_admission();
    ASSERT_TRUE(writer_->seal(next.value(), soon()).ok());
}
