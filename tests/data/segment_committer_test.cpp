#include "data/data_catalog.hpp"
#include "download/tar_stream.hpp"
#include "persistence/digest.hpp"
#include "data/segment_committer.hpp"
#include "data/startup_scan.hpp"
#include "daq/composition.hpp"
#include "execution_lane.hpp"
#include "manifest_fixture.hpp"
#include "persistence/atomic_file.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <unistd.h>
#include <memory>
#include <string>
#include <optional>

namespace {

namespace data = rodaq::data;
namespace persistence = rodaq::persistence;
namespace fs = std::filesystem;
using rodaq::StatusCode;
using namespace std::chrono_literals;

class SegmentCommitterTest : public testing::Test {
protected:
    void SetUp() override {
        std::array<char, 40> pattern{};
        const std::string prefix = "/tmp/rodaq-commit-XXXXXX";
        std::copy(prefix.begin(), prefix.end(), pattern.begin());
        const auto* created = mkdtemp(pattern.data());
        ASSERT_NE(created, nullptr);
        root_ = created;
        auto accounting = data::VolumeCapacity::create({1000000, 1000000, 0, 100, 16, 16, 32});
        ASSERT_TRUE(accounting.ok());
        volume_capacity_ = std::make_shared<data::VolumeCapacity>(std::move(accounting.value()));
        auto probe = volume_capacity_->begin_space_sample(100);
        ASSERT_TRUE(probe.ok());
        ASSERT_TRUE(volume_capacity_->finish_space_sample(probe.value(), 1000000, 100).ok());
        fs::create_directory(root_ / "volume");
        auto volume = data::ManagedVolume::open(root_ / "volume", data::VolumeOpenMode::Initialize);
        ASSERT_TRUE(volume.ok());
        volume_ = std::move(volume.value());
        auto staging = volume_->create_staging(7);
        ASSERT_TRUE(staging.ok());
        staging_ = staging.value();
        std::ofstream(staging_ / "data.mcap", std::ios::binary) << "abc";
        seal_.files = {{"data.mcap", 3}};
        seal_.total_physical_bytes = 3;
        seal_.final_output.unit_name[0] = 'r';
        seal_.final_output.output_units = 1;
        envelope_.header.struct_size = sizeof(envelope_);
        envelope_.max_files = 1;
        envelope_.max_dirs = 0;
        envelope_.max_tree_depth = 1;
        envelope_.max_relative_path_bytes = 32;
        envelope_.max_total_path_bytes = 32;
        envelope_.max_segment_file_bytes = 1024;
        manifest_.identity = rodaq::test::manifest_identity(7);
        manifest_.identity.volume_id = volume_->identity();
        auto descriptor = rodaq::test::manifest_descriptor();
        descriptor.accepted_records = 2;
        manifest_.descriptors = {descriptor};
        manifest_.input_coverage = {{1, 2, 2, 0, 0, 10, 11}};
        manifest_.output_summary = {"record", 2, 0, 0};
        manifest_.first_receive_monotonic = 100;
        manifest_.last_receive_monotonic = 200;
        manifest_.min_receive_realtime = 1100;
        manifest_.max_receive_realtime = 1200;
        manifest_.recording_begin_ns = 1090;
        manifest_.recording_end_ns = 1190;
    }

    void TearDown() override {
        volume_.reset();
        if (const auto* archive = std::getenv("RODAQ_D4_ARTIFACT_ROOT")) {
            const auto* info = testing::UnitTest::GetInstance()->current_test_info();
            auto name = std::string(info->test_suite_name()) + "_" + info->name();
            std::replace(name.begin(), name.end(), '/', '_');
            const auto destination = fs::path(archive) / name;
            fs::create_directories(destination);
            fs::copy(
                root_, destination / "fixture",
                fs::copy_options::recursive | fs::copy_options::copy_symlinks);
        }
        std::error_code ignored;
        fs::remove_all(root_, ignored);
    }

    rodaq::Result<std::unique_ptr<data::SegmentCommitter>> prepare(
        persistence::FileFaultHook faults = {},
        rodaq::DurabilityProfile durability = rodaq::DurabilityProfile::Normal) {
        auto files = data::SealedFiles::open(volume_, 7, seal_, envelope_, 8192, std::move(faults));
        if (!files.ok()) {
            return files.status();
        }
        manifest_.files = files.value()->evidence();
        auto capacity = volume_capacity_->reserve(8192 + seal_.total_physical_bytes, 100);
        if (!capacity.ok()) {
            return capacity.status();
        }
        capacity.value().mark_effects_possible();
        auto usage = capacity.value().record_usage(seal_.total_physical_bytes, 8192);
        if (!usage.ok()) {
            return usage.status();
        }
        data::CommitReservation reservation{
            std::move(capacity.value()), seal_.total_physical_bytes};
        return data::SegmentCommitter::create(
            files.value(), manifest_, {}, reservation, durability);
    }

    rodaq::Result<data::SealedSegment> handoff() {
        auto capacity = volume_capacity_->reserve(8192 + seal_.total_physical_bytes, 100);
        if (!capacity.ok()) {
            return capacity.status();
        }
        capacity.value().mark_effects_possible();
        manifest_.files.clear();
        for (const auto& file : seal_.files) {
            manifest_.files.push_back({file.relative_path, file.physical_size});
        }
        return data::SealedSegment{
            1,
            manifest_.identity.segment_id,
            manifest_.identity.task_id,
            manifest_,
            seal_,
            envelope_,
            {},
            {std::move(capacity.value()), seal_.total_physical_bytes}};
    }

    rodaq::Result<std::shared_ptr<data::DataCatalog>> catalog() {
        data::CatalogOptions options;
        options.volume = volume_;
        options.capacity = volume_capacity_;
        options.max_data = 32;
        return data::DataCatalog::create(options);
    }

    fs::path final_dir() const { return volume_->data_directory() / "7"; }

    fs::path root_;
    fs::path staging_;
    std::shared_ptr<data::ManagedVolume> volume_;
    std::shared_ptr<data::VolumeCapacity> volume_capacity_;
    rodaq::storage::SegmentSealResult seal_;
    rodaq::storage::PrepareConfig envelope_{};
    data::SegmentManifest manifest_;
};

TEST_F(SegmentCommitterTest, AtomicNoReplacePublicationSyncsTreeAndTransfersRetainedCharge) {
    auto prepared = prepare();
    ASSERT_TRUE(prepared.ok()) << prepared.status().message();
    auto& owner = prepared.value();
    EXPECT_FALSE(owner->committed());
    EXPECT_EQ(owner->take_committed_charge().status().code(), StatusCode::InvalidState);
    EXPECT_EQ(volume_capacity_->snapshot().commit_slots, 1U);
    ASSERT_TRUE(owner->commit().ok());
    EXPECT_TRUE(owner->committed());
    EXPECT_EQ(owner->storage_bytes(), 3U);
    EXPECT_FALSE(fs::exists(staging_));
    ASSERT_TRUE(fs::is_directory(final_dir()));

    auto bytes = persistence::read_file(final_dir(), "manifest.json", 8192);
    ASSERT_TRUE(bytes.ok());
    EXPECT_EQ(bytes.value().size(), owner->manifest_bytes());
    auto decoded = data::decode_manifest(bytes.value(), {});
    ASSERT_TRUE(decoded.ok());
    EXPECT_EQ(decoded.value().identity.segment_id, 7ULL);

    EXPECT_EQ(owner->commit().status().code(), StatusCode::InvalidState);
    const auto retained_bytes = owner->storage_bytes() + owner->manifest_bytes();
    EXPECT_EQ(volume_capacity_->snapshot().actual_bytes, retained_bytes);

    auto retained = owner->take_committed_charge();
    ASSERT_TRUE(retained.ok());
    EXPECT_EQ(volume_capacity_->snapshot().commit_slots, 0U);
    EXPECT_EQ(volume_capacity_->snapshot().actual_bytes, retained_bytes);
    EXPECT_EQ(volume_capacity_->snapshot().data_slots, 1U);
    EXPECT_EQ(owner->take_committed_charge().status().code(), StatusCode::InvalidState);
    ASSERT_TRUE(retained.value().release_after_delete().ok());
    EXPECT_EQ(volume_capacity_->snapshot().data_slots, 0U);
    EXPECT_EQ(volume_capacity_->snapshot().actual_bytes, 0U);
}

TEST_F(SegmentCommitterTest, NormalProfileCommitsAtomicallyWithoutMandatoryFsync) {
    auto prepared = prepare([](auto step) {
        return (step == persistence::FileStep::SyncFile ||
                step == persistence::FileStep::SyncDirectory)
                   ? EIO
                   : 0;
    });
    ASSERT_TRUE(prepared.ok());
    ASSERT_TRUE(prepared.value()->commit().ok());
    EXPECT_TRUE(prepared.value()->committed());
    EXPECT_FALSE(fs::exists(staging_));
    EXPECT_TRUE(fs::is_directory(final_dir()));
    EXPECT_TRUE(fs::is_regular_file(final_dir() / "manifest.json"));
}

TEST_F(SegmentCommitterTest, PowerLossHardenedTreeSyncFailureNeverPublishesFinalDirectory) {
    auto prepared = prepare(
        [](auto step) { return step == persistence::FileStep::SyncFile ? EIO : 0; },
        rodaq::DurabilityProfile::PowerLossHardened);
    ASSERT_TRUE(prepared.ok());
    EXPECT_FALSE(prepared.value()->commit().ok());
    EXPECT_FALSE(prepared.value()->committed());
    EXPECT_FALSE(fs::exists(final_dir()));
    EXPECT_TRUE(fs::exists(staging_));
}

TEST_F(SegmentCommitterTest, ExistingFinalDirectoryIsNeverOverwrittenOrAdopted) {
    fs::create_directory(final_dir());
    std::ofstream(final_dir() / "sentinel") << "keep";
    auto prepared = prepare();
    ASSERT_TRUE(prepared.ok());
    EXPECT_EQ(prepared.value()->commit().status().code(), StatusCode::Conflict);
    EXPECT_FALSE(prepared.value()->committed());
    EXPECT_TRUE(fs::exists(final_dir() / "sentinel"));
    EXPECT_FALSE(fs::exists(final_dir() / "manifest.json"));
    EXPECT_TRUE(fs::exists(staging_ / "data.mcap"));
}

TEST_F(SegmentCommitterTest, UnknownOrUnconsumedOrZeroOutputCannotEnterNormalCommit) {
    manifest_.input_coverage[0] = {1, 2, 1, 0, 1, 10, 11};
    EXPECT_EQ(prepare().status().code(), StatusCode::DataLoss);
    manifest_.input_coverage[0] = {1, 2, 1, 1, 0, 10, 11};
    EXPECT_EQ(prepare().status().code(), StatusCode::DataLoss);
    manifest_.input_coverage[0] = {1, 2, 2, 0, 0, 10, 11};
    manifest_.output_summary = {"record", 0, 0, 0};
    EXPECT_EQ(prepare().status().code(), StatusCode::DataLoss);
    manifest_.output_summary = {"record", 2, 0, 1};
    EXPECT_EQ(prepare().status().code(), StatusCode::DataLoss);
    EXPECT_FALSE(fs::exists(staging_ / "manifest.json"));
}

TEST_F(SegmentCommitterTest, FileResizeBeforeRenameIsDetectedAndBlocksPublication) {
    auto prepared = prepare([this, publishes = 0](auto step) mutable {
        if (step == persistence::FileStep::Publish && ++publishes == 2) {
            std::ofstream(staging_ / "data.mcap", std::ios::trunc) << "mutated-longer";
        }
        return 0;
    });
    ASSERT_TRUE(prepared.ok());
    EXPECT_EQ(prepared.value()->commit().status().code(), StatusCode::DataLoss);
    EXPECT_FALSE(fs::exists(final_dir()));
}

// A closed or full Commit lane must return the original move-only owner.
struct BlockingWork final : rodaq::Work {
    std::promise<void> started;
    std::shared_future<void> released;
    explicit BlockingWork(std::shared_future<void> done) : released(std::move(done)) {}
    void run() noexcept override {
        started.set_value();
        released.wait();
    }
};

struct LaneGuard {
    std::shared_ptr<rodaq::ExecutionLane> lane;
    std::promise<void> release;
    bool released{false};
    explicit LaneGuard(std::shared_ptr<rodaq::ExecutionLane> owner) : lane(std::move(owner)) {}
    void unblock() {
        if (!released) {
            release.set_value();
            released = true;
        }
    }
    ~LaneGuard() {
        unblock();
        (void)lane->shutdown(std::chrono::steady_clock::now() + 2s);
    }
};

TEST_F(SegmentCommitterTest, ClosedCommitLaneReturnsOwnerAndAbortReleasesOnlyAfterCleanup) {
    auto cat = catalog();
    ASSERT_TRUE(cat.ok());
    auto lane = rodaq::ExecutionLane::create(1, 1);
    ASSERT_TRUE(lane.ok());
    ASSERT_TRUE(lane.value()->shutdown(std::chrono::steady_clock::now() + 2s).ok());
    auto input = handoff();
    ASSERT_TRUE(input.ok());
    std::optional<data::SealedSegment> sealed(std::move(input.value()));
    bool ack = false;
    auto result =
        rodaq::daq::submit_commit(cat.value(), lane.value(), 10ms, sealed, [&] { ack = true; });
    EXPECT_EQ(result.status().code(), StatusCode::InvalidState);
    ASSERT_TRUE(sealed);
    EXPECT_FALSE(ack);
    EXPECT_TRUE(fs::exists(staging_));
    EXPECT_EQ(volume_capacity_->snapshot().commit_bytes, 8195U);
    EXPECT_EQ(volume_capacity_->snapshot().actual_bytes, 0U);
    ASSERT_TRUE(cat.value()->abort(*sealed).ok());
    sealed.reset();
    EXPECT_FALSE(fs::exists(staging_));
    EXPECT_EQ(volume_capacity_->snapshot().commit_bytes, 0U);
    EXPECT_EQ(volume_capacity_->snapshot().orphaned_reservations, 0U);
}

TEST_F(SegmentCommitterTest, FullCommitLaneReturnsOwnerAndAdmittedTimeoutRetainsIt) {
    auto cat = catalog();
    ASSERT_TRUE(cat.ok());
    auto lane = rodaq::ExecutionLane::create(1, 1);
    ASSERT_TRUE(lane.ok());
    LaneGuard guard{lane.value()};
    auto released = guard.release.get_future().share();
    auto blocking = std::make_shared<BlockingWork>(released);
    auto started = blocking->started.get_future();
    ASSERT_TRUE(guard.lane->submit(blocking).ok());
    ASSERT_EQ(started.wait_for(2s), std::future_status::ready);
    auto queued = std::make_shared<BlockingWork>(released);
    auto queued_started = queued->started.get_future();
    ASSERT_TRUE(guard.lane->submit(queued).ok());
    auto input = handoff();
    ASSERT_TRUE(input.ok());
    std::optional<data::SealedSegment> sealed(std::move(input.value()));
    auto result = rodaq::daq::submit_commit(cat.value(), guard.lane, 10ms, sealed, {});
    EXPECT_EQ(result.status().code(), StatusCode::ResourceExhausted);
    ASSERT_TRUE(sealed);
    EXPECT_EQ(volume_capacity_->snapshot().commit_bytes, 8195U);
    guard.unblock();
    ASSERT_EQ(queued_started.wait_for(2s), std::future_status::ready);
    ASSERT_TRUE(guard.lane->wait_idle(std::chrono::steady_clock::now() + 2s).ok());

    // Hold the worker with a fresh promise while the Commit is actually queued.
    std::promise<void> unblock;
    auto held = std::make_shared<BlockingWork>(unblock.get_future().share());
    auto held_started = held->started.get_future();
    ASSERT_TRUE(guard.lane->submit(held).ok());
    // Always release the worker before an assertion can leave this scope.
    const auto ready = held_started.wait_for(2s);
    auto acknowledged = std::make_shared<std::atomic<bool>>(false);
    auto timed = rodaq::daq::submit_commit(
        cat.value(), guard.lane, 1ms, sealed, [acknowledged] { *acknowledged = true; });
    const auto pending = volume_capacity_->snapshot();
    const bool staging_exists = fs::exists(staging_);
    const bool early_ack = acknowledged->load();
    unblock.set_value();
    ASSERT_TRUE(guard.lane->wait_idle(std::chrono::steady_clock::now() + 2s).ok());
    EXPECT_EQ(ready, std::future_status::ready);
    EXPECT_EQ(timed.status().code(), StatusCode::DeadlineExceeded);
    EXPECT_FALSE(sealed);
    EXPECT_TRUE(staging_exists);
    EXPECT_FALSE(early_ack);
    EXPECT_EQ(pending.commit_slots, 1U);
    EXPECT_TRUE(acknowledged->load());
    EXPECT_EQ(volume_capacity_->snapshot().orphaned_reservations, 0U);
    EXPECT_EQ(volume_capacity_->snapshot().commit_slots, 0U);
    EXPECT_TRUE(fs::is_directory(final_dir()));
}

TEST_F(SegmentCommitterTest, FailedCleanupRetainsChargeAndNeverDeletesPublishedFiles) {
    auto cat = catalog();
    ASSERT_TRUE(cat.ok());
    auto input = handoff();
    ASSERT_TRUE(input.ok());
    fs::create_directory(final_dir());
    std::ofstream(final_dir() / "sentinel") << "keep";
    bool settled = true;
    auto committed = cat.value()->commit(std::move(input.value()), &settled);
    EXPECT_FALSE(committed.ok());
    EXPECT_FALSE(settled);
    EXPECT_TRUE(fs::exists(final_dir() / "sentinel"));
    EXPECT_TRUE(fs::exists(staging_));
    const auto facts = volume_capacity_->snapshot();
    // The failed publication has already written the manifest and converted
    // the reservation into actual usage. Neither the files nor their charge
    // may disappear just because cleanup could not be proven.
    const auto retained_bytes =
        fs::file_size(staging_ / "data.mcap") + fs::file_size(staging_ / "manifest.json");
    EXPECT_EQ(facts.actual_bytes, retained_bytes);
    EXPECT_EQ(facts.commit_bytes, retained_bytes);
    EXPECT_EQ(facts.commit_slots, 1U);
    EXPECT_NE(facts.protection, StatusCode::Ok);
    EXPECT_FALSE(facts.actual_usage_complete);
}

TEST_F(SegmentCommitterTest, DeleteFailuresKeepChargesAndRetryUntilPhysicalSettlement) {
    for (const auto step :
         {data::DeleteStep::RenameToDeleting, data::DeleteStep::RemoveTree,
          data::DeleteStep::SyncParent}) {
        fs::create_directories(staging_);
        std::ofstream(staging_ / "data.mcap", std::ios::binary) << "abc";
        bool inject = true;
        data::CatalogOptions options;
        options.volume = volume_;
        options.capacity = volume_capacity_;
        options.delete_faults = [&](data::DeleteStep actual) {
            if (inject && actual == step) {
                inject = false;
                return EIO;
            }
            return 0;
        };
        auto cat = data::DataCatalog::create(options).value();
        auto input = handoff();
        ASSERT_TRUE(input.ok());
        ASSERT_TRUE(cat->commit(std::move(input.value())).ok());
        const auto retained = volume_capacity_->snapshot().actual_bytes;
        auto failed = cat->delete_data({7}, std::chrono::steady_clock::now() + 2s);
        EXPECT_EQ(failed.status().code(), StatusCode::Unavailable);
        EXPECT_EQ(volume_capacity_->snapshot().actual_bytes, retained);
        EXPECT_EQ(cat->snapshot().delete_failure, StatusCode::Unavailable);
        EXPECT_EQ(cat->snapshot().pending_deletes, 1u);
        EXPECT_EQ(cat->snapshot().pending_delete_bytes, retained);
        if (step == data::DeleteStep::RenameToDeleting) {
            EXPECT_TRUE(cat->get({7}).ok());
        } else {
            EXPECT_EQ(cat->get({7}).status().code(), StatusCode::NotFound);
        }
        auto early = cat->retry_pending_delete(
            manifest_.identity.task_id, std::chrono::steady_clock::now(),
            std::chrono::steady_clock::now() + 2s);
        ASSERT_TRUE(early.ok());
        EXPECT_FALSE(early.value());
        auto retried = cat->retry_pending_delete(
            manifest_.identity.task_id, std::chrono::steady_clock::now() + 2s,
            std::chrono::steady_clock::now() + 2s);
        ASSERT_TRUE(retried.ok());
        if (step == data::DeleteStep::RenameToDeleting) {
            // No background authorization survives a failed pre-rename attempt.
            EXPECT_FALSE(retried.value());
            EXPECT_TRUE(cat->get({7}).ok());
            EXPECT_EQ(volume_capacity_->snapshot().actual_bytes, retained);
            ASSERT_TRUE(cat->delete_data({7}, std::chrono::steady_clock::now() + 2s).ok());
        } else {
            EXPECT_TRUE(retried.value());
        }
        EXPECT_EQ(volume_capacity_->snapshot().actual_bytes, 0u);
        EXPECT_EQ(cat->snapshot().pending_deletes, 0u);
        EXPECT_EQ(cat->snapshot().delete_failure, StatusCode::Ok);
        EXPECT_TRUE(cat->retire_eligible(manifest_.identity.task_id).value());
        auto repeated = cat->retry_pending_delete(
            manifest_.identity.task_id, std::chrono::steady_clock::now() + 60s,
            std::chrono::steady_clock::now() + 2s);
        ASSERT_TRUE(repeated.ok());
        EXPECT_FALSE(repeated.value());
    }
}

TEST_F(SegmentCommitterTest, RetentionUsesTaskTimelineInsteadOfCommitWallClock) {
    auto cat = catalog().value();
    for (const auto id : {7u, 8u}) {
        auto directory = staging_;
        if (id != 7) {
            auto created = volume_->create_staging(id);
            ASSERT_TRUE(created.ok());
            directory = created.value();
        }
        std::ofstream(directory / "data.mcap", std::ios::binary) << "abc";
        manifest_.identity.segment_id = id;
        manifest_.identity.committed_at = rodaq::WallTime{std::chrono::seconds{100 - id}};
        manifest_.recording_begin_ns = (id == 7 ? 100u : 300u) * 1000000ull;
        manifest_.recording_end_ns = (id == 7 ? 200u : 400u) * 1000000ull;
        auto input = handoff();
        ASSERT_TRUE(input.ok());
        ASSERT_TRUE(cat->commit(std::move(input.value())).ok());
    }
    rodaq::RetentionPolicy policy;
    policy.mode = rodaq::RetentionMode::Rolling;
    policy.targets = rodaq::LimitTargets::physical_bytes(1).value();
    auto selected =
        cat->select_retention(manifest_.identity.task_id, manifest_.identity.pipeline_id, policy);
    ASSERT_TRUE(selected.ok());
    ASSERT_TRUE(selected.value().candidate);
    EXPECT_EQ(selected.value().candidate->value, 7u);
    EXPECT_EQ(cat->recording_end(manifest_.identity.task_id).value(), 400000000u);
    policy.targets = rodaq::LimitTargets::both(500ms, 1).value();
    selected =
        cat->select_retention(manifest_.identity.task_id, manifest_.identity.pipeline_id, policy);
    ASSERT_TRUE(selected.ok());
    EXPECT_FALSE(selected.value().candidate);
    EXPECT_FALSE(selected.value().byte_target_satisfied);
}

TEST_F(SegmentCommitterTest, RejectedPhysicalEvidenceCleansStagingBeforeSettlement) {
    auto cat = catalog();
    ASSERT_TRUE(cat.ok());
    auto input = handoff();
    ASSERT_TRUE(input.ok());
    std::ofstream(staging_ / "data.mcap", std::ios::app) << "wrong-size";
    bool settled = false;
    auto result = cat.value()->commit(std::move(input.value()), &settled);
    EXPECT_FALSE(result.ok());
    EXPECT_TRUE(settled);
    EXPECT_FALSE(fs::exists(staging_));
    EXPECT_FALSE(fs::exists(final_dir()));
    EXPECT_EQ(volume_capacity_->snapshot().commit_bytes, 0U);
    EXPECT_EQ(volume_capacity_->snapshot().orphaned_reservations, 0U);
}

TEST_F(SegmentCommitterTest, StartupScanCleansTmpAndDeletingSkipsCorruptAndRebuildsCatalog) {
    // Commit segment 7 cleanly.
    auto prepared = prepare();
    ASSERT_TRUE(prepared.ok());
    ASSERT_TRUE(prepared.value()->commit().ok());
    auto charge = prepared.value()->take_committed_charge();
    ASSERT_TRUE(charge.ok());

    // Create stale .tmp, stale .deleting, and a corrupt final data directory.
    fs::create_directory(volume_->data_directory() / "8.tmp");
    std::ofstream(volume_->data_directory() / "8.tmp/partial.mcap") << "tmp";
    fs::create_directory(volume_->data_directory() / "9.deleting");
    std::ofstream(volume_->data_directory() / "9.deleting/old.mcap") << "del";
    fs::create_directory(volume_->data_directory() / "10");
    std::ofstream(volume_->data_directory() / "10/manifest.json")
        << R"({"format_version":"4.0","invalid":true})";

    auto fresh_cap = std::make_shared<data::VolumeCapacity>(
        data::VolumeCapacity::create({1000000, 1000000, 0, 100, 16, 16, 32}).value());
    data::CatalogOptions opts;
    opts.volume = volume_;
    opts.capacity = fresh_cap;
    opts.max_data = 32;
    auto catalog = data::DataCatalog::create(opts);
    ASSERT_TRUE(catalog.ok());
    auto scanned = catalog.value()->startup_scan();
    ASSERT_TRUE(scanned.ok()) << scanned.status().message();
    EXPECT_EQ(scanned.value().cleaned_tmp, 1U);
    EXPECT_EQ(scanned.value().cleaned_deleting, 1U);
    EXPECT_EQ(scanned.value().corrupt_count, 1U);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "8.tmp"));
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "9.deleting"));
    EXPECT_TRUE(fs::exists(volume_->data_directory() / "10"));
    EXPECT_EQ(catalog.value()->snapshot().visible, 1U);
    EXPECT_EQ(catalog.value()->snapshot().corrupt_data, 1U);
    const rodaq::DataId id7{7};
    const rodaq::DataId id10{10};
    EXPECT_TRUE(catalog.value()->get(id7).ok());
    EXPECT_EQ(catalog.value()->get(id10).status().code(), StatusCode::NotFound);

    // Rename-then-delete with active ReadLease waits/cancels and physically removes.
    auto lease = catalog.value()->acquire(id7, rodaq::DataFileId{1});
    ASSERT_TRUE(lease.ok());
    auto deleting = std::async(std::launch::async, [&] {
        return catalog.value()->delete_data(
            id7, std::chrono::steady_clock::now() + std::chrono::seconds{2});
    });
    // Cancel readers must be noexcept and release waiting delete once handle is released.
    catalog.value()->cancel_readers(id7);
    lease = rodaq::Status(StatusCode::Unavailable, "released");
    ASSERT_TRUE(deleting.get().ok());
    EXPECT_EQ(catalog.value()->snapshot().visible, 0U);
    EXPECT_FALSE(fs::exists(final_dir()));
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7.deleting"));
    EXPECT_EQ(fresh_cap->snapshot().data_slots, 0U);
    EXPECT_EQ(fresh_cap->snapshot().actual_bytes, 0U);
}

TEST_F(SegmentCommitterTest, RuntimeCorruptDataBlocksItsTaskResetAndRetire) {
    auto cat = catalog();
    ASSERT_TRUE(cat.ok());
    auto input = handoff();
    ASSERT_TRUE(input.ok());
    ASSERT_TRUE(cat.value()->commit(std::move(input.value())).ok());
    const auto task = manifest_.identity.task_id;
    ASSERT_TRUE(cat.value()->reset_targets(task).ok());
    ASSERT_FALSE(cat.value()->retire_eligible(task).value());

    std::ofstream(final_dir() / "data.mcap", std::ios::app) << "changed";
    const auto lease = cat.value()->acquire(rodaq::DataId{7}, rodaq::DataFileId{1});
    ASSERT_FALSE(lease.ok());
    EXPECT_EQ(cat.value()->snapshot().corrupt_data, 1U);
    EXPECT_EQ(cat.value()->reset_targets(task).status().code(), StatusCode::DataLoss);
    EXPECT_FALSE(cat.value()->retire_eligible(task).value());
    EXPECT_TRUE(fs::exists(final_dir() / "manifest.json"));
    EXPECT_EQ(cat.value()->recording_end(task).status().code(), StatusCode::Unavailable);
    rodaq::RetentionPolicy rolling;
    rolling.mode = rodaq::RetentionMode::Rolling;
    rolling.targets = rodaq::LimitTargets::physical_bytes(1).value();
    EXPECT_EQ(
        cat.value()
            ->select_retention(task, manifest_.identity.pipeline_id, rolling)
            .status()
            .code(),
        StatusCode::Unavailable);
    EXPECT_EQ(fs::file_size(final_dir() / "data.mcap"), 10U);
}

TEST_F(SegmentCommitterTest, StartupScanExceedingMaxDataFailsClosed) {
    auto prepared = prepare();
    ASSERT_TRUE(prepared.ok());
    ASSERT_TRUE(prepared.value()->commit().ok());

    auto fresh_cap = std::make_shared<data::VolumeCapacity>(
        data::VolumeCapacity::create({1000000, 1000000, 0, 100, 16, 16, 32}).value());
    data::CatalogOptions opts;
    opts.volume = volume_;
    opts.capacity = fresh_cap;
    opts.max_data = 0;  // Invalid or exceeded
    EXPECT_FALSE(data::DataCatalog::create(opts).ok());

    fs::create_directory(volume_->data_directory() / "11");
    std::ofstream(volume_->data_directory() / "11/manifest.json")
        << R"({"format_version":"4.0","invalid":true})";
    opts.max_data = 1;
    auto catalog = data::DataCatalog::create(opts);
    ASSERT_TRUE(catalog.ok());
    EXPECT_EQ(catalog.value()->startup_scan().status().code(), StatusCode::ResourceExhausted);
}

TEST_F(SegmentCommitterTest, StartupScanFailsClosedOnLegacyManifest10BeforeCleaningTmpOrDeleting) {
    // Seed a legacy Manifest 1.0 data directory alongside .tmp and .deleting directories.
    const auto legacy_dir = volume_->data_directory() / "12";
    fs::create_directory(legacy_dir);
    std::ofstream(legacy_dir / "data.mcap", std::ios::binary) << "old";
    std::ofstream(legacy_dir / "manifest.json", std::ios::binary)
        << R"({"format_version":"1.0","segment_id":"12","descriptors":[{"data_profile":2}]})";

    const auto tmp_dir = volume_->data_directory() / "13.tmp";
    fs::create_directory(tmp_dir);
    std::ofstream(tmp_dir / "partial.mcap", std::ios::binary) << "tmp";

    const auto deleting_dir = volume_->data_directory() / "14.deleting";
    fs::create_directory(deleting_dir);
    std::ofstream(deleting_dir / "old.mcap", std::ios::binary) << "del";

    auto fresh_cap = std::make_shared<data::VolumeCapacity>(
        data::VolumeCapacity::create({1000000, 1000000, 0, 100, 16, 16, 32}).value());
    data::CatalogOptions opts;
    opts.volume = volume_;
    opts.capacity = fresh_cap;
    opts.max_data = 32;
    auto catalog = data::DataCatalog::create(opts);
    ASSERT_TRUE(catalog.ok());

    const auto scanned = catalog.value()->startup_scan();
    ASSERT_FALSE(scanned.ok());
    EXPECT_EQ(scanned.status().code(), StatusCode::Unavailable);

    // Zero disk mutation: legacy 1.0 data, .tmp, and .deleting must remain untouched.
    EXPECT_TRUE(fs::is_regular_file(legacy_dir / "manifest.json"));
    EXPECT_TRUE(fs::is_regular_file(legacy_dir / "data.mcap"));
    EXPECT_TRUE(fs::is_regular_file(tmp_dir / "partial.mcap"));
    EXPECT_TRUE(fs::is_regular_file(deleting_dir / "old.mcap"));
    std::ofstream(legacy_dir / "manifest.json", std::ios::binary)
        << R"({"format_version":"2.0","segment_id":"12"})";
    auto second = data::DataCatalog::create(opts);
    ASSERT_TRUE(second.ok());
    EXPECT_EQ(second.value()->startup_scan().status().code(), StatusCode::Unavailable);
    EXPECT_TRUE(fs::is_regular_file(legacy_dir / "data.mcap"));
    EXPECT_TRUE(fs::is_regular_file(tmp_dir / "partial.mcap"));
    EXPECT_TRUE(fs::is_regular_file(deleting_dir / "old.mcap"));
}

// E07 / D01, D09, D10: exercise the actual Core commit and independent TAR reader.
TEST_F(SegmentCommitterTest, NestedTreeCommitReadArchiveRestartAndDelete) {
    const std::string long_path = "data/" + std::string(120, 'a') + "/sample.bin";
    const std::string metadata_path = "meta/info.json";
    fs::remove(staging_ / "data.mcap");
    fs::create_directories((staging_ / long_path).parent_path());
    fs::create_directories((staging_ / metadata_path).parent_path());
    std::ofstream(staging_ / long_path, std::ios::binary) << "abc";
    std::ofstream(staging_ / metadata_path, std::ios::binary) << "{}";
    // Deliberately unordered declaration: stable FileIds use canonical order.
    seal_.files = {{metadata_path, 2}, {long_path, 3}};
    seal_.total_physical_bytes = 5;
    envelope_.max_files = 2;
    envelope_.max_dirs = 3;
    envelope_.max_tree_depth = 3;
    envelope_.max_relative_path_bytes = 256;
    envelope_.max_total_path_bytes = 1024;

    auto cat = catalog();
    ASSERT_TRUE(cat.ok());
    auto input = handoff();
    ASSERT_TRUE(input.ok());
    ASSERT_TRUE(cat.value()->commit(std::move(input.value())).ok());
    auto info = cat.value()->get({7});
    ASSERT_TRUE(info.ok());
    ASSERT_EQ(info.value().files.size(), 2U);
    EXPECT_EQ(info.value().files[0].relative_path, long_path);
    EXPECT_EQ(info.value().files[1].relative_path, metadata_path);
    ASSERT_EQ(info.value().coverage.size(), 1U);
    EXPECT_EQ(info.value().coverage[0].channel_name, "/data");
    EXPECT_TRUE(info.value().coverage[0].schema_name.empty());

    {
        auto tree = cat.value()->acquire_tree({7});
        ASSERT_TRUE(tree.ok());
        auto first = tree.value().open_file({1});
        auto second = tree.value().open_file({2});
        ASSERT_TRUE(first.ok());
        ASSERT_TRUE(second.ok());
        EXPECT_EQ(cat.value()->snapshot().read_leases, 1U);
        EXPECT_EQ(tree.value().open_file({1}).status().code(), StatusCode::ResourceExhausted);
        EXPECT_EQ(
            cat.value()
                ->delete_user_data(
                    manifest_.identity.task_id, {7}, std::chrono::steady_clock::now() + 1s)
                .status()
                .code(),
            StatusCode::Conflict);
        tree = rodaq::Status(StatusCode::Unavailable, "release tree");
        std::array<std::byte, 3> bytes{};
        auto read = first.value().read_at(0, {bytes.data(), bytes.size()});
        ASSERT_TRUE(read.ok());
        ASSERT_EQ(read.value(), 3U);
        EXPECT_EQ(std::string(reinterpret_cast<const char*>(bytes.data()), 3), "abc");
        EXPECT_EQ(cat.value()->snapshot().read_leases, 1U);
    }
    EXPECT_EQ(cat.value()->snapshot().read_leases, 0U);

    const auto archive = root_ / "archive.tar";
    const auto extracted = root_ / "extracted";
    fs::create_directory(extracted);
    {
        auto tree = cat.value()->acquire_tree({7});
        ASSERT_TRUE(tree.ok());
        rodaq::server::TarArchiveStream stream(std::move(tree.value()));
        std::ofstream output(archive, std::ios::binary);
        ASSERT_TRUE(output);
        // Non-block-aligned pull size exercises header and payload fragmentation.
        std::array<std::byte, 37> chunk{};
        for (;;) {
            auto read = stream.read_next({chunk.data(), chunk.size()});
            ASSERT_TRUE(read.ok()) << read.status().message();
            if (read.value() == 0) {
                break;
            }
            output.write(
                reinterpret_cast<const char*>(chunk.data()),
                static_cast<std::streamsize>(read.value()));
            ASSERT_TRUE(output);
        }
        EXPECT_EQ(cat.value()->snapshot().read_leases, 1U);
    }
    ASSERT_EQ(cat.value()->snapshot().read_leases, 0U);
    // An independent GNU tar reader; all paths originate in the private fixture.
    const pid_t child = fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        execl(
            "/usr/bin/tar", "tar", "-xf", archive.c_str(), "-C", extracted.c_str(),
            static_cast<char*>(nullptr));
        _exit(127);
    }
    int status = 0;
    ASSERT_EQ(waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);
    EXPECT_FALSE(fs::exists(extracted / "manifest.json"));
    for (const auto& name : {long_path, metadata_path}) {
        std::ifstream original(final_dir() / name, std::ios::binary);
        std::ifstream restored(extracted / name, std::ios::binary);
        ASSERT_TRUE(original);
        ASSERT_TRUE(restored);
        const std::string a((std::istreambuf_iterator<char>(original)), {});
        const std::string b((std::istreambuf_iterator<char>(restored)), {});
        EXPECT_EQ(a, b);
        const auto a_digest = persistence::byte_digest(a.data(), a.size());
        const auto b_digest = persistence::byte_digest(b.data(), b.size());
        ASSERT_TRUE(a_digest.ok());
        ASSERT_TRUE(b_digest.ok());
        EXPECT_EQ(a_digest.value(), b_digest.value());
    }
    {
        auto tree = cat.value()->acquire_tree({7});
        ASSERT_TRUE(tree.ok());
        rodaq::server::TarArchiveStream stream(std::move(tree.value()));
        std::array<std::byte, 37> chunk{};
        ASSERT_TRUE(stream.read_next({chunk.data(), chunk.size()}).ok());
        stream.request_cancel();
        EXPECT_EQ(
            stream.read_next({chunk.data(), chunk.size()}).status().code(),
            StatusCode::InvalidState);
        EXPECT_EQ(cat.value()->snapshot().read_leases, 1U);
    }

    auto fresh_cap = std::make_shared<data::VolumeCapacity>(
        data::VolumeCapacity::create({1000000, 1000000, 0, 100, 16, 16, 32}).value());
    data::CatalogOptions opts;
    opts.volume = volume_;
    opts.capacity = fresh_cap;
    auto restarted = data::DataCatalog::create(opts);
    ASSERT_TRUE(restarted.ok());
    auto scanned = restarted.value()->startup_scan();
    ASSERT_TRUE(scanned.ok());
    auto recovered = restarted.value()->get({7});
    ASSERT_TRUE(recovered.ok());
    EXPECT_EQ(recovered.value().files[0].relative_path, long_path);
    EXPECT_EQ(recovered.value().coverage[0].channel_name, info.value().coverage[0].channel_name);
    EXPECT_EQ(
        recovered.value().output_summary.output_units, info.value().output_summary.output_units);
    ASSERT_TRUE(restarted.value()
                    ->delete_user_data(
                        manifest_.identity.task_id, {7}, std::chrono::steady_clock::now() + 1s)
                    .ok());
    EXPECT_FALSE(fs::exists(final_dir()));
    EXPECT_EQ(fresh_cap->snapshot().data_slots, 0U);
}

// A shared Data lease remains charged during a real, deliberately delayed child read.
TEST_F(SegmentCommitterTest, CancelledTreeRetainsLeaseUntilChildReadActuallyReturns) {
    std::promise<void> entered;
    std::promise<void> allow_return;
    auto ready = entered.get_future();
    auto proceed = allow_return.get_future().share();
    data::CatalogOptions opts;
    opts.volume = volume_;
    opts.capacity = volume_capacity_;
    opts.max_read_leases = 1;
    opts.read_faults = [&](data::ReadStep step) {
        if (step == data::ReadStep::Reading) {
            entered.set_value();
            proceed.wait();
        }
        return 0;
    };
    auto cat = data::DataCatalog::create(opts);
    ASSERT_TRUE(cat.ok());
    auto input = handoff();
    ASSERT_TRUE(input.ok());
    ASSERT_TRUE(cat.value()->commit(std::move(input.value())).ok());
    auto tree = cat.value()->acquire_tree({7});
    ASSERT_TRUE(tree.ok());
    auto child = tree.value().open_file({1});
    ASSERT_TRUE(child.ok());
    std::array<std::byte, 3> bytes{};
    auto reading = std::async(std::launch::async, [&] {
        return child.value().read_at(0, {bytes.data(), bytes.size()});
    });
    const bool entered_read = ready.wait_for(2s) == std::future_status::ready;
    if (entered_read) {
        tree.value().request_cancel();
        EXPECT_EQ(tree.value().open_file({1}).status().code(), StatusCode::InvalidState);
        EXPECT_EQ(cat.value()->snapshot().reads_inflight, 1U);
        EXPECT_EQ(cat.value()->snapshot().read_leases, 1U);
        EXPECT_EQ(
            cat.value()
                ->delete_user_data(
                    manifest_.identity.task_id, {7}, std::chrono::steady_clock::now() + 1s)
                .status()
                .code(),
            StatusCode::Conflict);
    }
    allow_return.set_value();
    auto result = reading.get();
    ASSERT_TRUE(entered_read);
    EXPECT_EQ(result.status().code(), StatusCode::InvalidState);
    EXPECT_EQ(cat.value()->snapshot().reads_inflight, 0U);
    child = rodaq::Status(StatusCode::Unavailable, "release child");
    tree = rodaq::Status(StatusCode::Unavailable, "release tree");
    EXPECT_EQ(cat.value()->snapshot().read_leases, 0U);
    EXPECT_TRUE(cat.value()
                    ->delete_user_data(
                        manifest_.identity.task_id, {7}, std::chrono::steady_clock::now() + 1s)
                    .ok());
}

TEST_F(SegmentCommitterTest, StartupRejectsNonNormalOutputWithoutAdoptingData) {
    auto prepared = prepare();
    ASSERT_TRUE(prepared.ok());
    ASSERT_TRUE(prepared.value()->commit().ok());
    manifest_.output_summary.output_units = 0;
    auto encoded = data::encode_manifest(manifest_, {});
    ASSERT_TRUE(encoded.ok());
    std::ofstream(final_dir() / "manifest.json", std::ios::binary | std::ios::trunc)
        << encoded.value();
    auto fresh_cap = std::make_shared<data::VolumeCapacity>(
        data::VolumeCapacity::create({1000000, 1000000, 0, 100, 16, 16, 32}).value());
    data::CatalogOptions opts;
    opts.volume = volume_;
    opts.capacity = fresh_cap;
    auto cat = data::DataCatalog::create(opts);
    ASSERT_TRUE(cat.ok());
    auto scanned = cat.value()->startup_scan();
    ASSERT_TRUE(scanned.ok());
    EXPECT_EQ(scanned.value().corrupt_count, 1U);
    EXPECT_EQ(cat.value()->snapshot().visible, 0U);
    EXPECT_TRUE(fs::exists(final_dir() / "data.mcap"));
}

TEST_F(SegmentCommitterTest, PublishedButParentSyncFailedRetainsActualChargeAndRecovers) {
    data::CatalogOptions opts;
    opts.volume = volume_;
    opts.capacity = volume_capacity_;
    opts.durability = rodaq::DurabilityProfile::PowerLossHardened;
    opts.commit_faults = [&](persistence::FileStep step) {
        return step == persistence::FileStep::SyncDirectory && fs::exists(final_dir()) ? EIO : 0;
    };
    auto cat = data::DataCatalog::create(opts);
    ASSERT_TRUE(cat.ok());
    auto input = handoff();
    ASSERT_TRUE(input.ok());
    bool settled = false;
    auto committed = cat.value()->commit(std::move(input.value()), &settled);
    EXPECT_FALSE(committed.ok());
    EXPECT_TRUE(settled);
    ASSERT_TRUE(fs::exists(final_dir() / "manifest.json"));
    EXPECT_FALSE(fs::exists(staging_));
    EXPECT_EQ(cat.value()->snapshot().visible, 0U);
    EXPECT_FALSE(cat.value()->retire_eligible(manifest_.identity.task_id).value());
    EXPECT_FALSE(cat.value()
                     ->delete_user_data(
                         manifest_.identity.task_id, {7}, std::chrono::steady_clock::now() + 1s)
                     .ok());
    const auto facts = volume_capacity_->snapshot();
    EXPECT_EQ(facts.data_slots, 1U);
    EXPECT_EQ(facts.commit_slots, 0U);
    EXPECT_EQ(facts.orphaned_reservations, 0U);
    EXPECT_EQ(
        facts.actual_bytes,
        fs::file_size(final_dir() / "manifest.json") + fs::file_size(final_dir() / "data.mcap"));
    EXPECT_NE(facts.protection, StatusCode::Ok);
    EXPECT_EQ(
        cat.value()->recording_end(manifest_.identity.task_id).status().code(),
        StatusCode::Unavailable);
    rodaq::RetentionPolicy policy;
    policy.mode = rodaq::RetentionMode::Rolling;
    policy.targets = rodaq::LimitTargets::physical_bytes(1).value();
    EXPECT_EQ(
        cat.value()
            ->select_retention(manifest_.identity.task_id, manifest_.identity.pipeline_id, policy)
            .status()
            .code(),
        StatusCode::Unavailable);

    auto fresh_cap = std::make_shared<data::VolumeCapacity>(
        data::VolumeCapacity::create({1000000, 1000000, 0, 100, 16, 16, 32}).value());
    opts.capacity = fresh_cap;
    opts.commit_faults = {};
    auto recovered = data::DataCatalog::create(opts);
    ASSERT_TRUE(recovered.ok());
    ASSERT_TRUE(recovered.value()->startup_scan().ok());
    EXPECT_TRUE(recovered.value()->get({7}).ok());
    EXPECT_EQ(fresh_cap->snapshot().actual_bytes, facts.actual_bytes);
}

TEST_F(SegmentCommitterTest, CrashBeforeRenameLeavesOnlyStagingForRecovery) {
    const pid_t child = fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        unsigned publishes = 0;
        auto prepared = prepare([&](persistence::FileStep step) {
            if (step == persistence::FileStep::Publish && ++publishes == 2) {
                // Only this isolated fixture child is terminated.
                raise(SIGKILL);
            }
            return 0;
        });
        if (prepared.ok()) {
            (void)prepared.value()->commit();
        }
        _exit(17);
    }
    int status = 0;
    ASSERT_EQ(waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFSIGNALED(status))
        << "child status=" << status
        << " error=" << persistence::read_file(root_, "child-error", 4096).value();
    ASSERT_EQ(WTERMSIG(status), SIGKILL);
    EXPECT_TRUE(fs::exists(staging_));
    EXPECT_FALSE(fs::exists(final_dir()));
    auto fresh_cap = std::make_shared<data::VolumeCapacity>(
        data::VolumeCapacity::create({1000000, 1000000, 0, 100, 16, 16, 32}).value());
    data::CatalogOptions opts;
    opts.volume = volume_;
    opts.capacity = fresh_cap;
    auto cat = data::DataCatalog::create(opts);
    ASSERT_TRUE(cat.ok());
    auto scanned = cat.value()->startup_scan();
    ASSERT_TRUE(scanned.ok());
    EXPECT_EQ(scanned.value().cleaned_tmp, 1U);
    EXPECT_EQ(cat.value()->snapshot().visible, 0U);
    EXPECT_FALSE(fs::exists(staging_));
}

TEST_F(SegmentCommitterTest, CrashAfterRenameRecoversActualFinalTree) {
    const pid_t child = fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        auto prepared = prepare(
            [&](persistence::FileStep step) {
                if (step == persistence::FileStep::SyncDirectory && fs::exists(final_dir())) {
                    // Only this isolated fixture child is terminated.
                    raise(SIGKILL);
                }
                return 0;
            },
            rodaq::DurabilityProfile::PowerLossHardened);
        if (prepared.ok()) {
            (void)prepared.value()->commit();
        }
        _exit(18);
    }
    int status = 0;
    ASSERT_EQ(waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFSIGNALED(status))
        << "child status=" << status
        << " error=" << persistence::read_file(root_, "child-error", 4096).value();
    ASSERT_EQ(WTERMSIG(status), SIGKILL);
    EXPECT_FALSE(fs::exists(staging_));
    ASSERT_TRUE(fs::exists(final_dir() / "manifest.json"));
    auto fresh_cap = std::make_shared<data::VolumeCapacity>(
        data::VolumeCapacity::create({1000000, 1000000, 0, 100, 16, 16, 32}).value());
    data::CatalogOptions opts;
    opts.volume = volume_;
    opts.capacity = fresh_cap;
    auto cat = data::DataCatalog::create(opts);
    ASSERT_TRUE(cat.ok());
    ASSERT_TRUE(cat.value()->startup_scan().ok());
    ASSERT_TRUE(cat.value()->get({7}).ok());
    EXPECT_EQ(fresh_cap->snapshot().data_slots, 1U);
}

TEST_F(SegmentCommitterTest, DeleteRejectsChangedDataWithoutReleasingCharge) {
    auto cat = catalog();
    ASSERT_TRUE(cat.ok());
    auto input = handoff();
    ASSERT_TRUE(input.ok());
    ASSERT_TRUE(cat.value()->commit(std::move(input.value())).ok());
    const auto retained = volume_capacity_->snapshot().actual_bytes;
    std::ofstream(final_dir() / "data.mcap", std::ios::app) << "changed";
    auto deleted = cat.value()->delete_user_data(
        manifest_.identity.task_id, {7}, std::chrono::steady_clock::now() + 1s);
    EXPECT_EQ(deleted.status().code(), StatusCode::DataLoss);
    EXPECT_TRUE(fs::exists(final_dir() / "manifest.json"));
    EXPECT_EQ(cat.value()->snapshot().pending_deletes, 0U);
    EXPECT_EQ(volume_capacity_->snapshot().actual_bytes, retained);
}

TEST_F(SegmentCommitterTest, UnprovedPhysicalRemovalRetainsPendingCharge) {
    bool inject = true;
    data::CatalogOptions opts;
    opts.volume = volume_;
    opts.capacity = volume_capacity_;
    opts.delete_faults = [&](data::DeleteStep step) {
        if (step == data::DeleteStep::RemoveTree && inject) {
            inject = false;
            return EIO;
        }
        return 0;
    };
    auto cat = data::DataCatalog::create(opts);
    ASSERT_TRUE(cat.ok());
    auto input = handoff();
    ASSERT_TRUE(input.ok());
    ASSERT_TRUE(cat.value()->commit(std::move(input.value())).ok());
    const auto retained = volume_capacity_->snapshot().actual_bytes;
    ASSERT_FALSE(cat.value()
                     ->delete_user_data(
                         manifest_.identity.task_id, {7}, std::chrono::steady_clock::now() + 1s)
                     .ok());
    const auto deleting = volume_->data_directory() / "7.deleting";
    const auto retained_dir = root_ / "retained-fixture";
    fs::rename(deleting, retained_dir);
    auto retry = cat.value()->retry_pending_delete(
        manifest_.identity.task_id, std::chrono::steady_clock::now() + 2s,
        std::chrono::steady_clock::now() + 2s);
    EXPECT_FALSE(retry.ok());
    EXPECT_TRUE(fs::exists(retained_dir / "manifest.json"));
    EXPECT_EQ(cat.value()->snapshot().pending_deletes, 1U);
    EXPECT_EQ(volume_capacity_->snapshot().actual_bytes, retained);
    EXPECT_EQ(volume_capacity_->snapshot().data_slots, 1U);
}

TEST_F(SegmentCommitterTest, PipelineRetentionCannotSelectOtherScopesOrTouchingBoundary) {
    auto cat = catalog().value();
    struct Fixture {
        std::uint64_t segment;
        rodaq::PipelineId pipeline;
        std::uint64_t end_ms;
    };
    // A: KeepAll; B: Rolling; C: removed Pipeline. Only B's 79ms
    // segment is strictly before the 80ms protected left boundary.
    for (const auto fixture :
         {Fixture{7, 1, 10}, Fixture{8, 2, 79}, Fixture{9, 2, 80}, Fixture{10, 2, 81},
          Fixture{11, 2, 100}, Fixture{12, 3, 5}, Fixture{13, 2, 80}}) {
        auto directory = staging_;
        if (fixture.segment != 7) {
            auto staged = volume_->create_staging(fixture.segment);
            ASSERT_TRUE(staged.ok());
            directory = staged.value();
        }
        std::ofstream(directory / "data.mcap", std::ios::binary) << "abc";
        manifest_.identity.segment_id = fixture.segment;
        manifest_.identity.pipeline_id = fixture.pipeline;
        manifest_.recording_begin_ns = (fixture.end_ms - 1) * 1000000;
        manifest_.recording_end_ns = fixture.end_ms * 1000000;
        auto input = handoff();
        ASSERT_TRUE(input.ok());
        ASSERT_TRUE(cat->commit(std::move(input.value())).ok());
    }
    const auto task = manifest_.identity.task_id;
    rodaq::RetentionPolicy rolling;
    rolling.mode = rodaq::RetentionMode::Rolling;
    rolling.targets = rodaq::LimitTargets::both(20ms, 1).value();
    auto selected = cat->select_retention(task, 2, rolling);
    ASSERT_TRUE(selected.ok());
    ASSERT_TRUE(selected.value().candidate);
    EXPECT_EQ(selected.value().candidate->value, 8U);
    ASSERT_TRUE(cat->delete_data({8}, std::chrono::steady_clock::now() + 2s).ok());
    selected = cat->select_retention(task, 2, rolling);
    ASSERT_TRUE(selected.ok());
    EXPECT_FALSE(selected.value().candidate);
    EXPECT_FALSE(selected.value().byte_target_satisfied);
    rodaq::RetentionPolicy keep_all;
    auto kept = cat->select_retention(task, 1, keep_all);
    ASSERT_TRUE(kept.ok());
    EXPECT_FALSE(kept.value().candidate);
    for (auto id : {7U, 9U, 10U, 11U, 12U}) {
        EXPECT_TRUE(cat->get({id}).ok());
    }
    rodaq::RetentionPolicy bytes_only;
    bytes_only.mode = rodaq::RetentionMode::Rolling;
    bytes_only.targets = rodaq::LimitTargets::physical_bytes(1).value();
    const auto byte_selection = cat->select_retention(task, 2, bytes_only);
    ASSERT_TRUE(byte_selection.ok());
    ASSERT_TRUE(byte_selection.value().candidate);
    // Equal 80ms recording ends tie-break by segment identity, independent of
    // insertion order, while A and removed C stay outside this selection.
    EXPECT_EQ(byte_selection.value().candidate->value, 9U);
    EXPECT_TRUE(cat->get({13}).ok());
    EXPECT_EQ(cat->recording_end(task, 1).value(), 10000000U);
    EXPECT_EQ(cat->recording_end(task, 2).value(), 100000000U);
    EXPECT_EQ(cat->recording_end(task, 3).value(), 5000000U);
}

}  // namespace

TEST(DataQueryTest, FiltersAreAtomicIndependentAndMoveLeavesValidEmptySource) {
    rodaq::DataQuery query;
    const auto task = rodaq::test::manifest_identity().task_id;
    EXPECT_EQ(query.task_id(), nullptr);
    EXPECT_FALSE(query.set_task_id({}).ok());
    EXPECT_EQ(query.task_id(), nullptr);
    ASSERT_TRUE(query.set_task_id(task).ok());
    ASSERT_TRUE(query.set_pipeline_id(3).ok());
    ASSERT_TRUE(query.set_format("fake").ok());
    ASSERT_TRUE(query.set_recording_range({2, 8}).ok());
    const rodaq::DataWallRange wall{rodaq::WallTime{2ns}, rodaq::WallTime{8ns}};
    ASSERT_TRUE(query.set_receive_wall_time_range(wall).ok());
    ASSERT_TRUE(query.set_committed_at(wall).ok());
    EXPECT_FALSE(query.set_pipeline_id(0).ok());
    EXPECT_FALSE(query.set_format("").ok());
    EXPECT_FALSE(query.set_recording_range({9, 2}).ok());
    EXPECT_FALSE(query.set_committed_at({wall.end, wall.begin}).ok());
    EXPECT_EQ(*query.pipeline_id(), 3U);
    EXPECT_EQ(*query.format(), "fake");
    EXPECT_EQ(query.recording_range()->begin_ns, 2U);
    EXPECT_EQ(query.committed_at()->begin, wall.begin);
    auto copy = query;
    query.clear_task_id();
    query.clear_format();
    query.clear_committed_at();
    EXPECT_EQ(query.task_id(), nullptr);
    EXPECT_EQ(query.format(), nullptr);
    EXPECT_EQ(query.committed_at(), nullptr);
    EXPECT_EQ(*copy.task_id(), task);
    rodaq::DataQuery moved = std::move(copy);
    EXPECT_EQ(*moved.format(), "fake");
    EXPECT_EQ(*moved.task_id(), task);
    EXPECT_EQ(copy.format(), nullptr);
    EXPECT_EQ(copy.task_id(), nullptr);
    copy = std::move(moved);
    EXPECT_EQ(*copy.pipeline_id(), 3U);
    EXPECT_EQ(moved.pipeline_id(), nullptr);
    copy.clear_pipeline_id();
    copy.clear_recording_range();
    copy.clear_receive_wall_time_range();
    EXPECT_EQ(copy.pipeline_id(), nullptr);
    EXPECT_EQ(copy.recording_range(), nullptr);
    EXPECT_EQ(copy.receive_wall_time_range(), nullptr);
}

TEST_F(SegmentCommitterTest, ProjectionAllocationFailurePreservesRealFinalAndOriginalData) {
    bool armed = false;
    data::CatalogOptions options;
    options.volume = volume_;
    options.capacity = volume_capacity_;
    options.before_projection = [&] {
        if (armed) {
            EXPECT_TRUE(fs::exists(volume_->data_directory() / "8/manifest.json"));
            throw std::bad_alloc{};
        }
    };
    auto cat = data::DataCatalog::create(options).value();
    auto first = handoff();
    ASSERT_TRUE(first.ok());
    ASSERT_TRUE(cat->commit(std::move(first.value())).ok());
    const auto old = persistence::read_file(final_dir(), "manifest.json", 8192).value();
    auto directory = volume_->create_staging(8);
    ASSERT_TRUE(directory.ok());
    std::ofstream(directory.value() / "data.mcap", std::ios::binary) << "abc";
    manifest_.identity.segment_id = 8;
    auto second = handoff();
    ASSERT_TRUE(second.ok());
    armed = true;
    EXPECT_EQ(
        cat->commit(std::move(second.value())).status().code(), StatusCode::ResourceExhausted);
    ASSERT_TRUE(fs::exists(volume_->data_directory() / "8/manifest.json"));
    EXPECT_EQ(persistence::read_file(final_dir(), "manifest.json", 8192).value(), old);
    EXPECT_TRUE(cat->get({7}).ok());
    EXPECT_FALSE(cat->get({8}).ok());
    EXPECT_EQ(volume_capacity_->snapshot().segment_slots, 1U);
    EXPECT_EQ(volume_capacity_->snapshot().commit_slots, 1U);
    EXPECT_GT(volume_capacity_->snapshot().actual_bytes, 6U);
    auto fresh_capacity = std::make_shared<data::VolumeCapacity>(
        data::VolumeCapacity::create({1000000, 1000000, 0, 100, 16, 16, 32}).value());
    data::CatalogOptions recovered_options;
    recovered_options.volume = volume_;
    recovered_options.capacity = fresh_capacity;
    auto recovered = data::DataCatalog::create(recovered_options).value();
    ASSERT_TRUE(recovered->startup_scan().ok());
    EXPECT_EQ(recovered->snapshot().visible, 2U);
    EXPECT_TRUE(recovered->get({8}).ok());
    EXPECT_EQ(fresh_capacity->snapshot().segment_slots, 0U);
    EXPECT_EQ(fresh_capacity->snapshot().commit_slots, 0U);
    EXPECT_EQ(persistence::read_file(final_dir(), "manifest.json", 8192).value(), old);
}

TEST_F(SegmentCommitterTest, QueryMaskAndCursorUseOnlyEnabledFiltersAndClosedIntervals) {
    // Construct actual final Manifests with externally fixed publication times.
    std::vector<data::DataCharge> charges;
    for (const auto id : {7U, 8U, 9U}) {
        if (id != 7) {
            auto directory = volume_->create_staging(id).value();
            std::ofstream(directory / "data.mcap", std::ios::binary) << "abc";
        }
        manifest_.identity.segment_id = id;
        manifest_.identity.committed_at =
            rodaq::WallTime{std::chrono::nanoseconds{id == 9 ? 300 : 200}};
        auto sealed = data::SealedFiles::open(volume_, id, seal_, envelope_, 8192);
        ASSERT_TRUE(sealed.ok());
        manifest_.files = sealed.value()->evidence();
        auto reserved = volume_capacity_->reserve(8195, 100).value();
        reserved.mark_effects_possible();
        data::CommitReservation reservation{std::move(reserved), 3};
        auto committer = data::SegmentCommitter::create(sealed.value(), manifest_, {}, reservation);
        ASSERT_TRUE(committer.ok());
        ASSERT_TRUE(committer.value()->commit().ok());
        auto charge = committer.value()->take_committed_charge();
        ASSERT_TRUE(charge.ok());
        charges.push_back(std::move(charge.value()));
    }
    auto fresh_capacity = std::make_shared<data::VolumeCapacity>(
        data::VolumeCapacity::create({1000000, 1000000, 0, 100, 16, 16, 32}).value());
    data::CatalogOptions options;
    options.volume = volume_;
    options.capacity = fresh_capacity;
    auto cat = data::DataCatalog::create(options).value();
    ASSERT_TRUE(cat->startup_scan().ok());
    rodaq::DataQuery query;
    query.limit = 1;
    ASSERT_TRUE(query.set_task_id(manifest_.identity.task_id).ok());
    auto first = cat->query(query);
    ASSERT_TRUE(first.ok());
    ASSERT_EQ(first.value().items.size(), 1U);
    EXPECT_EQ(first.value().items[0].data_id.value, 9U);
    // Independent Python hashlib oracle for the frozen aq1 filter encoding.
    EXPECT_EQ(
        first.value().next_cursor,
        "aq1:ed5317e54cc710f339d6b0be433a5f3e4773deae069bbb00b83bd1851293cc6a:300:9");
    auto next = query;
    next.cursor = first.value().next_cursor;
    ASSERT_TRUE(next.set_format("disabled-payload-must-not-change-cursor").ok());
    next.clear_format();
    auto second = cat->query(next);
    ASSERT_TRUE(second.ok());
    ASSERT_EQ(second.value().items.size(), 1U);
    EXPECT_EQ(second.value().items[0].data_id.value, 7U);
    next.cursor = second.value().next_cursor;
    EXPECT_EQ(cat->query(next).value().items[0].data_id.value, 8U);
    ASSERT_TRUE(next.set_pipeline_id(99).ok());
    EXPECT_EQ(cat->query(next).status().code(), StatusCode::InvalidArgument);
    query.cursor.clear();
    query.limit = 100;
    ASSERT_TRUE(query.set_recording_range({1190, 1190}).ok());
    EXPECT_EQ(cat->query(query).value().items.size(), 3U);
    query.clear_task_id();
    EXPECT_EQ(cat->query(query).status().code(), StatusCode::InvalidArgument);
}

class CommitCrashPhaseTest
: public SegmentCommitterTest,
  public testing::WithParamInterface<std::tuple<persistence::FileStep, unsigned, bool>> {};

TEST_P(CommitCrashPhaseTest, KilledProcessReopensVolumeAndReconcilesOnlyActualFinalTree) {
    const auto [target, occurrence, published] = GetParam();
    fs::remove(staging_ / "data.mcap");
    fs::create_directories(staging_ / "data");
    fs::create_directories(staging_ / "meta");
    std::ofstream(staging_ / "data/part.bin", std::ios::binary) << "abc";
    std::ofstream(staging_ / "meta/info.json", std::ios::binary) << "{}";
    seal_.files = {{"data/part.bin", 3}, {"meta/info.json", 2}};
    seal_.total_physical_bytes = 5;
    envelope_.max_files = 2;
    envelope_.max_dirs = 2;
    envelope_.max_tree_depth = 2;
    envelope_.max_relative_path_bytes = 64;
    envelope_.max_total_path_bytes = 128;
    const auto volume_path = root_ / "volume";
    const auto volume_id = volume_->identity();
    int start_pipe[2];
    ASSERT_EQ(pipe(start_pipe), 0);
    const auto child = fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        close(start_pipe[1]);
        char token = 0;
        if (read(start_pipe[0], &token, 1) != 1) {
            _exit(20);
        }
        close(start_pipe[0]);
        volume_.reset();
        auto owned =
            data::ManagedVolume::open(volume_path, data::VolumeOpenMode::Existing, volume_id);
        if (!owned.ok()) {
            std::ofstream(root_ / "child-error")
                << "volume code=" << static_cast<int>(owned.status().code()) << " "
                << owned.status().message();
            _exit(21);
        }
        volume_ = std::move(owned.value());
        unsigned matches = 0;
        auto prepared = prepare(
            [&](persistence::FileStep step) {
                std::ofstream(root_ / "native-phases", std::ios::app)
                    << static_cast<unsigned>(step) << "\n";
                if (step == target && ++matches == occurrence) {
                    raise(SIGKILL);
                }
                return 0;
            },
            rodaq::DurabilityProfile::PowerLossHardened);
        if (prepared.ok()) {
            auto result = prepared.value()->commit();
            std::ofstream(root_ / "child-error") << "commit: " << result.status().message();
        } else {
            std::ofstream(root_ / "child-error") << "prepare: " << prepared.status().message();
        }
        _exit(19);
    }
    // The killed writer must release the last old process FD/lock. Recovery
    // opens a fresh Volume identity/lock, not only a fresh in-memory index.
    close(start_pipe[0]);
    volume_.reset();
    const char token = '1';
    ASSERT_EQ(write(start_pipe[1], &token, 1), 1);
    close(start_pipe[1]);
    int status = 0;
    ASSERT_EQ(waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFSIGNALED(status))
        << "child status=" << status
        << " error=" << persistence::read_file(root_, "child-error", 4096).value();
    ASSERT_EQ(WTERMSIG(status), SIGKILL);
    EXPECT_EQ(fs::exists(volume_path / ".rodaq/data/7/manifest.json"), published);
    fs::copy(
        volume_path / ".rodaq/data", root_ / "before-recovery",
        fs::copy_options::recursive | fs::copy_options::copy_symlinks);
    auto reopened =
        data::ManagedVolume::open(volume_path, data::VolumeOpenMode::Existing, volume_id);
    ASSERT_TRUE(reopened.ok());
    volume_ = std::move(reopened.value());
    EXPECT_EQ(volume_->identity(), volume_id);
    auto fresh = std::make_shared<data::VolumeCapacity>(
        data::VolumeCapacity::create({1000000, 1000000, 0, 100, 16, 16, 32}).value());
    data::CatalogOptions options;
    options.volume = volume_;
    options.capacity = fresh;
    auto recovered = data::DataCatalog::create(options).value();
    auto scan = recovered->startup_scan();
    ASSERT_TRUE(scan.ok());
    EXPECT_EQ(recovered->snapshot().visible, published ? 1U : 0U);
    EXPECT_EQ(fresh->snapshot().segment_slots, 0U);
    EXPECT_EQ(fresh->snapshot().commit_slots, 0U);
    EXPECT_FALSE(fs::exists(volume_->data_directory() / "7.tmp"));
    if (published) {
        EXPECT_EQ(persistence::read_file(final_dir() / "data", "part.bin", 16).value(), "abc");
        EXPECT_EQ(persistence::read_file(final_dir() / "meta", "info.json", 16).value(), "{}");
        auto tree = recovered->acquire_tree({7});
        ASSERT_TRUE(tree.ok());
        EXPECT_EQ(tree.value().files().size(), 2U);
        EXPECT_GT(fresh->snapshot().actual_bytes, 5U);
    } else {
        EXPECT_EQ(fresh->snapshot().actual_bytes, 0U);
    }
}

INSTANTIATE_TEST_SUITE_P(
    NativeDurability, CommitCrashPhaseTest,
    testing::Values(
        std::make_tuple(persistence::FileStep::OpenDirectory, 1U, false),
        std::make_tuple(persistence::FileStep::CreateTemporary, 1U, false),
        std::make_tuple(persistence::FileStep::WriteTemporary, 1U, false),
        std::make_tuple(persistence::FileStep::SyncFile, 1U, false),
        std::make_tuple(persistence::FileStep::Publish, 1U, false),
        std::make_tuple(persistence::FileStep::SyncDirectory, 1U, false),
        std::make_tuple(persistence::FileStep::SyncFile, 2U, false),
        std::make_tuple(persistence::FileStep::SyncFile, 3U, false),
        std::make_tuple(persistence::FileStep::SyncDirectory, 2U, false),
        std::make_tuple(persistence::FileStep::SyncDirectory, 3U, false),
        std::make_tuple(persistence::FileStep::SyncFile, 4U, false),
        std::make_tuple(persistence::FileStep::SyncDirectory, 4U, false),
        std::make_tuple(persistence::FileStep::Publish, 2U, false),
        std::make_tuple(persistence::FileStep::SyncDirectory, 5U, true)));

namespace {
TEST_F(SegmentCommitterTest, RealEnospcNeverPublishesAndCleanupReturnsActualResources) {
    if (std::getenv("RODAQ_D4_ENOSPC_CHILD") == nullptr) {
        const auto executable = fs::read_symlink("/proc/self/exe").string();
        const auto child = fork();
        ASSERT_GE(child, 0);
        if (child == 0) {
            setenv("RODAQ_D4_ENOSPC_CHILD", "1", 1);
            unsetenv("RODAQ_D4_ARTIFACT_ROOT");
            execlp(
                "unshare", "unshare", "--user", "--map-root-user", "--mount", "--fork",
                executable.c_str(),
                "--gtest_filter=SegmentCommitterTest."
                "RealEnospcNeverPublishesAndCleanupReturnsActualResources",
                static_cast<char*>(nullptr));
            _exit(127);
        }
        int status = 0;
        ASSERT_EQ(waitpid(child, &status, 0), child);
        ASSERT_TRUE(WIFEXITED(status));
        EXPECT_EQ(WEXITSTATUS(status), 0);
        return;
    }
    volume_.reset();
    const auto path = root_ / "volume";
    ASSERT_EQ(mount("tmpfs", path.c_str(), "tmpfs", 0, "size=1048576"), 0);
    struct Unmount {
        fs::path path;
        ~Unmount() { umount2(path.c_str(), MNT_DETACH); }
    } unmount{path};
    auto opened = data::ManagedVolume::open(path, data::VolumeOpenMode::Initialize);
    ASSERT_TRUE(opened.ok());
    volume_ = std::move(opened.value());
    manifest_.identity.volume_id = volume_->identity();
    staging_ = volume_->create_staging(7).value();
    std::ofstream(staging_ / "data.mcap", std::ios::binary) << "abc";
    auto prepared = prepare();
    ASSERT_TRUE(prepared.ok());
    const auto filler = path / "bounded-filler";
    const int fd = open(filler.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
    ASSERT_GE(fd, 0);
    std::array<char, 4096> block{};
    std::size_t written = 0;
    ssize_t count = 0;
    while ((count = write(fd, block.data(), block.size())) > 0) {
        written += static_cast<std::size_t>(count);
    }
    const auto error = errno;
    close(fd);
    ASSERT_EQ(count, -1);
    ASSERT_EQ(error, ENOSPC);
    ASSERT_GT(written, 0U);
    ASSERT_LE(written, 1048576U);
    EXPECT_FALSE(prepared.value()->commit().ok());
    EXPECT_FALSE(prepared.value()->rename_published());
    EXPECT_FALSE(fs::exists(final_dir()));
    EXPECT_EQ(persistence::read_file(staging_, "data.mcap", 16).value(), "abc");
    EXPECT_GT(volume_capacity_->snapshot().actual_bytes, 0U);
    EXPECT_EQ(volume_capacity_->snapshot().commit_slots, 1U);
    fs::remove(filler);
    fs::remove_all(staging_);
    ASSERT_TRUE(prepared.value()->abort_after_cleanup().ok());
    EXPECT_EQ(volume_capacity_->snapshot().actual_bytes, 0U);
    EXPECT_EQ(volume_capacity_->snapshot().segment_slots, 0U);
    EXPECT_EQ(volume_capacity_->snapshot().commit_slots, 0U);
    prepared.value().reset();
    volume_.reset();
}

}  // namespace

namespace {
TEST_F(SegmentCommitterTest, MaintenanceTimeoutAndCancelCannotReleaseActualReadOwner) {
    std::promise<void> entered;
    std::promise<void> release;
    auto entered_future = entered.get_future();
    auto allow_return = release.get_future().share();
    data::CatalogOptions options;
    options.volume = volume_;
    options.capacity = volume_capacity_;
    options.read_faults = [&](data::ReadStep step) {
        if (step == data::ReadStep::Reading) {
            entered.set_value();
            allow_return.wait();
        }
        return 0;
    };
    auto cat = data::DataCatalog::create(options).value();
    ASSERT_TRUE(cat->commit(handoff().value()).ok());
    auto tree = cat->acquire_tree({7});
    ASSERT_TRUE(tree.ok());
    auto child = tree.value().open_file({1});
    ASSERT_TRUE(child.ok());
    const auto charge = volume_capacity_->snapshot().actual_bytes;
    const auto original = persistence::read_file(final_dir(), "data.mcap", 16).value();
    std::array<std::byte, 3> bytes{};
    auto reading = std::async(std::launch::async, [&] {
        return child.value().read_at(0, {bytes.data(), bytes.size()});
    });
    const auto ready = entered_future.wait_for(2s) == std::future_status::ready;
    if (ready) {
        // Reset and Retention share this executor's lease barrier. The real FD
        // read remains inside the latch beyond the delete observer's deadline.
        auto removed = cat->delete_data({7}, std::chrono::steady_clock::now() + 40ms);
        EXPECT_EQ(removed.status().code(), StatusCode::DeadlineExceeded);
        tree.value().request_cancel();
        tree = rodaq::Status(StatusCode::Unavailable, "close parent during native read");
        EXPECT_EQ(cat->snapshot().read_leases, 1U);
        EXPECT_EQ(cat->snapshot().reads_inflight, 1U);
        EXPECT_EQ(volume_capacity_->snapshot().actual_bytes, charge);
        EXPECT_EQ(persistence::read_file(final_dir(), "data.mcap", 16).value(), original);
        EXPECT_FALSE(fs::exists(volume_->data_directory() / "7.deleting"));
        EXPECT_EQ(
            cat->delete_user_data(
                   manifest_.identity.task_id, {7}, std::chrono::steady_clock::now() + 1s)
                .status()
                .code(),
            StatusCode::Conflict);
    }
    release.set_value();
    const auto result = reading.get();
    ASSERT_TRUE(ready);
    EXPECT_EQ(result.status().code(), StatusCode::InvalidState);
    EXPECT_EQ(cat->snapshot().read_leases, 1U);
    child = rodaq::Status(StatusCode::Unavailable, "close last actual owner");
    EXPECT_EQ(cat->snapshot().read_leases, 0U);
    ASSERT_TRUE(cat->delete_data({7}, std::chrono::steady_clock::now() + 1s).ok());
    EXPECT_FALSE(fs::exists(final_dir()));
    EXPECT_EQ(volume_capacity_->snapshot().actual_bytes, 0U);
}
}  // namespace
