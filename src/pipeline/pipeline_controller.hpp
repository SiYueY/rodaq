#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include <rodaq/plugin/instance.hpp>
#include <rodaq/plugin/library.hpp>
#include <rodaq/plugin/manager.hpp>

#include "../data/sealed_segment.hpp"
#include "../execution_lane.hpp"
#include "pipeline_writer.hpp"
#include "recording_instance.hpp"

namespace rodaq::pipeline {

struct PipelineOptions {
    RecordingIdentity identity;
    PipelineConfig definition;
    std::vector<StreamPreparation> streams;
    InstanceLimits limits;
    storage::PrepareConfig envelope{};
    std::uint64_t segment_reservation_bytes{64ull * 1024 * 1024};
    data::ManifestIdentity manifest;
    data::ManifestLimits manifest_limits;
    std::uint32_t max_prepared_descriptors{1024};
    std::shared_ptr<plugin::PluginManager> plugins;
    std::shared_ptr<ExecutionLane> writer_lane;
    std::shared_ptr<data::ManagedVolume> volume;
    std::shared_ptr<data::VolumeCapacity> capacity;
    ReceiveClock receive_clock{&time::sample_clocks};
    // Volume/space accounting clock; defaults to the same monotonic domain.
    ReceiveClock capacity_clock{&time::sample_clocks};
    std::chrono::nanoseconds native_timeout{std::chrono::seconds{5}};
};

struct PreparedPipeline {
    PipelineId pipeline_id{0};
    InstanceId instance_id;
    ControlGeneration control_generation{0};
    std::uint64_t prepared_monotonic{0};
};

struct OpenAuthorization {
    TaskId task_id;
    PipelineId pipeline_id{0};
    InstanceId instance_id;
    ControlGeneration control_generation{0};
    std::uint64_t prepared_monotonic{0};
    std::uint64_t opened_monotonic{0};
    std::uint64_t recording_base{0};
};

struct PipelineQuiescence {
    bool gate_closed{false};
    bool control_fenced{false};
    bool source_quiesced{false};
    bool storage_closed{false};
    bool segment_resources_settled{false};
    std::uint32_t control_inflight{0};
    std::uint32_t writer_inflight{0};
    std::uint32_t callbacks{0};
    std::uint64_t queued_records{0};
    std::uint64_t unsettled_records{0};
    std::uint64_t buffered_records{0};
    std::uint32_t unsettled_descriptors{0};
    std::uint32_t admission_candidates{0};
    std::uint32_t commit_inflight{0};
    bool settled{false};
};

struct PipelineSnapshot {
    RecordingIdentity identity;
    GateSnapshot gate;
    SegmentMetadataSnapshot records;
    RecordQueueSnapshot queue;
    PipelineQuiescence quiescence;
    bool prepared{false};
    bool configuration_rejected{false};
    StatusCode failure{StatusCode::Ok};
    std::uint64_t segment_id{0};
    std::uint64_t data_work_id{0};
    std::uint64_t successor_segment_id{0};
    std::uint64_t segment_started_monotonic{0};
    SegmentCapacitySnapshot capacity;
    WriterProgress writer;
    std::uint64_t committed_bytes{0};
    bool commit_progress_observed{true};
    std::optional<std::uint64_t> pending_commit_bytes;
    std::optional<DataId> last_committed_data;
    std::optional<WallTime> commit_last_progress;
    std::optional<std::chrono::nanoseconds> commit_lag;
    std::optional<std::chrono::nanoseconds> queue_oldest_age;
    // Storage output facts remain a separate fact family from input settlement.
    std::optional<OutputSummary> current_output;
    StatusCode current_first_failure{StatusCode::Ok};
    bool current_output_known{false};
    std::uint64_t current_file_bytes{0};
    std::uint64_t current_seal_reserve_bytes{0};
    std::uint64_t current_buffered_bytes{0};
    std::uint32_t current_file_count{0};
    std::uint32_t current_dir_count{0};
    bool current_seal_ready{false};
    bool current_has_output_data{false};
    std::optional<OutputSummary> ended_output;
    bool ended_output_unknown{false};
    std::uint64_t committed_data_count{0};
};

class PipelineController {
public:
    static Result<std::shared_ptr<PipelineController>> create(PipelineOptions options);
    PipelineController(const PipelineController&) = delete;
    PipelineController& operator=(const PipelineController&) = delete;
    ~PipelineController() noexcept;

    Result<PreparedPipeline> prepare(plugin::Deadline deadline);
    GateOpenResult open_admission(const OpenAuthorization& authorization);
    Result<void> establish_control_fence(std::optional<std::uint64_t> monotonic_ns = {}) noexcept;
    Result<std::optional<std::uint64_t>> recording_time_boundary() const;
    Result<GateSnapshot> close_admission(ControlGeneration generation);
    Result<std::optional<data::SealedSegment>> drain(plugin::Deadline deadline);
    // Close-path drain may have to cut a hard-full Segment before all accepted
    // input is settled. allocate_segment_id supplies the successor identity.
    Result<std::optional<data::SealedSegment>> drain(
        plugin::Deadline deadline, storage::SealReason reason,
        std::function<Result<std::uint64_t>()> allocate_segment_id);
    enum class RotationTrigger { Explicit, Scheduled };
    Result<std::optional<data::SealedSegment>> rotate(
        std::uint64_t successor_segment_id, plugin::Deadline deadline,
        RotationTrigger trigger = RotationTrigger::Explicit);
    // Bounded idle opportunity: posts at most one output-facts health check to
    // the Writer lane. Never blocks observation and never waits on I/O.
    Result<void> maintenance();
    bool supports_boundary() const noexcept;
    bool input_cut_required() const noexcept;
    Result<ControlReservation> reserve_boundary_control();
    Result<void> publish_boundary(ControlReservation reservation, BoundaryControlItem command);
    Result<bool> rotation_due(std::uint64_t now_monotonic) const;
    Result<void> acknowledge_data(std::uint64_t work_id, std::uint64_t segment_id);
    Result<void> quiesce(plugin::Deadline deadline);
    Result<void> cleanup(plugin::Deadline deadline);
    Result<void> acknowledge_deleted(std::uint64_t work_id, std::uint64_t segment_id);
    Result<PipelineSnapshot> snapshot() const;
    Result<CallbackFacts> callback_facts() const;
    void begin_commit(std::uint64_t bytes);
    void observe_committed(const DataSummary& summary);
    bool matches_configuration(std::string_view config_version) const noexcept;

private:
    struct WriterDomain;
    struct State;
    explicit PipelineController(std::shared_ptr<State> state) noexcept;
    std::shared_ptr<State> state_;
};

}  // namespace rodaq::pipeline
