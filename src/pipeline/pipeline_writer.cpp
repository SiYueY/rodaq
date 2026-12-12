#include "pipeline_writer.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <new>
#include <string>
#include <utility>

#include <fmt/format.h>
#include <rodaq/storage/validation.hpp>

#include "../persistence/safe_tree.hpp"

namespace rodaq::pipeline {

PipelineWriter::PipelineWriter(
    storage::Handle storage, storage::PrepareConfig envelope,
    std::shared_ptr<data::ManagedVolume> volume, AdmissionGate& gate, InstanceId instance) noexcept
: storage_(std::move(storage)),
  envelope_(envelope),
  volume_(std::move(volume)),
  gate_(gate),
  instance_(instance) {}

Result<std::unique_ptr<PipelineWriter>> PipelineWriter::prepare(
    storage::Handle storage, const storage::PrepareConfig& envelope,
    std::shared_ptr<data::ManagedVolume> volume, AdmissionGate& gate, InstanceId instance,
    std::uint32_t max_prepared_descriptors, plugin::Deadline deadline) {
    if (!volume || !valid_instance_id(instance) || !(gate.instance_id() == instance) ||
        gate.admission_fenced() || gate.snapshot().open ||
        !storage::abi::valid_prepare(&envelope) || max_prepared_descriptors == 0 ||
        max_prepared_descriptors > 65536 || envelope.max_batch_records > 65536 ||
        envelope.max_record_bytes > envelope.max_batch_bytes) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto verified = volume->verify();
    if (!verified.ok()) {
        return verified.status();
    }
    try {
        auto writer = std::unique_ptr<PipelineWriter>(
            new PipelineWriter(std::move(storage), envelope, std::move(volume), gate, instance));
        writer->catalog_capacity_ = max_prepared_descriptors;
        writer->catalog_.reserve(max_prepared_descriptors);
        writer->batch_.reserve(envelope.max_batch_records);
        writer->views_.resize(envelope.max_batch_records);
        auto prepared = writer->storage_.prepare(envelope, deadline);
        if (!prepared.ok()) {
            writer->fail(prepared.status().code());
            return prepared.status();
        }
        writer->progress_.available = true;
        return writer;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

void PipelineWriter::fail(StatusCode failure) noexcept {
    const auto actual = failure == StatusCode::Ok ? StatusCode::Internal : failure;
    auto expected = StatusCode::Ok;
    (void)failure_.compare_exchange_strong(expected, actual, std::memory_order_acq_rel);
    (void)gate_.establish_control_fence(instance_);
}

WriterProgress PipelineWriter::progress() const {
    std::lock_guard<std::mutex> lock(progress_mutex_);
    return progress_;
}

void PipelineWriter::observe_physical_progress(std::uint64_t id, std::uint64_t bytes) {
    if (observed_segment_ != id) {
        observed_segment_ = id;
        observed_segment_bytes_ = 0;
    }
    const auto delta = bytes >= observed_segment_bytes_ ? bytes - observed_segment_bytes_ : 0;
    const auto sample = time::sample_clocks();
    {
        std::lock_guard<std::mutex> lock(progress_mutex_);
        if (bytes < observed_segment_bytes_ ||
            delta > std::numeric_limits<std::uint64_t>::max() - progress_.physical_bytes) {
            progress_.available = false;
            progress_.physical_observed = false;
            return;
        }
        progress_.physical_bytes += delta;
        progress_.physical_observed = progress_.available;
        if (delta != 0 && sample.ok()) {
            progress_.storage_last_progress =
                WallTime{std::chrono::nanoseconds{sample.value().realtime_ns}};
        }
    }
    observed_segment_bytes_ = bytes;
}

Result<void> PipelineWriter::observe_usage(RecordingSegment& segment) {
    auto usage = storage_.segment_usage();
    if (!usage.ok()) {
        {
            std::lock_guard<std::mutex> lock(progress_mutex_);
            progress_.physical_observed = false;
        }
        segment.invalidate_usage();
        fail(usage.status().code());
        return usage.status();
    }
    auto observed = segment.observe_usage(usage.value());
    if (!observed.ok()) {
        {
            std::lock_guard<std::mutex> lock(progress_mutex_);
            progress_.physical_observed = false;
        }
        fail(observed.status().code());
        return observed;
    }
    observe_physical_progress(segment.metadata.segment_id(), usage.value().file_bytes);
    return observed;
}

Result<void> PipelineWriter::record_output(
    RecordingSegment& segment, const storage::OutputFacts& facts) {
    OutputSummary summary{
        std::string(facts.unit_name), facts.output_units, facts.policy_unused,
        facts.output_failures};
    auto observed = segment.metadata.observe_output(
        summary, facts.buffered_bytes, static_cast<StatusCode>(facts.first_failure_status));
    if (!observed.ok()) {
        fail(observed.status().code());
        return observed;
    }
    {
        std::lock_guard<std::mutex> lock(progress_mutex_);
        progress_.current_output = std::move(summary);
    }
    return {};
}

Result<void> PipelineWriter::sample_output_once(RecordingSegment& segment, bool final) {
    auto facts = storage_.output_facts();
    if (!facts.ok() || !storage::abi::valid_output_facts(facts.value())) {
        // A failed or invalid query is never a fabricated zero. Only an actual
        // final sample may latch terminal-unknown; a current sample is evidence.
        if (final) {
            segment.metadata.record_final_output_unknown();
        }
        return Status(StatusCode::Unavailable, {});
    }
    OutputSummary summary{
        std::string(facts.value().unit_name), facts.value().output_units,
        facts.value().policy_unused, facts.value().output_failures};
    const auto first_failure = static_cast<StatusCode>(facts.value().first_failure_status);
    if (final) {
        auto finalized = segment.metadata.finalize_output(
            std::move(summary), facts.value().buffered_bytes, first_failure);
        if (!finalized.ok()) {
            segment.metadata.record_final_output_unknown();
            fail(finalized.status().code());
            return finalized;
        }
        return {};
    }
    auto observed = segment.metadata.observe_output(
        std::move(summary), facts.value().buffered_bytes, first_failure);
    if (!observed.ok()) {
        fail(observed.status().code());
        return observed;
    }
    return {};
}

Result<void> PipelineWriter::check_output_health(RecordingSegment& segment) {
    if (health_failed_) {
        return Status(StatusCode::Unavailable, "Storage output failure already latched");
    }
    auto facts = storage_.output_facts();
    if (!facts.ok()) {
        // A health query failure during operation is fault evidence, not a final
        // fact: the terminal result is established only by Seal/Abort.
        segment.metadata.record_first_failure(facts.status().code());
        health_failed_ = true;
        fail(facts.status().code());
        return facts.status();
    }
    if (!storage::abi::valid_output_facts(facts.value())) {
        segment.metadata.record_first_failure(StatusCode::Internal);
        health_failed_ = true;
        fail(StatusCode::Internal);
        return Status(StatusCode::Internal, "Invalid Storage OutputFacts");
    }
    auto observed = record_output(segment, facts.value());
    if (!observed.ok()) {
        health_failed_ = true;
        return observed;
    }
    if (facts.value().output_failures != 0) {
        health_failed_ = true;
        const auto code = facts.value().first_failure_status == RODAQ_STATUS_OK
                              ? StatusCode::Unavailable
                              : static_cast<StatusCode>(facts.value().first_failure_status);
        segment.metadata.record_first_failure(code);
        fail(code);
        return Status(code, "Storage reported asynchronous output failure");
    }
    if (failure() != StatusCode::Ok) {
        return Status(failure(), {});
    }
    return {};
}

Result<void> PipelineWriter::prepare_descriptor(
    DescriptorRef descriptor, plugin::Deadline deadline) {
    return prepare_descriptor_impl(std::move(descriptor), deadline, false);
}

Result<void> PipelineWriter::prepare_descriptor_impl(
    DescriptorRef descriptor, plugin::Deadline deadline, bool allow_after_fence) {
    if (!descriptor || quiescent_ || failure() != StatusCode::Ok ||
        (!allow_after_fence && gate_.admission_fenced())) {
        return Status(
            StatusCode::InvalidState,
            fmt::format(
                "prepare_descriptor blocked descriptor={} quiescent={} failure={} "
                "fenced={}",
                descriptor ? 1 : 0, quiescent_, static_cast<int>(failure()),
                gate_.admission_fenced() ? 1 : 0));
    }
    const auto volume_failure = volume_->protection();
    if (volume_failure != StatusCode::Ok) {
        fail(volume_failure);
        return Status(volume_failure, {});
    }
    const auto cached = std::find_if(catalog_.begin(), catalog_.end(), [&](const auto& entry) {
        return entry->stream_id == descriptor->stream_id &&
               entry->descriptor_id == descriptor->descriptor_id;
    });
    if (cached != catalog_.end()) {
        return (*cached)->facts == descriptor->facts
                   ? Result<void>{}
                   : Result<void>{Status(StatusCode::Conflict, {})};
    }
    if (catalog_.size() == catalog_capacity_) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    auto prepared = storage_.prepare_descriptor(descriptor->view(), deadline);
    if (!prepared.ok()) {
        fail(prepared.status().code());
        return prepared.status();
    }
    // The native call may have outlived its waiter. Never cache a late success
    // or depend on the waiting thread being scheduled to enforce expiry.
    const auto remaining = deadline.remaining();
    if (!remaining.ok() || remaining.value() == std::chrono::nanoseconds::zero()) {
        const auto code = remaining.ok() ? StatusCode::DeadlineExceeded : remaining.status().code();
        fail(code);
        return Status(code, {});
    }
    if (gate_.admission_fenced()) {
        return Status(StatusCode::InvalidState, "descriptor preparation raced the fence");
    }
    catalog_.push_back(std::move(descriptor));
    return {};
}

Result<void> PipelineWriter::prepare_descriptor(
    std::shared_ptr<RecordingSegment> segment, DescriptorRef descriptor,
    plugin::Deadline deadline) {
    if (!segment || !descriptor || !(segment->instance_id == instance_) ||
        !(segment->volume_id == volume_->identity())) {
        return Status(StatusCode::InvalidState, "segment-scoped descriptor owner mismatch");
    }
    auto captured = data::capture_manifest_descriptor(
        descriptor->view(), 0, envelope_.max_schema_bytes,
        segment->metadata.limits().max_descriptor_metadata_bytes);
    if (!captured.ok()) {
        return captured.status();
    }
    auto prepared = prepare_descriptor_impl(descriptor, deadline, true);
    if (!prepared.ok()) {
        return prepared.status();
    }
    return segment->metadata.ensure_descriptor(std::move(captured.value()));
}

Result<bool> PipelineWriter::process_head_control(RecordQueue& queue) {
    if (pending_tail_.load(std::memory_order_acquire)) {
        return false;
    }
    const auto kind = queue.peek_kind();
    if (!kind || *kind == QueueItemKind::Record) {
        return false;
    }
    auto item = queue.pop_control();
    if (!item) {
        return false;
    }
    if (auto* desc = std::get_if<DescriptorControlItem>(&*item)) {
        Result<void> outcome;
        const auto gate = gate_.snapshot();
        const auto remaining = desc->deadline.remaining();
        if (quiescent_ || failure() != StatusCode::Ok || gate.control_fence ||
            gate.authority_generation != desc->generation) {
            outcome = Status(StatusCode::InvalidState, {});
        } else if (!remaining.ok()) {
            outcome = remaining.status();
        } else if (remaining.value() == std::chrono::nanoseconds::zero()) {
            outcome = Status(StatusCode::DeadlineExceeded, {});
        } else {
            outcome = prepare_descriptor(desc->descriptor, desc->deadline);
        }
        if (desc->reply) {
            desc->reply->complete(std::move(outcome));
        }
        if (failure() != StatusCode::Ok) {
            return Status(failure(), {});
        }
        return true;
    }
    if (auto* boundary = std::get_if<BoundaryControlItem>(&*item)) {
        if (boundary->reply) {
            boundary->reply->complete(Status(StatusCode::InvalidState, {}));
        }
        return true;
    }
    if (auto* cut = std::get_if<DrainCutItem>(&*item)) {
        if (cut->reply) {
            cut->reply->complete({});
        }
        return true;
    }
    return true;
}

Result<void> PipelineWriter::request_soft_cut(plugin::Deadline deadline) {
    (void)deadline;
    if (!active_) {
        return {};
    }
    auto requested = storage_.request_soft_cut();
    if (!requested.ok()) {
        fail(requested.status().code());
    }
    return requested;
}

Result<void> PipelineWriter::ensure_opened(
    std::shared_ptr<RecordingSegment> segment, plugin::Deadline deadline) {
    if (!segment || !(segment->instance_id == instance_) ||
        !(segment->volume_id == volume_->identity()) || quiescent_ || failure() != StatusCode::Ok ||
        gate_.admission_fenced()) {
        return Status(StatusCode::InvalidState, {});
    }
    return open(std::move(segment), deadline);
}

Result<void> PipelineWriter::ensure_segment_descriptors(RecordingSegment& segment) {
    for (const auto& record : batch_) {
        auto captured = data::capture_manifest_descriptor(
            record.descriptor->view(), 0, envelope_.max_schema_bytes,
            segment.metadata.limits().max_descriptor_metadata_bytes);
        if (!captured.ok()) {
            return captured.status();
        }
        auto ensured = segment.metadata.ensure_descriptor(std::move(captured.value()));
        if (!ensured.ok()) {
            return ensured.status();
        }
    }
    return {};
}

Result<void> PipelineWriter::open(
    std::shared_ptr<RecordingSegment> segment, plugin::Deadline deadline) {
    const auto identity = segment->metadata.segment_id();
    if (active_) {
        return active_ == segment ? Result<void>{}
                                  : Result<void>{Status(StatusCode::InvalidState, {})};
    }
    segment->mark_effects_possible();
    hard_envelope_.store(false, std::memory_order_release);
    auto staging = volume_->create_staging(identity);
    if (!staging.ok()) {
        return staging.status();
    }
    // From this point the staging tree exists; an abort/quiesce path owns it.
    active_ = segment;
    try {
        const auto path = staging.value().string();
        if (path.size() > std::numeric_limits<std::uint32_t>::max()) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        const storage::SegmentSpec spec{
            {sizeof(spec)}, identity, {path.data(), static_cast<std::uint32_t>(path.size())}};
        auto opened = storage_.open_segment(spec, deadline);
        if (!opened.ok()) {
            return opened.status();
        }
        return observe_usage(*segment);
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<void> PipelineWriter::settle(
    RecordingSegment& segment, WriterStep& step, std::size_t count, RecordSettlementKind kind) {
    for (std::size_t index = 0; index < count; ++index) {
        const auto& rec = batch_[index];
        const auto bytes = rec.payload.size();
        auto attributed = segment.metadata.attribute_record(
            rec.stream_id, rec.descriptor->descriptor_id, rec.acceptance_sequence, rec.received,
            rec.recording_offset_ns, kind, bytes);
        if (!attributed.ok()) {
            const auto prior = failure();
            fail(StatusCode::DataLoss);
            return Status(
                attributed.status().code(),
                fmt::format(
                    "attribute index={} kind={} prior={} seq={} stream={}", index,
                    static_cast<int>(kind), static_cast<int>(prior), rec.acceptance_sequence,
                    rec.stream_id));
        }
        auto accounted = segment.attribute_input(bytes);
        if (!accounted.ok()) {
            fail(StatusCode::DataLoss);
            return Status(
                accounted.status().code(), fmt::format("input index={} bytes={}", index, bytes));
        }
        switch (kind) {
            case RecordSettlementKind::Consumed: {
                ++step.consumed;
                const auto sample = time::sample_clocks();
                std::lock_guard<std::mutex> lock(progress_mutex_);
                if (bytes >
                    std::numeric_limits<std::uint64_t>::max() - progress_.consumed_logical_bytes) {
                    progress_.available = false;
                } else {
                    progress_.consumed_logical_bytes += bytes;
                }
                if (sample.ok()) {
                    progress_.writer_last_progress =
                        WallTime{std::chrono::nanoseconds{sample.value().realtime_ns}};
                }
                break;
            }
            case RecordSettlementKind::KnownUnconsumed:
                ++step.known_unconsumed;
                break;
            case RecordSettlementKind::Unknown:
                ++step.unknown;
                break;
        }
    }
    return {};
}

void PipelineWriter::set_pending_tail() noexcept {
    pending_tail_.store(!batch_.empty(), std::memory_order_release);
}

Result<WriterStep> PipelineWriter::write_available(
    RecordQueue& queue, std::shared_ptr<RecordingSegment> segment, plugin::Deadline deadline,
    std::size_t max_records_override) {
    if (quiescent_) {
        return Status(StatusCode::InvalidState, "writer is quiescent");
    }
    if (!segment || !(segment->instance_id == instance_) ||
        !(segment->volume_id == volume_->identity())) {
        return Status(StatusCode::InvalidState, "write_available segment owner mismatch");
    }

    WriterStep step;
    const bool has_tail = !batch_.empty();
    if (!has_tail) {
        auto control = process_head_control(queue);
        if (!control.ok()) {
            fail(control.status().code());
            return control.status();
        }
        if (control.value()) {
            step.control_processed = true;
            step.failure = failure();
            step.next_kind = queue.peek_kind();
            return step;
        }

        std::size_t batch_limit =
            max_records_override != 0
                ? std::min<std::size_t>(envelope_.max_batch_records, max_records_override)
                : static_cast<std::size_t>(envelope_.max_batch_records);
        std::uint64_t byte_limit = std::numeric_limits<std::uint64_t>::max();
        if (failure() == StatusCode::Ok) {
            const auto capacity = segment->capacity_snapshot();
            const auto record_budget = capacity.records < envelope_.max_segment_records
                                           ? envelope_.max_segment_records - capacity.records
                                           : 0ULL;
            const auto input_budget = capacity.input_bytes < envelope_.max_segment_input_bytes
                                          ? envelope_.max_segment_input_bytes - capacity.input_bytes
                                          : 0ULL;
            auto head_bytes = queue.peek_record_bytes();
            if (!head_bytes.ok()) {
                fail(head_bytes.status().code());
                return head_bytes.status();
            }
            if (record_budget == 0 || input_budget == 0 ||
                (head_bytes.value() && *head_bytes.value() > input_budget)) {
                hard_envelope_.store(true, std::memory_order_release);
                step.segment_full = true;
                step.next_kind = queue.peek_kind();
                step.failure = failure();
                return step;
            }
            batch_limit =
                static_cast<std::size_t>(std::min<std::uint64_t>(batch_limit, record_budget));
            byte_limit = std::min<std::uint64_t>(envelope_.max_batch_bytes, input_budget);
        }
        auto popped = queue.pop_record_batch(batch_limit, byte_limit, batch_);
        if (!popped.ok()) {
            batch_.clear();
            set_pending_tail();
            fail(popped.status().code());
            return popped.status();
        }
        step.next_kind = popped.value();
        if (batch_.empty()) {
            step.failure = failure();
            return step;
        }
    } else {
        step.next_kind = queue.peek_kind();
    }

    for (std::size_t index = 0; index < batch_.size(); ++index) {
        if (!(batch_[index].instance_id == instance_) ||
            !(batch_[index].task_id == segment->task_id) ||
            batch_[index].pipeline_id != segment->pipeline_id) {
            fail(StatusCode::DataLoss);
            batch_.clear();
            set_pending_tail();
            return Status(StatusCode::DataLoss, {});
        }
        views_[index] = batch_[index].view();
    }
    auto ensured = ensure_segment_descriptors(*segment);
    if (!ensured.ok()) {
        fail(ensured.status().code());
    }
    if (volume_->protection() != StatusCode::Ok) {
        fail(volume_->protection());
    }
    if (failure() == StatusCode::Ok) {
        auto opened = open(segment, deadline);
        if (!opened.ok()) {
            fail(opened.status().code());
        }
    }
    if (failure() == StatusCode::Ok && active_) {
        // A failed or invalid output-facts query, or a latched output failure,
        // must fence before any further consumption.
        (void)check_output_health(*segment);
    }
    if (failure() != StatusCode::Ok) {
        auto settled = settle(*segment, step, batch_.size(), RecordSettlementKind::KnownUnconsumed);
        if (!settled.ok()) {
            return settled.status();
        }
        batch_.clear();
        set_pending_tail();
        step.failure = failure();
        return step;
    }

    const auto outcome = storage_.consume_batch(
        {views_.data(), static_cast<std::uint32_t>(batch_.size())}, deadline);
    if (!outcome.status.ok()) {
        fail(outcome.status.code());
    }
    const auto& result = outcome.batch_result;
    const auto prefix = std::min<std::size_t>(result.consumed_prefix, batch_.size());

    bool keep_tail = false;
    bool all_consumed = false;
    if (outcome.status.ok() && result.progress == RODAQ_STORAGE_PROGRESS_LEGAL_BOUNDARY) {
        if (prefix == 0) {
            const auto usage = storage_.segment_usage();
            const auto facts = storage_.output_facts();
            const auto existing = segment->metadata.snapshot();
            const bool legal = usage.ok() && storage::abi::valid_usage(usage.value()) &&
                               usage.value().has_output_data != 0 &&
                               usage.value().seal_ready != 0 && facts.ok() &&
                               storage::abi::valid_output_facts(facts.value()) &&
                               facts.value().output_units != 0 && existing.consumed != 0;
            if (!legal) {
                fail(StatusCode::Internal);
                auto settled = settle(*segment, step, batch_.size(), RecordSettlementKind::Unknown);
                if (!settled.ok()) {
                    return settled.status();
                }
                batch_.clear();
                set_pending_tail();
                step.failure = failure();
                return step;
            }
            (void)record_output(*segment, facts.value());
        }
        all_consumed = prefix == batch_.size();
        keep_tail = !all_consumed;
        step.legal_boundary = true;
    } else if (outcome.status.ok()) {
        all_consumed = prefix == batch_.size();
    }

    if (all_consumed) {
        auto settled = settle(*segment, step, batch_.size(), RecordSettlementKind::Consumed);
        if (!settled.ok()) {
            return settled.status();
        }
        batch_.clear();
    } else if (keep_tail) {
        auto settled = settle(*segment, step, prefix, RecordSettlementKind::Consumed);
        if (!settled.ok()) {
            return settled.status();
        }
        batch_.erase(batch_.begin(), batch_.begin() + static_cast<std::ptrdiff_t>(prefix));
    } else {
        auto settled = settle(*segment, step, prefix, RecordSettlementKind::Consumed);
        if (!settled.ok()) {
            return settled.status();
        }
        batch_.erase(batch_.begin(), batch_.begin() + static_cast<std::ptrdiff_t>(prefix));
        const auto kind = result.tail_state == RODAQ_STORAGE_TAIL_UNKNOWN
                              ? RecordSettlementKind::Unknown
                              : RecordSettlementKind::KnownUnconsumed;
        settled = settle(*segment, step, batch_.size(), kind);
        if (!settled.ok()) {
            return settled.status();
        }
        batch_.clear();
    }
    set_pending_tail();
    if (!step.legal_boundary) {
        hard_envelope_.store(false, std::memory_order_release);
    }

    (void)observe_usage(*segment);
    if (active_) {
        // Post-change observation. Already-determined consumption stays intact.
        (void)check_output_health(*segment);
    }
    step.failure = failure();
    return step;
}

Result<void> PipelineWriter::abort_segment(
    std::shared_ptr<RecordingSegment> segment, plugin::Deadline deadline) {
    if (!segment || active_ != segment || quiescent_ || !batch_.empty()) {
        return Status(
            StatusCode::InvalidState,
            fmt::format(
                "abort_segment state segment={} active={} quiescent={} batch={}", segment ? 1 : 0,
                active_.get() == segment.get() ? 1 : 0, quiescent_ ? 1 : 0, batch_.size()));
    }
    segment->close_admission();
    seal_attempted_ = false;
    // Retain the pre-abort observation as current evidence, never as the final
    // fact. Only the post-abort query can establish the final OutputFacts.
    (void)sample_output_once(*segment, false);
    auto aborted = storage_.abort_segment(deadline);
    if (!aborted.ok()) {
        segment->metadata.record_final_output_unknown();
        fail(aborted.status().code());
        return aborted.status();
    }
    active_.reset();
    // Query the final facts strictly after abort returns; a failed or invalid
    // query makes the final output unknown rather than replaying stale facts.
    auto final_facts = storage_.output_facts();
    if (final_facts.ok() && storage::abi::valid_output_facts(final_facts.value())) {
        OutputSummary summary{
            std::string(final_facts.value().unit_name), final_facts.value().output_units,
            final_facts.value().policy_unused, final_facts.value().output_failures};
        auto finalized = segment->metadata.finalize_output(
            std::move(summary), final_facts.value().buffered_bytes,
            static_cast<StatusCode>(final_facts.value().first_failure_status));
        if (!finalized.ok()) {
            segment->metadata.record_final_output_unknown();
        }
    } else {
        segment->metadata.record_final_output_unknown();
    }
    const auto& limits = segment->metadata.limits();
    const persistence::SafeTreeLimits tree{
        limits.max_files, limits.max_dirs, limits.max_tree_depth, limits.max_relative_path_bytes,
        limits.max_total_path_bytes};
    auto discarded =
        volume_->discard_staging(segment->metadata.segment_id(), tree, limits.max_bytes);
    if (!discarded.ok()) {
        fail(discarded.status().code());
        return discarded.status();
    }
    return segment->settle_aborted_after_cleanup();
}

Result<void> PipelineWriter::settle_empty_seal(std::shared_ptr<RecordingSegment> segment) {
    if (!segment || active_ || !batch_.empty() || quiescent_) {
        return Status(StatusCode::InvalidState, "settle_empty_seal invalid state");
    }
    const auto& limits = segment->metadata.limits();
    const persistence::SafeTreeLimits tree{
        limits.max_files, limits.max_dirs, limits.max_tree_depth, limits.max_relative_path_bytes,
        limits.max_total_path_bytes};
    auto discarded =
        volume_->discard_staging(segment->metadata.segment_id(), tree, limits.max_bytes);
    if (!discarded.ok()) {
        fail(discarded.status().code());
        return discarded.status();
    }
    return segment->settle_aborted_after_cleanup();
}

Result<storage::SegmentSealResult> PipelineWriter::seal(
    std::shared_ptr<RecordingSegment> segment, plugin::Deadline deadline,
    storage::SealReason reason) {
    if (!segment) {
        return Status(StatusCode::InvalidArgument, {});
    }
    const auto metadata = segment->metadata.snapshot();
    const auto physical = segment->capacity_snapshot();
    const bool tail_retained = !batch_.empty() && pending_tail_.load(std::memory_order_acquire);
    if ((!batch_.empty() && !tail_retained) || quiescent_ || seal_attempted_ ||
        active_ != segment || !(segment->instance_id == instance_) || !metadata.closed ||
        physical.writable || metadata.pending_descriptors != 0 ||
        metadata.consumed != metadata.accepted || metadata.known_unconsumed != 0 ||
        metadata.unknown != 0 || metadata.accepted == 0) {
        return Status(
            StatusCode::InvalidState,
            fmt::format(
                "Seal requires settled closed Segment: batch={} tail={} quiescent={} "
                "attempted={} active={} closed={} writable={} descriptors={} consumed={} "
                "known={} unknown={} accepted={}",
                batch_.size(), tail_retained, quiescent_, seal_attempted_, active_ == segment,
                metadata.closed, physical.writable, metadata.pending_descriptors, metadata.consumed,
                metadata.known_unconsumed, metadata.unknown, metadata.accepted));
    }
    if (health_failed_ || failure() != StatusCode::Ok) {
        return Status(StatusCode::Unavailable, "Storage output failure latched");
    }
    auto health = check_output_health(*segment);
    if (!health.ok()) {
        return health.status();
    }
    seal_attempted_ = true;
    auto verified = volume_->verify();
    if (!verified.ok()) {
        fail(verified.status().code());
        return verified.status();
    }
    auto sealed = storage_.seal_segment(reason, deadline);
    if (!sealed.ok()) {
        // Seal failure keeps the immediate query as current/fault evidence only.
        // Abort establishes the terminal facts; do not predeclare them final.
        (void)sample_output_once(*segment, false);
        fail(sealed.status().code());
        return sealed.status();
    }
    const auto& final = sealed.value().final_output;
    auto finalized = segment->metadata.finalize_output(
        OutputSummary{
            std::string(final.unit_name), final.output_units, final.policy_unused,
            final.output_failures},
        final.buffered_bytes, static_cast<StatusCode>(final.first_failure_status));
    if (!finalized.ok()) {
        (void)sample_output_once(*segment, false);
        fail(StatusCode::DataLoss);
        return Status(StatusCode::DataLoss, "SealResult inconsistent with trusted output facts");
    }
    if (sealed.value().total_physical_bytes > physical.reserved_bytes) {
        segment->invalidate_usage();
        fail(StatusCode::DataLoss);
        return Status(StatusCode::DataLoss, {});
    }
    observe_physical_progress(segment->metadata.segment_id(), sealed.value().total_physical_bytes);
    active_.reset();
    seal_attempted_ = false;
    return sealed;
}

Result<UnsegmentedDiscard> PipelineWriter::discard_pending_tail() {
    constexpr auto kMax = std::numeric_limits<std::uint64_t>::max();
    UnsegmentedDiscard discarded;
    for (const auto& record : batch_) {
        const auto bytes = record.payload.size();
        if (discarded.records == kMax || bytes > kMax - discarded.bytes) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        ++discarded.records;
        discarded.bytes += bytes;
    }
    batch_.clear();
    set_pending_tail();
    return discarded;
}

Result<UnsegmentedDiscard> PipelineWriter::discard_unsegmented(
    RecordQueue& queue, StatusCode reason, std::size_t max_records_per_pop) {
    const auto limit = std::min<std::size_t>(max_records_per_pop, batch_.capacity());
    if (limit == 0 || active_) {
        return Status(StatusCode::InvalidState, {});
    }
    constexpr auto kMax = std::numeric_limits<std::uint64_t>::max();
    UnsegmentedDiscard discarded;
    for (const auto& record : batch_) {
        const auto bytes = record.payload.size();
        if (discarded.records == kMax || bytes > kMax - discarded.bytes) {
            batch_.clear();
            set_pending_tail();
            return Status(StatusCode::ResourceExhausted, {});
        }
        ++discarded.records;
        discarded.bytes += bytes;
    }
    batch_.clear();
    set_pending_tail();
    for (;;) {
        const auto kind = queue.peek_kind();
        if (!kind) {
            break;
        }
        if (*kind != QueueItemKind::Record) {
            auto item = queue.pop_control();
            if (!item) {
                break;
            }
            const Status terminated(reason, "pipeline terminated without a Segment");
            if (auto* descriptor = std::get_if<DescriptorControlItem>(&*item)) {
                if (descriptor->reply) {
                    descriptor->reply->complete(terminated);
                }
            } else if (auto* boundary = std::get_if<BoundaryControlItem>(&*item)) {
                if (boundary->reply) {
                    boundary->reply->complete(terminated);
                }
            } else if (auto* cut = std::get_if<DrainCutItem>(&*item)) {
                if (cut->reply) {
                    cut->reply->complete(terminated);
                }
            }
            ++discarded.controls;
            continue;
        }
        auto popped = queue.pop_record_batch(limit, kMax, batch_);
        if (!popped.ok()) {
            batch_.clear();
            set_pending_tail();
            return popped.status();
        }
        for (const auto& record : batch_) {
            if (!(record.instance_id == instance_)) {
                batch_.clear();
                set_pending_tail();
                return Status(StatusCode::DataLoss, {});
            }
            const auto bytes = record.payload.size();
            if (discarded.records == kMax || bytes > kMax - discarded.bytes) {
                batch_.clear();
                set_pending_tail();
                return Status(StatusCode::ResourceExhausted, {});
            }
            ++discarded.records;
            discarded.bytes += bytes;
        }
        // Destroying the batch releases Record credit and payload ownership.
        batch_.clear();
    }
    set_pending_tail();
    return discarded;
}

Result<void> PipelineWriter::quiesce(plugin::Deadline deadline) {
    if (quiescent_) {
        return {};
    }
    if (!batch_.empty() || (failure() == StatusCode::Ok && active_)) {
        return Status(StatusCode::InvalidState, {});
    }
    auto result = storage_.quiesce(deadline);
    if (result.ok()) {
        quiescent_ = true;
        active_.reset();
    } else {
        fail(result.status().code());
    }
    return result;
}

}  // namespace rodaq::pipeline
