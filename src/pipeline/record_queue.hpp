#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <rodaq/data/data_service.hpp>
#include <rodaq/plugin/deadline.hpp>
#include <rodaq/result.hpp>
#include <rodaq/storage/types.hpp>
#include <rodaq/task/config.hpp>

#include "../data/sealed_segment.hpp"
#include "record.hpp"

namespace rodaq::pipeline {

struct RecordQueueState;
class RecordQueue;

enum class QueueItemKind { Record, DescriptorPrepare, Boundary, DrainCut };

template <typename T>
class ControlReply {
public:
    void complete(Result<T> value) noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (result_.has_value()) {
                return;
            }
            result_.emplace(std::move(value));
        }
        ready_.notify_all();
    }

    Result<T> wait(plugin::Deadline deadline) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (deadline.is_infinite()) {
            ready_.wait(lock, [&] { return result_.has_value(); });
        } else {
            auto remaining = deadline.remaining();
            if (!remaining.ok()) {
                return remaining.status();
            }
            if (!ready_.wait_for(lock, remaining.value(), [&] { return result_.has_value(); })) {
                return Status(StatusCode::DeadlineExceeded, {});
            }
        }
        return *result_;
    }

    // Boundary dispatch and pre-dispatch cancellation share this short domain.
    // A completed observer never authorizes release of an actual native owner.
    bool begin_dispatch() noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        if (result_ || dispatched_) {
            return false;
        }
        dispatched_ = true;
        return true;
    }

    bool cancel_undispatched(Status reason) noexcept {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (dispatched_) {
                return false;
            }
            if (!result_) {
                result_.emplace(std::move(reason));
            }
        }
        ready_.notify_all();
        return true;
    }

    bool dispatched() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return dispatched_;
    }

    bool settled() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return result_.has_value();
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable ready_;
    std::optional<Result<T>> result_;
    bool dispatched_{false};
};

struct BoundaryControlOutcome {
    storage::BoundaryEffect effect{RODAQ_BOUNDARY_EFFECT_CONTINUED};
    std::optional<DataId> committed_data;
};

struct DescriptorControlItem {
    DescriptorRef descriptor;
    plugin::Deadline deadline{plugin::Deadline::infinite()};
    ControlGeneration generation{0};
    std::shared_ptr<ControlReply<void>> reply;
};

struct BoundaryControlItem {
    storage::BoundaryAction action{RODAQ_BOUNDARY_FINISH_UNIT};
    std::string metadata_format;
    std::string metadata_json;
    plugin::Deadline deadline{plugin::Deadline::infinite()};
    ControlGeneration generation{0};
    std::shared_ptr<ControlReply<BoundaryControlOutcome>> reply;
    std::function<Result<DataId>(data::SealedSegment)> publish{};
};

struct DrainCutItem {
    storage::SealReason reason{RODAQ_SEAL_REASON_STOP};
    ControlGeneration generation{0};
    std::uint64_t accepted_watermark{0};
    std::shared_ptr<ControlReply<void>> reply;
};

using ControlItem = std::variant<DescriptorControlItem, BoundaryControlItem, DrainCutItem>;

class QueueReservation {
public:
    QueueReservation(const QueueReservation&) = delete;
    QueueReservation& operator=(const QueueReservation&) = delete;
    QueueReservation(QueueReservation&& other) noexcept;
    QueueReservation& operator=(QueueReservation&& other) noexcept;
    ~QueueReservation() noexcept;

private:
    friend class RecordQueue;
    explicit QueueReservation(std::shared_ptr<RecordQueueState> state) noexcept;
    void release() noexcept;
    std::shared_ptr<RecordQueueState> state_;
};

class ControlReservation {
public:
    ControlReservation(const ControlReservation&) = delete;
    ControlReservation& operator=(const ControlReservation&) = delete;
    ControlReservation(ControlReservation&& other) noexcept;
    ControlReservation& operator=(ControlReservation&& other) noexcept;
    ~ControlReservation() noexcept;

private:
    friend class RecordQueue;
    explicit ControlReservation(std::shared_ptr<RecordQueueState> state) noexcept;
    void release() noexcept;
    std::shared_ptr<RecordQueueState> state_;
};

class TerminalCutReservation {
public:
    TerminalCutReservation(const TerminalCutReservation&) = delete;
    TerminalCutReservation& operator=(const TerminalCutReservation&) = delete;
    TerminalCutReservation(TerminalCutReservation&& other) noexcept;
    TerminalCutReservation& operator=(TerminalCutReservation&& other) noexcept;
    ~TerminalCutReservation() noexcept;

private:
    friend class RecordQueue;
    explicit TerminalCutReservation(std::shared_ptr<RecordQueueState> state) noexcept;
    void release() noexcept;
    std::shared_ptr<RecordQueueState> state_;
};

struct RecordQueueSnapshot {
    std::size_t capacity{0};
    std::size_t control_capacity{0};
    std::size_t queued_records{0};
    std::size_t reserved_slots{0};
    std::size_t queued_controls{0};
    std::size_t reserved_controls{0};
    bool terminal_cut_reserved{false};
    bool terminal_cut_queued{false};
    std::size_t high_water_records{0};
    std::uint64_t queued_logical_bytes{0};
    std::uint64_t high_water_logical_bytes{0};
    std::optional<std::uint64_t> oldest_receive_monotonic;
    bool accepting{false};
};

// Unified bounded FIFO for Records and Control items (DescriptorPrepare,
// Boundary, DrainCut). Data credits, normal control credits, and the single
// dedicated terminal cut slot are independent, while sharing one ring order.
// Always acquire Gate before Queue when publishing.
class RecordQueue {
public:
    static Result<RecordQueue> create(std::size_t data_capacity, std::size_t control_capacity = 16);
    RecordQueue(const RecordQueue&) = delete;
    RecordQueue& operator=(const RecordQueue&) = delete;
    RecordQueue(RecordQueue&&) noexcept = default;
    RecordQueue& operator=(RecordQueue&&) noexcept = default;

    Result<QueueReservation> reserve();
    Result<ControlReservation> reserve_control();
    // Succeeds at most once even when data and normal control pools are full.
    Result<TerminalCutReservation> reserve_terminal_cut();

    // Non-failing O(1) publication into the unified FIFO ring.
    void publish(QueueReservation reservation, Record record) noexcept;
    void publish_control(ControlReservation reservation, DescriptorControlItem item) noexcept;
    void publish_control(ControlReservation reservation, BoundaryControlItem item) noexcept;
    void publish_terminal_cut(TerminalCutReservation reservation, DrainCutItem item) noexcept;

    std::optional<QueueItemKind> peek_kind() const;
    // Payload bytes of the Record at the FIFO head, if and only if it is a Record.
    Result<std::optional<std::uint32_t>> peek_record_bytes() const;
    std::optional<Record> pop();
    std::optional<ControlItem> pop_control();

    // Pops only contiguous Record items at the FIFO head, stopping before any
    // control item. Destination must be empty with max_records capacity.
    // Returns the next item kind at the queue head, if any.
    Result<std::optional<QueueItemKind>> pop_record_batch(
        std::size_t max_records, std::uint64_t max_bytes, std::vector<Record>& destination);

    void stop_reservations();
    // Permanently cancel queued and not-yet-published descriptor prepares.
    // Already dispatched work, ordered Boundaries and terminal cuts retain their owners.
    void fence_descriptors() noexcept;
    // Lifecycle fencing cancels only undispatched ordinary controls. Records,
    // terminal cuts and already-popped native work keep their original owners.
    void fence_pending_controls() noexcept;
    RecordQueueSnapshot snapshot() const;

private:
    void fence_controls(bool include_boundaries) noexcept;
    explicit RecordQueue(std::shared_ptr<RecordQueueState> state) noexcept;
    std::shared_ptr<RecordQueueState> state_;
};

}  // namespace rodaq::pipeline
