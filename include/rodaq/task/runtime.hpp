#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <rodaq/task/types.hpp>
#include <rodaq/data/data_service.hpp>

namespace rodaq {

enum class SnapshotFreshness { NotObserved, Fresh, Stale };

enum class RecordRejectionReason {
    GateClosed,
    ObsoleteInstance,
    StaleDescriptor,
    DescriptorNotReady,
    InvalidRecord,
    RecordTooLarge,
    ResourceExhausted
};

struct RecordRejectionCount {
    RecordRejectionReason reason{RecordRejectionReason::InvalidRecord};
    std::uint64_t records{0};
};

struct SegmentOutputSnapshot {
    std::uint64_t segment_id{0};
    OutputSummary output;
    std::uint64_t buffered_bytes{0};
    std::uint64_t file_bytes{0};
    std::uint64_t seal_reserve_bytes{0};
    std::uint32_t file_count{0};
    std::uint32_t dir_count{0};
    bool seal_ready{false};
    bool has_output_data{false};
    StatusCode first_failure_status{StatusCode::Ok};
};

enum class CurrentOutputState { NoSegment, NotObserved, Unknown, Known };
enum class EndedOutputState { NoEndedSegment, Unknown, Known };

class CurrentSegmentOutput {
public:
    CurrentSegmentOutput() noexcept = default;
    RODAQ_API static CurrentSegmentOutput not_observed() noexcept;
    RODAQ_API static CurrentSegmentOutput unknown() noexcept;
    RODAQ_API static CurrentSegmentOutput observed(SegmentOutputSnapshot value);
    RODAQ_API CurrentOutputState state() const noexcept;
    RODAQ_API const SegmentOutputSnapshot* known_snapshot() const noexcept;

private:
    CurrentOutputState state_{CurrentOutputState::NoSegment};
    SegmentOutputSnapshot snapshot_;
};

class EndedSegmentOutput {
public:
    EndedSegmentOutput() noexcept = default;
    RODAQ_API static EndedSegmentOutput unknown() noexcept;
    RODAQ_API static EndedSegmentOutput observed(OutputSummary value);
    RODAQ_API EndedOutputState state() const noexcept;
    RODAQ_API const OutputSummary* known_summary() const noexcept;

private:
    EndedOutputState state_{EndedOutputState::NoEndedSegment};
    OutputSummary summary_;
};

enum class ReceivingState { NotObserved, Inactive, Active };

class StreamReceiveWindow {
public:
    StreamReceiveWindow() noexcept = default;
    RODAQ_API static StreamReceiveWindow from_delta(
        std::uint64_t records, std::uint64_t bytes, std::chrono::nanoseconds elapsed) noexcept;
    RODAQ_API ReceivingState state() const noexcept;
    // Preconditions: state() != ReceivingState::NotObserved.
    RODAQ_API double records_per_second() const noexcept;
    // Preconditions: state() != ReceivingState::NotObserved.
    RODAQ_API double logical_bytes_per_second() const noexcept;

private:
    ReceivingState state_{ReceivingState::NotObserved};
    double records_per_second_{0.0};
    double logical_bytes_per_second_{0.0};
};

enum class RateState { NotObserved, Unknown, Known };

class RateFacts {
public:
    RateFacts() noexcept = default;
    RODAQ_API static RateFacts unknown() noexcept;
    RODAQ_API static RateFacts from_sample(double per_second) noexcept;
    RODAQ_API RateState state() const noexcept;
    // Preconditions: state() == RateState::Known.
    RODAQ_API double per_second() const noexcept;

private:
    RateState state_{RateState::NotObserved};
    double per_second_{0.0};
};

struct StreamRuntimeFacts {
    bool entry_ready{false};
    bool source_ready{false};
    std::uint64_t active_sources{0};
    // Core COPY service boundary observations, including rejected attempts.
    // Native drops before this boundary remain separate acquisition evidence.
    std::uint64_t received_records{0};
    std::uint64_t received_logical_bytes{0};
    std::optional<WallTime> last_receive_at;
    StreamReceiveWindow receive_window;
    std::uint64_t accepted_records{0};
    std::vector<RecordRejectionCount> rejections;
    std::uint64_t native_dropped_records{0};
    std::uint64_t native_overflow_records{0};
    bool evidence_complete{true};
};

struct StreamRuntimeSnapshot {
    StreamId stream_id{0};
    std::string stream_key;
    std::string name;
    std::optional<StreamRuntimeFacts> facts;
};

struct PipelineRuntimeFacts {
    std::string instance_id;
    ControlGeneration control_generation{0};
    std::optional<StatusCode> prepare_status;
    bool admission_open{false};
    bool quiescent{false};
    StatusCode writer_failure{StatusCode::Ok};
    bool transport_ready{false};
    bool acquisition_terminal_failure{false};
    std::uint64_t accepted_records{0};
    std::uint64_t consumed_records{0};
    std::uint64_t known_unconsumed_records{0};
    std::uint64_t unknown_records{0};
    std::uint64_t pending_records{0};
    std::uint64_t queued_records{0};
    std::uint64_t queued_logical_bytes{0};
    std::uint32_t commit_items{0};
    std::uint64_t queue_high_water_records{0};
    std::uint64_t queue_high_water_bytes{0};
    std::optional<std::chrono::nanoseconds> queue_oldest_age;
    std::uint64_t consumed_logical_bytes{0};
    bool writer_progress_observed{false};
    std::uint64_t storage_physical_bytes{0};
    bool storage_physical_observed{false};
    std::uint64_t committed_physical_bytes{0};
    bool commit_progress_observed{true};
    std::optional<std::uint64_t> pending_commit_bytes;
    std::optional<WallTime> writer_last_progress_at;
    std::optional<WallTime> storage_last_progress_at;
    std::optional<WallTime> commit_last_progress_at;
    std::optional<DataId> last_committed_data_id;
    std::optional<std::chrono::nanoseconds> commit_lag;
    RateFacts consumed_logical_bytes_per_second;
    RateFacts storage_physical_bytes_per_second;
    RateFacts durable_bytes_per_second;
    CurrentSegmentOutput current_output;
    EndedSegmentOutput ended_output;
    std::uint64_t committed_data_count{0};
    DataImpact data_impact{DataImpact::None};
};

struct PipelineRuntimeSnapshot {
    PipelineId pipeline_id{0};
    bool required{false};
    std::optional<PipelineRuntimeFacts> facts;
    std::vector<StreamRuntimeSnapshot> streams;
};

// Immutable observations, never control authority. All rows are bounded by the
// accepted Task configuration. Missing facts differ from observed zero values.
struct TaskRuntimeSnapshot {
    TaskId task_id;
    std::string active_config_version;
    ControlGeneration control_generation{0};
    std::uint64_t snapshot_sequence{0};
    WallTime captured_at;
    SnapshotFreshness freshness{SnapshotFreshness::NotObserved};
    std::chrono::nanoseconds age{0};
    DataImpact data_impact{DataImpact::None};
    bool evidence_complete{true};
    std::vector<PipelineRuntimeSnapshot> pipelines;
    std::optional<std::chrono::nanoseconds> window;
    RateFacts accepted_records_per_second;
};

}  // namespace rodaq
