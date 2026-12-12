#pragma once

#include <rodaq/daq/runtime.hpp>

#include <algorithm>
#include <cstdint>
#include <limits>

namespace rodaq::internal {

// The deployment parser and direct Core callers must reject the same impossible
// profiles before creating state, acquiring a volume, or allocating worker lanes.
inline bool valid_record_resources(const DaqResourceProfile& profile) noexcept {
    constexpr auto kMaxSlots = 65536U;
    constexpr auto kMaxRecordSize = std::numeric_limits<std::uint32_t>::max();
    const auto page = profile.payload_min_chunk_bytes;
    if (page < 256 || page > 1024 * 1024 || (page & (page - 1)) != 0 ||
        profile.payload_pool_bytes % page != 0 || profile.payload_pool_bytes / page > kMaxSlots ||
        profile.payload_max_chunks == 0 || profile.payload_max_chunks > kMaxSlots) {
        return false;
    }

    return profile.max_records > 0 && profile.max_records <= kMaxRecordSize &&
           profile.queue_capacity > 0 && profile.queue_capacity <= kMaxSlots &&
           profile.control_queue_capacity > 0 && profile.control_queue_capacity <= kMaxSlots &&
           profile.callback_concurrency > 0 && profile.callback_concurrency <= 1024 &&
           profile.max_payload_bytes > 0 && profile.max_payload_bytes <= kMaxRecordSize &&
           profile.max_payload_bytes <= profile.max_logical_bytes &&
           profile.max_logical_bytes <= profile.payload_pool_bytes &&
           profile.max_segment_records > 0 && profile.max_batch_records > 0 &&
           profile.max_batch_records <= kMaxSlots &&
           profile.max_payload_bytes <= profile.max_batch_input_bytes &&
           profile.max_batch_input_bytes <= profile.max_segment_input_bytes;
}

inline bool valid_resource_profile(
    const DaqResourceProfile& profile, const DaqVolumePolicy& volume) noexcept {
    constexpr auto kMaxMetadataBytes = 128U * 1024;
    constexpr auto kMaxManifestBytes = 64U * 1024 * 1024;
    constexpr auto kMaxTotalPathBytes = 16U * 1024 * 1024;
    if (profile.name.empty() || profile.name.size() > 128 || !valid_record_resources(profile) ||
        profile.max_streams == 0 || profile.max_streams > 1024 || profile.max_descriptors == 0 ||
        profile.max_descriptors > 1024 || profile.max_prepared_descriptors == 0 ||
        profile.max_prepared_descriptors > 65536 || profile.max_descriptor_metadata_bytes == 0 ||
        profile.max_descriptor_metadata_bytes > kMaxMetadataBytes) {
        return false;
    }

    if (profile.max_segment_file_count == 0 || profile.max_segment_file_count > 4096 ||
        profile.max_segment_dir_count > 4096 || profile.max_tree_depth == 0 ||
        profile.max_tree_depth > 64 || profile.max_relative_path_bytes == 0 ||
        profile.max_relative_path_bytes > 4096 ||
        profile.max_total_path_bytes < profile.max_relative_path_bytes ||
        profile.max_total_path_bytes > kMaxTotalPathBytes) {
        return false;
    }

    // Rotation needs space for both segments. Input bytes are a separate workload limit.
    const auto budget = std::min(volume.max_commit_bytes, volume.max_managed_bytes) / 2;
    const auto physical = profile.max_segment_physical_bytes;
    return physical > 0 && physical <= budget && profile.max_manifest_bytes > 0 &&
           profile.max_manifest_bytes <= kMaxManifestBytes &&
           profile.max_manifest_bytes <= budget - physical &&
           physical <= profile.segment_reservation_bytes &&
           profile.max_manifest_bytes <= profile.segment_reservation_bytes - physical;
}

}  // namespace rodaq::internal
