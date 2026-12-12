#include "task_store.hpp"

#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <new>
#include <set>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include <rodaq/logging.hpp>

#include "../persistence/decimal.hpp"
#include "../persistence/file_descriptor.hpp"
#include "../persistence/json.hpp"
#include "../persistence/safe_tree.hpp"
#include "../uuid.hpp"
#include "config.hpp"
#include "identity.hpp"

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif

namespace rodaq::task {
namespace {

using persistence::FileDescriptor;
using persistence::Json;

constexpr std::size_t kMaxMetaBytes = 256 * 1024;
constexpr std::uint32_t kMaxCleanupDepth = 4;
constexpr std::uint32_t kMaxCleanupEntries = 1024;

int rename_noreplace(int dir_fd, const char* from, const char* to) noexcept {
    return static_cast<int>(syscall(SYS_renameat2, dir_fd, from, dir_fd, to, RENAME_NOREPLACE));
}

bool ends_with(std::string_view text, std::string_view suffix) noexcept {
    return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}

Result<void> remove_tree_bounded(
    int parent_fd, const char* name, std::uint32_t depth, std::uint32_t& remaining) {
    if (remaining == 0) {
        return Status(StatusCode::ResourceExhausted, {});
    }
    --remaining;
    struct stat info {};
    if (fstatat(parent_fd, name, &info, AT_SYMLINK_NOFOLLOW) != 0) {
        return errno == ENOENT ? Result<void>{} : Result<void>(Status(StatusCode::Unavailable, {}));
    }
    if (S_ISREG(info.st_mode) || S_ISLNK(info.st_mode)) {
        return unlinkat(parent_fd, name, 0) == 0 || errno == ENOENT
                   ? Result<void>{}
                   : Result<void>(Status(StatusCode::Unavailable, {}));
    }
    if (!S_ISDIR(info.st_mode) || depth == 0) {
        return Status(StatusCode::DataLoss, {});
    }
    FileDescriptor opened(openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (opened.get() < 0) {
        return errno == ENOENT ? Result<void>{} : Result<void>(Status(StatusCode::Unavailable, {}));
    }
    const auto close_dir = [](DIR* d) noexcept { (void)closedir(d); };
    std::unique_ptr<DIR, decltype(close_dir)> entries(fdopendir(opened.get()), close_dir);
    if (!entries) {
        return Status(StatusCode::Unavailable, {});
    }
    (void)opened.release();
    const int child_fd = dirfd(entries.get());
    std::vector<std::string> children;
    errno = 0;
    while (const auto* item = readdir(entries.get())) {
        const std::string_view child(item->d_name);
        if (child == "." || child == "..") {
            continue;
        }
        children.emplace_back(child);
        if (children.size() > remaining) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        errno = 0;
    }
    if (errno != 0) {
        return Status(StatusCode::Unavailable, {});
    }
    for (const auto& child : children) {
        auto removed = remove_tree_bounded(child_fd, child.c_str(), depth - 1, remaining);
        if (!removed.ok()) {
            return removed.status();
        }
    }
    entries.reset();
    if (unlinkat(parent_fd, name, AT_REMOVEDIR) != 0 && errno != ENOENT) {
        return Status(StatusCode::Unavailable, {});
    }
    return {};
}

Result<std::string> encode_metadata(const TaskMetadata& meta) {
    try {
        Json known = Json::object();
        for (const auto& [stream_id, key] : meta.known_streams) {
            known[std::to_string(stream_id)] = key;
        }
        Json doc{
            {"format_version", "1.0"},
            {"task_id", to_string(meta.task_id)},
            {"active_config_version", meta.active_config_version},
            {"next_pipeline_id", std::to_string(meta.next_pipeline_id)},
            {"next_stream_id", std::to_string(meta.next_stream_id)},
            {"known_streams", std::move(known)}};
        auto dumped = doc.dump();
        if (dumped.size() > kMaxMetaBytes) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        return dumped;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<TaskMetadata> decode_metadata(std::string_view encoded, TaskId expected_task_id) {
    auto parsed = persistence::parse_json(encoded, {kMaxMetaBytes, 8});
    if (!parsed.ok()) {
        return Status(StatusCode::DataLoss, {});
    }
    const auto& doc = parsed.value();
    if (!doc.is_object() || doc.size() != 6 || !doc.contains("format_version") ||
        !doc.at("format_version").is_string() || doc.at("format_version") != "1.0" ||
        !doc.contains("task_id") || !doc.at("task_id").is_string() ||
        !doc.contains("active_config_version") || !doc.at("active_config_version").is_string() ||
        !doc.contains("next_pipeline_id") || !doc.at("next_pipeline_id").is_string() ||
        !doc.contains("next_stream_id") || !doc.at("next_stream_id").is_string() ||
        !doc.contains("known_streams") || !doc.at("known_streams").is_object()) {
        return Status(StatusCode::DataLoss, {});
    }
    auto task_id = parse_task_id(doc.at("task_id").get_ref<const std::string&>());
    if (!task_id.ok() || !(task_id.value() == expected_task_id)) {
        return Status(StatusCode::DataLoss, {});
    }
    const auto& active = doc.at("active_config_version").get_ref<const std::string&>();
    if (!uuid::parse(active).ok()) {
        return Status(StatusCode::DataLoss, {});
    }
    auto next_pipe =
        persistence::unsigned_decimal(doc.at("next_pipeline_id").get_ref<const std::string&>());
    auto next_stream =
        persistence::unsigned_decimal(doc.at("next_stream_id").get_ref<const std::string&>());
    if (!next_pipe.ok() || !next_stream.ok() || next_pipe.value() == 0 ||
        next_stream.value() == 0) {
        return Status(StatusCode::DataLoss, {});
    }
    TaskMetadata meta;
    meta.task_id = task_id.value();
    meta.active_config_version = active;
    meta.next_pipeline_id = next_pipe.value();
    meta.next_stream_id = next_stream.value();
    for (const auto& [k, v] : doc.at("known_streams").items()) {
        auto sid = persistence::unsigned_decimal(k);
        if (!sid.ok() || sid.value() == 0 || !v.is_string() ||
            v.get_ref<const std::string&>().empty()) {
            return Status(StatusCode::DataLoss, {});
        }
        meta.known_streams[sid.value()] = v.get<std::string>();
    }
    return meta;
}

Result<TaskConfig> materialize_ids(
    const TaskConfig& input, TaskMetadata& meta, const TaskConfigLimits& limits,
    const TaskConfig* active) {
    auto valid = validate_task_config(input, limits, false);
    if (!valid.ok()) {
        return valid.status();
    }
    TaskConfig out = input;
    std::set<PipelineId> used_pipelines;
    std::set<StreamId> used_streams;
    for (auto& pipe : out.pipelines) {
        const PipelineConfig* previous = nullptr;
        if (pipe.pipeline_id == 0) {
            if (meta.next_pipeline_id == std::numeric_limits<std::uint64_t>::max()) {
                return Status(StatusCode::ResourceExhausted, {});
            }
            pipe.pipeline_id = meta.next_pipeline_id++;
        } else {
            if (!active) {
                return Status(StatusCode::InvalidArgument, "Create must not supply pipeline_id");
            }
            const auto found = std::find_if(
                active->pipelines.begin(), active->pipelines.end(),
                [&](const auto& old) { return old.pipeline_id == pipe.pipeline_id; });
            if (found == active->pipelines.end() || pipe.pipeline_id >= meta.next_pipeline_id) {
                return Status(StatusCode::InvalidArgument, "Pipeline ID is not active");
            }
            previous = &*found;
        }
        if (!used_pipelines.insert(pipe.pipeline_id).second) {
            return Status(StatusCode::InvalidArgument, "Duplicate pipeline_id");
        }
        for (auto& stream : pipe.streams) {
            if (stream.stream_id == 0) {
                if (meta.next_stream_id == std::numeric_limits<std::uint64_t>::max()) {
                    return Status(StatusCode::ResourceExhausted, {});
                }
                stream.stream_id = meta.next_stream_id++;
                meta.known_streams[stream.stream_id] = stream.stream_key;
            } else {
                if (!previous ||
                    std::none_of(
                        previous->streams.begin(), previous->streams.end(), [&](const auto& old) {
                            return old.stream_id == stream.stream_id &&
                                   old.stream_key == stream.stream_key;
                        })) {
                    return Status(
                        StatusCode::InvalidArgument, "Stream ID is not active in this Pipeline");
                }
                const auto it = meta.known_streams.find(stream.stream_id);
                if (it == meta.known_streams.end()) {
                    return Status(StatusCode::InvalidArgument, "Unknown stream_id");
                }
                if (it->second != stream.stream_key) {
                    return Status(
                        StatusCode::InvalidArgument,
                        "Cannot rebind existing stream_id to a different stream_key");
                }
            }
            if (!used_streams.insert(stream.stream_id).second) {
                return Status(StatusCode::InvalidArgument, "Duplicate stream_id");
            }
        }
    }
    auto verified = validate_task_config(out, limits, true);
    if (!verified.ok()) {
        return verified.status();
    }
    return out;
}

Result<std::vector<std::string>> directory_names(int fd, std::size_t maximum) {
    FileDescriptor dup_fd(openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (dup_fd.get() < 0) {
        return Status(StatusCode::Unavailable, {});
    }
    const auto close_dir = [](DIR* d) noexcept { (void)closedir(d); };
    std::unique_ptr<DIR, decltype(close_dir)> entries(fdopendir(dup_fd.get()), close_dir);
    if (!entries) {
        return Status(StatusCode::Unavailable, {});
    }
    (void)dup_fd.release();
    std::vector<std::string> names;
    errno = 0;
    while (const auto* item = readdir(entries.get())) {
        const std::string_view name(item->d_name);
        if (name == "." || name == "..") {
            continue;
        }
        if (names.size() >= maximum) {
            return Status(StatusCode::ResourceExhausted, "Task directory entry limit exceeded");
        }
        names.emplace_back(name);
        errno = 0;
    }
    if (errno != 0) {
        return Status(StatusCode::Unavailable, {});
    }
    std::sort(names.begin(), names.end());
    return names;
}

// Resolve reads through an already verified directory descriptor. The final
// component "." lets read_file retain its O_NOFOLLOW directory check.
std::filesystem::path anchored_path(int fd) {
    return std::filesystem::path("/proc/self/fd") / std::to_string(fd) / ".";
}

Result<TaskConfig> read_revision(
    int configs_fd, const std::string& name, const TaskConfigLimits& limits) {
    auto bytes = persistence::read_file(anchored_path(configs_fd), name, limits.max_config_bytes);
    if (!bytes.ok()) {
        return bytes.status();
    }
    auto document = persistence::parse_json(bytes.value(), {limits.max_config_bytes, 64});
    if (!document.ok() || !document.value().is_object() ||
        !document.value().contains("format_version") ||
        !document.value()["format_version"].is_string()) {
        return Status(StatusCode::DataLoss, "Invalid Task configuration revision");
    }
    if (document.value()["format_version"] != "2.0") {
        return Status(
            StatusCode::Unavailable,
            "Incompatible Task configuration; select a new root or back up and re-initialize");
    }
    auto config = parse_task_config(bytes.value(), limits);
    if (!config.ok() || !validate_task_config(config.value(), limits, true).ok()) {
        return Status(StatusCode::DataLoss, "Invalid ID-complete Task configuration");
    }
    return config;
}

Result<LoadedTask> read_task(
    int parent_fd, const std::string& name, TaskId id, const TaskStorePolicy& policy,
    std::size_t* revision_count = nullptr) {
    auto task_dir = persistence::open_beneath_dir(parent_fd, name, 1);
    if (!task_dir.ok()) {
        return task_dir.status();
    }
    auto bytes =
        persistence::read_file(anchored_path(task_dir.value().get()), "meta.json", kMaxMetaBytes);
    if (!bytes.ok()) {
        return bytes.status();
    }
    auto meta = decode_metadata(bytes.value(), id);
    if (!meta.ok()) {
        return meta.status();
    }
    auto configs = persistence::open_beneath_dir(task_dir.value().get(), "configs", 1);
    if (!configs.ok()) {
        return configs.status();
    }
    auto names = directory_names(configs.value().get(), policy.max_config_versions * 2 + 16);
    if (!names.ok()) {
        return names.status();
    }
    TaskConfig active;
    bool found_active = false;
    std::size_t revisions = 0;
    for (const auto& revision : names.value()) {
        if (!ends_with(revision, ".json") ||
            !uuid::parse(std::string_view(revision).substr(0, revision.size() - 5)).ok()) {
            continue;
        }
        if (++revisions > policy.max_config_versions) {
            return Status(
                StatusCode::ResourceExhausted, "Stored configuration revision limit exceeded");
        }
        auto config = read_revision(configs.value().get(), revision, policy.config);
        if (!config.ok()) {
            return config.status();
        }
        if (revision == meta.value().active_config_version + ".json") {
            active = std::move(config.value());
            found_active = true;
        }
    }
    if (!found_active) {
        return Status(StatusCode::DataLoss, "Active configuration revision is missing");
    }
    for (const auto& [id, key] : meta.value().known_streams) {
        if (id >= meta.value().next_stream_id || key.empty()) {
            return Status(StatusCode::DataLoss, "Invalid stored stream identity counter");
        }
    }
    for (const auto& pipe : active.pipelines) {
        if (pipe.pipeline_id >= meta.value().next_pipeline_id) {
            return Status(StatusCode::DataLoss, "Invalid stored pipeline identity counter");
        }
        for (const auto& stream : pipe.streams) {
            const auto known = meta.value().known_streams.find(stream.stream_id);
            if (known == meta.value().known_streams.end() || known->second != stream.stream_key) {
                return Status(StatusCode::DataLoss, "Invalid stored stream identity");
            }
        }
    }
    if (revision_count) {
        *revision_count = revisions;
    }
    return LoadedTask{std::move(meta.value()), std::move(active)};
}

Result<std::vector<LoadedTask>> read_tasks(
    int parent, const std::vector<std::string>& names, const TaskStorePolicy& policy,
    std::size_t max_tasks) {
    std::vector<LoadedTask> loaded;
    for (const auto& name : names) {
        auto id = parse_task_id(name);
        if (!id.ok()) {
            continue;
        }
        if (loaded.size() >= max_tasks) {
            return Status(StatusCode::ResourceExhausted, "Stored tasks exceed max_tasks");
        }
        auto task = read_task(parent, name, id.value(), policy);
        if (!task.ok()) {
            return task.status();
        }
        loaded.push_back(std::move(task.value()));
    }
    return loaded;
}

}  // namespace

TaskConfigStore::TaskConfigStore(
    std::filesystem::path root, TaskStorePolicy policy, persistence::FileFaultHook faults) noexcept
: root_(std::move(root)), policy_(policy), faults_(std::move(faults)) {}

Result<TaskConfigStore> TaskConfigStore::open(
    const std::filesystem::path& tasks_root, TaskStorePolicy policy,
    persistence::FileFaultHook faults) {
    if (tasks_root.empty() || policy.max_config_versions == 0 ||
        policy.max_config_versions > 4096) {
        return Status(StatusCode::InvalidArgument, {});
    }
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(tasks_root, ec);
    if (ec && status.type() != std::filesystem::file_type::not_found) {
        return Status(StatusCode::Unavailable, {});
    }
    if (status.type() == std::filesystem::file_type::not_found) {
        std::filesystem::create_directories(tasks_root, ec);
        if (ec) {
            return Status(StatusCode::Unavailable, {});
        }
        auto synced = persistence::sync_directory(tasks_root.parent_path(), faults);
        if (!synced.ok()) {
            return synced.status();
        }
    } else if (status.type() != std::filesystem::file_type::directory) {
        return Status(StatusCode::DataLoss, {});
    }
    return TaskConfigStore(tasks_root, policy, std::move(faults));
}

Result<void> TaskConfigStore::preflight_existing(
    const std::filesystem::path& tasks_root, const TaskStorePolicy& policy, std::size_t max_tasks) {
    if (max_tasks == 0 || max_tasks > 64 || policy.max_config_versions == 0 ||
        policy.max_config_versions > 4096) {
        return Status(StatusCode::InvalidArgument, {});
    }
    try {
        FileDescriptor parent(
            ::open(tasks_root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (parent.get() < 0) {
            return Status(StatusCode::Unavailable, "Task root is not available");
        }
        auto names = directory_names(parent.get(), max_tasks * 2 + 16);
        if (!names.ok()) {
            return names.status();
        }
        auto loaded = read_tasks(parent.get(), names.value(), policy, max_tasks);
        return loaded.ok() ? Result<void>{} : Result<void>(loaded.status());
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<std::vector<LoadedTask>> TaskConfigStore::load_all(std::size_t max_tasks) {
    try {
        FileDescriptor parent(
            ::open(root_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (parent.get() < 0) {
            return Status(StatusCode::Unavailable, {});
        }
        auto names = directory_names(parent.get(), max_tasks * 2 + 16);
        if (!names.ok()) {
            return names.status();
        }
        auto loaded = read_tasks(parent.get(), names.value(), policy_, max_tasks);
        if (!loaded.ok()) {
            return loaded.status();
        }
        for (const auto& item : loaded.value()) {
            const auto directory = root_ / to_string(item.metadata.task_id);
            auto synced = persistence::sync_file(
                directory / "configs", item.metadata.active_config_version + ".json", faults_);
            if (!synced.ok()) {
                return synced.status();
            }
            synced = persistence::sync_directory(directory / "configs", faults_);
            if (!synced.ok()) {
                return synced.status();
            }
            synced = persistence::sync_file(directory, "meta.json", faults_);
            if (!synced.ok()) {
                return synced.status();
            }
            synced = persistence::sync_directory(directory, faults_);
            if (!synced.ok()) {
                return synced.status();
            }
        }
        bool modified = false;
        for (const auto& name : names.value()) {
            if (!ends_with(name, ".tmp")) {
                continue;
            }
            std::uint32_t remaining = kMaxCleanupEntries;
            auto removed =
                remove_tree_bounded(parent.get(), name.c_str(), kMaxCleanupDepth, remaining);
            if (!removed.ok()) {
                return removed.status();
            }
            modified = true;
        }
        if (modified && ::fsync(parent.get()) != 0) {
            return Status(StatusCode::Unavailable, {});
        }
        return loaded;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<LoadedTask> TaskConfigStore::prepare_create(TaskId task_id, const TaskConfig& input) const {
    if (!uuid::nonzero(task_id.value)) {
        return Status(StatusCode::InvalidArgument, {});
    }
    try {
        TaskMetadata meta;
        meta.task_id = task_id;
        auto materialized = materialize_ids(input, meta, policy_.config, nullptr);
        if (!materialized.ok()) {
            return materialized.status();
        }
        auto version = new_config_version();
        if (!version.ok()) {
            return version.status();
        }
        meta.active_config_version = std::move(version.value());
        return LoadedTask{std::move(meta), std::move(materialized.value())};
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<void> TaskConfigStore::publish_create(const TaskMetadata& meta, const TaskConfig& config) {
    if (create_blocked_) {
        return Status(StatusCode::Unavailable, "Uncertain Task publication; restart required");
    }
    try {
        auto encoded_cfg = encode_id_complete_config(config, policy_.config);
        if (!encoded_cfg.ok()) {
            return encoded_cfg.status();
        }
        auto encoded_meta = encode_metadata(meta);
        if (!encoded_meta.ok()) {
            return encoded_meta.status();
        }

        const std::string final_name = to_string(meta.task_id);
        const std::string tmp_name = final_name + ".tmp";
        const auto tmp_dir = root_ / tmp_name;
        const auto configs_dir = tmp_dir / "configs";

        std::error_code ec;
        if (!std::filesystem::create_directory(tmp_dir, ec) || ec) {
            return Status(StatusCode::Conflict, {});
        }
        auto cleanup_tmp = [&]() noexcept {
            try {
                FileDescriptor parent(
                    ::open(root_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
                if (parent.get() >= 0) {
                    std::uint32_t remaining = kMaxCleanupEntries;
                    (void)remove_tree_bounded(
                        parent.get(), tmp_name.c_str(), kMaxCleanupDepth, remaining);
                }
            } catch (...) {
            }
        };
        if (!std::filesystem::create_directory(configs_dir, ec) || ec) {
            cleanup_tmp();
            return Status(StatusCode::Unavailable, {});
        }
        auto published_cfg = persistence::publish_file(
            configs_dir, meta.active_config_version + ".json", encoded_cfg.value(),
            persistence::FilePublishMode::Create, policy_.config.max_config_bytes, faults_);
        if (!published_cfg.status.ok()) {
            cleanup_tmp();
            return published_cfg.status;
        }
        auto published_meta = persistence::publish_file(
            tmp_dir, "meta.json", encoded_meta.value(), persistence::FilePublishMode::Create,
            kMaxMetaBytes, faults_);
        if (!published_meta.status.ok()) {
            cleanup_tmp();
            return published_meta.status;
        }

        FileDescriptor parent(
            ::open(root_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (parent.get() < 0) {
            cleanup_tmp();
            return Status(StatusCode::Unavailable, {});
        }
        if (rename_noreplace(parent.get(), tmp_name.c_str(), final_name.c_str()) != 0) {
            const int err = errno;
            cleanup_tmp();
            return Status(err == EEXIST ? StatusCode::Conflict : StatusCode::Unavailable, {});
        }
        auto synced = persistence::sync_directory(root_, faults_);
        if (!synced.ok()) {
            // The final name already exists. Undo publication before allowing a retry.
            // If rollback cannot be proven durable, stop further Creates until restart.
            create_blocked_ = true;
            if (rename_noreplace(parent.get(), final_name.c_str(), tmp_name.c_str()) == 0 &&
                persistence::sync_directory(root_, faults_).ok()) {
                cleanup_tmp();
                create_blocked_ = false;
            }
            return Status(
                StatusCode::Unavailable, create_blocked_
                                             ? "Uncertain Task publication; restart required"
                                             : "Task publication rolled back after sync failure");
        }
        return {};
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<LoadedTask> TaskConfigStore::create_task(TaskId task_id, const TaskConfig& input) {
    auto prepared = prepare_create(task_id, input);
    if (!prepared.ok()) {
        return prepared.status();
    }
    auto published = publish_create(prepared.value().metadata, prepared.value().active_config);
    if (!published.ok()) {
        return published.status();
    }
    return std::move(prepared).value();
}

Result<LoadedTask> TaskConfigStore::prepare_update(
    const TaskMetadata& current, const TaskConfig& input) const {
    try {
        FileDescriptor parent(
            ::open(root_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (parent.get() < 0) {
            return Status(StatusCode::Unavailable, {});
        }
        std::size_t revision_count = 0;
        auto stored = read_task(
            parent.get(), to_string(current.task_id), current.task_id, policy_, &revision_count);
        if (!stored.ok()) {
            return stored.status();
        }
        const auto& actual = stored.value().metadata;
        if (actual.active_config_version != current.active_config_version ||
            actual.next_pipeline_id != current.next_pipeline_id ||
            actual.next_stream_id != current.next_stream_id ||
            actual.known_streams != current.known_streams) {
            return Status(StatusCode::Unavailable, "Task configuration authority changed");
        }
        if (revision_count >= policy_.max_config_versions) {
            return Status(StatusCode::ResourceExhausted, "Configuration revision limit reached");
        }
        TaskMetadata next = current;
        auto materialized =
            materialize_ids(input, next, policy_.config, &stored.value().active_config);
        if (!materialized.ok()) {
            return materialized.status();
        }
        auto version = new_config_version();
        if (!version.ok()) {
            return version.status();
        }
        next.active_config_version = std::move(version.value());
        return LoadedTask{std::move(next), std::move(materialized.value())};
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<void> TaskConfigStore::publish_update(
    const LoadedTask& prepared, ConfigPublication& disposition) {
    disposition = ConfigPublication::NotPublished;
    try {
        const auto& next = prepared.metadata;
        auto encoded_cfg = encode_id_complete_config(prepared.active_config, policy_.config);
        if (!encoded_cfg.ok()) {
            return encoded_cfg.status();
        }
        auto encoded_meta = encode_metadata(next);
        if (!encoded_meta.ok()) {
            return encoded_meta.status();
        }
        const auto task_dir = root_ / to_string(next.task_id);
        const auto configs_dir = task_dir / "configs";
        auto published_cfg = persistence::publish_file(
            configs_dir, next.active_config_version + ".json", encoded_cfg.value(),
            persistence::FilePublishMode::Create, policy_.config.max_config_bytes, faults_);
        if (!published_cfg.status.ok() ||
            published_cfg.disposition != persistence::FileDisposition::Durable) {
            return published_cfg.status.ok()
                       ? Status(StatusCode::Unavailable, "Revision not durable")
                       : published_cfg.status;
        }
        // A thrown failure during Replace is also uncertain until the actual
        // publication disposition is known. Never leave a stale active owner.
        disposition = ConfigPublication::ActiveUnknown;
        auto published_meta = persistence::publish_file(
            task_dir, "meta.json", encoded_meta.value(), persistence::FilePublishMode::Replace,
            kMaxMetaBytes, faults_);
        if (published_meta.disposition == persistence::FileDisposition::NotPublished) {
            disposition = ConfigPublication::NotPublished;
        } else if (
            published_meta.disposition == persistence::FileDisposition::Durable &&
            published_meta.status.ok()) {
            disposition = ConfigPublication::Durable;
            return {};
        }
        return published_meta.status.ok()
                   ? Status(StatusCode::Unavailable, "Active configuration not durable")
                   : published_meta.status;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<LoadedTask> TaskConfigStore::update_config(
    const TaskMetadata& current, const TaskConfig& input, ConfigPublication& disposition) {
    disposition = ConfigPublication::NotPublished;
    auto prepared = prepare_update(current, input);
    if (!prepared.ok()) {
        return prepared.status();
    }
    auto published = publish_update(prepared.value(), disposition);
    if (!published.ok()) {
        return published.status();
    }
    return std::move(prepared.value());
}

Result<LoadedTask> TaskConfigStore::update_config(
    const TaskMetadata& current, const TaskConfig& input) {
    ConfigPublication disposition;
    return update_config(current, input, disposition);
}

Result<void> TaskConfigStore::remove_task(TaskId task_id) {
    try {
        FileDescriptor parent(
            ::open(root_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (parent.get() < 0) {
            return Status(StatusCode::Unavailable, {});
        }
        const std::string final_name = to_string(task_id);
        const std::string tmp_name = final_name + ".tmp";
        if (rename_noreplace(parent.get(), final_name.c_str(), tmp_name.c_str()) != 0) {
            if (errno == ENOENT) {
                return {};
            }
            return Status(StatusCode::Unavailable, {});
        }
        std::uint32_t remaining = kMaxCleanupEntries;
        auto removed =
            remove_tree_bounded(parent.get(), tmp_name.c_str(), kMaxCleanupDepth, remaining);
        if (!removed.ok()) {
            return removed.status();
        }
        if (::fsync(parent.get()) != 0) {
            return Status(StatusCode::Unavailable, {});
        }
        return {};
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

}  // namespace rodaq::task
