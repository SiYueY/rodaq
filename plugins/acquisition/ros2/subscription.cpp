#include "runtime_state.hpp"

#include <algorithm>
#include <cstring>
#include <limits>

#include <nlohmann/json.hpp>
#include <rclcpp/version.h>
#if RCLCPP_VERSION_MAJOR >= 28
#include <rclcpp/typesupport_helpers.hpp>
#endif
#include <rmw/rmw.h>

#include <rodaq/canonical/validation.hpp>

namespace rodaq::ros2_acquisition {
namespace {

rodaq_string_t view(const std::string& text) {
    return {text.empty() ? nullptr : text.data(), static_cast<std::uint32_t>(text.size())};
}

nlohmann::json qos_json(const rodaq_ros2_qos_profile_t& qos) {
    return {
        {"history", qos.history},
        {"reliability", qos.reliability},
        {"durability", qos.durability},
        {"liveliness", qos.liveliness},
        {"depth", qos.depth},
        {"deadline_sec", qos.deadline.sec},
        {"deadline_nsec", qos.deadline.nsec},
        {"lifespan_sec", qos.lifespan.sec},
        {"lifespan_nsec", qos.lifespan.nsec},
        {"lease_sec", qos.liveliness_lease_duration.sec},
        {"lease_nsec", qos.liveliness_lease_duration.nsec},
        {"avoid_ros_namespace_conventions", qos.avoid_ros_namespace_conventions != 0}};
}

rodaq_ros2_qos_profile_t project(const rmw_qos_profile_t& native) {
    rodaq_ros2_qos_profile_t qos{};
    qos.history = native.history <= 3 ? static_cast<std::uint32_t>(native.history)
                                      : static_cast<std::uint32_t>(RODAQ_ROS2_QOS_HISTORY_UNKNOWN);
    qos.reliability = native.reliability <= 3
                          ? static_cast<std::uint32_t>(native.reliability)
                          : static_cast<std::uint32_t>(RODAQ_ROS2_QOS_RELIABILITY_UNKNOWN);
    qos.durability = native.durability <= 3
                         ? static_cast<std::uint32_t>(native.durability)
                         : static_cast<std::uint32_t>(RODAQ_ROS2_QOS_DURABILITY_UNKNOWN);
    qos.liveliness = native.liveliness <= 4
                         ? static_cast<std::uint32_t>(native.liveliness)
                         : static_cast<std::uint32_t>(RODAQ_ROS2_QOS_LIVELINESS_UNKNOWN);
    qos.depth = native.depth;
    qos.deadline = {native.deadline.sec, native.deadline.nsec};
    qos.lifespan = {native.lifespan.sec, native.lifespan.nsec};
    qos.liveliness_lease_duration = {
        native.liveliness_lease_duration.sec, native.liveliness_lease_duration.nsec};
    qos.avoid_ros_namespace_conventions = native.avoid_ros_namespace_conventions;
    return qos;
}

}  // namespace

Result<Backend::State::Facts> Backend::State::inspect(const Stream& stream) {
    const auto endpoints = node->get_publishers_info_by_topic(stream.config.topic);
    if (endpoints.size() > 256) {
        return Status(StatusCode::ResourceExhausted, "ROS 2 endpoint bound exceeded");
    }
    Facts facts;
    facts.type = stream.config.type.value_or("");
    if (endpoints.empty() && facts.type.empty() && stream.snapshot) {
        facts.type = stream.snapshot->facts.type;
    }
    for (const auto& endpoint : endpoints) {
        if (!ros2::valid_type_name(endpoint.topic_type())) {
            return Status(StatusCode::InvalidArgument, "Invalid ROS 2 discovered type");
        }
        if (facts.type.empty()) {
            facts.type = endpoint.topic_type();
        } else if (facts.type != endpoint.topic_type()) {
            return Status(StatusCode::Conflict, "Conflicting ROS 2 topic types");
        }
        auto qos = project(endpoint.qos_profile().get_rmw_qos_profile());
        facts.offers.push_back(qos);
        const auto& effective_req =
            stream.snapshot ? stream.snapshot->installed : stream.config.requested;
        if (ros2::qos_compatible(effective_req, {qos})) {
            ++facts.compatible_publishers;
        }
    }
    if (facts.type.empty()) {
        return Status(
            StatusCode::Unavailable,
            "ROS 2 type unavailable for " + stream.config.topic +
                "; start a matching publisher or configure its message type explicitly");
    }
    auto normalized = ros2::normalize_qos(std::move(facts.offers));
    if (!normalized.ok()) {
        return normalized.status();
    }
    facts.offers = std::move(normalized.value());
    return facts;
}

Result<void> Backend::State::bind_stream(Stream& stream, Facts facts, plugin::Deadline deadline) {
    try {
        auto snapshot = std::make_shared<Snapshot>();
        snapshot->facts = std::move(facts);
        snapshot->installed =
            stream.config.adapt
                ? ros2::adapt_qos(snapshot->facts.offers, stream.config.requested.depth)
                : stream.config.requested;

        auto schema = ros2::resolve_schema(snapshot->facts.type);
        if (!schema.ok()) {
            return schema.status();
        }
        auto library = resident_typesupport(snapshot->facts.type, deadline);
        if (!library.ok()) {
            return library.status();
        }
        snapshot->schema = std::move(schema.value());

        const auto* rmw = rmw_get_implementation_identifier();
        if (rmw == nullptr) {
            return Status(StatusCode::Unavailable, "ROS 2 runtime identity unavailable");
        }
        const auto actual_threads = executor->get_number_of_threads();
        if (actual_threads == 0 || actual_threads > 8) {
            return Status(StatusCode::InvalidState, "ROS 2 executor outside qualified bounds");
        }

        // Hold the newly created subscription in a local RAII owner until published
        // under mutex, ensuring any error or exception cleans it up automatically.
        auto sub = subscribe(stream, *snapshot);
        snapshot->actual_request = project(sub->get_actual_qos().get_rmw_qos_profile());
        const auto& actual = snapshot->actual_request;
        if (actual.history != RODAQ_ROS2_QOS_HISTORY_KEEP_LAST || actual.depth == 0 ||
            actual.depth > 1000000 ||
            (actual.reliability != RODAQ_ROS2_QOS_RELIABILITY_RELIABLE &&
             actual.reliability != RODAQ_ROS2_QOS_RELIABILITY_BEST_EFFORT) ||
            (actual.durability != RODAQ_ROS2_QOS_DURABILITY_VOLATILE &&
             actual.durability != RODAQ_ROS2_QOS_DURABILITY_TRANSIENT_LOCAL)) {
            return Status(StatusCode::Unavailable, "Actual ROS 2 subscription QoS is unresolved");
        }
        snapshot->installed = {actual.reliability, actual.durability, actual.depth};
#if RCLCPP_VERSION_MAJOR == 28
        // Fast DDS publication timestamps use the system Unix epoch, independent
        // of ROS simulated/header clocks. Other RMW clock semantics are absent
        // until separately qualified; positive numbers alone are not evidence.
        snapshot->source_epoch_eligible = std::string_view(rmw) == "rmw_fastrtps_cpp";
#endif

#if RCLCPP_VERSION_MAJOR == 16
        constexpr const char* distribution = "humble";
#elif RCLCPP_VERSION_MAJOR == 28
        constexpr const char* distribution = "jazzy";
#else
#error Unsupported ROS 2 distribution for the qualified backend
#endif
        nlohmann::json offered = nlohmann::json::array();
        for (const auto& offer : snapshot->facts.offers) {
            offered.push_back(qos_json(offer));
        }
        nlohmann::json metadata_doc{
            {"offered_qos_profiles", std::move(offered)},
            {"subscription",
             {{"ros_distribution", distribution},
              {"rmw_implementation", std::string(rmw)},
              {"installed_requested_qos", qos_json(snapshot->actual_request)},
              {"subscription_generation", std::uint64_t{1}},
              {"executor_kind", std::uint32_t{1}},
              {"executor_threads", static_cast<std::uint32_t>(actual_threads)}}}};
#if RCLCPP_VERSION_MAJOR >= 28
        const auto* support = rclcpp::get_message_typesupport_handle(
            snapshot->facts.type, "rosidl_typesupport_cpp", *library.value());
        if (support != nullptr && support->get_type_hash_func != nullptr) {
            const auto* hash = support->get_type_hash_func(support);
            if (hash != nullptr && hash->version == 1) {
                constexpr char digits[] = "0123456789abcdef";
                std::string value = "RIHS01_";
                value.reserve(71);
                for (const auto byte : hash->value) {
                    value.push_back(digits[byte >> 4U]);
                    value.push_back(digits[byte & 15U]);
                }
                metadata_doc["type_description_hash"] = std::move(value);
            }
        }
#endif
        const std::string metadata_json = metadata_doc.dump();

        acquisition::Descriptor descriptor{};
        descriptor.header.struct_size = sizeof(descriptor);
        descriptor.stream_id = stream.id;
        descriptor.channel_name = view(stream.config.topic);
        descriptor.message_encoding = {"cdr", 3};
        descriptor.schema_name = view(snapshot->schema.name);
        descriptor.schema_encoding = view(snapshot->schema.encoding);
        descriptor.schema = {
            reinterpret_cast<const std::uint8_t*>(snapshot->schema.text.data()),
            static_cast<std::uint32_t>(snapshot->schema.text.size())};
        descriptor.metadata = {{"ros2/1.0", 8}, view(metadata_json)};

        auto descriptor_id = callbacks.prepare_descriptor(stream.id, descriptor);
        if (!descriptor_id.ok()) {
            return descriptor_id.status();
        }
        const bool matched = sub->get_publisher_count() != 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stopping) {
                return Status(StatusCode::Conflict, "ROS 2 stopped during bind_stream");
            }
            snapshot->descriptor_id = descriptor_id.value();
            stream.subscription = std::move(sub);
            stream.snapshot = std::move(snapshot);
            stream.ready_reported = matched;
        }
        if (matched) {
            report_event(RODAQ_ACQUISITION_EVENT_STREAM_READY, stream.id);
        }
        return {};
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, "ROS 2 subscription allocation failed");
    } catch (const std::exception&) {
        return Status(StatusCode::Unavailable, "ROS 2 interpretation or subscription unavailable");
    } catch (...) {
        return Status(StatusCode::Internal, "Unknown ROS 2 subscription exception");
    }
}

rclcpp::GenericSubscription::SharedPtr Backend::State::subscribe(
    Stream& stream, const Snapshot& snapshot) {
    rclcpp::QoS qos(rclcpp::KeepLast(snapshot.installed.depth));
    qos.reliability(
        snapshot.installed.reliability == RODAQ_ROS2_QOS_RELIABILITY_RELIABLE
            ? RMW_QOS_POLICY_RELIABILITY_RELIABLE
            : RMW_QOS_POLICY_RELIABILITY_BEST_EFFORT);
    qos.durability(
        snapshot.installed.durability == RODAQ_ROS2_QOS_DURABILITY_TRANSIENT_LOCAL
            ? RMW_QOS_POLICY_DURABILITY_TRANSIENT_LOCAL
            : RMW_QOS_POLICY_DURABILITY_VOLATILE);
    rclcpp::SubscriptionOptions options;
    options.callback_group = stream.group;
    options.event_callbacks.message_lost_callback = [this,
                                                     &stream](rclcpp::QOSMessageLostInfo& info) {
        if (info.total_count_change > 0) {
            std::lock_guard<std::mutex> lock(mutex);
            const auto increment = static_cast<std::uint64_t>(info.total_count_change);
            stream.lost +=
                std::min(increment, std::numeric_limits<std::uint64_t>::max() - stream.lost);
        }
    };
#if RCLCPP_VERSION_MAJOR >= 28
    auto callback = [this, &stream](
                        std::shared_ptr<rclcpp::SerializedMessage> message,
                        const rclcpp::MessageInfo& info) {
        dispatch(stream, message, &info.get_rmw_message_info());
    };
#else
    auto callback = [this, &stream](std::shared_ptr<rclcpp::SerializedMessage> message) {
        dispatch(stream, message, nullptr);
    };
#endif
    return node->create_generic_subscription(
        stream.config.topic, snapshot.facts.type, qos, callback, options);
}

void Backend::State::dispatch(
    Stream& stream, const std::shared_ptr<rclcpp::SerializedMessage>& message,
    const rmw_message_info_t* metadata) noexcept {
    auto permit = data_permit(stream);
    if (!permit) {
        return;
    }
    try {
        if (!message) {
            report_event(RODAQ_ACQUISITION_EVENT_INVALID_PAYLOAD, stream.id, StatusCode::Ok, 1);
            return;
        }
        const auto& raw = message->get_rcl_serialized_message();
        if (raw.buffer_length > std::numeric_limits<std::uint32_t>::max() ||
            (raw.buffer_length != 0 && raw.buffer == nullptr)) {
            report_event(RODAQ_ACQUISITION_EVENT_INVALID_PAYLOAD, stream.id, StatusCode::Ok, 1);
            return;
        }
        acquisition::RecordAttempt attempt{};
        attempt.header.struct_size = sizeof(attempt);
        attempt.stream_id = stream.id;
        attempt.descriptor_id = permit.snapshot->descriptor_id;
        attempt.payload = {raw.buffer, static_cast<std::uint32_t>(raw.buffer_length)};
#if RCLCPP_VERSION_MAJOR >= 28
        if (permit.snapshot->source_epoch_eligible && metadata != nullptr &&
            metadata->source_timestamp > 0) {
            attempt.source_publish_time = static_cast<std::uint64_t>(metadata->source_timestamp);
            attempt.has_source_publish_time = 1;
        }
#else
        (void)metadata;
#endif
        const auto disposition = callbacks.submit_record(attempt);
        if (disposition == RODAQ_SUBMIT_INVALID) {
            report_event(RODAQ_ACQUISITION_EVENT_TERMINAL_FAILURE, stream.id, StatusCode::Internal);
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            changed.notify_all();
        }
    } catch (...) {
        report_event(RODAQ_ACQUISITION_EVENT_TERMINAL_FAILURE, stream.id, StatusCode::Internal);
        std::lock_guard<std::mutex> lock(mutex);
        stopping = true;
        changed.notify_all();
    }
}

void Backend::State::flush_events(Stream& stream) noexcept {
    for (const auto kind : {RODAQ_ACQUISITION_EVENT_OVERFLOW, RODAQ_ACQUISITION_EVENT_DROPPED}) {
        std::uint64_t count = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            auto& counter =
                kind == RODAQ_ACQUISITION_EVENT_OVERFLOW ? stream.overflow : stream.lost;
            count = std::exchange(counter, 0);
        }
        if (count != 0) {
            report_event(kind, stream.id, StatusCode::Ok, count);
        }
    }
}

void Backend::State::observe() noexcept {
    try {
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex);
                if (changed.wait_for(lock, config->graph_poll_interval, [&] { return stopping; })) {
                    break;
                }
            }
            for (auto& stream : streams) {
                const auto deadline = plugin::Deadline::after(std::chrono::seconds{2}).value();
                auto permit = control_permit(deadline);
                if (!permit) {
                    continue;
                }
                flush_events(*stream);
                auto facts = inspect(*stream);
                if (!facts.ok()) {
                    // Incompatible topic type or endpoint overflow after Gate Open:
                    // fail-closed; do not hot-rebuild subscription or cut Descriptor.
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        stream->gate = false;
                    }
                    report_event(RODAQ_ACQUISITION_EVENT_STREAM_UNAVAILABLE, stream->id);
                    report_event(
                        RODAQ_ACQUISITION_EVENT_TERMINAL_FAILURE, stream->id,
                        facts.status().code());
                    continue;
                }
                const auto& bound = *stream->snapshot;
                const bool type_changed = facts.value().type != bound.facts.type;
                const bool qos_incompatible =
                    !facts.value().offers.empty() &&
                    !ros2::qos_compatible(bound.installed, facts.value().offers);
                if (type_changed || (stream->config.adapt && qos_incompatible)) {
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        stream->gate = false;
                    }
                    report_event(RODAQ_ACQUISITION_EVENT_STREAM_UNAVAILABLE, stream->id);
                    report_event(
                        RODAQ_ACQUISITION_EVENT_TERMINAL_FAILURE, stream->id, StatusCode::Conflict);
                    continue;
                }
                // Compatible publisher join/leave does not rebuild subscription.
                const bool matched = stream->subscription->get_publisher_count() != 0;
                if (matched != stream->ready_reported) {
                    stream->ready_reported = matched;
                    report_event(
                        matched ? RODAQ_ACQUISITION_EVENT_STREAM_READY
                                : RODAQ_ACQUISITION_EVENT_STREAM_UNAVAILABLE,
                        stream->id);
                }
            }
        }
    } catch (...) {
        fail(StatusCode::Internal);
    }
    std::lock_guard<std::mutex> lock(mutex);
    graph_done = true;
    changed.notify_all();
}

}  // namespace rodaq::ros2_acquisition
