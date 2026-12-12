#include "config.hpp"

#include <rodaq/daq/runtime.hpp>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>

namespace {

namespace fs = std::filesystem;
using rodaq::StatusCode;
using namespace rodaq::server;

struct TempDir {
    fs::path path;

    explicit TempDir(const std::string& tag) {
        path = fs::temp_directory_path() /
               ("rodaq-u1-deploy-" + tag + "-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

std::string read_all(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

nlohmann::json base_deployment_v2() {
    return nlohmann::json::parse(R"({
        "format_version": "2.0",
        "server": {
            "format_version": "1.0"
        },
        "daq": {
            "state_root": "/tmp/rodaq-u1-state",
            "volume_root": "/tmp/rodaq-u1-volume",
            "allowed_backends": []
        }
    })");
}

TEST(DeploymentConfigU1, RejectsOldV1WithoutMutatingFileAndAcceptsV2Defaults) {
    TempDir dir("v1-v2");
    const auto path = dir.path / "deployment.json";

    auto v1 = base_deployment_v2();
    v1["format_version"] = "1.0";
    const std::string v1_bytes = v1.dump(2);
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << v1_bytes;
    }
    const auto rejected = load_deployment_config(path);
    EXPECT_FALSE(rejected.ok());
    EXPECT_EQ(rejected.status().code(), StatusCode::InvalidArgument);
    EXPECT_EQ(read_all(path), v1_bytes);

    auto v2 = base_deployment_v2();
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << v2.dump();
    }
    const auto loaded = load_deployment_config(path);
    ASSERT_TRUE(loaded.ok()) << loaded.status().message();
    EXPECT_EQ(loaded.value().daq.max_tasks, 4U);
    ASSERT_EQ(loaded.value().daq.profiles.size(), 1U);
    const auto& p = loaded.value().daq.profiles[0];
    EXPECT_EQ(p.control_queue_capacity, 16U);
    EXPECT_EQ(p.max_segment_file_count, 256U);
    EXPECT_EQ(p.max_segment_dir_count, 256U);
    EXPECT_EQ(p.max_tree_depth, 8U);
    EXPECT_EQ(p.max_relative_path_bytes, 1024U);
    EXPECT_EQ(p.max_total_path_bytes, 128U * 1024U);
    EXPECT_EQ(p.max_descriptor_metadata_bytes, 128U * 1024U);
    EXPECT_EQ(p.segment_reservation_bytes, 513ULL * 1024 * 1024);
}

TEST(DeploymentConfigU1, PreservesInputGreaterThanPhysicalWithoutSilentClamping) {
    TempDir dir("input-vs-physical");
    const auto path = dir.path / "deployment.json";

    auto doc = base_deployment_v2();
    doc["daq"]["profiles"] = nlohmann::json::array({{
        {"name", "video-compressed"},
        {"max_segment_physical_bytes", 32ULL * 1024 * 1024},
        {"max_segment_input_bytes", 256ULL * 1024 * 1024},
        {"max_batch_input_bytes", 16ULL * 1024 * 1024},
        {"max_payload_bytes", 8ULL * 1024 * 1024},
        {"max_logical_bytes", 32ULL * 1024 * 1024},
        {"payload_pool_bytes", 64ULL * 1024 * 1024},
        {"control_queue_capacity", 32},
        {"max_segment_file_count", 128},
        {"max_segment_dir_count", 64},
        {"max_tree_depth", 6},
        {"max_relative_path_bytes", 512},
        {"max_total_path_bytes", 65536},
        {"max_descriptor_metadata_bytes", 65536},
        {"max_manifest_bytes", 524288},
    }});
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << doc.dump();
    }
    const auto loaded = load_deployment_config(path);
    ASSERT_TRUE(loaded.ok()) << loaded.status().message();
    const auto& p = loaded.value().daq.profiles[0];
    EXPECT_EQ(p.max_segment_physical_bytes, 32ULL * 1024 * 1024);
    EXPECT_EQ(p.max_segment_input_bytes, 256ULL * 1024 * 1024);
    EXPECT_EQ(p.segment_reservation_bytes, 32ULL * 1024 * 1024 + 524288);
    EXPECT_EQ(p.control_queue_capacity, 32U);
    EXPECT_EQ(p.max_segment_file_count, 128U);
    EXPECT_EQ(p.max_segment_dir_count, 64U);
    EXPECT_EQ(p.max_tree_depth, 6U);
    EXPECT_EQ(p.max_relative_path_bytes, 512U);
    EXPECT_EQ(p.max_total_path_bytes, 65536U);
    EXPECT_EQ(p.max_descriptor_metadata_bytes, 65536U);

    // Explicitly reject inconsistent batch/payload/memory bounds instead of clamping.
    auto bad_batch = doc;
    bad_batch["daq"]["profiles"][0]["max_batch_input_bytes"] = 512ULL * 1024 * 1024;
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bad_batch.dump();
    EXPECT_EQ(load_deployment_config(path).status().code(), StatusCode::InvalidArgument);

    auto bad_payload = doc;
    bad_payload["daq"]["profiles"][0]["max_payload_bytes"] = 32ULL * 1024 * 1024;
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bad_payload.dump();
    EXPECT_EQ(load_deployment_config(path).status().code(), StatusCode::InvalidArgument);

    auto bad_logical = doc;
    bad_logical["daq"]["profiles"][0]["max_logical_bytes"] = 128ULL * 1024 * 1024;
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bad_logical.dump();
    EXPECT_EQ(load_deployment_config(path).status().code(), StatusCode::InvalidArgument);

    // Reject legacy max_sealed_files field.
    auto legacy_field = doc;
    legacy_field["daq"]["profiles"][0]["max_sealed_files"] = 8;
    std::ofstream(path, std::ios::binary | std::ios::trunc) << legacy_field.dump();
    EXPECT_EQ(load_deployment_config(path).status().code(), StatusCode::InvalidArgument);
}

TEST(DeploymentConfigU1, RejectsUnrepresentableProfilesBeforeOpeningRoots) {
    TempDir dir("profile-bounds");
    const auto path = dir.path / "deployment.json";
    auto doc = base_deployment_v2();
    auto& profiles = doc["daq"]["profiles"];
    profiles = nlohmann::json::array({{{"name", "sample"}}});

    const auto reject = [&](const char* key, std::uint64_t value) {
        SCOPED_TRACE(key);
        profiles[0][key] = value;
        std::ofstream(path) << doc.dump();
        EXPECT_EQ(load_deployment_config(path).status().code(), StatusCode::InvalidArgument);
        profiles[0].erase(key);
    };
    reject("max_descriptor_metadata_bytes", 128 * 1024 + 1);
    reject("max_records", 1ULL << 32);
    reject("max_prepared_descriptors", 0);
    reject("queue_capacity", 65537);
    reject("callback_concurrency", 1025);
    reject("payload_min_chunk_bytes", 0);
    reject("segment_reservation_bytes", std::numeric_limits<std::uint64_t>::max());

    profiles[0]["max_descriptor_metadata_bytes"] = 128 * 1024;
    std::ofstream(path) << doc.dump();
    EXPECT_TRUE(load_deployment_config(path).ok());

    rodaq::DaqOpenOptions opts;
    opts.state_root = dir.path / "state";
    opts.volume_root = dir.path / "volume";
    opts.mode = rodaq::DaqOpenMode::Initialize;
    opts.qualified_runtime_profile_id = "profile-bounds";
    opts.allowed_backends.push_back(
        {"rodaq.fake.storage", "1.0.0", rodaq::BackendRole::Storage, "fake",
         rodaq::SupportStatus::Required, rodaq::QualificationStatus::Qualified});
    auto& profile = opts.profiles.emplace_back();
    profile.name = "sample";
    profile.max_descriptor_metadata_bytes = 128 * 1024 + 1;
    EXPECT_EQ(rodaq::DaqRuntime::open(opts).status().code(), StatusCode::InvalidArgument);
    EXPECT_FALSE(fs::exists(opts.state_root));
    EXPECT_FALSE(fs::exists(opts.volume_root));
}

TEST(DeploymentConfigU1, EnforcesTaskCapsAndReservationOverflow) {
    TempDir dir("caps-overflow");
    const auto path = dir.path / "deployment.json";

    auto ok_cap = base_deployment_v2();
    ok_cap["daq"]["max_tasks"] = 16;
    ok_cap["daq"]["max_pipelines_per_task"] = 16;
    std::ofstream(path, std::ios::binary | std::ios::trunc) << ok_cap.dump();
    EXPECT_TRUE(load_deployment_config(path).ok());

    auto too_many_tasks = ok_cap;
    too_many_tasks["daq"]["max_tasks"] = 17;
    std::ofstream(path, std::ios::binary | std::ios::trunc) << too_many_tasks.dump();
    EXPECT_EQ(load_deployment_config(path).status().code(), StatusCode::InvalidArgument);

    auto product_exceeded = ok_cap;
    product_exceeded["daq"]["max_pipelines_per_task"] = 17;
    std::ofstream(path, std::ios::binary | std::ios::trunc) << product_exceeded.dump();
    EXPECT_EQ(load_deployment_config(path).status().code(), StatusCode::InvalidArgument);

    auto overflow = base_deployment_v2();
    overflow["daq"]["profiles"] = nlohmann::json::array(
        {{{"name", "overflow"},
          {"max_segment_physical_bytes", std::numeric_limits<std::uint64_t>::max()},
          {"max_manifest_bytes", 1024}}});
    std::ofstream(path, std::ios::binary | std::ios::trunc) << overflow.dump();
    EXPECT_EQ(load_deployment_config(path).status().code(), StatusCode::InvalidArgument);
}

TEST(DeploymentConfigU1, DaqRuntimeOpenEnforcesU1ResourceBoundsAndRejectsInvalidProfile) {
    TempDir dir("runtime-open");
    rodaq::DaqOpenOptions opts;
    opts.state_root = dir.path / "state";
    opts.volume_root = dir.path / "volume";
    opts.mode = rodaq::DaqOpenMode::Initialize;
    opts.qualified_runtime_profile_id = "e01-04-check";
    opts.allowed_backends.push_back(
        {"rodaq.fake.storage", "1.0.0", rodaq::BackendRole::Storage, "fake",
         rodaq::SupportStatus::Required, rodaq::QualificationStatus::Qualified});

    // Reject control_queue_capacity == 0 via public DaqRuntime::open.
    rodaq::DaqResourceProfile bad;
    bad.name = "bad";
    bad.control_queue_capacity = 0;
    opts.profiles = {bad};
    const auto rejected = rodaq::DaqRuntime::open(opts);
    EXPECT_FALSE(rejected.ok());
    EXPECT_EQ(rejected.status().code(), StatusCode::InvalidArgument);

    // Reject max_batch_input_bytes > max_segment_input_bytes.
    rodaq::DaqResourceProfile inconsistent;
    inconsistent.name = "inconsistent";
    inconsistent.max_segment_input_bytes = 4096;
    inconsistent.max_batch_input_bytes = 8192;
    opts.profiles = {inconsistent};
    EXPECT_EQ(rodaq::DaqRuntime::open(opts).status().code(), StatusCode::InvalidArgument);

    // Reject max_tasks > 16.
    rodaq::DaqResourceProfile ok_profile;
    ok_profile.name = "compressed";
    ok_profile.max_segment_physical_bytes = 32ULL * 1024 * 1024;
    ok_profile.max_segment_input_bytes = 128ULL * 1024 * 1024;
    ok_profile.segment_reservation_bytes = 33ULL * 1024 * 1024;
    opts.profiles = {ok_profile};
    opts.max_tasks = 17;
    EXPECT_EQ(rodaq::DaqRuntime::open(opts).status().code(), StatusCode::InvalidArgument);
}

}  // namespace
