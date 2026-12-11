#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rodaq/plugin/operation.hpp>
#include <rodaq/storage/provider.hpp>

namespace rodaq::storage {

class Handle;
class BoundaryHandle;

struct Interface {
    using Vtable = rodaq_storage_interface_vtable_t;
    using Handle = storage::Handle;
    static constexpr std::string_view kInterfaceId = RODAQ_STORAGE_INTERFACE_ID;
    static constexpr std::uint16_t kMajor = RODAQ_STORAGE_INTERFACE_MAJOR;
    static constexpr std::uint16_t kMinor = RODAQ_STORAGE_INTERFACE_MINOR;

    template <typename Implementation>
    using Provider = storage::Provider<Implementation>;

    static constexpr std::size_t minimum_required_prefix_size() noexcept {
        return offsetof(Vtable, quiesce) + sizeof(Vtable::quiesce);
    }

    static bool valid_vtable(const Vtable& table, std::uint16_t) noexcept {
        return table.prepare != nullptr && table.prepare_descriptor != nullptr &&
               table.open_segment != nullptr && table.consume_batch != nullptr &&
               table.request_soft_cut != nullptr && table.segment_usage != nullptr &&
               table.output_facts != nullptr && table.seal_segment != nullptr &&
               table.abort_segment != nullptr && table.quiesce != nullptr;
    }
};

struct BoundaryInterface {
    using Vtable = rodaq_storage_boundary_vtable_t;
    using Handle = storage::BoundaryHandle;
    static constexpr std::string_view kInterfaceId = RODAQ_STORAGE_BOUNDARY_INTERFACE_ID;
    static constexpr std::uint16_t kMajor = RODAQ_STORAGE_BOUNDARY_INTERFACE_MAJOR;
    static constexpr std::uint16_t kMinor = RODAQ_STORAGE_BOUNDARY_INTERFACE_MINOR;

    template <typename Implementation>
    using Provider = storage::BoundaryProvider<Implementation>;

    static constexpr std::size_t minimum_required_prefix_size() noexcept {
        return offsetof(Vtable, apply_boundary) + sizeof(Vtable::apply_boundary);
    }

    static bool valid_vtable(const Vtable& table, std::uint16_t) noexcept {
        return table.apply_boundary != nullptr;
    }
};

/**
 * Header-only managed wrapper (keeps domain ABI symbols out of librodaq_plugin.so).
 * One Writer lane owns a prepared Handle. Cached limits size caller-owned seal
 * backing only; the backend and Core retain all business lifecycle authorities.
 */
class Handle {
public:
    explicit Handle(plugin::OperationHandle<Interface> operation) noexcept
    : operation_(std::move(operation)) {}

    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&&) noexcept = default;
    Handle& operator=(Handle&&) noexcept = default;

    Result<void> prepare(const PrepareConfig& config, Deadline deadline) {
        if (!abi::valid_prepare(&config)) {
            return Status(StatusCode::InvalidArgument, "Invalid Storage prepare input");
        }
        max_file_count_ = 0;
        max_path_bytes_ = 0;
        max_tree_depth_ = 0;
        max_total_path_bytes_ = 0;
        auto called = call([&](auto* context, const auto& table, auto* error) {
            return table.prepare(context, &config, deadline.native(), error);
        });
        if (!called.ok()) {
            return called.status();
        }
        max_file_count_ = config.max_files;
        max_path_bytes_ = config.max_relative_path_bytes;
        max_tree_depth_ = config.max_tree_depth;
        max_total_path_bytes_ = config.max_total_path_bytes;
        return {};
    }

    Result<void> prepare_descriptor(const StreamDescriptor& descriptor, Deadline deadline) {
        if (!abi::valid_descriptor(&descriptor)) {
            return Status(StatusCode::InvalidArgument, "Invalid Storage Descriptor");
        }
        return call([&](auto* context, const auto& table, auto* error) {
            return table.prepare_descriptor(context, &descriptor, deadline.native(), error);
        });
    }

    Result<void> open_segment(const SegmentSpec& segment, Deadline deadline) {
        if (!abi::valid_segment(&segment)) {
            return Status(StatusCode::InvalidArgument, "Invalid Storage Segment");
        }
        return call([&](auto* context, const auto& table, auto* error) {
            return table.open_segment(context, &segment, deadline.native(), error);
        });
    }

    ConsumeOutcome consume_batch(Batch batch, Deadline deadline) {
        if (!abi::valid_batch(batch)) {
            return Status(StatusCode::InvalidArgument, "Invalid Storage Batch");
        }
        return operation_.invoke([&](auto* context, const auto& table) -> ConsumeOutcome {
            // Pre-fill invalid sentinel so unpopulated provider output is never accepted.
            BatchResult result{{sizeof(result)}, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
            std::array<std::uint8_t, 512> bytes{};
            rodaq_error_t error{{bytes.data(), bytes.size(), 0}};
            const plugin::abi::BufferSnapshot expected{bytes.data(), bytes.size()};
            try {
                const auto code = table.consume_batch(
                    context, batch.records, batch.count, deadline.native(), &result, &error);
                auto status = plugin::abi::status_from_abi(code, error, expected);
                if (!plugin::abi::valid_error(code, error, expected)) {
                    operation_.report_abi_violation("Storage consume error-buffer violation");
                }
                if (result.header.struct_size != sizeof(result) ||
                    !abi::valid_outcome(code, result, batch.count)) {
                    return {
                        invalid_output(
                            "Invalid Storage BatchResult; entire dispatched Batch Unknown"),
                        {{sizeof(BatchResult)},
                         0,
                         RODAQ_STORAGE_TAIL_UNKNOWN,
                         RODAQ_STORAGE_PROGRESS_COMPLETE,
                         0}};
                }
                // Known non-OK status never erases the valid consumed-prefix channel.
                return {std::move(status), result};
            } catch (...) {
                operation_.report_abi_violation(
                    "Exception crossed Storage consume ABI; Batch Unknown");
                return {
                    Status(StatusCode::Internal, {}),
                    {{sizeof(BatchResult)},
                     0,
                     RODAQ_STORAGE_TAIL_UNKNOWN,
                     RODAQ_STORAGE_PROGRESS_COMPLETE,
                     0}};
            }
        });
    }

    Result<void> request_soft_cut() {
        return call([&](auto* context, const auto& table, auto* error) {
            return table.request_soft_cut(context, error);
        });
    }

    Result<SegmentUsage> segment_usage() const {
        SegmentUsage usage{};
        usage.header.struct_size = sizeof(usage);
        usage.seal_ready = 0xff;
        usage.has_output_data = 0xff;
        auto called = call([&](auto* context, const auto& table, auto* error) {
            return table.segment_usage(context, &usage, error);
        });
        if (!called.ok()) {
            return called.status();
        }
        if (usage.header.struct_size != sizeof(usage) || !abi::valid_usage(usage)) {
            return invalid_output("Invalid Storage SegmentUsage");
        }
        return usage;
    }

    Result<OutputFacts> output_facts() const {
        OutputFacts facts{};
        facts.header.struct_size = sizeof(facts);
        facts.reserved0 = UINT32_MAX;
        facts.reserved1 = UINT32_MAX;
        auto called = call([&](auto* context, const auto& table, auto* error) {
            return table.output_facts(context, &facts, error);
        });
        if (!called.ok()) {
            return called.status();
        }
        if (!abi::valid_output_facts(facts)) {
            return invalid_output("Invalid Storage OutputFacts");
        }
        return facts;
    }

    Result<SegmentSealResult> seal_segment(SealReason reason, Deadline deadline) {
        if (!abi::valid_seal_reason(reason)) {
            return Status(StatusCode::InvalidArgument, "Invalid Storage SealReason");
        }
        if (max_file_count_ == 0) {
            return Status(StatusCode::InvalidState, "Prepare this Writer Handle before seal");
        }
        try {
            SegmentSealResult result;
            result.files.resize(max_file_count_);
            std::vector<rodaq_sealed_file_t> files(max_file_count_);
            for (std::uint32_t i = 0; i < max_file_count_; ++i) {
                auto& path = result.files[i].relative_path;
                path.resize(max_path_bytes_, '\0');
                files[i].relative_path = {path.data(), max_path_bytes_ + 1, 0};
            }
            OutputFacts sentinel{};
            sentinel.header.struct_size = sizeof(OutputFacts);
            sentinel.reserved0 = UINT32_MAX;
            sentinel.reserved1 = UINT32_MAX;
            rodaq_storage_seal_result_t output{
                {sizeof(output)}, files.data(), max_file_count_, 0, 0, sentinel};
            auto called = call([&](auto* context, const auto& table, auto* error) {
                return table.seal_segment(context, reason, deadline.native(), &output, error);
            });
            bool identities = output.header.struct_size == sizeof(output) &&
                              output.files == files.data() &&
                              output.file_capacity == max_file_count_;
            for (std::uint32_t i = 0; i < max_file_count_; ++i) {
                identities = identities &&
                             files[i].relative_path.data == result.files[i].relative_path.data() &&
                             files[i].relative_path.capacity == max_path_bytes_ + 1;
            }
            if (!identities) {
                operation_.report_abi_violation(
                    "Storage seal changed caller-owned buffer identity");
            }
            if (!called.ok()) {
                return called.status();
            }
            if (!identities || output.file_count > max_file_count_) {
                return invalid_output("Invalid Storage seal output descriptor");
            }
            std::uint64_t total_path_bytes = 0;
            for (std::uint32_t i = 0; i < max_file_count_; ++i) {
                const auto& native = files[i];
                auto& file = result.files[i];
                const auto size = native.relative_path.size;
                if (i >= output.file_count) {
                    if (size != 0 || native.physical_size != 0 ||
                        !std::all_of(
                            file.relative_path.begin(), file.relative_path.end(),
                            [](auto byte) { return byte == 0; }) ||
                        file.relative_path.data()[max_path_bytes_] != '\0') {
                        return invalid_output("Storage seal modified unused file backing");
                    }
                    continue;
                }
                if (size > max_path_bytes_ || file.relative_path.data()[size] != '\0' ||
                    !abi::valid_relative_path({file.relative_path.data(), size}, max_tree_depth_)) {
                    return invalid_output("Invalid Storage sealed relative path");
                }
                total_path_bytes += size;
                if (total_path_bytes > max_total_path_bytes_) {
                    return invalid_output("Storage sealed paths exceed total path budget");
                }
                file.relative_path.resize(size);
                file.physical_size = native.physical_size;
            }
            result.files.resize(output.file_count);
            result.total_physical_bytes = output.total_physical_bytes;
            result.final_output = output.final_output;
            if (!abi::valid_sealed_files(result, max_tree_depth_)) {
                return invalid_output("Invalid Storage sealed file set, total, or OutputFacts");
            }
            return result;
        } catch (const std::bad_alloc&) {
            return Status(StatusCode::ResourceExhausted, {});
        } catch (const std::length_error&) {
            return Status(StatusCode::ResourceExhausted, {});
        }
    }

    Result<void> abort_segment(Deadline deadline) {
        return call([&](auto* context, const auto& table, auto* error) {
            return table.abort_segment(context, deadline.native(), error);
        });
    }

    Result<void> quiesce(Deadline deadline) {
        return call([&](auto* context, const auto& table, auto* error) {
            return table.quiesce(context, deadline.native(), error);
        });
    }

private:
    Status invalid_output(std::string_view message) const {
        operation_.report_abi_violation(message);
        return Status(StatusCode::Internal, std::string(message));
    }

    template <typename Function>
    Result<void> call(Function&& function) const {
        return operation_.invoke([&](auto* context, const auto& table) -> Result<void> {
            std::array<std::uint8_t, 512> bytes{};
            rodaq_error_t error{{bytes.data(), bytes.size(), 0}};
            const plugin::abi::BufferSnapshot expected{bytes.data(), bytes.size()};
            try {
                const auto code = function(context, table, &error);
                if (!plugin::abi::known_status(code) ||
                    !plugin::abi::valid_error(code, error, expected)) {
                    operation_.report_abi_violation("Storage status/error ABI violation");
                }
                auto status = plugin::abi::status_from_abi(code, error, expected);
                return status.ok() ? Result<void>{} : Result<void>{std::move(status)};
            } catch (...) {
                operation_.report_abi_violation("Exception crossed Storage operation ABI");
                return Status(StatusCode::Internal, {});
            }
        });
    }

    plugin::OperationHandle<Interface> operation_;
    std::uint32_t max_file_count_{0};
    std::uint32_t max_path_bytes_{0};
    std::uint32_t max_tree_depth_{0};
    std::uint32_t max_total_path_bytes_{0};
};

/**
 * Header-only managed wrapper for optional com.rodaq.storage.boundary.
 * Queried on the same PluginInstance as storage::Handle and serialized on the Writer lane.
 */
class BoundaryHandle {
public:
    explicit BoundaryHandle(plugin::OperationHandle<BoundaryInterface> operation) noexcept
    : operation_(std::move(operation)) {}

    BoundaryHandle(const BoundaryHandle&) = delete;
    BoundaryHandle& operator=(const BoundaryHandle&) = delete;
    BoundaryHandle(BoundaryHandle&&) noexcept = default;
    BoundaryHandle& operator=(BoundaryHandle&&) noexcept = default;

    Result<BoundaryResult> apply_boundary(const BoundaryCommand& command, Deadline deadline) {
        if (!abi::valid_boundary_command(&command)) {
            return Status(StatusCode::InvalidArgument, "Invalid Storage BoundaryCommand");
        }
        return operation_.invoke([&](auto* context, const auto& table) -> Result<BoundaryResult> {
            BoundaryResult result{{sizeof(result)}, UINT32_MAX, UINT32_MAX};
            std::array<std::uint8_t, 512> bytes{};
            rodaq_error_t error{{bytes.data(), bytes.size(), 0}};
            const plugin::abi::BufferSnapshot expected{bytes.data(), bytes.size()};
            try {
                const auto code =
                    table.apply_boundary(context, &command, deadline.native(), &result, &error);
                if (!plugin::abi::known_status(code) ||
                    !plugin::abi::valid_error(code, error, expected)) {
                    operation_.report_abi_violation("Storage boundary status/error ABI violation");
                }
                auto status = plugin::abi::status_from_abi(code, error, expected);
                if (!status.ok()) {
                    return status;
                }
                if (result.header.struct_size != sizeof(result) ||
                    !abi::valid_boundary_result(code, command.action, result)) {
                    operation_.report_abi_violation("Invalid Storage BoundaryResult");
                    return Status(StatusCode::Internal, "Invalid Storage BoundaryResult");
                }
                return result;
            } catch (...) {
                operation_.report_abi_violation("Exception crossed Storage boundary ABI");
                return Status(StatusCode::Internal, {});
            }
        });
    }

private:
    plugin::OperationHandle<BoundaryInterface> operation_;
};

}  // namespace rodaq::storage
