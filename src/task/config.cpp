#include "config.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <new>
#include <string>
#include <string_view>
#include <utility>

#include <rodaq/plugin/abi.hpp>
#include <rodaq/plugin/version.hpp>

#include "../persistence/decimal.hpp"

namespace rodaq {
namespace {

using persistence::Json;

constexpr std::uint64_t kMaxJsSafeInteger = 9007199254740991ULL;
// floor(INT64_MAX / 1'000'000): the largest whole millisecond count whose
// conversion to nanoseconds still fits in int64.
constexpr std::uint64_t kMaxDurationMs = 9223372036854ULL;

struct InvalidConfig {
    Status status;
};

void require(bool condition, const char* message = nullptr) {
    if (!condition) {
        throw InvalidConfig{Status(StatusCode::InvalidArgument, message ? message : "")};
    }
}

template <typename Value>
Value take(Result<Value> result) {
    if (!result.ok()) {
        throw InvalidConfig{std::move(result).status()};
    }
    return std::move(result).value();
}

void fields(
    const Json& object, std::initializer_list<const char*> required,
    std::initializer_list<const char*> optional = {}) {
    require(object.is_object(), "Expected JSON object");
    std::size_t present = 0;
    for (const auto* name : optional) {
        present += object.contains(name) ? 1 : 0;
    }
    require(object.size() == required.size() + present, "Unexpected or missing JSON field");
    for (const auto* name : required) {
        require(object.contains(name), "Missing required JSON field");
    }
}

const std::string& req_string(const Json& object, const char* key) {
    const auto& value = object.at(key);
    require(value.is_string(), "Expected string field");
    return value.get_ref<const std::string&>();
}

bool valid_utf8(std::string_view value, std::size_t min_bytes, std::size_t max_bytes) {
    return value.size() >= min_bytes && value.size() <= max_bytes &&
           value.find('\0') == std::string_view::npos &&
           plugin::abi::utf8_prefix(value, value.size()) == value.size();
}

bool valid_visible_ascii(std::string_view value, std::size_t max_bytes) {
    return !value.empty() && value.size() <= max_bytes &&
           std::all_of(value.begin(), value.end(), [](unsigned char byte) {
               return byte >= 0x21 && byte <= 0x7e;
           });
}

struct RequiredLimit {
    bool enabled{false};
    std::uint64_t value{0};
};

// Reads a required limit key. JSON null is an explicit disable; any other value
// must be a lexically integer, strictly positive number within [1, max].
RequiredLimit required_limit(const Json& object, const char* key, std::uint64_t max) {
    require(object.contains(key), "Missing required limit field");
    const auto& value = object.at(key);
    if (value.is_null()) {
        return {};
    }
    // Rejects float (including 1.0 / 1e3 tokens), string, bool and array/object.
    require(value.is_number_integer(), "Expected positive integer or null");
    std::uint64_t parsed = 0;
    if (value.is_number_unsigned()) {
        parsed = value.get<std::uint64_t>();
    } else {
        const auto signed_value = value.get<std::int64_t>();
        require(signed_value > 0, "Limit must be positive");
        parsed = static_cast<std::uint64_t>(signed_value);
    }
    require(parsed > 0 && parsed <= max, "Limit out of range");
    return {true, parsed};
}

StreamId optional_id_field(const Json& object, const char* key) {
    if (!object.contains(key)) {
        return 0;
    }
    const auto& value = object.at(key);
    require(value.is_string(), "Identity field must be a positive decimal string");
    const auto parsed = take(persistence::unsigned_decimal(value.get_ref<const std::string&>()));
    require(parsed != 0, "Identity must be non-zero");
    return parsed;
}

LimitTargets parse_limit_targets(const Json& object) {
    const auto duration = required_limit(object, "max_duration_ms", kMaxDurationMs);
    const auto bytes = required_limit(object, "max_physical_bytes", kMaxJsSafeInteger);
    if (duration.enabled && bytes.enabled) {
        return take(LimitTargets::both(
            std::chrono::milliseconds{static_cast<std::int64_t>(duration.value)}, bytes.value));
    }
    if (duration.enabled) {
        return take(LimitTargets::duration(
            std::chrono::milliseconds{static_cast<std::int64_t>(duration.value)}));
    }
    if (bytes.enabled) {
        return take(LimitTargets::physical_bytes(bytes.value));
    }
    return LimitTargets{};
}

SegmentPolicy parse_segment_policy(const Json& object) {
    fields(object, {"mode", "max_duration_ms", "max_physical_bytes"});
    const auto& mode = req_string(object, "mode");
    SegmentPolicy policy;
    if (mode == "auto_rotation") {
        policy.mode = SegmentMode::AutoRotation;
    } else if (mode == "boundary_only") {
        policy.mode = SegmentMode::BoundaryOnly;
    } else {
        require(false, "Unknown segment_policy.mode");
    }
    policy.targets = parse_limit_targets(object);
    return policy;
}

RetentionPolicy parse_retention_policy(const Json& object) {
    fields(object, {"mode", "max_duration_ms", "max_physical_bytes"});
    const auto& mode = req_string(object, "mode");
    RetentionPolicy policy;
    if (mode == "keep_all") {
        policy.mode = RetentionMode::KeepAll;
    } else if (mode == "rolling") {
        policy.mode = RetentionMode::Rolling;
    } else {
        require(false, "Unknown retention_policy.mode");
    }
    policy.targets = parse_limit_targets(object);
    return policy;
}

void validate_limits(const TaskConfigLimits& limits) {
    require(
        limits.max_config_bytes > 0 && limits.max_config_bytes <= 16 * 1024 * 1024 &&
        limits.max_plugin_config_bytes > 0 && limits.max_plugin_config_bytes <= 4 * 1024 * 1024 &&
        limits.max_pipelines > 0 && limits.max_pipelines <= 64 &&
        limits.max_streams_per_pipeline > 0 && limits.max_streams_per_pipeline <= 1024 &&
        limits.max_json_depth >= 8 && limits.max_json_depth <= 64);
}

void validate_plugin_config(const PluginConfig& plugin, const TaskConfigLimits& limits) {
    require(plugin::abi::valid_identifier(plugin.plugin_id), "Invalid plugin_id");
    require(plugin.plugin_version.size() <= 128, "Invalid plugin_version");
    take(plugin::validate_plugin_version(plugin.plugin_version));
    require(
        !plugin.json.empty() && plugin.json.size() <= limits.max_plugin_config_bytes,
        "Plugin config size out of bounds");
    const auto parsed = take(persistence::parse_json(
        plugin.json, {limits.max_plugin_config_bytes, limits.max_json_depth}));
    require(parsed.is_object(), "Plugin config must be a JSON object");
}

bool valid_limit_kind(LimitKind kind) noexcept {
    return kind == LimitKind::None || kind == LimitKind::Duration ||
           kind == LimitKind::PhysicalBytes || kind == LimitKind::Both;
}

void validate_policies(const PipelineConfig& pipeline) {
    // Segment policy: AutoRotation needs at least one target; BoundaryOnly has none.
    require(
        pipeline.segment_policy.mode == SegmentMode::AutoRotation ||
        pipeline.segment_policy.mode == SegmentMode::BoundaryOnly);
    require(valid_limit_kind(pipeline.segment_policy.targets.kind()));
    if (pipeline.segment_policy.mode == SegmentMode::BoundaryOnly) {
        require(
            pipeline.segment_policy.targets.kind() == LimitKind::None,
            "boundary_only segment policy forbids duration/physical targets");
    } else {
        require(
            pipeline.segment_policy.targets.kind() != LimitKind::None,
            "auto_rotation segment policy requires a target");
    }
    // Retention policy: KeepAll has no targets; Rolling needs at least one.
    require(
        pipeline.retention_policy.mode == RetentionMode::KeepAll ||
        pipeline.retention_policy.mode == RetentionMode::Rolling);
    require(valid_limit_kind(pipeline.retention_policy.targets.kind()));
    if (pipeline.retention_policy.mode == RetentionMode::KeepAll) {
        require(
            pipeline.retention_policy.targets.kind() == LimitKind::None,
            "keep_all retention forbids duration/physical targets");
    } else {
        require(
            pipeline.retention_policy.targets.kind() != LimitKind::None,
            "rolling retention requires a target");
    }
}

void validate_config_impl(
    const TaskConfig& config, const TaskConfigLimits& limits, bool require_ids) {
    validate_limits(limits);
    if (!config.name.empty()) {
        require(valid_utf8(config.name, 1, 128), "Invalid task name");
    }
    require(
        !config.pipelines.empty() && config.pipelines.size() <= limits.max_pipelines,
        "Invalid pipeline count");
    std::vector<PipelineId> seen_pipelines;
    std::vector<StreamId> seen_streams;
    for (const auto& pipeline : config.pipelines) {
        if (require_ids) {
            require(pipeline.pipeline_id != 0, "Missing pipeline_id");
        }
        if (pipeline.pipeline_id != 0) {
            require(
                std::find(seen_pipelines.begin(), seen_pipelines.end(), pipeline.pipeline_id) ==
                    seen_pipelines.end(),
                "Duplicate pipeline_id");
            seen_pipelines.push_back(pipeline.pipeline_id);
        }
        require(valid_visible_ascii(pipeline.resource_profile, 128), "Invalid resource_profile");
        require(valid_visible_ascii(pipeline.output_root, 128), "Invalid output_root");
        validate_plugin_config(pipeline.acquisition, limits);
        validate_plugin_config(pipeline.storage, limits);
        validate_policies(pipeline);
        require(
            !pipeline.streams.empty() && pipeline.streams.size() <= limits.max_streams_per_pipeline,
            "Invalid stream count");
        std::vector<std::string_view> pipeline_stream_keys;
        for (const auto& stream : pipeline.streams) {
            if (require_ids) {
                require(stream.stream_id != 0, "Missing stream_id");
            }
            if (stream.stream_id != 0) {
                require(
                    std::find(seen_streams.begin(), seen_streams.end(), stream.stream_id) ==
                        seen_streams.end(),
                    "Duplicate stream_id");
                seen_streams.push_back(stream.stream_id);
            }
            require(valid_visible_ascii(stream.stream_key, 128), "Invalid stream_key");
            require(
                std::find(
                    pipeline_stream_keys.begin(), pipeline_stream_keys.end(), stream.stream_key) ==
                    pipeline_stream_keys.end(),
                "Duplicate stream_key in pipeline");
            pipeline_stream_keys.push_back(stream.stream_key);
            if (!stream.name.empty()) {
                require(valid_utf8(stream.name, 1, 128), "Invalid stream name");
            }
            require(
                stream.readiness_policy == ReadinessPolicy::EntryReady ||
                stream.readiness_policy == ReadinessPolicy::SourceReady);
        }
    }
}

Json encode_limit_targets(const LimitTargets& targets) {
    return Json{
        {"max_duration_ms",
         targets.duration_enabled() ? Json(targets.duration_value().count()) : Json(nullptr)},
        {"max_physical_bytes",
         targets.physical_bytes_enabled() ? Json(targets.physical_bytes_value()) : Json(nullptr)}};
}

Json encode_policies(const SegmentPolicy& policy) {
    auto out = encode_limit_targets(policy.targets);
    out["mode"] = policy.mode == SegmentMode::AutoRotation ? "auto_rotation" : "boundary_only";
    return out;
}

Json encode_policies(const RetentionPolicy& policy) {
    auto out = encode_limit_targets(policy.targets);
    out["mode"] = policy.mode == RetentionMode::KeepAll ? "keep_all" : "rolling";
    return out;
}

Json to_json(const TaskConfig& config, const TaskConfigLimits& limits, bool require_ids) {
    Json pipelines = Json::array();
    for (const auto& pipeline : config.pipelines) {
        Json streams = Json::array();
        for (const auto& stream : pipeline.streams) {
            Json row{
                {"stream_key", stream.stream_key},
                {"readiness_policy", stream.readiness_policy == ReadinessPolicy::EntryReady
                                         ? "entry_ready"
                                         : "source_ready"}};
            if (require_ids) {
                row["stream_id"] = std::to_string(stream.stream_id);
            }
            if (!stream.name.empty()) {
                row["name"] = stream.name;
            }
            streams.push_back(std::move(row));
        }
        auto acq_cfg = take(persistence::parse_json(
            pipeline.acquisition.json, {limits.max_plugin_config_bytes, limits.max_json_depth}));
        auto stg_cfg = take(persistence::parse_json(
            pipeline.storage.json, {limits.max_plugin_config_bytes, limits.max_json_depth}));
        Json row{
            {"required", pipeline.required},
            {"resource_profile", pipeline.resource_profile},
            {"output_root", pipeline.output_root},
            {"acquisition",
             {{"plugin_id", pipeline.acquisition.plugin_id},
              {"plugin_version", pipeline.acquisition.plugin_version},
              {"config", std::move(acq_cfg)}}},
            {"storage",
             {{"plugin_id", pipeline.storage.plugin_id},
              {"plugin_version", pipeline.storage.plugin_version},
              {"config", std::move(stg_cfg)}}},
            {"streams", std::move(streams)},
            {"segment_policy", encode_policies(pipeline.segment_policy)},
            {"retention_policy", encode_policies(pipeline.retention_policy)}};
        if (require_ids) {
            row["pipeline_id"] = std::to_string(pipeline.pipeline_id);
        }
        pipelines.push_back(std::move(row));
    }
    Json root{{"format_version", "2.0"}, {"pipelines", std::move(pipelines)}};
    if (!config.name.empty()) {
        root["name"] = config.name;
    }
    return root;
}

PluginConfig parse_plugin_obj(const Json& obj, const TaskConfigLimits& limits) {
    fields(obj, {"plugin_id", "plugin_version", "config"});
    require(obj.at("config").is_object(), "Plugin config must be object");
    PluginConfig out;
    out.plugin_id = req_string(obj, "plugin_id");
    out.plugin_version = req_string(obj, "plugin_version");
    out.json = obj.at("config").dump();
    require(out.json.size() <= limits.max_plugin_config_bytes, "Plugin config exceeds limit");
    return out;
}

bool equal_targets(const LimitTargets& left, const LimitTargets& right) noexcept {
    if (left.kind() != right.kind()) {
        return false;
    }
    if (left.duration_enabled() && left.duration_value() != right.duration_value()) {
        return false;
    }
    if (left.physical_bytes_enabled() &&
        left.physical_bytes_value() != right.physical_bytes_value()) {
        return false;
    }
    return true;
}

}  // namespace

Result<LimitTargets> LimitTargets::duration(std::chrono::milliseconds value) {
    if (value.count() <= 0 || static_cast<std::uint64_t>(value.count()) > kMaxDurationMs) {
        return Status(StatusCode::InvalidArgument, "Invalid duration limit");
    }
    LimitTargets targets;
    targets.kind_ = LimitKind::Duration;
    targets.duration_ = value;
    return targets;
}

Result<LimitTargets> LimitTargets::physical_bytes(std::uint64_t value) {
    if (value == 0 || value > kMaxJsSafeInteger) {
        return Status(StatusCode::InvalidArgument, "Invalid physical bytes limit");
    }
    LimitTargets targets;
    targets.kind_ = LimitKind::PhysicalBytes;
    targets.physical_bytes_ = value;
    return targets;
}

Result<LimitTargets> LimitTargets::both(std::chrono::milliseconds duration, std::uint64_t bytes) {
    if (duration.count() <= 0 || static_cast<std::uint64_t>(duration.count()) > kMaxDurationMs ||
        bytes == 0 || bytes > kMaxJsSafeInteger) {
        return Status(StatusCode::InvalidArgument, "Invalid duration/physical limit");
    }
    LimitTargets targets;
    targets.kind_ = LimitKind::Both;
    targets.duration_ = duration;
    targets.physical_bytes_ = bytes;
    return targets;
}

Result<TaskConfig> parse_task_config(
    std::string_view portable_json, const TaskConfigLimits& limits) {
    try {
        validate_limits(limits);
        const auto root = take(persistence::parse_json(
            portable_json, {limits.max_config_bytes, limits.max_json_depth}));
        fields(root, {"format_version", "pipelines"}, {"name"});
        if (req_string(root, "format_version") != "2.0") {
            return Status(StatusCode::InvalidArgument, "Unsupported TaskConfig format_version");
        }
        TaskConfig config;
        if (root.contains("name") && !root.at("name").is_null()) {
            config.name = req_string(root, "name");
            require(!config.name.empty(), "Task name must not be empty");
        }
        const auto& pipes = root.at("pipelines");
        require(pipes.is_array() && !pipes.empty() && pipes.size() <= limits.max_pipelines);
        config.pipelines.reserve(pipes.size());
        for (const auto& p : pipes) {
            fields(
                p,
                {"required", "resource_profile", "output_root", "acquisition", "storage", "streams",
                 "segment_policy", "retention_policy"},
                {"pipeline_id"});
            require(p.at("required").is_boolean(), "pipeline.required must be boolean");
            PipelineConfig pipe;
            pipe.pipeline_id = optional_id_field(p, "pipeline_id");
            pipe.required = p.at("required").get<bool>();
            pipe.resource_profile = req_string(p, "resource_profile");
            pipe.output_root = req_string(p, "output_root");
            pipe.acquisition = parse_plugin_obj(p.at("acquisition"), limits);
            pipe.storage = parse_plugin_obj(p.at("storage"), limits);
            pipe.segment_policy = parse_segment_policy(p.at("segment_policy"));
            pipe.retention_policy = parse_retention_policy(p.at("retention_policy"));

            const auto& streams = p.at("streams");
            require(
                streams.is_array() && !streams.empty() &&
                streams.size() <= limits.max_streams_per_pipeline);
            pipe.streams.reserve(streams.size());
            for (const auto& s : streams) {
                fields(s, {"stream_key", "readiness_policy"}, {"stream_id", "name"});
                StreamConfig stream;
                stream.stream_id = optional_id_field(s, "stream_id");
                stream.stream_key = req_string(s, "stream_key");
                if (s.contains("name") && !s.at("name").is_null()) {
                    stream.name = req_string(s, "name");
                    require(!stream.name.empty(), "Stream name must not be empty");
                }
                const auto& rp = req_string(s, "readiness_policy");
                if (rp == "entry_ready") {
                    stream.readiness_policy = ReadinessPolicy::EntryReady;
                } else if (rp == "source_ready") {
                    stream.readiness_policy = ReadinessPolicy::SourceReady;
                } else {
                    return Status(StatusCode::InvalidArgument, "Unknown readiness_policy");
                }
                pipe.streams.push_back(std::move(stream));
            }
            config.pipelines.push_back(std::move(pipe));
        }
        validate_config_impl(config, limits, false);
        return config;
    } catch (InvalidConfig& failure) {
        return std::move(failure.status);
    } catch (const Json::exception&) {
        return Status(StatusCode::InvalidArgument, "Invalid TaskConfig JSON");
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

namespace {
Result<std::string> encode_config(
    const TaskConfig& config, const TaskConfigLimits& limits, bool require_ids) {
    try {
        validate_config_impl(config, limits, require_ids);
        auto dumped = to_json(config, limits, require_ids).dump();
        if (dumped.size() > limits.max_config_bytes) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        return dumped;
    } catch (InvalidConfig& failure) {
        return std::move(failure.status);
    } catch (const Json::exception&) {
        return Status(StatusCode::InvalidArgument, {});
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}
}  // namespace

Result<std::string> export_task_config(const TaskConfig& config, const TaskConfigLimits& limits) {
    // Portable export: strips every Core-assigned pipeline/stream ID.
    return encode_config(config, limits, false);
}

namespace task {

Result<void> validate_task_config(
    const TaskConfig& config, const TaskConfigLimits& limits, bool require_ids) {
    try {
        validate_config_impl(config, limits, require_ids);
        return {};
    } catch (InvalidConfig& failure) {
        return std::move(failure.status);
    } catch (const Json::exception&) {
        return Status(StatusCode::InvalidArgument, {});
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<std::string> encode_id_complete_config(
    const TaskConfig& config, const TaskConfigLimits& limits) {
    // ID-complete persistence/active-document encoding; never a second schema.
    return encode_config(config, limits, true);
}

bool equal_task_config(const TaskConfig& left, const TaskConfig& right) noexcept {
    if (left.name != right.name || left.pipelines.size() != right.pipelines.size()) {
        return false;
    }
    for (std::size_t i = 0; i < left.pipelines.size(); ++i) {
        const auto& a = left.pipelines[i];
        const auto& b = right.pipelines[i];
        if (a.pipeline_id != b.pipeline_id || a.required != b.required ||
            a.resource_profile != b.resource_profile || a.output_root != b.output_root ||
            a.acquisition.plugin_id != b.acquisition.plugin_id ||
            a.acquisition.plugin_version != b.acquisition.plugin_version ||
            a.acquisition.json != b.acquisition.json ||
            a.storage.plugin_id != b.storage.plugin_id ||
            a.storage.plugin_version != b.storage.plugin_version ||
            a.storage.json != b.storage.json || a.segment_policy.mode != b.segment_policy.mode ||
            !equal_targets(a.segment_policy.targets, b.segment_policy.targets) ||
            a.retention_policy.mode != b.retention_policy.mode ||
            !equal_targets(a.retention_policy.targets, b.retention_policy.targets) ||
            a.streams.size() != b.streams.size()) {
            return false;
        }
        for (std::size_t j = 0; j < a.streams.size(); ++j) {
            const auto& sa = a.streams[j];
            const auto& sb = b.streams[j];
            if (sa.stream_id != sb.stream_id || sa.stream_key != sb.stream_key ||
                sa.name != sb.name || sa.readiness_policy != sb.readiness_policy) {
                return false;
            }
        }
    }
    return true;
}

}  // namespace task
}  // namespace rodaq
