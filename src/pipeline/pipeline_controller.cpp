#include "pipeline_controller.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <rodaq/acquisition/interface.hpp>

#include "../work_id.hpp"
#include "pipeline_controller_state.hpp"

namespace rodaq::pipeline {
namespace {

Result<void> abort_unopened_segment(
    const std::shared_ptr<RecordingSegment>& segment,
    const std::shared_ptr<data::ManagedVolume>& volume) {
    segment->close_admission();
    auto verified = volume->verify();
    if (!verified.ok()) {
        return verified.status();
    }
    std::error_code error;
    const auto actual = std::filesystem::symlink_status(
        volume->data_directory() / (std::to_string(segment->metadata.segment_id()) + ".tmp"),
        error);
    if ((error && error != std::errc::no_such_file_or_directory) ||
        actual.type() != std::filesystem::file_type::not_found) {
        return Status(StatusCode::DataLoss, {});
    }
    return segment->settle_aborted_after_cleanup();
}

}  // namespace

std::uint64_t effective_segment_reservation(const PipelineOptions& options) noexcept {
    constexpr auto kMax = std::numeric_limits<std::uint64_t>::max();
    const auto envelope_sum =
        options.manifest_limits.max_bytes > kMax - options.envelope.max_segment_file_bytes
            ? kMax
            : options.envelope.max_segment_file_bytes + options.manifest_limits.max_bytes;
    return std::min(options.segment_reservation_bytes, envelope_sum);
}

PipelineController::PipelineController(std::shared_ptr<State> state) noexcept
: state_(std::move(state)) {}

bool PipelineController::matches_configuration(std::string_view config_version) const noexcept {
    std::lock_guard<std::mutex> lock(state_->open_mutex);
    return state_->options.manifest.config_version == config_version;
}

PipelineController::~PipelineController() noexcept {
    std::lock_guard<std::mutex> slots(state_->segments);
    if (state_->successor || state_->retained || state_->control.load() != 0 ||
        !state_->source_closed.load() || !state_->storage_closed.load() ||
        state_->data_work.load() != 0) {
        std::terminate();
    }
}

Result<std::shared_ptr<PipelineController>> PipelineController::create(PipelineOptions options) {
    if (!options.plugins || !options.writer_lane || !options.volume || !options.capacity ||
        !options.receive_clock || options.identity.pipeline_id != options.definition.pipeline_id ||
        options.definition.streams.size() != options.streams.size() ||
        options.envelope.max_segment_file_bytes == 0 ||
        options.segment_reservation_bytes < options.envelope.max_segment_file_bytes ||
        options.manifest_limits.max_bytes >
            options.segment_reservation_bytes - options.envelope.max_segment_file_bytes ||
        options.max_prepared_descriptors == 0 || options.max_prepared_descriptors > 65536 ||
        options.native_timeout <= std::chrono::nanoseconds::zero() ||
        options.native_timeout > std::chrono::hours{1}) {
        return Status(StatusCode::InvalidArgument, {});
    }
    const auto lane = options.writer_lane->snapshot();
    if (!lane.accepting || lane.worker_count != 1 ||
        lane.capacity < options.limits.callback_concurrency + 2ULL) {
        return Status(StatusCode::InvalidArgument, {});
    }
    try {
        auto state = std::make_shared<State>(std::move(options));
        state->output = std::make_shared<WriterDomain>();
        auto output = state->output;
        output->lane = state->options.writer_lane;
        output->timeout = state->options.native_timeout;
        auto pump = std::make_shared<WriterDomain::Pump>();
        pump->owner = output;
        output->pump = pump;
        state->pump = std::move(pump);
        std::weak_ptr<WriterDomain> weak = output;
        state->options.limits.native_timeout = state->options.native_timeout;
        auto instance = RecordingInstance::create(
            state->options.identity, std::move(state->options.streams), state->options.limits,
            state->options.receive_clock, [weak] {
                if (auto owner = weak.lock()) {
                    owner->wake();
                }
            });
        if (!instance.ok()) {
            return instance.status();
        }
        output->instance = std::move(instance.value());
        auto terminal = output->instance->queue.reserve_terminal_cut();
        if (!terminal.ok()) {
            return terminal.status();
        }
        state->terminal_cut.emplace(std::move(terminal.value()));
        state->policies.reserve(state->options.definition.streams.size());
        for (const auto& binding : output->instance->streams.bindings()) {
            const auto found = std::find_if(
                state->options.definition.streams.begin(), state->options.definition.streams.end(),
                [&](const auto& stream) { return stream.stream_id == binding.stream_id; });
            if (found == state->options.definition.streams.end() ||
                found->stream_key !=
                    std::string_view(binding.stream_key.data, binding.stream_key.size)) {
                return Status(StatusCode::InvalidArgument, {});
            }
            state->policies.push_back(found->readiness_policy);
        }
        return std::shared_ptr<PipelineController>(new PipelineController(std::move(state)));
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<PreparedPipeline> PipelineController::prepare(plugin::Deadline deadline) {
    PipelineControlCall call(state_->control);
    if (!call) {
        return Status(StatusCode::Conflict, {});
    }
    if (state_->prepare_attempted || state_->output->instance->gate.admission_fenced()) {
        return Status(StatusCode::InvalidState, {});
    }
    try {
        state_->prepare_attempted = true;
        auto& options = state_->options;
        auto output = state_->output;
        auto sample = options.receive_clock();
        if (!sample.ok()) {
            return sample.status();
        }
        auto capacity = options.capacity->admit_recording(sample.value().monotonic_ns);
        if (!capacity.ok()) {
            return capacity.status();
        }
        auto storage = options.plugins->load(
            options.definition.storage.plugin_id, options.definition.storage.plugin_version);
        if (!storage.ok()) {
            return storage.status();
        }
        state_->storage_library.emplace(std::move(storage.value()));
        auto created_storage =
            state_->storage_library->create_instance(options.definition.storage.json);
        if (!created_storage.ok()) {
            state_->configuration_rejected =
                created_storage.status().code() == StatusCode::InvalidArgument;
            return created_storage.status();
        }
        state_->storage_instance.emplace(std::move(created_storage.value()));
        state_->storage_closed = false;
        auto handle = state_->storage_instance->query<storage::Interface>();
        if (!handle.ok()) {
            return handle.status();
        }
        auto boundary = state_->storage_instance->query<storage::BoundaryInterface>();
        if (!boundary.ok() && boundary.status().code() != StatusCode::NotFound) {
            return boundary.status();
        }
        auto boundary_handle = std::make_shared<std::optional<storage::BoundaryHandle>>();
        if (boundary.ok()) {
            boundary_handle->emplace(std::move(boundary.value()));
        }
        std::weak_ptr<State> weak_state = state_;
        auto storage_handle = std::make_shared<storage::Handle>(std::move(handle.value()));
        auto prepared = output->execute(
            output,
            [output, native = std::move(storage_handle), boundary_handle, weak_state,
             envelope = options.envelope, volume = options.volume, identity = options.identity,
             catalog = options.max_prepared_descriptors, deadline]() mutable {
                auto writer = PipelineWriter::prepare(
                    std::move(*native), envelope, volume, output->instance->gate,
                    identity.instance_id, catalog, deadline);
                if (!writer.ok()) {
                    return Result<void>(writer.status());
                }
                if (*boundary_handle) {
                    writer.value()->install_boundary(std::move(**boundary_handle));
                    writer.value()->install_boundary_dispatch(
                        [weak_state](
                            const BoundaryControlItem& command) -> Result<BoundaryControlOutcome> {
                            auto owner = weak_state.lock();
                            if (!owner) {
                                return Status(StatusCode::InvalidState, {});
                            }
                            return owner->dispatch_boundary(command);
                        });
                }
                output->writer = std::move(writer.value());
                return Result<void>{};
            });
        if (!prepared.ok()) {
            return prepared.status();
        }
        auto acquisition = options.plugins->load(
            options.definition.acquisition.plugin_id,
            options.definition.acquisition.plugin_version);
        if (!acquisition.ok()) {
            return acquisition.status();
        }
        state_->acquisition_library.emplace(std::move(acquisition.value()));
        auto identity = options.manifest;
        identity.acquisition = state_->acquisition_library->info();
        identity.storage = state_->storage_library->info();
        identity.playback_anchor = output->instance->playback_anchor();
        identity.volume_id = options.volume->identity();
        if (!(identity.task_id == options.identity.task_id) ||
            identity.pipeline_id != options.identity.pipeline_id ||
            identity.instance_id != to_string(options.identity.instance_id) ||
            identity.control_generation != options.identity.control_generation) {
            return Status(StatusCode::InvalidArgument, {});
        }
        std::vector<StreamId> streams;
        for (const auto& binding : output->instance->streams.bindings()) {
            streams.push_back(binding.stream_id);
        }
        if (output->instance->gate.admission_fenced()) {
            return Status(StatusCode::Conflict, {});
        }
        // E04-01: Prepare reserves no Volume capacity and creates no physical
        // Segment. The first consumable Record (or BEGIN) acquires the segment
        // reservation + commit credit and opens Storage on demand.
        options.manifest = std::move(identity);
        output->acquire_segment =
            [weak_state,
             streams = std::move(streams)]() -> Result<std::shared_ptr<RecordingSegment>> {
            auto owner = weak_state.lock();
            if (!owner) {
                return Status(StatusCode::InvalidState, {});
            }
            auto& opts = owner->options;
            auto clock_sample = opts.capacity_clock();
            if (!clock_sample.ok()) {
                return clock_sample.status();
            }
            data::ManifestIdentity next;
            bool needs_identity = false;
            {
                std::lock_guard<std::mutex> lock(owner->segments);
                needs_identity = owner->current_finalized;
                if (owner->data_work.load() != 0 || owner->retained || owner->successor) {
                    return Status(StatusCode::Unavailable, {});
                }
                next = opts.manifest;
            }
            if (needs_identity) {
                if (next.segment_sequence == std::numeric_limits<std::uint64_t>::max()) {
                    return Status(StatusCode::ResourceExhausted, {});
                }
                auto id = opts.volume->allocate_segment_id();
                if (!id.ok()) {
                    return id.status();
                }
                next.segment_id = id.value();
                ++next.segment_sequence;
            }
            auto created = RecordingSegment::prepare(
                next, streams, opts.envelope, opts.manifest_limits, *opts.capacity,
                effective_segment_reservation(opts), clock_sample.value().monotonic_ns);
            if (!created.ok()) {
                return created.status();
            }
            {
                std::lock_guard<std::mutex> lock(owner->segments);
                opts.manifest.segment_id = next.segment_id;
                opts.manifest.segment_sequence = next.segment_sequence;
                owner->current_finalized = false;
                owner->data_handed_off = false;
                owner->data_settled = false;
                owner->empty_settled = false;
                owner->segment_started_at = clock_sample.value().monotonic_ns;
            }
            return created;
        };
        auto created_source =
            state_->acquisition_library->create_instance(options.definition.acquisition.json);
        if (!created_source.ok()) {
            state_->configuration_rejected =
                created_source.status().code() == StatusCode::InvalidArgument;
            return created_source.status();
        }
        state_->acquisition_instance.emplace(std::move(created_source.value()));
        state_->source_closed = false;
        state_->source_quiesced = false;
        auto source = state_->acquisition_instance->query<acquisition::Interface>();
        if (!source.ok()) {
            return source.status();
        }
        state_->acquisition.emplace(std::move(source.value()));
        const auto& bindings = output->instance->streams.bindings();
        const acquisition::PrepareConfig config{
            {sizeof(config)},
            bindings.data(),
            static_cast<std::uint32_t>(bindings.size()),
            options.limits.callback_concurrency};
        const auto callbacks = output->instance->callbacks_table(deadline);
        auto result = state_->acquisition->prepare(config, callbacks, deadline);
        if (!result.ok()) {
            return result.status();
        }
        result = state_->acquisition->start(deadline);
        if (!result.ok()) {
            return result.status();
        }
        result = output->instance->wait_ready(state_->policies, deadline);
        if (!result.ok()) {
            return result.status();
        }
        sample = options.receive_clock();
        if (!sample.ok()) {
            return sample.status();
        }
        state_->prepared_at = sample.value().monotonic_ns;
        state_->prepared = true;
        return PreparedPipeline{
            options.identity.pipeline_id, options.identity.instance_id,
            options.identity.control_generation, sample.value().monotonic_ns};
    } catch (const std::bad_alloc&) {
        (void)state_->output->instance->establish_control_fence();
        return Status(StatusCode::ResourceExhausted, {});
    }
}

GateOpenResult PipelineController::open_admission(const OpenAuthorization& authorization) {
    std::lock_guard<std::mutex> lock(state_->open_mutex);
    const auto& identity = state_->options.identity;
    if (!state_->prepared.load() || !(authorization.task_id == identity.task_id) ||
        authorization.pipeline_id != identity.pipeline_id ||
        !(authorization.instance_id == identity.instance_id) ||
        authorization.control_generation != identity.control_generation ||
        authorization.prepared_monotonic != state_->prepared_at.load() ||
        authorization.opened_monotonic < authorization.prepared_monotonic) {
        return GateOpenResult::Obsolete;
    }
    if (state_->opened) {
        if (state_->opened_at != authorization.opened_monotonic ||
            state_->recording_base != authorization.recording_base) {
            return GateOpenResult::Obsolete;
        }
        return state_->output->instance->gate.open_admission(
            identity.instance_id, identity.control_generation);
    }
    if (!state_->options.capacity->admit_recording(authorization.opened_monotonic).ok()) {
        return GateOpenResult::Obsolete;
    }
    if (!state_->output->instance->ready(state_->policies)) {
        return GateOpenResult::Obsolete;
    }
    auto timeline = state_->output->instance->freeze_open_timeline(
        authorization.opened_monotonic, authorization.recording_base);
    if (!timeline.ok()) {
        return GateOpenResult::Obsolete;
    }
    const auto result = state_->output->instance->gate.open_admission(
        identity.instance_id, identity.control_generation);
    if (result == GateOpenResult::Opened && !state_->opened) {
        state_->opened = true;
        state_->opened_at = authorization.opened_monotonic;
        state_->segment_started_at = authorization.opened_monotonic;
        state_->recording_base = authorization.recording_base;
    }
    return result;
}

Result<void> PipelineController::establish_control_fence(
    std::optional<std::uint64_t> monotonic_ns) noexcept {
    return state_->output->instance->establish_control_fence(monotonic_ns);
}

Result<std::optional<std::uint64_t>> PipelineController::recording_time_boundary() const {
    return state_->output->instance->recording_time_boundary();
}

Result<GateSnapshot> PipelineController::close_admission(
    ControlGeneration generation, storage::SealReason reason) {
    auto& instance = *state_->output->instance;
    auto advanced = instance.gate.advance_authority(instance.identity.instance_id, generation);
    if (!advanced.ok()) {
        return advanced.status();
    }
    (void)instance.establish_control_fence();
    auto closed = instance.gate.close_and_lock(instance.identity.instance_id);
    if (!closed.ok()) {
        return closed.status();
    }
    const auto frozen = closed.value().first;
    if (state_->terminal_cut) {
        instance.queue.publish_terminal_cut(
            std::move(*state_->terminal_cut),
            DrainCutItem{reason, generation, frozen.accepted_records, {}});
        state_->terminal_cut.reset();
    }
    closed.value().second.unlock();
    state_->output->wake();
    std::shared_ptr<RecordingSegment> segment;
    std::shared_ptr<RecordingSegment> successor;
    {
        std::lock_guard<std::mutex> slots(state_->segments);
        segment = std::atomic_load(&state_->output->segment);
        successor = state_->successor;
    }
    if (segment) {
        segment->close_admission();
    }
    if (successor) {
        successor->close_admission();
    }
    return frozen;
}

Result<data::SealedSegment> build_sealed_segment(
    const std::shared_ptr<RecordingSegment>& segment, storage::SegmentSealResult seal,
    const storage::PrepareConfig& envelope, const data::ManifestLimits& manifest_limits,
    std::uint64_t work_id) {
    if (!segment || work_id == 0) {
        return Status(StatusCode::InvalidArgument, {});
    }
    try {
        std::vector<data::FileEvidence> evidence;
        evidence.reserve(seal.files.size());
        for (const auto& file : seal.files) {
            evidence.push_back({file.relative_path, file.physical_size});
        }
        OutputSummary output_summary{
            seal.final_output.unit_name, seal.final_output.output_units,
            seal.final_output.policy_unused, seal.final_output.output_failures};
        auto manifest = segment->metadata.capture_manifest(
            std::move(evidence), WallTime{}, std::move(output_summary));
        if (!manifest.ok()) {
            return Status(manifest.status().code(), "capture_manifest rejected Segment");
        }
        auto reservation = segment->handoff_sealed(seal.total_physical_bytes);
        if (!reservation.ok()) {
            return reservation.status();
        }
        return data::SealedSegment{work_id,          segment->metadata.segment_id(),
                                   segment->task_id, std::move(manifest.value()),
                                   std::move(seal),  envelope,
                                   manifest_limits,  std::move(reservation.value())};
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<std::optional<data::SealedSegment>> PipelineController::drain(plugin::Deadline deadline) {
    return drain(deadline, RODAQ_SEAL_REASON_STOP, {});
}

Result<std::optional<data::SealedSegment>> PipelineController::drain(
    plugin::Deadline deadline, storage::SealReason reason,
    std::function<Result<std::uint64_t>()> allocate_segment_id) {
    PipelineControlCall call(state_->control);
    if (!call) {
        return Status(StatusCode::Conflict, {});
    }
    auto output = state_->output;
    if (!output->instance->gate.admission_fenced()) {
        return Status(StatusCode::InvalidState, {});
    }
    if (!state_->source_quiesced && state_->acquisition) {
        auto stopped = state_->acquisition->quiesce(deadline);
        if (!stopped.ok()) {
            return stopped.status();
        }
        state_->source_quiesced = true;
    }
    if (!state_->source_quiesced && !state_->source_closed) {
        return Status(StatusCode::InvalidState, {});
    }
    if (state_->successor) {
        auto rotated = state_->finish_rotation(deadline);
        if (!rotated.ok() || rotated.value().has_value()) {
            return rotated;
        }
        // An empty predecessor required no handoff. Continue draining the
        // promoted successor rather than reporting the entire drain complete.
    }
    {
        std::lock_guard<std::mutex> slots(state_->segments);
        if (state_->retained) {
            return Status(StatusCode::Conflict, {});
        }
    }
    if (state_->data_work.load() != 0) {
        return Status(StatusCode::Conflict, {});
    }
    auto idle = output->wait_idle(deadline);
    if (!idle.ok()) {
        return idle.status();
    }
    std::shared_ptr<RecordingSegment> segment;
    {
        std::lock_guard<std::mutex> slots(state_->segments);
        if (!state_->data_settled.load() || !state_->current_finalized) {
            segment = std::atomic_load(&output->segment);
        }
    }
    if (!segment) {
        const auto queue = output->instance->queue.snapshot();
        const bool pending_tail = output->writer && output->writer->has_pending_tail();
        if (state_->data_settled.load() && queue.queued_records == 0 &&
            queue.queued_controls == 0 && !queue.terminal_cut_queued && !pending_tail) {
            return std::optional<data::SealedSegment>{};
        }
        // No Segment was ever reserved for this instance. Terminate admitted
        // input as known-unconsumed; Storage cannot have consumed or sealed it.
        const auto recorded = output->failure.load();
        const auto termination = recorded == StatusCode::Ok ? StatusCode::InvalidState : recorded;
        UnsegmentedDiscard discarded;
        if (output->writer) {
            const auto capacity = output->instance->queue.snapshot().capacity;
            std::optional<UnsegmentedDiscard> settled;
            auto executed = output->execute(output, [output, termination, capacity, &settled] {
                auto value = output->writer->discard_unsegmented(
                    output->instance->queue, termination, capacity);
                if (!value.ok()) {
                    return Result<void>(value.status());
                }
                settled.emplace(value.value());
                return Result<void>{};
            });
            if (!executed.ok()) {
                return executed.status();
            }
            if (!settled.has_value()) {
                return Status(StatusCode::Internal, {});
            }
            discarded = *settled;
        }
        state_->add_segmentless(discarded.records, discarded.bytes);
        state_->data_settled = true;
        state_->empty_settled = true;
        if (recorded != StatusCode::Ok) {
            return Status(recorded, "input terminated without a Segment");
        }
        return std::optional<data::SealedSegment>{};
    }
    segment->close_admission();
    if (state_->data_handed_off) {
        return Status(StatusCode::Conflict, {});
    }

    auto abort_current = [&](const std::shared_ptr<RecordingSegment>& target) -> Result<void> {
        if (output->writer && output->writer->is_active(*target)) {
            return output->execute(output, [output, target, deadline] {
                return output->writer->abort_segment(target, deadline);
            });
        }
        return abort_unopened_segment(target, state_->options.volume);
    };

    for (;;) {
        const auto snap = output->instance->queue.snapshot();
        const bool pending_tail = output->writer && output->writer->has_pending_tail();
        if (!pending_tail && output->writer && output->writer->legal_cut_records() != 0 &&
            snap.queued_records == 0) {
            // A terminal/control-only suffix needs no new physical Segment.
            // Seal the native prefix first; the no-Segment path settles it later.
            break;
        }
        if (snap.queued_records == 0 && snap.queued_controls == 0 && !snap.terminal_cut_queued &&
            !pending_tail) {
            break;
        }
        std::optional<WriterStep> step;
        auto executed = output->execute(output, [output, segment, deadline, &step] {
            auto result =
                output->writer->write_available(output->instance->queue, segment, deadline);
            if (!result.ok()) {
                return Result<void>(result.status());
            }
            step.emplace(std::move(result.value()));
            return Result<void>{};
        });
        if (!executed.ok()) {
            return executed.status();
        }
        if (step->failure != StatusCode::Ok) {
            output->fail(step->failure);
            break;
        }
        if (step->segment_full || step->legal_boundary) {
            if (!allocate_segment_id) {
                auto sealed = state_->seal_without_successor(deadline, reason);
                output->fail(StatusCode::ResourceExhausted);
                return sealed;
            }
            auto next = allocate_segment_id();
            if (!next.ok()) {
                auto sealed = state_->seal_without_successor(deadline, reason);
                output->fail(next.status().code());
                return sealed;
            }
            auto advanced = state_->advance_full_segment(next.value(), deadline, reason);
            if (!advanced.ok()) {
                return advanced.status();
            }
            if (advanced.value().has_value()) {
                return advanced;
            }
            segment = std::atomic_load(&output->segment);
            if (!segment) {
                break;
            }
            continue;
        }
        const auto processed =
            static_cast<std::size_t>(step->consumed) + step->known_unconsumed + step->unknown;
        if (processed == 0 && !step->control_processed) {
            break;
        }
    }

    const auto writer_failure = output->failure.load();
    auto facts = segment->metadata.snapshot();
    const bool polluted = writer_failure != StatusCode::Ok || facts.unknown != 0 ||
                          facts.known_unconsumed != 0 || facts.pending_descriptors != 0 ||
                          facts.consumed != facts.accepted;
    if (polluted) {
        if (output->writer && output->writer->has_pending_tail()) {
            UnsegmentedDiscard discarded;
            auto settled = output->execute(output, [output, &discarded] {
                auto value = output->writer->discard_pending_tail();
                if (!value.ok()) {
                    return Result<void>(value.status());
                }
                discarded = value.value();
                return Result<void>{};
            });
            if (!settled.ok()) {
                return settled.status();
            }
            state_->add_segmentless(discarded.records, discarded.bytes);
        }
        auto aborted = abort_current(segment);
        if (!aborted.ok()) {
            return Status(
                aborted.status().code(),
                std::string("polluted abort failed: ") + std::string(aborted.status().message()));
        }
        // Nothing else in the closed FIFO was provided to Storage. It is
        // Instance-level KnownUnconsumed, not input charged to the failed
        // Segment's hard envelope.
        UnsegmentedDiscard discarded;
        if (output->writer) {
            auto settled = output->execute(output, [output, writer_failure, &discarded] {
                auto result = output->writer->discard_unsegmented(
                    output->instance->queue,
                    writer_failure == StatusCode::Ok ? StatusCode::DataLoss : writer_failure,
                    output->instance->queue.snapshot().capacity);
                if (!result.ok()) {
                    return Result<void>(result.status());
                }
                discarded = result.value();
                return Result<void>{};
            });
            if (!settled.ok()) {
                return settled.status();
            }
            state_->add_segmentless(discarded.records, discarded.bytes);
        }
        auto retire_status = state_->retire_segment(segment);
        if (!retire_status.ok()) {
            output->fail(retire_status.status().code());
            return retire_status.status();
        }
        std::atomic_store(&output->segment, std::shared_ptr<RecordingSegment>{});
        state_->data_work = 0;
        state_->data_settled = true;
        state_->empty_settled = true;
        const auto failure_code =
            facts.unknown != 0
                ? StatusCode::DataLoss
                : (writer_failure != StatusCode::Ok ? writer_failure : StatusCode::DataLoss);
        return Status(failure_code, "failed Segment was not published");
    }
    if (facts.accepted == 0 && !segment->effects_possible()) {
        auto aborted = abort_current(segment);
        if (!aborted.ok()) {
            return Status(aborted.status().code(), "empty abort failed");
        }
        auto retire_status = state_->retire_segment(segment);
        if (!retire_status.ok()) {
            output->fail(retire_status.status().code());
            return retire_status.status();
        }
        std::atomic_store(&output->segment, std::shared_ptr<RecordingSegment>{});
        state_->data_settled = true;
        state_->empty_settled = true;
        return std::optional<data::SealedSegment>{};
    }

    auto health = output->execute(
        output, [output, segment] { return output->writer->check_output_health(*segment); });
    if (!health.ok()) {
        auto aborted = abort_current(segment);
        if (!aborted.ok()) {
            return Status(aborted.status().code(), "health abort failed");
        }
        auto retire_status = state_->retire_segment(segment);
        if (!retire_status.ok()) {
            output->fail(retire_status.status().code());
            return retire_status.status();
        }
        std::atomic_store(&output->segment, std::shared_ptr<RecordingSegment>{});
        state_->data_work = 0;
        state_->data_settled = true;
        state_->empty_settled = true;
        return health.status();
    }
    auto id = next_work_id();
    if (!id.ok()) {
        return id.status();
    }
    {
        std::lock_guard<std::mutex> lock(state_->segments);
        state_->pending_commit_bytes.reset();
        state_->data_work = id.value();
    }
    std::optional<storage::SegmentSealResult> seal;
    auto sealed = output->execute(output, [output, segment, deadline, reason, &seal] {
        auto result = output->writer->seal(segment, deadline, reason);
        if (!result.ok()) {
            return Result<void>(result.status());
        }
        seal.emplace(std::move(result.value()));
        return Result<void>{};
    });
    if (!sealed.ok()) {
        auto aborted = abort_current(segment);
        if (!aborted.ok()) {
            return Status(aborted.status().code(), "seal abort failed");
        }
        auto retire_status = state_->retire_segment(segment);
        if (!retire_status.ok()) {
            output->fail(retire_status.status().code());
            return retire_status.status();
        }
        std::atomic_store(&output->segment, std::shared_ptr<RecordingSegment>{});
        state_->data_work = 0;
        state_->data_settled = true;
        state_->empty_settled = true;
        return sealed.status();
    }
    if (seal->final_output.output_units == 0) {
        // Storage confirmed a legal empty close. Discard staging and settle the
        // reservation without publishing an empty Data object.
        const bool valid_empty = seal->files.empty() && seal->total_physical_bytes == 0;
        auto settled = output->execute(
            output, [output, segment] { return output->writer->discard_closed_staging(segment); });
        if (!settled.ok()) {
            return settled.status();
        }
        auto retire_status = state_->retire_segment(segment);
        if (!retire_status.ok()) {
            output->fail(retire_status.status().code());
            return retire_status.status();
        }
        std::atomic_store(&output->segment, std::shared_ptr<RecordingSegment>{});
        state_->data_work = 0;
        state_->data_settled = true;
        state_->empty_settled = true;
        if (!valid_empty) {
            output->fail(StatusCode::DataLoss);
            return Status(StatusCode::DataLoss, "Seal reported output_units=0 with files");
        }
        return std::optional<data::SealedSegment>{};
    }
    // Validate and retire the final facts before transferring the move-only
    // reservation. A failed aggregate must not lose the staging owner.
    auto retire_status = state_->retire_segment(segment);
    if (!retire_status.ok()) {
        output->fail(retire_status.status().code());
        auto discarded = state_->reject_closed_segment(segment);
        return discarded.ok() ? retire_status.status() : discarded.status();
    }
    auto handoff = build_sealed_segment(
        segment, std::move(*seal), state_->options.envelope, state_->options.manifest_limits,
        id.value());
    if (!handoff.ok()) {
        output->fail(handoff.status().code());
        auto discarded = state_->reject_closed_segment(segment);
        return discarded.ok() ? handoff.status() : discarded.status();
    }
    state_->data_handed_off = true;
    return std::optional<data::SealedSegment>(std::move(handoff.value()));
}

bool PipelineController::input_cut_required() const noexcept {
    const auto& writer = state_->output->writer;
    return writer && (writer->has_pending_tail() || writer->hard_envelope_reached() ||
                      writer->legal_cut_records() != 0);
}

bool PipelineController::supports_boundary() const noexcept {
    return state_->prepared.load() && state_->output->writer &&
           state_->output->writer->supports_boundary();
}

Result<ControlReservation> PipelineController::reserve_boundary_control() {
    if (!supports_boundary()) {
        return Status(StatusCode::NotFound, "Storage Boundary interface unavailable");
    }
    return state_->output->instance->queue.reserve_control();
}

Result<void> PipelineController::publish_boundary(
    ControlReservation reservation, BoundaryControlItem command) {
    auto output = state_->output;
    if (!supports_boundary() || !command.reply || !command.publish) {
        return Status(StatusCode::InvalidArgument, {});
    }
    {
        const auto& identity = output->instance->identity;
        auto order =
            output->instance->gate.enter_control_order(identity.instance_id, command.generation);
        if (!order.ok()) {
            return order.status();
        }
        if (!output->instance->gate.ever_opened()) {
            return Status(StatusCode::InvalidState, {});
        }
        output->instance->queue.publish_control(std::move(reservation), std::move(command));
    }
    output->wake();
    return {};
}

Result<BoundaryControlOutcome> PipelineController::State::dispatch_boundary(
    const BoundaryControlItem& command) {
    // This method runs only on the existing Writer lane, after the FIFO has
    // settled its pending tail. No Task, Gate or Queue lock covers native I/O.
    const auto gate = output->instance->gate.snapshot();
    if (!gate.open || gate.control_fence || gate.authority_generation != command.generation) {
        return Status(StatusCode::InvalidState, {});
    }
    auto remaining = command.deadline.remaining();
    if (!remaining.ok() || remaining.value() == std::chrono::nanoseconds::zero()) {
        return remaining.ok() ? Status(StatusCode::DeadlineExceeded, {}) : remaining.status();
    }
    auto segment = std::atomic_load(&output->segment);
    if (!segment) {
        if (command.action != RODAQ_BOUNDARY_BEGIN_UNIT) {
            return Status(StatusCode::InvalidState, {});
        }
        auto acquired = output->acquire_segment();
        if (!acquired.ok()) {
            return acquired.status();
        }
        segment = std::move(acquired.value());
        std::atomic_store(&output->segment, segment);
    }
    const bool was_open = output->writer->is_active(*segment);
    auto applied = output->writer->apply_boundary(segment, command);
    if (!applied.ok()) {
        if (!was_open && !segment->effects_possible()) {
            auto settled = abort_unopened_segment(segment, options.volume);
            if (!settled.ok()) {
                output->fail(settled.status().code());
                return settled.status();
            }
            auto retired = retire_segment(segment);
            if (!retired.ok()) {
                output->fail(retired.status().code());
                return retired.status();
            }
            std::atomic_store(&output->segment, std::shared_ptr<RecordingSegment>{});
            empty_settled = true;
            data_settled = true;
        } else if (
            !was_open && command.action == RODAQ_BOUNDARY_BEGIN_UNIT &&
            applied.status().code() == StatusCode::InvalidState &&
            !output->writer->is_active(*segment)) {
            auto retired = retire_segment(segment);
            if (!retired.ok()) {
                output->fail(retired.status().code());
                return retired.status();
            }
            std::atomic_store(&output->segment, std::shared_ptr<RecordingSegment>{});
            empty_settled = true;
            data_settled = true;
        }
        return applied.status();
    }
    BoundaryControlOutcome outcome{applied.value(), {}};
    if (applied.value() == RODAQ_BOUNDARY_EFFECT_CONTINUED) {
        return outcome;
    }
    // The native effect authorizes this Segment's terminal action; it does not
    // itself prove successful cleanup, a legal Seal or Data Publication.
    segment->close_admission();
    if (applied.value() == RODAQ_BOUNDARY_EFFECT_ABORT_SEGMENT) {
        auto aborted = output->writer->abort_segment(segment, command.deadline);
        if (!aborted.ok()) {
            output->fail(aborted.status().code());
            return aborted.status();
        }
        auto retired = retire_segment(segment);
        if (!retired.ok()) {
            output->fail(retired.status().code());
            return retired.status();
        }
        std::atomic_store(&output->segment, std::shared_ptr<RecordingSegment>{});
        data_settled = true;
        empty_settled = true;
        return outcome;
    }
    auto id = next_work_id();
    if (!id.ok()) {
        output->fail(id.status().code());
        return id.status();
    }
    auto sealed = output->writer->seal(segment, command.deadline, RODAQ_SEAL_REASON_USER_BOUNDARY);
    if (!sealed.ok()) {
        output->fail(sealed.status().code());
        return sealed.status();
    }
    if (sealed->final_output.output_units == 0) {
        auto discarded = output->writer->discard_closed_staging(segment);
        if (!discarded.ok()) {
            output->fail(discarded.status().code());
            return discarded.status();
        }
        auto retired = retire_segment(segment);
        if (!retired.ok()) {
            output->fail(retired.status().code());
            return retired.status();
        }
        std::atomic_store(&output->segment, std::shared_ptr<RecordingSegment>{});
        data_settled = true;
        empty_settled = true;
        output->fail(StatusCode::DataLoss);
        return Status(StatusCode::DataLoss, "Boundary SEAL produced no publishable output");
    }
    auto retired = retire_segment(segment);
    if (!retired.ok()) {
        output->fail(retired.status().code());
        auto rejected = reject_closed_segment_on_writer(segment);
        return rejected.ok() ? retired.status() : rejected.status();
    }
    auto work = build_sealed_segment(
        segment, std::move(sealed.value()), options.envelope, options.manifest_limits, id.value());
    if (!work.ok()) {
        output->fail(work.status().code());
        auto rejected = reject_closed_segment_on_writer(segment);
        return rejected.ok() ? work.status() : rejected.status();
    }
    {
        std::lock_guard<std::mutex> lock(segments);
        data_work = id.value();
        data_handed_off = true;
    }
    // This callback is the existing bounded Data Commit authority, supplied at
    // admission. Its return must represent Publication, not enqueue acceptance.
    if (!command.publish) {
        output->fail(StatusCode::Internal);
        return Status(StatusCode::Internal, "Boundary publication owner missing");
    }
    auto published = command.publish(std::move(work.value()));
    if (!published.ok()) {
        output->fail(published.status().code());
        return published.status();
    }
    if (data_work.load() != 0 || !data_settled.load()) {
        output->fail(StatusCode::Internal);
        return Status(StatusCode::Internal, "Boundary publication has not settled its owner");
    }
    std::atomic_store(&output->segment, std::shared_ptr<RecordingSegment>{});
    outcome.committed_data = published.value();
    return outcome;
}

Result<void> PipelineController::acknowledge_data(std::uint64_t work_id, std::uint64_t segment_id) {
    std::shared_ptr<RotatedSegment> retired;
    std::unique_lock<std::mutex> slots(state_->segments);
    for (const auto& done : state_->acknowledged) {
        if (work_id != 0 && done.first == work_id && done.second == segment_id) {
            return {};
        }
    }
    if (state_->retained && state_->retained->work_id == work_id && work_id != 0 &&
        state_->retained->segment->metadata.segment_id() == segment_id) {
        auto& old = *state_->retained;
        if (!old.segment->capacity_snapshot().sealed) {
            return Status(StatusCode::InvalidState, {});
        }
        retired = std::move(state_->retained);
        state_->acknowledged[state_->acknowledged_next++ % state_->acknowledged.size()] = {
            work_id, segment_id};
        state_->pending_commit_bytes = 0;
        state_->commit_started_monotonic.reset();
        slots.unlock();
        return {};
    }
    auto segment = std::atomic_load(&state_->output->segment);
    if (!segment) {
        if (work_id == 0 || !state_->data_handed_off || !state_->current_finalized) {
            return Status(StatusCode::Conflict, {});
        }
        auto expected = work_id;
        if (!state_->data_work.compare_exchange_strong(expected, 0)) {
            return Status(StatusCode::Conflict, {});
        }
        state_->data_settled = true;
        state_->pending_commit_bytes = 0;
        state_->commit_started_monotonic.reset();
        state_->acknowledged[state_->acknowledged_next++ % state_->acknowledged.size()] = {
            work_id, segment_id};
        return {};
    }
    if (segment_id != segment->metadata.segment_id() || work_id == 0 || !state_->data_handed_off) {
        return Status(StatusCode::Conflict, {});
    }
    if (!segment->capacity_snapshot().sealed) {
        return Status(StatusCode::InvalidState, {});
    }
    auto expected = work_id;
    if (!state_->data_work.compare_exchange_strong(expected, 0)) {
        return Status(StatusCode::Conflict, {});
    }
    state_->data_settled = true;
    state_->pending_commit_bytes = 0;
    state_->commit_started_monotonic.reset();
    state_->acknowledged[state_->acknowledged_next++ % state_->acknowledged.size()] = {
        work_id, segment_id};
    return {};
}

Result<void> PipelineController::quiesce(plugin::Deadline deadline) { return cleanup(deadline); }

Result<void> PipelineController::cleanup(plugin::Deadline deadline) {
    PipelineControlCall call(state_->control);
    if (!call) {
        return Status(StatusCode::Conflict, {});
    }
    auto output = state_->output;
    if (output->instance->gate.admission_fenced() && !state_->source_quiesced &&
        state_->acquisition) {
        auto stopped = state_->acquisition->quiesce(deadline);
        if (!stopped.ok()) {
            return stopped.status();
        }
        state_->source_quiesced = true;
    }
    if (output->instance->gate.admission_fenced() && !state_->acquisition &&
        state_->acquisition_instance && !state_->source_closed) {
        auto closed = state_->acquisition_instance->close(deadline);
        if (!closed.ok()) {
            return closed.status();
        }
        state_->source_closed = true;
        state_->source_quiesced = true;
    }
    if (!output->instance->gate.admission_fenced() || !state_->source_quiesced ||
        output->instance->queue.snapshot().queued_records != 0) {
        return Status(StatusCode::InvalidState, {});
    }
    auto idle = output->wait_idle(deadline);
    if (!idle.ok()) {
        return idle.status();
    }
    if (output->writer && !state_->storage_closed) {
        auto quiet = output->execute(
            output, [output, deadline] { return output->writer->quiesce(deadline); });
        if (!quiet.ok()) {
            return quiet.status();
        }
    }
    if (state_->storage_instance && !state_->storage_closed) {
        auto closed = state_->storage_instance->close(deadline);
        if (!closed.ok()) {
            return closed.status();
        }
        state_->storage_closed = true;
    }
    if (state_->acquisition_instance && !state_->source_closed) {
        auto closed = state_->acquisition_instance->close(deadline);
        if (!closed.ok()) {
            return closed.status();
        }
        state_->source_closed = true;
    }
    auto segment = std::atomic_load(&output->segment);
    if (segment && segment->metadata.snapshot().accepted == 0 && !state_->empty_settled) {
        auto verified = state_->options.volume->verify();
        if (!verified.ok()) {
            return verified.status();
        }
        const auto path = state_->options.volume->data_directory() /
                          (std::to_string(state_->options.manifest.segment_id) + ".tmp");
        std::error_code error;
        const auto actual = std::filesystem::symlink_status(path, error);
        if ((error && error != std::errc::no_such_file_or_directory) ||
            actual.type() != std::filesystem::file_type::not_found) {
            return Status(StatusCode::DataLoss, {});
        }
        segment->close_admission();
        auto settled = segment->settle_aborted_after_cleanup();
        if (!settled.ok()) {
            return settled.status();
        }
        state_->empty_settled = true;
    }
    std::lock_guard<std::mutex> slots(state_->segments);
    if (state_->successor || state_->retained || state_->data_work.load() != 0) {
        return Status(StatusCode::InvalidState, {});
    }
    return {};
}

Result<void> PipelineController::acknowledge_deleted(
    std::uint64_t work_id, std::uint64_t segment_id) {
    PipelineControlCall call(state_->control);
    if (!call || work_id == 0 || segment_id != state_->options.manifest.segment_id ||
        state_->data_work.load() != work_id || !state_->storage_closed || !state_->source_closed) {
        return Status(StatusCode::Conflict, {});
    }
    auto segment = std::atomic_load(&state_->output->segment);
    if (!segment) {
        return Status(StatusCode::InvalidState, {});
    }
    const auto facts = segment->metadata.snapshot();
    if (facts.pending_descriptors != 0 ||
        state_->output->instance->queue.snapshot().queued_records != 0) {
        return Status(StatusCode::InvalidState, {});
    }
    auto settled = segment->settle_aborted_after_cleanup();
    if (!settled.ok()) {
        return settled.status();
    }
    state_->data_work = 0;
    state_->data_settled = true;
    return {};
}

void PipelineController::begin_commit(std::uint64_t bytes) {
    const auto sample = [&]() -> Result<time::ClockSample> {
        try {
            return state_->options.receive_clock();
        } catch (...) {
            return Status(StatusCode::Internal, "Runtime clock sampling failed");
        }
    }();
    std::lock_guard<std::mutex> lock(state_->segments);
    state_->pending_commit_bytes = bytes;
    if (sample.ok() && !state_->commit_started_monotonic) {
        state_->commit_started_monotonic = sample.value().monotonic_ns;
    }
}

void PipelineController::observe_committed(const DataSummary& summary) {
    if (summary.task_id != state_->options.identity.task_id ||
        summary.pipeline_id != state_->options.identity.pipeline_id) {
        return;
    }
    const auto sample = [&]() -> Result<time::ClockSample> {
        try {
            return state_->options.receive_clock();
        } catch (...) {
            return Status(StatusCode::Internal, "Runtime clock sampling failed");
        }
    }();
    std::lock_guard<std::mutex> lock(state_->segments);
    if (state_->last_committed_data == summary.data_id) {
        return;
    }
    if (summary.physical_bytes >
        std::numeric_limits<std::uint64_t>::max() - state_->committed_bytes) {
        state_->commit_progress_observed = false;
    } else {
        state_->committed_bytes += summary.physical_bytes;
    }
    if (state_->committed_data_count != std::numeric_limits<std::uint64_t>::max()) {
        ++state_->committed_data_count;
    }
    state_->last_committed_data = summary.data_id;
    if (sample.ok()) {
        state_->commit_last_progress =
            WallTime{std::chrono::nanoseconds{sample.value().realtime_ns}};
    }
}

Result<PipelineSnapshot> PipelineController::snapshot() const {
    PipelineSnapshot result;
    result.identity = state_->options.identity;
    result.queue = state_->output->instance->queue.snapshot();
    const auto sample = [&]() -> Result<time::ClockSample> {
        try {
            return state_->options.receive_clock();
        } catch (...) {
            return Status(StatusCode::Internal, "Runtime clock sampling failed");
        }
    }();
    if (!sample.ok()) {
        return sample.status();
    }
    if (result.queue.oldest_receive_monotonic &&
        sample.value().monotonic_ns >= *result.queue.oldest_receive_monotonic) {
        result.queue_oldest_age = std::chrono::nanoseconds{
            sample.value().monotonic_ns - *result.queue.oldest_receive_monotonic};
    }
    std::shared_ptr<RecordingSegment> current;
    std::shared_ptr<RecordingSegment> additional;
    bool current_finalized = false;
    {
        std::lock_guard<std::mutex> slots(state_->segments);
        current = std::atomic_load(&state_->output->segment);
        current_finalized = state_->current_finalized;
        if (state_->segmentless.known_unconsumed >
            std::numeric_limits<std::uint64_t>::max() - state_->closed_records.known_unconsumed) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        result.records = state_->closed_records;
        result.records.known_unconsumed += state_->segmentless.known_unconsumed;
        result.ended_output = state_->ended_output;
        result.committed_data_count = state_->committed_data_count;
        result.data_work_id = state_->data_work.load();
        result.committed_bytes = state_->committed_bytes;
        result.commit_progress_observed = state_->commit_progress_observed;
        result.last_committed_data = state_->last_committed_data;
        result.commit_last_progress = state_->commit_last_progress;
        result.quiescence.commit_inflight = result.data_work_id != 0 ? 1 : 0;
        if (state_->successor) {
            additional = state_->successor;
            result.successor_segment_id = additional->metadata.segment_id();
        } else if (state_->retained) {
            result.data_work_id = state_->retained->work_id;
            ++result.quiescence.commit_inflight;
        }
        result.pending_commit_bytes = result.data_work_id == 0 ? std::optional<std::uint64_t>{0}
                                                               : state_->pending_commit_bytes;
        if (state_->commit_started_monotonic &&
            sample.value().monotonic_ns >= *state_->commit_started_monotonic) {
            result.commit_lag = std::chrono::nanoseconds{
                sample.value().monotonic_ns - *state_->commit_started_monotonic};
        } else if (!state_->commit_started_monotonic && result.data_work_id == 0) {
            result.commit_lag = std::chrono::nanoseconds{0};
        }
    }
    for (const auto& segment : {current, additional}) {
        if (!segment) {
            continue;
        }
        if (segment == current && current_finalized) {
            continue;
        }
        auto added = add_segment_records(result.records, segment->metadata.snapshot());
        if (!added.ok()) {
            return added.status();
        }
    }

    // Admission owns the instance total, including records still queued or held
    // by the Writer. Sample it after segment settlement so a concurrent commit
    // cannot contribute a settled record without its matching acceptance.
    result.gate = state_->output->instance->gate.snapshot();
    if (result.records.consumed > result.gate.accepted_records ||
        result.records.known_unconsumed > result.gate.accepted_records - result.records.consumed ||
        result.records.unknown > result.gate.accepted_records - result.records.consumed -
                                     result.records.known_unconsumed) {
        return Status(StatusCode::DataLoss, "Segment settlement exceeds accepted records");
    }
    result.records.accepted = result.gate.accepted_records;

    if (current) {
        result.segment_id = current->metadata.segment_id();
        result.capacity = current->capacity_snapshot();
        const auto facts = current->metadata.snapshot();
        if (!current_finalized && current->effects_possible() && !facts.final_output &&
            !facts.final_output_unknown) {
            if (facts.current_output) {
                result.current_output = CurrentSegmentOutput::observed(SegmentOutputSnapshot{
                    result.segment_id, *facts.current_output, facts.buffered_bytes,
                    facts.file_bytes, facts.seal_reserve_bytes, facts.file_count, facts.dir_count,
                    facts.seal_ready, facts.has_output_data, facts.first_failure_status});
            } else {
                result.current_output = facts.first_failure_status == StatusCode::Ok
                                            ? CurrentSegmentOutput::not_observed()
                                            : CurrentSegmentOutput::unknown();
            }
        }
    }

    result.segment_started_monotonic = state_->segment_started_at.load();
    auto callbacks = state_->output->instance->callback_facts();
    if (!callbacks.ok()) {
        return callbacks.status();
    }
    result.prepared = state_->prepared.load();
    if (result.prepared && state_->output->writer) {
        result.writer = state_->output->writer->progress();
    }
    result.configuration_rejected = state_->configuration_rejected.load();
    result.failure = state_->output->failure.load();
    auto& quiet = result.quiescence;
    quiet.gate_closed = !result.gate.open;
    quiet.control_fenced = result.gate.control_fence;
    quiet.control_inflight = state_->control.load();
    {
        std::lock_guard<std::mutex> lock(state_->output->mutex);
        quiet.writer_inflight = state_->output->jobs + (state_->output->scheduled ? 1 : 0);
    }
    quiet.source_quiesced = state_->source_quiesced.load() && state_->source_closed.load();
    quiet.storage_closed = state_->storage_closed.load();
    quiet.segment_resources_settled = state_->data_settled.load() || state_->empty_settled.load() ||
                                      (!current && result.data_work_id == 0);
    quiet.callbacks = callbacks.value().callbacks;
    quiet.queued_records = result.queue.queued_records;
    auto outstanding = unsettled_record_count(result.records);
    if (!outstanding.ok()) {
        return outstanding.status();
    }
    quiet.unsettled_records = outstanding.value();
    quiet.buffered_records = state_->output->instance->records.snapshot().records;
    quiet.unsettled_descriptors = result.records.pending_descriptors;
    quiet.settled = quiet.gate_closed && quiet.control_fenced && result.gate.commit_inflight == 0 &&
                    quiet.control_inflight == 0 && quiet.writer_inflight == 0 &&
                    quiet.source_quiesced && quiet.storage_closed &&
                    quiet.segment_resources_settled && quiet.callbacks == 0 &&
                    quiet.queued_records == 0 && result.queue.reserved_slots == 0 &&
                    quiet.unsettled_records == 0 && result.records.pending_descriptors == 0 &&
                    quiet.unsettled_descriptors == 0 && quiet.buffered_records == 0 &&
                    quiet.commit_inflight == 0 && result.successor_segment_id == 0 &&
                    std::atomic_load(&state_->output->segment) == current;
    return result;
}

Result<void> PipelineController::maintenance(std::optional<std::uint64_t> now_monotonic) {
    auto output = state_->output;
    if (!output || !output->writer) {
        return {};
    }
    if (output->failure.load() != StatusCode::Ok) {
        return {};
    }
    auto segment = std::atomic_load(&output->segment);
    if (!segment || !output->instance->gate.snapshot().open) {
        return {};
    }
    if (output->maintenance_inflight.exchange(true)) {
        return {};
    }
    const bool request_cut = now_monotonic && !input_cut_required() &&
                             state_->soft_target_reached(*segment, *now_monotonic);
    auto posted = output->post(output, [output, segment, request_cut]() -> Result<void> {
        struct ClearInflight {
            std::atomic<bool>& flag;
            ~ClearInflight() { flag.store(false, std::memory_order_release); }
        } clear{output->maintenance_inflight};
        // Rotation or seal may have replaced the Segment after this check was queued.
        if (std::atomic_load(&output->segment) != segment || !output->writer ||
            !output->writer->is_active(*segment)) {
            return {};
        }
        if (output->instance->gate.admission_fenced()) {
            return {};
        }
        // A queued Record may have established a forced cut since admission.
        // That finite cut takes precedence over a soft advisory.
        if (request_cut && !output->writer->has_pending_tail() &&
            !output->writer->hard_envelope_reached() && output->writer->legal_cut_records() == 0) {
            auto deadline = plugin::Deadline::after(output->timeout);
            if (!deadline.ok()) {
                return deadline.status();
            }
            auto requested = output->writer->request_soft_cut(deadline.value());
            if (!requested.ok()) {
                return requested;
            }
        }
        return output->writer->check_output_health(*segment);
    });
    if (!posted.ok()) {
        output->maintenance_inflight.store(false, std::memory_order_release);
    }
    return posted;
}

Result<CallbackFacts> PipelineController::callback_facts() const {
    return state_->output->instance->callback_facts();
}

}  // namespace rodaq::pipeline
