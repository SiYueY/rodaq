#include <rodaq/acquisition/interface.hpp>
#include <rodaq/plugin/authoring.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace rodaq::fake_acquisition {
namespace {

namespace acquisition = rodaq::acquisition;
using plugin::Deadline;

struct Stream {
    std::string key;
    rodaq_stream_id_t id{0};
    rodaq_descriptor_id_t descriptor_id{0};
    bool reported_dispose{false};
    bool reported_no_writers{false};
    bool reported_delete{false};
};

// Qualification-only protocol source: one explicit worker, one reused borrowed
// payload and no application backlog. Core callback concurrency is never above
// one. Quiesce joins only after actual callbacks end.
class FakeAcquisition {
public:
    Result<void> configure(plugin::PluginSetup& setup) {
        try {
            const auto config = nlohmann::json::parse(setup.config());
            if (!config.is_object() || !config.contains("streams") ||
                !config["streams"].is_array() || config["streams"].empty() ||
                config["streams"].size() > 16 || config.size() > 14) {
                return Status(StatusCode::InvalidArgument, {});
            }
            for (const auto& item : config.items()) {
                if (item.key() != "streams" && item.key() != "mode" && item.key() != "profile" &&
                    item.key() != "deferred_bind" && item.key() != "emit_empty_put" &&
                    item.key() != "filter_non_data_every" && item.key() != "hlc_publish_time" &&
                    item.key() != "hlc_physical_ms" && item.key() != "hlc_unix_epoch" &&
                    item.key() != "payload_bytes" && item.key() != "period_us" &&
                    item.key() != "record_limit" && item.key() != "schema_change_after" &&
                    item.key() != "delay_ms" && item.key() != "script_release_path" &&
                    item.key() != "script_per_record") {
                    return Status(StatusCode::InvalidArgument, {});
                }
            }
            mode_ = config.value("mode", std::string("normal"));
            constexpr std::string_view modes[]{
                "normal",       "fail_prepare",     "fail_start",     "late_start",
                "fail_quiesce", "fail_shutdown",    "terminal_event", "invalid_attempt",
                "stale_token",  "oversize_attempt", "late_shutdown",  "silent",
                "scripted"};
            if (std::find(std::begin(modes), std::end(modes), mode_) == std::end(modes)) {
                return Status(StatusCode::InvalidArgument, {});
            }
            profile_ = config.value("profile", std::string("raw"));
            constexpr std::string_view profiles[]{"raw", "ros2_cdr", "dds_keyed", "zenoh_kv"};
            if (std::find(std::begin(profiles), std::end(profiles), profile_) ==
                std::end(profiles)) {
                return Status(StatusCode::InvalidArgument, {});
            }
            const auto flag = [&](const char* name, bool fallback) {
                if (!config.contains(name)) {
                    return fallback;
                }
                if (!config[name].is_boolean()) {
                    throw std::invalid_argument("boolean option required");
                }
                return config[name].get<bool>();
            };
            deferred_bind_ = flag("deferred_bind", profile_ == "dds_keyed");
            emit_empty_put_ = flag("emit_empty_put", profile_ == "zenoh_kv");
            hlc_publish_time_ = flag("hlc_publish_time", profile_ == "zenoh_kv");
            const auto integer = [&](const char* name, std::uint64_t fallback, std::uint64_t max) {
                if (!config.contains(name)) {
                    return fallback;
                }
                if (!config[name].is_number_unsigned() || config[name].get<std::uint64_t>() > max) {
                    throw std::invalid_argument("bounded unsigned option required");
                }
                return config[name].get<std::uint64_t>();
            };
            hlc_unix_epoch_ = flag("hlc_unix_epoch", true);
            hlc_physical_ms_ = integer(
                "hlc_physical_ms", 1700000000000ULL, std::numeric_limits<std::uint64_t>::max());
            constexpr std::uint64_t kUInt32CdrBytes = 8;
            constexpr std::uint64_t kKeyedCdrBytes = 20;
            const auto fixed_size = profile_ == "dds_keyed" ? kKeyedCdrBytes : kUInt32CdrBytes;
            const auto payload = integer("payload_bytes", fixed_size, 65536);
            if ((profile_ == "dds_keyed" || profile_ == "ros2_cdr") &&
                (payload != fixed_size || emit_empty_put_ || hlc_publish_time_)) {
                return Status(StatusCode::InvalidArgument, {});
            }
            period_us_ = integer("period_us", 1000, 1000000);
            record_limit_ = integer("record_limit", 0, 1000000);
            schema_change_after_ = integer("schema_change_after", 0, 1000000);
            delay_ms_ = integer("delay_ms", 100, 5000);
            filter_non_data_every_ = integer("filter_non_data_every", 0, 1000);
            if (period_us_ == 0 ||
                (filter_non_data_every_ && profile_ != "dds_keyed" && profile_ != "zenoh_kv")) {
                return Status(StatusCode::InvalidArgument, {});
            }
            script_per_record_ = flag("script_per_record", false);
            script_release_path_ = config.value("script_release_path", std::string{});
            if (mode_ == "scripted" && (script_release_path_.empty() || record_limit_ == 0 ||
                                        deferred_bind_ || profile_ != "raw" || payload != 4)) {
                return Status(StatusCode::InvalidArgument, {});
            }
            payload_.resize(static_cast<std::size_t>(payload));
            streams_.reserve(config["streams"].size());
            for (const auto& key : config["streams"]) {
                if (!key.is_string()) {
                    return Status(StatusCode::InvalidArgument, {});
                }
                auto text = key.get<std::string>();
                if ((profile_ == "zenoh_kv" && text.find('*') != std::string::npos) ||
                    text.empty() || text.size() > 128 || text.find('\0') != std::string::npos ||
                    !plugin::abi::valid_string(
                        {text.data(), static_cast<std::uint32_t>(text.size())}) ||
                    std::any_of(streams_.begin(), streams_.end(), [&](const auto& stream) {
                        return stream.key == text;
                    })) {
                    return Status(StatusCode::InvalidArgument, {});
                }
                Stream stream;
                stream.key = std::move(text);
                streams_.push_back(std::move(stream));
            }
            logger_ = setup.logger();
            return setup.provide<acquisition::Interface>(*this);
        } catch (const nlohmann::json::exception&) {
            return Status(StatusCode::InvalidArgument, {});
        } catch (const std::invalid_argument&) {
            return Status(StatusCode::InvalidArgument, {});
        }
    }

    Result<void> prepare(
        const acquisition::PrepareConfig& config, acquisition::Callbacks callbacks, Deadline) {
        if (prepared_ || stopping_.load(std::memory_order_acquire) || mode_ == "fail_prepare") {
            return Status(StatusCode::InvalidState, {});
        }
        if (!callbacks || config.stream_count != streams_.size() ||
            config.max_callback_concurrency == 0) {
            return Status(StatusCode::InvalidArgument, {});
        }
        for (std::uint32_t i = 0; i < config.stream_count; ++i) {
            const auto& binding = config.streams[i];
            const std::string_view key(binding.stream_key.data, binding.stream_key.size);
            auto stream = std::find_if(streams_.begin(), streams_.end(), [&](const auto& entry) {
                return entry.key == key;
            });
            if (stream == streams_.end() || stream->id != 0 ||
                (mode_ != "oversize_attempt" && payload_.size() > binding.max_record_bytes)) {
                return Status(StatusCode::InvalidArgument, {});
            }
            for (const auto& entry : streams_) {
                if (entry.id == binding.stream_id) {
                    return Status(StatusCode::InvalidArgument, {});
                }
            }
            stream->id = binding.stream_id;
        }
        callbacks_ = callbacks;
        if (!deferred_bind_) {
            for (auto& stream : streams_) {
                auto bound = bind_descriptor(stream);
                if (!bound.ok()) {
                    return bound.status();
                }
                report(RODAQ_ACQUISITION_EVENT_STREAM_READY, StatusCode::Ok, stream.id);
            }
        }
        report(RODAQ_ACQUISITION_EVENT_TRANSPORT_READY, StatusCode::Ok);
        prepared_ = true;
        return {};
    }

    Result<void> start(Deadline) {
        if (mode_ == "late_start") {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (!prepared_ || started_ || stopping_.load(std::memory_order_acquire) ||
            mode_ == "fail_start") {
            return Status(StatusCode::InvalidState, {});
        }
        started_ = true;
        done_ = false;
        try {
            worker_ = std::thread([this] { run(); });
        } catch (const std::system_error&) {
            done_ = true;
            return Status(StatusCode::ResourceExhausted, {});
        }
        return {};
    }

    Result<void> quiesce(Deadline deadline) {
        std::unique_lock<std::mutex> lock(mutex_);
        stopping_.store(true, std::memory_order_release);
        changed_.notify_all();
        while (!done_) {
            auto remaining = deadline.remaining();
            if (!remaining.ok()) {
                return remaining.status();
            }
            if (remaining.value() == std::chrono::nanoseconds::zero()) {
                return Status(StatusCode::DeadlineExceeded, {});
            }
            if (deadline.is_infinite()) {
                changed_.wait(lock);
            } else {
                changed_.wait_for(lock, remaining.value());
            }
        }
        lock.unlock();
        if (worker_.joinable()) {
            worker_.join();
        }
        return mode_ == "fail_quiesce" ? Result<void>{Status(StatusCode::Unavailable, {})}
                                       : Result<void>{};
    }

    Result<void> shutdown(Deadline deadline) {
        if (mode_ == "late_shutdown") {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
        }
        auto stopped = quiesce(deadline);
        if (!stopped.ok()) {
            return stopped.status();
        }
        return mode_ == "fail_shutdown" ? Result<void>{Status(StatusCode::Unavailable, {})}
                                        : Result<void>{};
    }

private:
    Result<void> bind_descriptor(Stream& stream) {
        constexpr std::string_view kJsonSchema = R"({"version":1})";
        constexpr std::string_view kDdsIdl =
            "module dds { struct KeyedSample { @key uint32 id; uint64 value; }; };";
        constexpr std::string_view kRosMsg = "uint32 data\n";
        constexpr std::string_view kDdsMeta = R"({"keyed":true})";
        constexpr std::string_view kZenohMeta = R"({"key_expr_exact":true})";
        acquisition::Descriptor descriptor{};
        descriptor.header.struct_size = sizeof(descriptor);
        descriptor.stream_id = stream.id;
        descriptor.channel_name = {
            stream.key.data(), static_cast<std::uint32_t>(stream.key.size())};
        if (profile_ == "dds_keyed") {
            descriptor.message_encoding = {"cdr", 3};
            descriptor.schema_name = {"dds::KeyedSample", 16};
            descriptor.schema_encoding = {"omgidl", 6};
            descriptor.schema = {
                reinterpret_cast<const std::uint8_t*>(kDdsIdl.data()),
                static_cast<std::uint32_t>(kDdsIdl.size())};
            descriptor.metadata.format = {"dds/1.0", 7};
            descriptor.metadata.json = {
                kDdsMeta.data(), static_cast<std::uint32_t>(kDdsMeta.size())};
        } else if (profile_ == "zenoh_kv") {
            descriptor.message_encoding = {"application/octet-stream", 24};
            descriptor.schema_name = {nullptr, 0};
            descriptor.schema_encoding = {nullptr, 0};
            descriptor.schema = {nullptr, 0};
            descriptor.metadata.format = {"zenoh/1.0", 9};
            descriptor.metadata.json = {
                kZenohMeta.data(), static_cast<std::uint32_t>(kZenohMeta.size())};
        } else if (profile_ == "ros2_cdr") {
            descriptor.message_encoding = {"cdr", 3};
            descriptor.schema_name = {"std_msgs/msg/UInt32", 19};
            descriptor.schema_encoding = {"ros2msg", 7};
            descriptor.schema = {
                reinterpret_cast<const std::uint8_t*>(kRosMsg.data()),
                static_cast<std::uint32_t>(kRosMsg.size())};
        } else {
            descriptor.message_encoding = {"raw", 3};
            descriptor.schema_name = {"fake.payload", 12};
            descriptor.schema_encoding = {"jsonschema", 10};
            descriptor.schema = {
                reinterpret_cast<const std::uint8_t*>(kJsonSchema.data()),
                static_cast<std::uint32_t>(kJsonSchema.size())};
        }
        auto id = callbacks_.prepare_descriptor(stream.id, descriptor);
        if (!id.ok()) {
            return id.status();
        }
        stream.descriptor_id = id.value();
        return {};
    }

    void report(
        rodaq_acquisition_event_kind_t kind, StatusCode code, rodaq_stream_id_t stream = 0,
        std::uint64_t count = 0) const noexcept {
        acquisition::AcquisitionEvent event{};
        event.header.struct_size = sizeof(event);
        event.kind = kind;
        event.count = count;
        event.status = static_cast<rodaq_status_code_t>(code);
        event.stream_id = stream;
        event.has_stream_id = stream != 0 ? 1 : 0;
        callbacks_.report_event(event);
    }

    // This test clock advances in physical milliseconds. Multiple logical ticks
    // can share one timestamp; the logical counter is never an epoch fraction.
    void project_source_time(acquisition::RecordAttempt& attempt, std::uint64_t sequence) const {
        constexpr std::uint64_t kMicrosPerMillis = 1000;
        constexpr std::uint64_t kNanosPerMillis = 1000000;
        constexpr auto kMax = std::numeric_limits<std::uint64_t>::max();
        constexpr auto kMaxMillis = kMax / kNanosPerMillis;

        if (hlc_unix_epoch_ && hlc_physical_ms_ <= kMaxMillis &&
            sequence - 1 <= kMax / period_us_) {
            const auto elapsed_ms = (sequence - 1) * period_us_ / kMicrosPerMillis;
            if (elapsed_ms <= kMaxMillis - hlc_physical_ms_) {
                attempt.source_publish_time = (hlc_physical_ms_ + elapsed_ms) * kNanosPerMillis;
                attempt.has_source_publish_time = 1;
                return;
            }
        }

        report(
            RODAQ_ACQUISITION_EVENT_SOURCE_TIMESTAMP_DISCONTINUITY, StatusCode::Ok,
            attempt.stream_id, 1);
    }

    void report_filtered(Stream& stream, std::uint64_t sequence) const {
        // At most one diagnostic per stream and event kind. Expected exclusions
        // are neither acquisition drops nor lifecycle records.
        const auto once = [this](bool& reported, std::string_view message) {
            if (!reported) {
                reported = true;
                logger_.log(plugin::LogLevel::Info, message);
            }
        };
        if (profile_ == "zenoh_kv") {
            once(stream.reported_delete, "Filtered Zenoh DELETE");
        } else if ((sequence / filter_non_data_every_) % 2 == 1) {
            once(stream.reported_dispose, "Filtered DDS DISPOSE");
        } else {
            once(stream.reported_no_writers, "Filtered DDS NO_WRITERS");
        }
    }

    void fill_payload(std::uint64_t sequence) {
        if (profile_ == "dds_keyed" || profile_ == "ros2_cdr") {
            // XCDR1 little endian. The DDS fixture uses one constant key and
            // aligns the uint64 value to 8 bytes relative to the CDR body.
            std::fill(payload_.begin(), payload_.end(), 0);
            payload_[1] = 1;
            const bool keyed = profile_ == "dds_keyed";
            if (keyed) {
                payload_[4] = 1;
            }
            const std::size_t offset = keyed ? 12 : 4;
            for (std::size_t i = offset; i < payload_.size(); ++i) {
                payload_[i] = static_cast<std::uint8_t>(sequence >> (8 * (i - offset)));
            }
            return;
        }
        for (std::size_t i = 0; i < payload_.size(); ++i) {
            payload_[i] = static_cast<std::uint8_t>(sequence + i);
        }
    }

    void emit(Stream& stream, std::uint64_t sequence) {
        if (filter_non_data_every_ != 0 && sequence % filter_non_data_every_ == 0) {
            report_filtered(stream, sequence);
            return;
        }
        const bool empty_put = emit_empty_put_ && (sequence % 2 == 0);
        if (!empty_put) {
            fill_payload(sequence);
        }
        acquisition::RecordAttempt attempt{};
        attempt.header.struct_size = sizeof(attempt);
        attempt.stream_id = stream.id;
        attempt.descriptor_id = stream.descriptor_id;
        attempt.payload =
            empty_put ? rodaq_bytes_t{nullptr, 0}
                      : rodaq_bytes_t{payload_.data(), static_cast<std::uint32_t>(payload_.size())};
        if (hlc_publish_time_) {
            project_source_time(attempt, sequence);
        }
        if (mode_ == "invalid_attempt") {
            attempt.reserved[0] = 1;
        }
        if (mode_ == "stale_token") {
            ++attempt.descriptor_id;
        }
        (void)callbacks_.submit_record(attempt);
        std::fill(payload_.begin(), payload_.end(), 0xee);
    }

    Result<void> produce_script() {
        // Only the qualification fixture releases this finite, ordered source
        // after the host has opened admission. No pre-open attempts are lost.
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!stopping_.load(std::memory_order_acquire) &&
               !std::filesystem::exists(script_release_path_)) {
            if (std::chrono::steady_clock::now() >= limit) {
                return Status(StatusCode::DeadlineExceeded, {});
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        for (std::uint64_t event = 1;
             event <= record_limit_ && !stopping_.load(std::memory_order_acquire); ++event) {
            if (script_per_record_) {
                const auto ready = script_release_path_ + "." + std::to_string(event);
                const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                while (!stopping_.load(std::memory_order_acquire) &&
                       !std::filesystem::exists(ready)) {
                    if (std::chrono::steady_clock::now() >= until) {
                        return Status(StatusCode::DeadlineExceeded, {});
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                if (stopping_.load(std::memory_order_acquire)) {
                    break;
                }
            }
            const auto& stream = streams_[(event - 1) % streams_.size()];
            fill_payload(event);
            acquisition::RecordAttempt attempt{};
            attempt.header.struct_size = sizeof(attempt);
            attempt.stream_id = stream.id;
            attempt.descriptor_id = stream.descriptor_id;
            attempt.payload = {payload_.data(), static_cast<std::uint32_t>(payload_.size())};
            const auto disposition = callbacks_.submit_record(attempt);
            std::fill(payload_.begin(), payload_.end(), 0xee);
            if (disposition != RODAQ_SUBMIT_ACCEPTED) {
                return Status(StatusCode::DataLoss, "Scripted source record rejected");
            }
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait_for(lock, std::chrono::microseconds(period_us_), [&] {
                return stopping_.load(std::memory_order_acquire);
            });
        }
        return {};
    }

    Result<void> produce() {
        if (mode_ == "scripted") {
            return produce_script();
        }
        if (mode_ == "terminal_event") {
            return Status(StatusCode::Unavailable, {});
        }
        if (mode_ == "silent") {
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait(lock, [&] { return stopping_.load(std::memory_order_acquire); });
        }
        for (std::uint64_t sequence = 1; !stopping_.load(std::memory_order_acquire); ++sequence) {
            if (record_limit_ != 0 && sequence > record_limit_) {
                break;
            }
            for (auto& stream : streams_) {
                if (stopping_.load(std::memory_order_acquire)) {
                    break;
                }
                if (stream.descriptor_id == 0) {
                    auto bound = bind_descriptor(stream);
                    if (!bound.ok()) {
                        // A host fence can invalidate the binding while quiesce
                        // waits for this callback. No source fault occurred.
                        if (bound.status().code() == StatusCode::InvalidState &&
                            stopping_.load(std::memory_order_acquire)) {
                            return {};
                        }
                        if (bound.status().code() == StatusCode::Unavailable) {
                            continue;
                        }
                        return bound.status();
                    }
                    report(RODAQ_ACQUISITION_EVENT_STREAM_READY, StatusCode::Ok, stream.id);
                }
                if (schema_change_after_ != 0 && sequence == schema_change_after_ + 1) {
                    // Bind-once contract: incompatible schema change fails closed.
                    report(RODAQ_ACQUISITION_EVENT_STREAM_UNAVAILABLE, StatusCode::Ok, stream.id);
                    return Status(StatusCode::Conflict, "Incompatible runtime schema change");
                }
                if (stopping_.load(std::memory_order_acquire)) {
                    break;
                }
                emit(stream, sequence);
            }
            if (sequence == std::numeric_limits<std::uint64_t>::max()) {
                return Status(StatusCode::ResourceExhausted, {});
            }
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait_for(lock, std::chrono::microseconds(period_us_), [&] {
                return stopping_.load(std::memory_order_acquire);
            });
        }
        return {};
    }

    void run() noexcept {
        try {
            auto produced = produce();
            if (!produced.ok()) {
                report(RODAQ_ACQUISITION_EVENT_TERMINAL_FAILURE, produced.status().code());
            }
        } catch (...) {
            report(RODAQ_ACQUISITION_EVENT_TERMINAL_FAILURE, StatusCode::Internal);
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            done_ = true;
        }
        changed_.notify_all();
    }

    acquisition::Callbacks callbacks_;
    std::vector<Stream> streams_;
    std::vector<std::uint8_t> payload_;
    std::string mode_{"normal"};
    std::string script_release_path_;
    bool script_per_record_{false};
    plugin::ApplicationLogger logger_;
    std::string profile_{"raw"};
    bool deferred_bind_{false};
    bool emit_empty_put_{false};
    bool hlc_publish_time_{false};
    bool hlc_unix_epoch_{false};
    std::uint64_t hlc_physical_ms_{0};
    std::uint64_t period_us_{1000};
    std::uint64_t record_limit_{0};
    std::uint64_t schema_change_after_{0};
    std::uint64_t delay_ms_{100};
    std::uint64_t filter_non_data_every_{0};
    std::mutex mutex_;
    std::condition_variable changed_;
    std::atomic<bool> stopping_{false};
    std::thread worker_;
    bool prepared_{false};
    bool started_{false};
    bool done_{true};
};

class FakeAcquisitionPlugin final : public plugin::PluginBase {
public:
    Result<void> configure(plugin::PluginSetup& setup) override {
        return backend_.configure(setup);
    }

    Result<void> shutdown(Deadline deadline) override { return backend_.shutdown(deadline); }

private:
    FakeAcquisition backend_;
};

}  // namespace
}  // namespace rodaq::fake_acquisition

RODAQ_DEFINE_PLUGIN(rodaq::fake_acquisition::FakeAcquisitionPlugin)
