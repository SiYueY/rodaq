#include "task/task_store.hpp"
#include "task/identity.hpp"
#include "persistence/json.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

namespace task = rodaq::task;
namespace persistence = rodaq::persistence;
namespace fs = std::filesystem;
using rodaq::StatusCode;

class TaskConfigStoreTest : public testing::Test {
protected:
    void SetUp() override {
        std::array<char, 40> pattern{};
        const std::string prefix = "/tmp/rodaq-task-store-XXXXXX";
        std::copy(prefix.begin(), prefix.end(), pattern.begin());
        const auto* created = mkdtemp(pattern.data());
        ASSERT_NE(created, nullptr);
        root_ = created;
        task_id_ = rodaq::parse_task_id("01234567-89ab-4cde-8fab-0123456789ab").value();
        std::ifstream input(RODAQ_TASK_CONFIG_FIXTURE);
        auto parsed = rodaq::parse_task_config(persistence::Json::parse(input).dump());
        ASSERT_TRUE(parsed.ok());
        config_ = std::move(parsed).value();
    }

    void TearDown() override {
        std::error_code ignored;
        fs::remove_all(root_, ignored);
    }

    fs::path root_;
    rodaq::TaskId task_id_;
    rodaq::TaskConfig config_;
};

TEST_F(TaskConfigStoreTest, CreateUpdateLoadAndRemoveTasksWithAtomicTmpCleanup) {
    // Seed a stale *.tmp directory to prove load_all cleans it.
    fs::create_directories(root_ / "stale.tmp");
    std::ofstream(root_ / "stale.tmp/partial.json") << "{}";

    auto opened = task::TaskConfigStore::open(root_);
    ASSERT_TRUE(opened.ok()) << opened.status().message();
    auto store = std::move(opened.value());

    auto initial = store.load_all();
    ASSERT_TRUE(initial.ok());
    EXPECT_TRUE(initial.value().empty());
    EXPECT_FALSE(fs::exists(root_ / "stale.tmp"));

    // Create assigns IDs if omitted and publishes atomically.
    auto input = config_;
    input.pipelines[0].pipeline_id = 0;
    input.pipelines[0].streams[0].stream_id = 0;
    auto created = store.create_task(task_id_, input);
    ASSERT_TRUE(created.ok()) << created.status().message();
    EXPECT_EQ(created.value().active_config.pipelines[0].pipeline_id, 1ULL);
    EXPECT_EQ(created.value().active_config.pipelines[0].streams[0].stream_id, 1ULL);
    EXPECT_FALSE(created.value().metadata.active_config_version.empty());

    // Duplicate create for the same task_id fails-closed (RENAME_NOREPLACE / Conflict).
    EXPECT_EQ(store.create_task(task_id_, input).status().code(), StatusCode::Conflict);

    // Rebinding an existing stream_id to a different stream_key fails-closed.
    auto bad_rebind = created.value().active_config;
    bad_rebind.pipelines[0].streams[0].stream_key = "different-key";
    EXPECT_EQ(
        store.update_config(created.value().metadata, bad_rebind).status().code(),
        StatusCode::InvalidArgument);

    // Valid config update creates a new immutable config_version.
    auto updated_cfg = created.value().active_config;
    updated_cfg.name = "updated";
    auto updated = store.update_config(created.value().metadata, updated_cfg);
    ASSERT_TRUE(updated.ok()) << updated.status().message();
    EXPECT_NE(
        updated.value().metadata.active_config_version,
        created.value().metadata.active_config_version);
    EXPECT_EQ(updated.value().active_config.name, "updated");

    // Reload from disk recovers the latest active config.
    auto reloaded = store.load_all();
    ASSERT_TRUE(reloaded.ok());
    ASSERT_EQ(reloaded.value().size(), 1U);
    EXPECT_EQ(reloaded.value()[0].active_config.name, "updated");
    EXPECT_EQ(
        reloaded.value()[0].metadata.active_config_version,
        updated.value().metadata.active_config_version);

    // Remove task deletes directory cleanly.
    ASSERT_TRUE(store.remove_task(task_id_).ok());
    auto after_remove = store.load_all();
    ASSERT_TRUE(after_remove.ok());
    EXPECT_TRUE(after_remove.value().empty());
}

TEST_F(TaskConfigStoreTest, StableIdsCannotResurrectOrMoveBetweenPipelines) {
    auto store = task::TaskConfigStore::open(root_).value();
    auto input = config_;
    input.pipelines[0].pipeline_id = 0;
    input.pipelines[0].streams[0].stream_id = 0;
    input.pipelines.push_back(input.pipelines.front());
    auto created = store.create_task(task_id_, input);
    ASSERT_TRUE(created.ok()) << created.status().message();
    const auto original = created.value().active_config;
    ASSERT_EQ(original.pipelines.size(), 2U);
    EXPECT_EQ(original.pipelines[0].pipeline_id, 1U);
    EXPECT_EQ(original.pipelines[1].pipeline_id, 2U);
    EXPECT_EQ(original.pipelines[1].streams[0].stream_id, 2U);

    auto moved = original;
    std::swap(moved.pipelines[0].streams[0].stream_id, moved.pipelines[1].streams[0].stream_id);
    EXPECT_EQ(
        store.update_config(created.value().metadata, moved).status().code(),
        StatusCode::InvalidArgument);
    auto reduced = original;
    reduced.pipelines.erase(reduced.pipelines.begin());
    auto updated = store.update_config(created.value().metadata, reduced);
    ASSERT_TRUE(updated.ok()) << updated.status().message();
    EXPECT_EQ(
        store.update_config(updated.value().metadata, original).status().code(),
        StatusCode::InvalidArgument);
    auto reallocated = reduced;
    reallocated.pipelines.push_back(original.pipelines[0]);
    reallocated.pipelines.back().pipeline_id = 0;
    // An old stream ID may not be attached to a newly allocated Pipeline.
    EXPECT_EQ(
        store.update_config(updated.value().metadata, reallocated).status().code(),
        StatusCode::InvalidArgument);
    reallocated.pipelines.back().streams[0].stream_id = 0;
    auto next = store.update_config(updated.value().metadata, reallocated);
    ASSERT_TRUE(next.ok()) << next.status().message();
    EXPECT_EQ(next.value().active_config.pipelines[0].pipeline_id, 2U);
    EXPECT_EQ(next.value().active_config.pipelines[1].pipeline_id, 3U);
    EXPECT_EQ(next.value().active_config.pipelines[1].streams[0].stream_id, 3U);
}

TEST_F(TaskConfigStoreTest, RevisionLimitDoesNotModifyActiveAuthorityOrDeleteHistory) {
    task::TaskStorePolicy policy;
    policy.max_config_versions = 2;
    auto store = task::TaskConfigStore::open(root_, policy).value();
    auto input = config_;
    input.pipelines[0].pipeline_id = 0;
    input.pipelines[0].streams[0].stream_id = 0;
    auto created = store.create_task(task_id_, input);
    ASSERT_TRUE(created.ok());
    auto changed = created.value().active_config;
    changed.name = "second";
    auto updated = store.update_config(created.value().metadata, changed);
    ASSERT_TRUE(updated.ok());
    auto snapshot = [&] {
        std::map<std::string, std::string> result;
        for (const auto& item : fs::recursive_directory_iterator(root_)) {
            if (item.is_regular_file()) {
                std::ifstream file(item.path(), std::ios::binary);
                result.emplace(
                    item.path().string(), std::string(std::istreambuf_iterator<char>(file), {}));
            }
        }
        return result;
    };
    const auto before = snapshot();
    ASSERT_EQ(before.size(), 3U);  // two immutable revisions and meta.json
    changed.name = "third";
    EXPECT_EQ(
        store.update_config(updated.value().metadata, changed).status().code(),
        StatusCode::ResourceExhausted);
    EXPECT_EQ(snapshot(), before);
    auto loaded = store.load_all();
    ASSERT_TRUE(loaded.ok());
    ASSERT_EQ(loaded.value().size(), 1U);
    EXPECT_EQ(loaded.value()[0].active_config.name, "second");
}

TEST_F(TaskConfigStoreTest, ConfigureFaultMatrixUsesActualActiveRenameDisposition) {
    using persistence::FileStep;
    for (auto step :
         {FileStep::WriteTemporary, FileStep::SyncFile, FileStep::Publish,
          FileStep::SyncDirectory}) {
        for (int phase : {1, 2}) {
            SCOPED_TRACE(static_cast<int>(step));
            SCOPED_TRACE(phase);
            auto path =
                root_ / (std::to_string(static_cast<int>(step)) + "-" + std::to_string(phase));
            bool inject = false;
            int hits = 0;
            auto opened = task::TaskConfigStore::open(path, {}, [&](FileStep actual) {
                return inject && actual == step && ++hits == phase ? EIO : 0;
            });
            ASSERT_TRUE(opened.ok()) << opened.status().message();
            auto store = std::move(opened.value());
            auto input = config_;
            input.pipelines[0].pipeline_id = 0;
            input.pipelines[0].streams[0].stream_id = 0;
            auto initial = store.create_task(task_id_, input);
            ASSERT_TRUE(initial.ok());
            const auto task_path = path / rodaq::to_string(task_id_);
            const auto old_path =
                task_path / "configs" / (initial.value().metadata.active_config_version + ".json");
            auto read = [](const fs::path& path) {
                std::ifstream stream(path, std::ios::binary);
                return std::string(std::istreambuf_iterator<char>(stream), {});
            };
            const auto old_bytes = read(old_path);
            const auto old_meta = read(task_path / "meta.json");
            auto updated = initial.value().active_config;
            updated.name = "new-authority";
            task::ConfigPublication disposition = task::ConfigPublication::Durable;
            inject = true;
            auto result = store.update_config(initial.value().metadata, updated, disposition);
            inject = false;
            EXPECT_FALSE(result.ok());
            EXPECT_GE(hits, phase);
            const bool uncertain = step == FileStep::SyncDirectory && phase == 2;
            EXPECT_EQ(
                disposition, uncertain ? task::ConfigPublication::ActiveUnknown
                                       : task::ConfigPublication::NotPublished);
            EXPECT_EQ(read(old_path), old_bytes);
            EXPECT_EQ(read(task_path / "meta.json") == old_meta, !uncertain);
            auto loaded = store.load_all();
            ASSERT_TRUE(loaded.ok()) << loaded.status().message();
            ASSERT_EQ(loaded.value().size(), 1U);
            EXPECT_EQ(
                loaded.value()[0].active_config.name, uncertain ? "new-authority" : input.name);
        }
    }
}

}  // namespace
