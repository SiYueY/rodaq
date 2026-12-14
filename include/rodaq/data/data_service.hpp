#pragma once

#include <rodaq/export.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <rodaq/data/identity.hpp>
#include <rodaq/task/types.hpp>

namespace rodaq {
namespace daq {
class Composition;
}
namespace data {
class DataCatalog;
struct ReadBacking;
struct TreeReadBacking;
}  // namespace data

enum class DurabilityProfile { Normal, PowerLossHardened };

RODAQ_API Result<DataId> parse_data_id(std::string_view text);
RODAQ_API Result<DataFileId> parse_data_file_id(std::string_view text);
RODAQ_API std::string to_string(DataId id);
RODAQ_API std::string to_string(DataFileId id);

struct RecordingRange {
    std::uint64_t begin_ns{0};
    std::uint64_t end_ns{0};
};

struct DataWallRange {
    WallTime begin;
    WallTime end;
};

struct DataSummary {
    DataId data_id;
    TaskId task_id;
    PipelineId pipeline_id{0};
    std::uint64_t segment_id{0};
    WallTime committed_at;
    RecordingRange recording_range;
    DataWallRange receive_wall_time_range;
    std::string format;
    std::uint64_t logical_bytes{0};
    std::uint64_t physical_bytes{0};
    DataImpact data_impact{DataImpact::None};
};

struct OutputSummary {
    std::string unit_name;
    std::uint64_t output_units{0};
    std::uint64_t policy_unused{0};
    std::uint64_t output_failures{0};
};

struct DataFileInfo {
    DataFileId file_id;
    std::string relative_path;
    std::string display_name;
    std::uint64_t size{0};
    std::string media_type;
    std::string etag;
};

struct DataStreamCoverage {
    StreamId stream_id{0};
    std::string channel_name;
    std::string schema_name;
    std::uint64_t accepted{0};
    std::uint64_t consumed{0};
    std::uint64_t known_unconsumed{0};
    std::uint64_t unknown{0};
    std::uint64_t first_sequence{0};
    std::uint64_t last_sequence{0};
};

struct DataInfo {
    DataSummary summary;
    OutputSummary output_summary;
    std::vector<DataFileInfo> files;
    // Accepted-set evidence; does not claim complete source/network coverage.
    std::vector<DataStreamCoverage> coverage;
};

class DataQuery {
public:
    DataQuery() = default;
    DataQuery(const DataQuery&) = default;
    DataQuery& operator=(const DataQuery&) = default;
    RODAQ_API DataQuery(DataQuery&& other) noexcept;
    RODAQ_API DataQuery& operator=(DataQuery&& other) noexcept;

    std::uint32_t limit{100};
    std::string cursor;

    RODAQ_API Result<void> set_task_id(TaskId value);
    RODAQ_API Result<void> set_pipeline_id(PipelineId value);
    RODAQ_API Result<void> set_format(std::string value);
    RODAQ_API Result<void> set_recording_range(RecordingRange value);
    RODAQ_API Result<void> set_receive_wall_time_range(DataWallRange value);
    RODAQ_API Result<void> set_committed_at(DataWallRange value);

    RODAQ_API void clear_task_id() noexcept;
    RODAQ_API void clear_pipeline_id() noexcept;
    RODAQ_API void clear_format() noexcept;
    RODAQ_API void clear_recording_range() noexcept;
    RODAQ_API void clear_receive_wall_time_range() noexcept;
    RODAQ_API void clear_committed_at() noexcept;

    RODAQ_API const TaskId* task_id() const noexcept;
    RODAQ_API const PipelineId* pipeline_id() const noexcept;
    RODAQ_API const std::string* format() const noexcept;
    RODAQ_API const RecordingRange* recording_range() const noexcept;
    RODAQ_API const DataWallRange* receive_wall_time_range() const noexcept;
    RODAQ_API const DataWallRange* committed_at() const noexcept;

private:
    enum class Filter : std::uint8_t {
        Task = 1,
        Pipeline = 2,
        Format = 4,
        Recording = 8,
        ReceiveWall = 16,
        Committed = 32
    };
    std::uint8_t filter_mask_{0};
    TaskId task_id_{};
    PipelineId pipeline_id_{0};
    std::string format_{};
    RecordingRange recording_range_{};
    DataWallRange receive_wall_time_range_{};
    DataWallRange committed_at_{};
};

struct DataPage {
    std::vector<DataSummary> items;
    bool has_more{false};
    std::string next_cursor;
};

struct MutableBytes {
    std::byte* data{nullptr};
    std::size_t size{0};
};

class DataReadHandle {
public:
    DataReadHandle(const DataReadHandle&) = delete;
    DataReadHandle& operator=(const DataReadHandle&) = delete;
    RODAQ_API DataReadHandle(DataReadHandle&&) noexcept;
    RODAQ_API DataReadHandle& operator=(DataReadHandle&&) noexcept;
    RODAQ_API ~DataReadHandle() noexcept;

    RODAQ_API std::uint64_t size() const noexcept;
    // Blocking read execution only. Caller retains the output backing through
    // actual return. One in-flight call per handle; cancel is not completion.
    RODAQ_API Result<std::size_t> read_at(std::uint64_t offset, MutableBytes output);
    RODAQ_API void request_cancel() noexcept;

private:
    friend class data::DataCatalog;
    friend class DataTreeReadHandle;
    explicit DataReadHandle(std::shared_ptr<data::ReadBacking> backing) noexcept;
    std::shared_ptr<data::ReadBacking> backing_;
};

class DataTreeReadHandle {
public:
    DataTreeReadHandle(const DataTreeReadHandle&) = delete;
    DataTreeReadHandle& operator=(const DataTreeReadHandle&) = delete;
    RODAQ_API DataTreeReadHandle(DataTreeReadHandle&&) noexcept;
    RODAQ_API DataTreeReadHandle& operator=(DataTreeReadHandle&&) noexcept;
    RODAQ_API ~DataTreeReadHandle() noexcept;

    RODAQ_API const std::vector<DataFileInfo>& files() const noexcept;
    RODAQ_API Result<DataReadHandle> open_file(DataFileId file_id);
    RODAQ_API void request_cancel() noexcept;

private:
    friend class data::DataCatalog;
    explicit DataTreeReadHandle(std::shared_ptr<data::TreeReadBacking> backing) noexcept;
    std::shared_ptr<data::TreeReadBacking> backing_;
};

class DataService {
public:
    DataService(const DataService&) = delete;
    DataService& operator=(const DataService&) = delete;

    RODAQ_API Result<DataPage> query_data(const DataQuery& query) const;
    RODAQ_API Result<DataInfo> get_data(DataId data_id) const;
    // Filesystem work: execute on read capacity, never a control/event-loop lane.
    RODAQ_API Result<DataReadHandle> acquire_read(DataId data_id, DataFileId file_id);
    RODAQ_API Result<DataTreeReadHandle> acquire_tree_read(DataId data_id);

private:
    friend class daq::Composition;
    static Result<std::unique_ptr<DataService>> create(std::shared_ptr<data::DataCatalog> catalog);
    explicit DataService(std::shared_ptr<data::DataCatalog> catalog) noexcept;
    std::shared_ptr<data::DataCatalog> catalog_;
};

}  // namespace rodaq
