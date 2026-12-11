#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <string_view>

#include <rodaq/canonical/validation.hpp>
#include <rodaq/plugin/abi.hpp>
#include <rodaq/storage/types.hpp>

namespace rodaq::storage::abi {

inline bool valid_prepare(const PrepareConfig* config) noexcept {
    return plugin::abi::readable(config) && config->max_record_bytes != 0 &&
           config->max_record_bytes <= UINT32_MAX && config->max_batch_bytes != 0 &&
           config->max_record_bytes <= config->max_batch_bytes &&
           config->max_segment_file_bytes != 0 && config->max_segment_input_bytes != 0 &&
           config->max_segment_records != 0 && config->max_schema_bytes != 0 &&
           config->max_descriptor_metadata_bytes != 0 && config->max_batch_records != 0 &&
           config->max_descriptors_per_segment != 0 && config->max_prepared_descriptors != 0 &&
           config->max_files != 0 && config->max_tree_depth != 0 &&
           config->max_relative_path_bytes != 0 && config->max_relative_path_bytes < UINT32_MAX &&
           config->max_total_path_bytes >= config->max_relative_path_bytes &&
           config->reserved0 == 0;
}

inline bool valid_record(const Record& record) noexcept {
    return record.header.struct_size == sizeof(record) && record.stream_id != 0 &&
           record.descriptor_id != 0 &&
           (record.payload.size == 0 || record.payload.data != nullptr) &&
           record.has_publish_time <= 1 &&
           (record.has_publish_time != 0 || record.publish_time == 0) &&
           std::all_of(std::begin(record.reserved), std::end(record.reserved), [](auto byte) {
               return byte == 0;
           });
}

inline bool valid_batch(Batch batch) noexcept {
    if (batch.count == 0 || batch.records == nullptr ||
        reinterpret_cast<std::uintptr_t>(batch.records) % alignof(Record) != 0) {
        return false;
    }
    for (std::uint32_t i = 0; i < batch.count; ++i) {
        if (!valid_record(batch.records[i])) {
            return false;
        }
    }
    return true;
}

inline bool valid_outcome(
    rodaq_status_code_t code, const BatchResult& result, std::uint32_t count) noexcept {
    if (!plugin::abi::known_status(code) || result.header.struct_size < sizeof(result) ||
        result.reserved0 != 0 || result.consumed_prefix > count) {
        return false;
    }
    if (result.progress != RODAQ_STORAGE_PROGRESS_COMPLETE &&
        result.progress != RODAQ_STORAGE_PROGRESS_LEGAL_BOUNDARY) {
        return false;
    }
    if (code == RODAQ_STATUS_OK) {
        if (result.progress == RODAQ_STORAGE_PROGRESS_COMPLETE) {
            return result.consumed_prefix == count && result.tail_state == RODAQ_STORAGE_TAIL_NONE;
        }
        if (result.consumed_prefix == count) {
            return result.tail_state == RODAQ_STORAGE_TAIL_NONE;
        }
        return result.tail_state == RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED;
    }
    if (result.progress != RODAQ_STORAGE_PROGRESS_COMPLETE) {
        return false;
    }
    if (result.consumed_prefix == count) {
        return result.tail_state == RODAQ_STORAGE_TAIL_NONE;
    }
    return result.tail_state == RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED ||
           result.tail_state == RODAQ_STORAGE_TAIL_UNKNOWN;
}

inline bool valid_descriptor(const StreamDescriptor* descriptor) noexcept {
    return plugin::abi::readable(descriptor) && descriptor->descriptor_id != 0 &&
           descriptor->stream_id != 0 && canonical::valid_descriptor_fields(*descriptor);
}

inline bool valid_segment(const SegmentSpec* segment) noexcept {
    return plugin::abi::readable(segment) && segment->segment_id != 0 &&
           plugin::abi::valid_string(segment->staging_directory) &&
           segment->staging_directory.size != 0 &&
           std::memchr(segment->staging_directory.data, 0, segment->staging_directory.size) ==
               nullptr;
}

inline bool valid_usage(const SegmentUsage& usage) noexcept {
    return usage.header.struct_size >= sizeof(usage) && usage.seal_ready <= 1 &&
           usage.has_output_data <= 1 &&
           std::all_of(std::begin(usage.reserved), std::end(usage.reserved), [](auto byte) {
               return byte == 0;
           });
}

inline bool valid_output_facts(const OutputFacts& facts) noexcept {
    if (facts.header.struct_size != sizeof(facts) || facts.reserved0 != 0 || facts.reserved1 != 0) {
        return false;
    }
    const auto* nul = static_cast<const char*>(std::memchr(facts.unit_name, '\0', 32));
    if (nul == nullptr) {
        return false;
    }
    const auto length = static_cast<std::size_t>(nul - facts.unit_name);
    if (length == 0 || length > 31) {
        return false;
    }
    for (std::size_t i = 0; i < length; ++i) {
        const auto byte = static_cast<unsigned char>(facts.unit_name[i]);
        if (byte < 0x21 || byte > 0x7e) {
            return false;
        }
    }
    if (!plugin::abi::known_status(facts.first_failure_status)) {
        return false;
    }
    return (facts.output_failures == 0) == (facts.first_failure_status == RODAQ_STATUS_OK);
}

inline bool valid_seal_reason(SealReason reason) noexcept {
    return reason >= RODAQ_SEAL_REASON_ROTATION && reason <= RODAQ_SEAL_REASON_SHUTDOWN;
}

inline bool valid_relative_path(
    std::string_view path, std::uint32_t max_depth = 0,
    std::uint32_t* out_depth = nullptr) noexcept {
    if (path.empty() || path.front() == '/' || path.back() == '/' ||
        plugin::abi::utf8_prefix(path, path.size()) != path.size()) {
        return false;
    }
    for (char ch : path) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20 || byte == 0x7f || ch == '\\') {
            return false;
        }
    }
    if (path == "manifest.json" || path.rfind("manifest.json/", 0) == 0) {
        return false;
    }
    std::uint32_t depth = 0;
    std::size_t pos = 0;
    while (pos < path.size()) {
        const auto slash = path.find('/', pos);
        const auto component =
            slash == std::string_view::npos ? path.substr(pos) : path.substr(pos, slash - pos);
        if (component.empty() || component.size() > 255 || component == "." || component == "..") {
            return false;
        }
        ++depth;
        if (max_depth != 0 && depth > max_depth) {
            return false;
        }
        if (slash == std::string_view::npos) {
            break;
        }
        pos = slash + 1;
    }
    if (out_depth != nullptr) {
        *out_depth = depth;
    }
    return depth > 0;
}

inline bool paths_conflict(std::string_view left, std::string_view right) noexcept {
    if (left == right) {
        return true;
    }
    const auto shorter = left.size() < right.size() ? left : right;
    const auto longer = left.size() < right.size() ? right : left;
    return longer.size() > shorter.size() && longer[shorter.size()] == '/' &&
           longer.compare(0, shorter.size(), shorter) == 0;
}

inline bool valid_sealed_files(
    const SegmentSealResult& result, std::uint32_t max_depth = 0) noexcept {
    if (!valid_output_facts(result.final_output) || result.final_output.buffered_bytes != 0 ||
        result.final_output.output_failures != 0) {
        return false;
    }
    if (result.files.empty()) {
        return result.total_physical_bytes == 0 && result.final_output.output_units == 0;
    }
    std::uint64_t total = 0;
    for (std::size_t i = 0; i < result.files.size(); ++i) {
        const auto& file = result.files[i];
        if (!valid_relative_path(file.relative_path, max_depth) ||
            file.physical_size > std::numeric_limits<std::uint64_t>::max() - total) {
            return false;
        }
        total += file.physical_size;
        for (std::size_t previous = 0; previous < i; ++previous) {
            if (paths_conflict(result.files[previous].relative_path, file.relative_path)) {
                return false;
            }
        }
    }
    return total == result.total_physical_bytes;
}

inline bool valid_boundary_action(BoundaryAction action) noexcept {
    return action == RODAQ_BOUNDARY_FINISH_UNIT || action == RODAQ_BOUNDARY_DISCARD_UNIT ||
           action == RODAQ_BOUNDARY_BEGIN_UNIT;
}

inline bool valid_boundary_effect(BoundaryEffect effect) noexcept {
    return effect == RODAQ_BOUNDARY_EFFECT_CONTINUED ||
           effect == RODAQ_BOUNDARY_EFFECT_SEAL_SEGMENT ||
           effect == RODAQ_BOUNDARY_EFFECT_ABORT_SEGMENT;
}

inline bool valid_boundary_command(const BoundaryCommand* command) noexcept {
    return plugin::abi::readable(command) && valid_boundary_action(command->action) &&
           command->reserved0 == 0 && canonical::valid_descriptor_metadata(command->metadata) &&
           command->metadata.json.size <= 65536;
}

inline bool valid_boundary_result(
    rodaq_status_code_t code, BoundaryAction action, const BoundaryResult& result) noexcept {
    if (result.header.struct_size < sizeof(result) || result.reserved0 != 0) {
        return false;
    }
    if (code != RODAQ_STATUS_OK) {
        return true;
    }
    if (!valid_boundary_effect(result.effect)) {
        return false;
    }
    return action != RODAQ_BOUNDARY_BEGIN_UNIT || result.effect == RODAQ_BOUNDARY_EFFECT_CONTINUED;
}

}  // namespace rodaq::storage::abi
