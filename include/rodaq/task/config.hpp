#pragma once

#include <rodaq/export.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <rodaq/result.hpp>

namespace rodaq {

using PipelineId = std::uint64_t;
using StreamId = std::uint64_t;
using ControlGeneration = std::uint64_t;

enum class ReadinessPolicy { EntryReady, SourceReady };
enum class RetentionMode { KeepAll, Rolling };
enum class SegmentMode { AutoRotation, BoundaryOnly };
enum class LimitKind { None, Duration, PhysicalBytes, Both };

// Immutable, self-validating set of segment/retention limits. A default value is
// LimitKind::None. Inactive values are stored as zero and carry no meaning;
// callers must consult kind()/enabled() before reading a value.
class LimitTargets {
public:
    LimitTargets() noexcept = default;

    RODAQ_API static Result<LimitTargets> duration(std::chrono::milliseconds value);
    RODAQ_API static Result<LimitTargets> physical_bytes(std::uint64_t value);
    RODAQ_API static Result<LimitTargets> both(
        std::chrono::milliseconds duration, std::uint64_t bytes);

    LimitKind kind() const noexcept { return kind_; }
    bool duration_enabled() const noexcept {
        return kind_ == LimitKind::Duration || kind_ == LimitKind::Both;
    }
    bool physical_bytes_enabled() const noexcept {
        return kind_ == LimitKind::PhysicalBytes || kind_ == LimitKind::Both;
    }
    std::chrono::milliseconds duration_value() const noexcept { return duration_; }
    std::uint64_t physical_bytes_value() const noexcept { return physical_bytes_; }

private:
    LimitKind kind_{LimitKind::None};
    std::chrono::milliseconds duration_{0};
    std::uint64_t physical_bytes_{0};
};

struct SegmentPolicy {
    SegmentMode mode{SegmentMode::AutoRotation};
    LimitTargets targets;
};

struct RetentionPolicy {
    RetentionMode mode{RetentionMode::KeepAll};
    LimitTargets targets;
};

struct PluginConfig {
    std::string plugin_id;
    std::string plugin_version;
    std::string json{"{}"};
};

struct StreamConfig {
    StreamId stream_id{0};  // Zero requests allocation during Create/Configure.
    std::string stream_key;
    std::string name;  // Empty represents the optional field's absence.
    ReadinessPolicy readiness_policy{ReadinessPolicy::EntryReady};
};

struct PipelineConfig {
    PipelineId pipeline_id{0};
    bool required{true};
    std::string resource_profile;
    std::string output_root;
    PluginConfig acquisition;
    PluginConfig storage;
    std::vector<StreamConfig> streams;
    SegmentPolicy segment_policy;
    RetentionPolicy retention_policy;
};

struct TaskConfig {
    std::string name;
    std::vector<PipelineConfig> pipelines;
};

// Parsing limits are resource bounds, not permission or installed-Plugin facts.
// TaskService revalidates against its Deployment before durable acceptance.
struct TaskConfigLimits {
    std::size_t max_config_bytes{1024 * 1024};
    std::size_t max_plugin_config_bytes{65536};
    std::size_t max_pipelines{8};
    std::size_t max_streams_per_pipeline{64};
    std::size_t max_json_depth{32};
};

RODAQ_API Result<TaskConfig> parse_task_config(
    std::string_view portable_json, const TaskConfigLimits& limits = {});
RODAQ_API Result<std::string> export_task_config(
    const TaskConfig& config, const TaskConfigLimits& limits = {});

}  // namespace rodaq
