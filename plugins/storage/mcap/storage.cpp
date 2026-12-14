#include "storage.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <new>
#include <tuple>
#include <unistd.h>

#include <rodaq/storage/validation.hpp>

#include "config.hpp"
#include "qos.hpp"

namespace rodaq::mcap_storage {
namespace {

constexpr std::string_view kLibrary = "rodaq/1.0";
constexpr std::string_view kRos2Profile = "ros2";
constexpr std::uint64_t kMaxSchemaBytes = 1024 * 1024;
constexpr std::uint64_t kMaxCatalogBytes = 64 * 1024 * 1024;
constexpr std::uint32_t kMaxDescriptors = 65535;

std::string text(rodaq_string_t value) { return {value.data, value.size}; }

bool add(std::uint64_t& target, std::uint64_t amount) noexcept {
    if (amount > std::numeric_limits<std::uint64_t>::max() - target) {
        return false;
    }
    target += amount;
    return true;
}

bool add_string(std::uint64_t& total, std::string_view value) noexcept {
    return value.size() <= std::numeric_limits<std::uint32_t>::max() && add(total, 4) &&
           add(total, value.size());
}

Result<std::uint64_t> schema_bytes(const mcap::Schema& schema) {
    std::uint64_t bytes = 9 + 2 + 4;
    if (!add_string(bytes, schema.name) || !add_string(bytes, schema.encoding) ||
        schema.data.size() > std::numeric_limits<std::uint32_t>::max() ||
        !add(bytes, schema.data.size())) {
        return Status(StatusCode::ResourceExhausted, "MCAP Schema length overflow");
    }
    return bytes;
}

template <typename Map>
Result<std::uint64_t> map_bytes(const Map& fields) {
    std::uint64_t bytes = 0;
    for (const auto& field : fields) {
        if (!add_string(bytes, field.first) || !add_string(bytes, field.second)) {
            return Status(StatusCode::ResourceExhausted, "MCAP map length overflow");
        }
    }
    if (bytes > std::numeric_limits<std::uint32_t>::max()) {
        return Status(StatusCode::ResourceExhausted, "MCAP map length overflow");
    }
    return bytes + 4;
}

Result<std::uint64_t> channel_bytes(const mcap::Channel& channel) {
    std::uint64_t bytes = 9 + 2 + 2;
    auto metadata = map_bytes(channel.metadata);
    if (!metadata.ok() || !add_string(bytes, channel.topic) ||
        !add_string(bytes, channel.messageEncoding) || !add(bytes, metadata.value())) {
        return Status(StatusCode::ResourceExhausted, "MCAP Channel length overflow");
    }
    return bytes;
}

bool same_schema(const mcap::Schema& a, const mcap::Schema& b) {
    return a.name == b.name && a.encoding == b.encoding && a.data == b.data;
}

Result<void> check_deadline(plugin::Deadline deadline) {
    auto remaining = deadline.remaining();
    if (!remaining.ok()) {
        return remaining.status();
    }
    if (remaining.value() <= std::chrono::nanoseconds::zero()) {
        return Status(StatusCode::DeadlineExceeded, {});
    }
    return {};
}

}  // namespace

struct StorageBackend::Descriptor {
    mcap::Schema schema;
    mcap::Channel channel;
    bool has_schema{false};
    std::optional<std::string> ros_distribution;
    std::uint64_t input_bytes{0};
    std::uint64_t segment{0};
    mcap::SchemaId schema_id{0};
    mcap::ChannelId channel_id{0};
    std::uint32_t next_sequence{0};
};

bool StorageBackend::SchemaLess::operator()(const Descriptor* left, const Descriptor* right) const {
    return std::tie(left->schema.name, left->schema.encoding, left->schema.data) <
           std::tie(right->schema.name, right->schema.encoding, right->schema.data);
}

StorageBackend::StorageBackend(CheckedSink::Write mcap_write, CheckedSink::EndFault end_fault)
: mcap_write_(std::move(mcap_write)), end_fault_(std::move(end_fault)) {}

StorageBackend::~StorageBackend() noexcept {
    if (writer_) {
        writer_->terminate();
        writer_.reset();
    }
}

void StorageBackend::fail(StatusCode error) noexcept {
    if (failure_ == StatusCode::Ok) {
        failure_ = error;
    }
    phase_ = Phase::Failed;
}

Result<void> StorageBackend::configure(std::string_view input) {
    if (phase_ != Phase::New) {
        return Status(StatusCode::InvalidState, {});
    }
    auto parsed = parse_config(input);
    if (!parsed.ok()) {
        return parsed.status();
    }
    config_ = std::move(parsed.value());
    phase_ = Phase::Configured;
    return {};
}

Result<void> StorageBackend::prepare(
    const storage::PrepareConfig& config, plugin::Deadline deadline) {
    if (phase_ != Phase::Configured) {
        return Status(StatusCode::InvalidState, {});
    }
    if (!storage::abi::valid_prepare(&config)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    if (auto ok = check_deadline(deadline); !ok.ok()) {
        return ok.status();
    }
    if (config.max_descriptors_per_segment > kMaxDescriptors || config.max_files < 1 ||
        config.max_relative_path_bytes < 25) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    limits_ = config;
    phase_ = Phase::Prepared;
    return {};
}

Result<void> StorageBackend::prepare_descriptor(
    const storage::StreamDescriptor& input, plugin::Deadline deadline) {
    if (phase_ != Phase::Prepared && phase_ != Phase::Open && phase_ != Phase::Sealed) {
        return Status(StatusCode::InvalidState, {});
    }
    if (input.schema.size > std::min<std::uint64_t>(kMaxSchemaBytes, limits_.max_schema_bytes) ||
        input.metadata.json.size >
            std::min(
                kMaxRos2MetadataBytes,
                static_cast<std::size_t>(limits_.max_descriptor_metadata_bytes))) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    if (!storage::abi::valid_descriptor(&input)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    const bool has_schema =
        input.schema_name.size != 0 || input.schema_encoding.size != 0 || input.schema.size != 0;
    if (config_.profile == McapProfile::Ros2) {
        if (input.schema.size == 0 || input.schema_name.size == 0 ||
            std::string_view(input.message_encoding.data, input.message_encoding.size) != "cdr") {
            return Status(StatusCode::InvalidArgument, {});
        }
        const std::string_view schema_enc(input.schema_encoding.data, input.schema_encoding.size);
        if (schema_enc != "ros2msg" && schema_enc != "ros2idl") {
            return Status(StatusCode::InvalidArgument, {});
        }
    } else if (has_schema && (input.schema_name.size == 0 || input.schema_encoding.size == 0)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    if (auto ok = check_deadline(deadline); !ok.ok()) {
        return ok.status();
    }
    const auto stream = descriptors_.lower_bound({input.stream_id, 0});
    if (stream != descriptors_.end() && stream->first.first == input.stream_id &&
        stream->first.second != input.descriptor_id) {
        return Status(StatusCode::Conflict, "MCAP Stream Descriptor is bound once per instance");
    }
    const DescriptorKey key{input.stream_id, input.descriptor_id};
    auto existing = descriptors_.find(key);
    if (existing == descriptors_.end() &&
        descriptors_.size() >=
            std::min<std::uint32_t>(kMaxDescriptors, limits_.max_prepared_descriptors)) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    Descriptor descriptor;
    descriptor.has_schema = has_schema;
    if (has_schema) {
        const std::string_view schema_view =
            input.schema.size != 0
                ? std::string_view(
                      reinterpret_cast<const char*>(input.schema.data), input.schema.size)
                : std::string_view("", 0);
        auto schema =
            mcap::Schema(text(input.schema_name), text(input.schema_encoding), schema_view);
        schema.id = 0;
        descriptor.schema = std::move(schema);
    }
    auto channel = mcap::Channel(text(input.channel_name), text(input.message_encoding), 0);
    channel.id = 0;
    descriptor.channel = std::move(channel);
    if (config_.profile == McapProfile::Ros2) {
        auto ros2_meta = parse_ros2_metadata(input.metadata);
        if (!ros2_meta.ok()) {
            return ros2_meta.status();
        }
        // Cell 5: explicit ros_distro conflicts with descriptor subscription.ros_distribution.
        if (config_.ros_distro.has_value() && ros2_meta.value().ros_distribution.has_value() &&
            *config_.ros_distro != *ros2_meta.value().ros_distribution) {
            return Status(
                StatusCode::Conflict,
                "Configured MCAP ros_distro conflicts with descriptor ros_distribution");
        }
        // If an Open segment already emitted rosbag2/ROS_DISTRO, forbid conflicting late stream.
        if (phase_ == Phase::Open && segment_ros_distro_.has_value() &&
            ros2_meta.value().ros_distribution.has_value() &&
            *segment_ros_distro_ != *ros2_meta.value().ros_distribution) {
            return Status(
                StatusCode::Conflict,
                "Late descriptor ros_distribution conflicts with open MCAP segment ROS_DISTRO");
        }
        if (phase_ == Phase::Open && segment_ros_distro_ && !config_.ros_distro &&
            (!ros2_meta.value().ros_distribution ||
             *segment_ros_distro_ != *ros2_meta.value().ros_distribution)) {
            return Status(
                StatusCode::Conflict, "Late descriptor lacks the adopted ROS distribution");
        }
        descriptor.ros_distribution = std::move(ros2_meta.value().ros_distribution);
        descriptor.channel.metadata.emplace(
            kOfferedQosKey, std::move(ros2_meta.value().offered_qos_yaml));
        if (!ros2_meta.value().type_description_hash.empty()) {
            descriptor.channel.metadata.emplace(
                kTypeHashKey, std::move(ros2_meta.value().type_description_hash));
        }
    }
    descriptor.input_bytes = input.schema.size + input.schema_name.size +
                             input.schema_encoding.size + input.channel_name.size +
                             input.message_encoding.size + input.metadata.format.size +
                             input.metadata.json.size;
    if (existing != descriptors_.end()) {
        const auto& old = existing->second;
        return old.has_schema == descriptor.has_schema &&
                       (!old.has_schema || same_schema(old.schema, descriptor.schema)) &&
                       old.ros_distribution == descriptor.ros_distribution &&
                       old.channel.topic == descriptor.channel.topic &&
                       old.channel.messageEncoding == descriptor.channel.messageEncoding &&
                       old.channel.metadata == descriptor.channel.metadata
                   ? Result<void>{}
                   : Result<void>{Status(StatusCode::Conflict, {})};
    }
    if (descriptor.input_bytes > kMaxCatalogBytes - catalog_bytes_) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    catalog_bytes_ += descriptor.input_bytes;
    descriptors_.emplace(key, std::move(descriptor));
    return {};
}

Result<void> StorageBackend::open_segment(
    const storage::SegmentSpec& segment, plugin::Deadline deadline) {
    if (phase_ != Phase::Prepared && phase_ != Phase::Sealed) {
        return Status(StatusCode::InvalidState, {});
    }
    if (!storage::abi::valid_segment(&segment) || segment.staging_directory.size > 4095 ||
        segment.staging_directory.data[0] != '/' || segment.segment_id == segment_id_) {
        return Status(StatusCode::InvalidArgument, {});
    }
    if (auto ok = check_deadline(deadline); !ok.ok()) {
        return ok.status();
    }
    // A new admitted Segment owns fresh output facts, even if Open fails.
    if (writer_) {
        writer_->terminate();
        writer_.reset();
    }
    mcap_.reset();
    written_records_ = 0;
    input_bytes_ = 0;
    channel_count_ = 0;
    schemas_.clear();
    soft_cut_ = false;
    failure_ = StatusCode::Ok;
    try {
        mcap_name_ = std::to_string(segment.segment_id) + ".mcap";
        if (mcap_name_.size() > limits_.max_relative_path_bytes ||
            mcap_name_.size() > limits_.max_total_path_bytes) {
            return Status(StatusCode::ResourceExhausted, "MCAP path exceeds tree budget");
        }
        // Apply 7-cell ROS_DISTRO decision table (never fabricate or silently override):
        // - generic: never emit rosbag2/ROS_DISTRO
        // - ros2 + explicit ros_distro: emit configured ros_distro (conflicts rejected at prepare)
        // - ros2 + no explicit ros_distro: emit only when all prepared descriptors agree on a
        //   non-empty ros_distribution; otherwise omit rosbag2 legacy metadata.
        segment_ros_distro_.reset();
        if (config_.profile == McapProfile::Ros2) {
            if (config_.ros_distro.has_value()) {
                segment_ros_distro_ = config_.ros_distro;
            } else if (!descriptors_.empty()) {
                std::optional<std::string> agreed;
                bool consistent = true;
                for (const auto& entry : descriptors_) {
                    if (!entry.second.ros_distribution.has_value()) {
                        consistent = false;
                        break;
                    }
                    if (!agreed.has_value()) {
                        agreed = entry.second.ros_distribution;
                    } else if (*agreed != *entry.second.ros_distribution) {
                        consistent = false;
                        break;
                    }
                }
                if (consistent && agreed.has_value()) {
                    segment_ros_distro_ = std::move(agreed);
                }
            }
        }
        // U1 §9: Header + optional Metadata and their exact close reserve.
        std::uint64_t initial_bytes = 8 + 9;
        const auto profile =
            config_.profile == McapProfile::Ros2 ? kRos2Profile : std::string_view{};
        if (!add_string(initial_bytes, profile) || !add_string(initial_bytes, kLibrary)) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        seal_reserve_ = 13 + 55 + 29 + 8 + 26;
        if (segment_ros_distro_) {
            const auto metadata =
                map_bytes(std::map<std::string, std::string>{{"ROS_DISTRO", *segment_ros_distro_}});
            std::uint64_t data_bytes = 9;
            std::uint64_t index_bytes = 9 + 8 + 8;
            if (!metadata.ok() || !add_string(data_bytes, "rosbag2") ||
                !add(data_bytes, metadata.value()) || !add_string(index_bytes, "rosbag2") ||
                !add(initial_bytes, data_bytes) || !add(seal_reserve_, index_bytes) ||
                !add(seal_reserve_, 26)) {
                return Status(StatusCode::ResourceExhausted, {});
            }
        }
        if (initial_bytes > limits_.max_segment_file_bytes ||
            seal_reserve_ > limits_.max_segment_file_bytes - initial_bytes) {
            return Status(StatusCode::ResourceExhausted, "MCAP open cannot reserve a legal close");
        }
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    // Once any file effect can happen, every exceptional/failed exit is a
    // failed Segment until actual quiesce. No retry or ordinary Seal.
    phase_ = Phase::Failed;
    try {
        if (writer_) {
            writer_->terminate();
            writer_.reset();
        }
        mcap_ =
            std::make_unique<CheckedSink>(limits_.max_segment_file_bytes, mcap_write_, end_fault_);
        writer_ = std::make_unique<mcap::McapWriter>();
        const auto directory_name = text(segment.staging_directory);
        const int directory =
            ::open(directory_name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (directory < 0) {
            fail(StatusCode::Unavailable);
            return Status(failure_, {});
        }
        auto opened = mcap_->open(directory, mcap_name_.c_str());
        ::close(directory);
        if (!opened.ok()) {
            fail(opened.status().code());
            return opened.status();
        }
        if (auto ok = check_deadline(deadline); !ok.ok()) {
            fail(ok.status().code());
            return ok.status();
        }
        const std::string header_profile =
            config_.profile == McapProfile::Ros2 ? std::string(kRos2Profile) : std::string();
        mcap::McapWriterOptions options{header_profile};
        options.library = kLibrary;
        options.noChunking = true;
        options.enableDataCRC = true;
        options.noMetadataIndex = false;
        options.noSummary = false;
        options.noRepeatedSchemas = false;
        options.noRepeatedChannels = false;
        options.noStatistics = false;
        options.noSummaryOffsets = false;
        options.noSummaryCRC = false;
        options.noMessageIndex = true;
        options.noChunkCRC = true;
        options.compression = mcap::Compression::None;
        writer_->open(*mcap_, options);

        if (segment_ros_distro_.has_value()) {
            mcap::Metadata metadata;
            metadata.name = "rosbag2";
            metadata.metadata.emplace("ROS_DISTRO", *segment_ros_distro_);
            const auto written = writer_->write(metadata);
            if (!written.ok() || mcap_->status() != StatusCode::Ok) {
                fail(mcap_->status() != StatusCode::Ok ? mcap_->status() : StatusCode::DataLoss);
                return Status(failure_, {});
            }
        } else if (mcap_->status() != StatusCode::Ok) {
            fail(mcap_->status());
            return Status(failure_, {});
        }
        segment_id_ = segment.segment_id;
        written_records_ = 0;
        input_bytes_ = 0;
        channel_count_ = 0;
        schemas_.clear();
        soft_cut_ = false;
        failure_ = StatusCode::Ok;
        phase_ = Phase::Open;
        return {};
    } catch (const std::bad_alloc&) {
        fail(StatusCode::ResourceExhausted);
    } catch (...) {
        fail(StatusCode::Internal);
    }
    return Status(failure_, {});
}

Result<void> StorageBackend::materialize(Descriptor& descriptor) {
    if (descriptor.segment == segment_id_) {
        return {};
    }
    if (channel_count_ == limits_.max_descriptors_per_segment) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    if (descriptor.has_schema) {
        auto schema = schemas_.find(&descriptor);
        if (schema == schemas_.end()) {
            if (schemas_.size() == kMaxDescriptors) {
                return Status(StatusCode::ResourceExhausted, {});
            }
            auto native = descriptor.schema;
            writer_->addSchema(native);
            if (native.id == 0) {
                return Status(StatusCode::DataLoss, {});
            }
            descriptor.schema_id = native.id;
            schemas_.emplace(&descriptor, native.id);
        } else {
            descriptor.schema_id = schema->second;
        }
    } else {
        descriptor.schema_id = 0;
    }
    auto native = descriptor.channel;
    native.schemaId = descriptor.schema_id;
    writer_->addChannel(native);
    descriptor.channel_id = native.id;
    descriptor.segment = segment_id_;
    descriptor.next_sequence = 0;
    ++channel_count_;
    return {};
}

Result<StorageBackend::WriteBudget> StorageBackend::write_budget(
    const Descriptor& descriptor, std::uint64_t payload_bytes) const {
    WriteBudget budget{31, seal_reserve_};
    if (!add(budget.delta, payload_bytes)) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    if (descriptor.segment != segment_id_) {
        const auto channel = channel_bytes(descriptor.channel);
        if (!channel.ok() || !add(budget.delta, channel.value()) ||
            !add(budget.seal_reserve, channel.value()) || !add(budget.seal_reserve, 10) ||
            (channel_count_ == 0 && !add(budget.seal_reserve, 26))) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        if (descriptor.has_schema && schemas_.find(&descriptor) == schemas_.end()) {
            const auto schema = schema_bytes(descriptor.schema);
            if (!schema.ok() || !add(budget.delta, schema.value()) ||
                !add(budget.seal_reserve, schema.value()) ||
                (schemas_.empty() && !add(budget.seal_reserve, 26))) {
                return Status(StatusCode::ResourceExhausted, {});
            }
        }
    }
    return budget;
}

storage::ConsumeOutcome StorageBackend::consume_batch(
    storage::Batch batch, plugin::Deadline deadline) {
    if (phase_ != Phase::Open) {
        return Status(StatusCode::InvalidState, {});
    }
    if (!storage::abi::valid_batch(batch)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    if (batch.count > limits_.max_batch_records) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    std::uint64_t bytes = 0;
    for (std::uint32_t i = 0; i < batch.count; ++i) {
        const auto& record = batch.records[i];
        if (record.payload.size > limits_.max_record_bytes || !add(bytes, record.payload.size) ||
            descriptors_.find({record.stream_id, record.descriptor_id}) == descriptors_.end()) {
            return Status(StatusCode::InvalidArgument, {});
        }
    }
    if (bytes > limits_.max_batch_bytes) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    storage::BatchResult outcome{
        {sizeof(storage::BatchResult)},
        0,
        RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED,
        RODAQ_STORAGE_PROGRESS_COMPLETE,
        0};
    const auto boundary = [&]() -> storage::ConsumeOutcome {
        if (written_records_ == 0) {
            return {
                Status(StatusCode::ResourceExhausted, "MCAP record cannot fit empty segment"),
                outcome};
        }
        outcome.progress = RODAQ_STORAGE_PROGRESS_LEGAL_BOUNDARY;
        return {Status{}, outcome};
    };
    std::uint64_t message_start = mcap_->confirmed_bytes();
    try {
        for (std::uint32_t i = 0; i < batch.count; ++i) {
            message_start = mcap_->confirmed_bytes();
            if (auto ok = check_deadline(deadline); !ok.ok()) {
                return {ok.status(), outcome};
            }
            if (soft_cut_ && written_records_ != 0) {
                return boundary();
            }
            const auto& record = batch.records[i];
            auto& descriptor = descriptors_.at({record.stream_id, record.descriptor_id});
            const auto budget = write_budget(descriptor, record.payload.size);
            if (!budget.ok()) {
                return {budget.status(), outcome};
            }
            const auto before = mcap_->confirmed_bytes();
            const bool new_channel = descriptor.segment != segment_id_;
            if (written_records_ >= limits_.max_segment_records ||
                record.payload.size > limits_.max_segment_input_bytes - input_bytes_ ||
                (new_channel && channel_count_ >= limits_.max_descriptors_per_segment) ||
                (!new_channel &&
                 descriptor.next_sequence == std::numeric_limits<std::uint32_t>::max()) ||
                before > limits_.max_segment_file_bytes ||
                budget.value().delta > limits_.max_segment_file_bytes - before ||
                budget.value().seal_reserve >
                    limits_.max_segment_file_bytes - before - budget.value().delta) {
                return boundary();
            }
            message_start = before + budget.value().delta - 31 - record.payload.size;
            auto ready = materialize(descriptor);
            if (!ready.ok()) {
                fail(ready.status().code());
                return {ready.status(), outcome};
            }
            seal_reserve_ = budget.value().seal_reserve;
            mcap::Message message;
            message.channelId = descriptor.channel_id;
            message.sequence = descriptor.next_sequence + 1;
            message.logTime = record.recording_time;
            message.publishTime =
                record.has_publish_time ? record.publish_time : record.recording_time;
            message.data = reinterpret_cast<const std::byte*>(record.payload.data);
            message.dataSize = record.payload.size;
            const auto written = writer_->write(message);
            if (!written.ok() || mcap_->status() != StatusCode::Ok ||
                mcap_->confirmed_bytes() != before + budget.value().delta) {
                fail(mcap_->status() != StatusCode::Ok ? mcap_->status() : StatusCode::DataLoss);
                outcome.tail_state = mcap_->confirmed_bytes() > message_start
                                         ? RODAQ_STORAGE_TAIL_UNKNOWN
                                         : RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED;
                return {Status(failure_, {}), outcome};
            }
            ++descriptor.next_sequence;
            ++written_records_;
            input_bytes_ += record.payload.size;
            ++outcome.consumed_prefix;
            outcome.tail_state = outcome.consumed_prefix == batch.count
                                     ? RODAQ_STORAGE_TAIL_NONE
                                     : RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED;
            if (soft_cut_ || written_records_ == limits_.max_segment_records ||
                input_bytes_ == limits_.max_segment_input_bytes ||
                descriptor.next_sequence == std::numeric_limits<std::uint32_t>::max() ||
                limits_.max_segment_file_bytes - mcap_->confirmed_bytes() - seal_reserve_ < 31) {
                outcome.progress = RODAQ_STORAGE_PROGRESS_LEGAL_BOUNDARY;
                return {Status{}, outcome};
            }
        }
        if (soft_cut_) {
            outcome.progress = RODAQ_STORAGE_PROGRESS_LEGAL_BOUNDARY;
        }
        return {Status{}, outcome};
    } catch (const std::bad_alloc&) {
        fail(StatusCode::ResourceExhausted);
    } catch (...) {
        fail(StatusCode::Internal);
    }
    outcome.tail_state = mcap_->confirmed_bytes() > message_start
                             ? RODAQ_STORAGE_TAIL_UNKNOWN
                             : RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED;
    return {Status(failure_, {}), outcome};
}

Result<void> StorageBackend::request_soft_cut() {
    if (phase_ != Phase::Open) {
        return Status(StatusCode::InvalidState, {});
    }
    soft_cut_ = true;
    return {};
}

Result<storage::OutputFacts> StorageBackend::output_facts() const {
    if (phase_ == Phase::New || phase_ == Phase::Configured) {
        return Status(StatusCode::InvalidState, {});
    }
    storage::OutputFacts facts{};
    facts.header.struct_size = sizeof(facts);
    std::memcpy(facts.unit_name, "messages", 9);
    facts.output_units = written_records_;
    facts.output_failures = failure_ == StatusCode::Ok ? 0 : 1;
    facts.first_failure_status = static_cast<rodaq_status_code_t>(failure_);
    return facts;
}

Result<storage::SegmentUsage> StorageBackend::segment_usage() const {
    if (phase_ == Phase::New || phase_ == Phase::Configured) {
        return Status(StatusCode::InvalidState, {});
    }
    storage::SegmentUsage usage{};
    usage.header.struct_size = sizeof(usage);
    if (mcap_ && mcap_->file_created()) {
        usage.file_bytes = mcap_->confirmed_bytes();
        usage.file_count = 1;
        usage.seal_reserve_bytes =
            phase_ == Phase::Open || phase_ == Phase::Failed ? seal_reserve_ : 0;
    }
    usage.seal_ready = phase_ == Phase::Open && failure_ == StatusCode::Ok;
    usage.has_output_data = written_records_ != 0;
    return usage;
}

Result<storage::SegmentSealResult> StorageBackend::seal_segment(
    storage::SealReason reason, plugin::Deadline deadline) {
    if (phase_ != Phase::Open) {
        return Status(StatusCode::InvalidState, {});
    }
    if (!storage::abi::valid_seal_reason(reason)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    if (auto ok = check_deadline(deadline); !ok.ok()) {
        return ok.status();
    }
    if (written_records_ == 0) {
        writer_->terminate();
        auto removed = mcap_->remove_file();
        if (!removed.ok()) {
            fail(removed.status().code());
            return removed.status();
        }
        phase_ = Phase::Sealed;
        seal_reserve_ = 0;
        storage::SegmentSealResult empty;
        empty.final_output = output_facts().value();
        return empty;
    }
    try {
        const auto expected = mcap_->confirmed_bytes() + seal_reserve_;
        writer_->close();
        if (mcap_->status() != StatusCode::Ok || mcap_->confirmed_bytes() != expected) {
            fail(mcap_->status() != StatusCode::Ok ? mcap_->status() : StatusCode::DataLoss);
            return Status(failure_, {});
        }
        storage::SegmentSealResult sealed;
        sealed.files = {{mcap_name_, expected}};
        sealed.total_physical_bytes = expected;
        sealed.final_output = output_facts().value();
        seal_reserve_ = 0;
        phase_ = Phase::Sealed;
        return sealed;
    } catch (const std::bad_alloc&) {
        fail(StatusCode::ResourceExhausted);
    } catch (...) {
        fail(StatusCode::Internal);
    }
    return Status(failure_, {});
}

Result<void> StorageBackend::abort_segment(plugin::Deadline deadline) {
    if (phase_ == Phase::New || phase_ == Phase::Configured) {
        return Status(StatusCode::InvalidState, {});
    }
    if (auto ok = check_deadline(deadline); !ok.ok()) {
        return ok.status();
    }
    if (writer_) {
        writer_->terminate();
    }
    if (mcap_) {
        auto closed = mcap_->finish();
        if (!closed.ok()) {
            fail(closed.status().code());
            return closed.status();
        }
    }
    seal_reserve_ = 0;
    phase_ = Phase::Sealed;
    return {};
}

Result<void> StorageBackend::quiesce(plugin::Deadline deadline) {
    if (auto ok = check_deadline(deadline); !ok.ok()) {
        return ok.status();
    }
    if (writer_) {
        writer_->terminate();
    }
    if (mcap_) {
        auto closed = mcap_->finish();
        if (!closed.ok()) {
            fail(closed.status().code());
            return closed.status();
        }
    }
    phase_ = Phase::Stopped;
    return {};
}

}  // namespace rodaq::mcap_storage
