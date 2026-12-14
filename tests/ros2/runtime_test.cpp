#include "runtime_fixture.hpp"

namespace rodaq::test::ros2_backend {

TEST_F(Ros2Runtime, ActualContextReleaseBreaksNativeSubcontextOwnershipAfterShutdown) {
    auto owned = std::make_shared<ros2_acquisition::Context>();
    rclcpp::InitOptions options;
    options.set_domain_id(domain_id);
    options.auto_initialize_logging(false);
    owned->init(0, nullptr, options);
    auto participant = std::make_shared<rclcpp::Node>(
        "rodaq_context_owner", rclcpp::NodeOptions().context(owned).enable_rosout(false));
    EXPECT_EQ(owned->release_after_join().status().code(), StatusCode::InvalidState);
    EXPECT_TRUE(owned->is_valid());
    participant.reset();
    EXPECT_TRUE(owned->shutdown("owner regression"));
    EXPECT_TRUE(owned->release_after_join().ok());
    std::weak_ptr<rclcpp::Context> weak = owned;
    owned.reset();
    EXPECT_TRUE(weak.expired());
    EXPECT_TRUE(context->is_valid());
}

TEST_F(Ros2Runtime, ConcurrentResidentTypeLoadsShareActualOwnerAndFailuresDoNotPoisonFutureLoads) {
    std::array<std::future<Result<std::shared_ptr<rcpputils::SharedLibrary>>>, 8> loads;
    for (auto& loading : loads) {
        loading = std::async(std::launch::async, [] {
            return ros2_acquisition::resident_typesupport("std_msgs/msg/String", soon());
        });
    }
    std::shared_ptr<rcpputils::SharedLibrary> first;
    for (auto& loading : loads) {
        auto loaded = loading.get();
        ASSERT_TRUE(loaded.ok()) << loaded.status().message();
        if (!first) {
            first = loaded.value();
        }
        EXPECT_EQ(loaded.value(), first);
    }
    EXPECT_EQ(
        ros2_acquisition::resident_typesupport("rodaq_missing_package/msg/Absent", soon())
            .status()
            .code(),
        StatusCode::Unavailable);
    auto again = ros2_acquisition::resident_typesupport("std_msgs/msg/String", soon());
    ASSERT_TRUE(again.ok());
    EXPECT_EQ(again.value(), first);
}

TEST_F(Ros2Runtime, RepeatedActualPluginLifecyclesReleasePrivateContextsAndReuseTypeSupport) {
    for (unsigned cycle = 0; cycle < 4; ++cycle) {
        create(config());
        ASSERT_TRUE(handle);
        ASSERT_TRUE(prepare().ok());
        ASSERT_TRUE(handle->start(soon()).ok());
        ASSERT_TRUE(handle->quiesce(soon()).ok());
        handle.reset();
        ASSERT_TRUE(instance->close(soon()).ok());
        instance.reset();
    }
    EXPECT_TRUE(context->is_valid());
    std::lock_guard<std::mutex> lock(receiver->mutex);
    EXPECT_EQ(receiver->events[RODAQ_ACQUISITION_EVENT_STREAM_READY], 0U);
    EXPECT_EQ(receiver->events[RODAQ_ACQUISITION_EVENT_TERMINAL_FAILURE], 0U);
}

TEST_F(Ros2Runtime, PrepareBindsActualInstalledQosAndRuntimeIncompatibleChangeFailsClosed) {
    // IC-D01 + B1 bind-once: Prepare binds actual installed QoS once; an
    // incompatible runtime QoS change (reliable -> best_effort publisher) must
    // NOT perform a runtime Descriptor Cut and instead fails closed with a
    // TERMINAL_FAILURE event.
    auto reliable = node->create_generic_publisher(
        "/rodaq_test_0", "std_msgs/msg/String", rclcpp::QoS(10).reliable());
    create(config(1, false));
    ASSERT_TRUE(handle);
    ASSERT_TRUE(prepare().ok());
    {
        std::lock_guard<std::mutex> lock(receiver->mutex);
        ASSERT_EQ(receiver->subscriptions.size(), 1U);
        EXPECT_EQ(
            receiver->subscriptions[0].requested.reliability, RODAQ_ROS2_QOS_RELIABILITY_RELIABLE);
    }
    ASSERT_TRUE(handle->start(soon()).ok());
    ASSERT_TRUE(connected(reliable));
    ASSERT_TRUE(publish_until(reliable, [&] { return !receiver->payloads.empty(); }));

    // Introduce incompatible best-effort publisher at runtime -> bind-once fails closed.
    auto best_effort = node->create_generic_publisher(
        "/rodaq_test_0", "std_msgs/msg/String", rclcpp::QoS(10).best_effort());
    const bool terminal = receiver->wait(
        [&] { return receiver->events[RODAQ_ACQUISITION_EVENT_TERMINAL_FAILURE] > 0; }, 3s);
    EXPECT_TRUE(terminal);
    ASSERT_TRUE(handle->quiesce(soon()).ok());
    std::lock_guard<std::mutex> lock(receiver->mutex);
    // Must remain bind-once (no second descriptor proposed at runtime!).
    EXPECT_EQ(receiver->subscriptions.size(), 1U);
}

TEST_F(Ros2Runtime, IdleExplicitTypeIsLocallyReadyAndPrivateShutdownPreservesOtherContext) {
    create(config());
    ASSERT_TRUE(handle);
    auto prepared = prepare();
    ASSERT_TRUE(prepared.ok()) << prepared.status().message();
    ASSERT_TRUE(handle->start(soon()).ok());
    ASSERT_TRUE(handle->quiesce(soon()).ok());
    EXPECT_TRUE(context->is_valid());
    std::lock_guard<std::mutex> lock(receiver->mutex);
    EXPECT_EQ(receiver->events[RODAQ_ACQUISITION_EVENT_STREAM_READY], 0U);
    EXPECT_TRUE(receiver->payloads.empty());
    ASSERT_EQ(receiver->schemas.size(), 1U);
    EXPECT_NE(receiver->schemas[0].find("string data\n"), std::string::npos);
}

TEST_F(Ros2Runtime, ExplicitTypeReceivesPublisherArrivingAfterStart) {
    create(config());
    ASSERT_TRUE(handle);
    ASSERT_TRUE(prepare().ok());
    ASSERT_TRUE(handle->start(soon()).ok());
    {
        std::lock_guard<std::mutex> lock(receiver->mutex);
        EXPECT_EQ(receiver->events[RODAQ_ACQUISITION_EVENT_STREAM_READY], 0U);
    }
    auto publisher = node->create_generic_publisher(
        "/rodaq_test_0", "std_msgs/msg/String", rclcpp::QoS(10).reliable());
    ASSERT_TRUE(connected(publisher));
    ASSERT_TRUE(publish_until(publisher, [&] { return !receiver->payloads.empty(); }));
    ASSERT_TRUE(
        receiver->wait([&] { return receiver->events[RODAQ_ACQUISITION_EVENT_STREAM_READY] > 0; }));
    publisher.reset();
    ASSERT_TRUE(receiver->wait(
        [&] { return receiver->events[RODAQ_ACQUISITION_EVENT_STREAM_UNAVAILABLE] > 0; }));
    ASSERT_TRUE(handle->quiesce(soon()).ok());
    std::lock_guard<std::mutex> lock(receiver->mutex);
    EXPECT_EQ(receiver->subscriptions.size(), 1U);
    EXPECT_EQ(receiver->events[RODAQ_ACQUISITION_EVENT_TERMINAL_FAILURE], 0U);
}

TEST_F(Ros2Runtime, MissingDiscoveredTypeFailsWithoutClaimingReady) {
    create(config(1, false));
    ASSERT_TRUE(handle);
    EXPECT_EQ(
        prepare(1, 1, plugin::Deadline::after(50ms).value()).status().code(),
        StatusCode::Unavailable);
    std::lock_guard<std::mutex> lock(receiver->mutex);
    EXPECT_EQ(receiver->events[RODAQ_ACQUISITION_EVENT_STREAM_READY], 0U);
}

TEST_F(Ros2Runtime, DuplicateBindingIdentityIsRejectedBeforeAnyRosResourceReadiness) {
    create(config(2));
    ASSERT_TRUE(handle);
    const std::array<acquisition::StreamBinding, 2> dup{
        {{{sizeof(acquisition::StreamBinding)}, 1, {"s0", 2}, 1048576},
         {{sizeof(acquisition::StreamBinding)}, 1, {"s1", 2}, 1048576}}};
    const acquisition::PrepareConfig env{{sizeof(env)}, dup.data(), 2, 1};
    EXPECT_EQ(
        handle->prepare(env, receiver->table(), soon()).status().code(),
        StatusCode::InvalidArgument);
    std::lock_guard<std::mutex> lock(receiver->mutex);
    EXPECT_EQ(receiver->events[RODAQ_ACQUISITION_EVENT_STREAM_READY], 0U);
}

}  // namespace rodaq::test::ros2_backend

namespace rodaq::test::ros2_backend {

TEST_F(Ros2Runtime, CallbackPermitAndPayloadOwnerSurviveActualQuiesceTimeout) {
    auto cfg = config(2);
    for (auto& stream : cfg["streams"]) {
        stream["qos"] = {
            {"mode", "explicit"},
            {"reliability", "reliable"},
            {"durability", "volatile"},
            {"depth", "100"}};
    }
    create(cfg);
    ASSERT_TRUE(handle);
    ASSERT_TRUE(prepare(2, 1).ok());
    ASSERT_TRUE(handle->start(soon()).ok());
    auto first =
        node->create_generic_publisher("/rodaq_test_0", "std_msgs/msg/String", rclcpp::QoS(100));
    auto second =
        node->create_generic_publisher("/rodaq_test_1", "std_msgs/msg/String", rclcpp::QoS(100));
    ASSERT_TRUE(connected(first));
    ASSERT_TRUE(connected(second));
    ASSERT_TRUE(receiver->wait(
        [&] { return receiver->events[RODAQ_ACQUISITION_EVENT_STREAM_READY] >= 2U; }));
    {
        std::lock_guard<std::mutex> lock(receiver->mutex);
        receiver->blocked = true;
    }
    publish(first);
    ASSERT_TRUE(receiver->wait([&] { return receiver->active == 1; }));
    for (unsigned i = 0; i < 20; ++i) {
        publish(second);
        std::this_thread::sleep_for(2ms);
    }
    auto stopped = handle->quiesce(plugin::Deadline::after(10ms).value());
    EXPECT_EQ(stopped.status().code(), StatusCode::DeadlineExceeded);
    {
        std::lock_guard<std::mutex> lock(receiver->mutex);
        EXPECT_EQ(receiver->active, 1U);
        EXPECT_TRUE(receiver->payloads.empty());
    }
    receiver->release();
    ASSERT_TRUE(handle->quiesce(soon()).ok());
    std::lock_guard<std::mutex> lock(receiver->mutex);
    ASSERT_EQ(receiver->payloads.size(), 1U);
    EXPECT_EQ(receiver->payloads[0], received_cdr(bytes()));
    EXPECT_EQ(receiver->active, 0U);
    EXPECT_EQ(receiver->high_water, 1U);
    EXPECT_GT(receiver->overflow, 0U);
    EXPECT_TRUE(context->is_valid());
}

TEST_F(Ros2Runtime, BlockedDescriptorBackingOutlivesQuiesceObserverAndActualPrepareReturn) {
    create(config());
    ASSERT_TRUE(handle);
    {
        std::lock_guard<std::mutex> lock(receiver->mutex);
        receiver->block_descriptor = true;
    }
    auto preparing = std::async(std::launch::async, [&] { return prepare(); });
    const bool entered = receiver->wait([&] { return receiver->descriptor_active; });
    EXPECT_TRUE(entered);
    const auto stopped = handle->quiesce(plugin::Deadline::after(10ms).value());
    EXPECT_EQ(stopped.status().code(), StatusCode::DeadlineExceeded);
    receiver->release();
    const auto prepared = preparing.get();
    EXPECT_FALSE(prepared.ok());
    ASSERT_TRUE(handle->quiesce(soon()).ok());
    std::lock_guard<std::mutex> lock(receiver->mutex);
    ASSERT_EQ(receiver->schemas.size(), 1U);
    EXPECT_NE(receiver->schemas[0].find("string data"), std::string::npos);
    EXPECT_TRUE(receiver->payloads.empty());
    EXPECT_FALSE(receiver->descriptor_active);
    EXPECT_TRUE(context->is_valid());
}

TEST_F(Ros2Runtime, CoreGateRejectionDoesNotBecomeNativeDropOrOverflow) {
    auto cfg = config();
    cfg["streams"][0]["qos"] = {
        {"mode", "explicit"},
        {"reliability", "reliable"},
        {"durability", "volatile"},
        {"depth", "10"}};
    create(cfg);
    ASSERT_TRUE(handle);
    ASSERT_TRUE(prepare().ok());
    ASSERT_TRUE(handle->start(soon()).ok());
    receiver->disposition.store(RODAQ_SUBMIT_GATE_CLOSED);
    auto publisher =
        node->create_generic_publisher("/rodaq_test_0", "std_msgs/msg/String", rclcpp::QoS(10));
    ASSERT_TRUE(connected(publisher));
    ASSERT_TRUE(receiver->wait(
        [&] { return receiver->events[RODAQ_ACQUISITION_EVENT_STREAM_READY] >= 1U; }));
    publish(publisher);
    ASSERT_TRUE(receiver->wait([&] { return receiver->payloads.size() == 1; }));
    ASSERT_TRUE(handle->quiesce(soon()).ok());
    std::lock_guard<std::mutex> lock(receiver->mutex);
    EXPECT_EQ(receiver->payloads[0], received_cdr(bytes()));
    EXPECT_EQ(receiver->dropped, 0U);
    EXPECT_EQ(receiver->overflow, 0U);
    EXPECT_EQ(receiver->events[RODAQ_ACQUISITION_EVENT_TERMINAL_FAILURE], 0U);
}

TEST_F(Ros2Runtime, MultiplePublishersShareOneBindingAndConflictingTypeFailsClosed) {
    auto reliable = node->create_generic_publisher(
        "/rodaq_test_0", "std_msgs/msg/String", rclcpp::QoS(10).reliable());
    auto best_effort = node->create_generic_publisher(
        "/rodaq_test_0", "std_msgs/msg/String", rclcpp::QoS(10).best_effort());
    auto cfg = config();
    cfg["streams"][0]["qos"] = {
        {"mode", "explicit"},
        {"reliability", "best_effort"},
        {"durability", "volatile"},
        {"depth", "10"}};
    create(cfg);
    ASSERT_TRUE(handle);
    ASSERT_TRUE(prepare().ok());
    ASSERT_TRUE(handle->start(soon()).ok());
    ASSERT_TRUE(connected(reliable));
    ASSERT_TRUE(connected(best_effort));
    auto a = bytes();
    a[8] = 'a';
    auto b = bytes();
    b[8] = 'b';
    const auto send_until = [&](const auto& publisher, const auto& input) {
        for (unsigned attempt = 0; attempt < 50; ++attempt) {
            rclcpp::SerializedMessage message(input.size());
            auto& raw = message.get_rcl_serialized_message();
            std::copy(input.begin(), input.end(), raw.buffer);
            raw.buffer_length = input.size();
            publisher->publish(message);
            if (receiver->wait(
                    [&] {
                        return std::find(
                                   receiver->payloads.begin(), receiver->payloads.end(),
                                   received_cdr(input)) != receiver->payloads.end();
                    },
                    100ms)) {
                return true;
            }
        }
        return false;
    };
    ASSERT_TRUE(send_until(reliable, a));
    ASSERT_TRUE(send_until(best_effort, b));
    auto other_context = std::make_shared<ros2_acquisition::Context>();
    rclcpp::InitOptions init;
    init.set_domain_id(domain_id);
    init.auto_initialize_logging(false);
    other_context->init(0, nullptr, init);
    rclcpp::NodeOptions options;
    options.context(other_context).enable_rosout(false);
    auto other = std::make_shared<rclcpp::Node>("rodaq_conflicting_type", options);
    auto conflicting =
        other->create_generic_publisher("/rodaq_test_0", "std_msgs/msg/Int32", rclcpp::QoS(10));
    ASSERT_TRUE(receiver->wait(
        [&] { return receiver->events[RODAQ_ACQUISITION_EVENT_TERMINAL_FAILURE] > 0; }));
    ASSERT_TRUE(handle->quiesce(soon()).ok());
    conflicting.reset();
    other.reset();
    EXPECT_TRUE(other_context->shutdown("conflicting source complete"));
    EXPECT_TRUE(other_context->release_after_join().ok());
    std::lock_guard<std::mutex> lock(receiver->mutex);
    EXPECT_EQ(receiver->subscriptions.size(), 1U);
    EXPECT_NE(
        std::find(receiver->payloads.begin(), receiver->payloads.end(), received_cdr(a)),
        receiver->payloads.end());
    EXPECT_NE(
        std::find(receiver->payloads.begin(), receiver->payloads.end(), received_cdr(b)),
        receiver->payloads.end());
    EXPECT_EQ(
        receiver->subscriptions[0].requested.reliability, RODAQ_ROS2_QOS_RELIABILITY_BEST_EFFORT);
}

TEST_F(Ros2Runtime, SourceEpochEligibilityIsIndependentOfRosSimulatedClock) {
    rclcpp::NodeOptions options;
    options.context(context).enable_rosout(false).parameter_overrides(
        {rclcpp::Parameter("use_sim_time", true)});
    auto simulated = std::make_shared<rclcpp::Node>("rodaq_simulated_source", options);
    EXPECT_EQ(simulated->get_clock()->now().nanoseconds(), 0);
    auto cfg = config();
    cfg["streams"][0]["qos"] = {
        {"mode", "explicit"},
        {"reliability", "reliable"},
        {"durability", "volatile"},
        {"depth", "10"}};
    create(cfg);
    ASSERT_TRUE(handle);
    ASSERT_TRUE(prepare().ok());
    ASSERT_TRUE(handle->start(soon()).ok());
    auto publisher = simulated->create_generic_publisher(
        "/rodaq_test_0", "std_msgs/msg/String", rclcpp::QoS(10));
    ASSERT_TRUE(connected(publisher));
    ASSERT_TRUE(receiver->wait(
        [&] { return receiver->events[RODAQ_ACQUISITION_EVENT_STREAM_READY] >= 1U; }));
    const auto before = std::chrono::system_clock::now().time_since_epoch();
    publish(publisher);
    ASSERT_TRUE(receiver->wait([&] { return receiver->payloads.size() == 1; }));
    const auto after = std::chrono::system_clock::now().time_since_epoch();
    ASSERT_TRUE(handle->quiesce(soon()).ok());
    std::lock_guard<std::mutex> lock(receiver->mutex);
    ASSERT_EQ(receiver->publish_times.size(), 1U);
#if RCLCPP_VERSION_MAJOR >= 28
    if (std::string_view(rmw_get_implementation_identifier()) == "rmw_fastrtps_cpp") {
        ASSERT_TRUE(receiver->publish_times[0].has_value());
        EXPECT_GE(
            *receiver->publish_times[0],
            static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(before).count()));
        EXPECT_LE(
            *receiver->publish_times[0],
            static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(after).count()));
        ASSERT_EQ(receiver->subscriptions.size(), 1U);
        EXPECT_EQ(receiver->subscriptions[0].type_hash.size(), 71U);
        EXPECT_EQ(receiver->subscriptions[0].type_hash.substr(0, 7), "RIHS01_");
    } else {
        EXPECT_FALSE(receiver->publish_times[0].has_value());
    }
#else
    (void)before;
    (void)after;
    EXPECT_FALSE(receiver->publish_times[0].has_value());
#endif
}

TEST_F(Ros2Runtime, PublisherDepartureAndReturnDoNotCreateDataOrRebindDescriptor) {
    auto cfg = config();
    cfg["streams"][0]["qos"] = {
        {"mode", "explicit"},
        {"reliability", "reliable"},
        {"durability", "volatile"},
        {"depth", "10"}};
    create(cfg);
    ASSERT_TRUE(handle);
    ASSERT_TRUE(prepare().ok());
    ASSERT_TRUE(handle->start(soon()).ok());
    auto publisher = node->create_generic_publisher(
        "/rodaq_test_0", "std_msgs/msg/String", rclcpp::QoS(10).reliable());
    ASSERT_TRUE(connected(publisher));
    ASSERT_TRUE(receiver->wait(
        [&] { return receiver->events[RODAQ_ACQUISITION_EVENT_STREAM_READY] != 0; }));
    publish(publisher);
    ASSERT_TRUE(receiver->wait([&] { return receiver->payloads.size() == 1; }));
    publisher.reset();
    const auto end = std::chrono::steady_clock::now() + 5s;
    while (node->count_publishers("/rodaq_test_0") != 0 && std::chrono::steady_clock::now() < end) {
        std::this_thread::sleep_for(2ms);
    }
    ASSERT_EQ(node->count_publishers("/rodaq_test_0"), 0U);
    // Public ROS GenericSubscription filters native no-writers lifecycle samples.
    {
        std::lock_guard<std::mutex> lock(receiver->mutex);
        EXPECT_EQ(receiver->payloads.size(), 1U);
        EXPECT_EQ(receiver->schemas.size(), 1U);
        EXPECT_EQ(receiver->events[RODAQ_ACQUISITION_EVENT_TERMINAL_FAILURE], 0U);
    }
    publisher = node->create_generic_publisher(
        "/rodaq_test_0", "std_msgs/msg/String", rclcpp::QoS(10).reliable());
    ASSERT_TRUE(connected(publisher));
    ASSERT_TRUE(publish_until(publisher, [&] { return receiver->payloads.size() >= 2; }));
    ASSERT_TRUE(handle->quiesce(soon()).ok());
    std::lock_guard<std::mutex> lock(receiver->mutex);
    EXPECT_EQ(receiver->schemas.size(), 1U);
    for (const auto& payload : receiver->payloads) {
        EXPECT_EQ(payload, received_cdr(bytes()));
    }
    EXPECT_EQ(receiver->events[RODAQ_ACQUISITION_EVENT_TERMINAL_FAILURE], 0U);
}

TEST_F(Ros2Runtime, ConflictingPublisherFailsClosedWithoutAdmittingData) {
    auto publisher = node->create_generic_publisher(
        "/rodaq_test_0", "std_msgs/msg/Int32", rclcpp::QoS(10).reliable());
    const auto end = std::chrono::steady_clock::now() + 5s;
    while (node->get_publishers_info_by_topic("/rodaq_test_0").empty() &&
           std::chrono::steady_clock::now() < end) {
        std::this_thread::sleep_for(2ms);
    }
    ASSERT_FALSE(node->get_publishers_info_by_topic("/rodaq_test_0").empty());
    create(config());
    ASSERT_TRUE(handle);
    const auto prepared = prepare();
    if (prepared.ok()) {
        // An explicit type permits an idle Prepare before asynchronous graph discovery.
        ASSERT_TRUE(handle->start(soon()).ok());
        ASSERT_TRUE(receiver->wait(
            [&] { return receiver->events[RODAQ_ACQUISITION_EVENT_TERMINAL_FAILURE] != 0; }));
    } else {
        EXPECT_EQ(prepared.status().code(), StatusCode::Conflict);
        EXPECT_TRUE(receiver->schemas.empty());
    }
    ASSERT_TRUE(handle->quiesce(soon()).ok());
    std::lock_guard<std::mutex> lock(receiver->mutex);
    EXPECT_LE(receiver->schemas.size(), 1U);
    EXPECT_TRUE(receiver->payloads.empty());
    EXPECT_EQ(receiver->events[RODAQ_ACQUISITION_EVENT_STREAM_READY], 0U);
}

}  // namespace rodaq::test::ros2_backend
