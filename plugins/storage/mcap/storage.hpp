#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <rodaq/plugin/deadline.hpp>
#include <rodaq/storage/types.hpp>

#include "checked_sink.hpp"
#include "config.hpp"

namespace rodaq::mcap_storage {

// One actual Storage Writer lane owns all methods and file mutation. Single-file
// standard .mcap output only; Core owns Manifest, publication, and durability.
class StorageBackend {
public:
    explicit StorageBackend(
        CheckedSink::Write mcap_write = {}, CheckedSink::EndFault end_fault = {});
    StorageBackend(const StorageBackend&) = delete;
    StorageBackend& operator=(const StorageBackend&) = delete;
    ~StorageBackend() noexcept;

    Result<void> configure(std::string_view input);
    Result<void> prepare(const storage::PrepareConfig& config, plugin::Deadline);
    Result<void> prepare_descriptor(const storage::StreamDescriptor& descriptor, plugin::Deadline);
    Result<void> open_segment(const storage::SegmentSpec& segment, plugin::Deadline);
    storage::ConsumeOutcome consume_batch(storage::Batch batch, plugin::Deadline);
    Result<void> request_soft_cut();
    Result<storage::OutputFacts> output_facts() const;
    Result<storage::SegmentUsage> segment_usage() const;
    Result<storage::SegmentSealResult> seal_segment(storage::SealReason reason, plugin::Deadline);
    Result<void> abort_segment(plugin::Deadline);
    Result<void> quiesce(plugin::Deadline);

private:
    enum class Phase { New, Configured, Prepared, Open, Sealed, Failed, Stopped };
    struct Descriptor;
    struct SchemaLess {
        bool operator()(const Descriptor* left, const Descriptor* right) const;
    };
    using DescriptorKey = std::pair<rodaq_stream_id_t, rodaq_descriptor_id_t>;

    Result<void> materialize(Descriptor& descriptor);
    void fail(StatusCode error) noexcept;
    struct WriteBudget {
        std::uint64_t delta;
        std::uint64_t seal_reserve;
    };
    Result<WriteBudget> write_budget(
        const Descriptor& descriptor, std::uint64_t payload_bytes) const;

    CheckedSink::Write mcap_write_;
    CheckedSink::EndFault end_fault_;
    std::unique_ptr<CheckedSink> mcap_;
    std::unique_ptr<mcap::McapWriter> writer_;
    std::map<DescriptorKey, Descriptor> descriptors_;
    // Keys borrow immutable Schema templates from stable descriptor map nodes.
    // This index is cleared per Segment and destroyed before those owners.
    std::map<const Descriptor*, mcap::SchemaId, SchemaLess> schemas_;
    storage::PrepareConfig limits_{};
    McapConfig config_{};
    std::optional<std::string> segment_ros_distro_;
    Phase phase_{Phase::New};
    StatusCode failure_{StatusCode::Ok};
    std::uint64_t catalog_bytes_{0};
    std::uint64_t segment_id_{0};
    std::uint64_t written_records_{0};
    std::uint64_t input_bytes_{0};
    std::uint32_t channel_count_{0};
    std::uint64_t seal_reserve_{0};
    bool soft_cut_{false};
    std::string mcap_name_;
};

}  // namespace rodaq::mcap_storage
