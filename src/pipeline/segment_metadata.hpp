#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "../data/manifest.hpp"

namespace rodaq::pipeline {

struct SegmentMetadataState;
class SegmentMetadata;

// Core consumption facts are mutually exclusive per accepted input. Written is
// deliberately not a synonym for a Storage output unit: only an actual consume
// return may settle a prefix.
enum class RecordSettlementKind { Consumed, KnownUnconsumed, Unknown };

struct SegmentMetadataSnapshot {
    std::uint64_t accepted{0};
    std::uint64_t consumed{0};
    std::uint64_t known_unconsumed{0};
    std::uint64_t unknown{0};
    std::uint64_t logical_bytes{0};
    std::uint32_t pending_descriptors{0};
    std::uint32_t descriptors{0};
    std::size_t base_manifest_bytes{0};
    std::size_t reserved_manifest_bytes{0};
    bool closed{false};
    // Latest valid Storage usage/output snapshot for this Segment. A failed or
    // invalid query is never projected as a fabricated zero.
    std::uint64_t file_bytes{0};
    std::uint64_t seal_reserve_bytes{0};
    std::uint64_t buffered_bytes{0};
    std::uint32_t file_count{0};
    std::uint32_t dir_count{0};
    bool seal_ready{false};
    bool has_output_data{false};
    std::optional<OutputSummary> current_output;
    // Final Storage output facts collected once on the seal/abort path.
    std::optional<OutputSummary> final_output;
    bool final_output_unknown{false};
    StatusCode first_failure_status{StatusCode::Ok};
};

// Pending settlement count, or DataLoss when the counters are impossible.
Result<std::uint64_t> unsettled_record_count(const SegmentMetadataSnapshot& snapshot);

// Per-Segment fixed metadata capacity. This is not Admission authority: the
// Writer attributes only inputs that actually reached this Segment.
class SegmentMetadata {
public:
    static Result<SegmentMetadata> create(
        data::ManifestIdentity identity, std::vector<StreamId> streams,
        const storage::PrepareConfig& envelope, data::ManifestLimits limits);
    SegmentMetadata(const SegmentMetadata&) = delete;
    SegmentMetadata& operator=(const SegmentMetadata&) = delete;
    SegmentMetadata(SegmentMetadata&&) noexcept = default;
    SegmentMetadata& operator=(SegmentMetadata&&) noexcept = default;

    // Idempotent Writer-side registration of an already-bound Descriptor.
    Result<void> ensure_descriptor(data::ManifestDescriptor facts);
    // Post-consume attribution. Exactly one call per attributed input.
    Result<void> attribute_record(
        StreamId stream_id, rodaq_descriptor_id_t descriptor_id, std::uint64_t sequence,
        const time::ClockSample& received, std::uint64_t recording_offset_ns,
        RecordSettlementKind kind, std::uint64_t logical_bytes);
    void observe_usage(const storage::SegmentUsage& usage) noexcept;
    // Validates and records the latest trusted current Storage output facts.
    // A violation of the owner cross-snapshot contract (unit drift, decreasing
    // output_failures, mutable first failure) returns DataLoss without mutating
    // the trusted snapshot.
    Result<void> observe_output(
        OutputSummary summary, std::uint64_t buffered_bytes, StatusCode first_failure) noexcept;
    // Validates and records the single final Storage output fact set after a
    // real Seal/Abort. Same cross-snapshot checks; an invalid final fact set is
    // never stored and the caller must treat the final output as unknown.
    Result<void> finalize_output(
        OutputSummary summary, std::uint64_t buffered_bytes, StatusCode first_failure) noexcept;
    void record_final_output_unknown() noexcept;
    void record_first_failure(StatusCode status) noexcept;
    void invalidate_current_output(StatusCode status) noexcept;
    void close_admission();
    SegmentMetadataSnapshot snapshot() const;
    Result<data::SegmentManifest> capture_manifest(
        std::vector<data::FileEvidence> files, WallTime committed_at,
        OutputSummary output_summary) const;
    std::uint64_t segment_id() const noexcept;
    TaskId task_id() const noexcept;
    const data::ManifestLimits& limits() const noexcept;

private:
    explicit SegmentMetadata(std::shared_ptr<SegmentMetadataState> state) noexcept;

    std::shared_ptr<SegmentMetadataState> state_;
};

}  // namespace rodaq::pipeline
