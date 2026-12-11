#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

#include <rodaq/c/storage.h>
#include <rodaq/plugin/deadline.hpp>
#include <rodaq/plugin/provider.hpp>
#include <rodaq/storage/validation.hpp>

namespace rodaq::storage {

using plugin::Deadline;

template <typename Implementation>
struct Provider {
    static rodaq_status_code_t prepare(
        rodaq_interface_context_t* context, const PrepareConfig* config, rodaq_deadline_t deadline,
        rodaq_error_t* error) noexcept {
        return control(
            context, deadline, error, [&](auto& implementation, auto budget) -> Result<void> {
                if (!abi::valid_prepare(config)) {
                    return Status(StatusCode::InvalidArgument, "Invalid Storage prepare input");
                }
                return implementation.prepare(*config, budget);
            });
    }

    static rodaq_status_code_t prepare_descriptor(
        rodaq_interface_context_t* context, const StreamDescriptor* descriptor,
        rodaq_deadline_t deadline, rodaq_error_t* error) noexcept {
        return control(
            context, deadline, error, [&](auto& implementation, auto budget) -> Result<void> {
                if (!abi::valid_descriptor(descriptor)) {
                    return Status(StatusCode::InvalidArgument, "Invalid Storage Descriptor");
                }
                return implementation.prepare_descriptor(*descriptor, budget);
            });
    }

    static rodaq_status_code_t open_segment(
        rodaq_interface_context_t* context, const SegmentSpec* segment, rodaq_deadline_t deadline,
        rodaq_error_t* error) noexcept {
        return control(
            context, deadline, error, [&](auto& implementation, auto budget) -> Result<void> {
                if (!abi::valid_segment(segment)) {
                    return Status(StatusCode::InvalidArgument, "Invalid Storage Segment");
                }
                return implementation.open_segment(*segment, budget);
            });
    }

    static rodaq_status_code_t consume_batch(
        rodaq_interface_context_t* context, const Record* records, std::uint32_t count,
        rodaq_deadline_t deadline, BatchResult* result, rodaq_error_t* error) noexcept {
        constexpr auto kPrefix = offsetof(BatchResult, reserved0) + sizeof(BatchResult::reserved0);
        if (!plugin::abi::readable(result, kPrefix)) {
            plugin::abi::write_error(error, {});
            return RODAQ_STATUS_INVALID_ARGUMENT;
        }
        result->consumed_prefix = 0;
        result->tail_state = RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED;
        result->progress = RODAQ_STORAGE_PROGRESS_COMPLETE;
        result->reserved0 = 0;
        return control(
            context, deadline, error, [&](auto& implementation, auto budget) -> Result<void> {
                if (!abi::valid_batch({records, count})) {
                    return Status(StatusCode::InvalidArgument, "Invalid Storage Batch");
                }
                // After actual entry, an exception cannot prove any unconsumed suffix.
                result->tail_state = RODAQ_STORAGE_TAIL_UNKNOWN;
                auto outcome = implementation.consume_batch(Batch{records, count}, budget);
                const auto code = static_cast<rodaq_status_code_t>(outcome.status.code());
                if (!abi::valid_outcome(code, outcome.batch_result, count)) {
                    return Status(StatusCode::Internal, "Invalid Storage BatchResult");
                }
                result->consumed_prefix = outcome.batch_result.consumed_prefix;
                result->tail_state = outcome.batch_result.tail_state;
                result->progress = outcome.batch_result.progress;
                result->reserved0 = 0;
                return outcome.status.ok() ? Result<void>{}
                                           : Result<void>{std::move(outcome.status)};
            });
    }

    static rodaq_status_code_t request_soft_cut(
        rodaq_interface_context_t* context, rodaq_error_t* error) noexcept {
        return plugin::authoring::exception_boundary(error, [&]() -> Result<void> {
            if (context == nullptr) {
                return Status(StatusCode::InvalidArgument, "Missing Storage context");
            }
            return reinterpret_cast<Implementation*>(context)->request_soft_cut();
        });
    }

    static rodaq_status_code_t segment_usage(
        rodaq_interface_context_t* context, SegmentUsage* usage, rodaq_error_t* error) noexcept {
        constexpr auto kPrefix = offsetof(SegmentUsage, reserved) + sizeof(SegmentUsage::reserved);
        if (!plugin::abi::readable(usage, kPrefix)) {
            plugin::abi::write_error(error, {});
            return RODAQ_STATUS_INVALID_ARGUMENT;
        }
        write_extensible(usage, SegmentUsage{});
        return plugin::authoring::exception_boundary(error, [&]() -> Result<void> {
            if (context == nullptr) {
                return Status(StatusCode::InvalidArgument, "Missing Storage context");
            }
            auto result = reinterpret_cast<Implementation*>(context)->segment_usage();
            if (!result.ok()) {
                return result.status();
            }
            if (!abi::valid_usage(result.value())) {
                return Status(StatusCode::Internal, "Invalid Storage SegmentUsage");
            }
            write_extensible(usage, result.value());
            return {};
        });
    }

    static rodaq_status_code_t output_facts(
        rodaq_interface_context_t* context, OutputFacts* facts, rodaq_error_t* error) noexcept {
        if (facts == nullptr ||
            reinterpret_cast<std::uintptr_t>(facts) % alignof(OutputFacts) != 0 ||
            facts->header.struct_size != sizeof(OutputFacts)) {
            plugin::abi::write_error(error, {});
            return RODAQ_STATUS_INVALID_ARGUMENT;
        }
        std::memset(facts, 0, sizeof(OutputFacts));
        facts->header.struct_size = sizeof(OutputFacts);
        return plugin::authoring::exception_boundary(error, [&]() -> Result<void> {
            if (context == nullptr) {
                return Status(StatusCode::InvalidArgument, "Missing Storage context");
            }
            auto result = reinterpret_cast<Implementation*>(context)->output_facts();
            if (!result.ok()) {
                return result.status();
            }
            if (!abi::valid_output_facts(result.value())) {
                return Status(StatusCode::Internal, "Invalid Storage OutputFacts");
            }
            *facts = result.value();
            return {};
        });
    }

    static rodaq_status_code_t seal_segment(
        rodaq_interface_context_t* context, SealReason reason, rodaq_deadline_t deadline,
        rodaq_storage_seal_result_t* output, rodaq_error_t* error) noexcept {
        constexpr auto kPrefix = offsetof(rodaq_storage_seal_result_t, final_output) +
                                 sizeof(rodaq_storage_seal_result_t::final_output);
        if (!plugin::abi::readable(output, kPrefix) || !abi::valid_seal_reason(reason) ||
            output->files == nullptr || output->file_capacity == 0 ||
            reinterpret_cast<std::uintptr_t>(output->files) % alignof(rodaq_sealed_file_t) != 0 ||
            output->final_output.header.struct_size != sizeof(OutputFacts)) {
            plugin::abi::write_error(error, {});
            return RODAQ_STATUS_INVALID_ARGUMENT;
        }
        for (std::uint32_t i = 0; i < output->file_capacity; ++i) {
            const auto& path = output->files[i].relative_path;
            if (path.data == nullptr || path.capacity == 0) {
                plugin::abi::write_error(error, {});
                return RODAQ_STATUS_INVALID_ARGUMENT;
            }
        }
        output->file_count = 0;
        output->total_physical_bytes = 0;
        std::memset(&output->final_output, 0, sizeof(OutputFacts));
        output->final_output.header.struct_size = sizeof(OutputFacts);
        for (std::uint32_t i = 0; i < output->file_capacity; ++i) {
            auto& file = output->files[i];
            file.physical_size = 0;
            file.relative_path.size = 0;
            std::memset(file.relative_path.data, 0, file.relative_path.capacity);
        }
        return control(
            context, deadline, error, [&](auto& implementation, auto budget) -> Result<void> {
                auto result = implementation.seal_segment(reason, budget);
                if (!result.ok()) {
                    return result.status();
                }
                if (result.value().files.size() > output->file_capacity) {
                    return Status(StatusCode::ResourceExhausted, "Sealed file capacity exceeded");
                }
                if (!abi::valid_sealed_files(result.value())) {
                    return Status(StatusCode::Internal, "Invalid sealed file set or OutputFacts");
                }
                for (std::size_t i = 0; i < result.value().files.size(); ++i) {
                    if (result.value().files[i].relative_path.size() >=
                        output->files[i].relative_path.capacity) {
                        return Status(
                            StatusCode::ResourceExhausted, "Sealed path capacity exceeded");
                    }
                }
                for (std::size_t i = 0; i < result.value().files.size(); ++i) {
                    auto& target = output->files[i];
                    const auto& file = result.value().files[i];
                    std::memcpy(
                        target.relative_path.data, file.relative_path.data(),
                        file.relative_path.size());
                    target.relative_path.size =
                        static_cast<std::uint32_t>(file.relative_path.size());
                    target.physical_size = file.physical_size;
                }
                output->file_count = static_cast<std::uint32_t>(result.value().files.size());
                output->total_physical_bytes = result.value().total_physical_bytes;
                output->final_output = result.value().final_output;
                return {};
            });
    }

    static rodaq_status_code_t abort_segment(
        rodaq_interface_context_t* context, rodaq_deadline_t deadline,
        rodaq_error_t* error) noexcept {
        return control(context, deadline, error, [](auto& implementation, auto budget) {
            return implementation.abort_segment(budget);
        });
    }

    static rodaq_status_code_t quiesce(
        rodaq_interface_context_t* context, rodaq_deadline_t deadline,
        rodaq_error_t* error) noexcept {
        return control(context, deadline, error, [](auto& implementation, auto budget) {
            return implementation.quiesce(budget);
        });
    }

    static const rodaq_storage_interface_vtable_t* vtable() noexcept {
        static const rodaq_storage_interface_vtable_t table{
            {sizeof(table)},  prepare,       prepare_descriptor, open_segment, consume_batch,
            request_soft_cut, segment_usage, output_facts,       seal_segment, abort_segment,
            quiesce};
        return &table;
    }

private:
    template <typename Value>
    static void write_extensible(Value* output, const Value& value) noexcept {
        const auto writable = std::min<std::size_t>(output->header.struct_size, sizeof(Value));
        std::memcpy(
            reinterpret_cast<std::uint8_t*>(output) + sizeof(rodaq_struct_header_t),
            reinterpret_cast<const std::uint8_t*>(&value) + sizeof(rodaq_struct_header_t),
            writable - sizeof(rodaq_struct_header_t));
    }

    template <typename Function>
    static rodaq_status_code_t control(
        rodaq_interface_context_t* context, rodaq_deadline_t deadline, rodaq_error_t* error,
        Function&& function) noexcept {
        return plugin::authoring::exception_boundary(error, [&]() -> Result<void> {
            if (context == nullptr) {
                return Status(StatusCode::InvalidArgument, "Missing Storage context");
            }
            auto budget = Deadline::from_native(deadline);
            if (!budget.ok()) {
                return budget.status();
            }
            return function(*reinterpret_cast<Implementation*>(context), budget.value());
        });
    }
};

template <typename Implementation>
struct BoundaryProvider {
    static rodaq_status_code_t apply_boundary(
        rodaq_interface_context_t* context, const BoundaryCommand* command,
        rodaq_deadline_t deadline, BoundaryResult* output, rodaq_error_t* error) noexcept {
        constexpr auto kPrefix =
            offsetof(BoundaryResult, reserved0) + sizeof(BoundaryResult::reserved0);
        if (!plugin::abi::readable(output, kPrefix)) {
            plugin::abi::write_error(error, {});
            return RODAQ_STATUS_INVALID_ARGUMENT;
        }
        output->effect = 0;
        output->reserved0 = 0;
        return plugin::authoring::exception_boundary(error, [&]() -> Result<void> {
            if (context == nullptr) {
                return Status(StatusCode::InvalidArgument, "Missing Storage Boundary context");
            }
            auto budget = Deadline::from_native(deadline);
            if (!budget.ok()) {
                return budget.status();
            }
            if (!abi::valid_boundary_command(command)) {
                return Status(StatusCode::InvalidArgument, "Invalid Storage BoundaryCommand");
            }
            auto result = reinterpret_cast<Implementation*>(context)->apply_boundary(
                *command, budget.value());
            if (!result.ok()) {
                return result.status();
            }
            if (!abi::valid_boundary_result(RODAQ_STATUS_OK, command->action, result.value())) {
                return Status(StatusCode::Internal, "Invalid Storage BoundaryResult");
            }
            output->effect = result.value().effect;
            output->reserved0 = 0;
            return {};
        });
    }

    static const rodaq_storage_boundary_vtable_t* vtable() noexcept {
        static const rodaq_storage_boundary_vtable_t table{{sizeof(table)}, apply_boundary};
        return &table;
    }
};

}  // namespace rodaq::storage
