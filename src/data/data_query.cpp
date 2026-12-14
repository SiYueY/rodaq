#include "data_catalog.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "../persistence/decimal.hpp"
#include "../persistence/json.hpp"
#include "../uuid.hpp"
#include <rodaq/plugin/abi.hpp>
#include "catalog_state.hpp"

namespace rodaq {

DataQuery::DataQuery(DataQuery&& other) noexcept { *this = std::move(other); }

DataQuery& DataQuery::operator=(DataQuery&& other) noexcept {
    if (this != &other) {
        using std::swap;
        swap(limit, other.limit);
        cursor.swap(other.cursor);
        swap(filter_mask_, other.filter_mask_);
        swap(task_id_, other.task_id_);
        swap(pipeline_id_, other.pipeline_id_);
        format_.swap(other.format_);
        swap(recording_range_, other.recording_range_);
        swap(receive_wall_time_range_, other.receive_wall_time_range_);
        swap(committed_at_, other.committed_at_);
        other.filter_mask_ = 0;
        other.limit = 100;
        other.cursor.clear();
    }
    return *this;
}

Result<void> DataQuery::set_task_id(TaskId value) {
    if (!uuid::nonzero(value.value)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    task_id_ = value;
    filter_mask_ |= static_cast<std::uint8_t>(Filter::Task);
    return {};
}

void DataQuery::clear_task_id() noexcept {
    filter_mask_ &= static_cast<std::uint8_t>(~static_cast<std::uint8_t>(Filter::Task));
}

const TaskId* DataQuery::task_id() const noexcept {
    return (filter_mask_ & static_cast<std::uint8_t>(Filter::Task)) != 0 ? &task_id_ : nullptr;
}

Result<void> DataQuery::set_pipeline_id(PipelineId value) {
    if (value == 0) {
        return Status(StatusCode::InvalidArgument, {});
    }
    pipeline_id_ = value;
    filter_mask_ |= static_cast<std::uint8_t>(Filter::Pipeline);
    return {};
}

void DataQuery::clear_pipeline_id() noexcept {
    filter_mask_ &= static_cast<std::uint8_t>(~static_cast<std::uint8_t>(Filter::Pipeline));
}

const PipelineId* DataQuery::pipeline_id() const noexcept {
    return (filter_mask_ & static_cast<std::uint8_t>(Filter::Pipeline)) != 0 ? &pipeline_id_
                                                                             : nullptr;
}

Result<void> DataQuery::set_format(std::string value) {
    if (value.empty() || value.size() > 128 || value.find('\0') != std::string::npos ||
        plugin::abi::utf8_prefix(value, value.size()) != value.size()) {
        return Status(StatusCode::InvalidArgument, {});
    }
    format_ = std::move(value);
    filter_mask_ |= static_cast<std::uint8_t>(Filter::Format);
    return {};
}

void DataQuery::clear_format() noexcept {
    filter_mask_ &= static_cast<std::uint8_t>(~static_cast<std::uint8_t>(Filter::Format));
}

const std::string* DataQuery::format() const noexcept {
    return (filter_mask_ & static_cast<std::uint8_t>(Filter::Format)) != 0 ? &format_ : nullptr;
}

Result<void> DataQuery::set_recording_range(RecordingRange value) {
    if (value.begin_ns > value.end_ns) {
        return Status(StatusCode::InvalidArgument, {});
    }
    recording_range_ = value;
    filter_mask_ |= static_cast<std::uint8_t>(Filter::Recording);
    return {};
}

void DataQuery::clear_recording_range() noexcept {
    filter_mask_ &= static_cast<std::uint8_t>(~static_cast<std::uint8_t>(Filter::Recording));
}

const RecordingRange* DataQuery::recording_range() const noexcept {
    return (filter_mask_ & static_cast<std::uint8_t>(Filter::Recording)) != 0 ? &recording_range_
                                                                              : nullptr;
}

Result<void> DataQuery::set_receive_wall_time_range(DataWallRange value) {
    if (value.begin > value.end) {
        return Status(StatusCode::InvalidArgument, {});
    }
    receive_wall_time_range_ = value;
    filter_mask_ |= static_cast<std::uint8_t>(Filter::ReceiveWall);
    return {};
}

void DataQuery::clear_receive_wall_time_range() noexcept {
    filter_mask_ &= static_cast<std::uint8_t>(~static_cast<std::uint8_t>(Filter::ReceiveWall));
}

const DataWallRange* DataQuery::receive_wall_time_range() const noexcept {
    return (filter_mask_ & static_cast<std::uint8_t>(Filter::ReceiveWall)) != 0
               ? &receive_wall_time_range_
               : nullptr;
}

Result<void> DataQuery::set_committed_at(DataWallRange value) {
    if (value.begin > value.end) {
        return Status(StatusCode::InvalidArgument, {});
    }
    committed_at_ = value;
    filter_mask_ |= static_cast<std::uint8_t>(Filter::Committed);
    return {};
}

void DataQuery::clear_committed_at() noexcept {
    filter_mask_ &= static_cast<std::uint8_t>(~static_cast<std::uint8_t>(Filter::Committed));
}

const DataWallRange* DataQuery::committed_at() const noexcept {
    return (filter_mask_ & static_cast<std::uint8_t>(Filter::Committed)) != 0 ? &committed_at_
                                                                              : nullptr;
}

}  // namespace rodaq

namespace rodaq::data {
namespace {

struct PageKey {
    WallTime committed_at;
    std::uint64_t id{0};
};

bool earlier(const DataSummary& a, const DataSummary& b) noexcept {
    return a.committed_at > b.committed_at ||
           (a.committed_at == b.committed_at && a.data_id.value < b.data_id.value);
}

Result<std::string> filter_digest(const DataQuery& query) {
    if (query.limit == 0 || query.limit > 256 || query.cursor.size() > 256 ||
        (query.task_id() && !uuid::nonzero(query.task_id()->value)) ||
        (query.pipeline_id() && *query.pipeline_id() == 0) ||
        (query.format() && (query.format()->empty() || query.format()->size() > 128)) ||
        (query.recording_range() && (!query.task_id() || query.recording_range()->begin_ns >
                                                             query.recording_range()->end_ns)) ||
        (query.receive_wall_time_range() &&
         query.receive_wall_time_range()->begin > query.receive_wall_time_range()->end) ||
        (query.committed_at() && query.committed_at()->begin > query.committed_at()->end)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    using persistence::Json;
    const auto wall_range = [](const auto& range) -> Json {
        return range ? Json{{"begin", std::to_string(range->begin.time_since_epoch().count())},
                            {"end", std::to_string(range->end.time_since_epoch().count())}}
                     : Json(nullptr);
    };
    return persistence::semantic_digest(
        {{"task_id", query.task_id() ? Json(to_string(*query.task_id())) : Json(nullptr)},
         {"pipeline_id",
          query.pipeline_id() ? Json(std::to_string(*query.pipeline_id())) : Json(nullptr)},
         {"format", query.format() ? Json(*query.format()) : Json(nullptr)},
         {"recording_range", query.recording_range()
                                 ? Json{{"begin", std::to_string(query.recording_range()->begin_ns)},
                                        {"end", std::to_string(query.recording_range()->end_ns)}}
                                 : Json(nullptr)},
         {"receive_wall_time_range", wall_range(query.receive_wall_time_range())},
         {"committed_at", wall_range(query.committed_at())}},
        "rodaq.data-query.v1");
}

Result<std::optional<PageKey>> parse_cursor(std::string_view cursor, std::string_view digest) {
    if (cursor.empty()) {
        return std::optional<PageKey>{};
    }
    const std::string prefix = "aq1:" + std::string(digest.substr(7)) + ":";
    if (cursor.substr(0, prefix.size()) != prefix) {
        return Status(StatusCode::InvalidArgument, {});
    }
    cursor.remove_prefix(prefix.size());
    const auto delimiter = cursor.find(':');
    if (delimiter == std::string_view::npos) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto wall = persistence::signed_decimal(cursor.substr(0, delimiter));
    auto id = persistence::unsigned_decimal(cursor.substr(delimiter + 1));
    if (!wall.ok() || !id.ok() || id.value() == 0) {
        return Status(StatusCode::InvalidArgument, {});
    }
    return std::optional<PageKey>{
        PageKey{WallTime{std::chrono::nanoseconds{wall.value()}}, id.value()}};
}

bool matches(const DataSummary& value, const DataQuery& query, const std::optional<PageKey>& key) {
    return (!query.task_id() || value.task_id == *query.task_id()) &&
           (!query.pipeline_id() || value.pipeline_id == *query.pipeline_id()) &&
           (!query.format() || value.format == *query.format()) &&
           (!query.recording_range() ||
            (value.recording_range.end_ns >= query.recording_range()->begin_ns &&
             value.recording_range.begin_ns <= query.recording_range()->end_ns)) &&
           (!query.receive_wall_time_range() ||
            (value.receive_wall_time_range.end >= query.receive_wall_time_range()->begin &&
             value.receive_wall_time_range.begin <= query.receive_wall_time_range()->end)) &&
           (!query.committed_at() || (value.committed_at >= query.committed_at()->begin &&
                                      value.committed_at <= query.committed_at()->end)) &&
           (!key || value.committed_at < key->committed_at ||
            (value.committed_at == key->committed_at && value.data_id.value > key->id));
}

}  // namespace

Result<DataPage> DataCatalog::query(const DataQuery& query) const {
    auto state = state_;
    try {
        auto digest = filter_digest(query);
        if (!digest.ok()) {
            return digest.status();
        }
        auto key = parse_cursor(query.cursor, digest.value());
        if (!key.ok()) {
            return key.status();
        }
        std::vector<std::shared_ptr<CatalogEntry>> selected;
        selected.reserve(state->slots.size());
        {
            std::lock_guard<std::mutex> lock(state->index);
            if (state->options.volume->protection() != StatusCode::Ok) {
                return Status(state->options.volume->protection(), {});
            }
            for (const auto& slot : state->slots) {
                if (slot.visible && slot.entry &&
                    matches(slot.entry->info.summary, query, key.value())) {
                    selected.push_back(slot.entry);
                }
            }
        }
        std::sort(selected.begin(), selected.end(), [](const auto& a, const auto& b) {
            return earlier(a->info.summary, b->info.summary);
        });
        DataPage result;
        const auto count = std::min<std::size_t>(selected.size(), query.limit);
        result.items.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            result.items.push_back(selected[i]->info.summary);
        }
        result.has_more = selected.size() > count;
        if (result.has_more) {
            const auto& last = result.items.back();
            result.next_cursor = "aq1:" + digest.value().substr(7) + ":" +
                                 std::to_string(last.committed_at.time_since_epoch().count()) +
                                 ":" + std::to_string(last.data_id.value);
        }
        return result;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<DataInfo> DataCatalog::get(DataId id) const {
    if (id.value == 0) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto state = state_;
    try {
        std::lock_guard<std::mutex> lock(state->index);
        if (state->options.volume->protection() != StatusCode::Ok) {
            return Status(state->options.volume->protection(), {});
        }
        const auto at = state->find(id.value);
        if (at == state->slots.size()) {
            return Status(StatusCode::NotFound, {});
        }
        const auto& slot = state->slots[at];
        if (!slot.visible || !slot.entry) {
            return Status(slot.failure == StatusCode::Ok ? StatusCode::NotFound : slot.failure, {});
        }
        return slot.entry->info;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

}  // namespace rodaq::data
