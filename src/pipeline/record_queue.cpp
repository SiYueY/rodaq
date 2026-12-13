#include "record_queue.hpp"

#include <algorithm>
#include <cassert>
#include <limits>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

namespace rodaq::pipeline {
namespace {

struct QueueEntry {
    QueueItemKind kind{QueueItemKind::Record};
    std::optional<Record> record;
    std::optional<ControlItem> control;

    explicit QueueEntry(Record value) noexcept
    : kind(QueueItemKind::Record), record(std::move(value)) {}

    QueueEntry(QueueItemKind item_kind, ControlItem value) noexcept
    : kind(item_kind), control(std::move(value)) {}
};

}  // namespace

struct RecordQueueState {
    std::mutex mutex;
    std::vector<std::optional<QueueEntry>> slots;
    std::size_t ring_capacity{0};
    std::size_t read_position{0};
    std::size_t write_position{0};
    std::size_t queued_total{0};
    bool terminal_cut_consumed{false};
    bool descriptors_fenced{false};
    bool boundaries_fenced{false};
    RecordQueueSnapshot counters;
};

QueueReservation::QueueReservation(std::shared_ptr<RecordQueueState> state) noexcept
: state_(std::move(state)) {}

QueueReservation::QueueReservation(QueueReservation&& other) noexcept
: state_(std::move(other.state_)) {}

QueueReservation& QueueReservation::operator=(QueueReservation&& other) noexcept {
    if (this != &other) {
        release();
        state_ = std::move(other.state_);
    }
    return *this;
}

QueueReservation::~QueueReservation() noexcept { release(); }

void QueueReservation::release() noexcept {
    if (state_) {
        auto state = std::move(state_);
        std::lock_guard<std::mutex> lock(state->mutex);
        assert(state->counters.reserved_slots != 0);
        --state->counters.reserved_slots;
    }
}

ControlReservation::ControlReservation(std::shared_ptr<RecordQueueState> state) noexcept
: state_(std::move(state)) {}

ControlReservation::ControlReservation(ControlReservation&& other) noexcept
: state_(std::move(other.state_)) {}

ControlReservation& ControlReservation::operator=(ControlReservation&& other) noexcept {
    if (this != &other) {
        release();
        state_ = std::move(other.state_);
    }
    return *this;
}

ControlReservation::~ControlReservation() noexcept { release(); }

void ControlReservation::release() noexcept {
    if (state_) {
        auto state = std::move(state_);
        std::lock_guard<std::mutex> lock(state->mutex);
        assert(state->counters.reserved_controls != 0);
        --state->counters.reserved_controls;
    }
}

TerminalCutReservation::TerminalCutReservation(std::shared_ptr<RecordQueueState> state) noexcept
: state_(std::move(state)) {}

TerminalCutReservation::TerminalCutReservation(TerminalCutReservation&& other) noexcept
: state_(std::move(other.state_)) {}

TerminalCutReservation& TerminalCutReservation::operator=(TerminalCutReservation&& other) noexcept {
    if (this != &other) {
        release();
        state_ = std::move(other.state_);
    }
    return *this;
}

TerminalCutReservation::~TerminalCutReservation() noexcept { release(); }

void TerminalCutReservation::release() noexcept {
    if (state_) {
        auto state = std::move(state_);
        std::lock_guard<std::mutex> lock(state->mutex);
        assert(state->counters.terminal_cut_reserved);
        state->counters.terminal_cut_reserved = false;
    }
}

RecordQueue::RecordQueue(std::shared_ptr<RecordQueueState> state) noexcept
: state_(std::move(state)) {}

Result<RecordQueue> RecordQueue::create(std::size_t data_capacity, std::size_t control_capacity) {
    if (data_capacity == 0 || data_capacity > 65536 || control_capacity == 0 ||
        control_capacity > 65536) {
        return Status(StatusCode::InvalidArgument, {});
    }
    try {
        auto state = std::make_shared<RecordQueueState>();
        state->ring_capacity = data_capacity + control_capacity + 1;
        state->slots.resize(state->ring_capacity);
        state->counters.capacity = data_capacity;
        state->counters.control_capacity = control_capacity;
        state->counters.accepting = true;
        return RecordQueue(std::move(state));
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<QueueReservation> RecordQueue::reserve() {
    if (!state_) {
        return Status(StatusCode::InvalidState, {});
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    const auto& counters = state_->counters;
    if (!counters.accepting) {
        return Status(StatusCode::InvalidState, {});
    }
    if (counters.queued_records + counters.reserved_slots == counters.capacity) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    ++state_->counters.reserved_slots;
    return QueueReservation(state_);
}

Result<ControlReservation> RecordQueue::reserve_control() {
    if (!state_) {
        return Status(StatusCode::InvalidState, {});
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    const auto& counters = state_->counters;
    if (!counters.accepting) {
        return Status(StatusCode::InvalidState, {});
    }
    if (counters.queued_controls + counters.reserved_controls == counters.control_capacity) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    ++state_->counters.reserved_controls;
    return ControlReservation(state_);
}

Result<TerminalCutReservation> RecordQueue::reserve_terminal_cut() {
    if (!state_) {
        return Status(StatusCode::InvalidState, {});
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->counters.terminal_cut_reserved || state_->counters.terminal_cut_queued ||
        state_->terminal_cut_consumed) {
        return Status(StatusCode::Conflict, {});
    }
    state_->counters.terminal_cut_reserved = true;
    return TerminalCutReservation(state_);
}

void RecordQueue::publish(QueueReservation reservation, Record record) noexcept {
    assert(state_ && reservation.state_ == state_);
    assert(record.payload && record.charge && record.descriptor);
    assert(record.stream_id == record.descriptor->stream_id && record.acceptance_sequence != 0);
    assert(record.charge.logical_bytes() == record.payload.size());
    auto retained_state = std::move(reservation.state_);
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto& counters = state_->counters;
        assert(counters.reserved_slots != 0 && counters.queued_records < counters.capacity);
        assert(state_->queued_total < state_->ring_capacity);
        auto& slot = state_->slots[state_->write_position];
        assert(!slot);
        const auto logical_size = record.payload.size();
        slot.emplace(std::move(record));
        state_->write_position = (state_->write_position + 1) % state_->ring_capacity;
        ++state_->queued_total;
        --counters.reserved_slots;
        ++counters.queued_records;
        counters.queued_logical_bytes += logical_size;
        counters.high_water_records =
            std::max(counters.high_water_records, counters.queued_records);
        counters.high_water_logical_bytes =
            std::max(counters.high_water_logical_bytes, counters.queued_logical_bytes);
    }
}

void RecordQueue::publish_control(
    ControlReservation reservation, DescriptorControlItem item) noexcept {
    assert(state_ && reservation.state_ == state_ && item.descriptor);
    auto retained_state = std::move(reservation.state_);
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto& counters = state_->counters;
        assert(
            counters.reserved_controls != 0 &&
            counters.queued_controls < counters.control_capacity);
        if (state_->descriptors_fenced) {
            --counters.reserved_controls;
            if (item.reply) {
                item.reply->complete(Status(StatusCode::InvalidState, {}));
            }
            return;
        }
        assert(state_->queued_total < state_->ring_capacity);
        auto& slot = state_->slots[state_->write_position];
        assert(!slot);
        slot.emplace(QueueItemKind::DescriptorPrepare, ControlItem{std::move(item)});
        state_->write_position = (state_->write_position + 1) % state_->ring_capacity;
        ++state_->queued_total;
        --counters.reserved_controls;
        ++counters.queued_controls;
    }
}

void RecordQueue::publish_control(
    ControlReservation reservation, BoundaryControlItem item) noexcept {
    assert(state_ && reservation.state_ == state_);
    auto retained_state = std::move(reservation.state_);
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto& counters = state_->counters;
        assert(
            counters.reserved_controls != 0 &&
            counters.queued_controls < counters.control_capacity);
        if (state_->boundaries_fenced) {
            --counters.reserved_controls;
            if (item.reply) {
                item.reply->complete(Status(StatusCode::InvalidState, {}));
            }
            return;
        }
        assert(state_->queued_total < state_->ring_capacity);
        auto& slot = state_->slots[state_->write_position];
        assert(!slot);
        slot.emplace(QueueItemKind::Boundary, ControlItem{std::move(item)});
        state_->write_position = (state_->write_position + 1) % state_->ring_capacity;
        ++state_->queued_total;
        --counters.reserved_controls;
        ++counters.queued_controls;
    }
}

void RecordQueue::publish_terminal_cut(
    TerminalCutReservation reservation, DrainCutItem item) noexcept {
    assert(state_ && reservation.state_ == state_);
    auto retained_state = std::move(reservation.state_);
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        auto& counters = state_->counters;
        assert(counters.terminal_cut_reserved && !counters.terminal_cut_queued);
        assert(state_->queued_total < state_->ring_capacity);
        auto& slot = state_->slots[state_->write_position];
        assert(!slot);
        slot.emplace(QueueItemKind::DrainCut, ControlItem{std::move(item)});
        state_->write_position = (state_->write_position + 1) % state_->ring_capacity;
        ++state_->queued_total;
        counters.terminal_cut_reserved = false;
        counters.terminal_cut_queued = true;
    }
}

std::optional<QueueItemKind> RecordQueue::peek_kind() const {
    if (!state_) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->queued_total == 0) {
        return std::nullopt;
    }
    const auto& slot = state_->slots[state_->read_position];
    assert(slot);
    return slot->kind;
}

Result<std::optional<std::uint32_t>> RecordQueue::peek_record_bytes() const {
    if (!state_) {
        return Status(StatusCode::InvalidState, {});
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->queued_total == 0) {
        return std::optional<std::uint32_t>{};
    }
    const auto& slot = state_->slots[state_->read_position];
    assert(slot);
    if (slot->kind != QueueItemKind::Record) {
        return std::optional<std::uint32_t>{};
    }
    assert(slot->record);
    const auto size = slot->record->payload.size();
    if (size > std::numeric_limits<std::uint32_t>::max()) {
        return Status(StatusCode::DataLoss, {});
    }
    return std::optional<std::uint32_t>{static_cast<std::uint32_t>(size)};
}

std::optional<Record> RecordQueue::pop() {
    if (!state_) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->queued_total == 0) {
        return std::nullopt;
    }
    auto& slot = state_->slots[state_->read_position];
    assert(slot);
    if (slot->kind != QueueItemKind::Record) {
        return std::nullopt;
    }
    assert(slot->record);
    const auto logical_size = slot->record->payload.size();
    std::optional<Record> record(std::move(*slot->record));
    slot.reset();
    state_->read_position = (state_->read_position + 1) % state_->ring_capacity;
    --state_->queued_total;
    --state_->counters.queued_records;
    state_->counters.queued_logical_bytes -= logical_size;
    return record;
}

std::optional<ControlItem> RecordQueue::pop_control() {
    if (!state_) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->queued_total == 0) {
        return std::nullopt;
    }
    auto& slot = state_->slots[state_->read_position];
    assert(slot);
    if (slot->kind == QueueItemKind::Record) {
        return std::nullopt;
    }
    assert(slot->control);
    const auto kind = slot->kind;
    std::optional<ControlItem> item(std::move(*slot->control));
    slot.reset();
    state_->read_position = (state_->read_position + 1) % state_->ring_capacity;
    --state_->queued_total;
    if (kind == QueueItemKind::DrainCut) {
        state_->counters.terminal_cut_queued = false;
        state_->terminal_cut_consumed = true;
    } else {
        assert(state_->counters.queued_controls != 0);
        --state_->counters.queued_controls;
    }
    return item;
}

Result<std::optional<QueueItemKind>> RecordQueue::pop_record_batch(
    std::size_t max_records, std::uint64_t max_bytes, std::vector<Record>& destination) {
    if (!state_ || max_records == 0 || max_records > 65536 || max_bytes == 0 ||
        !destination.empty() || destination.capacity() < max_records) {
        return Status(StatusCode::InvalidArgument, {});
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    auto& counters = state_->counters;
    std::uint64_t bytes = 0;
    while (state_->queued_total != 0 && destination.size() < max_records) {
        auto& slot = state_->slots[state_->read_position];
        assert(slot);
        if (slot->kind != QueueItemKind::Record) {
            break;
        }
        assert(slot->record);
        const auto size = slot->record->payload.size();
        if (size > max_bytes - bytes) {
            if (destination.empty()) {
                return Status(StatusCode::DataLoss, {});
            }
            break;
        }
        destination.push_back(std::move(*slot->record));
        slot.reset();
        state_->read_position = (state_->read_position + 1) % state_->ring_capacity;
        --state_->queued_total;
        --counters.queued_records;
        counters.queued_logical_bytes -= size;
        bytes += size;
    }
    if (state_->queued_total != 0) {
        return std::optional<QueueItemKind>{state_->slots[state_->read_position]->kind};
    }
    return std::optional<QueueItemKind>{};
}

void RecordQueue::stop_reservations() {
    if (state_) {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->counters.accepting = false;
    }
}

void RecordQueue::fence_descriptors() noexcept { fence_controls(false); }

void RecordQueue::fence_pending_controls() noexcept { fence_controls(true); }

void RecordQueue::fence_controls(bool include_boundaries) noexcept {
    if (!state_) {
        return;
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->descriptors_fenced && (!include_boundaries || state_->boundaries_fenced)) {
        return;
    }
    state_->descriptors_fenced = true;
    state_->boundaries_fenced = state_->boundaries_fenced || include_boundaries;

    // Compact in FIFO order without allocating during shutdown. The reply is
    // a leaf lock: completion only stores a result and signals the waiter.
    auto read = state_->read_position;
    auto write = read;
    const auto count = state_->queued_total;
    for (std::size_t i = 0; i < count; ++i) {
        auto& slot = state_->slots[read];
        assert(slot);
        if (slot->kind == QueueItemKind::DescriptorPrepare ||
            (include_boundaries && slot->kind == QueueItemKind::Boundary)) {
            if (slot->kind == QueueItemKind::DescriptorPrepare) {
                const auto& item = std::get<DescriptorControlItem>(*slot->control);
                if (item.reply) {
                    item.reply->complete(Status(StatusCode::InvalidState, {}));
                }
            } else {
                const auto& item = std::get<BoundaryControlItem>(*slot->control);
                if (item.reply) {
                    item.reply->complete(Status(StatusCode::InvalidState, {}));
                }
            }
            slot.reset();
            --state_->counters.queued_controls;
            --state_->queued_total;
        } else {
            if (write != read) {
                assert(!state_->slots[write]);
                state_->slots[write].emplace(std::move(*slot));
                slot.reset();
            }
            write = (write + 1) % state_->ring_capacity;
        }
        read = (read + 1) % state_->ring_capacity;
    }
    state_->write_position = write;
}

RecordQueueSnapshot RecordQueue::snapshot() const {
    if (!state_) {
        return {};
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    auto result = state_->counters;
    for (const auto& slot : state_->slots) {
        if (slot && slot->kind == QueueItemKind::Record && slot->record &&
            (!result.oldest_receive_monotonic ||
             slot->record->received.monotonic_ns < *result.oldest_receive_monotonic)) {
            result.oldest_receive_monotonic = slot->record->received.monotonic_ns;
        }
    }
    return result;
}

}  // namespace rodaq::pipeline
