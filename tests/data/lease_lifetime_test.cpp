#include "data/data_catalog.hpp"
#include "data/managed_volume.hpp"
#include "manifest_fixture.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>

namespace {
using namespace std::chrono_literals;
namespace fs = std::filesystem;
namespace data = rodaq::data;

TEST(ReadLeaseLifetimeTest, RealElapsedTimeDoesNotExpireHeldTreeOrChild) {
    std::array<char, 40> pattern{};
    const std::string prefix = "/tmp/rodaq-long-lease-XXXXXX";
    std::copy(prefix.begin(), prefix.end(), pattern.begin());
    const auto* created = mkdtemp(pattern.data());
    ASSERT_NE(created, nullptr);
    struct Cleanup {
        fs::path path;
        ~Cleanup() {
            std::error_code error;
            fs::remove_all(path, error);
        }
    } cleanup{created};
    fs::create_directory(cleanup.path / "volume");
    auto volume =
        data::ManagedVolume::open(cleanup.path / "volume", data::VolumeOpenMode::Initialize);
    ASSERT_TRUE(volume.ok());
    auto capacity = std::make_shared<data::VolumeCapacity>(
        data::VolumeCapacity::create({1000000, 1000000, 0, 100, 16, 16, 32}).value());
    auto sample = capacity->begin_space_sample(100).value();
    ASSERT_TRUE(capacity->finish_space_sample(sample, 1000000, 100).ok());
    auto staging = volume.value()->create_staging(7).value();
    std::ofstream(staging / "data.bin", std::ios::binary) << "abc";
    rodaq::storage::PrepareConfig envelope{};
    envelope.header.struct_size = sizeof(envelope);
    envelope.max_files = 1;
    envelope.max_dirs = 0;
    envelope.max_tree_depth = 1;
    envelope.max_relative_path_bytes = 32;
    envelope.max_total_path_bytes = 32;
    envelope.max_segment_file_bytes = 1024;
    data::SegmentManifest manifest;
    manifest.identity = rodaq::test::manifest_identity(7);
    manifest.identity.volume_id = volume.value()->identity();
    auto descriptor = rodaq::test::manifest_descriptor();
    descriptor.accepted_records = 1;
    manifest.descriptors = {descriptor};
    manifest.input_coverage = {{1, 1, 1, 0, 0, 1, 1}};
    manifest.output_summary = {"record", 1, 0, 0};
    manifest.files = {{"data.bin", 3}};
    manifest.first_receive_monotonic = manifest.last_receive_monotonic = 100;
    manifest.min_receive_realtime = manifest.max_receive_realtime = 1100;
    manifest.recording_begin_ns = manifest.recording_end_ns = 1090;
    rodaq::storage::SegmentSealResult seal;
    seal.files = {{"data.bin", 3}};
    seal.total_physical_bytes = 3;
    seal.final_output.unit_name[0] = 'r';
    seal.final_output.output_units = 1;
    auto reservation = capacity->reserve(8195, 100).value();
    reservation.mark_effects_possible();
    data::CatalogOptions options;
    options.volume = volume.value();
    options.capacity = capacity;
    options.max_read_leases = 1;
    auto catalog = data::DataCatalog::create(options).value();
    data::SealedSegment input{1,        7,  manifest.identity.task_id,  manifest, seal,
                              envelope, {}, {std::move(reservation), 3}};
    auto committed = catalog->commit(std::move(input));
    ASSERT_TRUE(committed.ok()) << committed.status().message();
    auto tree = catalog->acquire_tree({7});
    ASSERT_TRUE(tree.ok());
    auto child = tree.value().open_file({1});
    ASSERT_TRUE(child.ok());
    const auto entered = std::chrono::steady_clock::now();
    // Exceeds the removed fixed 30-second lease TTL in real monotonic time.
    std::this_thread::sleep_until(entered + 31s);
    std::array<std::byte, 3> output{};
    auto read = child.value().read_at(0, {output.data(), output.size()});
    ASSERT_TRUE(read.ok());
    EXPECT_EQ(read.value(), 3U);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(output.data()), 3), "abc");
    child = rodaq::Status(rodaq::StatusCode::Unavailable, "close first child");
    auto reopened = tree.value().open_file({1});
    ASSERT_TRUE(reopened.ok());
    EXPECT_EQ(
        catalog
            ->delete_user_data(
                manifest.identity.task_id, {7}, std::chrono::steady_clock::now() + 1s)
            .status()
            .code(),
        rodaq::StatusCode::Conflict);
    EXPECT_TRUE(fs::exists(volume.value()->data_directory() / "7/data.bin"));
    if (const auto* archive = std::getenv("RODAQ_D4_ARTIFACT_ROOT")) {
        const auto destination = fs::path(archive) / "long-lease-before-delete";
        fs::create_directories(destination);
        fs::copy(cleanup.path / "volume", destination / "volume", fs::copy_options::recursive);
    }
    tree = rodaq::Status(rodaq::StatusCode::Unavailable, "close parent");
    EXPECT_TRUE(reopened.value().read_at(0, {output.data(), output.size()}).ok());
    reopened = rodaq::Status(rodaq::StatusCode::Unavailable, "close last child");
    ASSERT_TRUE(catalog
                    ->delete_user_data(
                        manifest.identity.task_id, {7}, std::chrono::steady_clock::now() + 1s)
                    .ok());
    EXPECT_EQ(capacity->snapshot().actual_bytes, 0U);
    EXPECT_FALSE(fs::exists(volume.value()->data_directory() / "7"));
}
}  // namespace
