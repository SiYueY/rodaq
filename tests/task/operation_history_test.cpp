#include "task/operation_history.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <string>

namespace {

namespace task = rodaq::task;
using namespace std::chrono_literals;
using rodaq::OperationKind;
using rodaq::OperationState;
using rodaq::StatusCode;
using rodaq::WallTime;

rodaq::TaskId task_id() {
    return rodaq::parse_task_id("01234567-89ab-4cde-8fab-0123456789ab").value();
}

rodaq::OperationSnapshot make_op(
    std::uint64_t generation, OperationKind kind = OperationKind::Start) {
    rodaq::OperationSnapshot snap;
    snap.operation_id.value[15] = static_cast<std::uint8_t>(generation);
    snap.control_generation = generation;
    snap.kind = kind;
    snap.state = OperationState::Accepted;
    snap.accepted_at = WallTime{1s};
    return snap;
}

TEST(OperationRegistry, TypedDuplicateSuppressionAndConflictOnChangedSignature) {
    task::OperationRegistry reg({8, 1h});
    task::RequestSignature sig{OperationKind::Start, {true, 1}, std::nullopt};
    const auto op = make_op(2, OperationKind::Start);
    ASSERT_TRUE(reg.record("req-1", sig, op, WallTime{1s}).ok());

    auto found = reg.find_request("req-1", sig, WallTime{2s});
    ASSERT_TRUE(found.ok());
    EXPECT_EQ(found.value(), op.operation_id);

    task::RequestSignature diff{OperationKind::Stop, {true, 1}, std::nullopt};
    EXPECT_EQ(reg.find_request("req-1", diff, WallTime{2s}).status().code(), StatusCode::Conflict);
    EXPECT_EQ(reg.find_request("unknown", sig, WallTime{2s}).status().code(), StatusCode::NotFound);
}

TEST(OperationRegistry, BoundaryReplayIncludesTargetActionAndCanonicalMetadata) {
    task::OperationRegistry registry({8, 1h});
    task::RequestSignature signature{
        OperationKind::TriggerBoundary,
        {true, 7},
        std::nullopt,
        rodaq::BoundaryRequest{
            2, rodaq::BoundaryAction::BeginUnit, "fixture/1.0", R"({"seed":3})"}};
    auto operation = make_op(7, OperationKind::TriggerBoundary);
    operation.boundary_target = rodaq::BoundaryTarget{2, rodaq::BoundaryAction::BeginUnit};
    ASSERT_TRUE(registry.record("boundary", signature, operation, WallTime{1s}).ok());
    EXPECT_EQ(
        registry.find_request("boundary", signature, WallTime{2s}).value(), operation.operation_id);
    for (unsigned change = 0; change < 4; ++change) {
        auto different = signature;
        switch (change) {
            case 0:
                different.boundary->pipeline_id = 3;
                break;
            case 1:
                different.boundary->action = rodaq::BoundaryAction::DiscardUnit;
                break;
            case 2:
                different.boundary->metadata_format = "fixture/2.0";
                break;
            case 3:
                different.boundary->metadata_json = R"({"seed":4})";
                break;
        }
        EXPECT_EQ(
            registry.find_request("boundary", different, WallTime{2s}).status().code(),
            StatusCode::Conflict);
    }
    const auto saved = registry.get(operation.operation_id, WallTime{2s});
    ASSERT_TRUE(saved.ok());
    ASSERT_TRUE(saved.value().boundary_target);
    EXPECT_EQ(saved.value().boundary_target->pipeline_id, 2U);
    EXPECT_EQ(saved.value().boundary_target->action, rodaq::BoundaryAction::BeginUnit);
}

TEST(OperationRegistry, BoundaryCompletionPreservesFirstTerminalWithoutCopyingHistory) {
    for (const auto first :
         {OperationState::Succeeded, OperationState::Failed, OperationState::Superseded}) {
        task::OperationRegistry registry({8, 1h});
        auto operation = make_op(7, OperationKind::TriggerBoundary);
        const task::RequestSignature signature{
            OperationKind::TriggerBoundary,
            {},
            {},
            rodaq::BoundaryRequest{2, rodaq::BoundaryAction::BeginUnit, {}, {}}};
        ASSERT_TRUE(registry.record("boundary", signature, operation, WallTime{1s}).ok());
        operation.state = first;
        operation.terminal_at = WallTime{2s};
        ASSERT_TRUE(registry.update_if_pending(operation));
        operation.state = OperationState::Succeeded;
        operation.terminal_at = WallTime{3s};
        EXPECT_FALSE(registry.update_if_pending(operation));
        const auto saved = registry.get(operation.operation_id, WallTime{4s});
        ASSERT_TRUE(saved.ok());
        EXPECT_EQ(saved->state, first);
        EXPECT_EQ(saved->terminal_at, WallTime{2s});
    }
}

TEST(OperationRegistry, EvictsOldestTerminalEntriesByCountAndTtlAndPreservesKeysetPagination) {
    task::OperationRegistry reg({2, 10s});
    for (std::uint64_t i = 1; i <= 3; ++i) {
        auto op = make_op(i);
        op.state = OperationState::Succeeded;
        op.terminal_at = WallTime{std::chrono::seconds(i)};
        ASSERT_TRUE(reg.record(
                           "req-" + std::to_string(i), {OperationKind::Start, {}, std::nullopt}, op,
                           WallTime{std::chrono::seconds(i)})
                        .ok());
    }
    auto page1 = reg.list(task_id(), {"", 1}, WallTime{4s});
    ASSERT_TRUE(page1.ok());
    ASSERT_EQ(page1.value().items.size(), 1U);
    EXPECT_EQ(page1.value().items[0].control_generation, 3ULL);
    EXPECT_TRUE(page1.value().has_more);
    EXPECT_TRUE(page1.value().history_truncated);

    auto page2 = reg.list(task_id(), {page1.value().next_cursor, 2}, WallTime{4s});
    ASSERT_TRUE(page2.ok());
    ASSERT_EQ(page2.value().items.size(), 1U);
    EXPECT_EQ(page2.value().items[0].control_generation, 2ULL);
    EXPECT_FALSE(page2.value().has_more);

    // After TTL elapses (terminal_at + 10s), expired entries are pruned.
    auto expired =
        reg.find_request("req-2", {OperationKind::Start, {}, std::nullopt}, WallTime{20s});
    EXPECT_EQ(expired.status().code(), StatusCode::NotFound);
}

TEST(OperationRegistry, FullRegistryAdmitsSupersedingStopWithoutDroppingCurrentOnRejection) {
    task::OperationRegistry reg({1, 1h});
    const auto start = make_op(2);
    const auto stop = make_op(3, OperationKind::Stop);
    const task::RequestSignature start_signature{OperationKind::Start, {}, {}};
    const task::RequestSignature stop_signature{OperationKind::Stop, {}, {}};
    ASSERT_TRUE(reg.record("start", start_signature, start, WallTime{1s}).ok());
    EXPECT_EQ(
        reg.record("stop", stop_signature, stop, WallTime{2s}).status().code(),
        StatusCode::ResourceExhausted);
    ASSERT_TRUE(reg.get(start.operation_id, WallTime{2s}).ok());
    EXPECT_EQ(reg.get(start.operation_id, WallTime{2s}).value().state, OperationState::Accepted);
    ASSERT_TRUE(reg.record("stop", stop_signature, stop, WallTime{2s}, start.operation_id).ok());
    EXPECT_EQ(reg.find_request("stop", stop_signature, WallTime{2s}).value(), stop.operation_id);
    const auto page = reg.list(task_id(), {"", 4}, WallTime{2s}).value();
    ASSERT_EQ(page.items.size(), 1);
    EXPECT_TRUE(page.history_truncated);
    EXPECT_EQ(page.items[0].operation_id, stop.operation_id);
}

TEST(CreateRegistry, SuppressesDuplicatesAndRejectsConflictingConfig) {
    task::CreateRegistry reg({4, 1h});
    rodaq::TaskConfig cfg1;
    cfg1.name = "a";
    rodaq::TaskConfig cfg2;
    cfg2.name = "b";
    const auto id = task_id();
    reg.record("create-1", cfg1, id, WallTime{1s});
    EXPECT_EQ(reg.find("create-1", cfg1, WallTime{2s}).value(), id);
    EXPECT_EQ(reg.find("create-1", cfg2, WallTime{2s}).status().code(), StatusCode::Conflict);
    EXPECT_EQ(reg.find("missing", cfg1, WallTime{2s}).status().code(), StatusCode::NotFound);
}

TEST(CreateRegistry, EvictsOnlyAfterSuccessfulRecordAndKeepsBoundedHistory) {
    task::CreateRegistry reg({1, 1h});
    rodaq::TaskConfig cfg;
    cfg.name = "a";
    const auto id = task_id();
    reg.record("first", cfg, id, WallTime{1s});
    EXPECT_EQ(reg.find("first", cfg, WallTime{2s}).value(), id);
    reg.record("second", cfg, id, WallTime{2s});
    EXPECT_EQ(reg.find("first", cfg, WallTime{3s}).status().code(), StatusCode::NotFound);
    EXPECT_EQ(reg.find("second", cfg, WallTime{3s}).value(), id);
}

}  // namespace
