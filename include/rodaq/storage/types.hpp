#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <rodaq/c/storage.h>
#include <rodaq/status.hpp>

namespace rodaq::storage {

using PrepareConfig = rodaq_storage_prepare_config_t;
using Record = rodaq_storage_record_t;
using BatchResult = rodaq_storage_batch_result_t;
using StreamDescriptor = rodaq_storage_descriptor_t;
using SegmentSpec = rodaq_storage_segment_spec_t;
using SegmentUsage = rodaq_storage_segment_usage_t;
using OutputFacts = rodaq_storage_output_facts_t;
using SealReason = rodaq_seal_reason_t;
using BoundaryAction = rodaq_boundary_action_t;
using BoundaryEffect = rodaq_boundary_effect_t;
using BoundaryCommand = rodaq_boundary_command_t;
using BoundaryResult = rodaq_boundary_result_t;

/** Contiguous frozen records and nested views borrowed until actual consume_batch return. */
struct Batch {
    const Record* records{nullptr};
    std::uint32_t count{0};
};

struct ConsumeOutcome {
    Status status;
    BatchResult batch_result;

    // Admission failure: native Storage was not entered and nothing was consumed.
    ConsumeOutcome(Status failure)
    : status(std::move(failure)),
      batch_result{
          {sizeof(BatchResult)},
          0,
          RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED,
          RODAQ_STORAGE_PROGRESS_COMPLETE,
          0} {}

    ConsumeOutcome(Status operation_status, BatchResult result)
    : status(std::move(operation_status)), batch_result(result) {}
};

struct SealedFile {
    std::string relative_path;
    std::uint64_t physical_size{0};
};

/** Owning copy; never retains native or caller-temporary path pointers. */
struct SegmentSealResult {
    std::vector<SealedFile> files;
    std::uint64_t total_physical_bytes{0};
    OutputFacts final_output{{sizeof(OutputFacts)}, {}, 0, 0, 0, 0, 0, RODAQ_STATUS_OK, 0};
};

}  // namespace rodaq::storage
