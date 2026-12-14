#include "runtime_fixture.hpp"

#ifdef RODAQ_MCAP_PACKAGE
#include <rodaq/daq/runtime.hpp>
#include <rclcpp/version.h>

#include <map>
#include <set>

#include "persistence/atomic_file.hpp"

namespace rodaq::test::ros2_backend {

namespace {

std::uint64_t wall_nanoseconds() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                          std::chrono::system_clock::now().time_since_epoch())
                                          .count());
}

void expect_mcap_timestamps(
    const mcap::Message& message, std::uint64_t first, std::uint64_t last, bool& saw_source_time) {
    EXPECT_GT(message.logTime, 0ULL);
    EXPECT_GE(message.publishTime, first);
    EXPECT_LE(message.publishTime, last);
#if RCLCPP_VERSION_MAJOR < 28
    EXPECT_EQ(message.publishTime, message.logTime);
#endif
    saw_source_time |= message.publishTime != message.logTime;
}

void expect_source_timestamp_if_qualified(bool saw_source_time) {
#if RCLCPP_VERSION_MAJOR >= 28
    if (std::string_view(rmw_get_implementation_identifier()) == "rmw_fastrtps_cpp") {
        EXPECT_TRUE(saw_source_time);
    }
#else
    EXPECT_FALSE(saw_source_time);
#endif
}

}  // namespace

TEST_F(Ros2Runtime, SeparatelyInstalledCustomMessageRecordsWithoutCompiledMessageHeaders) {
    open_core();
    ASSERT_TRUE(core);
    constexpr const char* type = "rodaq_qualification_msgs/msg/Probe";
    auto source = config();
    source["streams"][0]["type"] = type;
    TaskConfig task;
    task.name = "Unknown compiled message with recursive Header schema";
    PipelineConfig pipeline;
    pipeline.segment_policy.targets = rodaq::LimitTargets::duration(60s).value();
    pipeline.resource_profile = "basic";
    pipeline.output_root = "local";
    pipeline.acquisition = {"com.rodaq.acquisition.ros2", "1.0.0", source.dump()};
    pipeline.storage = {"com.rodaq.storage.mcap", "1.0.0", R"({"format_version":"1.0"})"};
    pipeline.streams = {{0, "s0", {}, ReadinessPolicy::EntryReady}};
    task.pipelines.push_back(std::move(pipeline));
    auto created = core->tasks().create_task(task, {"create"});
    ASSERT_TRUE(created.ok());
    const auto id = created.value();
    auto start = core->tasks().start(id, {"start"}, {true, 1});
    ASSERT_TRUE(start.ok());
    ASSERT_TRUE(completed(id, start.value()));
    auto publisher =
        node->create_generic_publisher("/rodaq_test_0", type, rclcpp::QoS(10).reliable());
    ASSERT_TRUE(connected(publisher));
    const std::vector<std::uint8_t> input{0, 1, 0, 0, 0,   0,   0,   0,   0,   0, 0, 0,
                                          6, 0, 0, 0, 'p', 'r', 'o', 'b', 'e', 0, 0, 0,
                                          6, 0, 0, 0, 'h', 'e', 'l', 'l', 'o', 0};
    for (unsigned i = 0; i < 20; ++i) {
        rclcpp::SerializedMessage message(input.size());
        auto& raw = message.get_rcl_serialized_message();
        std::copy(input.begin(), input.end(), raw.buffer);
        raw.buffer_length = input.size();
        publisher->publish(message);
        std::this_thread::sleep_for(10ms);
    }
    auto stop = core->tasks().stop(id, {"stop"}, {true, 2});
    ASSERT_TRUE(stop.ok());
    ASSERT_TRUE(completed(id, stop.value()));
    ASSERT_TRUE(core->observe().ok());
    auto page = core->data().query_data({});
    ASSERT_TRUE(page.ok());
    ASSERT_EQ(page.value().items.size(), 1U);
    auto data = core->data().get_data(page.value().items[0].data_id);
    ASSERT_TRUE(data.ok());
    ASSERT_EQ(data.value().files.size(), 1U);
    ASSERT_EQ(data.value().coverage.size(), 1U);
    EXPECT_GT(data.value().coverage[0].consumed, 0ULL);
    EXPECT_EQ(data.value().coverage[0].accepted, data.value().coverage[0].consumed);

    auto bytes = read_file(data.value().summary.data_id, data.value().files[0].file_id);
    ASSERT_TRUE(bytes.ok());
    const auto path = root / "custom-read.mcap";
    {
        std::ofstream output(path, std::ios::binary);
        output.write(
            reinterpret_cast<const char*>(bytes.value().data()),
            static_cast<std::streamsize>(bytes.value().size()));
        ASSERT_TRUE(output.good());
    }
    mcap::McapReader reader;
    ASSERT_TRUE(reader.open(path.string()).ok());
    ASSERT_TRUE(reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan).ok());
    std::uint64_t count = 0;
    for (const auto& message : reader.readMessages()) {
        EXPECT_EQ(message.schema->name, type);
        EXPECT_EQ(message.schema->encoding, "ros2msg");
        const std::string schema(
            reinterpret_cast<const char*>(message.schema->data.data()),
            message.schema->data.size());
        EXPECT_NE(schema.find("MSG: std_msgs/Header\n"), std::string::npos);
        EXPECT_NE(schema.find("MSG: builtin_interfaces/Time\n"), std::string::npos);
        const auto expected = received_cdr(input);
        ASSERT_EQ(message.message.dataSize, expected.size());
        EXPECT_EQ(std::memcmp(message.message.data, expected.data(), expected.size()), 0);
        ++count;
    }
    EXPECT_EQ(count, data.value().coverage[0].consumed);
}

TEST_F(Ros2Runtime, DefaultResourceProfileRecordsAndRotates) {
    library.reset();
    ASSERT_TRUE(manager->shutdown(soon()).ok());
    manager.reset();
    fs::copy(RODAQ_MCAP_PACKAGE, root / "packages/mcap", fs::copy_options::recursive);
    fs::create_directory(root / "state");
    fs::create_directory(root / "volume");
    DaqOpenOptions options;
    options.state_root = root / "state";
    options.volume_root = root / "volume";
    options.mode = DaqOpenMode::Initialize;
    options.plugin_search_paths = {root / "packages"};
    options.qualified_runtime_profile_id = "default-profile-test";
    options.profiles.emplace_back();
    options.profiles.front().name = "default";
    options.allowed_backends = {
        {"com.rodaq.acquisition.ros2", "1.0.0", BackendRole::Acquisition, "",
         SupportStatus::Required, QualificationStatus::Qualified},
        {"com.rodaq.storage.mcap", "1.0.0", BackendRole::Storage, "mcap", SupportStatus::Required,
         QualificationStatus::Qualified}};
    auto opened = DaqRuntime::open(std::move(options));
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    struct RuntimeGuard {
        std::unique_ptr<DaqRuntime> runtime;
        ~RuntimeGuard() {
            if (runtime) {
                EXPECT_TRUE(runtime->shutdown(std::chrono::steady_clock::now() + 10s).ok());
            }
        }
    } guard{std::move(opened.value())};
    auto& runtime = *guard.runtime;

    TaskConfig task;
    task.name = "Default profile rotation";
    PipelineConfig pipeline;
    pipeline.segment_policy.targets = rodaq::LimitTargets::duration(200ms).value();
    pipeline.resource_profile = "default";
    pipeline.output_root = "local";
    pipeline.acquisition = {"com.rodaq.acquisition.ros2", "1.0.0", config().dump()};
    pipeline.storage = {"com.rodaq.storage.mcap", "1.0.0", R"({"format_version":"1.0"})"};
    pipeline.streams = {{0, "s0", {}, ReadinessPolicy::EntryReady}};
    task.pipelines.push_back(std::move(pipeline));
    auto created = runtime.tasks().create_task(task, {"create"});
    ASSERT_TRUE(created.ok()) << created.status().message();
    const auto id = created.value();
    const auto wait = [&](OperationId operation) {
        const auto end = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < end) {
            auto result = runtime.tasks().get_operation(id, operation);
            if (!result.ok()) {
                return false;
            }
            if (result.value().state == OperationState::Succeeded) {
                return true;
            }
            if (result.value().state == OperationState::Failed) {
                ADD_FAILURE() << static_cast<int>(result.value().status_code) << " "
                              << result.value().diagnostic;
                return false;
            }
            std::this_thread::sleep_for(2ms);
        }
        return false;
    };
    auto start = runtime.tasks().start(id, {"start"}, {true, 1});
    ASSERT_TRUE(start.ok());
    ASSERT_TRUE(wait(start.value()));
    auto publisher = node->create_generic_publisher(
        "/rodaq_test_0", "std_msgs/msg/String", rclcpp::QoS(100).reliable());
    ASSERT_TRUE(connected(publisher));
    DataQuery query;
    ASSERT_TRUE(query.set_task_id(id).ok());
    const auto end = std::chrono::steady_clock::now() + 4s;
    while (runtime.data().query_data(query).value().items.size() < 2 &&
           std::chrono::steady_clock::now() < end) {
        publish(publisher);
        ASSERT_TRUE(runtime.observe().ok());
        std::this_thread::sleep_for(10ms);
    }
    ASSERT_GE(runtime.data().query_data(query).value().items.size(), 2U);
    auto stop = runtime.tasks().stop(id, {"stop"}, {true, 2});
    ASSERT_TRUE(stop.ok());
    ASSERT_TRUE(wait(stop.value()));
    auto page = runtime.data().query_data(query);
    ASSERT_TRUE(page.ok());
    ASSERT_GE(page.value().items.size(), 2U);
    for (const auto& item : page.value().items) {
        auto info = runtime.data().get_data(item.data_id);
        ASSERT_TRUE(info.ok());
        ASSERT_EQ(info.value().coverage.size(), 1U);
        EXPECT_EQ(item.data_impact, DataImpact::None);
        const auto& coverage = info.value().coverage.front();
        EXPECT_GT(coverage.consumed, 0U);
        EXPECT_EQ(coverage.accepted, coverage.consumed);
        EXPECT_EQ(coverage.unknown, 0U);
        EXPECT_EQ(coverage.known_unconsumed, 0U);
        ASSERT_EQ(info.value().files.size(), 1U);
        const auto file = root / "volume/.rodaq/data" / std::to_string(item.segment_id) /
                          info.value().files.front().display_name;
        mcap::McapReader reader;
        ASSERT_TRUE(reader.open(file.string()).ok());
        ASSERT_TRUE(reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan).ok());
        std::uint64_t count = 0;
        for (const auto& message : reader.readMessages()) {
            EXPECT_EQ(message.schema->name, "std_msgs/msg/String");
            ++count;
        }
        EXPECT_EQ(count, coverage.consumed);
    }
}

TEST_F(Ros2Runtime, FormalTaskRecordsRos2ThroughSingleFileMcapCommitAndDataRead) {
    open_core();
    ASSERT_TRUE(core);
    rodaq::TaskConfig task;
    task.name = "ROS2 MCAP actual Core integration";
    rodaq::PipelineConfig pipeline;
    pipeline.segment_policy.targets = rodaq::LimitTargets::duration(60s).value();
    pipeline.resource_profile = "basic";
    pipeline.output_root = "local";
    pipeline.acquisition = {"com.rodaq.acquisition.ros2", "1.0.0", config().dump()};
    pipeline.storage = {"com.rodaq.storage.mcap", "1.0.0", R"({"format_version":"1.0"})"};
    pipeline.streams = {{0, "s0", {}, rodaq::ReadinessPolicy::EntryReady}};
    task.pipelines.push_back(std::move(pipeline));
    auto created = core->tasks().create_task(task, {"create"});
    ASSERT_TRUE(created.ok()) << created.status().message();
    const auto id = created.value();
    auto start = core->tasks().start(id, {"start"}, {true, 1});
    ASSERT_TRUE(start.ok()) << start.status().message();
    ASSERT_TRUE(completed(id, start.value()));

    std::vector<rclcpp::TopicEndpointInfo> subscriptions;
    const auto discovered_by = std::chrono::steady_clock::now() + 2s;
    do {
        subscriptions = node->get_subscriptions_info_by_topic("/rodaq_test_0");
        if (subscriptions.size() != 1) {
            std::this_thread::sleep_for(1ms);
        }
    } while (subscriptions.size() != 1 && std::chrono::steady_clock::now() < discovered_by);
    ASSERT_EQ(subscriptions.size(), 1U);
    const auto initial_request = subscriptions.front().qos_profile().get_rmw_qos_profile();

    auto publisher = node->create_generic_publisher(
        "/rodaq_test_0", "std_msgs/msg/String", rclcpp::QoS(100).reliable());
    ASSERT_TRUE(connected(publisher));
#if RCLCPP_VERSION_MAJOR >= 28
    // An independent reader observes the actual RMW source timestamp of each DDS sample.
    const bool check_source =
        std::string_view(rmw_get_implementation_identifier()) == "rmw_fastrtps_cpp";
    std::set<std::uint64_t> source_timestamps;
    rclcpp::ExecutorOptions witness_options;
    witness_options.context = node->get_node_base_interface()->get_context();
    rclcpp::executors::SingleThreadedExecutor witness_executor(witness_options);
    rclcpp::GenericSubscription::SharedPtr witness;
    if (check_source) {
        witness = node->create_generic_subscription(
            "/rodaq_test_0", "std_msgs/msg/String", rclcpp::QoS(100).reliable(),
            [&](std::shared_ptr<rclcpp::SerializedMessage>, const rclcpp::MessageInfo& info) {
                const auto stamp = info.get_rmw_message_info().source_timestamp;
                EXPECT_GT(stamp, 0);
                if (stamp > 0) {
                    source_timestamps.insert(static_cast<std::uint64_t>(stamp));
                }
            });
        witness_executor.add_node(node);
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (publisher->get_subscription_count() < 2 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(10ms);
        }
        ASSERT_GE(publisher->get_subscription_count(), 2U);
    }
#endif
    const auto first_publish = wall_nanoseconds();
    for (unsigned i = 0; i < 30; ++i) {
        publish(publisher);
        std::this_thread::sleep_for(10ms);
#if RCLCPP_VERSION_MAJOR >= 28
        if (check_source) {
            witness_executor.spin_some();
        }
#endif
    }
#if RCLCPP_VERSION_MAJOR >= 28
    if (check_source) {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (source_timestamps.size() < 30 && std::chrono::steady_clock::now() < deadline) {
            witness_executor.spin_some();
            std::this_thread::sleep_for(2ms);
        }
        ASSERT_EQ(source_timestamps.size(), 30U);
        witness_executor.remove_node(node);
        witness.reset();
    }
#endif

    auto stop = core->tasks().stop(id, {"stop"}, {true, 2});
    ASSERT_TRUE(stop.ok());
    ASSERT_TRUE(completed(id, stop.value()));
    ASSERT_TRUE(core->observe().ok());
    const auto last_publish = wall_nanoseconds();

    auto page = core->data().query_data({});
    ASSERT_TRUE(page.ok());
    ASSERT_EQ(page.value().items.size(), 1U);
    auto data = core->data().get_data(page.value().items[0].data_id);
    ASSERT_TRUE(data.ok());
    ASSERT_EQ(data.value().files.size(), 1U);
    EXPECT_NE(data.value().files[0].display_name.find(".mcap"), std::string::npos);
    ASSERT_EQ(data.value().coverage.size(), 1U);
    const auto& coverage = data.value().coverage[0];
    EXPECT_GT(coverage.accepted, 0ULL);
    EXPECT_EQ(coverage.accepted, coverage.consumed);
    EXPECT_EQ(coverage.known_unconsumed, 0ULL);
    EXPECT_EQ(coverage.unknown, 0ULL);

    const auto manifest_path =
        root / "volume/.rodaq/data" / std::to_string(data.value().summary.segment_id);
    const auto manifest_bytes = persistence::read_file(manifest_path, "manifest.json", 65536);
    ASSERT_TRUE(manifest_bytes.ok());
    const auto manifest = rodaq::data::decode_manifest(manifest_bytes.value(), {});
    ASSERT_TRUE(manifest.ok());
    ASSERT_FALSE(manifest.value().descriptors.empty());
    for (const auto& descriptor : manifest.value().descriptors) {
        ASSERT_EQ(descriptor.metadata_format, "ros2/1.0");
        const auto meta = nlohmann::json::parse(descriptor.metadata_json);
        ASSERT_TRUE(meta.contains("subscription"));
        EXPECT_EQ(
            meta["subscription"]["rmw_implementation"].get<std::string>(),
            rmw_get_implementation_identifier());
        EXPECT_EQ(
            meta["subscription"]["installed_requested_qos"]["reliability"].get<std::uint32_t>(),
            initial_request.reliability);
    }

    auto bytes_res = read_file(data.value().summary.data_id, data.value().files[0].file_id);
    ASSERT_TRUE(bytes_res.ok());
    const auto exported = root / "read-back.mcap";
    {
        std::ofstream stream(exported, std::ios::binary);
        stream.write(
            reinterpret_cast<const char*>(bytes_res.value().data()),
            static_cast<std::streamsize>(bytes_res.value().size()));
        ASSERT_TRUE(stream.good());
    }
    mcap::McapReader reader;
    ASSERT_TRUE(reader.open(exported.string()).ok());
    ASSERT_TRUE(reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan).ok());
    std::uint64_t messages = 0;
    std::uint32_t expected_seq = 1;
    bool saw_source_time = false;
    for (const auto& message : reader.readMessages()) {
        EXPECT_EQ(message.channel->topic, "/rodaq_test_0");
        EXPECT_EQ(message.channel->messageEncoding, "cdr");
        EXPECT_EQ(message.schema->name, "std_msgs/msg/String");
        const auto expected = received_cdr(bytes());
        ASSERT_EQ(message.message.dataSize, expected.size());
        EXPECT_EQ(std::memcmp(message.message.data, expected.data(), expected.size()), 0);
        EXPECT_EQ(message.message.sequence, expected_seq++);
        expect_mcap_timestamps(message.message, first_publish, last_publish, saw_source_time);
#if RCLCPP_VERSION_MAJOR >= 28
        if (check_source) {
            EXPECT_EQ(source_timestamps.erase(message.message.publishTime), 1U);
        }
#endif
        ++messages;
    }
    EXPECT_EQ(messages, coverage.consumed);
    expect_source_timestamp_if_qualified(saw_source_time);
}

TEST_F(Ros2Runtime, FiniteNativeInputSurvivesRotatePauseRestartLeaseAndDelete) {
    // Four native executor threads plus graph/control callbacks fit this normal-input profile.
    open_core(false, {}, 8);
    ASSERT_TRUE(core);
    auto source = config(2);
    source["streams"][1]["type"] = "std_msgs/msg/Int32";
    for (auto& stream : source["streams"]) {
        stream["qos"] = {
            {"mode", "explicit"},
            {"reliability", "reliable"},
            {"durability", "volatile"},
            {"depth", "1000"}};
    }
    TaskConfig task;
    task.name = "Finite independent native input";
    PipelineConfig pipeline;
    pipeline.resource_profile = "basic";
    pipeline.output_root = "local";
    pipeline.segment_policy.targets = LimitTargets::physical_bytes(1024).value();
    pipeline.acquisition = {"com.rodaq.acquisition.ros2", "1.0.0", source.dump()};
    pipeline.storage = {"com.rodaq.storage.mcap", "1.0.0", R"({"format_version":"1.0"})"};
    pipeline.streams = {
        {0, "s0", {}, ReadinessPolicy::EntryReady}, {0, "s1", {}, ReadinessPolicy::EntryReady}};
    task.pipelines.push_back(std::move(pipeline));
    auto created = core->tasks().create_task(task, {"finite-create"});
    ASSERT_TRUE(created.ok());
    const auto id = created.value();
    auto start = core->tasks().start(id, {"finite-start"}, {});
    ASSERT_TRUE(start.ok());
    ASSERT_TRUE(completed(id, start.value()));
    std::array<rclcpp::GenericPublisher::SharedPtr, 2> publishers{
        node->create_generic_publisher(
            "/rodaq_test_0", "std_msgs/msg/String", rclcpp::QoS(1000).reliable()),
        node->create_generic_publisher(
            "/rodaq_test_1", "std_msgs/msg/Int32", rclcpp::QoS(1000).reliable())};
    for (const auto& publisher : publishers) {
        ASSERT_TRUE(connected(publisher));
    }
    const auto ready = [&] {
        const auto end = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < end) {
            EXPECT_TRUE(core->observe().ok());
            const auto snapshot = core->tasks().get_runtime_snapshot(id);
            if (snapshot.ok() && snapshot.value().pipelines.size() == 1) {
                const auto& streams = snapshot.value().pipelines[0].streams;
                if (streams.size() == 2 &&
                    std::all_of(streams.begin(), streams.end(), [](const auto& stream) {
                        return stream.facts && stream.facts->source_ready;
                    })) {
                    return true;
                }
            }
            std::this_thread::sleep_for(2ms);
        }
        return false;
    };
    ASSERT_TRUE(ready());
    std::map<std::pair<std::string, std::vector<std::uint8_t>>, unsigned> expected;
    nlohmann::json inputs = nlohmann::json::array();
    const auto send_phase = [&](unsigned phase) {
        for (unsigned i = 0; i < 96; ++i) {
            for (unsigned stream = 0; stream < 2; ++stream) {
                const auto value = phase * 1000 + i;
                auto payload =
                    stream == 0 ? bytes() : std::vector<std::uint8_t>{0, 1, 0, 0, 0, 0, 0, 0};
                for (unsigned j = 0; j < 4; ++j) {
                    payload[4 + j] = (value >> (8 * j)) & 255U;
                }
                if (stream == 0) {
                    // Keep a valid String CDR while making every source sample unique.
                    payload = {0, 1, 0, 0, 6, 0, 0, 0, '0', '0', '0', '0', '0', 0};
                    const auto text = std::to_string(10000 + value);
                    std::copy(text.begin(), text.end(), payload.begin() + 8);
                }
                const auto topic = "/rodaq_test_" + std::to_string(stream);
                ++expected[{topic, received_cdr(payload)}];
                inputs.push_back({{"topic", topic}, {"cdr", payload}});
                rclcpp::SerializedMessage message(payload.size());
                auto& raw = message.get_rcl_serialized_message();
                std::copy(payload.begin(), payload.end(), raw.buffer);
                raw.buffer_length = payload.size();
                publishers[stream]->publish(message);
            }
            std::this_thread::sleep_for(1ms);
            if (i == 47) {
                const auto published_before = core->data().query_data({}).value().items.size();
                const auto end = std::chrono::steady_clock::now() + 5s;
                bool rotated = false;
                while (std::chrono::steady_clock::now() < end) {
                    EXPECT_TRUE(core->observe().ok());
                    const auto snapshot = core->tasks().get_runtime_snapshot(id);
                    if (core->data().query_data({}).value().items.size() > published_before &&
                        snapshot.ok() && snapshot.value().pipelines[0].facts &&
                        snapshot.value().pipelines[0].facts->admission_open) {
                        rotated = true;
                        break;
                    }
                    std::this_thread::sleep_for(2ms);
                }
                EXPECT_TRUE(rotated);
            }
        }
    };
    const auto drained = [&] {
        const auto end = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < end) {
            EXPECT_TRUE(core->observe().ok());
            auto snapshot = core->tasks().get_runtime_snapshot(id);
            if (snapshot.ok() && snapshot.value().pipelines.size() == 1) {
                const auto& facts = snapshot.value().pipelines[0].facts;
                // Synchronization only; final expected content comes from source inputs.
                if (facts && facts->accepted_records == 192 && facts->consumed_records == 192 &&
                    facts->pending_records == 0 && facts->queued_records == 0) {
                    return true;
                }
            }
            std::this_thread::sleep_for(2ms);
        }
        const auto snapshot = core->tasks().get_runtime_snapshot(id);
        if (snapshot.ok() && snapshot.value().pipelines[0].facts) {
            const auto& facts = *snapshot.value().pipelines[0].facts;
            ADD_FAILURE() << "accepted=" << facts.accepted_records
                          << " consumed=" << facts.consumed_records
                          << " pending=" << facts.pending_records
                          << " queued=" << facts.queued_records;
            for (const auto& stream : snapshot.value().pipelines[0].streams) {
                if (stream.facts) {
                    ADD_FAILURE() << stream.stream_key
                                  << " native overflow=" << stream.facts->native_overflow_records
                                  << " dropped=" << stream.facts->native_dropped_records;
                }
            }
        }
        return false;
    };
    send_phase(1);
    ASSERT_TRUE(drained());
    auto pause = core->tasks().pause(id, {"finite-pause"}, {});
    ASSERT_TRUE(pause.ok());
    ASSERT_TRUE(completed(id, pause.value()));
    auto resume = core->tasks().resume(id, {"finite-resume"}, {});
    ASSERT_TRUE(resume.ok());
    ASSERT_TRUE(completed(id, resume.value()));
    for (const auto& publisher : publishers) {
        ASSERT_TRUE(connected(publisher));
    }
    ASSERT_TRUE(ready());
    send_phase(2);
    ASSERT_TRUE(drained());
    auto stop = core->tasks().stop(id, {"finite-stop"}, {});
    ASSERT_TRUE(stop.ok());
    ASSERT_TRUE(completed(id, stop.value()));
    {
        std::ofstream output(root / "source-input.json");
        output << inputs.dump(2);
        ASSERT_TRUE(output.good());
    }
    ASSERT_TRUE(core->shutdown(std::chrono::steady_clock::now() + 10s).ok());
    core.reset();
    core_options->mode = daq::DeploymentOpenMode::Existing;
    auto recovered = daq::Composition::open(*core_options);
    ASSERT_TRUE(recovered.ok()) << recovered.status().message();
    core = std::move(recovered.value());
    auto page = core->data().query_data({});
    ASSERT_TRUE(page.ok());
    ASSERT_GE(page.value().items.size(), 3U);
    decltype(expected) actual;
    std::uint64_t accepted = 0;
    for (const auto& item : page.value().items) {
        const auto data = core->data().get_data(item.data_id);
        ASSERT_TRUE(data.ok());
        ASSERT_EQ(data.value().files.size(), 1U);
        for (const auto& coverage : data.value().coverage) {
            EXPECT_EQ(coverage.accepted, coverage.consumed);
            EXPECT_EQ(coverage.unknown, 0U);
            EXPECT_EQ(coverage.known_unconsumed, 0U);
            accepted += coverage.accepted;
        }
        const auto file = root / "volume/.rodaq/data" / std::to_string(item.segment_id) /
                          data.value().files.front().relative_path;
        EXPECT_EQ(fs::file_size(file), data.value().files.front().size);
        mcap::McapReader reader;
        ASSERT_TRUE(reader.open(file.string()).ok());
        ASSERT_TRUE(reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan).ok());
        for (const auto& message : reader.readMessages()) {
            EXPECT_EQ(
                message.schema->name, message.channel->topic == "/rodaq_test_0"
                                          ? "std_msgs/msg/String"
                                          : "std_msgs/msg/Int32");
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(message.message.data);
            ++actual[{message.channel->topic, {bytes, bytes + message.message.dataSize}}];
        }
        // Independent format/content evidence survives the subsequent physical deletion.
        fs::copy_file(file, root / ("recorded-" + std::to_string(item.segment_id) + ".mcap"));
    }
    EXPECT_EQ(actual, expected);
    EXPECT_EQ(accepted, 384U);
    const auto target = page.value().items.front().data_id;
    const auto info = core->data().get_data(target).value();
    auto parent = core->data().acquire_tree_read(target);
    ASSERT_TRUE(parent.ok());
    auto child = parent.value().open_file(info.files.front().file_id);
    ASSERT_TRUE(child.ok());
    parent = Status(StatusCode::Unavailable, "drop parent; actual child remains");
    auto denied = core->tasks().delete_data(id, target, {"finite-busy"}, {});
    ASSERT_TRUE(denied.ok());
    const auto end = std::chrono::steady_clock::now() + 5s;
    while (core->tasks().get_operation(id, denied.value()).value().state !=
               OperationState::Failed &&
           std::chrono::steady_clock::now() < end) {
        std::this_thread::sleep_for(2ms);
    }
    EXPECT_EQ(
        core->tasks().get_operation(id, denied.value()).value().status_code, StatusCode::Conflict);
    std::array<std::byte, 8> magic{};
    ASSERT_TRUE(child.value().read_at(0, {magic.data(), magic.size()}).ok());
    EXPECT_EQ(std::to_integer<unsigned char>(magic[0]), 0x89U);
    child = Status(StatusCode::Unavailable, "release actual child");
    for (const auto& item : page.value().items) {
        auto removed = core->tasks().delete_data(
            id, item.data_id, {"finite-delete-" + std::to_string(item.data_id.value)}, {});
        ASSERT_TRUE(removed.ok());
        ASSERT_TRUE(completed(id, removed.value()));
        EXPECT_FALSE(fs::exists(root / "volume/.rodaq/data" / std::to_string(item.segment_id)));
        EXPECT_FALSE(core->data().get_data(item.data_id).ok());
    }
    EXPECT_TRUE(core->data().query_data({}).value().items.empty());
    ASSERT_TRUE(core->observe().ok());
}

class Ros2SegmentRuntime : public Ros2Runtime, public testing::WithParamInterface<bool> {};

TEST_P(Ros2SegmentRuntime, LateStreamPauseResumeAndRotationPreserveAcceptedRecordsInSingleMcap) {
    open_core();
    ASSERT_TRUE(core);
    TaskConfig task;
    task.name = GetParam() ? "duration rotation" : "physical rotation";
    PipelineConfig pipeline;
    if (GetParam()) {
        pipeline.segment_policy.targets = rodaq::LimitTargets::duration(80ms).value();
    } else {
        pipeline.segment_policy.targets = rodaq::LimitTargets::physical_bytes(1024).value();
    }
    pipeline.resource_profile = "basic";
    pipeline.output_root = "local";
    pipeline.acquisition = {"com.rodaq.acquisition.ros2", "1.0.0", config(2).dump()};
    pipeline.storage = {"com.rodaq.storage.mcap", "1.0.0", R"({"format_version":"1.0"})"};
    pipeline.streams = {
        {0, "s0", {}, ReadinessPolicy::EntryReady}, {0, "s1", {}, ReadinessPolicy::EntryReady}};
    task.pipelines.push_back(std::move(pipeline));
    auto created = core->tasks().create_task(task, {"create"});
    ASSERT_TRUE(created.ok()) << created.status().message();
    const auto id = created.value();
    auto started = core->tasks().start(id, {"start"}, {true, 1});
    ASSERT_TRUE(started.ok());
    ASSERT_TRUE(completed(id, started.value()));

    std::array<rclcpp::GenericPublisher::SharedPtr, 2> publishers;
    publishers[0] = node->create_generic_publisher(
        "/rodaq_test_0", "std_msgs/msg/String", rclcpp::QoS(100).reliable());
    ASSERT_TRUE(connected(publishers[0]));
    struct SentPayload {
        std::string topic;
        std::vector<std::uint8_t> bytes;
    };
    std::map<std::string, SentPayload> sent;
    const auto send = [&](unsigned stream, std::string text, bool recordable) {
        std::vector<std::uint8_t> payload{0, 1, 0, 0};
        const auto length = static_cast<std::uint32_t>(text.size() + 1);
        for (unsigned shift = 0; shift < 32; shift += 8) {
            payload.push_back(static_cast<std::uint8_t>(length >> shift));
        }
        payload.insert(payload.end(), text.begin(), text.end());
        payload.push_back(0);
        rclcpp::SerializedMessage message(payload.size());
        auto& raw = message.get_rcl_serialized_message();
        std::copy(payload.begin(), payload.end(), raw.buffer);
        raw.buffer_length = payload.size();
        publishers[stream]->publish(message);
        if (recordable) {
            sent.emplace(
                std::move(text),
                SentPayload{"/rodaq_test_" + std::to_string(stream), std::move(payload)});
        }
    };
    const auto pump = [&](unsigned phase, unsigned count, bool late_stream) {
        for (unsigned i = 0; i < count; ++i) {
            if (late_stream && i == 8) {
                publishers[1] = node->create_generic_publisher(
                    "/rodaq_test_1", "std_msgs/msg/String", rclcpp::QoS(100).reliable());
                EXPECT_TRUE(connected(publishers[1]));
            }
            for (unsigned stream = 0; stream < publishers.size(); ++stream) {
                if (publishers[stream]) {
                    send(
                        stream,
                        std::to_string(phase) + "/" + std::to_string(stream) + "/" +
                            std::to_string(i),
                        true);
                }
            }
            EXPECT_TRUE(core->observe().ok());
            std::this_thread::sleep_for(10ms);
        }
    };
    const auto first_publish = wall_nanoseconds();
    pump(1, 28, true);
    auto paused = core->tasks().pause(id, {"pause"}, {true, 2});
    ASSERT_TRUE(paused.ok());
    ASSERT_TRUE(completed(id, paused.value()));
    ASSERT_TRUE(core->observe().ok());
    auto before = core->data().query_data({});
    ASSERT_TRUE(before.ok());
    ASSERT_GE(before.value().items.size(), 2U);
    for (unsigned i = 0; i < 5; ++i) {
        send(0, "paused/0/" + std::to_string(i), false);
        send(1, "paused/1/" + std::to_string(i), false);
    }
    auto resumed = core->tasks().resume(id, {"resume"}, {true, 3});
    ASSERT_TRUE(resumed.ok());
    ASSERT_TRUE(completed(id, resumed.value()));
    ASSERT_TRUE(connected(publishers[0]));
    ASSERT_TRUE(connected(publishers[1]));
    pump(2, 16, false);
    auto stopped = core->tasks().stop(id, {"stop"}, {true, 4});
    ASSERT_TRUE(stopped.ok());
    ASSERT_TRUE(completed(id, stopped.value()));
    ASSERT_TRUE(core->observe().ok());
    EXPECT_EQ(core->tasks().get_task(id).value().control_generation, 5ULL);
    const auto last_publish = wall_nanoseconds();

    auto page = core->data().query_data({});
    ASSERT_TRUE(page.ok());
    ASSERT_GT(page.value().items.size(), before.value().items.size());
    std::set<std::string> received;
    bool resumed_data = false;
    bool saw_source_time = false;
    for (const auto& item : page.value().items) {
        auto data = core->data().get_data(item.data_id);
        ASSERT_TRUE(data.ok());
        ASSERT_EQ(data.value().files.size(), 1U);
        std::uint64_t accepted = 0;
        for (const auto& coverage : data.value().coverage) {
            EXPECT_EQ(coverage.accepted, coverage.consumed);
            EXPECT_EQ(coverage.known_unconsumed, 0ULL);
            EXPECT_EQ(coverage.unknown, 0ULL);
            accepted += coverage.accepted;
        }
        auto bytes_res = read_file(item.data_id, data.value().files[0].file_id);
        ASSERT_TRUE(bytes_res.ok());
        const auto path = root / "segment-read.mcap";
        {
            std::ofstream output(path, std::ios::binary);
            output.write(
                reinterpret_cast<const char*>(bytes_res.value().data()),
                static_cast<std::streamsize>(bytes_res.value().size()));
            ASSERT_TRUE(output.good());
        }
        mcap::McapReader reader;
        ASSERT_TRUE(reader.open(path.string()).ok());
        ASSERT_TRUE(reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan).ok());
        std::uint64_t decoded_count = 0;
        std::map<mcap::ChannelId, std::uint32_t> channel_seq;
        for (const auto& message : reader.readMessages()) {
            ASSERT_GE(message.message.dataSize, 9U);
            const auto* payload = reinterpret_cast<const std::uint8_t*>(message.message.data);
            const auto length = static_cast<std::uint32_t>(payload[4]) |
                                (static_cast<std::uint32_t>(payload[5]) << 8) |
                                (static_cast<std::uint32_t>(payload[6]) << 16) |
                                (static_cast<std::uint32_t>(payload[7]) << 24);
            ASSERT_GT(length, 0U);
            ASSERT_LE(length, message.message.dataSize - 8);
            const std::string text(reinterpret_cast<const char*>(payload + 8), length - 1);
            const auto expected = sent.find(text);
            ASSERT_NE(expected, sent.end()) << text;
            EXPECT_EQ(message.channel->topic, expected->second.topic);
            EXPECT_TRUE(received.insert(text).second) << text;
            resumed_data = resumed_data || text.rfind("2/", 0) == 0;
            EXPECT_EQ(message.message.sequence, ++channel_seq[message.message.channelId]);
            expect_mcap_timestamps(message.message, first_publish, last_publish, saw_source_time);
            ++decoded_count;
        }
        EXPECT_EQ(decoded_count, accepted);
    }
    EXPECT_TRUE(resumed_data);
    EXPECT_FALSE(received.empty());
    expect_source_timestamp_if_qualified(saw_source_time);
}

INSTANTIATE_TEST_SUITE_P(DurationAndPhysical, Ros2SegmentRuntime, testing::Bool());

}  // namespace rodaq::test::ros2_backend
#endif
