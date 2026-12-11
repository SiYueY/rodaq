#include <rodaq/plugin/instance.hpp>
#include <rodaq/plugin/library.hpp>
#include <rodaq/plugin/manager.hpp>
#include <rodaq/storage/interface.hpp>

#include <chrono>
#include <string_view>
#include <utility>

// A disposable process, never a background thread in the test runner. The
// parent observes a real backend-entry byte, then supervises this hung call.
int main(int argc, char** argv) {
    if (argc != 3) {
        return 2;
    }
    namespace plugin = rodaq::plugin;
    namespace storage = rodaq::storage;
    const auto deadline = plugin::Deadline::after(std::chrono::seconds(2)).value();
    plugin::PluginManagerOptions options;
    options.search_paths = {argv[1]};
    options.max_loaded_plugins = 1;
    options.max_instances = 1;
    options.max_config_size = 1024;
    options.shutdown_timeout = std::chrono::seconds(1);
    auto manager = plugin::PluginManager::create(std::move(options));
    if (!manager.ok()) {
        return 3;
    }
    auto library = manager.value().load("rodaq.fake.storage", "1.0.0");
    if (!library.ok()) {
        return 4;
    }
    auto instance = library.value().create_instance(R"({"mode":"hang_write"})");
    if (!instance.ok()) {
        return 5;
    }
    auto handle = instance.value().query<storage::Interface>();
    storage::PrepareConfig limits{};
    limits.header.struct_size = sizeof(limits);
    limits.max_record_bytes = 64;
    limits.max_batch_bytes = 256;
    limits.max_segment_file_bytes = 65536;
    limits.max_segment_input_bytes = 4096;
    limits.max_segment_records = 100;
    limits.max_schema_bytes = 1024 * 1024;
    limits.max_descriptor_metadata_bytes = 128 * 1024;
    limits.max_batch_records = 4;
    limits.max_descriptors_per_segment = 4;
    limits.max_prepared_descriptors = 4;
    limits.max_files = 1;
    limits.max_dirs = 0;
    limits.max_tree_depth = 1;
    limits.max_relative_path_bytes = 32;
    limits.max_total_path_bytes = 32;
    if (!handle.ok() || !handle.value().prepare(limits, deadline).ok()) {
        return 6;
    }
    storage::StreamDescriptor descriptor{};
    descriptor.header.struct_size = sizeof(descriptor);
    descriptor.stream_id = 1;
    descriptor.descriptor_id = 1;
    descriptor.channel_name = {"/fake", 5};
    descriptor.message_encoding = {"json", 4};
    const std::string_view path(argv[2]);
    const storage::SegmentSpec spec{
        {sizeof(spec)}, 1, {path.data(), static_cast<std::uint32_t>(path.size())}};
    if (!handle.value().prepare_descriptor(descriptor, deadline).ok() ||
        !handle.value().open_segment(spec, deadline).ok()) {
        return 7;
    }
    storage::Record record{};
    record.header.struct_size = sizeof(record);
    record.stream_id = 1;
    record.descriptor_id = 1;
    record.recording_time = 200;
    (void)handle.value().consume_batch({&record, 1}, deadline);
    return 99;  // A hung Native call must never report a fabricated return.
}
