#include "pipeline_writer.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <new>
#include <utility>

#include <fmt/format.h>
#include <rodaq/storage/validation.hpp>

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
    if (failure_ == StatusCode::Ok) {
        failure_ = failure == StatusCode::Ok ? StatusCode::Internal : failure;
    }
    (void)gate_.establish_control_fence(instance_);
}

WriterProgress PipelineWriter::progress() const {
    std::lock_guard<std::mutex> lock(progress_mutex_);
    return progress_;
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

Result<void> PipelineWriter::prepare_descriptor(
    DescriptorRef descriptor, plugin::Deadline deadline) {
    if (!descriptor || quiescent_ || failure_ != StatusCode::Ok || gate_.admission_fenced()) {
        return Status(StatusCode::InvalidState, {});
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
        fail(remaining.ok() ? StatusCode::DeadlineExceeded : remaining.status().code());
        return Status(failure_, {});
    }
    if (gate_.admission_fenced()) {
        return Status(StatusCode::InvalidState, {});
    }
    catalog_.push_back(std::move(descriptor));
    return {};
}

Result<void> PipelineWriter::prepare_descriptor(
    std::shared_ptr<RecordingSegment> segment, DescriptorRef descriptor,
    plugin::Deadline deadline) {
    if (!segment || !descriptor || !(segment->instance_id == instance_) ||
        !(segment->volume_id == volume_->identity())) {
        return Status(StatusCode::InvalidState, {});
    }
    auto captured = data::capture_manifest_descriptor(
        descriptor->view(), 0, envelope_.max_schema_bytes,
        segment->metadata.limits().max_descriptor_metadata_bytes);
    if (!captured.ok()) {
        return captured.status();
    }
    auto prepared = prepare_descriptor(descriptor, deadline);
    if (!prepared.ok()) {
        return prepared.status();
    }
    return segment->metadata.ensure_descriptor(std::move(captured.value()));
}

Result<bool> PipelineWriter::process_head_control(RecordQueue& queue) {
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
        if (quiescent_ || failure_ != StatusCode::Ok || gate.control_fence ||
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
        if (failure_ != StatusCode::Ok) {
            return Status(failure_, {});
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
    active_ = segment;
    segment->mark_effects_possible();
    auto staging = volume_->create_staging(identity);
    if (!staging.ok()) {
        return staging.status();
    }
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
    RecordingSegment& segment, WriterStep& progress, std::uint32_t prefix, bool unknown) {
    for (std::size_t index = 0; index < batch_.size(); ++index) {
        const auto kind = index < prefix ? RecordSettlementKind::Written
                          : unknown      ? RecordSettlementKind::Unknown
                                         : RecordSettlementKind::KnownFailed;
        const auto& rec = batch_[index];
        const auto bytes = rec.payload.size();
        auto attributed = segment.metadata.attribute_record(
            rec.stream_id, rec.descriptor->descriptor_id, rec.acceptance_sequence, rec.received,
            rec.recording_offset_ns, kind, bytes);
        if (!attributed.ok()) {
            fail(StatusCode::DataLoss);
            return attributed.status();
        }
        (void)segment.attribute_input(bytes);
        if (kind == RecordSettlementKind::Written) {
            ++progress.written;
            const auto sample = time::sample_clocks();
            std::lock_guard<std::mutex> lock(progress_mutex_);
            if (bytes >
                std::numeric_limits<std::uint64_t>::max() - progress_.written_logical_bytes) {
                progress_.available = false;
            } else {
                progress_.written_logical_bytes += bytes;
            }
            if (sample.ok()) {
                progress_.writer_last_progress =
                    WallTime{std::chrono::nanoseconds{sample.value().realtime_ns}};
            }
        } else if (kind == RecordSettlementKind::Unknown) {
            ++progress.unknown;
        } else {
            ++progress.known_failed;
        }
    }
    batch_.clear();
    return {};
}

Result<WriterStep> PipelineWriter::write_available(
    RecordQueue& queue, std::shared_ptr<RecordingSegment> segment, plugin::Deadline deadline,
    std::size_t max_records_override) {
    if (quiescent_ || !batch_.empty()) {
        return Status(StatusCode::InvalidState, {});
    }
    auto control = process_head_control(queue);
    if (!control.ok()) {
        fail(control.status().code());
        return control.status();
    }
    if (control.value()) {
        WriterStep step;
        step.control_processed = true;
        step.failure = failure_;
        step.next_kind = queue.peek_kind();
        return step;
    }
    if (!segment || !(segment->instance_id == instance_) ||
        !(segment->volume_id == volume_->identity())) {
        return Status(StatusCode::InvalidState, {});
    }
    const std::size_t batch_limit =
        max_records_override != 0
            ? std::min<std::size_t>(envelope_.max_batch_records, max_records_override)
            : static_cast<std::size_t>(envelope_.max_batch_records);
    auto popped = queue.pop_record_batch(
        batch_limit,
        failure_ == StatusCode::Ok ? envelope_.max_batch_bytes
                                   : std::numeric_limits<std::uint64_t>::max(),
        batch_);
    if (!popped.ok()) {
        fail(popped.status().code());
        return popped.status();
    }
    WriterStep progress;
    progress.next_kind = popped.value();
    if (batch_.empty()) {
        progress.failure = failure_;
        return progress;
    }
    for (std::size_t index = 0; index < batch_.size(); ++index) {
        if (!(batch_[index].instance_id == instance_) ||
            !(batch_[index].task_id == segment->task_id) ||
            batch_[index].pipeline_id != segment->pipeline_id) {
            fail(StatusCode::DataLoss);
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
    if (failure_ == StatusCode::Ok) {
        auto opened = open(segment, deadline);
        if (!opened.ok()) {
            fail(opened.status().code());
        }
    }
    if (failure_ != StatusCode::Ok) {
        auto settled = settle(*segment, progress, 0, false);
        if (!settled.ok()) {
            return settled.status();
        }
        progress.failure = failure_;
        return progress;
    }
    const auto outcome = storage_.consume_batch(
        {views_.data(), static_cast<std::uint32_t>(batch_.size())}, deadline);
    if (!outcome.status.ok()) {
        fail(outcome.status.code());
    }
    const auto settled = settle(
        *segment, progress, outcome.batch_result.consumed_prefix,
        outcome.batch_result.tail_state == RODAQ_STORAGE_TAIL_UNKNOWN);
    if (!settled.ok()) {
        return settled.status();
    }
    (void)observe_usage(*segment);
    progress.failure = failure_;
    return progress;
}

Result<storage::SegmentSealResult> PipelineWriter::seal(
    std::shared_ptr<RecordingSegment> segment, plugin::Deadline deadline) {
    if (!segment) {
        return Status(StatusCode::InvalidArgument, {});
    }
    const auto metadata = segment->metadata.snapshot();
    const auto physical = segment->capacity_snapshot();
    if (!batch_.empty() || quiescent_ || seal_attempted_ || active_ != segment ||
        !(segment->instance_id == instance_) || !metadata.closed || physical.writable ||
        physical.candidates != 0 || metadata.pending_admissions != 0 ||
        metadata.pending_descriptors != 0 || metadata.native_inflight != 0 ||
        metadata.unresolved_owners != 0 || metadata.unknown != 0 ||
        metadata.accepted != metadata.written + metadata.known_failed || metadata.written == 0) {
        return Status(
            StatusCode::InvalidState,
            fmt::format(
                "Seal requires settled closed Segment: batch={} quiescent={} attempted={} "
                "active={} closed={} writable={} candidates={} records={} descriptors={} "
                "native={} unresolved={} unknown={} accepted={} written={} failed={}",
                batch_.size(), quiescent_, seal_attempted_, active_ == segment, metadata.closed,
                physical.writable, physical.candidates, metadata.pending_admissions,
                metadata.pending_descriptors, metadata.native_inflight, metadata.unresolved_owners,
                metadata.unknown, metadata.accepted, metadata.written, metadata.known_failed));
    }
    seal_attempted_ = true;
    auto verified = volume_->verify();
    if (!verified.ok()) {
        fail(verified.status().code());
        return verified.status();
    }
    auto sealed = storage_.seal_segment(RODAQ_SEAL_REASON_ROTATION, deadline);
    if (!sealed.ok()) {
        fail(sealed.status().code());
        return sealed.status();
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

Result<void> PipelineWriter::quiesce(plugin::Deadline deadline) {
    if (quiescent_) {
        return {};
    }
    if (!batch_.empty() || (failure_ == StatusCode::Ok && active_)) {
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
