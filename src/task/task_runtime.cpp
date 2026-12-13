#include "task_service_state.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <new>
#include <utility>

namespace rodaq::task {
namespace {

DataImpact combine(DataImpact left, DataImpact right) noexcept {
    return static_cast<DataImpact>(
        std::max(static_cast<unsigned>(left), static_cast<unsigned>(right)));
}

StreamRuntimeFacts stream_facts(
    const pipeline::StreamCallbackFacts& source, const pipeline::CallbackFacts& callbacks) {
    StreamRuntimeFacts result;
    result.entry_ready =
        callbacks.transport_ready && !callbacks.terminal_failure && source.descriptor_ready;
    result.source_ready = result.entry_ready && source.stream_ready;
    result.active_sources = result.source_ready ? 1 : 0;
    result.received_records = source.received_records;
    result.received_logical_bytes = source.received_logical_bytes;
    if (source.last_receive_realtime_ns) {
        result.last_receive_at =
            WallTime{std::chrono::nanoseconds{*source.last_receive_realtime_ns}};
    }
    result.accepted_records = source.submissions[RODAQ_SUBMIT_ACCEPTED];
    constexpr std::array<RecordRejectionReason, 7> reasons{
        RecordRejectionReason::GateClosed,       RecordRejectionReason::ObsoleteInstance,
        RecordRejectionReason::StaleDescriptor,  RecordRejectionReason::DescriptorNotReady,
        RecordRejectionReason::InvalidRecord,    RecordRejectionReason::RecordTooLarge,
        RecordRejectionReason::ResourceExhausted};
    for (std::size_t i = 0; i < reasons.size(); ++i) {
        const auto count = source.submissions[RODAQ_SUBMIT_GATE_CLOSED + i];
        if (count != 0) {
            result.rejections.push_back({reasons[i], count});
        }
    }
    result.native_dropped_records = source.reported_counts[RODAQ_ACQUISITION_EVENT_DROPPED];
    result.native_overflow_records = source.reported_counts[RODAQ_ACQUISITION_EVENT_OVERFLOW];
    result.evidence_complete = source.evidence_complete && callbacks.evidence_complete;
    return result;
}

}  // namespace

Result<TaskRuntimeSnapshot> capture_task_runtime(
    const TaskEntry& entry, const TaskConfig& config, const TaskSnapshot& snapshot) {
    try {
        TaskRuntimeSnapshot result;
        result.task_id = snapshot.task_id;
        result.active_config_version = snapshot.active_config_version;
        result.control_generation = snapshot.control_generation;
        result.snapshot_sequence = snapshot.snapshot_sequence;
        result.captured_at = snapshot.captured_at;
        result.data_impact = snapshot.data_impact;

        std::vector<RunPipeline> observed;
        if (entry.execution) {
            std::lock_guard<std::mutex> lock(entry.execution->mutex);
            if (entry.execution->config_version == snapshot.active_config_version) {
                observed = entry.execution->pipelines;
            }
        }
        std::vector<pipeline::PipelineSnapshot> pipelines;
        pipelines.reserve(observed.size());
        for (const auto& selected : observed) {
            if (!selected.controller) {
                pipelines.push_back({});
                continue;
            }
            auto actual = selected.controller->snapshot();
            if (!actual.ok()) {
                return actual.status();
            }
            pipelines.push_back(std::move(actual.value()));
        }
        result.pipelines.reserve(config.pipelines.size());
        for (const auto& definition : config.pipelines) {
            PipelineRuntimeSnapshot row;
            row.pipeline_id = definition.pipeline_id;
            row.required = definition.required;
            row.streams.reserve(definition.streams.size());
            for (const auto& stream : definition.streams) {
                row.streams.push_back({stream.stream_id, stream.stream_key, stream.name, {}});
            }
            for (std::size_t at = 0; at < pipelines.size(); ++at) {
                if (!observed[at].controller) {
                    continue;
                }
                const auto& source = pipelines[at];
                if (source.identity.pipeline_id != definition.pipeline_id) {
                    continue;
                }
                auto callbacks = observed[at].controller->callback_facts();
                if (!callbacks.ok()) {
                    return callbacks.status();
                }
                PipelineRuntimeFacts facts;
                facts.instance_id = pipeline::to_string(source.identity.instance_id);
                facts.control_generation = source.identity.control_generation;
                facts.prepare_status = observed[at].prepare_status;
                facts.admission_open = source.gate.open && !source.gate.control_fence;
                facts.quiescent = source.quiescence.settled;
                facts.writer_failure = source.failure;
                facts.transport_ready =
                    callbacks.value().transport_ready && !source.quiescence.source_quiesced;
                facts.acquisition_terminal_failure = callbacks.value().terminal_failure;
                facts.accepted_records = source.records.accepted;
                facts.consumed_records = source.records.consumed;
                facts.known_unconsumed_records = source.records.known_unconsumed;
                facts.unknown_records = source.records.unknown;
                facts.pending_records = source.quiescence.unsettled_records;
                facts.committed_data_count = source.committed_data_count;
                facts.ended_output = source.ended_output;
                facts.current_output = source.current_output;
                facts.queued_records = source.queue.queued_records;
                facts.queued_logical_bytes = source.queue.queued_logical_bytes;
                facts.commit_items = source.quiescence.commit_inflight;
                facts.queue_high_water_records = source.queue.high_water_records;
                facts.queue_high_water_bytes = source.queue.high_water_logical_bytes;
                facts.queue_oldest_age = source.queue_oldest_age;
                facts.consumed_logical_bytes = source.records.logical_bytes;
                facts.writer_progress_observed = source.writer.available;
                facts.storage_physical_bytes = source.writer.physical_bytes;
                facts.storage_physical_observed = source.writer.physical_observed;
                facts.committed_physical_bytes = source.committed_bytes;
                facts.commit_progress_observed = source.commit_progress_observed;
                facts.pending_commit_bytes = source.pending_commit_bytes;
                facts.writer_last_progress_at = source.writer.writer_last_progress;
                facts.storage_last_progress_at = source.writer.storage_last_progress;
                facts.commit_last_progress_at = source.commit_last_progress;
                facts.last_committed_data_id = source.last_committed_data;
                facts.commit_lag = source.commit_lag;
                const bool output_failed =
                    facts.current_output.state() == CurrentOutputState::Unknown ||
                    source.ended_output.state() == EndedOutputState::Unknown ||
                    (facts.current_output.known_snapshot() &&
                     (facts.current_output.known_snapshot()->output.output_failures != 0 ||
                      facts.current_output.known_snapshot()->first_failure_status !=
                          StatusCode::Ok)) ||
                    (facts.ended_output.known_summary() &&
                     facts.ended_output.known_summary()->output_failures != 0);
                if (facts.unknown_records != 0 ||
                    (source.failure != StatusCode::Ok && source.records.accepted != 0 &&
                     !source.quiescence.segment_resources_settled)) {
                    facts.data_impact = DataImpact::PersistenceUnknown;
                } else if (
                    output_failed ||
                    (source.failure != StatusCode::Ok && facts.consumed_records != 0)) {
                    facts.data_impact = DataImpact::OutputFailure;
                } else if (facts.known_unconsumed_records != 0) {
                    facts.data_impact = DataImpact::AcceptedKnownUnconsumed;
                }
                for (auto& stream : row.streams) {
                    const auto found = std::find_if(
                        callbacks.value().streams.begin(), callbacks.value().streams.end(),
                        [&](const auto& item) { return item.stream_id == stream.stream_id; });
                    if (found != callbacks.value().streams.end()) {
                        stream.facts = stream_facts(*found, callbacks.value());
                        if (source.quiescence.source_quiesced) {
                            stream.facts->entry_ready = false;
                            stream.facts->source_ready = false;
                            stream.facts->active_sources = 0;
                        }
                        if (stream.facts->native_dropped_records != 0 ||
                            stream.facts->native_overflow_records != 0) {
                            facts.data_impact =
                                combine(facts.data_impact, DataImpact::PreAdmissionOnly);
                        }
                    }
                }
                result.evidence_complete = result.evidence_complete &&
                                           callbacks.value().evidence_complete &&
                                           source.ended_output.state() != EndedOutputState::Unknown;
                result.data_impact = combine(result.data_impact, facts.data_impact);
                row.facts = std::move(facts);
                result.freshness = SnapshotFreshness::Fresh;
                break;
            }
            result.pipelines.push_back(std::move(row));
        }
        return result;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    } catch (...) {
        return Status(StatusCode::Internal, "Runtime observation failed");
    }
}

void project_runtime_rates(PublishedTask& current, const PublishedTask* previous) noexcept {
    auto& next = current.runtime;
    next.accepted_records_per_second = RateFacts{};
    next.window.reset();
    for (auto& row : next.pipelines) {
        if (row.facts) {
            row.facts->consumed_logical_bytes_per_second = RateFacts{};
            row.facts->storage_physical_bytes_per_second = RateFacts{};
            row.facts->durable_bytes_per_second = RateFacts{};
        }
        for (auto& stream : row.streams) {
            if (stream.facts) {
                stream.facts->receive_window = StreamReceiveWindow{};
            }
        }
    }
    if (!previous || next.freshness != SnapshotFreshness::Fresh ||
        previous->runtime.freshness != SnapshotFreshness::Fresh ||
        next.active_config_version != previous->runtime.active_config_version ||
        next.control_generation != previous->runtime.control_generation ||
        next.pipelines.size() != previous->runtime.pipelines.size()) {
        return;
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        current.observed_at - previous->observed_at);
    if (elapsed <= std::chrono::nanoseconds::zero()) {
        return;
    }
    next.window = elapsed;
    const auto seconds = std::chrono::duration<long double>(elapsed).count();
    const auto rate = [seconds](std::uint64_t now, std::uint64_t before, bool observed) {
        if (!observed) {
            return RateFacts{};
        }
        return now < before ? RateFacts::unknown()
                            : RateFacts::from_sample(static_cast<double>((now - before) / seconds));
    };
    long double accepted = 0;
    bool complete = next.evidence_complete && previous->runtime.evidence_complete;
    for (std::size_t i = 0; i < next.pipelines.size(); ++i) {
        auto& row = next.pipelines[i];
        const auto& old = previous->runtime.pipelines[i];
        if (row.pipeline_id != old.pipeline_id || !row.facts || !old.facts ||
            row.facts->instance_id != old.facts->instance_id ||
            row.facts->control_generation != old.facts->control_generation ||
            row.streams.size() != old.streams.size()) {
            complete = false;
            continue;
        }
        if (row.facts->accepted_records < old.facts->accepted_records) {
            complete = false;
        } else {
            accepted += row.facts->accepted_records - old.facts->accepted_records;
        }
        row.facts->consumed_logical_bytes_per_second = rate(
            row.facts->consumed_logical_bytes, old.facts->consumed_logical_bytes,
            row.facts->writer_progress_observed && old.facts->writer_progress_observed);
        row.facts->storage_physical_bytes_per_second = rate(
            row.facts->storage_physical_bytes, old.facts->storage_physical_bytes,
            row.facts->storage_physical_observed && old.facts->storage_physical_observed);
        row.facts->durable_bytes_per_second = rate(
            row.facts->committed_physical_bytes, old.facts->committed_physical_bytes,
            row.facts->commit_progress_observed && old.facts->commit_progress_observed);
        for (std::size_t j = 0; j < row.streams.size(); ++j) {
            auto& stream = row.streams[j];
            const auto& before = old.streams[j];
            if (stream.stream_id != before.stream_id || !stream.facts || !before.facts ||
                !stream.facts->evidence_complete || !before.facts->evidence_complete ||
                stream.facts->received_records < before.facts->received_records ||
                stream.facts->received_logical_bytes < before.facts->received_logical_bytes) {
                complete = false;
                continue;
            }
            stream.facts->receive_window = StreamReceiveWindow::from_delta(
                stream.facts->received_records - before.facts->received_records,
                stream.facts->received_logical_bytes - before.facts->received_logical_bytes,
                elapsed);
            if (stream.facts->receive_window.state() == ReceivingState::NotObserved) {
                complete = false;
                next.evidence_complete = false;
            }
        }
    }
    next.accepted_records_per_second =
        complete ? RateFacts::from_sample(static_cast<double>(accepted / seconds))
                 : RateFacts::unknown();
}

Result<std::shared_ptr<const PublishedTask>> make_task_publication(
    const TaskEntry& entry, std::shared_ptr<const TaskConfig> config, std::uint64_t sequence,
    const PublishedTask* previous) {
    try {
        auto pub = std::make_shared<PublishedTask>();
        pub->config = config;
        pub->observed_at = std::chrono::steady_clock::now();
        auto& snap = pub->snapshot;
        snap.task_id = entry.id;
        snap.active_config_version = entry.metadata.active_config_version;
        snap.desired_state = entry.desired_state;
        snap.control_generation = entry.control_generation;
        snap.current_operation = entry.current_operation;
        snap.snapshot_sequence = sequence;
        snap.captured_at = control_wall_now();
        snap.name = config ? config->name : std::string{};
        snap.data_impact = entry.last_data_impact;
        if (entry.current_operation) {
            snap.data_impact = combine(snap.data_impact, entry.current_operation->data_impact);
        }
        if (entry.protected_state) {
            snap.execution_condition = ExecutionCondition::Protected;
        } else if (entry.execution) {
            snap.execution_condition = entry.execution->condition(entry.desired_state);
        } else if (
            entry.current_operation && entry.current_operation->state == OperationState::Failed &&
            entry.desired_state == DesiredState::Running) {
            snap.execution_condition = ExecutionCondition::Failed;
        } else {
            snap.execution_condition = ExecutionCondition::Idle;
        }
        if (config) {
            auto rt = capture_task_runtime(entry, *config, snap);
            if (rt.ok()) {
                pub->runtime = std::move(rt.value());
                snap.data_impact = combine(snap.data_impact, pub->runtime.data_impact);
                snap.freshness = pub->runtime.freshness;
            } else if (!previous) {
                return rt.status();
            } else if (previous->runtime.active_config_version == snap.active_config_version) {
                pub->runtime = previous->runtime;
                pub->runtime.freshness = SnapshotFreshness::Stale;
                pub->runtime.age += std::chrono::duration_cast<std::chrono::nanoseconds>(
                    pub->observed_at - previous->observed_at);
                snap.freshness = SnapshotFreshness::Stale;
            }
        }
        project_runtime_rates(*pub, previous);
        return std::shared_ptr<const PublishedTask>(std::move(pub));
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

}  // namespace rodaq::task
