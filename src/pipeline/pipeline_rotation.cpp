#include "pipeline_controller.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "../work_id.hpp"
#include "pipeline_controller_state.hpp"

namespace rodaq::pipeline {
namespace {

template <typename T>
bool add(T& target, T value) noexcept {
    if (value > std::numeric_limits<T>::max() - target) {
        return false;
    }
    target += value;
    return true;
}

Result<void> abort_unopened(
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

Result<bool> PipelineController::rotation_due(std::uint64_t now_monotonic) const {
    if (!state_->prepared || !state_->output->instance->gate.snapshot().open) {
        return false;
    }
    std::shared_ptr<RecordingSegment> current;
    {
        std::lock_guard<std::mutex> slots(state_->segments);
        if (state_->successor) {
            return true;
        }
        if (state_->retained || state_->data_work.load() != 0) {
            return false;
        }
        current = std::atomic_load(&state_->output->segment);
    }
    if (!current) {
        return false;
    }
    // Hard input envelope, terminal cut and a retained pending tail always drive
    // a rotation regardless of the configured soft targets.
    if (state_->output->writer && (state_->output->writer->has_pending_tail() ||
                                   state_->output->writer->hard_envelope_reached() ||
                                   state_->output->writer->legal_cut_records() != 0)) {
        return true;
    }
    const auto observed = current->metadata.snapshot();
    return current->effects_possible() && observed.seal_ready &&
           observed.first_failure_status == StatusCode::Ok && observed.accepted != 0 &&
           state_->soft_target_reached(*current, now_monotonic);
}

bool PipelineController::State::soft_target_reached(
    const RecordingSegment& segment, std::uint64_t now) const {
    const auto& policy = options.definition.segment_policy;
    if (policy.mode == SegmentMode::BoundaryOnly || !segment.effects_possible()) {
        return false;
    }
    const auto started = segment_started_at.load();
    if (now < started) {
        return false;
    }
    if (policy.targets.duration_enabled()) {
        const auto ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(policy.targets.duration_value())
                .count());
        if (now - started >= ns) {
            return true;
        }
    }
    return policy.targets.physical_bytes_enabled() &&
           segment.capacity_snapshot().actual_bytes >= policy.targets.physical_bytes_value();
}

Result<void> add_segment_records(
    SegmentMetadataSnapshot& aggregate, const SegmentMetadataSnapshot& segment,
    bool completed_only) {
    auto result = aggregate;
    if (!add(result.accepted, segment.accepted) || !add(result.consumed, segment.consumed) ||
        !add(result.logical_bytes, segment.logical_bytes) ||
        !add(result.known_unconsumed, segment.known_unconsumed) ||
        !add(result.unknown, segment.unknown)) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    if (!completed_only) {
        if (!add(result.pending_descriptors, segment.pending_descriptors) ||
            !add(result.descriptors, segment.descriptors)) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        result.closed = result.closed && segment.closed;
    }
    aggregate = result;
    return {};
}

Result<std::optional<data::SealedSegment>> PipelineController::State::seal_without_successor(
    plugin::Deadline deadline, storage::SealReason reason) {
    auto out = output;
    auto old = std::atomic_load(&out->segment);
    if (!old) {
        return Status(StatusCode::InvalidState, {});
    }
    auto idle = out->wait_idle(deadline);
    if (!idle.ok()) {
        return idle.status();
    }
    const auto facts = old->metadata.snapshot();
    const auto writer_failure = out->failure.load();
    if (facts.pending_descriptors != 0 || writer_failure != StatusCode::Ok || facts.unknown != 0 ||
        facts.known_unconsumed != 0 || facts.consumed != facts.accepted) {
        if (out->writer && out->writer->has_pending_tail()) {
            UnsegmentedDiscard discarded;
            auto settled = out->execute(out, [out, &discarded] {
                auto value = out->writer->discard_pending_tail();
                if (!value.ok()) {
                    return Result<void>(value.status());
                }
                discarded = value.value();
                return Result<void>{};
            });
            if (!settled.ok()) {
                return settled.status();
            }
            add_segmentless(discarded.records, discarded.bytes);
        }
        if (out->writer && out->writer->is_active(*old)) {
            auto aborted = out->execute(
                out, [out, old, deadline] { return out->writer->abort_segment(old, deadline); });
            if (!aborted.ok()) {
                return aborted.status();
            }
        } else {
            auto aborted = abort_unopened(old, options.volume);
            if (!aborted.ok()) {
                return aborted.status();
            }
        }
        auto retire_status = retire_segment(old);
        if (!retire_status.ok()) {
            output->fail(retire_status.status().code());
            return retire_status.status();
        }
        std::atomic_store(&out->segment, std::shared_ptr<RecordingSegment>{});
        data_settled = true;
        empty_settled = true;
        return Status(writer_failure != StatusCode::Ok ? writer_failure : StatusCode::DataLoss, {});
    }
    if (facts.accepted == 0 && !old->effects_possible()) {
        if (out->writer && out->writer->is_active(*old)) {
            auto aborted = out->execute(
                out, [out, old, deadline] { return out->writer->abort_segment(old, deadline); });
            if (!aborted.ok()) {
                return aborted.status();
            }
        } else {
            auto aborted = abort_unopened(old, options.volume);
            if (!aborted.ok()) {
                return aborted.status();
            }
        }
        auto retire_status = retire_segment(old);
        if (!retire_status.ok()) {
            output->fail(retire_status.status().code());
            return retire_status.status();
        }
        std::atomic_store(&out->segment, std::shared_ptr<RecordingSegment>{});
        data_settled = true;
        empty_settled = true;
        return std::optional<data::SealedSegment>{};
    }
    auto work = next_work_id();
    if (!work.ok()) {
        return work.status();
    }
    {
        std::lock_guard<std::mutex> lock(segments);
        pending_commit_bytes.reset();
        data_work = work.value();
    }
    std::optional<storage::SegmentSealResult> seal;
    auto sealed = out->execute(out, [out, old, deadline, reason, &seal] {
        auto result = out->writer->seal(old, deadline, reason);
        if (!result.ok()) {
            return Result<void>(result.status());
        }
        seal.emplace(std::move(result.value()));
        return Result<void>{};
    });
    if (!sealed.ok()) {
        if (out->writer->has_pending_tail()) {
            UnsegmentedDiscard discarded;
            auto settled = out->execute(out, [out, &discarded] {
                auto result = out->writer->discard_pending_tail();
                if (!result.ok()) {
                    return Result<void>(result.status());
                }
                discarded = result.value();
                return Result<void>{};
            });
            if (!settled.ok()) {
                return settled.status();
            }
            add_segmentless(discarded.records, discarded.bytes);
        }
        auto aborted = out->execute(
            out, [out, old, deadline] { return out->writer->abort_segment(old, deadline); });
        if (!aborted.ok()) {
            return aborted.status();
        }
        auto retire_status = retire_segment(old);
        if (!retire_status.ok()) {
            output->fail(retire_status.status().code());
            return retire_status.status();
        }
        std::atomic_store(&out->segment, std::shared_ptr<RecordingSegment>{});
        data_work = 0;
        data_settled = true;
        empty_settled = true;
        return sealed.status();
    }
    if (seal->final_output.output_units == 0) {
        // Storage confirmed a legal empty close; no Data is published.
        const bool valid_empty = seal->files.empty() && seal->total_physical_bytes == 0;
        auto settled =
            out->execute(out, [out, old] { return out->writer->discard_closed_staging(old); });
        if (!settled.ok()) {
            return settled.status();
        }
        auto retire_status = retire_segment(old);
        if (!retire_status.ok()) {
            output->fail(retire_status.status().code());
            return retire_status.status();
        }
        std::atomic_store(&out->segment, std::shared_ptr<RecordingSegment>{});
        data_work = 0;
        data_settled = true;
        empty_settled = true;
        if (!valid_empty) {
            out->fail(StatusCode::DataLoss);
            return Status(StatusCode::DataLoss, "Seal reported output_units=0 with files");
        }
        return std::optional<data::SealedSegment>{};
    }
    auto retire_status = retire_segment(old);
    if (!retire_status.ok()) {
        output->fail(retire_status.status().code());
        auto discarded = reject_closed_segment(old);
        return discarded.ok() ? retire_status.status() : discarded.status();
    }
    auto handoff = build_sealed_segment(
        old, std::move(*seal), options.envelope, options.manifest_limits, work.value());
    if (!handoff.ok()) {
        output->fail(handoff.status().code());
        auto discarded = reject_closed_segment(old);
        return discarded.ok() ? handoff.status() : discarded.status();
    }
    std::atomic_store(&out->segment, std::shared_ptr<RecordingSegment>{});
    data_handed_off = true;
    return std::optional<data::SealedSegment>(std::move(handoff.value()));
}

Result<std::optional<data::SealedSegment>> PipelineController::State::advance_full_segment(
    std::uint64_t successor_segment_id, plugin::Deadline deadline, storage::SealReason reason) {
    if (!prepared || successor_segment_id == 0) {
        return Status(StatusCode::InvalidState, {});
    }
    {
        std::lock_guard<std::mutex> lock(segments);
        if (retained || successor) {
            return Status(StatusCode::Conflict, "close cut waits for rotation/commit backlog");
        }
    }
    auto out = output;
    if (out->instance->gate.snapshot().open) {
        return Status(StatusCode::InvalidState, "close cut requires closed admission");
    }
    auto old = std::atomic_load(&out->segment);
    if (!old || successor_segment_id == old->metadata.segment_id()) {
        return Status(StatusCode::InvalidArgument, {});
    }
    if (options.manifest.segment_sequence == std::numeric_limits<std::uint64_t>::max()) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    try {
        std::vector<DescriptorRef> descriptors;
        std::vector<StreamId> ids;
        const auto& bindings = out->instance->streams.bindings();
        descriptors.reserve(bindings.size());
        ids.reserve(bindings.size());
        for (const auto& binding : bindings) {
            auto* stream = out->instance->streams.find(binding.stream_id);
            std::lock_guard<std::mutex> lock(stream->mutex);
            descriptors.push_back(stream->active_descriptor);
            ids.push_back(binding.stream_id);
        }
        auto sample = options.capacity_clock();
        if (!sample.ok()) {
            return sample.status();
        }
        auto identity = options.manifest;
        identity.acquisition = acquisition_library->info();
        identity.storage = storage_library->info();
        identity.playback_anchor = out->instance->playback_anchor();
        identity.volume_id = options.volume->identity();
        identity.segment_id = successor_segment_id;
        ++identity.segment_sequence;
        auto next = RecordingSegment::prepare(
            std::move(identity), std::move(ids), options.envelope, options.manifest_limits,
            *options.capacity, effective_segment_reservation(options), sample.value().monotonic_ns);
        if (!next.ok()) {
            const auto code = next.status().code();
            auto fallback = seal_without_successor(deadline, reason);
            out->fail(code);
            if (!fallback.ok()) {
                return fallback.status();
            }
            return fallback;
        }
        auto successor_segment = std::move(next.value());
        auto prepared_descriptors =
            out->execute(out, [out, successor_segment, descriptors, deadline] {
                for (const auto& descriptor : descriptors) {
                    if (descriptor) {
                        auto ready = out->writer->prepare_descriptor(
                            successor_segment, descriptor, deadline);
                        if (!ready.ok()) {
                            return ready;
                        }
                    }
                }
                return Result<void>{};
            });
        if (!prepared_descriptors.ok()) {
            const auto code = prepared_descriptors.status().code();
            (void)abort_unopened(successor_segment, options.volume);
            auto fallback = seal_without_successor(deadline, reason);
            out->fail(code);
            if (!fallback.ok()) {
                return fallback.status();
            }
            return fallback;
        }
        const auto watermark = out->instance->gate.snapshot().accepted_records;
        {
            std::lock_guard<std::mutex> serial(out->mutex);
            out->rotating = true;
        }
        {
            std::lock_guard<std::mutex> slots(segments);
            successor = successor_segment;
            successor_started_at = sample.value().monotonic_ns;
            rotation_cut_watermark = watermark;
            old->close_admission();
        }
        auto finished = finish_rotation(deadline);
        if (!finished.ok()) {
            std::shared_ptr<RecordingSegment> orphan;
            {
                std::lock_guard<std::mutex> slots(segments);
                orphan = std::move(successor);
            }
            {
                std::lock_guard<std::mutex> serial(out->mutex);
                out->rotating = false;
            }
            if (orphan) {
                (void)abort_unopened(orphan, options.volume);
            }
            out->wake();
        }
        (void)reason;
        return finished;
    } catch (const std::bad_alloc&) {
        (void)out->instance->establish_control_fence();
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<void> PipelineController::State::reject_closed_segment(
    const std::shared_ptr<RecordingSegment>& segment) {
    // execute waits for actual return; this State remains owned by the caller.
    return output->execute(
        output, [this, segment] { return reject_closed_segment_on_writer(segment); });
}

Result<void> PipelineController::State::reject_closed_segment_on_writer(
    const std::shared_ptr<RecordingSegment>& segment) {
    auto discarded = output->writer->discard_closed_staging(segment);
    if (!discarded.ok()) {
        return discarded;
    }
    std::lock_guard<std::mutex> lock(segments);
    data_work = 0;
    data_settled = true;
    empty_settled = true;
    // In an unrepresentable input aggregate retain the original Segment
    // evidence; never silently drop it to manufacture a successful retirement.
    if (current_finalized && !successor) {
        std::atomic_store(&output->segment, std::shared_ptr<RecordingSegment>{});
    }
    return {};
}

Result<void> PipelineController::State::retire_segment(
    const std::shared_ptr<RecordingSegment>& segment) {
    if (!segment) {
        return Status(StatusCode::InvalidArgument, {});
    }
    const auto facts = segment->metadata.snapshot();
    const bool opened = segment->effects_possible();
    std::lock_guard<std::mutex> lock(segments);
    // The current slot and its projection exclusion share the aggregate lock.
    // A stale Segment cannot retire into a successor's Instance accounting.
    if (std::atomic_load(&output->segment) != segment || current_finalized) {
        return Status(StatusCode::InvalidState, "Segment is not the unretired current owner");
    }

    // Compute the whole next aggregate in temporaries. Publish only after every
    // checked add succeeds so a failure never leaves partially accumulated facts.
    SegmentMetadataSnapshot next_closed = closed_records;
    auto added = add_segment_records(next_closed, facts, true);
    if (!added.ok()) {
        ended_output = EndedSegmentOutput::unknown();
        return added;
    }

    auto next_ended = ended_output;
    StatusCode output_error = StatusCode::Ok;
    if (opened) {
        if (facts.final_output_unknown || !facts.final_output) {
            next_ended = EndedSegmentOutput::unknown();
        } else if (next_ended.state() != EndedOutputState::Unknown) {
            const auto* previous = next_ended.known_summary();
            if (!previous) {
                next_ended = EndedSegmentOutput::observed(*facts.final_output);
            } else if (previous->unit_name != facts.final_output->unit_name) {
                next_ended = EndedSegmentOutput::unknown();
                output_error = StatusCode::DataLoss;
            } else {
                OutputSummary candidate = *previous;
                if (!add(candidate.output_units, facts.final_output->output_units) ||
                    !add(candidate.policy_unused, facts.final_output->policy_unused) ||
                    !add(candidate.output_failures, facts.final_output->output_failures)) {
                    next_ended = EndedSegmentOutput::unknown();
                    output_error = StatusCode::ResourceExhausted;
                } else {
                    next_ended = EndedSegmentOutput::observed(std::move(candidate));
                }
            }
        }
    }
    closed_records = std::move(next_closed);
    ended_output = std::move(next_ended);
    current_finalized = true;
    if (output_error != StatusCode::Ok) {
        return Status(output_error, "Ended output aggregate is not representable");
    }
    return {};
}

void PipelineController::State::add_segmentless(std::uint64_t records, std::uint64_t bytes) {
    (void)bytes;
    std::lock_guard<std::mutex> lock(segments);
    if (records > std::numeric_limits<std::uint64_t>::max() - segmentless.known_unconsumed) {
        segmentless.known_unconsumed = std::numeric_limits<std::uint64_t>::max();
    } else {
        segmentless.known_unconsumed += records;
    }
}

Result<std::optional<data::SealedSegment>> PipelineController::rotate(
    std::uint64_t successor_segment_id, plugin::Deadline deadline, RotationTrigger trigger) {
    PipelineControlCall call(state_->control);
    if (!call) {
        return Status(StatusCode::Conflict, {});
    }
    if (!state_->prepared || successor_segment_id == 0) {
        return Status(StatusCode::InvalidState, {});
    }
    {
        std::lock_guard<std::mutex> lock(state_->segments);
        if (state_->retained || state_->data_work.load() != 0) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        if (state_->successor) {
            if (state_->successor->metadata.segment_id() != successor_segment_id) {
                return Status(StatusCode::Conflict, {});
            }
        }
    }
    if (state_->successor) {
        return state_->finish_rotation(deadline);
    }
    if (!state_->output->instance->gate.snapshot().open) {
        return Status(StatusCode::InvalidState, "rotation requires open admission");
    }
    auto output = state_->output;
    auto old = std::atomic_load(&output->segment);
    if (!old || successor_segment_id == old->metadata.segment_id()) {
        return Status(StatusCode::InvalidArgument, {});
    }
    if (state_->options.manifest.segment_sequence == std::numeric_limits<std::uint64_t>::max()) {
        (void)output->instance->establish_control_fence();
        return Status(StatusCode::ResourceExhausted, {});
    }
    try {
        std::vector<DescriptorRef> descriptors;
        std::vector<StreamId> ids;
        const auto& bindings = output->instance->streams.bindings();
        descriptors.reserve(bindings.size());
        ids.reserve(bindings.size());
        for (const auto& binding : bindings) {
            auto* stream = output->instance->streams.find(binding.stream_id);
            std::lock_guard<std::mutex> lock(stream->mutex);
            descriptors.push_back(stream->active_descriptor);
            ids.push_back(binding.stream_id);
        }
        auto sample = state_->options.capacity_clock();
        if (!sample.ok()) {
            return sample.status();
        }
        auto identity = state_->options.manifest;
        identity.acquisition = state_->acquisition_library->info();
        identity.storage = state_->storage_library->info();
        identity.playback_anchor = output->instance->playback_anchor();
        identity.volume_id = state_->options.volume->identity();
        identity.segment_id = successor_segment_id;
        ++identity.segment_sequence;
        auto next = RecordingSegment::prepare(
            std::move(identity), std::move(ids), state_->options.envelope,
            state_->options.manifest_limits, *state_->options.capacity,
            effective_segment_reservation(state_->options), sample.value().monotonic_ns);
        if (!next.ok()) {
            if (output->writer && output->writer->legal_cut_records() != 0) {
                // Preserve the already legal predecessor even when no successor
                // can be reserved. Later input remains outside its native cut.
                auto closed = close_admission(state_->options.identity.control_generation);
                if (!closed.ok()) {
                    return closed.status();
                }
                auto sealed = state_->seal_without_successor(deadline, RODAQ_SEAL_REASON_ROTATION);
                output->fail(next.status().code());
                return sealed;
            }
            return next.status();
        }
        auto successor = std::move(next.value());
        auto prepared = output->execute(output, [output, successor, descriptors, deadline] {
            for (const auto& descriptor : descriptors) {
                if (descriptor) {
                    auto ready =
                        output->writer->prepare_descriptor(successor, descriptor, deadline);
                    if (!ready.ok()) {
                        return ready;
                    }
                }
            }
            return Result<void>{};
        });
        if (!prepared.ok()) {
            (void)abort_unopened(successor, state_->options.volume);
            return prepared.status();
        }
        auto cut_sample = state_->options.capacity_clock();
        if (!cut_sample.ok()) {
            auto aborted = abort_unopened(successor, state_->options.volume);
            output->fail(cut_sample.status().code());
            return aborted.ok() ? cut_sample.status() : aborted.status();
        }
        auto cut = output->instance->gate.enter_segment_cut(
            state_->options.identity.instance_id, state_->options.identity.control_generation);
        if (!cut.ok()) {
            auto aborted = abort_unopened(successor, state_->options.volume);
            return aborted.ok() ? cut.status() : aborted.status();
        }
        const auto cut_watermark = output->instance->gate.accepted_records_locked();
        bool defer_soft = false;
        {
            std::lock_guard<std::mutex> serial(output->mutex);
            const bool forced = output->writer && (output->writer->hard_envelope_reached() ||
                                                   output->writer->has_pending_tail() ||
                                                   output->writer->legal_cut_records() != 0);
            // A preceding ordered Boundary may have retired this owner while
            // successor preparation waited on the Writer lane.
            defer_soft = std::atomic_load(&output->segment) != old;
            if (!defer_soft && trigger == RotationTrigger::Scheduled && !forced) {
                // Under Gate + Writer scheduling locks, no new Record can be
                // admitted or native mutation scheduled before this cut.
                // If any input remains, defer rather than force a soft seal.
                const auto queue = output->instance->queue.snapshot();
                const auto observed = old->metadata.snapshot();
                defer_soft =
                    output->scheduled || output->jobs != 0 || queue.queued_records != 0 ||
                    queue.queued_controls != 0 || queue.reserved_slots != 0 ||
                    queue.reserved_controls != 0 || queue.terminal_cut_queued ||
                    !old->effects_possible() || !observed.seal_ready || observed.accepted == 0 ||
                    !output->writer->soft_cut_requested(old->metadata.segment_id()) ||
                    observed.first_failure_status != StatusCode::Ok ||
                    state_->options.definition.segment_policy.mode == SegmentMode::BoundaryOnly;
            }
            if (!defer_soft) {
                output->rotating = true;
            }
        }
        if (defer_soft) {
            cut.value().unlock();
            auto aborted = abort_unopened(successor, state_->options.volume);
            return aborted.ok() ? Result<std::optional<data::SealedSegment>>(Status(
                                      StatusCode::Unavailable,
                                      "Soft rotation deferred until a trusted quiescent boundary"))
                                : Result<std::optional<data::SealedSegment>>(aborted.status());
        }
        {
            std::lock_guard<std::mutex> slots(state_->segments);
            state_->successor = successor;
            state_->successor_started_at = cut_sample.value().monotonic_ns;
            state_->rotation_cut_watermark = cut_watermark;
            old->close_admission();
        }
        cut.value().unlock();
        return state_->finish_rotation(deadline);
    } catch (const std::bad_alloc&) {
        (void)output->instance->establish_control_fence();
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<std::optional<data::SealedSegment>> PipelineController::State::finish_rotation(
    plugin::Deadline deadline) {
    auto old = std::atomic_load(&output->segment);
    auto next = successor;
    if (!old || !next) {
        return Status(StatusCode::InvalidState, "rotation owner is missing");
    }
    if (rotation_seal_attempted) {
        return Status(StatusCode::Conflict, {});
    }
    auto idle = output->wait_idle(deadline);
    if (!idle.ok()) {
        return idle.status();
    }
    // Legal partial consumption already left the untouched suffix in the Writer.
    // It belongs to the successor and must never be retried on the sealed Segment.
    const bool tail_retained = output->writer && output->writer->has_pending_tail();
    // Drain strictly up to the rotation cut watermark so records accepted after
    // the cut remain in the FIFO queue for the successor.
    const auto target_old_accepted = rotation_cut_watermark > closed_records.accepted
                                         ? rotation_cut_watermark - closed_records.accepted
                                         : 0ULL;
    if (!tail_retained) {
        auto drained =
            output->execute(output, [owner = output, old, target_old_accepted, deadline] {
                for (;;) {
                    const auto current_old = old->metadata.snapshot().accepted;
                    const auto legal_cut = owner->writer->legal_cut_records();
                    const auto target =
                        legal_cut != 0 ? std::min<std::uint64_t>(target_old_accepted, legal_cut)
                                       : target_old_accepted;
                    if (current_old >= target) {
                        break;
                    }
                    const auto remaining = static_cast<std::size_t>(target - current_old);
                    const auto snap = owner->instance->queue.snapshot();
                    if (snap.queued_records == 0 && snap.queued_controls == 0) {
                        break;
                    }
                    auto step = owner->writer->write_available(
                        owner->instance->queue, old, deadline, remaining);
                    if (!step.ok()) {
                        return Result<void>(step.status());
                    }
                    if (step.value().failure != StatusCode::Ok) {
                        owner->fail(step.value().failure);
                        break;
                    }
                    if (step.value().segment_full || step.value().legal_boundary) {
                        break;
                    }
                    const auto processed = static_cast<std::size_t>(step.value().consumed) +
                                           step.value().known_unconsumed + step.value().unknown;
                    if (processed == 0 && !step.value().control_processed) {
                        break;
                    }
                }
                return Result<void>{};
            });
        if (!drained.ok()) {
            return drained.status();
        }
    }
    const auto facts = old->metadata.snapshot();
    if (facts.pending_descriptors != 0) {
        return Status(StatusCode::Unavailable, {});
    }
    const auto writer_failure = output->failure.load();
    const bool polluted = writer_failure != StatusCode::Ok || facts.unknown != 0 ||
                          facts.known_unconsumed != 0 || facts.consumed != facts.accepted;
    const auto reject_rotation =
        [&](Status reason, bool native_closed) -> Result<std::optional<data::SealedSegment>> {
        output->fail(reason.code());
        if (output->writer && output->writer->has_pending_tail()) {
            UnsegmentedDiscard discarded;
            auto settled = output->execute(output, [out = output, &discarded] {
                auto value = out->writer->discard_pending_tail();
                if (!value.ok()) {
                    return Result<void>(value.status());
                }
                discarded = value.value();
                return Result<void>{};
            });
            if (!settled.ok()) {
                return settled.status();
            }
            add_segmentless(discarded.records, discarded.bytes);
        }
        if (native_closed) {
            auto discarded = reject_closed_segment(old);
            if (!discarded.ok()) {
                return discarded.status();
            }
        } else if (output->writer && output->writer->is_active(*old)) {
            auto aborted = output->execute(output, [owner = output, old, deadline] {
                return owner->writer->abort_segment(old, deadline);
            });
            if (!aborted.ok()) {
                return aborted.status();
            }
        } else {
            auto aborted = abort_unopened(old, options.volume);
            if (!aborted.ok()) {
                return aborted.status();
            }
        }
        bool finalized;
        {
            std::lock_guard<std::mutex> lock(segments);
            finalized = current_finalized;
        }
        if (!finalized) {
            auto retire_status = retire_segment(old);
            if (!retire_status.ok()) {
                output->fail(retire_status.status().code());
                return retire_status.status();
            }
        }
        {
            std::lock_guard<std::mutex> slots(segments);
            retained.reset();
            std::atomic_store(&output->segment, next);
            successor.reset();
            options.manifest.segment_id = next->metadata.segment_id();
            ++options.manifest.segment_sequence;
            segment_started_at = successor_started_at;
            data_work = 0;
            data_settled = false;
            data_handed_off = false;
            empty_settled = false;
            current_finalized = false;
            rotation_seal_attempted = false;
        }
        {
            std::lock_guard<std::mutex> serial(output->mutex);
            output->rotating = false;
        }
        output->wake();
        return reason;
    };
    if (polluted) {
        return reject_rotation(
            Status(
                writer_failure != StatusCode::Ok ? writer_failure : StatusCode::DataLoss,
                "polluted rotation segment"),
            false);
    }

    std::shared_ptr<RotatedSegment> retired;
    std::optional<data::SealedSegment> handoff;
    if (facts.accepted != 0 || old->effects_possible()) {
        retired = std::make_shared<RotatedSegment>();
        if (data_work.load() == 0) {
            auto work = next_work_id();
            if (!work.ok()) {
                return work.status();
            }
            {
                std::lock_guard<std::mutex> lock(segments);
                pending_commit_bytes.reset();
                data_work = work.value();
            }
        }
        const auto work = data_work.load();
        retired->segment = old;
        retired->work_id = work;
        std::optional<storage::SegmentSealResult> seal;
        rotation_seal_attempted = true;
        auto sealed = output->execute(output, [owner = output, old, deadline, &seal] {
            auto result = owner->writer->seal(old, deadline, RODAQ_SEAL_REASON_ROTATION);
            if (!result.ok()) {
                return Result<void>(result.status());
            }
            seal.emplace(std::move(result.value()));
            return Result<void>{};
        });
        if (!sealed.ok()) {
            return reject_rotation(sealed.status(), false);
        }
        if (seal->final_output.output_units == 0) {
            // Legal empty predecessor: no Data handoff, promoted successor continues.
            const bool valid_empty = seal->files.empty() && seal->total_physical_bytes == 0;
            auto settled = output->execute(output, [owner = output, old] {
                return owner->writer->discard_closed_staging(old);
            });
            if (!settled.ok()) {
                return settled.status();
            }
            auto retire_status = retire_segment(old);
            if (!retire_status.ok()) {
                output->fail(retire_status.status().code());
                return retire_status.status();
            }
            retired.reset();
            if (!valid_empty) {
                output->fail(StatusCode::DataLoss);
                return Status(StatusCode::DataLoss, "Seal reported output_units=0 with files");
            }
        } else {
            auto retire_status = retire_segment(old);
            if (!retire_status.ok()) {
                return reject_rotation(retire_status.status(), true);
            }
            auto built = build_sealed_segment(
                old, std::move(*seal), options.envelope, options.manifest_limits, work);
            if (!built.ok()) {
                return reject_rotation(built.status(), true);
            }
            handoff.emplace(std::move(built.value()));
        }
    } else {
        if (output->writer && output->writer->is_active(*old)) {
            auto aborted = output->execute(output, [owner = output, old, deadline] {
                return owner->writer->abort_segment(old, deadline);
            });
            if (!aborted.ok()) {
                return aborted.status();
            }
        } else {
            auto aborted = abort_unopened(old, options.volume);
            if (!aborted.ok()) {
                return aborted.status();
            }
        }
        auto retire_status = retire_segment(old);
        if (!retire_status.ok()) {
            output->fail(retire_status.status().code());
            return retire_status.status();
        }
    }
    {
        std::lock_guard<std::mutex> slots(segments);
        retained = retired;
        std::atomic_store(&output->segment, next);
        successor.reset();
        options.manifest.segment_id = next->metadata.segment_id();
        ++options.manifest.segment_sequence;
        segment_started_at = successor_started_at;
        data_work = 0;
        data_settled = false;
        data_handed_off = false;
        empty_settled = false;
        current_finalized = false;
        rotation_seal_attempted = false;
    }
    {
        std::lock_guard<std::mutex> serial(output->mutex);
        output->rotating = false;
    }
    output->wake();
    return handoff;
}

}  // namespace rodaq::pipeline
