#include "segment_metadata.hpp"

#include <algorithm>
#include <cassert>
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

}  // namespace

Result<std::uint64_t> unsettled_record_count(const SegmentMetadataSnapshot& snapshot) {
    if (snapshot.written > snapshot.accepted ||
        snapshot.known_failed > snapshot.accepted - snapshot.written ||
        snapshot.unknown > snapshot.accepted - snapshot.written - snapshot.known_failed) {
        return Status(StatusCode::DataLoss, {});
    }
    return snapshot.accepted - snapshot.written - snapshot.known_failed - snapshot.unknown;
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
    std::uint64_t first_receive{std::numeric_limits<std::uint64_t>::max()};
    std::uint64_t last_receive{0};
    std::int64_t min_realtime{std::numeric_limits<std::int64_t>::max()};
    std::int64_t max_realtime{std::numeric_limits<std::int64_t>::min()};
    std::uint64_t first_recording{std::numeric_limits<std::uint64_t>::max()};
    std::uint64_t last_recording{0};
};

RecordSettlement::RecordSettlement(
    std::shared_ptr<SegmentMetadataState> state, std::size_t stream) noexcept
: state_(std::move(state)), stream_(stream) {}

RecordSettlement::RecordSettlement(RecordSettlement&& other) noexcept
: state_(std::move(other.state_)), stream_(other.stream_), native_entered_(other.native_entered_) {}

RecordSettlement& RecordSettlement::operator=(RecordSettlement&& other) noexcept {
    if (this != &other) {
        abandon();
        state_ = std::move(other.state_);
        stream_ = other.stream_;
        native_entered_ = other.native_entered_;
    }
    return *this;
}

RecordSettlement::~RecordSettlement() noexcept { abandon(); }

void RecordSettlement::abandon() noexcept {
    if (!state_) {
        return;
    }
    auto state = std::move(state_);
    std::lock_guard<std::mutex> lock(state->mutex);
    ++state->facts.unresolved_owners;
}

RecordSettlement::operator bool() const noexcept { return static_cast<bool>(state_); }

Result<void> RecordSettlement::mark_native_entered() {
    if (!state_ || native_entered_) {
        return Status(StatusCode::InvalidState, {});
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    ++state_->facts.native_inflight;
    native_entered_ = true;
    return {};
}

Result<void> RecordSettlement::finish(RecordSettlementKind kind, std::uint64_t logical_bytes) {
    if (!state_) {
        return Status(StatusCode::InvalidState, {});
    }
    if (kind != RecordSettlementKind::Written && kind != RecordSettlementKind::KnownFailed &&
        kind != RecordSettlementKind::Unknown) {
        return Status(StatusCode::InvalidArgument, {});
    }
    if (!native_entered_ && kind != RecordSettlementKind::KnownFailed) {
        return Status(StatusCode::InvalidState, {});
    }
    auto state = state_;
    std::lock_guard<std::mutex> lock(state->mutex);
    if (kind == RecordSettlementKind::Written &&
        logical_bytes > std::numeric_limits<std::uint64_t>::max() - state->facts.logical_bytes) {
        return Status(StatusCode::DataLoss, {});
    }
    state_.reset();
    auto& coverage = state->streams[stream_];
    if (native_entered_) {
        --state->facts.native_inflight;
    }
    switch (kind) {
        case RecordSettlementKind::Written:
            state->facts.logical_bytes += logical_bytes;
            ++coverage.consumed;
            ++state->facts.written;
            break;
        case RecordSettlementKind::KnownFailed:
            ++coverage.known_unconsumed;
            ++state->facts.known_failed;
            break;
        case RecordSettlementKind::Unknown:
            ++coverage.unknown;
            ++state->facts.unknown;
            break;
    }
    return {};
}

RecordMetadataReservation::RecordMetadataReservation(
    std::shared_ptr<SegmentMetadataState> state, std::size_t stream, std::size_t descriptor,
    time::ClockSample received, std::uint64_t recording_ns) noexcept
: state_(std::move(state)),
  stream_(stream),
  descriptor_(descriptor),
  received_(received),
  recording_ns_(recording_ns) {}

RecordMetadataReservation::RecordMetadataReservation(RecordMetadataReservation&& other) noexcept
: state_(std::move(other.state_)),
  stream_(other.stream_),
  descriptor_(other.descriptor_),
  received_(other.received_),
  recording_ns_(other.recording_ns_) {}

RecordMetadataReservation::~RecordMetadataReservation() noexcept {
    if (state_) {
        std::lock_guard<std::mutex> lock(state_->mutex);
        --state_->facts.pending_admissions;
    }
}

RecordSettlement RecordMetadataReservation::accept(std::uint64_t sequence) noexcept {
    assert(state_ && sequence != 0);
    auto state = std::move(state_);
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        assert(!state->facts.closed);
        auto& coverage = state->streams[stream_];
        assert(coverage.accepted == 0 || sequence > coverage.last_sequence);
        --state->facts.pending_admissions;
        ++state->facts.accepted;

        if (coverage.accepted == 0) {
            coverage.first_sequence = sequence;
        }
        ++coverage.accepted;
        coverage.last_sequence = sequence;
        ++state->descriptors[descriptor_].facts->accepted_records;

        state->first_receive = std::min(state->first_receive, received_.monotonic_ns);
        state->last_receive = std::max(state->last_receive, received_.monotonic_ns);
        state->min_realtime = std::min(state->min_realtime, received_.realtime_ns);
        state->max_realtime = std::max(state->max_realtime, received_.realtime_ns);
        state->first_recording = std::min(state->first_recording, recording_ns_);
        state->last_recording = std::max(state->last_recording, recording_ns_);
    }
    return RecordSettlement(std::move(state), stream_);
}

DescriptorMetadataReservation::DescriptorMetadataReservation(
    std::shared_ptr<SegmentMetadataState> state, std::size_t descriptor) noexcept
: state_(std::move(state)), descriptor_(descriptor) {}

DescriptorMetadataReservation::DescriptorMetadataReservation(
    DescriptorMetadataReservation&& other) noexcept
: state_(std::move(other.state_)),
  descriptor_(other.descriptor_),
  transferred_(other.transferred_) {}

DescriptorMetadataReservation::~DescriptorMetadataReservation() noexcept {
    if (!state_) {
        return;
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    --state_->facts.pending_descriptors;
    if (!transferred_) {
        auto& entry = state_->descriptors[descriptor_];
        state_->facts.reserved_manifest_bytes -= entry.reserved_bytes;
        entry.reserved_bytes = 0;
        entry.facts.reset();
        --state_->facts.descriptors;
    }
}

void DescriptorMetadataReservation::transfer() noexcept {
    assert(state_ && !transferred_);
    transferred_ = true;
}

Result<void> DescriptorMetadataReservation::mark_prepared() {
    if (!state_ || !transferred_) {
        return Status(StatusCode::InvalidState, {});
    }
    auto state = std::move(state_);
    std::lock_guard<std::mutex> lock(state->mutex);
    state->descriptors[descriptor_].ready = true;
    --state->facts.pending_descriptors;
    return {};
}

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

Result<DescriptorMetadataReservation> SegmentMetadata::reserve_descriptor(
    data::ManifestDescriptor facts) {
    if (facts.accepted_records != 0) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto descriptor_bytes = data::manifest_descriptor_upper_bound(facts, state_->limits);
    if (!descriptor_bytes.ok()) {
        return descriptor_bytes.status();
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->facts.closed) {
        return Status(StatusCode::InvalidState, {});
    }
    if (std::none_of(state_->streams.begin(), state_->streams.end(), [&](const auto& stream) {
            return stream.stream_id == facts.stream_id;
        })) {
        return Status(StatusCode::InvalidArgument, {});
    }
    for (const auto& entry : state_->descriptors) {
        if (entry.facts && entry.facts->stream_id == facts.stream_id &&
            entry.facts->descriptor_id == facts.descriptor_id) {
            return Status(StatusCode::Conflict, {});
        }
    }
    const std::size_t used_bytes =
        state_->facts.base_manifest_bytes + state_->facts.reserved_manifest_bytes;
    if (descriptor_bytes.value() > state_->limits.max_bytes - used_bytes) {
        return Status(
            StatusCode::ResourceExhausted,
            "Cumulative Manifest descriptor budget exceeds max_manifest_bytes");
    }
    for (std::size_t index = 0; index < state_->descriptors.size(); ++index) {
        auto& entry = state_->descriptors[index];
        if (!entry.facts) {
            entry.facts.emplace(std::move(facts));
            entry.reserved_bytes = descriptor_bytes.value();
            entry.ready = false;
            state_->facts.reserved_manifest_bytes += entry.reserved_bytes;
            ++state_->facts.descriptors;
            ++state_->facts.pending_descriptors;
            return DescriptorMetadataReservation(state_, index);
        }
    }
    return Status(StatusCode::ResourceExhausted, {});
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
    if (state_->facts.accepted >= state_->max_records) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    if (kind == RecordSettlementKind::Written &&
        logical_bytes > std::numeric_limits<std::uint64_t>::max() - state_->facts.logical_bytes) {
        return Status(StatusCode::DataLoss, {});
    }
    if (stream->accepted == 0) {
        stream->first_sequence = sequence;
    }
    ++stream->accepted;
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
        case RecordSettlementKind::Written:
            state_->facts.logical_bytes += logical_bytes;
            ++stream->consumed;
            ++state_->facts.written;
            break;
        case RecordSettlementKind::KnownFailed:
            ++stream->known_unconsumed;
            ++state_->facts.known_failed;
            break;
        case RecordSettlementKind::Unknown:
            ++stream->unknown;
            ++state_->facts.unknown;
            break;
    }
    return {};
}

Result<RecordMetadataReservation> SegmentMetadata::reserve_record(
    StreamId stream_id, rodaq_descriptor_id_t descriptor_id, const time::ClockSample& received,
    std::uint64_t recording_ns) {
    if (received.monotonic_ns < state_->identity.playback_anchor.monotonic_ns) {
        return Status(StatusCode::InvalidArgument, {});
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->facts.closed) {
        return Status(StatusCode::InvalidState, {});
    }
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
    if (state_->facts.pending_admissions >= 65536 ||
        state_->facts.accepted >= state_->max_records ||
        state_->facts.pending_admissions >= state_->max_records - state_->facts.accepted) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    ++state_->facts.pending_admissions;
    return RecordMetadataReservation(
        state_, static_cast<std::size_t>(stream - state_->streams.begin()),
        static_cast<std::size_t>(descriptor - state_->descriptors.begin()), received, recording_ns);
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
    std::optional<OutputSummary> output_summary) const {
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
            if (!facts.closed || facts.accepted == 0 || facts.pending_admissions != 0 ||
                facts.pending_descriptors != 0 || facts.native_inflight != 0 ||
                facts.unresolved_owners != 0 || facts.written > facts.accepted ||
                facts.known_failed > facts.accepted - facts.written ||
                facts.unknown != facts.accepted - facts.written - facts.known_failed) {
                return Status(StatusCode::InvalidState, {});
            }
            manifest.identity = state_->identity;
            manifest.identity.committed_at = committed_at;
            manifest.logical_bytes = facts.logical_bytes;
            manifest.files = std::move(files);
            for (const auto& stream : state_->streams) {
                if (stream.accepted != 0) {
                    manifest.input_coverage.push_back(stream);
                }
            }
            for (const auto& descriptor : state_->descriptors) {
                if (descriptor.facts && descriptor.facts->accepted_records != 0) {
                    manifest.descriptors.push_back(*descriptor.facts);
                }
            }
            manifest.output_summary = output_summary ? std::move(*output_summary)
                                                     : OutputSummary{"record", facts.written, 0, 0};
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
