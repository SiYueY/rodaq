#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <rodaq/data/data_service.hpp>
#include <rodaq/plugin/types.hpp>
#include <rodaq/storage/types.hpp>
#include <rodaq/task/types.hpp>

#include "../time/clock.hpp"
#include "managed_volume.hpp"
#include "sealed_files.hpp"

namespace rodaq::data {

inline constexpr std::uint32_t kDefaultMaxDescriptorMetadataBytes = 128 * 1024;
inline constexpr std::size_t kMaxDescriptorMetadataDepth = 16;
inline constexpr std::size_t kMaxDescriptorMetadataNodes = 16384;

// Schema bytes remain in the self-decoding Storage file set; Core records its
// own byte digest and generic bind-once Descriptor facts plus optional
// format-tagged compact-normalized JSON metadata.
struct ManifestDescriptor {
    StreamId stream_id{0};
    rodaq_descriptor_id_t descriptor_id{0};
    std::uint64_t accepted_records{0};
    std::string channel_name;
    std::string message_encoding;
    std::string schema_name;
    std::string schema_encoding;
    std::string schema_digest;
    std::uint32_t schema_size{0};
    std::string metadata_format;
    std::string metadata_json;
};

struct StreamCoverage {
    StreamId stream_id{0};
    std::uint64_t accepted{0};
    std::uint64_t consumed{0};
    std::uint64_t known_unconsumed{0};
    std::uint64_t unknown{0};
    std::uint64_t first_sequence{0};
    std::uint64_t last_sequence{0};
};

struct ManifestIdentity {
    std::uint64_t segment_id{0};
    TaskId task_id;
    PipelineId pipeline_id{0};
    std::string instance_id;
    std::uint64_t segment_sequence{0};
    WallTime committed_at;
    std::string config_version;
    std::string deployment_generation{"1"};
    ControlGeneration control_generation{0};
    VolumeId volume_id;
    plugin::PluginInfo acquisition;
    plugin::PluginInfo storage;
    std::string qualified_runtime_profile_id;
    std::string format;
    time::PlaybackAnchor playback_anchor;
};

struct SegmentManifest {
    ManifestIdentity identity;
    std::vector<FileEvidence> files;
    std::vector<ManifestDescriptor> descriptors;
    std::vector<StreamCoverage> input_coverage;
    OutputSummary output_summary;
    std::uint64_t first_receive_monotonic{0};
    std::uint64_t last_receive_monotonic{0};
    std::int64_t min_receive_realtime{0};
    std::int64_t max_receive_realtime{0};
    std::uint64_t recording_begin_ns{0};
    std::uint64_t recording_end_ns{0};
    std::uint64_t logical_bytes{0};
};

struct ManifestLimits {
    std::size_t max_bytes{1024 * 1024};
    std::uint32_t max_files{256};
    std::uint32_t max_dirs{256};
    std::uint32_t max_tree_depth{8};
    std::uint32_t max_relative_path_bytes{1024};
    std::uint32_t max_total_path_bytes{128 * 1024};
    std::uint32_t max_descriptors{1024};
    std::uint32_t max_streams{1024};
    std::uint32_t max_descriptor_metadata_bytes{kDefaultMaxDescriptorMetadataBytes};
};

Result<std::string> normalize_descriptor_metadata(
    std::string_view format, std::string_view json,
    std::uint32_t max_bytes = kDefaultMaxDescriptorMetadataBytes);

Result<ManifestDescriptor> capture_manifest_descriptor(
    const storage::StreamDescriptor& descriptor, std::uint64_t accepted_records,
    std::uint32_t max_schema_bytes = 1024 * 1024,
    std::uint32_t max_metadata_bytes = kDefaultMaxDescriptorMetadataBytes);

Result<std::size_t> manifest_base_upper_bound(
    const ManifestIdentity& identity, std::size_t stream_count, const ManifestLimits& limits);

Result<std::size_t> manifest_descriptor_upper_bound(
    const ManifestDescriptor& descriptor, const ManifestLimits& limits);

Result<void> validate_manifest_identity(const ManifestIdentity& identity);
Result<void> validate_manifest_limits(const ManifestLimits& limits);
Result<void> validate_manifest(const SegmentManifest& manifest, const ManifestLimits& limits);

Result<std::string> encode_manifest(const SegmentManifest& manifest, const ManifestLimits& limits);
Result<SegmentManifest> decode_manifest(std::string_view encoded, const ManifestLimits& limits);

}  // namespace rodaq::data
