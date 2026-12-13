#include "segment_metadata.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <new>
#include <optional>
#include <utility>
#include <vector>

namespace rodaq::pipeline {
namespace {

struct DescriptorEntry {
    std::optional<data::ManifestDescriptor> facts;
    std::size_t reserved_bytes{0};
    bool ready{false};
};

// Owner cross-snapshot contract (Pipeline §5.1.1): unit_name is stable within a
// Segment, output_failures never decreases, and the first non-OK failure status
// is latched. output_units/buffered_bytes may legitimately move in either
// direction (for example a legal domain discard).
StatusCode validate_output_observation(
    const SegmentMetadataSnapshot& trusted, const OutputSummary& next, StatusCode first_failure,
    StatusCode first_storage_failure) noexcept {
    if ((next.output_failures == 0) != (first_failure == StatusCode::Ok)) {
        return StatusCode::DataLoss;
    }
    if (trusted.current_output.has_value()) {
        if (trusted.current_output->unit_name != next.unit_name) {
            return StatusCode::DataLoss;
        }
        if (next.output_failures < trusted.current_output->output_failures ||
            next.policy_unused < trusted.current_output->policy_unused) {
            return StatusCode::DataLoss;
        }
    }
    if (first_storage_failure != StatusCode::Ok && first_failure != first_storage_failure) {
        return StatusCode::DataLoss;
    }
    return StatusCode::Ok;
}

}  // namespace

Result<std::uint64_t> unsettled_record_count(const SegmentMetadataSnapshot& snapshot) {
    if (snapshot.consumed > snapshot.accepted ||
        snapshot.known_unconsumed > snapshot.accepted - snapshot.consumed ||
        snapshot.unknown > snapshot.accepted - snapshot.consumed - snapshot.known_unconsumed) {
        return Status(StatusCode::DataLoss, {});
    }
    return snapshot.accepted - snapshot.consumed - snapshot.known_unconsumed - snapshot.unknown;
}

struct SegmentMetadataState {
    data::ManifestIdentity identity;
    data::ManifestLimits limits;
    std::uint64_t max_records{0};
    std::uint32_t max_files{0};
    std::uint32_t max_path_bytes{0};
    std::vector<data::StreamCoverage> streams;
    std::vector<DescriptorEntry> descriptors;
    mutable std::mutex mutex;
    SegmentMetadataSnapshot facts;
    StatusCode first_storage_failure{StatusCode::Ok};
    std::uint64_t first_receive{std::numeric_limits<std::uint64_t>::max()};
    std::uint64_t last_receive{0};
    std::int64_t min_realtime{std::numeric_limits<std::int64_t>::max()};
    std::int64_t max_realtime{std::numeric_limits<std::int64_t>::min()};
    std::uint64_t first_recording{std::numeric_limits<std::uint64_t>::max()};
    std::uint64_t last_recording{0};
};

SegmentMetadata::SegmentMetadata(std::shared_ptr<SegmentMetadataState> state) noexcept
: state_(std::move(state)) {}

Result<SegmentMetadata> SegmentMetadata::create(
    data::ManifestIdentity identity, std::vector<StreamId> streams,
    const storage::PrepareConfig& envelope, data::ManifestLimits limits) {
    if (streams.empty() || streams.size() > limits.max_streams ||
        envelope.max_segment_records == 0 || envelope.max_files == 0 ||
        envelope.max_files > limits.max_files || envelope.max_relative_path_bytes == 0 ||
        envelope.max_relative_path_bytes > 4096) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto valid_limits = data::validate_manifest_limits(limits);
    if (!valid_limits.ok()) {
        return valid_limits.status();
    }
    auto valid_id = data::validate_manifest_identity(identity);
    if (!valid_id.ok()) {
        return valid_id.status();
    }
    try {
        std::sort(streams.begin(), streams.end());
        if (streams.front() == 0 ||
            std::adjacent_find(streams.begin(), streams.end()) != streams.end()) {
            return Status(StatusCode::InvalidArgument, {});
        }
        data::ManifestLimits effective_limits = limits;
        effective_limits.max_files = envelope.max_files;
        effective_limits.max_dirs = envelope.max_dirs;
        effective_limits.max_tree_depth = envelope.max_tree_depth;
        effective_limits.max_relative_path_bytes = envelope.max_relative_path_bytes;
        effective_limits.max_total_path_bytes = envelope.max_total_path_bytes;
        auto base_bytes =
            data::manifest_base_upper_bound(identity, streams.size(), effective_limits);
        if (!base_bytes.ok()) {
            return base_bytes.status();
        }
        if (base_bytes.value() > limits.max_bytes) {
            return Status(
                StatusCode::ResourceExhausted,
                "Manifest base/coverage/file upper bound exceeds max_manifest_bytes");
        }
        auto state = std::make_shared<SegmentMetadataState>();
        state->identity = std::move(identity);
        state->limits = limits;
        state->max_records = envelope.max_segment_records;
        state->max_files = envelope.max_files;
        state->max_path_bytes = envelope.max_relative_path_bytes;
        state->facts.base_manifest_bytes = base_bytes.value();
        state->streams.reserve(streams.size());
        for (const auto id : streams) {
            data::StreamCoverage entry;
            entry.stream_id = id;
            state->streams.push_back(entry);
        }
        state->descriptors.resize(limits.max_descriptors);
        return SegmentMetadata(std::move(state));
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<void> SegmentMetadata::ensure_descriptor(data::ManifestDescriptor facts) {
    if (facts.accepted_records != 0) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto descriptor_bytes = data::manifest_descriptor_upper_bound(facts, state_->limits);
    if (!descriptor_bytes.ok()) {
        return descriptor_bytes.status();
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (std::none_of(state_->streams.begin(), state_->streams.end(), [&](const auto& stream) {
            return stream.stream_id == facts.stream_id;
        })) {
        return Status(StatusCode::InvalidArgument, {});
    }
    for (auto& entry : state_->descriptors) {
        if (entry.facts && entry.facts->stream_id == facts.stream_id &&
            entry.facts->descriptor_id == facts.descriptor_id) {
            if (entry.facts->schema_digest != facts.schema_digest ||
                entry.facts->channel_name != facts.channel_name) {
                return Status(StatusCode::Conflict, {});
            }
            entry.ready = true;
            return {};
        }
    }
    const std::size_t used_bytes =
        state_->facts.base_manifest_bytes + state_->facts.reserved_manifest_bytes;
    if (descriptor_bytes.value() > state_->limits.max_bytes - used_bytes) {
        return Status(
            StatusCode::ResourceExhausted,
            "Cumulative Manifest descriptor budget exceeds max_manifest_bytes");
    }
    for (auto& entry : state_->descriptors) {
        if (!entry.facts) {
            entry.facts.emplace(std::move(facts));
            entry.reserved_bytes = descriptor_bytes.value();
            entry.ready = true;
            state_->facts.reserved_manifest_bytes += entry.reserved_bytes;
            ++state_->facts.descriptors;
            return {};
        }
    }
    return Status(StatusCode::ResourceExhausted, {});
}

Result<void> SegmentMetadata::attribute_record(
    StreamId stream_id, rodaq_descriptor_id_t descriptor_id, std::uint64_t sequence,
    const time::ClockSample& received, std::uint64_t recording_offset_ns, RecordSettlementKind kind,
    std::uint64_t logical_bytes) {
    if (sequence == 0 || received.monotonic_ns < state_->identity.playback_anchor.monotonic_ns) {
        return Status(StatusCode::InvalidArgument, {});
    }
    // Closed admission forbids new recruitment, not attribution of Records
    // already accepted before the cut.
    std::lock_guard<std::mutex> lock(state_->mutex);
    const auto stream = std::find_if(
        state_->streams.begin(), state_->streams.end(),
        [&](const auto& entry) { return entry.stream_id == stream_id; });
    const auto descriptor = std::find_if(
        state_->descriptors.begin(), state_->descriptors.end(), [&](const auto& entry) {
            return entry.ready && entry.facts && entry.facts->stream_id == stream_id &&
                   entry.facts->descriptor_id == descriptor_id;
        });
    if (stream == state_->streams.end() || descriptor == state_->descriptors.end()) {
        return Status(StatusCode::InvalidState, {});
    }
    if (state_->facts.accepted >= state_->max_records ||
        (stream->accepted != 0 && sequence <= stream->last_sequence)) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    if (kind == RecordSettlementKind::Consumed &&
        logical_bytes > std::numeric_limits<std::uint64_t>::max() - state_->facts.logical_bytes) {
        return Status(StatusCode::DataLoss, {});
    }

    ++stream->accepted;
    if (stream->accepted == 1) {
        stream->first_sequence = sequence;
    }
    stream->last_sequence = sequence;
    ++state_->facts.accepted;
    ++descriptor->facts->accepted_records;
    state_->first_receive = std::min(state_->first_receive, received.monotonic_ns);
    state_->last_receive = std::max(state_->last_receive, received.monotonic_ns);
    state_->min_realtime = std::min(state_->min_realtime, received.realtime_ns);
    state_->max_realtime = std::max(state_->max_realtime, received.realtime_ns);
    state_->first_recording = std::min(state_->first_recording, recording_offset_ns);
    state_->last_recording = std::max(state_->last_recording, recording_offset_ns);

    switch (kind) {
        case RecordSettlementKind::Consumed:
            state_->facts.logical_bytes += logical_bytes;
            ++stream->consumed;
            ++state_->facts.consumed;
            break;
        case RecordSettlementKind::KnownUnconsumed:
            ++stream->known_unconsumed;
            ++state_->facts.known_unconsumed;
            break;
        case RecordSettlementKind::Unknown:
            ++stream->unknown;
            ++state_->facts.unknown;
            break;
    }
    return {};
}

void SegmentMetadata::observe_usage(const storage::SegmentUsage& usage) noexcept {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->facts.file_bytes = usage.file_bytes;
    state_->facts.seal_reserve_bytes = usage.seal_reserve_bytes;
    state_->facts.file_count = usage.file_count;
    state_->facts.dir_count = usage.dir_count;
    state_->facts.seal_ready = usage.seal_ready != 0;
    state_->facts.has_output_data = usage.has_output_data != 0;
}

Result<void> SegmentMetadata::observe_output(
    OutputSummary summary, std::uint64_t buffered_bytes, StatusCode first_failure) noexcept {
    std::lock_guard<std::mutex> lock(state_->mutex);
    const auto status = validate_output_observation(
        state_->facts, summary, first_failure, state_->first_storage_failure);
    if (status != StatusCode::Ok) {
        return Status(status, {});
    }
    if (first_failure != StatusCode::Ok) {
        state_->first_storage_failure = first_failure;
        if (state_->facts.first_failure_status == StatusCode::Ok) {
            state_->facts.first_failure_status = first_failure;
        }
    }
    state_->facts.current_output = std::move(summary);
    state_->facts.buffered_bytes = buffered_bytes;
    return {};
}

Result<void> SegmentMetadata::finalize_output(
    OutputSummary summary, std::uint64_t buffered_bytes, StatusCode first_failure) noexcept {
    std::lock_guard<std::mutex> lock(state_->mutex);
    const auto status = validate_output_observation(
        state_->facts, summary, first_failure, state_->first_storage_failure);
    if (status != StatusCode::Ok) {
        return Status(status, {});
    }
    if (first_failure != StatusCode::Ok) {
        state_->first_storage_failure = first_failure;
        if (state_->facts.first_failure_status == StatusCode::Ok) {
            state_->facts.first_failure_status = first_failure;
        }
    }
    state_->facts.final_output = std::move(summary);
    state_->facts.final_output_unknown = false;
    state_->facts.buffered_bytes = buffered_bytes;
    return {};
}

void SegmentMetadata::record_final_output_unknown() noexcept {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->facts.final_output.reset();
    state_->facts.final_output_unknown = true;
}

void SegmentMetadata::invalidate_current_output(StatusCode status) noexcept {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->facts.current_output.reset();
    if (state_->facts.first_failure_status == StatusCode::Ok) {
        state_->facts.first_failure_status = status;
    }
}

void SegmentMetadata::record_first_failure(StatusCode status) noexcept {
    if (status == StatusCode::Ok) {
        return;
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->facts.first_failure_status == StatusCode::Ok) {
        state_->facts.first_failure_status = status;
    }
}

void SegmentMetadata::close_admission() {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->facts.closed = true;
}

SegmentMetadataSnapshot SegmentMetadata::snapshot() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->facts;
}

Result<data::SegmentManifest> SegmentMetadata::capture_manifest(
    std::vector<data::FileEvidence> files, WallTime committed_at,
    OutputSummary output_summary) const {
    try {
        if (files.size() > state_->max_files ||
            std::any_of(files.begin(), files.end(), [&](const auto& file) {
                return file.relative_path.size() > state_->max_path_bytes;
            })) {
            return Status(StatusCode::DataLoss, {});
        }
        std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) {
            return a.relative_path < b.relative_path;
        });
        data::SegmentManifest manifest;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            const auto& facts = state_->facts;
            if (!facts.closed || facts.accepted == 0 || facts.pending_descriptors != 0 ||
                facts.consumed != facts.accepted || facts.known_unconsumed != 0 ||
                facts.unknown != 0 || output_summary.output_units == 0 ||
                output_summary.output_failures != 0) {
                return Status(StatusCode::InvalidState, {});
            }
            manifest.identity = state_->identity;
            manifest.identity.committed_at = committed_at;
            manifest.logical_bytes = facts.logical_bytes;
            manifest.files = std::move(files);
            for (const auto& stream : state_->streams) {
                if (stream.accepted != 0) {
                    if (stream.accepted != stream.consumed || stream.known_unconsumed != 0 ||
                        stream.unknown != 0) {
                        return Status(StatusCode::InvalidState, {});
                    }
                    manifest.input_coverage.push_back(stream);
                }
            }
            for (const auto& descriptor : state_->descriptors) {
                if (descriptor.facts && descriptor.facts->accepted_records != 0) {
                    manifest.descriptors.push_back(*descriptor.facts);
                }
            }
            manifest.output_summary = std::move(output_summary);
            manifest.first_receive_monotonic = state_->first_receive;
            manifest.last_receive_monotonic = state_->last_receive;
            manifest.min_receive_realtime = state_->min_realtime;
            manifest.max_receive_realtime = state_->max_realtime;
            manifest.recording_begin_ns = state_->first_recording;
            manifest.recording_end_ns = state_->last_recording;
        }
        auto valid = data::validate_manifest(manifest, state_->limits);
        if (!valid.ok()) {
            return valid.status().code() == StatusCode::InvalidArgument
                       ? Status(StatusCode::DataLoss, {})
                       : valid.status();
        }
        return manifest;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

std::uint64_t SegmentMetadata::segment_id() const noexcept { return state_->identity.segment_id; }

TaskId SegmentMetadata::task_id() const noexcept { return state_->identity.task_id; }

const data::ManifestLimits& SegmentMetadata::limits() const noexcept { return state_->limits; }

}  // namespace rodaq::pipeline
