#include <rodaq/plugin/authoring.hpp>
#include <rodaq/storage/interface.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <limits>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace rodaq::fake_storage {
namespace {

namespace storage = rodaq::storage;
using rodaq::Result;
using rodaq::Status;
using rodaq::StatusCode;
using rodaq::plugin::Deadline;

// Qualification-only backend. Single-file little-endian length-prefixed format.
class FakeStorage {
public:
    FakeStorage() = default;
    FakeStorage(const FakeStorage&) = delete;
    FakeStorage& operator=(const FakeStorage&) = delete;

    ~FakeStorage() noexcept {
        if (file_ >= 0) {
            close(file_);
        }
    }

    Result<void> configure(std::string_view input) {
        try {
            const auto config = nlohmann::json::parse(input);
            if (!config.is_object() || config.size() > 8) {
                return Status(StatusCode::InvalidArgument, {});
            }
            for (const auto& item : config.items()) {
                if (item.key() != "mode" && item.key() != "prefix" && item.key() != "delay_ms" &&
                    item.key() != "descriptor_bytes" && item.key() != "catalog_slots" &&
                    item.key() != "output_cap" && item.key() != "policy_unused" &&
                    item.key() != "boundary_after" && item.key() != "fail_after_records" &&
                    item.key() != "force_output_failures" && item.key() != "abort_facts_unknown" &&
                    item.key() != "unit_drift_call" && item.key() != "abort_entered_path" &&
                    item.key() != "abort_release_path" && item.key() != "write_entered_path" &&
                    item.key() != "write_release_path" && item.key() != "fail_on_non_ok" &&
                    item.key() != "boundary_mode" && item.key() != "event_log" &&
                    item.key() != "boundary_entered_path" &&
                    item.key() != "boundary_release_path" && item.key() != "trace_native" &&
                    item.key() != "lifecycle_profile" && item.key() != "unit_end_tag" &&
                    item.key() != "terminal_tag" && item.key() != "final_observation_tag" &&
                    item.key() != "soft_entered_path" && item.key() != "soft_release_path") {
                    return Status(StatusCode::InvalidArgument, {});
                }
            }
            boundary_mode_ = config.value("boundary_mode", std::string{});
            event_log_ = config.value("event_log", std::string{});
            trace_native_ = config.value("trace_native", false);
            boundary_entered_path_ = config.value("boundary_entered_path", std::string{});
            boundary_release_path_ = config.value("boundary_release_path", std::string{});
            if ((!boundary_mode_.empty() && boundary_mode_ != "continued" &&
                 boundary_mode_ != "seal" && boundary_mode_ != "abort" &&
                 boundary_mode_ != "reject_begin" && boundary_mode_ != "unit_policy") ||
                event_log_.size() > 4096) {
                return Status(StatusCode::InvalidArgument, {});
            }
            lifecycle_profile_ = config.value("lifecycle_profile", std::string{});
            if (!lifecycle_profile_.empty() && lifecycle_profile_ != "raw" &&
                lifecycle_profile_ != "units" && lifecycle_profile_ != "steps") {
                return Status(StatusCode::InvalidArgument, {});
            }
            if (lifecycle_profile_ == "units" || lifecycle_profile_ == "steps") {
                boundary_mode_ = "unit_policy";
            }
            soft_entered_path_ = config.value("soft_entered_path", std::string{});
            soft_release_path_ = config.value("soft_release_path", std::string{});
            mode_ = config.value("mode", std::string("normal"));
            constexpr std::string_view modes[]{
                "normal",
                "prefix_unwritten",
                "prefix_unknown",
                "full_failed",
                "invalid_output",
                "late_write",
                "hang_write",
                "fail_prepare",
                "fail_descriptor",
                "fail_open",
                "fail_seal",
                "fail_quiesce",
                "fail_shutdown",
                "late_seal",
                "late_descriptor",
                "legal_partial",
                "legal_partial_once",
                "legal_full_once",
                "legal_k0_once",
                "legal_k0_empty",
                "output_failure_after",
                "policy_unused",
                "discard_all",
                "async_output_failure",
                "buffered",
                "buffered_empty",
                "fail_abort",
                "fail_abort_once",
                "abort_facts_unknown",
                "seal_drift",
                "unit_drift_segment",
                "seal_count_drift",
                "empty_residue",
                "output_overflow"};
            if (std::find(std::begin(modes), std::end(modes), mode_) == std::end(modes)) {
                return Status(StatusCode::InvalidArgument, {});
            }
            auto integer = [&](const char* name, std::uint64_t fallback, std::uint64_t max) {
                if (!config.contains(name)) {
                    return fallback;
                }
                if (!config[name].is_number_unsigned()) {
                    throw std::invalid_argument("unsigned fault option required");
                }
                const auto value = config[name].get<std::uint64_t>();
                if (value > max) {
                    throw std::invalid_argument("fault option exceeds bound");
                }
                return value;
            };
            abort_entered_path_ = config.value("abort_entered_path", std::string{});
            abort_release_path_ = config.value("abort_release_path", std::string{});
            write_entered_path_ = config.value("write_entered_path", std::string{});
            write_release_path_ = config.value("write_release_path", std::string{});
            unit_drift_call_ = integer("unit_drift_call", 0, 1000000);
            fail_on_non_ok_ = integer("fail_on_non_ok", 0, 1) != 0;
            unit_end_tag_ = integer("unit_end_tag", 0, 255);
            terminal_tag_ = integer("terminal_tag", 3, 255);
            final_observation_tag_ = integer("final_observation_tag", 4, 255);
            prefix_ = static_cast<std::uint32_t>(integer("prefix", 1, 1024));
            delay_ms_ = static_cast<std::uint32_t>(integer("delay_ms", 100, 5000));
            descriptor_bytes_ = integer("descriptor_bytes", 65536, 1024 * 1024);
            catalog_slots_ = static_cast<std::uint32_t>(integer("catalog_slots", 64, 1024));
            output_cap_ = integer(
                "output_cap", std::numeric_limits<std::uint64_t>::max(),
                std::numeric_limits<std::uint64_t>::max());
            policy_unused_ = integer("policy_unused", 0, 1024);
            boundary_after_ = integer("boundary_after", 1, 1024);
            fail_after_records_ = integer(
                "fail_after_records", output_cap_, std::numeric_limits<std::uint64_t>::max());
            force_failures_ = integer("force_output_failures", 0, 1) != 0;
            if (force_failures_) {
                output_failures_ = 1;
                first_failure_ = RODAQ_STATUS_UNAVAILABLE;
            }
            abort_facts_unknown_configured_ = integer("abort_facts_unknown", 0, 1) != 0;
            if (descriptor_bytes_ < 128 || catalog_slots_ == 0) {
                return Status(StatusCode::InvalidArgument, {});
            }
            return {};
        } catch (const nlohmann::json::exception&) {
            return Status(StatusCode::InvalidArgument, {});
        } catch (const std::invalid_argument&) {
            return Status(StatusCode::InvalidArgument, {});
        }
    }

    Result<void> prepare(const storage::PrepareConfig& config, Deadline) {
        if (prepared_ || stopped_ || mode_ == "fail_prepare") {
            return Status(StatusCode::InvalidState, {});
        }
        if (config.max_record_bytes > 1024 * 1024 || config.max_batch_bytes > 4 * 1024 * 1024 ||
            config.max_batch_records > 1024 ||
            config.max_descriptors_per_segment > catalog_slots_ || config.max_files < 1 ||
            config.max_relative_path_bytes < 12 || config.max_segment_file_bytes < 80 ||
            ((!lifecycle_profile_.empty() && lifecycle_profile_ != "raw") &&
             (config.max_files < 2 || config.max_relative_path_bytes < 15 ||
              config.max_segment_file_bytes < kLifecycleSealReserve))) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        limits_ = config;
        boundary_tail_.reserve(config.max_batch_records);
        catalog_.resize(catalog_slots_);
        for (auto& entry : catalog_) {
            entry.encoded.reserve(static_cast<std::size_t>(descriptor_bytes_));
        }
        buffer_.reserve(
            static_cast<std::size_t>(std::max(config.max_record_bytes + 512, descriptor_bytes_)));
        prepared_ = true;
        return {};
    }

    Result<void> prepare_descriptor(const storage::StreamDescriptor& descriptor, Deadline) {
        if (!prepared_ || stopped_ || poisoned_ || mode_ == "fail_descriptor") {
            return Status(StatusCode::InvalidState, {});
        }
        if (mode_ == "late_descriptor") {
            // Read every borrowed view only after the host wait may have timed out.
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
        }
        std::uint64_t bytes = 0;
        const std::uint64_t sizes[]{descriptor.channel_name.size, descriptor.message_encoding.size,
                                    descriptor.schema_name.size,  descriptor.schema_encoding.size,
                                    descriptor.schema.size,       descriptor.metadata.format.size,
                                    descriptor.metadata.json.size};
        for (auto size : sizes) {
            if (size > descriptor_bytes_ - 128 - bytes) {
                return Status(StatusCode::ResourceExhausted, {});
            }
            bytes += size;
        }
        buffer_.clear();
        append(1, 1);
        append(0, 4);
        append(descriptor.stream_id, 8);
        append(descriptor.descriptor_id, 8);
        text(descriptor.channel_name);
        text(descriptor.message_encoding);
        text(descriptor.schema_name);
        text(descriptor.schema_encoding);
        blob(descriptor.schema.data, static_cast<std::size_t>(descriptor.schema.size));
        text(descriptor.metadata.format);
        text(descriptor.metadata.json);
        frame_size();
        auto found = std::find_if(catalog_.begin(), catalog_.end(), [&](const auto& entry) {
            return entry.id == descriptor.descriptor_id && entry.stream == descriptor.stream_id;
        });
        if (found != catalog_.end()) {
            return found->encoded == buffer_ ? Result<void>{}
                                             : Result<void>{Status(StatusCode::Conflict, {})};
        }
        found = std::find_if(
            catalog_.begin(), catalog_.end(), [](const auto& entry) { return entry.id == 0; });
        if (found == catalog_.end()) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        found->encoded.assign(buffer_.begin(), buffer_.end());
        found->id = descriptor.descriptor_id;
        found->stream = descriptor.stream_id;
        return {};
    }

    Result<void> open_segment(const storage::SegmentSpec& segment, Deadline deadline) {
        if (trace_native_) {
            trace("open enter " + std::to_string(segment.segment_id));
        }
        auto actual = open_segment_impl(segment, deadline);
        if (trace_native_) {
            trace(
                "open return " +
                std::to_string(actual.ok() ? 0 : static_cast<unsigned>(actual.status().code())));
        }
        return actual;
    }

    Result<void> open_segment_impl(const storage::SegmentSpec& segment, Deadline) {
        if (!prepared_ || stopped_ || file_ >= 0 || poisoned_ || mode_ == "fail_open") {
            return Status(StatusCode::InvalidState, {});
        }
        if (segment.staging_directory.size > 4095) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        ++open_count_;
        const std::string path(segment.staging_directory.data, segment.staging_directory.size);
        const int directory = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (directory < 0) {
            return Status(StatusCode::Unavailable, {});
        }
        if (mode_ == "buffered_empty" || mode_ == "discard_all") {
            close(directory);
            file_ = -1;
            file_created_ = false;
            physical_ = 0;
            records_ = 0;
            input_bytes_ = 0;
            segment_descriptors_ = 0;
            buffered_records_.clear();
            buffered_bytes_ = 0;
            consumed_total_ = 0;
            return {};
        }
        file_ = openat(
            directory, "records.fake", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        close(directory);
        if (file_ < 0) {
            return Status(StatusCode::Unavailable, {});
        }
        file_created_ = true;
        staging_path_ = path;
        unit_active_ = false;
        boundary_unused_ = 0;
        completed_units_ = 0;
        terminal_units_ = 0;
        truncated_units_ = 0;
        discarded_units_ = 0;
        final_observation_ = false;
        physical_ = 0;
        records_ = 0;
        input_bytes_ = 0;
        segment_descriptors_ = 0;
        consumed_total_ = 0;
        output_failures_ = force_failures_ ? 1 : 0;
        first_failure_ = force_failures_ ? RODAQ_STATUS_UNAVAILABLE : RODAQ_STATUS_OK;
        // The "once" partial fixture emits one boundary in the Instance;
        // legal_k0_once retains its existing per-Segment semantics.
        if (mode_ != "legal_partial_once" && mode_ != "legal_full_once") {
            boundary_once_ = false;
        }
        async_failure_armed_ = false;
        buffered_records_.clear();
        buffered_bytes_ = 0;
        for (auto& entry : catalog_) {
            entry.emitted = false;
        }
        buffer_.clear();
        for (const auto byte : std::string_view("RDAQFK2\n")) {
            append(static_cast<std::uint8_t>(byte), 1);
        }
        append(segment.segment_id, 8);
        return write_buffer();
    }

    storage::ConsumeOutcome consume_batch(storage::Batch batch, Deadline deadline) {
        if (trace_native_) {
            std::string input = "consume enter";
            for (std::uint32_t i = 0; i < batch.count; ++i) {
                input +=
                    " " +
                    std::to_string(
                        batch.records[i].payload.size == 0 ? 0 : batch.records[i].payload.data[0]);
            }
            trace(input);
        }
        auto actual = consume_batch_impl(batch, deadline);
        if (trace_native_) {
            trace("consume return " + std::to_string(actual.batch_result.consumed_prefix));
        }
        return actual;
    }

    storage::ConsumeOutcome consume_batch_impl(storage::Batch batch, Deadline) {
        if ((file_ < 0 && mode_ != "buffered_empty" && mode_ != "discard_all") || poisoned_ ||
            stopped_) {
            return Status(StatusCode::InvalidState, {});
        }
        if (mode_ == "hang_write") {
            buffer_.clear();
            append(255, 1);
            auto entered = write_buffer();
            if (!entered.ok()) {
                return entered.status();
            }
            for (;;) {
                pause();
            }
        }
        if (mode_ == "late_write") {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
        }
        if (!write_entered_path_.empty()) {
            std::ofstream(write_entered_path_).put('1');
            const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            while (!std::filesystem::exists(write_release_path_) &&
                   std::chrono::steady_clock::now() < limit) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        if (batch.count > limits_.max_batch_records) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        std::uint64_t batch_bytes = 0;
        for (std::uint32_t i = 0; i < batch.count; ++i) {
            if (batch.records[i].payload.size > limits_.max_batch_bytes - batch_bytes) {
                return Status(StatusCode::ResourceExhausted, {});
            }
            batch_bytes += batch.records[i].payload.size;
        }
        if (mode_ == "buffered" || mode_ == "buffered_empty") {
            for (std::uint32_t i = 0; i < batch.count; ++i) {
                BufferedRecord entry;
                entry.stream = batch.records[i].stream_id;
                entry.descriptor = batch.records[i].descriptor_id;
                entry.recording_time = batch.records[i].recording_time;
                entry.publish_time = batch.records[i].publish_time;
                entry.has_publish_time = batch.records[i].has_publish_time;
                entry.payload.assign(
                    batch.records[i].payload.data,
                    batch.records[i].payload.data + batch.records[i].payload.size);
                buffered_bytes_ += entry.payload.size();
                buffered_records_.push_back(std::move(entry));
            }
            consumed_total_ += batch.count;
            return {
                Status{},
                {{sizeof(storage::BatchResult)},
                 batch.count,
                 RODAQ_STORAGE_TAIL_NONE,
                 RODAQ_STORAGE_PROGRESS_COMPLETE,
                 0}};
        }
        auto write_one = [&](std::uint32_t index) -> Result<void> {
            if (mode_ == "discard_all") {
                return {};
            }
            if (boundary_mode_ == "unit_policy" &&
                (!unit_active_ || batch.records[index].payload.size == 0 ||
                 batch.records[index].payload.data[0] < minimum_sample_)) {
                ++boundary_unused_;
                return {};
            }
            if (mode_ == "output_failure_after" && records_ >= output_cap_) {
                return {};
            }
            auto written = write_record(batch.records[index]);
            if (written.ok() && unit_active_ && !lifecycle_profile_.empty() &&
                lifecycle_profile_ != "raw" && batch.records[index].payload.size != 0) {
                const auto tag = batch.records[index].payload.data[0];
                final_observation_ = lifecycle_profile_ == "steps" && tag == final_observation_tag_;
                if ((lifecycle_profile_ == "steps" && terminal_tag_ != 0 && tag == terminal_tag_) ||
                    (lifecycle_profile_ == "units" && unit_end_tag_ != 0 && tag == unit_end_tag_)) {
                    unit_active_ = false;
                    ++completed_units_;
                    if (lifecycle_profile_ == "steps") {
                        ++terminal_units_;
                        final_observation_ = true;
                        trace("domain terminal");
                    } else {
                        trace("domain complete");
                    }
                }
            }
            return written;
        };
        if (mode_ == "legal_k0_empty" ||
            (mode_ == "legal_k0_once" && !boundary_once_ && records_ != 0)) {
            boundary_once_ = true;
            return {
                Status{},
                {{sizeof(storage::BatchResult)},
                 0,
                 RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED,
                 RODAQ_STORAGE_PROGRESS_LEGAL_BOUNDARY,
                 0}};
        }
        if (!boundary_tail_.empty()) {
            if (open_count_ == boundary_segment_ || batch.count < boundary_tail_.size()) {
                return Status(StatusCode::DataLoss, "Retained tail reached the wrong Segment");
            }
            for (std::size_t i = 0; i < boundary_tail_.size(); ++i) {
                if (batch.records[i].payload.data != boundary_tail_[i]) {
                    return Status(StatusCode::DataLoss, "Retained payload backing was replaced");
                }
            }
            boundary_tail_.clear();
        }
        const bool non_ok_partial = mode_ == "prefix_unwritten" || mode_ == "prefix_unknown";
        const bool legal_partial =
            mode_ == "legal_partial" || (mode_ == "legal_partial_once" && !boundary_once_);
        const auto consumed =
            non_ok_partial || legal_partial ? std::min(prefix_, batch.count) : batch.count;
        for (std::uint32_t i = 0; i < std::min(consumed, batch.count); ++i) {
            auto written = write_one(i);
            if (!written.ok()) {
                return {
                    written.status(),
                    {{sizeof(storage::BatchResult)},
                     i,
                     poisoned_ ? RODAQ_STORAGE_TAIL_UNKNOWN
                               : RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED,
                     RODAQ_STORAGE_PROGRESS_COMPLETE,
                     0}};
            }
        }
        if (legal_partial && consumed < batch.count) {
            boundary_once_ = true;
            if (mode_ == "legal_partial_once") {
                boundary_segment_ = open_count_;
                for (auto i = consumed; i < batch.count; ++i) {
                    boundary_tail_.push_back(batch.records[i].payload.data);
                }
            }
            return {
                Status{},
                {{sizeof(storage::BatchResult)},
                 consumed,
                 RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED,
                 RODAQ_STORAGE_PROGRESS_LEGAL_BOUNDARY,
                 0}};
        }
        if (non_ok_partial && consumed < batch.count) {
            if (mode_ == "prefix_unknown") {
                (void)write_record(batch.records[consumed]);
                poisoned_ = true;
            }
            if (fail_on_non_ok_) {
                output_failures_ = 1;
                first_failure_ = RODAQ_STATUS_UNAVAILABLE;
            }
            return {
                Status(StatusCode::Unavailable, {}),
                {{sizeof(storage::BatchResult)},
                 consumed,
                 mode_ == "prefix_unknown" ? RODAQ_STORAGE_TAIL_UNKNOWN
                                           : RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED,
                 RODAQ_STORAGE_PROGRESS_COMPLETE,
                 0}};
        }
        consumed_total_ += batch.count;
        if (mode_ == "legal_full_once" && !boundary_once_) {
            boundary_once_ = true;
            trace("full legal boundary");
            return {
                Status{},
                {{sizeof(storage::BatchResult)},
                 batch.count,
                 RODAQ_STORAGE_TAIL_NONE,
                 RODAQ_STORAGE_PROGRESS_LEGAL_BOUNDARY,
                 0}};
        }
        if (mode_ == "output_failure_after" && consumed_total_ >= fail_after_records_) {
            output_failures_ = 1;
            first_failure_ = RODAQ_STATUS_UNAVAILABLE;
        }
        if (mode_ == "async_output_failure" && !async_failure_armed_) {
            async_failure_armed_ = true;
            async_failure_deadline_ =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms_);
        }
        return {
            mode_ == "full_failed" ? Status(StatusCode::Unavailable, {}) : Status{},
            {{sizeof(storage::BatchResult)},
             batch.count,
             RODAQ_STORAGE_TAIL_NONE,
             RODAQ_STORAGE_PROGRESS_COMPLETE,
             0}};
    }

    Result<void> request_soft_cut() {
        trace("soft enter");
        if (!soft_entered_path_.empty()) {
            std::ofstream(soft_entered_path_).put('1');
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{20};
            while (!std::filesystem::exists(soft_release_path_) &&
                   std::chrono::steady_clock::now() < until) {
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
        }
        if (!prepared_ || stopped_) {
            return Status(StatusCode::InvalidState, {});
        }
        trace("soft return");
        return {};
    }

    Result<storage::SegmentUsage> segment_usage() const {
        if (!prepared_) {
            return Status(StatusCode::InvalidState, {});
        }
        storage::SegmentUsage usage{};
        usage.header.struct_size = sizeof(usage);
        usage.file_bytes = physical_;
        usage.seal_reserve_bytes =
            lifecycle_profile_.empty() || lifecycle_profile_ == "raw" ? 9 : kLifecycleSealReserve;
        usage.file_count = file_created_ ? 1u : 0u;
        usage.dir_count = 0;
        const bool no_file_close = mode_ == "buffered_empty" || mode_ == "discard_all";
        usage.seal_ready =
            (no_file_close || file_ >= 0) && !poisoned_ && output_failures_ == 0 &&
                    mode_ != "buffered" && (boundary_mode_ != "unit_policy" || !unit_active_) &&
                    (lifecycle_profile_.empty() || lifecycle_profile_ == "raw" || records_ != 0)
                ? 1u
                : 0u;
        usage.has_output_data =
            records_ > (boundary_mode_ == "unit_policy" ? 0 : policy_unused_) ? 1u : 0u;
        return usage;
    }

    Result<storage::OutputFacts> output_facts() const {
        if (!prepared_ || facts_fail_after_abort_) {
            return Status(StatusCode::InvalidState, {});
        }
        if (mode_ == "async_output_failure" && async_failure_armed_ &&
            std::chrono::steady_clock::now() >= async_failure_deadline_) {
            output_failures_ = 1;
            first_failure_ = RODAQ_STATUS_UNAVAILABLE;
        }
        storage::OutputFacts facts{};
        facts.header.struct_size = sizeof(facts);
        ++facts_calls_;
        const char* unit = ((unit_drift_call_ != 0 && facts_calls_ > unit_drift_call_) ||
                            (mode_ == "unit_drift_segment" && open_count_ > 1))
                               ? "other"
                               : "record";
        std::memcpy(facts.unit_name, unit, std::strlen(unit) + 1);
        const auto unused = (mode_ == "buffered_empty" || mode_ == "discard_all") ? consumed_total_
                                                                                  : policy_unused_;
        facts.output_units = boundary_mode_ == "unit_policy"
                                 ? records_
                                 : (records_ > unused ? records_ - unused : 0);
        if (mode_ == "output_overflow" && open_count_ == 1 && facts.output_units != 0) {
            facts.output_units = std::numeric_limits<std::uint64_t>::max();
        }
        facts.policy_unused = boundary_mode_ == "unit_policy" ? boundary_unused_ : unused;
        facts.output_failures = output_failures_;
        facts.first_failure_status = first_failure_;
        facts.buffered_bytes = buffered_bytes_;
        return facts;
    }

    Result<storage::SegmentSealResult> seal_segment(storage::SealReason reason, Deadline deadline) {
        if (trace_native_) {
            trace("seal enter " + std::to_string(reason));
        }
        auto actual = seal_segment_impl(reason, deadline);
        if (trace_native_) {
            trace(
                "seal return " +
                std::to_string(actual.ok() ? 0 : static_cast<unsigned>(actual.status().code())));
        }
        return actual;
    }

    Result<storage::SegmentSealResult> seal_segment_impl(storage::SealReason reason, Deadline) {
        if (mode_ == "buffered_empty" || mode_ == "discard_all") {
            if (poisoned_ || stopped_ || output_failures_ != 0 || mode_ == "fail_seal") {
                return Status(StatusCode::InvalidState, {});
            }
            buffered_records_.clear();
            buffered_bytes_ = 0;
            storage::SegmentSealResult result;
            auto facts = output_facts();
            if (facts.ok()) {
                result.final_output = facts.value();
            }
            return result;
        }
        if (file_ < 0 || poisoned_ || stopped_ || output_failures_ != 0 || mode_ == "fail_seal") {
            return Status(StatusCode::InvalidState, {});
        }
        if (!lifecycle_profile_.empty() && lifecycle_profile_ != "raw" && unit_active_) {
            if (lifecycle_profile_ == "steps" && final_observation_ &&
                reason != RODAQ_SEAL_REASON_PAUSE) {
                trace("domain truncated");
                ++truncated_units_;
                ++completed_units_;
                unit_active_ = false;
            } else {
                auto discarded = discard_active_unit();
                if (!discarded.ok()) {
                    return discarded.status();
                }
            }
        }
        if (boundary_mode_ == "unit_policy" && records_ == 0) {
            if (close(std::exchange(file_, -1)) != 0 ||
                unlink((staging_path_ + "/records.fake").c_str()) != 0) {
                return Status(StatusCode::Unavailable, {});
            }
            physical_ = 0;
            file_created_ = false;
            storage::SegmentSealResult empty;
            empty.final_output = output_facts().value();
            return empty;
        }
        if (mode_ == "buffered") {
            for (const auto& entry : buffered_records_) {
                storage::Record record{};
                record.header.struct_size = sizeof(record);
                record.stream_id = entry.stream;
                record.descriptor_id = entry.descriptor;
                record.recording_time = entry.recording_time;
                record.publish_time = entry.publish_time;
                record.has_publish_time = entry.has_publish_time;
                record.payload = {
                    entry.payload.data(), static_cast<std::uint32_t>(entry.payload.size())};
                auto written = write_record(record);
                if (!written.ok()) {
                    return written.status();
                }
            }
            buffered_records_.clear();
            buffered_bytes_ = 0;
        }
        buffer_.clear();
        append(3, 1);
        append(records_, 8);
        auto footer = write_buffer();
        if (!footer.ok()) {
            return footer.status();
        }
        const auto closed = close(std::exchange(file_, -1));
        if (closed != 0) {
            poisoned_ = true;
            return Status(StatusCode::Unavailable, {});
        }
        if (mode_ == "late_seal") {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
        }
        storage::SegmentSealResult result;
        result.files = {{"records.fake", physical_}};
        result.total_physical_bytes = physical_;
        if (!lifecycle_profile_.empty() && lifecycle_profile_ != "raw") {
            const auto text = nlohmann::json{{"format_version", "fake-domain/1.0"},
                                             {"completed_units", completed_units_},
                                             {"terminal_units", terminal_units_},
                                             {"truncated_units", truncated_units_},
                                             {"discarded_units", discarded_units_},
                                             {"final_observation", final_observation_}}
                                  .dump();
            if (text.size() + 9 > kLifecycleSealReserve) {
                return Status(StatusCode::ResourceExhausted, {});
            }
            std::ofstream metadata(staging_path_ + "/unit-facts.json", std::ios::binary);
            metadata.write(text.data(), static_cast<std::streamsize>(text.size()));
            metadata.close();
            if (!metadata) {
                return Status(StatusCode::Unavailable, {});
            }
            result.files.push_back({"unit-facts.json", text.size()});
            result.total_physical_bytes += text.size();
        }
        auto facts = output_facts();
        if (facts.ok()) {
            result.final_output = facts.value();
        }
        if (mode_ == "seal_count_drift") {
            ++result.final_output.output_units;
        }
        if (mode_ == "empty_residue") {
            // Claim legal Empty while a real file remains in staging.
            records_ = 0;
            result.final_output.output_units = 0;
            result.files.clear();
            result.total_physical_bytes = 0;
        }
        if (mode_ == "seal_drift") {
            // Deliberately inconsistent with the trusted current facts to prove
            // the Writer rejects a SealResult that violates the owner contract.
            std::memcpy(result.final_output.unit_name, "other", 6);
        }
        return result;
    }

    Result<void> abort_segment(Deadline deadline) {
        trace("abort enter");
        auto actual = abort_segment_impl(deadline);
        if (trace_native_) {
            trace(
                "abort return " +
                std::to_string(actual.ok() ? 0 : static_cast<unsigned>(actual.status().code())));
        }
        return actual;
    }

    Result<void> abort_segment_impl(Deadline) {
        if (!prepared_) {
            return Status(StatusCode::InvalidState, {});
        }
        if (!abort_entered_path_.empty()) {
            std::ofstream(abort_entered_path_).put('1');
            const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            while (!std::filesystem::exists(abort_release_path_) &&
                   std::chrono::steady_clock::now() < limit) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        if (mode_ == "fail_abort" || (mode_ == "fail_abort_once" && !abort_failed_once_)) {
            abort_failed_once_ = true;
            return Status(StatusCode::Unavailable, {});
        }
        buffered_records_.clear();
        buffered_bytes_ = 0;
        if (mode_ == "abort_facts_unknown" || abort_facts_unknown_configured_) {
            facts_fail_after_abort_ = true;
        }
        if (file_ >= 0 && close(std::exchange(file_, -1)) != 0) {
            poisoned_ = true;
            return Status(StatusCode::Unavailable, {});
        }
        file_created_ = false;
        physical_ = 0;
        records_ = 0;
        input_bytes_ = 0;
        return {};
    }

    Result<void> quiesce(Deadline) {
        stopped_ = true;
        if (mode_ == "fail_quiesce") {
            return Status(StatusCode::Unavailable, {});
        }
        if (file_ >= 0 && close(std::exchange(file_, -1)) != 0) {
            return Status(StatusCode::Unavailable, {});
        }
        return {};
    }

    bool boundary_enabled() const noexcept { return !boundary_mode_.empty(); }

    Result<storage::BoundaryResult> apply_boundary(
        const storage::BoundaryCommand& command, Deadline) {
        if (!event_log_.empty()) {
            std::ofstream(event_log_, std::ios::app) << "boundary enter " << command.action << "\n";
        }
        if (!boundary_entered_path_.empty()) {
            std::ofstream(boundary_entered_path_).put('1');
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{20};
            while (!std::filesystem::exists(boundary_release_path_) &&
                   std::chrono::steady_clock::now() < until) {
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
        }
        const auto reject = [&]() -> Result<storage::BoundaryResult> {
            if (!event_log_.empty()) {
                std::ofstream(event_log_, std::ios::app) << "boundary return error 2\n";
            }
            return Status(StatusCode::InvalidState, {});
        };
        if (file_ < 0 || !boundary_enabled()) {
            return reject();
        }
        if (command.action == RODAQ_BOUNDARY_BEGIN_UNIT) {
            if (unit_active_ || boundary_mode_ == "reject_begin") {
                return reject();
            }
            if (boundary_mode_ == "unit_policy") {
                minimum_sample_ = 0;
                if (command.metadata.json.size != 0) {
                    const auto metadata = nlohmann::json::parse(
                        std::string(command.metadata.json.data, command.metadata.json.size));
                    if (!metadata.is_object() || !metadata.contains("minimum_sample") ||
                        !metadata["minimum_sample"].is_number_unsigned() ||
                        metadata["minimum_sample"].get<std::uint64_t>() > 255) {
                        return reject();
                    }
                    minimum_sample_ = metadata["minimum_sample"].get<std::uint8_t>();
                }
                unit_start_records_ = records_;
                unit_start_physical_ = physical_;
                for (auto& entry : catalog_) {
                    entry.emitted_at_begin = entry.emitted;
                }
            }
            unit_active_ = true;
            final_observation_ = false;
        } else {
            if (!unit_active_) {
                return reject();
            }
            if (boundary_mode_ == "unit_policy" && command.action == RODAQ_BOUNDARY_DISCARD_UNIT) {
                auto discarded = discard_active_unit();
                if (!discarded.ok()) {
                    return discarded.status();
                }
            } else if (!lifecycle_profile_.empty() && lifecycle_profile_ != "raw") {
                ++completed_units_;
            }
            unit_active_ = false;
        }
        const auto effect = command.action == RODAQ_BOUNDARY_BEGIN_UNIT ||
                                    boundary_mode_ == "continued" || boundary_mode_ == "unit_policy"
                                ? RODAQ_BOUNDARY_EFFECT_CONTINUED
                            : boundary_mode_ == "seal" ? RODAQ_BOUNDARY_EFFECT_SEAL_SEGMENT
                                                       : RODAQ_BOUNDARY_EFFECT_ABORT_SEGMENT;
        if (!event_log_.empty()) {
            std::ofstream(event_log_, std::ios::app) << "boundary return " << effect << "\n";
        }
        return storage::BoundaryResult{{sizeof(storage::BoundaryResult)}, effect, 0};
    }

    bool mode(std::string_view value) const noexcept { return mode_ == value; }

private:
    // Fixed-size domain facts JSON is bounded by five uint64 values and field
    // names; the declared reserve covers that file and the nine-byte footer.
    static constexpr std::uint64_t kLifecycleSealReserve = 512;

    Result<void> discard_active_unit() {
        if (ftruncate(file_, static_cast<off_t>(unit_start_physical_)) != 0 ||
            lseek(file_, static_cast<off_t>(unit_start_physical_), SEEK_SET) < 0) {
            return Status(StatusCode::Unavailable, {});
        }
        boundary_unused_ += records_ - unit_start_records_;
        records_ = unit_start_records_;
        physical_ = unit_start_physical_;
        for (auto& entry : catalog_) {
            entry.emitted = entry.emitted_at_begin;
        }
        unit_active_ = false;
        ++discarded_units_;
        trace("domain discard");
        return {};
    }

    void trace(const std::string& event) const {
        if (trace_native_ && !event_log_.empty()) {
            std::ofstream(event_log_, std::ios::app) << event << "\n";
        }
    }

    struct DescriptorEntry {
        std::uint64_t id{0};
        std::uint64_t stream{0};
        std::vector<std::uint8_t> encoded;
        bool emitted{false};
        bool emitted_at_begin{false};
    };

    struct BufferedRecord {
        std::uint64_t stream{0};
        std::uint64_t descriptor{0};
        std::uint64_t recording_time{0};
        std::uint64_t publish_time{0};
        std::uint8_t has_publish_time{0};
        std::vector<std::uint8_t> payload;
    };

    void append(std::uint64_t value, unsigned width) {
        for (unsigned i = 0; i < width; ++i) {
            buffer_.push_back(static_cast<std::uint8_t>(value >> (i * 8)));
        }
    }

    void blob(const std::uint8_t* data, std::size_t size) {
        append(size, 4);
        if (size != 0) {
            buffer_.insert(buffer_.end(), data, data + size);
        }
    }

    void text(rodaq_string_t value) {
        blob(reinterpret_cast<const std::uint8_t*>(value.data), value.size);
    }

    void frame_size() noexcept {
        const auto length = buffer_.size() - 5;
        for (unsigned i = 0; i < 4; ++i) {
            buffer_[i + 1] = static_cast<std::uint8_t>(length >> (8 * i));
        }
    }

    Result<void> write_buffer() {
        if (buffer_.size() > limits_.max_segment_file_bytes - physical_) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        std::size_t offset = 0;
        while (offset != buffer_.size()) {
            const auto count = write(file_, buffer_.data() + offset, buffer_.size() - offset);
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count <= 0) {
                poisoned_ = true;
                return Status(StatusCode::Unavailable, {});
            }
            offset += static_cast<std::size_t>(count);
            physical_ += static_cast<std::uint64_t>(count);
        }
        return {};
    }

    Result<void> write_record(const storage::Record& record) {
        if (record.payload.size > limits_.max_record_bytes ||
            records_ >= limits_.max_segment_records ||
            record.payload.size > limits_.max_segment_input_bytes - input_bytes_) {
            return Status(StatusCode::InvalidArgument, {});
        }
        auto descriptor = std::find_if(catalog_.begin(), catalog_.end(), [&](const auto& entry) {
            return entry.id == record.descriptor_id && entry.stream == record.stream_id;
        });
        if (descriptor == catalog_.end()) {
            return Status(StatusCode::NotFound, {});
        }
        if (!descriptor->emitted) {
            if (segment_descriptors_ >= limits_.max_descriptors_per_segment) {
                return Status(StatusCode::ResourceExhausted, {});
            }
            buffer_.assign(descriptor->encoded.begin(), descriptor->encoded.end());
            auto emitted = write_buffer();
            if (!emitted.ok()) {
                return emitted.status();
            }
            descriptor->emitted = true;
            ++segment_descriptors_;
        }
        buffer_.clear();
        append(2, 1);
        append(0, 4);
        append(record.stream_id, 8);
        append(record.descriptor_id, 8);
        append(record.recording_time, 8);
        append(record.publish_time, 8);
        append(record.has_publish_time, 1);
        blob(record.payload.data, static_cast<std::size_t>(record.payload.size));
        frame_size();
        auto result = write_buffer();
        if (result.ok()) {
            ++records_;
            input_bytes_ += record.payload.size;
        }
        return result;
    }

    std::string mode_{"normal"};
    std::string boundary_mode_;
    std::string event_log_;
    std::string boundary_entered_path_;
    std::string boundary_release_path_;
    std::string lifecycle_profile_;
    std::string soft_entered_path_;
    std::string soft_release_path_;
    std::uint64_t unit_end_tag_{0};
    std::uint64_t terminal_tag_{3};
    std::uint64_t final_observation_tag_{4};
    std::uint64_t completed_units_{0};
    std::uint64_t terminal_units_{0};
    std::uint64_t truncated_units_{0};
    std::uint64_t discarded_units_{0};
    bool final_observation_{false};
    bool unit_active_{false};
    bool trace_native_{false};
    std::string staging_path_;
    std::uint8_t minimum_sample_{0};
    std::uint64_t boundary_unused_{0};
    std::uint64_t unit_start_records_{0};
    std::uint64_t unit_start_physical_{0};
    std::string abort_entered_path_;
    std::string abort_release_path_;
    std::string write_entered_path_;
    std::string write_release_path_;
    std::uint64_t unit_drift_call_{0};
    mutable std::uint64_t facts_calls_{0};
    std::uint64_t open_count_{0};
    std::uint32_t prefix_{1};
    std::uint32_t delay_ms_{100};
    std::uint64_t descriptor_bytes_{65536};
    std::uint32_t catalog_slots_{64};
    std::uint64_t output_cap_{std::numeric_limits<std::uint64_t>::max()};
    std::uint64_t policy_unused_{0};
    std::uint64_t boundary_after_{1};
    std::uint64_t fail_after_records_{0};
    std::uint64_t consumed_total_{0};
    std::vector<BufferedRecord> buffered_records_;
    std::uint64_t buffered_bytes_{0};
    mutable std::uint64_t output_failures_{0};
    mutable rodaq_status_code_t first_failure_{RODAQ_STATUS_OK};
    bool boundary_once_{false};
    std::uint64_t boundary_segment_{0};
    std::vector<const std::uint8_t*> boundary_tail_;
    bool abort_failed_once_{false};
    bool force_failures_{false};
    bool fail_on_non_ok_{false};
    bool abort_facts_unknown_configured_{false};
    mutable bool facts_fail_after_abort_{false};
    mutable bool async_failure_armed_{false};
    mutable std::chrono::steady_clock::time_point async_failure_deadline_{};
    storage::PrepareConfig limits_{};
    std::vector<DescriptorEntry> catalog_;
    std::vector<std::uint8_t> buffer_;
    std::uint64_t physical_{0};
    std::uint64_t records_{0};
    std::uint64_t input_bytes_{0};
    std::uint32_t segment_descriptors_{0};
    int file_{-1};
    bool file_created_{false};
    bool prepared_{false};
    bool stopped_{false};
    bool poisoned_{false};
};

template <typename Implementation>
struct FaultProvider : storage::Provider<Implementation> {
    static rodaq_status_code_t consume_batch(
        rodaq_interface_context_t* context, const storage::Record* records, std::uint32_t count,
        rodaq_deadline_t deadline, storage::BatchResult* result, rodaq_error_t* error) noexcept {
        const auto code = storage::Provider<Implementation>::consume_batch(
            context, records, count, deadline, result, error);
        if (code == RODAQ_STATUS_OK &&
            reinterpret_cast<Implementation*>(context)->mode("invalid_output")) {
            result->consumed_prefix = count + 1;
        }
        return code;
    }

    static const rodaq_storage_interface_vtable_t* vtable() noexcept {
        static const auto table = [] {
            auto value = *storage::Provider<Implementation>::vtable();
            value.consume_batch = consume_batch;
            return value;
        }();
        return &table;
    }
};

struct FakeInterface : storage::Interface {
    template <typename Implementation>
    using Provider = FaultProvider<Implementation>;
};

class FakeStoragePlugin final : public rodaq::plugin::PluginBase {
public:
    Result<void> configure(rodaq::plugin::PluginSetup& setup) override {
        auto configured = backend_.configure(setup.config());
        if (!configured.ok()) {
            return configured.status();
        }
        auto provided = setup.provide<FakeInterface>(backend_);
        if (!provided.ok()) {
            return provided.status();
        }
        return backend_.boundary_enabled() ? setup.provide<storage::BoundaryInterface>(backend_)
                                           : Result<void>{};
    }

    Result<void> shutdown(Deadline deadline) override {
        if (backend_.mode("fail_shutdown")) {
            return Status(StatusCode::Unavailable, {});
        }
        return backend_.quiesce(deadline);
    }

private:
    FakeStorage backend_;
};

}  // namespace
}  // namespace rodaq::fake_storage

RODAQ_DEFINE_PLUGIN(rodaq::fake_storage::FakeStoragePlugin)
