#include <rodaq/plugin/authoring.hpp>
#include <rodaq/storage/interface.hpp>

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

namespace storage = rodaq::storage;
using rodaq::plugin::Deadline;

namespace {

storage::OutputFacts make_facts(std::uint64_t units) {
    storage::OutputFacts facts{};
    facts.header.struct_size = sizeof(facts);
    std::memcpy(facts.unit_name, "messages", sizeof("messages"));
    facts.output_units = units;
    facts.first_failure_status = RODAQ_STATUS_OK;
    return facts;
}

}  // namespace

struct StorageProbe {
    rodaq::Result<void> prepare(const storage::PrepareConfig&, Deadline) { return {}; }

    rodaq::Result<void> prepare_descriptor(const storage::StreamDescriptor&, Deadline) {
        return {};
    }

    rodaq::Result<void> open_segment(const storage::SegmentSpec&, Deadline) { return {}; }

    storage::ConsumeOutcome consume_batch(storage::Batch batch, Deadline) {
        if (mode == "partial_unconsumed" || mode == "partial_unknown") {
            return {
                rodaq::Status(rodaq::StatusCode::Unavailable, "partial consume"),
                {{sizeof(storage::BatchResult)},
                 1,
                 mode == "partial_unknown" ? RODAQ_STORAGE_TAIL_UNKNOWN
                                           : RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED,
                 RODAQ_STORAGE_PROGRESS_COMPLETE,
                 0}};
        }
        if (mode == "legal_partial") {
            return {
                rodaq::Status{},
                {{sizeof(storage::BatchResult)},
                 1,
                 RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED,
                 RODAQ_STORAGE_PROGRESS_LEGAL_BOUNDARY,
                 0}};
        }
        if (mode == "full_failed") {
            return {
                rodaq::Status(rodaq::StatusCode::Unavailable, "operation failed after full prefix"),
                {{sizeof(storage::BatchResult)},
                 batch.count,
                 RODAQ_STORAGE_TAIL_NONE,
                 RODAQ_STORAGE_PROGRESS_COMPLETE,
                 0}};
        }
        return {
            rodaq::Status{},
            {{sizeof(storage::BatchResult)},
             batch.count,
             RODAQ_STORAGE_TAIL_NONE,
             RODAQ_STORAGE_PROGRESS_COMPLETE,
             0}};
    }

    rodaq::Result<void> request_soft_cut() { return {}; }

    rodaq::Result<storage::SegmentUsage> segment_usage() const {
        return storage::SegmentUsage{{sizeof(storage::SegmentUsage)}, 1, 0, 1, 0, 1, 1, {}};
    }

    rodaq::Result<storage::OutputFacts> output_facts() const { return make_facts(1); }

    rodaq::Result<storage::SegmentSealResult> seal_segment(storage::SealReason, Deadline) {
        ++seal_calls;
        return storage::SegmentSealResult{{{"probe.bin", seal_calls}}, seal_calls, make_facts(1)};
    }

    rodaq::Result<void> abort_segment(Deadline) { return {}; }

    rodaq::Result<void> quiesce(Deadline) { return {}; }

    rodaq::Result<storage::BoundaryResult> apply_boundary(
        const storage::BoundaryCommand& command, Deadline) {
        if (command.action == RODAQ_BOUNDARY_BEGIN_UNIT) {
            return storage::BoundaryResult{
                {sizeof(storage::BoundaryResult)}, RODAQ_BOUNDARY_EFFECT_CONTINUED, 0};
        }
        return storage::BoundaryResult{
            {sizeof(storage::BoundaryResult)}, RODAQ_BOUNDARY_EFFECT_SEAL_SEGMENT, 0};
    }

    std::string mode;
    std::uint64_t seal_calls{0};
};

template <typename Implementation>
struct RawProbeProvider : storage::Provider<Implementation> {
    static rodaq_status_code_t consume_batch(
        rodaq_interface_context_t* context, const storage::Record* records, std::uint32_t count,
        rodaq_deadline_t deadline, storage::BatchResult* result, rodaq_error_t* error) {
        const auto& mode = reinterpret_cast<Implementation*>(context)->mode;
        if (mode == "throw_write") {
            throw std::runtime_error("deliberate illegal ABI exception");
        }
        const auto code = storage::Provider<Implementation>::consume_batch(
            context, records, count, deadline, result, error);
        if (mode == "bad_batch") {
            result->consumed_prefix = count + 1;
        }
        if (mode == "unknown_status") {
            return 99;
        }
        if (mode == "bad_error") {
            result->consumed_prefix = 1;
            result->tail_state = RODAQ_STORAGE_TAIL_UNKNOWN;
            result->progress = RODAQ_STORAGE_PROGRESS_COMPLETE;
            result->reserved0 = 0;
            error->message.data = reinterpret_cast<std::uint8_t*>(1);
            error->message.size = error->message.capacity;
            return RODAQ_STATUS_UNAVAILABLE;
        }
        return code;
    }

    static rodaq_status_code_t seal_segment(
        rodaq_interface_context_t* context, storage::SealReason reason, rodaq_deadline_t deadline,
        rodaq_storage_seal_result_t* output, rodaq_error_t* error) {
        const auto code = storage::Provider<Implementation>::seal_segment(
            context, reason, deadline, output, error);
        if (code != RODAQ_STATUS_OK) {
            return code;
        }
        const auto& mode = reinterpret_cast<Implementation*>(context)->mode;
        if (mode == "bad_files_pointer") {
            output->files = reinterpret_cast<rodaq_sealed_file_t*>(1);
        } else if (mode == "bad_used_pointer") {
            output->files[0].relative_path.data = reinterpret_cast<char*>(1);
        } else if (mode == "bad_unused_pointer") {
            output->files[1].relative_path.data = reinterpret_cast<char*>(1);
        } else if (mode == "bad_unused_capacity") {
            ++output->files[1].relative_path.capacity;
        } else if (mode == "bad_unused_bytes") {
            output->files[1].relative_path.data[1] = 'x';
        } else if (mode == "bad_seal_total") {
            ++output->total_physical_bytes;
        } else if (mode == "bad_seal_count") {
            output->file_count = output->file_capacity + 1;
        } else if (mode == "bad_output_facts_reserved") {
            output->final_output.reserved0 = 1;
        }
        return code;
    }

    static const rodaq_storage_interface_vtable_t* vtable() noexcept {
        static const auto table = [] {
            auto value = *storage::Provider<Implementation>::vtable();
            value.consume_batch = consume_batch;
            value.seal_segment = seal_segment;
            return value;
        }();
        return &table;
    }
};

struct ProbeInterface : storage::Interface {
    template <typename Implementation>
    using Provider = RawProbeProvider<Implementation>;
};

class ProbePlugin final : public rodaq::plugin::PluginBase {
public:
    rodaq::Result<void> configure(rodaq::plugin::PluginSetup& setup) override {
        try {
            const auto config = nlohmann::json::parse(setup.config());
            probe_.mode = config.value("mode", "normal");
            const bool expose_boundary = config.value("boundary", false);
            auto main_provided = setup.provide<ProbeInterface>(probe_);
            if (!main_provided.ok()) {
                return main_provided.status();
            }
            if (expose_boundary) {
                return setup.provide<storage::BoundaryInterface>(probe_);
            }
            return {};
        } catch (const nlohmann::json::exception&) {
            return rodaq::Status(
                rodaq::StatusCode::InvalidArgument, "Invalid ABI probe configuration");
        }
    }

    rodaq::Result<void> shutdown(Deadline) override { return {}; }

private:
    StorageProbe probe_;
};

RODAQ_DEFINE_PLUGIN(ProbePlugin)
