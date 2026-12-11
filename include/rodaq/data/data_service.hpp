#pragma once

#include <rodaq/export.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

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

struct DataId {
    std::uint64_t value{0};
    friend bool operator==(DataId a, DataId b) noexcept { return a.value == b.value; }
};

// Scoped to its Data's immutable, bytewise-sorted file set.
struct DataFileId {
    std::uint32_t value{0};
    friend bool operator==(DataFileId a, DataFileId b) noexcept { return a.value == b.value; }
};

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

struct DataQuery {
    std::optional<TaskId> task_id;
    std::optional<PipelineId> pipeline_id;
    std::optional<std::string> format;
    std::optional<RecordingRange> recording_range;
    std::optional<DataWallRange> receive_wall_time_range;
    std::optional<DataWallRange> committed_at;
    std::uint32_t limit{100};
    std::string cursor;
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
