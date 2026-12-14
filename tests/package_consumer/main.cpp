#include <type_traits>
#include <chrono>
#include <utility>

#include <rodaq/daq/runtime.hpp>
#include <rodaq/logging.hpp>
#include <rodaq/result.hpp>
#include <rodaq/system/system_service.hpp>
#include <rodaq/task/config.hpp>
#include <rodaq/task/runtime.hpp>
#include <rodaq/task/task_service.hpp>

template <typename T, typename = void>
struct HasPublicOpen : std::false_type {};

template <typename T>
struct HasPublicOpen<T, std::void_t<decltype(&T::open)>> : std::true_type {};

template <typename T, typename = void>
struct HasPublicCreate : std::false_type {};

template <typename T>
struct HasPublicCreate<T, std::void_t<decltype(&T::create)>> : std::true_type {};

static_assert(!HasPublicOpen<rodaq::TaskService>::value);
static_assert(!HasPublicCreate<rodaq::DataService>::value);
static_assert(!std::is_copy_constructible_v<rodaq::DataService>);
static_assert(!HasPublicCreate<rodaq::SystemService>::value);
static_assert(HasPublicOpen<rodaq::DaqRuntime>::value);

// Retain a link relocation for the new public service method in an external consumer.
auto active_document_method = &rodaq::TaskService::get_active_config_document;
auto delete_data_method = &rodaq::TaskService::delete_data;

int main() {
    rodaq::DataQuery query;
    const auto task = rodaq::parse_task_id("01234567-89ab-4cde-8fab-0123456789ab").value();
    const rodaq::DataWallRange wall{rodaq::WallTime{}, rodaq::WallTime{}};
    if (!query.set_task_id(task).ok() || !query.set_pipeline_id(3).ok() ||
        !query.set_format("fake").ok() || !query.set_recording_range({1, 2}).ok() ||
        !query.set_receive_wall_time_range(wall).ok() || !query.set_committed_at(wall).ok() ||
        !query.task_id() || !query.pipeline_id() || !query.format() || !query.recording_range() ||
        !query.receive_wall_time_range() || !query.committed_at() ||
        delete_data_method == nullptr) {
        return 1;
    }
    rodaq::DataQuery moved(std::move(query));
    query = std::move(moved);
    query.clear_task_id();
    query.clear_pipeline_id();
    query.clear_format();
    query.clear_recording_range();
    query.clear_receive_wall_time_range();
    query.clear_committed_at();
    if (query.task_id() || query.pipeline_id() || query.format() || query.recording_range() ||
        query.receive_wall_time_range() || query.committed_at()) {
        return 1;
    }

    const auto duration = rodaq::LimitTargets::duration(std::chrono::milliseconds{9223372036854LL});
    const auto bytes = rodaq::LimitTargets::physical_bytes(9007199254740991ULL);
    const auto both = rodaq::LimitTargets::both(std::chrono::milliseconds{100}, 128);
    const auto invalid = rodaq::LimitTargets::duration(std::chrono::milliseconds{9223372036855LL});
    if (!duration.ok() || !bytes.ok() || !both.ok() || invalid.ok() ||
        duration.value().kind() != rodaq::LimitKind::Duration ||
        bytes.value().physical_bytes_value() != 9007199254740991ULL ||
        both.value().duration_value() != std::chrono::milliseconds{100} ||
        active_document_method == nullptr) {
        return 1;
    }
    rodaq::ActiveTaskConfigDocument document{"version", "{}"};
    if (document.config_version != "version" || document.json != "{}") {
        return 1;
    }

    const rodaq::Result<int> value(17);
    const auto text = fmt::format("{}", value.value());
    const auto level = rodaq::logging::level();
    const auto rejected = rodaq::export_task_config({});
    const rodaq::TaskRuntimeSnapshot runtime;
    const rodaq::SystemSnapshot system;
    const auto invalid_open = rodaq::DaqRuntime::open({});
    return value.ok() && text == "17" && level == rodaq::logging::Level::Info && !rejected.ok() &&
                   rejected.status().code() == rodaq::StatusCode::InvalidArgument &&
                   runtime.freshness == rodaq::SnapshotFreshness::NotObserved &&
                   system.freshness == rodaq::SnapshotFreshness::NotObserved &&
                   !invalid_open.ok() &&
                   invalid_open.status().code() == rodaq::StatusCode::InvalidArgument
               ? 0
               : 1;
}
