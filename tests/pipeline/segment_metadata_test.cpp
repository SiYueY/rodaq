#include "pipeline/segment_metadata.hpp"
#include "pipeline/descriptor.hpp"
#include "../data/manifest_fixture.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <vector>

namespace {

namespace pipeline = rodaq::pipeline;
namespace data = rodaq::data;
using pipeline::RecordSettlementKind;
using rodaq::StatusCode;

rodaq::storage::PrepareConfig envelope() {
    rodaq::storage::PrepareConfig result{};
    result.header.struct_size = sizeof(result);
    result.max_segment_records = 1000;
    result.max_files = 2;
    result.max_dirs = 2;
    result.max_tree_depth = 2;
    result.max_relative_path_bytes = 64;
    result.max_total_path_bytes = 256;
    return result;
}

data::ManifestLimits limits() {
    data::ManifestLimits result;
    result.max_bytes = 8192;
    result.max_descriptors = 4;
    result.max_streams = 2;
    return result;
}

rodaq::time::ClockSample received(std::uint64_t mono = 100) {
    return {mono, static_cast<std::int64_t>(mono + 1000), 1};
}

std::vector<data::FileEvidence> files() { return {{"data.mcap", 3}}; }

rodaq::WallTime committed_at() {
    return rodaq::WallTime{std::chrono::nanoseconds{1700000000000000000LL}};
}

pipeline::SegmentMetadata prepare() {
    auto created = pipeline::SegmentMetadata::create(
        rodaq::test::manifest_identity(), {1}, envelope(), limits());
    EXPECT_TRUE(created.ok());
    auto metadata = std::move(created.value());
    EXPECT_TRUE(metadata.ensure_descriptor(rodaq::test::manifest_descriptor()).ok());
    return metadata;
}

TEST(SegmentMetadata, DescriptorRegistrationIsIdempotentAndFactsCannotChange) {
    auto metadata = prepare();
    EXPECT_EQ(metadata.snapshot().descriptors, 1U);
    EXPECT_TRUE(metadata.ensure_descriptor(rodaq::test::manifest_descriptor()).ok());
    EXPECT_EQ(metadata.snapshot().descriptors, 1U);

    auto changed = rodaq::test::manifest_descriptor();
    changed.channel_name = "/other";
    EXPECT_EQ(metadata.ensure_descriptor(changed).status().code(), StatusCode::Conflict);
}

TEST(SegmentMetadata, SettlementCountersAreMutuallyExclusiveAndSequenceIsStrict) {
    auto metadata = prepare();
    ASSERT_TRUE(
        metadata.attribute_record(1, 1, 10, received(), 1000, RecordSettlementKind::Consumed, 4)
            .ok());
    ASSERT_TRUE(metadata
                    .attribute_record(
                        1, 1, 11, received(101), 1001, RecordSettlementKind::KnownUnconsumed, 4)
                    .ok());
    ASSERT_TRUE(
        metadata.attribute_record(1, 1, 12, received(102), 1002, RecordSettlementKind::Unknown, 4)
            .ok());
    const auto snapshot = metadata.snapshot();
    EXPECT_EQ(snapshot.accepted, 3U);
    EXPECT_EQ(snapshot.consumed, 1U);
    EXPECT_EQ(snapshot.known_unconsumed, 1U);
    EXPECT_EQ(snapshot.unknown, 1U);
    EXPECT_EQ(snapshot.logical_bytes, 4U);
    EXPECT_EQ(pipeline::unsettled_record_count(snapshot).value(), 0U);

    EXPECT_EQ(
        metadata.attribute_record(1, 1, 11, received(103), 1003, RecordSettlementKind::Consumed, 4)
            .status()
            .code(),
        StatusCode::ResourceExhausted);
}

TEST(SegmentMetadata, AttributeRejectsUnregisteredStreamsAndAllowsPostCutSettlement) {
    auto metadata = prepare();
    EXPECT_EQ(
        metadata.attribute_record(2, 2, 1, received(), 1000, RecordSettlementKind::Consumed, 4)
            .status()
            .code(),
        StatusCode::InvalidState);
    // Closing admission stops new recruitment; an already accepted Record may
    // still be attributed by the single Writer lane at the cut.
    metadata.close_admission();
    EXPECT_TRUE(
        metadata.attribute_record(1, 1, 1, received(), 1000, RecordSettlementKind::Consumed, 4)
            .ok());
}

TEST(SegmentMetadata, CaptureManifestRequiresEveryAcceptedInputConsumed) {
    auto metadata = prepare();
    ASSERT_TRUE(
        metadata.attribute_record(1, 1, 10, received(), 1000, RecordSettlementKind::Consumed, 4)
            .ok());
    metadata.close_admission();
    auto output = rodaq::OutputSummary{"record", 1, 0, 0};
    auto captured = metadata.capture_manifest(files(), committed_at(), output);
    ASSERT_TRUE(captured.ok()) << captured.status().message();
    EXPECT_EQ(captured.value().logical_bytes, 4U);
    EXPECT_EQ(captured.value().output_summary.output_units, 1U);

    auto metadata2 = prepare();
    ASSERT_TRUE(
        metadata2.attribute_record(1, 1, 10, received(), 1000, RecordSettlementKind::Consumed, 4)
            .ok());
    ASSERT_TRUE(metadata2
                    .attribute_record(
                        1, 1, 11, received(101), 1001, RecordSettlementKind::KnownUnconsumed, 4)
                    .ok());
    metadata2.close_admission();
    EXPECT_EQ(
        metadata2.capture_manifest(files(), committed_at(), output).status().code(),
        StatusCode::InvalidState);
}

TEST(SegmentMetadata, OutputEvidenceKeepsUnknownDistinctFromZero) {
    auto metadata = prepare();
    metadata.record_current_output(rodaq::OutputSummary{"record", 3, 1, 0}, 12);
    auto snapshot = metadata.snapshot();
    ASSERT_TRUE(snapshot.current_output.has_value());
    EXPECT_EQ(snapshot.current_output->output_units, 3U);
    EXPECT_EQ(snapshot.buffered_bytes, 12U);
    metadata.record_final_output_unknown();
    snapshot = metadata.snapshot();
    EXPECT_FALSE(snapshot.final_output.has_value());
    EXPECT_TRUE(snapshot.final_output_unknown);
}

TEST(SegmentMetadata, OutOfOrderOrOverflowingCountersAreRejected) {
    pipeline::SegmentMetadataSnapshot snapshot;
    snapshot.accepted = 2;
    snapshot.consumed = 3;
    EXPECT_EQ(pipeline::unsettled_record_count(snapshot).status().code(), StatusCode::DataLoss);
    snapshot.consumed = 1;
    snapshot.known_unconsumed = 2;
    EXPECT_EQ(pipeline::unsettled_record_count(snapshot).status().code(), StatusCode::DataLoss);
}

}  // namespace
