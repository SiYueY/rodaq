#include "config.hpp"
#include "qos.hpp"
#include "storage.hpp"

#include <gtest/gtest.h>
#include <mcap/reader.hpp>
#include <mcap/writer.hpp>
#include <rodaq/plugin/instance.hpp>
#include <rodaq/plugin/library.hpp>
#include <rodaq/plugin/manager.hpp>
#include <rodaq/storage/interface.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <optional>
#include <string>
#include <vector>
#include <sys/mount.h>
#include <sys/statvfs.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

namespace format = rodaq::mcap_storage;
namespace storage = rodaq::storage;
namespace plugin = rodaq::plugin;
namespace fs = std::filesystem;
using rodaq::StatusCode;
using namespace std::chrono_literals;

plugin::Deadline soon() { return plugin::Deadline::after(2s).value(); }

storage::PrepareConfig envelope() {
    storage::PrepareConfig config{};
    config.header.struct_size = sizeof(config);
    config.max_schema_bytes = 65536;
    config.max_descriptor_metadata_bytes = 131072;
    config.max_prepared_descriptors = 8;
    config.max_dirs = 0;
    config.max_tree_depth = 1;
    config.max_total_path_bytes = 64;
    config.max_record_bytes = 64;
    config.max_batch_bytes = 256;
    config.max_batch_records = 16;
    config.max_descriptors_per_segment = 8;
    config.max_segment_records = 100;
    config.max_segment_input_bytes = 4096;
    config.max_segment_file_bytes = 100000;
    config.max_files = 1;
    config.max_relative_path_bytes = 64;
    return config;
}

storage::StreamDescriptor make_descriptor(std::uint64_t stream = 1, std::uint64_t id = 1) {
    storage::StreamDescriptor result{};
    result.header.struct_size = sizeof(result);
    result.stream_id = stream;
    result.descriptor_id = id;
    result.channel_name = {"/same", 5};
    result.message_encoding = {"cdr", 3};
    result.schema_name = {"std_msgs/msg/Int32", 18};
    result.schema_encoding = {"ros2msg", 7};
    result.schema = {reinterpret_cast<const std::uint8_t*>("int32 data\n"), 11};
    return result;
}

storage::Record make_record(
    std::uint64_t stream = 1, std::uint64_t id = 1, std::uint64_t recording_time = 1001,
    bool has_publish = false, std::uint64_t publish_time = 0) {
    static const std::array<std::uint8_t, 8> kPayload{0, 1, 0, 0, 5, 0, 0, 0};
    storage::Record result{};
    result.header.struct_size = sizeof(result);
    result.stream_id = stream;
    result.descriptor_id = id;
    result.recording_time = recording_time;
    result.has_publish_time = has_publish ? 1 : 0;
    result.publish_time = has_publish ? publish_time : 0;
    result.payload = {kPayload.data(), kPayload.size()};
    return result;
}

class McapStorageTest : public testing::Test {
protected:
    void SetUp() override {
        std::array<char, 40> name{};
        const std::string prefix = "/tmp/rodaq-mcap-store-XXXXXX";
        std::copy(prefix.begin(), prefix.end(), name.begin());
        const auto* created = mkdtemp(name.data());
        ASSERT_NE(created, nullptr);
        root_ = created;
        fs::create_directory(root_ / "staging");
    }

    void TearDown() override {
        if (manager_) {
            EXPECT_TRUE(manager_->shutdown(soon()).ok());
            manager_.reset();
        }
        std::error_code error;
        if (const auto* destination = std::getenv("RODAQ_NATIVE_ARTIFACT_ROOT")) {
            const auto* info = testing::UnitTest::GetInstance()->current_test_info();
            std::string name = std::string(info->test_suite_name()) + "." + info->name();
            std::replace(name.begin(), name.end(), '/', '_');
            const auto output = fs::path(destination) / name;
            fs::create_directories(output, error);
            EXPECT_FALSE(error) << error.message();
            for (const auto& entry : fs::directory_iterator(root_)) {
                if (entry.path().filename() == "packages") {
                    continue;
                }
                fs::copy(
                    entry.path(), output / entry.path().filename(),
                    fs::copy_options::recursive | fs::copy_options::overwrite_existing, error);
                EXPECT_FALSE(error) << error.message();
            }
        }
        fs::remove_all(root_, error);
    }

    void prepare(format::StorageBackend& backend) {
        ASSERT_TRUE(backend.configure(R"({"format_version":"1.0"})").ok());
        ASSERT_TRUE(backend.prepare(envelope(), soon()).ok());
        ASSERT_TRUE(backend.prepare_descriptor(make_descriptor(), soon()).ok());
    }

    void open_segment(format::StorageBackend& backend, std::uint64_t id = 1) {
        const auto path = (root_ / "staging").string();
        storage::SegmentSpec spec{
            {sizeof(storage::SegmentSpec)},
            id,
            {path.data(), static_cast<std::uint32_t>(path.size())}};
        ASSERT_TRUE(backend.open_segment(spec, soon()).ok());
    }

    fs::path root_;
    std::optional<plugin::PluginManager> manager_;
};

TEST(McapConfig, StrictFixedProfileAcceptsDefaultsAndRejectsUnknownsAndUnsupportedOptions) {
    EXPECT_TRUE(format::validate_config(R"({"format_version":"1.0"})").ok());
    EXPECT_TRUE(format::validate_config(R"({"format_version":"1.0","profile":"ros2",
        "ros_distro":"humble","compression":"none","chunk_mode":"none",
        "chunk_crc":false,"message_index":false,"summary":true})")
                    .ok());
    const auto generic_cfg =
        format::parse_config(R"({"format_version":"1.0","profile":"generic"})");
    ASSERT_TRUE(generic_cfg.ok());
    EXPECT_EQ(generic_cfg.value().profile, format::McapProfile::Generic);
    EXPECT_FALSE(generic_cfg.value().ros_distro.has_value());

    for (const auto* input :
         {R"({})", R"({"format_version":"2.0"})", R"({"format_version":"1.0","profile":"unknown"})",
          R"({"format_version":"1.0","profile":"generic","ros_distro":"humble"})",
          R"({"format_version":"1.0","profile":"ros2","ros_distro":"INVALID"})",
          R"({"format_version":"1.0","rosbag2_metadata":"legacy_ros_distro"})",
          R"({"format_version":"1.0","compression":"zstd"})",
          R"({"format_version":"1.0","summary":false})", R"({"format_version":"1.0","summary":0})",
          R"({"format_version":"1.0","summary":"true"})",
          R"({"format_version":"1.0","summary":null})",
          R"({"format_version":"1.0","message_index":0})",
          R"({"format_version":"1.0","chunk_crc":null})",
          R"({"format_version":"1.0","unknown":false})"}) {
        EXPECT_FALSE(format::validate_config(input).ok()) << input;
    }
}

TEST(McapQos, DeterministicVersion8TextFromRos2MetadataPreservesInputOrderAndRejectsInvalid) {
    const rodaq_descriptor_metadata_t empty{};
    EXPECT_EQ(format::parse_ros2_metadata(empty).value().offered_qos_yaml, "[]\n");
    const std::string json =
        R"({"offered_qos_profiles":[{"history":1,"depth":10,"reliability":1,"durability":2,)"
        R"("deadline_sec":0,"deadline_nsec":0,"lifespan_sec":0,"lifespan_nsec":0,)"
        R"("liveliness":1,"lease_sec":0,"lease_nsec":0,"avoid_ros_namespace_conventions":false}],)"
        R"("subscription":{"ros_distribution":"humble"}})";
    const rodaq_descriptor_metadata_t meta{
        {"ros2/1.0", 8}, {json.data(), static_cast<std::uint32_t>(json.size())}};
    const std::string expected =
        "- history: 1\n  depth: 10\n  reliability: 1\n  durability: 2\n"
        "  deadline:\n    sec: 0\n    nsec: 0\n  lifespan:\n    sec: 0\n    nsec: 0\n"
        "  liveliness: 1\n  liveliness_lease_duration:\n    sec: 0\n    nsec: 0\n"
        "  avoid_ros_namespace_conventions: false\n";
    auto parsed = format::parse_ros2_metadata(meta);
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    EXPECT_EQ(parsed.value().offered_qos_yaml, expected);
    // Duplicate key in MCAP config and ros2/1.0 metadata must fail closed.
    EXPECT_FALSE(
        format::validate_config(R"({"format_version":"1.0","format_version":"1.0"})").ok());
    const std::string dup = R"({"offered_qos_profiles":[],"offered_qos_profiles":[]})";
    const rodaq_descriptor_metadata_t dup_meta{
        {"ros2/1.0", 8}, {dup.data(), static_cast<std::uint32_t>(dup.size())}};
    EXPECT_FALSE(format::parse_ros2_metadata(dup_meta).ok());
}

TEST_F(McapStorageTest, WritesSingleFileMcapWithPerChannelSequenceAndIndependentReaderDecode) {
    format::StorageBackend backend;
    prepare(backend);
    open_segment(backend, 7);

    std::array<storage::Record, 2> batch{
        make_record(1, 1, 1001, false, 0), make_record(1, 1, 2002, true, 1500)};
    auto outcome = backend.consume_batch({batch.data(), batch.size()}, soon());
    ASSERT_TRUE(outcome.status.ok()) << outcome.status.message();
    EXPECT_EQ(outcome.batch_result.consumed_prefix, 2U);
    EXPECT_EQ(outcome.batch_result.tail_state, RODAQ_STORAGE_TAIL_NONE);

    auto usage = backend.segment_usage();
    ASSERT_TRUE(usage.ok());
    EXPECT_EQ(usage.value().file_count, 1U);
    EXPECT_GT(usage.value().file_bytes, 0ULL);

    auto sealed = backend.seal_segment(RODAQ_SEAL_REASON_STOP, soon());
    ASSERT_TRUE(sealed.ok()) << sealed.status().message();
    ASSERT_EQ(sealed.value().files.size(), 1U);
    EXPECT_EQ(sealed.value().files[0].relative_path, "7.mcap");
    EXPECT_EQ(sealed.value().total_physical_bytes, sealed.value().files[0].physical_size);

    // Independent libmcap reader verification.
    mcap::McapReader reader;
    ASSERT_TRUE(reader.open((root_ / "staging" / "7.mcap").string()).ok());
    const auto summary = reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan);
    ASSERT_TRUE(summary.ok()) << summary.message;
    ASSERT_TRUE(reader.footer().has_value());
    EXPECT_GT(reader.footer()->summaryStart, 0U);
    EXPECT_GT(reader.footer()->summaryOffsetStart, reader.footer()->summaryStart);
    ASSERT_TRUE(reader.statistics().has_value());
    EXPECT_EQ(reader.statistics()->messageCount, 2U);
    EXPECT_EQ(reader.statistics()->messageStartTime, 1001U);
    EXPECT_EQ(reader.statistics()->messageEndTime, 2002U);
    ASSERT_EQ(reader.schemas().size(), 1U);
    ASSERT_EQ(reader.channels().size(), 1U);
    EXPECT_EQ(reader.statistics()->channelMessageCounts.at(reader.channels().begin()->first), 2U);
    EXPECT_EQ(backend.segment_usage().value().file_bytes, fs::file_size(root_ / "staging/7.mcap"));
    EXPECT_EQ(sealed.value().total_physical_bytes, fs::file_size(root_ / "staging/7.mcap"));
    std::vector<mcap::Message> messages;
    for (const auto& view : reader.readMessages()) {
        EXPECT_EQ(view.channel->topic, "/same");
        EXPECT_EQ(view.channel->messageEncoding, "cdr");
        EXPECT_EQ(view.schema->name, "std_msgs/msg/Int32");
        EXPECT_EQ(view.schema->encoding, "ros2msg");
        messages.push_back(view.message);
    }
    ASSERT_EQ(messages.size(), 2U);
    EXPECT_EQ(messages[0].logTime, 1001ULL);
    EXPECT_EQ(messages[0].publishTime, 1001ULL);
    EXPECT_EQ(messages[0].sequence, 1U);
    EXPECT_EQ(messages[1].logTime, 2002ULL);
    EXPECT_EQ(messages[1].publishTime, 1500ULL);
    EXPECT_EQ(messages[1].sequence, 2U);
}

TEST_F(McapStorageTest, ReleaseSummaryCheckerRejectsMissingSummaryAndCorruption) {
    const auto run_checker = [&](const fs::path& path) {
        const auto child = ::fork();
        if (child == 0) {
            ::execl(RODAQ_MCAP_SUMMARY_CHECKER, RODAQ_MCAP_SUMMARY_CHECKER, path.c_str(), nullptr);
            ::_exit(127);
        }
        if (child < 0) {
            return -1;
        }
        int status = 0;
        if (::waitpid(child, &status, 0) != child || !WIFEXITED(status)) {
            return -1;
        }
        return WEXITSTATUS(status);
    };
    format::StorageBackend backend;
    prepare(backend);
    open_segment(backend, 8);
    auto record = make_record();
    ASSERT_TRUE(backend.consume_batch({&record, 1}, soon()).status.ok());
    ASSERT_TRUE(backend.seal_segment(RODAQ_SEAL_REASON_STOP, soon()).ok());
    const auto valid = root_ / "staging/8.mcap";
    ASSERT_EQ(run_checker(valid), 0);

    const auto corrupt = root_ / "corrupt.mcap";
    fs::copy_file(valid, corrupt);
    std::fstream file(corrupt, std::ios::binary | std::ios::in | std::ios::out);
    file.seekg(-12, std::ios::end);
    char crc = 0;
    file.get(crc);
    file.seekp(-12, std::ios::end);
    file.put(static_cast<char>(crc ^ 1));
    file.close();
    EXPECT_EQ(run_checker(corrupt), 1);

    // Changing Data timestamps leaves the Summary CRC intact but invalidates its statistics.
    const auto stale = root_ / "stale-statistics.mcap";
    fs::copy_file(valid, stale);
    mcap::McapReader reader;
    ASSERT_TRUE(reader.open(valid.string()).ok());
    mcap::RecordReader records(*reader.dataSource(), 8);
    std::optional<std::uint64_t> message_time_offset;
    while (auto data = records.next()) {
        if (data->opcode == mcap::OpCode::Message) {
            message_time_offset = records.curRecordOffset() + 9 + 2 + 4;
            break;
        }
    }
    ASSERT_TRUE(message_time_offset.has_value());
    std::fstream modified(stale, std::ios::binary | std::ios::in | std::ios::out);
    modified.seekg(static_cast<std::streamoff>(*message_time_offset));
    char time_byte = 0;
    modified.get(time_byte);
    modified.seekp(static_cast<std::streamoff>(*message_time_offset));
    modified.put(static_cast<char>(time_byte ^ 1));
    modified.close();
    EXPECT_EQ(run_checker(stale), 1);

    mcap::McapWriter writer;
    const auto missing = root_ / "missing-summary.mcap";
    mcap::McapWriterOptions options("ros2");
    options.noSummary = true;
    options.noChunking = true;
    ASSERT_TRUE(writer.open(missing.string(), options).ok());
    writer.close();
    EXPECT_EQ(run_checker(missing), 1);
}

TEST_F(McapStorageTest, EveryRotatedFileHasCompleteMultiChannelSummary) {
    format::StorageBackend backend;
    prepare(backend);
    ASSERT_TRUE(backend.prepare_descriptor(make_descriptor(2), soon()).ok());
    for (const auto id : {11U, 12U}) {
        open_segment(backend, id);
        std::array<storage::Record, 3> batch{
            make_record(1, 1, 100U * id), make_record(2, 1, 100U * id + 1U),
            make_record(1, 1, 100U * id + 2U)};
        ASSERT_TRUE(backend.consume_batch({batch.data(), batch.size()}, soon()).status.ok());
        auto sealed = backend.seal_segment(RODAQ_SEAL_REASON_STOP, soon());
        ASSERT_TRUE(sealed.ok());
        mcap::McapReader reader;
        ASSERT_TRUE(
            reader.open((root_ / "staging" / (std::to_string(id) + ".mcap")).string()).ok());
        const auto summary = reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan);
        ASSERT_TRUE(summary.ok()) << summary.message;
        ASSERT_TRUE(reader.statistics().has_value());
        EXPECT_EQ(reader.schemas().size(), 1U);
        EXPECT_EQ(reader.channels().size(), 2U);
        EXPECT_EQ(reader.statistics()->messageCount, 3U);
        EXPECT_EQ(reader.statistics()->messageStartTime, 100U * id);
        EXPECT_EQ(reader.statistics()->messageEndTime, 100U * id + 2U);
        std::uint64_t total = 0;
        for (const auto& count : reader.statistics()->channelMessageCounts) {
            EXPECT_TRUE(count.second == 1U || count.second == 2U);
            total += count.second;
        }
        EXPECT_EQ(total, 3U);
    }
}

TEST_F(McapStorageTest, SummaryWriteErrorsNeverReturnASealedFile) {
    for (const bool short_write : {false, true}) {
        bool sealing = false;
        bool injected = false;
        std::uint64_t seal_prefix_bytes = 0;
        format::StorageBackend backend([&](int fd, const void* bytes, std::size_t size) -> ssize_t {
            // Let the 13-byte DataEnd record succeed; fail inside the Summary itself.
            const bool in_summary = sealing && seal_prefix_bytes >= 13;
            if (sealing) {
                seal_prefix_bytes += size;
            }
            if (in_summary) {
                injected = true;
                if (short_write) {
                    return ::write(fd, bytes, size - 1);
                }
                errno = EIO;
                return -1;
            }
            return ::write(fd, bytes, size);
        });
        prepare(backend);
        open_segment(backend, short_write ? 22U : 21U);
        auto record = make_record();
        ASSERT_TRUE(backend.consume_batch({&record, 1}, soon()).status.ok());
        sealing = true;
        auto sealed = backend.seal_segment(RODAQ_SEAL_REASON_STOP, soon());
        EXPECT_EQ(
            sealed.status().code(), short_write ? StatusCode::DataLoss : StatusCode::Unavailable);
        EXPECT_TRUE(injected);
        EXPECT_FALSE(backend.seal_segment(RODAQ_SEAL_REASON_STOP, soon()).ok());
        EXPECT_TRUE(backend.quiesce(soon()).ok());
    }
}

TEST_F(McapStorageTest, PhysicalLimitAppliesBeforeHeaderBatchAndSealWrites) {
    format::StorageBackend reference;
    prepare(reference);
    open_segment(reference, 1);
    auto record = make_record();
    ASSERT_TRUE(reference.consume_batch({&record, 1}, soon()).status.ok());
    ASSERT_TRUE(reference.seal_segment(RODAQ_SEAL_REASON_STOP, soon()).ok());
    const auto native_file = root_ / "staging/1.mcap";
    const auto final_bytes = fs::file_size(native_file);
    // Independent physical Header length; §9 empty Summary reserve is 131.
    std::ifstream raw(native_file, std::ios::binary);
    raw.seekg(9);
    std::array<unsigned char, 8> length{};
    raw.read(reinterpret_cast<char*>(length.data()), length.size());
    std::uint64_t header_length = 0;
    for (std::size_t i = 0; i < length.size(); ++i) {
        header_length |= std::uint64_t{length[i]} << (8 * i);
    }
    const auto header_bytes = 8 + 9 + header_length;
    const auto path = (root_ / "staging").string();
    for (const auto limit :
         {std::uint64_t{1}, header_bytes, final_bytes - 1, final_bytes, final_bytes + 1}) {
        format::StorageBackend backend;
        ASSERT_TRUE(backend.configure(R"({"format_version":"1.0"})").ok());
        auto cfg = envelope();
        cfg.max_segment_file_bytes = limit;
        ASSERT_TRUE(backend.prepare(cfg, soon()).ok());
        ASSERT_TRUE(backend.prepare_descriptor(make_descriptor(), soon()).ok());
        const auto id = limit + 100;
        const auto file = root_ / "staging" / (std::to_string(id) + ".mcap");
        storage::SegmentSpec spec{
            {sizeof(storage::SegmentSpec)},
            id,
            {path.data(), static_cast<std::uint32_t>(path.size())}};
        const auto opened = backend.open_segment(spec, soon());
        if (limit < header_bytes + 131) {
            EXPECT_EQ(opened.status().code(), StatusCode::ResourceExhausted);
            EXPECT_FALSE(fs::exists(file));
        } else {
            ASSERT_TRUE(opened.ok());
            const auto written = backend.consume_batch({&record, 1}, soon());
            if (limit < final_bytes) {
                EXPECT_EQ(written.status.code(), StatusCode::ResourceExhausted);
                EXPECT_EQ(written.batch_result.consumed_prefix, 0U);
                EXPECT_EQ(
                    written.batch_result.tail_state, RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED);
                EXPECT_EQ(fs::file_size(file), header_bytes);
                const auto empty = backend.seal_segment(RODAQ_SEAL_REASON_STOP, soon());
                ASSERT_TRUE(empty.ok());
                EXPECT_TRUE(empty.value().files.empty());
                EXPECT_EQ(empty.value().final_output.output_units, 0U);
                EXPECT_FALSE(fs::exists(file));
            } else {
                ASSERT_TRUE(written.status.ok());
                EXPECT_EQ(written.batch_result.consumed_prefix, 1U);
                const auto sealed = backend.seal_segment(RODAQ_SEAL_REASON_STOP, soon());
                ASSERT_TRUE(sealed.ok());
                EXPECT_EQ(sealed.value().total_physical_bytes, final_bytes);
                EXPECT_EQ(fs::file_size(file), final_bytes);
                EXPECT_LE(fs::file_size(file), limit);
                mcap::McapReader reader;
                ASSERT_TRUE(reader.open(file.string()).ok());
                ASSERT_TRUE(reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan).ok());
                EXPECT_EQ(reader.statistics()->messageCount, 1U);
            }
        }
        EXPECT_TRUE(backend.quiesce(soon()).ok());
    }
}

TEST_F(McapStorageTest, ExpiredDeadlineFailsClosedAcrossPrepareOpenWriteAndSeal) {
    const auto expired = plugin::Deadline::from_native({1}).value();
    format::StorageBackend backend;
    ASSERT_TRUE(backend.configure(R"({"format_version":"1.0"})").ok());
    EXPECT_EQ(backend.prepare(envelope(), expired).status().code(), StatusCode::DeadlineExceeded);
    ASSERT_TRUE(backend.prepare(envelope(), soon()).ok());
    EXPECT_EQ(
        backend.prepare_descriptor(make_descriptor(), expired).status().code(),
        StatusCode::DeadlineExceeded);
    ASSERT_TRUE(backend.prepare_descriptor(make_descriptor(), soon()).ok());

    const auto path = (root_ / "staging").string();
    storage::SegmentSpec spec{
        {sizeof(storage::SegmentSpec)}, 3, {path.data(), static_cast<std::uint32_t>(path.size())}};
    EXPECT_EQ(backend.open_segment(spec, expired).status().code(), StatusCode::DeadlineExceeded);
    ASSERT_TRUE(backend.open_segment(spec, soon()).ok());

    auto rec = make_record();
    auto write_expired = backend.consume_batch({&rec, 1}, expired);
    EXPECT_EQ(write_expired.status.code(), StatusCode::DeadlineExceeded);
    EXPECT_EQ(write_expired.batch_result.consumed_prefix, 0U);
    EXPECT_EQ(write_expired.batch_result.tail_state, RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED);

    ASSERT_TRUE(backend.consume_batch({&rec, 1}, soon()).status.ok());
    EXPECT_EQ(
        backend.seal_segment(RODAQ_SEAL_REASON_STOP, expired).status().code(),
        StatusCode::DeadlineExceeded);
    EXPECT_TRUE(backend.quiesce(soon()).ok());
}

TEST_F(McapStorageTest, UnwrittenSinkFailureIsKnownUnconsumedAndPluginPackageLoadsViaManager) {
    bool fail_write = false;
    format::StorageBackend backend([&](int fd, const void* data, std::size_t size) -> ssize_t {
        if (fail_write) {
            errno = EIO;
            return -1;
        }
        return ::write(fd, data, size);
    });
    prepare(backend);
    open_segment(backend, 9);
    auto rec = make_record();
    fail_write = true;
    auto failed = backend.consume_batch({&rec, 1}, soon());
    EXPECT_FALSE(failed.status.ok());
    EXPECT_EQ(failed.batch_result.tail_state, RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED);

    // Load actual installed MCAP DSO through PluginManager.
    plugin::PluginManagerOptions opts;
    opts.search_paths = {RODAQ_MCAP_PACKAGE};
    opts.max_loaded_plugins = 1;
    opts.max_instances = 1;
    opts.max_config_size = 4096;
    opts.shutdown_timeout = 2s;
    auto mgr = plugin::PluginManager::create(std::move(opts));
    ASSERT_TRUE(mgr.ok()) << mgr.status().message();
    manager_.emplace(std::move(mgr.value()));
    auto lib = manager_->load("com.rodaq.storage.mcap", "1.0.0");
    ASSERT_TRUE(lib.ok()) << lib.status().message();
    auto inst = lib.value().create_instance(R"({"format_version":"1.0"})");
    ASSERT_TRUE(inst.ok()) << inst.status().message();
    auto handle = inst.value().query<storage::Interface>();
    ASSERT_TRUE(handle.ok());
    ASSERT_TRUE(handle.value().prepare(envelope(), soon()).ok());
    ASSERT_TRUE(handle.value().quiesce(soon()).ok());
    ASSERT_TRUE(inst.value().close(soon()).ok());
}

TEST_F(McapStorageTest, GenericProfileWritesArbitraryEncodingOptionalSchemaAndNoRosbag2Metadata) {
    format::StorageBackend backend;
    ASSERT_TRUE(backend.configure(R"({"format_version":"1.0","profile":"generic"})").ok());
    ASSERT_TRUE(backend.prepare(envelope(), soon()).ok());

    // Stream 1: schemaless JSON payload (allowed in generic profile).
    storage::StreamDescriptor schemaless{};
    schemaless.header.struct_size = sizeof(schemaless);
    schemaless.stream_id = 1;
    schemaless.descriptor_id = 1;
    schemaless.channel_name = {"/telemetry", 10};
    schemaless.message_encoding = {"json", 4};
    ASSERT_TRUE(backend.prepare_descriptor(schemaless, soon()).ok());

    // Stream 2: custom jsonschema payload with custom metadata (ignored by generic MCAP).
    const std::string schema_text = R"({"type":"object"})";
    const std::string custom_meta = R"({"sensor":"imu"})";
    storage::StreamDescriptor with_schema{};
    with_schema.header.struct_size = sizeof(with_schema);
    with_schema.stream_id = 2;
    with_schema.descriptor_id = 2;
    with_schema.channel_name = {"/imu", 4};
    with_schema.message_encoding = {"json", 4};
    with_schema.schema_name = {"ImuSample", 9};
    with_schema.schema_encoding = {"jsonschema", 10};
    with_schema.schema = {
        reinterpret_cast<const std::uint8_t*>(schema_text.data()),
        static_cast<std::uint32_t>(schema_text.size())};
    with_schema.metadata = {
        {"custom/1.0", 10}, {custom_meta.data(), static_cast<std::uint32_t>(custom_meta.size())}};
    ASSERT_TRUE(backend.prepare_descriptor(with_schema, soon()).ok());

    open_segment(backend, 41);
    std::array<storage::Record, 2> batch{
        make_record(1, 1, 1000, false, 0), make_record(2, 2, 2000, true, 1900)};
    ASSERT_TRUE(backend.consume_batch({batch.data(), batch.size()}, soon()).status.ok());
    ASSERT_TRUE(backend.seal_segment(RODAQ_SEAL_REASON_STOP, soon()).ok());

    mcap::McapReader reader;
    ASSERT_TRUE(reader.open((root_ / "staging" / "41.mcap").string()).ok());
    std::vector<std::string> topics;
    for (const auto& view : reader.readMessages()) {
        topics.push_back(view.channel->topic);
        if (view.channel->topic == "/telemetry") {
            EXPECT_EQ(view.channel->schemaId, 0U);
            EXPECT_EQ(view.schema, nullptr);
        } else {
            ASSERT_NE(view.schema, nullptr);
            EXPECT_EQ(view.schema->name, "ImuSample");
            EXPECT_EQ(view.schema->encoding, "jsonschema");
        }
    }
    ASSERT_EQ(topics.size(), 2U);
    ASSERT_TRUE(reader.header().has_value());
    EXPECT_EQ(reader.header()->profile, "");
    bool saw_rosbag2 = false;
    mcap::TypedRecordReader records(*reader.dataSource(), 8);
    records.onMetadata = [&](const mcap::Metadata& meta, mcap::ByteOffset) {
        if (meta.name == "rosbag2") {
            saw_rosbag2 = true;
        }
    };
    while (records.next()) {
    }
    EXPECT_TRUE(records.status().ok());
    EXPECT_FALSE(saw_rosbag2);
}

TEST_F(McapStorageTest, Ros2DistroDecisionTableCoversExplicitAgreedConflictingAndMissingCases) {
    auto read_ros_distro = [&](const fs::path& file) -> std::optional<std::string> {
        mcap::McapReader reader;
        EXPECT_TRUE(reader.open(file.string()).ok());
        for (const auto& view : reader.readMessages()) {
            (void)view;
        }
        EXPECT_TRUE(reader.header().has_value());
        EXPECT_EQ(reader.header()->profile, "ros2");
        std::optional<std::string> found;
        mcap::TypedRecordReader records(*reader.dataSource(), 8);
        records.onMetadata = [&](const mcap::Metadata& meta, mcap::ByteOffset) {
            if (meta.name == "rosbag2") {
                auto it = meta.metadata.find("ROS_DISTRO");
                if (it != meta.metadata.end()) {
                    found = it->second;
                }
            }
        };
        while (records.next()) {
        }
        EXPECT_TRUE(records.status().ok());
        return found;
    };

    const std::string meta_humble = R"({"subscription":{"ros_distribution":"humble"}})";
    const std::string meta_jazzy = R"({"subscription":{"ros_distribution":"jazzy"}})";

    // Cell 3: ros2 + explicit ros_distro + descriptor without ros_distribution -> writes explicit.
    {
        format::StorageBackend b;
        ASSERT_TRUE(
            b.configure(R"({"format_version":"1.0","profile":"ros2","ros_distro":"humble"})").ok());
        ASSERT_TRUE(b.prepare(envelope(), soon()).ok());
        ASSERT_TRUE(b.prepare_descriptor(make_descriptor(1, 1), soon()).ok());
        open_segment(b, 51);
        auto r = make_record(1, 1, 100);
        ASSERT_TRUE(b.consume_batch({&r, 1}, soon()).status.ok());
        ASSERT_TRUE(b.seal_segment(RODAQ_SEAL_REASON_STOP, soon()).ok());
        EXPECT_EQ(
            read_ros_distro(root_ / "staging" / "51.mcap"), std::optional<std::string>{"humble"});
    }

    // Cell 4 & Cell 5: ros2 + explicit ros_distro -> matching succeeds, conflicting returns
    // Conflict.
    {
        format::StorageBackend b;
        ASSERT_TRUE(
            b.configure(R"({"format_version":"1.0","profile":"ros2","ros_distro":"humble"})").ok());
        ASSERT_TRUE(b.prepare(envelope(), soon()).ok());
        auto d_match = make_descriptor(1, 1);
        d_match.metadata = {
            {"ros2/1.0", 8}, {meta_humble.data(), static_cast<std::uint32_t>(meta_humble.size())}};
        ASSERT_TRUE(b.prepare_descriptor(d_match, soon()).ok());

        auto d_conflict = make_descriptor(2, 2);
        d_conflict.metadata = {
            {"ros2/1.0", 8}, {meta_jazzy.data(), static_cast<std::uint32_t>(meta_jazzy.size())}};
        EXPECT_EQ(b.prepare_descriptor(d_conflict, soon()).status().code(), StatusCode::Conflict);

        open_segment(b, 52);
        auto r = make_record(1, 1, 100);
        ASSERT_TRUE(b.consume_batch({&r, 1}, soon()).status.ok());
        ASSERT_TRUE(b.seal_segment(RODAQ_SEAL_REASON_STOP, soon()).ok());
        EXPECT_EQ(
            read_ros_distro(root_ / "staging" / "52.mcap"), std::optional<std::string>{"humble"});
    }

    // Cell 6: ros2 + no explicit ros_distro + all descriptors agree -> auto-emits agreed distro.
    {
        format::StorageBackend b;
        ASSERT_TRUE(b.configure(R"({"format_version":"1.0","profile":"ros2"})").ok());
        ASSERT_TRUE(b.prepare(envelope(), soon()).ok());
        auto d1 = make_descriptor(1, 1);
        d1.metadata = {
            {"ros2/1.0", 8}, {meta_humble.data(), static_cast<std::uint32_t>(meta_humble.size())}};
        auto d2 = make_descriptor(2, 2);
        d2.metadata = {
            {"ros2/1.0", 8}, {meta_humble.data(), static_cast<std::uint32_t>(meta_humble.size())}};
        ASSERT_TRUE(b.prepare_descriptor(d1, soon()).ok());
        ASSERT_TRUE(b.prepare_descriptor(d2, soon()).ok());
        open_segment(b, 53);
        auto r = make_record(1, 1, 100);
        ASSERT_TRUE(b.consume_batch({&r, 1}, soon()).status.ok());
        ASSERT_TRUE(b.seal_segment(RODAQ_SEAL_REASON_STOP, soon()).ok());
        EXPECT_EQ(
            read_ros_distro(root_ / "staging" / "53.mcap"), std::optional<std::string>{"humble"});
    }

    // Cell 7a: ros2 + no explicit ros_distro + missing descriptor distro -> omits rosbag2 metadata.
    {
        format::StorageBackend b;
        ASSERT_TRUE(b.configure(R"({"format_version":"1.0","profile":"ros2"})").ok());
        ASSERT_TRUE(b.prepare(envelope(), soon()).ok());
        ASSERT_TRUE(b.prepare_descriptor(make_descriptor(1, 1), soon()).ok());
        open_segment(b, 54);
        auto r = make_record(1, 1, 100);
        ASSERT_TRUE(b.consume_batch({&r, 1}, soon()).status.ok());
        ASSERT_TRUE(b.seal_segment(RODAQ_SEAL_REASON_STOP, soon()).ok());
        EXPECT_FALSE(read_ros_distro(root_ / "staging" / "54.mcap").has_value());
    }

    // Cell 7b: ros2 + no explicit ros_distro + disagreeing descriptor distros -> omits rosbag2
    // metadata.
    {
        format::StorageBackend b;
        ASSERT_TRUE(b.configure(R"({"format_version":"1.0","profile":"ros2"})").ok());
        ASSERT_TRUE(b.prepare(envelope(), soon()).ok());
        auto d1 = make_descriptor(1, 1);
        d1.metadata = {
            {"ros2/1.0", 8}, {meta_humble.data(), static_cast<std::uint32_t>(meta_humble.size())}};
        auto d2 = make_descriptor(2, 2);
        d2.metadata = {
            {"ros2/1.0", 8}, {meta_jazzy.data(), static_cast<std::uint32_t>(meta_jazzy.size())}};
        ASSERT_TRUE(b.prepare_descriptor(d1, soon()).ok());
        ASSERT_TRUE(b.prepare_descriptor(d2, soon()).ok());
        open_segment(b, 55);
        auto r = make_record(1, 1, 100);
        ASSERT_TRUE(b.consume_batch({&r, 1}, soon()).status.ok());
        ASSERT_TRUE(b.seal_segment(RODAQ_SEAL_REASON_STOP, soon()).ok());
        EXPECT_FALSE(read_ros_distro(root_ / "staging" / "55.mcap").has_value());
    }
}

}  // namespace

TEST_F(McapStorageTest, PartialPrefixAndFullPrefixCutsPreserveExactNativeSealReserve) {
    format::StorageBackend reference;
    prepare(reference);
    open_segment(reference, 1001);
    std::array<storage::Record, 2> records{make_record(), make_record(1, 1, 2000)};
    ASSERT_TRUE(reference.consume_batch({records.data(), 2}, soon()).status.ok());
    const auto before = reference.segment_usage().value();
    ASSERT_TRUE(reference.seal_segment(RODAQ_SEAL_REASON_STOP, soon()).ok());
    const auto two_messages = fs::file_size(root_ / "staging/1001.mcap");
    EXPECT_EQ(before.file_bytes + before.seal_reserve_bytes, two_messages);
    for (const auto limit : {two_messages - 1, two_messages, two_messages + 1}) {
        format::StorageBackend backend;
        ASSERT_TRUE(backend.configure(R"({"format_version":"1.0"})").ok());
        auto cfg = envelope();
        cfg.max_segment_file_bytes = limit;
        ASSERT_TRUE(backend.prepare(cfg, soon()).ok());
        ASSERT_TRUE(backend.prepare_descriptor(make_descriptor(), soon()).ok());
        open_segment(backend, limit);
        const auto result = backend.consume_batch({records.data(), 2}, soon());
        ASSERT_TRUE(result.status.ok());
        EXPECT_EQ(result.batch_result.consumed_prefix, limit < two_messages ? 1U : 2U);
        EXPECT_EQ(result.batch_result.progress, RODAQ_STORAGE_PROGRESS_LEGAL_BOUNDARY);
        EXPECT_EQ(
            result.batch_result.tail_state, limit < two_messages
                                                ? RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED
                                                : RODAQ_STORAGE_TAIL_NONE);
        const auto usage = backend.segment_usage().value();
        ASSERT_LE(usage.file_bytes + usage.seal_reserve_bytes, limit);
        const auto sealed = backend.seal_segment(RODAQ_SEAL_REASON_ROTATION, soon());
        ASSERT_TRUE(sealed.ok());
        EXPECT_EQ(sealed.value().total_physical_bytes, usage.file_bytes + usage.seal_reserve_bytes);
        mcap::McapReader reader;
        ASSERT_TRUE(
            reader.open((root_ / "staging" / (std::to_string(limit) + ".mcap")).string()).ok());
        ASSERT_TRUE(reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan).ok());
        EXPECT_EQ(reader.statistics()->messageCount, result.batch_result.consumed_prefix);
        EXPECT_EQ(sealed.value().final_output.output_units, reader.statistics()->messageCount);
    }
}

TEST_F(McapStorageTest, SoftCutK0AndEmptyCloseNeverCreateEmptyPublicationEvidence) {
    format::StorageBackend backend;
    prepare(backend);
    open_segment(backend, 101);
    ASSERT_TRUE(backend.request_soft_cut().ok());
    auto record = make_record();
    const auto first = backend.consume_batch({&record, 1}, soon());
    ASSERT_TRUE(first.status.ok());
    EXPECT_EQ(first.batch_result.consumed_prefix, 1U);
    EXPECT_EQ(first.batch_result.progress, RODAQ_STORAGE_PROGRESS_LEGAL_BOUNDARY);
    const auto before = fs::file_size(root_ / "staging/101.mcap");
    const auto second = backend.consume_batch({&record, 1}, soon());
    ASSERT_TRUE(second.status.ok());
    EXPECT_EQ(second.batch_result.consumed_prefix, 0U);
    EXPECT_EQ(second.batch_result.progress, RODAQ_STORAGE_PROGRESS_LEGAL_BOUNDARY);
    EXPECT_EQ(second.batch_result.tail_state, RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED);
    EXPECT_EQ(fs::file_size(root_ / "staging/101.mcap"), before);
    ASSERT_TRUE(backend.seal_segment(RODAQ_SEAL_REASON_PAUSE, soon()).ok());
    open_segment(backend, 102);
    const auto empty = backend.seal_segment(RODAQ_SEAL_REASON_SHUTDOWN, soon());
    ASSERT_TRUE(empty.ok());
    EXPECT_TRUE(empty.value().files.empty());
    EXPECT_EQ(empty.value().total_physical_bytes, 0U);
    EXPECT_EQ(empty.value().final_output.output_units, 0U);
    EXPECT_FALSE(fs::exists(root_ / "staging/102.mcap"));
}

TEST_F(McapStorageTest, PartialMessageWriteIsUnknownAndFirstFailureSurvivesAbort) {
    bool inject = false;
    bool message = false;
    format::StorageBackend backend([&](int fd, const void* data, std::size_t size) -> ssize_t {
        if (inject && !message && size == 1 && *static_cast<const unsigned char*>(data) == 5) {
            message = true;
            return ::write(fd, data, size);
        }
        if (inject && message) {
            return ::write(fd, data, size / 2);
        }
        return ::write(fd, data, size);
    });
    prepare(backend);
    open_segment(backend, 201);
    inject = true;
    auto record = make_record();
    const auto result = backend.consume_batch({&record, 1}, soon());
    EXPECT_EQ(result.status.code(), StatusCode::DataLoss);
    EXPECT_EQ(result.batch_result.consumed_prefix, 0U);
    EXPECT_EQ(result.batch_result.tail_state, RODAQ_STORAGE_TAIL_UNKNOWN);
    const auto facts = backend.output_facts().value();
    EXPECT_EQ(facts.output_units, 0U);
    EXPECT_EQ(facts.output_failures, 1U);
    EXPECT_EQ(facts.first_failure_status, RODAQ_STATUS_DATA_LOSS);
    EXPECT_FALSE(backend.seal_segment(RODAQ_SEAL_REASON_STOP, soon()).ok());
    EXPECT_TRUE(backend.abort_segment(soon()).ok());
    EXPECT_TRUE(backend.quiesce(soon()).ok());
    EXPECT_EQ(backend.output_facts().value().first_failure_status, facts.first_failure_status);
    EXPECT_EQ(backend.output_facts().value().output_failures, 1U);
}

TEST_F(McapStorageTest, SealAbortAndQuiesceReleaseActualFileAndDirectoryOwners) {
    const auto owners = [&] {
        std::size_t count = 0;
        for (const auto& entry : fs::directory_iterator("/proc/self/fd")) {
            std::error_code error;
            const auto target = fs::read_symlink(entry.path(), error).string();
            if (!error && target.rfind(root_.string(), 0) == 0) {
                ++count;
            }
        }
        return count;
    };
    for (unsigned mode = 0; mode < 4; ++mode) {
        format::StorageBackend backend;
        prepare(backend);
        open_segment(backend, 400 + mode);
        EXPECT_EQ(owners(), 2U);
        if (mode == 0) {
            auto record = make_record();
            ASSERT_TRUE(backend.consume_batch({&record, 1}, soon()).status.ok());
        }
        if (mode <= 1) {
            ASSERT_TRUE(backend.seal_segment(RODAQ_SEAL_REASON_STOP, soon()).ok());
        } else if (mode == 2) {
            ASSERT_TRUE(backend.abort_segment(soon()).ok());
        } else {
            ASSERT_TRUE(backend.quiesce(soon()).ok());
        }
        EXPECT_EQ(owners(), 0U);
    }
}

TEST_F(McapStorageTest, ActualCloseFailurePreventsSealAndPreservesConsumedFacts) {
    unsigned closed = 0;
    format::StorageBackend backend({}, [&] {
        ++closed;
        return EIO;
    });
    prepare(backend);
    open_segment(backend, 410);
    auto record = make_record();
    ASSERT_TRUE(backend.consume_batch({&record, 1}, soon()).status.ok());
    auto sealed = backend.seal_segment(RODAQ_SEAL_REASON_STOP, soon());
    ASSERT_FALSE(sealed.ok());
    EXPECT_EQ(sealed.status().code(), StatusCode::Unavailable);
    EXPECT_EQ(closed, 1U);
    const auto facts = backend.output_facts().value();
    EXPECT_EQ(facts.output_units, 1U);
    EXPECT_EQ(facts.output_failures, 1U);
    EXPECT_EQ(facts.first_failure_status, RODAQ_STATUS_UNAVAILABLE);
    ASSERT_TRUE(backend.abort_segment(soon()).ok());
    ASSERT_TRUE(backend.quiesce(soon()).ok());
    EXPECT_EQ(closed, 1U);
    // Valid format alone is insufficient to authorize a successful Seal.
    mcap::McapReader reader;
    ASSERT_TRUE(reader.open((root_ / "staging/410.mcap").string()).ok());
    ASSERT_TRUE(reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan).ok());
    EXPECT_EQ(reader.statistics()->messageCount, 1U);
}

TEST_F(McapStorageTest, RejectedLateDescriptorDoesNotMaterializeSchemaOrChannel) {
    format::StorageBackend reference;
    prepare(reference);
    open_segment(reference, 420);
    auto record = make_record();
    ASSERT_TRUE(reference.consume_batch({&record, 1}, soon()).status.ok());
    ASSERT_TRUE(reference.seal_segment(RODAQ_SEAL_REASON_STOP, soon()).ok());
    const auto one_message = fs::file_size(root_ / "staging/420.mcap");
    format::StorageBackend backend;
    ASSERT_TRUE(backend.configure(R"({"format_version":"1.0"})").ok());
    auto cfg = envelope();
    cfg.max_segment_file_bytes = one_message + 64;
    ASSERT_TRUE(backend.prepare(cfg, soon()).ok());
    ASSERT_TRUE(backend.prepare_descriptor(make_descriptor(), soon()).ok());
    open_segment(backend, 421);
    ASSERT_TRUE(backend.consume_batch({&record, 1}, soon()).status.ok());
    const auto before = fs::file_size(root_ / "staging/421.mcap");
    auto late = make_descriptor(2, 2);
    const std::string schema(512, 'x');
    late.schema = {
        reinterpret_cast<const std::uint8_t*>(schema.data()),
        static_cast<std::uint32_t>(schema.size())};
    ASSERT_TRUE(backend.prepare_descriptor(late, soon()).ok());
    auto late_record = make_record(2, 2);
    const auto result = backend.consume_batch({&late_record, 1}, soon());
    ASSERT_TRUE(result.status.ok());
    EXPECT_EQ(result.batch_result.consumed_prefix, 0U);
    EXPECT_EQ(result.batch_result.progress, RODAQ_STORAGE_PROGRESS_LEGAL_BOUNDARY);
    EXPECT_EQ(fs::file_size(root_ / "staging/421.mcap"), before);
    ASSERT_TRUE(backend.seal_segment(RODAQ_SEAL_REASON_ROTATION, soon()).ok());
    EXPECT_EQ(fs::file_size(root_ / "staging/421.mcap"), one_message);
    mcap::McapReader reader;
    ASSERT_TRUE(reader.open((root_ / "staging/421.mcap").string()).ok());
    ASSERT_TRUE(reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan).ok());
    EXPECT_EQ(reader.schemas().size(), 1U);
    EXPECT_EQ(reader.channels().size(), 1U);
    EXPECT_EQ(reader.statistics()->messageCount, 1U);
}

TEST_F(McapStorageTest, RealEnospcPreservesPrefixAndCannotReturnSealedOutput) {
    if (std::getenv("RODAQ_D5_ENOSPC_CHILD") == nullptr) {
        const auto executable = fs::read_symlink("/proc/self/exe").string();
        const auto child = fork();
        ASSERT_GE(child, 0);
        if (child == 0) {
            setenv("RODAQ_D5_ENOSPC_CHILD", "1", 1);
            unsetenv("RODAQ_NATIVE_ARTIFACT_ROOT");
            execlp(
                "unshare", "unshare", "--user", "--map-root-user", "--mount", "--fork",
                executable.c_str(),
                "--gtest_filter=McapStorageTest."
                "RealEnospcPreservesPrefixAndCannotReturnSealedOutput",
                static_cast<char*>(nullptr));
            _exit(127);
        }
        int status = 0;
        ASSERT_EQ(waitpid(child, &status, 0), child);
        ASSERT_TRUE(WIFEXITED(status));
        EXPECT_EQ(WEXITSTATUS(status), 0);
        return;
    }
    const auto staging = root_ / "staging";
    ASSERT_EQ(mount("tmpfs", staging.c_str(), "tmpfs", 0, "size=1048576"), 0);
    struct Unmount {
        fs::path path;
        ~Unmount() { umount2(path.c_str(), MNT_DETACH); }
    } unmount{staging};
    format::StorageBackend backend;
    ASSERT_TRUE(backend.configure(R"({"format_version":"1.0"})").ok());
    auto cfg = envelope();
    cfg.max_record_bytes = 65536;
    cfg.max_batch_bytes = 65536;
    cfg.max_segment_input_bytes = 1048576;
    cfg.max_segment_file_bytes = 1048576;
    ASSERT_TRUE(backend.prepare(cfg, soon()).ok());
    ASSERT_TRUE(backend.prepare_descriptor(make_descriptor(), soon()).ok());
    open_segment(backend, 430);
    auto first = make_record();
    ASSERT_TRUE(backend.consume_batch({&first, 1}, soon()).status.ok());
    const int filler = open((staging / "filler").c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
    ASSERT_GE(filler, 0);
    std::array<char, 4096> block{};
    ssize_t written;
    do {
        written = write(filler, block.data(), block.size());
    } while (written > 0);
    const auto error = errno;
    close(filler);
    ASSERT_EQ(written, -1);
    ASSERT_EQ(error, ENOSPC);
    struct statvfs space {};
    ASSERT_EQ(statvfs(staging.c_str(), &space), 0);
    ASSERT_EQ(space.f_bavail, 0U);
    const std::vector<std::uint8_t> payload(65536, 42);
    auto second = make_record();
    second.payload = {payload.data(), static_cast<std::uint32_t>(payload.size())};
    const auto failed = backend.consume_batch({&second, 1}, soon());
    ASSERT_FALSE(failed.status.ok());
    EXPECT_TRUE(
        failed.status.code() == StatusCode::DataLoss ||
        failed.status.code() == StatusCode::ResourceExhausted);
    EXPECT_EQ(failed.batch_result.consumed_prefix, 0U);
    EXPECT_EQ(failed.batch_result.tail_state, RODAQ_STORAGE_TAIL_UNKNOWN);
    EXPECT_EQ(backend.output_facts().value().output_units, 1U);
    EXPECT_EQ(backend.output_facts().value().output_failures, 1U);
    EXPECT_FALSE(backend.seal_segment(RODAQ_SEAL_REASON_STOP, soon()).ok());
    const auto physical = fs::file_size(staging / "430.mcap");
    EXPECT_EQ(backend.segment_usage().value().file_bytes, physical);
    ASSERT_TRUE(backend.abort_segment(soon()).ok());
    ASSERT_TRUE(backend.quiesce(soon()).ok());
    EXPECT_EQ(fs::file_size(staging / "430.mcap"), physical);
}

TEST_F(McapStorageTest, MultiSchemaMetadataAndLateChannelsRespectExactPhysicalEdges) {
    for (const bool generic : {false, true}) {
        const std::string config = generic ? R"({"format_version":"1.0","profile":"generic"})"
                                           : R"({"format_version":"1.0","ros_distro":"humble"})";
        auto second = make_descriptor(2, 2);
        second.schema_name = {"std_msgs/msg/UInt32", 19};
        second.schema = {reinterpret_cast<const std::uint8_t*>("uint32 data\n"), 12};
        second.channel_name = {"/second", 7};
        const std::array<storage::Record, 2> records{make_record(), make_record(2, 2, 2001)};
        const auto initialize = [&](format::StorageBackend& backend, std::uint64_t hard) {
            EXPECT_TRUE(backend.configure(config).ok());
            auto limits = envelope();
            limits.max_segment_file_bytes = hard;
            EXPECT_TRUE(backend.prepare(limits, soon()).ok());
            EXPECT_TRUE(backend.prepare_descriptor(make_descriptor(), soon()).ok());
        };
        format::StorageBackend reference;
        initialize(reference, 100000);
        const auto base = generic ? 500U : 600U;
        open_segment(reference, base);
        ASSERT_TRUE(reference.consume_batch({records.data(), 1}, soon()).status.ok());
        ASSERT_TRUE(reference.prepare_descriptor(second, soon()).ok());
        ASSERT_TRUE(reference.consume_batch({records.data() + 1, 1}, soon()).status.ok());
        ASSERT_TRUE(reference.seal_segment(RODAQ_SEAL_REASON_STOP, soon()).ok());
        const auto physical = fs::file_size(root_ / "staging" / (std::to_string(base) + ".mcap"));
        for (const auto hard : {physical - 1, physical, physical + 1}) {
            format::StorageBackend backend;
            initialize(backend, hard);
            const auto segment = base * 1000 + hard;
            open_segment(backend, segment);
            ASSERT_TRUE(backend.consume_batch({records.data(), 1}, soon()).status.ok());
            ASSERT_TRUE(backend.prepare_descriptor(second, soon()).ok());
            const auto outcome = backend.consume_batch({records.data() + 1, 1}, soon());
            ASSERT_TRUE(outcome.status.ok());
            EXPECT_EQ(outcome.batch_result.consumed_prefix, hard < physical ? 0U : 1U);
            EXPECT_EQ(outcome.batch_result.progress, RODAQ_STORAGE_PROGRESS_LEGAL_BOUNDARY);
            const auto usage = backend.segment_usage().value();
            ASSERT_LE(usage.file_bytes + usage.seal_reserve_bytes, hard);
            auto sealed = backend.seal_segment(RODAQ_SEAL_REASON_ROTATION, soon());
            ASSERT_TRUE(sealed.ok());
            const auto file = root_ / "staging" / (std::to_string(segment) + ".mcap");
            EXPECT_EQ(fs::file_size(file), usage.file_bytes + usage.seal_reserve_bytes);
            mcap::McapReader reader;
            ASSERT_TRUE(reader.open(file.string()).ok());
            ASSERT_TRUE(reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan).ok());
            EXPECT_EQ(reader.schemas().size(), hard < physical ? 1U : 2U);
            EXPECT_EQ(reader.channels().size(), hard < physical ? 1U : 2U);
            EXPECT_EQ(reader.statistics()->messageCount, hard < physical ? 1U : 2U);
        }
    }
}

TEST_F(McapStorageTest, ZeroLengthMessageIsOutputAndDiffersFromEmptyClose) {
    format::StorageBackend backend;
    ASSERT_TRUE(backend.configure(R"({"format_version":"1.0","profile":"generic"})").ok());
    ASSERT_TRUE(backend.prepare(envelope(), soon()).ok());
    auto descriptor = make_descriptor();
    descriptor.schema = {};
    descriptor.schema_name = {};
    descriptor.schema_encoding = {};
    descriptor.message_encoding = {"raw", 3};
    ASSERT_TRUE(backend.prepare_descriptor(descriptor, soon()).ok());
    open_segment(backend, 700);
    auto record = make_record();
    record.payload = {};
    auto result = backend.consume_batch({&record, 1}, soon());
    ASSERT_TRUE(result.status.ok());
    EXPECT_EQ(result.batch_result.consumed_prefix, 1U);
    auto sealed = backend.seal_segment(RODAQ_SEAL_REASON_STOP, soon());
    ASSERT_TRUE(sealed.ok());
    ASSERT_EQ(sealed.value().files.size(), 1U);
    EXPECT_EQ(sealed.value().final_output.output_units, 1U);
    mcap::McapReader reader;
    ASSERT_TRUE(reader.open((root_ / "staging/700.mcap").string()).ok());
    ASSERT_TRUE(reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan).ok());
    EXPECT_EQ(reader.statistics()->messageCount, 1U);
    for (const auto& message : reader.readMessages()) {
        EXPECT_EQ(message.message.dataSize, 0U);
        EXPECT_EQ(message.channel->schemaId, 0U);
    }
}

TEST_F(McapStorageTest, NativeWriteActualReturnRetainsOwnerAndConfirmsPrefixAfterDeadline) {
    std::promise<void> entered;
    std::promise<void> release;
    auto returned = entered.get_future();
    const auto released = release.get_future().share();
    bool block = false;
    format::StorageBackend backend([&](int fd, const void* bytes, std::size_t size) -> ssize_t {
        if (block) {
            block = false;
            entered.set_value();
            released.wait();
            // The actual file owner remains valid after the observer's deadline.
            EXPECT_GE(fcntl(fd, F_GETFD), 0);
        }
        return ::write(fd, bytes, size);
    });
    prepare(backend);
    open_segment(backend, 710);
    auto record = make_record();
    block = true;
    auto native = std::async(std::launch::async, [&] {
        return backend.consume_batch({&record, 1}, plugin::Deadline::after(50ms).value());
    });
    const auto entry = returned.wait_for(1s);
    EXPECT_EQ(entry, std::future_status::ready);
    if (entry == std::future_status::ready) {
        EXPECT_EQ(native.wait_for(80ms), std::future_status::timeout);
    }
    release.set_value();
    const auto result = native.get();
    ASSERT_TRUE(result.status.ok());
    EXPECT_EQ(result.batch_result.consumed_prefix, 1U);
    EXPECT_EQ(result.batch_result.tail_state, RODAQ_STORAGE_TAIL_NONE);
    auto sealed = backend.seal_segment(RODAQ_SEAL_REASON_STOP, soon());
    ASSERT_TRUE(sealed.ok());
    mcap::McapReader reader;
    ASSERT_TRUE(reader.open((root_ / "staging/710.mcap").string()).ok());
    ASSERT_TRUE(reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan).ok());
    EXPECT_EQ(reader.statistics()->messageCount, 1U);
    EXPECT_EQ(sealed.value().total_physical_bytes, fs::file_size(root_ / "staging/710.mcap"));
}
