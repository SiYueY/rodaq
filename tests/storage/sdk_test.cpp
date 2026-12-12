#include <rodaq/storage/provider.hpp>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <stdexcept>

namespace {

namespace storage = rodaq::storage;
using rodaq::plugin::Deadline;

storage::OutputFacts make_facts(
    const char* unit, std::uint64_t units, std::uint64_t failures = 0,
    rodaq_status_code_t first_failure = RODAQ_STATUS_OK, std::uint64_t buffered = 0) {
    storage::OutputFacts facts{};
    facts.header.struct_size = sizeof(facts);
    std::strncpy(facts.unit_name, unit, sizeof(facts.unit_name) - 1);
    facts.output_units = units;
    facts.output_failures = failures;
    facts.buffered_bytes = buffered;
    facts.first_failure_status = first_failure;
    return facts;
}

struct Backend {
    rodaq::Result<void> prepare(const storage::PrepareConfig&, Deadline) {
        ++calls;
        return {};
    }

    rodaq::Result<void> prepare_descriptor(const storage::StreamDescriptor&, Deadline) {
        ++calls;
        return {};
    }

    rodaq::Result<void> open_segment(const storage::SegmentSpec&, Deadline) {
        ++calls;
        return {};
    }

    storage::ConsumeOutcome consume_batch(storage::Batch batch, Deadline) {
        ++calls;
        if (throw_error) {
            throw std::runtime_error("failure after consume entry");
        }
        return {
            rodaq::Status(rodaq::StatusCode::Unavailable, "partial"),
            {{sizeof(storage::BatchResult)},
             batch.count - 1,
             RODAQ_STORAGE_TAIL_UNKNOWN,
             RODAQ_STORAGE_PROGRESS_COMPLETE,
             0}};
    }

    rodaq::Result<void> request_soft_cut() {
        ++calls;
        return {};
    }

    rodaq::Result<storage::SegmentUsage> segment_usage() const {
        return storage::SegmentUsage{{sizeof(storage::SegmentUsage)}, 128, 32, 1, 0, 1, 1, {}};
    }

    rodaq::Result<storage::OutputFacts> output_facts() const { return make_facts("messages", 5); }

    rodaq::Result<storage::SegmentSealResult> seal_segment(storage::SealReason, Deadline) {
        ++calls;
        if (empty_close) {
            return storage::SegmentSealResult{{}, 0, make_facts("frames", 0)};
        }
        return storage::SegmentSealResult{
            {{"data/chunk-000/one.parquet", 3}}, 3, make_facts("frames", 1)};
    }

    rodaq::Result<void> abort_segment(Deadline) {
        ++calls;
        return {};
    }

    rodaq::Result<void> quiesce(Deadline) {
        ++calls;
        return {};
    }

    rodaq::Result<storage::BoundaryResult> apply_boundary(
        const storage::BoundaryCommand& command, Deadline) {
        ++calls;
        if (command.action == RODAQ_BOUNDARY_BEGIN_UNIT) {
            return storage::BoundaryResult{
                {sizeof(storage::BoundaryResult)}, RODAQ_BOUNDARY_EFFECT_CONTINUED, 0};
        }
        return storage::BoundaryResult{
            {sizeof(storage::BoundaryResult)}, RODAQ_BOUNDARY_EFFECT_SEAL_SEGMENT, 0};
    }

    std::uint32_t calls{0};
    bool throw_error{false};
    bool empty_close{false};
};

storage::PrepareConfig envelope() {
    return {
        {sizeof(storage::PrepareConfig)},
        4,
        8,
        4096,
        16384,  // Intentionally > max_segment_file_bytes (compression/subsampling allowed).
        100,
        1024,
        1024,
        2,
        2,
        2,
        2,
        2,
        8,
        64,
        128,
        0};
}

storage::Record make_record() {
    storage::Record result{};
    result.header.struct_size = sizeof(result);
    result.stream_id = 1;
    result.descriptor_id = 1;
    result.recording_time = 1000;
    return result;
}

TEST(StorageSdk, PrepareAndSegmentUsagePreserveCallerHeaderAndGuardBytes) {
    Backend backend;
    auto* context = reinterpret_cast<rodaq_interface_context_t*>(&backend);
    const auto config = envelope();
    EXPECT_EQ(
        storage::Provider<Backend>::prepare(context, &config, {RODAQ_DEADLINE_INFINITE}, nullptr),
        RODAQ_STATUS_OK);
    EXPECT_EQ(backend.calls, 1U);

    struct Guarded {
        storage::SegmentUsage usage;
        std::array<std::uint8_t, 16> guard;
    } output{};
    output.guard.fill(0xa5);
    output.usage.header.struct_size = sizeof(output.usage);
    EXPECT_EQ(
        storage::Provider<Backend>::segment_usage(context, &output.usage, nullptr),
        RODAQ_STATUS_OK);
    EXPECT_EQ(output.usage.header.struct_size, sizeof(output.usage));
    EXPECT_EQ(output.usage.file_bytes, 128ULL);
    EXPECT_EQ(output.usage.seal_reserve_bytes, 32ULL);
    EXPECT_EQ(output.usage.file_count, 1U);
    EXPECT_EQ(output.usage.seal_ready, 1U);
    EXPECT_EQ(output.usage.has_output_data, 1U);
    for (auto byte : output.guard) {
        EXPECT_EQ(byte, 0xa5);
    }

    output.usage.header.struct_size = 0;
    output.usage.file_bytes = 999;
    EXPECT_EQ(
        storage::Provider<Backend>::segment_usage(context, &output.usage, nullptr),
        RODAQ_STATUS_INVALID_ARGUMENT);
    EXPECT_EQ(output.usage.file_bytes, 999ULL);
}

TEST(StorageSdk, OutputFactsEnforcesFrozenValueSizeAndReservedFields) {
    Backend backend;
    auto* context = reinterpret_cast<rodaq_interface_context_t*>(&backend);
    storage::OutputFacts facts{};
    facts.header.struct_size = sizeof(facts) - 4;
    EXPECT_EQ(
        storage::Provider<Backend>::output_facts(context, &facts, nullptr),
        RODAQ_STATUS_INVALID_ARGUMENT);

    facts.header.struct_size = sizeof(facts);
    EXPECT_EQ(storage::Provider<Backend>::output_facts(context, &facts, nullptr), RODAQ_STATUS_OK);
    EXPECT_STREQ(facts.unit_name, "messages");
    EXPECT_EQ(facts.output_units, 5ULL);
    EXPECT_EQ(facts.reserved0, 0U);
    EXPECT_EQ(facts.reserved1, 0U);

    facts.header.struct_size = sizeof(facts) + 1;
    EXPECT_EQ(
        storage::Provider<Backend>::output_facts(context, &facts, nullptr),
        RODAQ_STATUS_INVALID_ARGUMENT);

    auto bad = make_facts("frames", 1);
    bad.header.struct_size = sizeof(bad) - 1;
    EXPECT_FALSE(storage::abi::valid_output_facts(bad));
    bad.header.struct_size = sizeof(bad) + 1;
    EXPECT_FALSE(storage::abi::valid_output_facts(bad));

    bad = make_facts("frames", 1);
    bad.reserved0 = 1;
    EXPECT_FALSE(storage::abi::valid_output_facts(bad));
    bad = make_facts("frames", 1);
    bad.reserved1 = 1;
    EXPECT_FALSE(storage::abi::valid_output_facts(bad));
    bad = make_facts("frames", 1, 1, RODAQ_STATUS_OK);
    EXPECT_FALSE(storage::abi::valid_output_facts(bad));
    bad = make_facts("frames", 1, 0, RODAQ_STATUS_UNAVAILABLE);
    EXPECT_FALSE(storage::abi::valid_output_facts(bad));
    bad = make_facts("", 1);
    EXPECT_FALSE(storage::abi::valid_output_facts(bad));
}

TEST(StorageSdk, ValidationFailureIsUnconsumedButEnteredExceptionIsUnknown) {
    Backend backend;
    auto value = make_record();
    storage::BatchResult output{
        {sizeof(output)}, 99, RODAQ_STORAGE_TAIL_NONE, RODAQ_STORAGE_PROGRESS_COMPLETE, 0};
    value.stream_id = 0;
    auto* context = reinterpret_cast<rodaq_interface_context_t*>(&backend);
    EXPECT_EQ(
        storage::Provider<Backend>::consume_batch(
            context, &value, 1, {RODAQ_DEADLINE_INFINITE}, &output, nullptr),
        RODAQ_STATUS_INVALID_ARGUMENT);
    EXPECT_EQ(output.consumed_prefix, 0U);
    EXPECT_EQ(output.tail_state, RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED);
    EXPECT_EQ(backend.calls, 0U);

    value = make_record();
    backend.throw_error = true;
    EXPECT_EQ(
        storage::Provider<Backend>::consume_batch(
            context, &value, 1, {RODAQ_DEADLINE_INFINITE}, &output, nullptr),
        RODAQ_STATUS_INTERNAL);
    EXPECT_EQ(output.consumed_prefix, 0U);
    EXPECT_EQ(output.tail_state, RODAQ_STORAGE_TAIL_UNKNOWN);
    EXPECT_EQ(backend.calls, 1U);
}

TEST(StorageSdk, SealSupportsNestedPathsAndLegalEmptyClose) {
    Backend backend;
    auto* context = reinterpret_cast<rodaq_interface_context_t*>(&backend);
    std::array<char, 64> path{};
    std::array<char, 64> unused{};
    std::array<rodaq_sealed_file_t, 2> files{
        {{{path.data(), path.size(), 0}, 0}, {{nullptr, 0, 0}, 0}}};
    rodaq_storage_seal_result_t output{
        {sizeof(output)},
        files.data(),
        files.size(),
        0,
        0,
        {{sizeof(storage::OutputFacts)}, {}, 0, 0, 0, 0, 0, RODAQ_STATUS_OK, 0}};
    EXPECT_EQ(
        storage::Provider<Backend>::seal_segment(
            context, RODAQ_SEAL_REASON_STOP, {RODAQ_DEADLINE_INFINITE}, &output, nullptr),
        RODAQ_STATUS_INVALID_ARGUMENT);
    EXPECT_EQ(backend.calls, 0U);

    files[1].relative_path = {unused.data(), unused.size(), 0};
    EXPECT_EQ(
        storage::Provider<Backend>::seal_segment(
            context, RODAQ_SEAL_REASON_STOP, {RODAQ_DEADLINE_INFINITE}, &output, nullptr),
        RODAQ_STATUS_OK);
    EXPECT_EQ(backend.calls, 1U);
    EXPECT_EQ(output.file_count, 1U);
    EXPECT_EQ(output.total_physical_bytes, 3ULL);
    EXPECT_EQ(output.final_output.output_units, 1ULL);
    EXPECT_STREQ(path.data(), "data/chunk-000/one.parquet");
    EXPECT_EQ(files[1].relative_path.data, unused.data());
    EXPECT_EQ(files[1].relative_path.size, 0U);

    backend.empty_close = true;
    EXPECT_EQ(
        storage::Provider<Backend>::seal_segment(
            context, RODAQ_SEAL_REASON_STOP, {RODAQ_DEADLINE_INFINITE}, &output, nullptr),
        RODAQ_STATUS_OK);
    EXPECT_EQ(output.file_count, 0U);
    EXPECT_EQ(output.total_physical_bytes, 0ULL);
    EXPECT_EQ(output.final_output.output_units, 0ULL);
}

TEST(StorageSdk, BoundaryProviderEnforcesBeginEffectAndValidatesCommand) {
    Backend backend;
    auto* context = reinterpret_cast<rodaq_interface_context_t*>(&backend);
    storage::BoundaryCommand cmd{};
    cmd.header.struct_size = sizeof(cmd);
    cmd.action = RODAQ_BOUNDARY_BEGIN_UNIT;
    storage::BoundaryResult result{{sizeof(result)}, 0, 0};
    EXPECT_EQ(
        storage::BoundaryProvider<Backend>::apply_boundary(
            context, &cmd, {RODAQ_DEADLINE_INFINITE}, &result, nullptr),
        RODAQ_STATUS_OK);
    EXPECT_EQ(result.effect, RODAQ_BOUNDARY_EFFECT_CONTINUED);

    cmd.action = RODAQ_BOUNDARY_FINISH_UNIT;
    EXPECT_EQ(
        storage::BoundaryProvider<Backend>::apply_boundary(
            context, &cmd, {RODAQ_DEADLINE_INFINITE}, &result, nullptr),
        RODAQ_STATUS_OK);
    EXPECT_EQ(result.effect, RODAQ_BOUNDARY_EFFECT_SEAL_SEGMENT);

    cmd.reserved0 = 1;
    EXPECT_EQ(
        storage::BoundaryProvider<Backend>::apply_boundary(
            context, &cmd, {RODAQ_DEADLINE_INFINITE}, &result, nullptr),
        RODAQ_STATUS_INVALID_ARGUMENT);
}

TEST(StorageValidation, OutcomeAndPathRulesCoverAllRevision2MatrixCells) {
    storage::BatchResult result{
        {sizeof(result)}, 2, RODAQ_STORAGE_TAIL_NONE, RODAQ_STORAGE_PROGRESS_COMPLETE, 0};
    EXPECT_TRUE(storage::abi::valid_outcome(RODAQ_STATUS_OK, result, 2));
    EXPECT_TRUE(storage::abi::valid_outcome(RODAQ_STATUS_UNAVAILABLE, result, 2));

    // Legal partial consumption (including K=0) requires OK + LEGAL_BOUNDARY +
    // DEFINITELY_UNCONSUMED.
    result.consumed_prefix = 1;
    result.tail_state = RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED;
    result.progress = RODAQ_STORAGE_PROGRESS_LEGAL_BOUNDARY;
    EXPECT_TRUE(storage::abi::valid_outcome(RODAQ_STATUS_OK, result, 2));
    EXPECT_FALSE(storage::abi::valid_outcome(RODAQ_STATUS_UNAVAILABLE, result, 2));
    result.consumed_prefix = 0;
    EXPECT_TRUE(storage::abi::valid_outcome(RODAQ_STATUS_OK, result, 2));

    // Non-OK with UNKNOWN tail requires PROGRESS_COMPLETE.
    result.consumed_prefix = 1;
    result.tail_state = RODAQ_STORAGE_TAIL_UNKNOWN;
    result.progress = RODAQ_STORAGE_PROGRESS_COMPLETE;
    EXPECT_TRUE(storage::abi::valid_outcome(RODAQ_STATUS_UNAVAILABLE, result, 2));
    EXPECT_FALSE(storage::abi::valid_outcome(RODAQ_STATUS_OK, result, 2));
    EXPECT_FALSE(storage::abi::valid_outcome(99, result, 2));

    // Safe relative path and prefix-conflict checks.
    EXPECT_TRUE(storage::abi::valid_relative_path("data/chunk-000/file-000.parquet", 8));
    EXPECT_FALSE(storage::abi::valid_relative_path("manifest.json", 8));
    EXPECT_FALSE(storage::abi::valid_relative_path("manifest.json/extra", 8));
    EXPECT_FALSE(storage::abi::valid_relative_path("/abs/path", 8));
    EXPECT_FALSE(storage::abi::valid_relative_path("a/../b", 8));
    EXPECT_FALSE(storage::abi::valid_relative_path("a//b", 8));
    EXPECT_FALSE(storage::abi::valid_relative_path("a\\b", 8));
    EXPECT_FALSE(storage::abi::valid_relative_path("a/b/c", 2));
    EXPECT_TRUE(storage::abi::paths_conflict("a/b", "a/b/c"));
    EXPECT_FALSE(storage::abi::paths_conflict("a/b", "a/bc"));
}

}  // namespace
