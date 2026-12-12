#include <chrono>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <iterator>

#include <rodaq/daq/runtime.hpp>
#include <rodaq/task/config.hpp>
#include <rodaq/task/task_service.hpp>

// Run against disposable roots and installed behavioral packages supplied by the harness.
int main(int argc, char** argv) {
    if (argc != 4) {
        return 2;
    }
    rodaq::DaqOpenOptions options;
    options.state_root = std::filesystem::path(argv[1]) / "state";
    options.volume_root = std::filesystem::path(argv[1]) / "volume";
    options.mode = rodaq::DaqOpenMode::Initialize;
    options.plugin_search_paths = {argv[2], argv[3]};
    options.qualified_runtime_profile_id = "sdk-config-document";
    rodaq::DaqResourceProfile profile;
    profile.name = "default";
    options.profiles.push_back(profile);
    options.allowed_backends = {
        {"rodaq.fake.acquisition", "1.0.0", rodaq::BackendRole::Acquisition, ""},
        {"rodaq.fake.storage", "1.0.0", rodaq::BackendRole::Storage, "fake"}};
    auto runtime = rodaq::DaqRuntime::open(std::move(options));
    if (!runtime.ok()) {
        std::cerr << runtime.status().message() << '\n';
        return 3;
    }
    rodaq::TaskConfig config;
    rodaq::PipelineConfig pipeline;
    pipeline.required = true;
    pipeline.resource_profile = "default";
    pipeline.output_root = "local";
    pipeline.acquisition = {"rodaq.fake.acquisition", "1.0.0", R"({"streams":["sample"]})"};
    pipeline.storage = {"rodaq.fake.storage", "1.0.0", "{}"};
    pipeline.streams.push_back({0, "sample", "sample", rodaq::ReadinessPolicy::EntryReady});
    pipeline.segment_policy.mode = rodaq::SegmentMode::BoundaryOnly;
    config.pipelines.push_back(std::move(pipeline));
    const auto task = runtime.value()->tasks().create_task(config, {"sdk-create"});
    bool passed = false;
    if (task.ok()) {
        const auto document = runtime.value()->tasks().get_active_config_document(task.value());
        const auto snapshot = runtime.value()->tasks().get_task(task.value());
        if (document.ok() && snapshot.ok()) {
            const auto revision_path = std::filesystem::path(argv[1]) / "state/service/tasks" /
                                       rodaq::to_string(task.value()) / "configs" /
                                       (document.value().config_version + ".json");
            std::ifstream revision(revision_path, std::ios::binary);
            const std::string persisted{
                std::istreambuf_iterator<char>(revision), std::istreambuf_iterator<char>()};
            const auto parsed = rodaq::parse_task_config(document.value().json);
            if (parsed.ok()) {
                const auto portable = rodaq::export_task_config(parsed.value());
                passed =
                    document.value().config_version == snapshot.value().active_config_version &&
                    parsed.value().pipelines.front().pipeline_id != 0 &&
                    parsed.value().pipelines.front().streams.front().stream_id != 0 &&
                    portable.ok() && portable.value().find("pipeline_id") == std::string::npos &&
                    portable.value().find("stream_id") == std::string::npos;
            }
        }
    } else {
        std::cerr << task.status().message() << '\n';
    }
    const auto stopped =
        runtime.value()->shutdown(std::chrono::steady_clock::now() + std::chrono::seconds{5});
    return passed && stopped.ok() ? 0 : 4;
}
