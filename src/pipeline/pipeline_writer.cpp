#include "pipeline_writer.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <new>
#include <string>
#include <string_view>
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
    const bool first_observation = observed_segment_ == 0;
    if (observed_segment_ != id) {
        observed_segment_ = id;
        observed_segment_bytes_ = 0;
    }
    const auto delta = bytes >= observed_segment_bytes_ ? bytes - observed_segment_bytes_ : 0;
    const auto sample = time::sample_clocks();
    {
        std::lock_guard<std::mutex> lock(progress_mutex_);
        if ((!first_observation && !progress_.physical_observed) ||
            bytes < observed_segment_bytes_ ||
            delta > std::numeric_limits<std::uint64_t>::max() - progress_.physical_bytes) {
            progress_.physical_observed = false;
            return;
        }
        progress_.physical_bytes += delta;
        progress_.physical_observed = true;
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
        segment.metadata.invalidate_current_output(usage.status().code());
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
        segment.metadata.invalidate_current_output(observed.status().code());
        fail(observed.status().code());
        return observed;
    }
    observe_physical_progress(segment.metadata.segment_id(), usage.value().file_bytes);
    return observed;
}

Result<void> PipelineWriter::record_output(
    RecordingSegment& segment, const storage::OutputFacts& facts) {
    auto unit = validate_instance_unit(facts);
    if (!unit.ok()) {
        segment.metadata.invalidate_current_output(unit.status().code());
        return unit;
    }
    OutputSummary summary{
        std::string(facts.unit_name), facts.output_units, facts.policy_unused,
        facts.output_failures};
    auto observed = segment.metadata.observe_output(
        summary, facts.buffered_bytes, static_cast<StatusCode>(facts.first_failure_status));
    if (!observed.ok()) {
        segment.metadata.invalidate_current_output(observed.status().code());
        fail(observed.status().code());
        return observed;
    }
    {
        std::lock_guard<std::mutex> lock(progress_mutex_);
        progress_.current_output = std::move(summary);
    }
    return {};
}

Result<void> PipelineWriter::validate_instance_unit(const storage::OutputFacts& facts) {
    // Caller has already validated the ABI token and its NUL terminator.
    if (output_unit_.front() == '\0') {
        std::copy_n(facts.unit_name, output_unit_.size(), output_unit_.begin());
    } else if (std::string_view(output_unit_.data()) != facts.unit_name) {
        fail(StatusCode::DataLoss);
        return Status(StatusCode::DataLoss, "Storage output unit changed within Instance");
    }
    return {};
}

Result<void> PipelineWriter::sample_current_output(RecordingSegment& segment) {
    auto facts = storage_.output_facts();
    if (!facts.ok()) {
        segment.metadata.invalidate_current_output(facts.status().code());
        return facts.status();
    }
    return record_output(segment, facts.value());
}

Result<void> PipelineWriter::check_output_health(RecordingSegment& segment) {
    if (health_failed_) {
        return Status(StatusCode::Unavailable, "Storage output failure already latched");
    }
    auto facts = storage_.output_facts();
    if (!facts.ok()) {
        // A health query failure during operation is fault evidence, not a final
        // fact: the terminal result is established only by Seal/Abort.
        segment.metadata.invalidate_current_output(facts.status().code());
        health_failed_ = true;
        fail(facts.status().code());
        return facts.status();
    }
    if (!storage::abi::valid_output_facts(facts.value())) {
        segment.metadata.invalidate_current_output(StatusCode::Internal);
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
    if (pending_tail_.load(std::memory_order_acquire) || legal_cut_records() != 0) {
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
        Result<BoundaryControlOutcome> outcome = Status(StatusCode::NotFound, {});
        try {
            if (boundary_dispatch_) {
                outcome = boundary_dispatch_(*boundary);
            }
        } catch (const std::bad_alloc&) {
            fail(StatusCode::ResourceExhausted);
            outcome = Status(StatusCode::ResourceExhausted, {});
        } catch (...) {
            fail(StatusCode::Internal);
            outcome = Status(StatusCode::Internal, {});
        }
        if (boundary->reply) {
            boundary->reply->complete(std::move(outcome));
        }
        if (failure() != StatusCode::Ok) {
            return Status(failure(), {});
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

void PipelineWriter::install_boundary_dispatch(
    std::function<Result<BoundaryControlOutcome>(const BoundaryControlItem&)> dispatch) {
    boundary_dispatch_ = std::move(dispatch);
}

void PipelineWriter::install_boundary(storage::BoundaryHandle handle) {
    boundary_.emplace(std::move(handle));
}

Result<storage::BoundaryEffect> PipelineWriter::apply_boundary(
    std::shared_ptr<RecordingSegment> segment, const BoundaryControlItem& command) {
    if (!boundary_) {
        return Status(StatusCode::NotFound, "Storage Boundary interface unavailable");
    }
    const auto authority = gate_.snapshot();
    if (quiescent_ || failure() != StatusCode::Ok || authority.control_fence ||
        authority.authority_generation != command.generation || has_pending_tail() ||
        legal_cut_records() != 0) {
        return Status(StatusCode::InvalidState, {});
    }
    const auto remaining = command.deadline.remaining();
    if (!remaining.ok()) {
        return remaining.status();
    }
    if (remaining.value() == std::chrono::nanoseconds::zero()) {
        return Status(StatusCode::DeadlineExceeded, {});
    }
    const auto text = [](const std::string& value) -> rodaq_string_t {
        return {value.empty() ? nullptr : value.data(), static_cast<std::uint32_t>(value.size())};
    };
    const storage::BoundaryCommand native{
        {sizeof(native)},
        command.action,
        0,
        {text(command.metadata_format), text(command.metadata_json)}};
    if (!storage::abi::valid_boundary_command(&native)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    if (!segment || (command.action != RODAQ_BOUNDARY_BEGIN_UNIT && !is_active(*segment))) {
        return Status(StatusCode::InvalidState, {});
    }
    const bool newly_opened = !is_active(*segment);
    if (command.reply && !command.reply->begin_dispatch()) {
        return Status(StatusCode::DeadlineExceeded, {});
    }
    if (newly_opened) {
        auto opened = ensure_opened(segment, command.deadline);
        if (!opened.ok()) {
            return opened.status();
        }
    }
    auto applied = boundary_->apply_boundary(native, command.deadline);
    if (!applied.ok()) {
        // Only this newly opened, input-free BEGIN has no preceding output to
        // preserve. Existing segments retain their native owner on InvalidState.
        if (newly_opened && applied.status().code() == StatusCode::InvalidState) {
            segment->close_admission();
            auto aborted = abort_segment(segment, command.deadline);
            if (!aborted.ok()) {
                return aborted.status();
            }
        } else if (applied.status().code() != StatusCode::InvalidState) {
            fail(applied.status().code());
        }
        return applied.status();
    }
    const auto after = command.deadline.remaining();
    if (!after.ok() || after.value() == std::chrono::nanoseconds::zero()) {
        fail(after.ok() ? StatusCode::DeadlineExceeded : after.status().code());
        return Status(failure(), {});
    }
    auto observed = check_output_health(*segment);
    if (!observed.ok()) {
        return observed.status();
    }
    return applied.value().effect;
}

Result<void> PipelineWriter::request_soft_cut(plugin::Deadline deadline) {
    if (!active_ || soft_cut_requested(active_->metadata.segment_id())) {
        return {};
    }
    if (quiescent_ || failure() != StatusCode::Ok || gate_.admission_fenced()) {
        return Status(StatusCode::InvalidState, {});
    }
    auto remaining = deadline.remaining();
    if (!remaining.ok() || remaining.value() == std::chrono::nanoseconds::zero()) {
        return remaining.ok() ? Status(StatusCode::DeadlineExceeded, {}) : remaining.status();
    }
    auto requested = storage_.request_soft_cut();
    if (!requested.ok()) {
        fail(requested.status().code());
        return requested;
    }
    // Successful native delivery is a per-Segment fact, not a seal decision.
    soft_cut_segment_.store(active_->metadata.segment_id(), std::memory_order_release);
    remaining = deadline.remaining();
    if (!remaining.ok() || remaining.value() == std::chrono::nanoseconds::zero()) {
        const auto code = remaining.ok() ? StatusCode::DeadlineExceeded : remaining.status().code();
        fail(code);
        return Status(code, {});
    }
    auto usage = observe_usage(*active_);
    return usage.ok() ? check_output_health(*active_) : usage;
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
    segment->protect_reservation();
    hard_envelope_.store(false, std::memory_order_release);
    soft_cut_segment_.store(0, std::memory_order_release);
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
        segment->mark_native_open_attempted();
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
    if (failure() != StatusCode::Ok) {
        step.failure = failure();
        return step;
    }
    // The native prefix ends this Segment even when there is no suffix.
    // Neither retained nor newly queued work may cross it on a later wake.
    if ((has_tail || legal_cut_records() != 0) && active_ == segment) {
        step.legal_boundary = true;
        return step;
    }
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
        std::uint64_t byte_limit = 0;
        {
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
        // None of these Records reached consume_batch. Keep their original
        // owners until the close path settles them at Instance scope.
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
    if (step.legal_boundary) {
        legal_cut_records_.store(segment->capacity_snapshot().records, std::memory_order_release);
    }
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
    // A successful native Seal ends the Storage Open phase even if Core
    // rejects its terminal evidence. Do not issue Abort against that closed
    // native Segment or replace rejected final facts with a fabricated zero.
    if (seal_phase_ == SealPhase::Completed) {
        segment->metadata.record_final_output_unknown();
    } else if (segment->effects_possible()) {
        (void)sample_current_output(*segment);
        auto aborted = storage_.abort_segment(deadline);
        if (!aborted.ok()) {
            segment->metadata.record_final_output_unknown();
            fail(aborted.status().code());
            return aborted.status();
        }
        // Query only after actual Abort return. A successful abort must have
        // stopped all pending output; invalid terminal evidence is Unknown.
        auto facts = storage_.output_facts();
        if (!facts.ok() || facts.value().buffered_bytes != 0 ||
            !validate_instance_unit(facts.value()).ok()) {
            segment->metadata.record_final_output_unknown();
            fail(facts.ok() ? StatusCode::DataLoss : facts.status().code());
        } else {
            const auto& final = facts.value();
            auto finalized = segment->metadata.finalize_output(
                OutputSummary{
                    std::string(final.unit_name), final.output_units, final.policy_unused,
                    final.output_failures},
                final.buffered_bytes, static_cast<StatusCode>(final.first_failure_status));
            if (!finalized.ok()) {
                segment->metadata.record_final_output_unknown();
                fail(finalized.status().code());
            }
        }
    }
    legal_cut_records_.store(0, std::memory_order_release);
    active_.reset();
    seal_phase_ = SealPhase::NotAttempted;
    return discard_closed_staging(std::move(segment));
}

Result<void> PipelineWriter::validate_empty_staging(const RecordingSegment& segment) {
    const auto& limits = segment.metadata.limits();
    const persistence::SafeTreeLimits tree{
        limits.max_files, limits.max_dirs, limits.max_tree_depth, limits.max_relative_path_bytes,
        limits.max_total_path_bytes};
    auto parent = volume_->open_data_directory();
    if (!parent.ok()) {
        return parent.status();
    }
    auto root = persistence::open_beneath_dir(
        parent.value().get(), std::to_string(segment.metadata.segment_id()) + ".tmp", 1);
    if (!root.ok()) {
        return root.status();
    }
    auto scan = persistence::scan_safe_tree(root.value().get(), tree, false);
    if (!scan.ok()) {
        return scan.status();
    }
    if (!scan.value().files.empty() || !scan.value().dirs_deepest_first.empty() ||
        scan.value().root_manifest || scan.value().core_temporary) {
        return Status(StatusCode::DataLoss, "Empty Seal left files in staging");
    }
    return volume_->verify();
}

Result<void> PipelineWriter::discard_closed_staging(std::shared_ptr<RecordingSegment> segment) {
    if (!segment || active_ || quiescent_ || !segment->metadata.snapshot().closed ||
        !(segment->instance_id == instance_) || !(segment->volume_id == volume_->identity())) {
        return Status(StatusCode::InvalidState, "discard_closed_staging invalid state");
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
    if ((!batch_.empty() && !tail_retained) || quiescent_ ||
        seal_phase_ != SealPhase::NotAttempted || active_ != segment ||
        !(segment->instance_id == instance_) || !metadata.closed || physical.writable ||
        metadata.pending_descriptors != 0 || metadata.consumed != metadata.accepted ||
        metadata.known_unconsumed != 0 || metadata.unknown != 0) {
        return Status(
            StatusCode::InvalidState,
            fmt::format(
                "Seal requires settled closed Segment: batch={} tail={} quiescent={} "
                "attempted={} active={} closed={} writable={} descriptors={} consumed={} "
                "known={} unknown={} accepted={}",
                batch_.size(), tail_retained, quiescent_, seal_phase_ != SealPhase::NotAttempted,
                active_ == segment, metadata.closed, physical.writable,
                metadata.pending_descriptors, metadata.consumed, metadata.known_unconsumed,
                metadata.unknown, metadata.accepted));
    }
    if (health_failed_ || failure() != StatusCode::Ok) {
        return Status(StatusCode::Unavailable, "Storage output failure latched");
    }
    auto health = check_output_health(*segment);
    if (!health.ok()) {
        return health.status();
    }
    seal_phase_ = SealPhase::Attempted;
    auto verified = volume_->verify();
    if (!verified.ok()) {
        fail(verified.status().code());
        return verified.status();
    }
    auto sealed = storage_.seal_segment(reason, deadline);
    if (!sealed.ok()) {
        // Seal failure keeps the immediate query as current/fault evidence only.
        // Abort establishes the terminal facts; do not predeclare them final.
        (void)sample_current_output(*segment);
        fail(sealed.status().code());
        return sealed.status();
    }
    seal_phase_ = SealPhase::Completed;
    const auto& final = sealed.value().final_output;
    auto retained = storage_.output_facts();
    if (!retained.ok()) {
        fail(retained.status().code());
        return retained.status();
    }
    const auto& confirmed = retained.value();
    if (std::string_view(final.unit_name) != confirmed.unit_name ||
        final.output_units != confirmed.output_units ||
        final.policy_unused != confirmed.policy_unused ||
        final.output_failures != confirmed.output_failures ||
        final.buffered_bytes != confirmed.buffered_bytes ||
        final.first_failure_status != confirmed.first_failure_status ||
        !validate_instance_unit(final).ok()) {
        fail(StatusCode::DataLoss);
        return Status(StatusCode::DataLoss, "SealResult differs from retained Storage facts");
    }
    if (final.output_units == 0) {
        auto empty = validate_empty_staging(*segment);
        if (!empty.ok()) {
            fail(empty.status().code());
            return empty.status();
        }
    }
    auto finalized = segment->metadata.finalize_output(
        OutputSummary{
            std::string(final.unit_name), final.output_units, final.policy_unused,
            final.output_failures},
        final.buffered_bytes, static_cast<StatusCode>(final.first_failure_status));
    if (!finalized.ok()) {
        (void)sample_current_output(*segment);
        fail(StatusCode::DataLoss);
        return Status(StatusCode::DataLoss, "SealResult inconsistent with trusted output facts");
    }
    if (sealed.value().total_physical_bytes > physical.reserved_bytes) {
        segment->invalidate_usage();
        fail(StatusCode::DataLoss);
        return Status(StatusCode::DataLoss, {});
    }
    observe_physical_progress(segment->metadata.segment_id(), sealed.value().total_physical_bytes);
    legal_cut_records_.store(0, std::memory_order_release);
    active_.reset();
    seal_phase_ = SealPhase::NotAttempted;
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
        legal_cut_records_.store(0, std::memory_order_release);
        active_.reset();
    } else {
        fail(result.status().code());
    }
    return result;
}

}  // namespace rodaq::pipeline
