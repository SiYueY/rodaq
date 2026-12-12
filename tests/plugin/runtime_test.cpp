#include <rodaq/acquisition/interface.hpp>
#include <rodaq/plugin/instance.hpp>
#include <rodaq/plugin/library.hpp>
#include <rodaq/plugin/manager.hpp>
#include <rodaq/storage/interface.hpp>

#include "abi/counter.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <dlfcn.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <link.h>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

namespace plugin = rodaq::plugin;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

plugin::PluginManagerOptions options() {
    plugin::PluginManagerOptions result;
    result.max_loaded_plugins = 2;
    result.max_instances = 1;
    result.max_config_size = 1024;
    result.shutdown_timeout = 1s;
    return result;
}

plugin::Deadline soon() { return plugin::Deadline::after(2s).value(); }

TEST(PluginManagerBasic, InvalidOptionsAndExclusiveAuthority) {
    plugin::PluginManagerOptions invalid;
    invalid.max_loaded_plugins = 0;
    EXPECT_EQ(
        plugin::PluginManager::create(std::move(invalid)).status().code(),
        rodaq::StatusCode::InvalidArgument);
    auto created = plugin::PluginManager::create(options());
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    EXPECT_EQ(
        plugin::PluginManager::create(options()).status().code(), rodaq::StatusCode::Conflict);
    ASSERT_TRUE(manager.shutdown(soon()).ok());
    EXPECT_EQ(manager.phase(), plugin::PluginManagerPhase::Stopped);
    EXPECT_FALSE(manager.restart_required());
}

class PluginRuntimeTest : public testing::Test {
protected:
    void SetUp() override {
        unsetenv("RODAQ_FIXTURE_CREATE_MODE");
        std::array<char, 40> pattern{};
        const std::string text = "/tmp/rodaq-runtime-XXXXXX";
        std::copy(text.begin(), text.end(), pattern.begin());
        const auto* path = mkdtemp(pattern.data());
        ASSERT_NE(path, nullptr);
        root_ = path;
        fs::copy(RODAQ_COUNTER_PACKAGE, root_ / "counter", fs::copy_options::recursive);
        fs::copy(RODAQ_LIFECYCLE_PACKAGE, root_ / "lifecycle", fs::copy_options::recursive);
        fs::copy(RODAQ_STORAGE_PACKAGE, root_ / "storage", fs::copy_options::recursive);
        fs::copy(RODAQ_ACQUISITION_PACKAGE, root_ / "acquisition", fs::copy_options::recursive);
        control_ = root_.string() + "-control";
        fs::create_directory(control_);
    }

    void TearDown() override {
        std::error_code error;
        fs::remove_all(root_, error);
        fs::remove_all(control_, error);
    }

    std::string config(std::string mode) const {
        return nlohmann::json{
            {"mode", std::move(mode)},
            {"gate", (control_ / "gate").string()},
            {"events", (control_ / "events").string()}}
            .dump();
    }

    bool entered() const {
        const auto limit = std::chrono::steady_clock::now() + 2s;
        while (std::chrono::steady_clock::now() < limit) {
            if (fs::exists(control_ / "gate.entered")) {
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    bool release() const {
        const auto limit = std::chrono::steady_clock::now() + 2s;
        while (std::chrono::steady_clock::now() < limit) {
            const auto fd = open((control_ / "gate").c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd >= 0) {
                const char byte = 'x';
                const auto count = write(fd, &byte, 1);
                close(fd);
                return count == 1;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    std::string events() const {
        std::ifstream stream(control_ / "events");
        return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
    }

    fs::path root_;
    fs::path control_;
};

TEST_F(PluginRuntimeTest, InstalledPluginFullLifecycleAndImmediateCapacityReuse) {
    auto policy = options();
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(std::move(policy));
    ASSERT_TRUE(created.ok()) << created.status().message();
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.counter", "1.0.0");
    ASSERT_TRUE(loaded.ok()) << loaded.status().message();
    auto library = std::move(loaded).value();
    EXPECT_EQ(library.info().plugin_version, "1.0.0");
    unsigned runtime_images = 0;
    dl_iterate_phdr(
        [](dl_phdr_info* info, std::size_t, void* context) {
            const std::string_view path(info->dlpi_name);
            const auto name = path.substr(path.find_last_of('/') + 1);
            if (name == "librodaq_plugin.so") {
                ++*static_cast<unsigned*>(context);
            }
            return 0;
        },
        &runtime_images);
    EXPECT_EQ(runtime_images, 1U);
    auto initialized = library.create_instance({});
    ASSERT_TRUE(initialized.ok()) << initialized.status().message();
    auto instance = std::move(initialized).value();
    EXPECT_EQ(instance.phase(), plugin::PluginInstancePhase::Open);
    auto queried = instance.query<CounterInterface>();
    ASSERT_TRUE(queried.ok()) << queried.status().message();
    auto counter = std::move(queried).value();
    ASSERT_EQ(counter.increment(7).value(), 7);
    ASSERT_EQ(counter.current().value(), 7);
    EXPECT_EQ(library.create_instance({}).status().code(), rodaq::StatusCode::ResourceExhausted);
    auto future = instance.async_close();
    auto repeated = instance.async_close();
    ASSERT_EQ(future.wait(soon()), plugin::CloseWaitStatus::Completed);
    ASSERT_TRUE(future.result().ok());
    EXPECT_TRUE(repeated.ready());
    EXPECT_EQ(instance.phase(), plugin::PluginInstancePhase::Closed);
    EXPECT_EQ(counter.current().status().code(), rodaq::StatusCode::InvalidState);
    auto replacement = library.create_instance({});
    ASSERT_TRUE(replacement.ok()) << replacement.status().message();
    EXPECT_NE(replacement.value().id(), instance.id());
    ASSERT_TRUE(replacement.value().close(soon()).ok());
    ASSERT_TRUE(manager.shutdown(soon()).ok());
    EXPECT_EQ(library.create_instance({}).status().code(), rodaq::StatusCode::InvalidState);
}

TEST_F(PluginRuntimeTest, ConfigureFailurePreservesPrimaryAndCleansExactlyOnce) {
    auto policy = options();
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.lifecycle");
    ASSERT_TRUE(loaded.ok());
    auto library = std::move(loaded).value();
    auto initialized = library.create_instance(config("configure_fail"));
    ASSERT_FALSE(initialized.ok());
    EXPECT_EQ(initialized.status().code(), rodaq::StatusCode::Unavailable);
    ASSERT_TRUE(manager.shutdown(soon()).ok());
    EXPECT_EQ(events(), "configure\nshutdown\ndestroy\n");
    EXPECT_EQ(manager.load("unknown").status().code(), rodaq::StatusCode::InvalidState);
}

TEST_F(PluginRuntimeTest, ObserverTimeoutDoesNotCancelNativeShutdown) {
    ASSERT_EQ(mkfifo((control_ / "gate").c_str(), 0600), 0);
    auto policy = options();
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.lifecycle");
    ASSERT_TRUE(loaded.ok());
    auto library = std::move(loaded).value();
    auto initialized = library.create_instance(config("shutdown_wait"));
    ASSERT_TRUE(initialized.ok());
    auto instance = std::move(initialized).value();
    auto future = instance.async_close();
    EXPECT_TRUE(entered());
    EXPECT_EQ(future.wait(plugin::Deadline::after(0ns).value()), plugin::CloseWaitStatus::TimedOut);
    EXPECT_FALSE(future.ready());
    EXPECT_EQ(future.result().status().code(), rodaq::StatusCode::InvalidState);
    auto copied = future;
    auto moved = std::move(copied);
    EXPECT_FALSE(
        static_cast<bool>(copied));  // NOLINT(bugprone-use-after-move): moved-from contract.
    EXPECT_TRUE(static_cast<bool>(moved));
    EXPECT_EQ(events(), "configure\nshutdown\n");
    EXPECT_TRUE(release());
    ASSERT_EQ(future.wait(soon()), plugin::CloseWaitStatus::Completed);
    EXPECT_TRUE(future.result().ok());
    EXPECT_EQ(events(), "configure\nshutdown\ndestroy\n");
    EXPECT_TRUE(manager.shutdown(soon()).ok());
}

TEST_F(PluginRuntimeTest, NativeFailureRetainsUnresolvedOwnerAndAuthority) {
    auto policy = options();
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.lifecycle");
    ASSERT_TRUE(loaded.ok());
    auto library = std::move(loaded).value();
    auto initialized = library.create_instance(config("shutdown_fail"));
    ASSERT_TRUE(initialized.ok());
    auto instance = std::move(initialized).value();
    auto future = instance.async_close();
    ASSERT_EQ(future.wait(soon()), plugin::CloseWaitStatus::Completed);
    EXPECT_EQ(future.result().status().code(), rodaq::StatusCode::DeadlineExceeded);
    EXPECT_EQ(instance.phase(), plugin::PluginInstancePhase::Unresolved);
    EXPECT_TRUE(manager.restart_required());
    EXPECT_EQ(manager.phase(), plugin::PluginManagerPhase::Degraded);
    EXPECT_EQ(events(), "configure\nshutdown\n");
    EXPECT_EQ(
        plugin::PluginManager::create(options()).status().code(), rodaq::StatusCode::Conflict);
}

TEST_F(PluginRuntimeTest, CloseWaitsForAdmittedOperationBeforeDestroy) {
    ASSERT_EQ(mkfifo((control_ / "gate").c_str(), 0600), 0);
    auto policy = options();
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.lifecycle");
    ASSERT_TRUE(loaded.ok());
    auto library = std::move(loaded).value();
    auto initialized = library.create_instance(config("operation_wait"));
    ASSERT_TRUE(initialized.ok());
    auto instance = std::move(initialized).value();
    auto queried = instance.query<CounterInterface>();
    ASSERT_TRUE(queried.ok());
    auto counter = std::move(queried).value();
    auto operation = std::async(std::launch::async, [&] { return counter.increment(8); });
    EXPECT_TRUE(entered());
    auto future = instance.async_close();
    EXPECT_EQ(
        future.wait(plugin::Deadline::after(10ms).value()), plugin::CloseWaitStatus::TimedOut);
    EXPECT_EQ(instance.query<CounterInterface>().status().code(), rodaq::StatusCode::InvalidState);
    EXPECT_EQ(counter.current().status().code(), rodaq::StatusCode::InvalidState);
    EXPECT_EQ(events().find("destroy"), std::string::npos);
    EXPECT_TRUE(release());
    EXPECT_EQ(operation.get().value(), 8);
    ASSERT_EQ(future.wait(soon()), plugin::CloseWaitStatus::Completed);
    EXPECT_TRUE(future.result().ok());
    EXPECT_EQ(events(), "configure\nshutdown\ndestroy\n");
    EXPECT_TRUE(manager.shutdown(soon()).ok());
}

TEST_F(PluginRuntimeTest, LateSuccessfulShutdownCleansButKeepsRestartRequired) {
    ASSERT_EQ(mkfifo((control_ / "gate").c_str(), 0600), 0);
    auto policy = options();
    policy.shutdown_timeout = 30ms;
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.lifecycle");
    ASSERT_TRUE(loaded.ok());
    auto library = std::move(loaded).value();
    auto initialized = library.create_instance(config("shutdown_wait"));
    ASSERT_TRUE(initialized.ok());
    auto instance = std::move(initialized).value();
    auto future = instance.async_close();
    EXPECT_TRUE(entered());
    const auto limit = std::chrono::steady_clock::now() + 2s;
    while (!manager.restart_required() && std::chrono::steady_clock::now() < limit) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_TRUE(manager.restart_required());
    EXPECT_FALSE(future.ready());
    EXPECT_TRUE(release());
    ASSERT_EQ(future.wait(soon()), plugin::CloseWaitStatus::Completed);
    EXPECT_TRUE(future.result().ok());
    EXPECT_EQ(instance.phase(), plugin::PluginInstancePhase::Closed);
    EXPECT_TRUE(manager.restart_required());
    EXPECT_EQ(manager.phase(), plugin::PluginManagerPhase::Degraded);
    EXPECT_EQ(events(), "configure\nshutdown\ndestroy\n");
}

TEST_F(PluginRuntimeTest, LateConfigureCannotPublishOpenAfterManagerShutdown) {
    ASSERT_EQ(mkfifo((control_ / "gate").c_str(), 0600), 0);
    auto policy = options();
    policy.max_instances = 2;
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.lifecycle");
    ASSERT_TRUE(loaded.ok());
    auto library = std::move(loaded).value();
    auto healthy = library.create_instance("{}");
    ASSERT_TRUE(healthy.ok());
    auto pending = std::async(
        std::launch::async, [&] { return library.create_instance(config("configure_wait")); });
    EXPECT_TRUE(entered());
    EXPECT_EQ(
        manager.shutdown(plugin::Deadline::after(200ms).value()).status().code(),
        rodaq::StatusCode::DeadlineExceeded);
    EXPECT_EQ(healthy.value().phase(), plugin::PluginInstancePhase::Closed);
    EXPECT_EQ(pending.wait_for(1s), std::future_status::ready);
    EXPECT_EQ(pending.get().status().code(), rodaq::StatusCode::InvalidState);
    EXPECT_TRUE(release());
    EXPECT_TRUE(manager.shutdown(soon()).ok());
    EXPECT_EQ(events(), "configure\nshutdown\ndestroy\n");
}

namespace storage = rodaq::storage;

class StorageRuntimeTest : public PluginRuntimeTest {
protected:
    void SetUp() override {
        PluginRuntimeTest::SetUp();
        ASSERT_FALSE(HasFatalFailure());
        auto policy = options();
        policy.search_paths = {root_};
        auto created = plugin::PluginManager::create(policy);
        ASSERT_TRUE(created.ok());
        manager_.emplace(std::move(created).value());
        auto loaded = manager_->load("com.example.storage.probe");
        ASSERT_TRUE(loaded.ok()) << loaded.status().message();
        library_.emplace(std::move(loaded).value());
    }

    void TearDown() override {
        if (manager_) {
            EXPECT_TRUE(manager_->shutdown(soon()).ok());
        }
        PluginRuntimeTest::TearDown();
    }

    rodaq::Result<plugin::PluginInstance> create(std::string mode, bool boundary = false) {
        return library_->create_instance(
            nlohmann::json{{"mode", std::move(mode)}, {"boundary", boundary}}.dump());
    }

    static storage::PrepareConfig envelope() {
        return {{sizeof(storage::PrepareConfig)},
                4,
                8,
                4096,
                8192,
                100,
                1024,
                1024,
                2,
                2,
                2,
                2,
                2,
                8,
                64,
                128,
                0};
    }

    static std::array<storage::Record, 2> records() {
        std::array<storage::Record, 2> result{};
        for (std::size_t i = 0; i < result.size(); ++i) {
            auto& record = result[i];
            record.header.struct_size = sizeof(record);
            record.stream_id = 1;
            record.descriptor_id = 1;
            record.recording_time = 1000 + i;
        }
        return result;
    }

    std::optional<plugin::PluginManager> manager_;
    std::optional<plugin::PluginLibrary> library_;
};

TEST_F(StorageRuntimeTest, SinglePassOwnedSealResultAndOptionalBoundary) {
    auto initialized = create("normal", true);
    ASSERT_TRUE(initialized.ok());
    auto instance = std::move(initialized).value();
    auto queried = instance.query<storage::Interface>();
    ASSERT_TRUE(queried.ok());
    auto handle = std::move(queried).value();
    auto boundary_queried = instance.query<storage::BoundaryInterface>();
    ASSERT_TRUE(boundary_queried.ok());
    auto boundary = std::move(boundary_queried).value();
    ASSERT_TRUE(handle.prepare(envelope(), soon()).ok());
    const storage::SegmentSpec segment{{sizeof(segment)}, 1, {"/tmp", 4}};
    EXPECT_TRUE(handle.open_segment(segment, soon()).ok());
    EXPECT_TRUE(handle.request_soft_cut().ok());
    EXPECT_EQ(handle.segment_usage().value().file_count, 1U);
    EXPECT_EQ(handle.output_facts().value().output_units, 1ULL);
    storage::BoundaryCommand cmd{};
    cmd.header.struct_size = sizeof(cmd);
    cmd.action = RODAQ_BOUNDARY_BEGIN_UNIT;
    auto applied = boundary.apply_boundary(cmd, soon());
    ASSERT_TRUE(applied.ok());
    EXPECT_EQ(applied.value().effect, RODAQ_BOUNDARY_EFFECT_CONTINUED);
    auto sealed = handle.seal_segment(RODAQ_SEAL_REASON_STOP, soon());
    ASSERT_TRUE(sealed.ok()) << sealed.status().message();
    ASSERT_EQ(sealed.value().files.size(), 1U);
    EXPECT_EQ(sealed.value().files[0].relative_path, "probe.bin");
    EXPECT_EQ(sealed.value().files[0].physical_size, 1U);
    EXPECT_EQ(sealed.value().total_physical_bytes, 1U);
    EXPECT_EQ(sealed.value().final_output.output_units, 1ULL);
    EXPECT_TRUE(handle.abort_segment(soon()).ok());
    EXPECT_TRUE(handle.quiesce(soon()).ok());
    EXPECT_TRUE(instance.close(soon()).ok());
    EXPECT_EQ(sealed.value().files[0].relative_path, "probe.bin");
}

TEST_F(StorageRuntimeTest, NonOkPreservesBothConsumedPrefixAndTailChannels) {
    for (const auto* mode : {"partial_unconsumed", "partial_unknown", "full_failed", "bad_error"}) {
        SCOPED_TRACE(mode);
        auto initialized = create(mode);
        ASSERT_TRUE(initialized.ok());
        auto instance = std::move(initialized).value();
        auto queried = instance.query<storage::Interface>();
        ASSERT_TRUE(queried.ok());
        auto handle = std::move(queried).value();
        EXPECT_EQ(
            instance.query<storage::BoundaryInterface>().status().code(),
            rodaq::StatusCode::NotFound);
        ASSERT_TRUE(handle.prepare(envelope(), soon()).ok());
        const auto batch = records();
        auto outcome = handle.consume_batch({batch.data(), batch.size()}, soon());
        EXPECT_EQ(outcome.status.code(), rodaq::StatusCode::Unavailable);
        const bool full = std::string_view(mode) == "full_failed";
        EXPECT_EQ(outcome.batch_result.consumed_prefix, full ? 2U : 1U);
        const auto expected_tail = full ? RODAQ_STORAGE_TAIL_NONE
                                        : (std::string_view(mode) == "partial_unconsumed"
                                               ? RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED
                                               : RODAQ_STORAGE_TAIL_UNKNOWN);
        EXPECT_EQ(outcome.batch_result.tail_state, expected_tail);
        EXPECT_TRUE(instance.close(soon()).ok());
    }
}

TEST_F(StorageRuntimeTest, MalformedResultsAndForeignExceptionsBecomeUnknown) {
    for (const auto* mode : {"bad_batch", "unknown_status", "throw_write"}) {
        SCOPED_TRACE(mode);
        auto initialized = create(mode);
        ASSERT_TRUE(initialized.ok());
        auto instance = std::move(initialized).value();
        auto queried = instance.query<storage::Interface>();
        ASSERT_TRUE(queried.ok());
        auto handle = std::move(queried).value();
        ASSERT_TRUE(handle.prepare(envelope(), soon()).ok());
        const auto batch = records();
        auto outcome = handle.consume_batch({batch.data(), batch.size()}, soon());
        EXPECT_EQ(outcome.status.code(), rodaq::StatusCode::Internal);
        EXPECT_EQ(outcome.batch_result.consumed_prefix, 0U);
        EXPECT_EQ(outcome.batch_result.tail_state, RODAQ_STORAGE_TAIL_UNKNOWN);
        EXPECT_TRUE(instance.close(soon()).ok());
    }
}

TEST_F(StorageRuntimeTest, AllNestedIdentitiesIncludingUnusedSlotsPrecedeDereference) {
    for (const auto* mode :
         {"bad_files_pointer", "bad_used_pointer", "bad_unused_pointer", "bad_unused_capacity",
          "bad_unused_bytes", "bad_seal_total", "bad_seal_count", "bad_output_facts_reserved"}) {
        SCOPED_TRACE(mode);
        auto initialized = create(mode);
        ASSERT_TRUE(initialized.ok());
        auto instance = std::move(initialized).value();
        auto queried = instance.query<storage::Interface>();
        ASSERT_TRUE(queried.ok());
        auto handle = std::move(queried).value();
        ASSERT_TRUE(handle.prepare(envelope(), soon()).ok());
        EXPECT_EQ(
            handle.seal_segment(RODAQ_SEAL_REASON_STOP, soon()).status().code(),
            rodaq::StatusCode::Internal);
        EXPECT_TRUE(instance.close(soon()).ok());
    }
}

TEST_F(StorageRuntimeTest, ClosedAdmissionProvesUndispatchedBatchUnconsumed) {
    auto initialized = create("normal");
    ASSERT_TRUE(initialized.ok());
    auto instance = std::move(initialized).value();
    auto queried = instance.query<storage::Interface>();
    ASSERT_TRUE(queried.ok());
    auto handle = std::move(queried).value();
    ASSERT_TRUE(handle.prepare(envelope(), soon()).ok());
    ASSERT_TRUE(instance.close(soon()).ok());
    const auto batch = records();
    auto outcome = handle.consume_batch({batch.data(), batch.size()}, soon());
    EXPECT_EQ(outcome.status.code(), rodaq::StatusCode::InvalidState);
    EXPECT_EQ(outcome.batch_result.consumed_prefix, 0U);
    EXPECT_EQ(outcome.batch_result.tail_state, RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED);
}

namespace acquisition = rodaq::acquisition;

struct AcquisitionHost {
    static rodaq_status_code_t prepare_descriptor(
        void* ctx, rodaq_stream_id_t stream_id, const rodaq_acquisition_descriptor_t* descriptor,
        rodaq_descriptor_id_t* descriptor_id, rodaq_error_t*) noexcept {
        auto& self = *reinterpret_cast<AcquisitionHost*>(ctx);
        if (stream_id != 42 || descriptor->stream_id != 42) {
            return RODAQ_STATUS_INVALID_ARGUMENT;
        }
        ++self.descriptors;
        *descriptor_id = 7;
        return RODAQ_STATUS_OK;
    }

    static rodaq_record_disposition_t submit_record(
        void* ctx, const rodaq_acquisition_record_attempt_t* record) noexcept {
        auto& self = *reinterpret_cast<AcquisitionHost*>(ctx);
        const auto slot = self.received.fetch_add(1);
        if (slot >= self.copies.size() || record->payload.size != self.copies[slot].size()) {
            return RODAQ_SUBMIT_RESOURCE_EXHAUSTED;
        }
        std::copy_n(record->payload.data, self.copies[slot].size(), self.copies[slot].data());
        self.threads[slot] = std::this_thread::get_id();
        self.descriptor_ids[slot] = record->descriptor_id;
        return RODAQ_SUBMIT_ACCEPTED;
    }

    static void report_event(void* ctx, const rodaq_acquisition_event_t* event) noexcept {
        auto& self = *reinterpret_cast<AcquisitionHost*>(ctx);
        if (event->kind == RODAQ_ACQUISITION_EVENT_STREAM_READY && event->stream_id == 42) {
            self.ready.store(true);
        }
    }

    acquisition::CallbacksTable table() noexcept {
        return {
            {sizeof(acquisition::CallbacksTable)},
            this,
            prepare_descriptor,
            submit_record,
            report_event};
    }

    std::atomic<std::uint32_t> received{0};
    std::atomic<std::uint32_t> descriptors{0};
    std::atomic<bool> ready{false};
    std::array<std::array<std::uint8_t, 4>, 4> copies{};
    std::array<std::thread::id, 4> threads{};
    std::array<rodaq_descriptor_id_t, 4> descriptor_ids{};
};

TEST_F(PluginRuntimeTest, AcquisitionTypedOperationAndConcurrentCallbackCopyConverge) {
    auto policy = options();
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.acquisition.probe");
    ASSERT_TRUE(loaded.ok());
    auto library = std::move(loaded).value();
    auto initialized = library.create_instance({});
    ASSERT_TRUE(initialized.ok());
    auto instance = std::move(initialized).value();
    auto queried = instance.query<acquisition::Interface>();
    ASSERT_TRUE(queried.ok());
    auto handle = std::move(queried).value();
    AcquisitionHost host;
    const acquisition::StreamBinding stream{{sizeof(stream)}, 42, {"sample", 6}, 4};
    const acquisition::PrepareConfig prepare{{sizeof(prepare)}, &stream, 1, 2};
    ASSERT_TRUE(handle.prepare(prepare, host.table(), soon()).ok());
    ASSERT_TRUE(handle.start(soon()).ok());
    ASSERT_TRUE(handle.quiesce(soon()).ok());
    ASSERT_TRUE(handle.quiesce(soon()).ok());
    EXPECT_EQ(host.received.load(), 2U);
    EXPECT_EQ(host.descriptors.load(), 1U);
    EXPECT_TRUE(host.ready.load());
    EXPECT_NE(host.threads[0], host.threads[1]);
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(host.copies[i][0], 1U);
        EXPECT_EQ(host.copies[i][1], 2U);
        EXPECT_EQ(host.copies[i][2], 3U);
        EXPECT_LT(host.copies[i][3], 2U);
        EXPECT_EQ(host.descriptor_ids[i], 7ULL);
    }
    ASSERT_TRUE(instance.close(soon()).ok());
    EXPECT_EQ(handle.start(soon()).status().code(), rodaq::StatusCode::InvalidState);
    EXPECT_TRUE(manager.shutdown(soon()).ok());
}

TEST_F(PluginRuntimeTest, AcquisitionBindingMustExactlyMatchConfiguredStreamKey) {
    auto policy = options();
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.acquisition.probe");
    ASSERT_TRUE(loaded.ok());
    auto library = std::move(loaded).value();
    auto initialized = library.create_instance({});
    ASSERT_TRUE(initialized.ok());
    auto instance = std::move(initialized).value();
    auto queried = instance.query<acquisition::Interface>();
    ASSERT_TRUE(queried.ok());
    auto handle = std::move(queried).value();
    AcquisitionHost host;
    const acquisition::StreamBinding stream{{sizeof(stream)}, 42, {"other", 5}, 4};
    const acquisition::PrepareConfig prepare{{sizeof(prepare)}, &stream, 1, 2};
    EXPECT_EQ(
        handle.prepare(prepare, host.table(), soon()).status().code(),
        rodaq::StatusCode::InvalidArgument);
    EXPECT_EQ(host.descriptors.load(), 0U);
    EXPECT_EQ(host.received.load(), 0U);
    EXPECT_TRUE(instance.close(soon()).ok());
    EXPECT_TRUE(manager.shutdown(soon()).ok());
}

class CreateOutputFault : public PluginRuntimeTest,
                          public testing::WithParamInterface<const char*> {};

TEST_P(CreateOutputFault, KeepsUnresolvedOwnershipWithoutCallingPoisonedCleanup) {
    ASSERT_EQ(setenv("RODAQ_FIXTURE_CREATE_MODE", GetParam(), 1), 0);
    auto policy = options();
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.lifecycle");
    ASSERT_TRUE(loaded.ok());
    auto library = std::move(loaded).value();
    auto initialized = library.create_instance(config("normal"));
    ASSERT_FALSE(initialized.ok());
    EXPECT_EQ(initialized.status().code(), rodaq::StatusCode::Internal);
    EXPECT_EQ(manager.phase(), plugin::PluginManagerPhase::Degraded);
    EXPECT_TRUE(manager.restart_required());
    EXPECT_TRUE(events().empty());
    EXPECT_EQ(manager.shutdown(soon()).status().code(), rodaq::StatusCode::Internal);
    EXPECT_EQ(
        plugin::PluginManager::create(options()).status().code(), rodaq::StatusCode::Conflict);
}

INSTANTIATE_TEST_SUITE_P(
    AbiViolation, CreateOutputFault,
    testing::Values("unknown", "nondefault_failure", "malformed_success", "bad_error_ok"));

class CreateOrdinaryFailure : public PluginRuntimeTest,
                              public testing::WithParamInterface<const char*> {};

TEST_P(CreateOrdinaryFailure, PreservesPrimaryAndReleasesCapacityWithoutFault) {
    ASSERT_EQ(setenv("RODAQ_FIXTURE_CREATE_MODE", GetParam(), 1), 0);
    auto policy = options();
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.lifecycle");
    ASSERT_TRUE(loaded.ok());
    auto library = std::move(loaded).value();
    for (int attempt = 0; attempt < 2; ++attempt) {
        EXPECT_EQ(library.create_instance({}).status().code(), rodaq::StatusCode::Unavailable);
    }
    EXPECT_FALSE(manager.restart_required());
    EXPECT_TRUE(manager.shutdown(soon()).ok());
}

INSTANTIATE_TEST_SUITE_P(
    AbiNormal, CreateOrdinaryFailure, testing::Values("normal_failure", "bad_error_failure"));

TEST_F(PluginRuntimeTest, UnknownConfigureFaultsLibraryAndNeverPublishesOpen) {
    auto policy = options();
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.lifecycle");
    ASSERT_TRUE(loaded.ok());
    auto library = std::move(loaded).value();
    EXPECT_EQ(
        library.create_instance(config("unknown_configure")).status().code(),
        rodaq::StatusCode::Internal);
    EXPECT_TRUE(manager.restart_required());
    EXPECT_EQ(manager.shutdown(soon()).status().code(), rodaq::StatusCode::Internal);
}

TEST_F(PluginRuntimeTest, UnknownQueryRejectsPartialOutputWithoutFaultingOtherCalls) {
    auto policy = options();
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.lifecycle");
    ASSERT_TRUE(loaded.ok());
    auto library = std::move(loaded).value();
    auto initialized = library.create_instance(config("unknown_query"));
    ASSERT_TRUE(initialized.ok());
    auto instance = std::move(initialized).value();
    EXPECT_EQ(instance.query<CounterInterface>().status().code(), rodaq::StatusCode::Internal);
    EXPECT_FALSE(manager.restart_required());
    EXPECT_TRUE(instance.close(soon()).ok());
    EXPECT_TRUE(manager.shutdown(soon()).ok());
}

TEST_F(PluginRuntimeTest, UnknownShutdownCannotAuthorizeDestroy) {
    auto policy = options();
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.lifecycle");
    ASSERT_TRUE(loaded.ok());
    auto library = std::move(loaded).value();
    auto initialized = library.create_instance(config("unknown_shutdown"));
    ASSERT_TRUE(initialized.ok());
    auto instance = std::move(initialized).value();
    auto future = instance.async_close();
    ASSERT_EQ(future.wait(soon()), plugin::CloseWaitStatus::Completed);
    EXPECT_EQ(future.result().status().code(), rodaq::StatusCode::Internal);
    EXPECT_EQ(instance.phase(), plugin::PluginInstancePhase::Unresolved);
    EXPECT_TRUE(manager.restart_required());
    EXPECT_EQ(events(), "configure\nshutdown\n");
}

TEST_F(PluginRuntimeTest, QueryMetadataRemainsOwnedThroughHandleConstructionDuringClose) {
    ASSERT_EQ(mkfifo((control_ / "gate").c_str(), 0600), 0);
    auto policy = options();
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.lifecycle");
    ASSERT_TRUE(loaded.ok());
    auto library = std::move(loaded).value();
    auto initialized = library.create_instance(config("query_wait"));
    ASSERT_TRUE(initialized.ok());
    auto instance = std::move(initialized).value();
    auto pending =
        std::async(std::launch::async, [&] { return instance.query<CounterInterface>(); });
    EXPECT_TRUE(entered());
    auto future = instance.async_close();
    EXPECT_EQ(
        future.wait(plugin::Deadline::after(10ms).value()), plugin::CloseWaitStatus::TimedOut);
    EXPECT_EQ(events().find("destroy"), std::string::npos);
    EXPECT_TRUE(release());
    auto queried = pending.get();
    ASSERT_TRUE(queried.ok());
    ASSERT_EQ(future.wait(soon()), plugin::CloseWaitStatus::Completed);
    EXPECT_EQ(queried.value().current().status().code(), rodaq::StatusCode::InvalidState);
    EXPECT_TRUE(manager.shutdown(soon()).ok());
    EXPECT_EQ(events(), "configure\nshutdown\ndestroy\n");
}

TEST_F(PluginRuntimeTest, FailedConfigureKeepsCapacityUntilActualCleanupCompletes) {
    ASSERT_EQ(mkfifo((control_ / "gate").c_str(), 0600), 0);
    auto policy = options();
    policy.shutdown_timeout = 3s;
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.lifecycle");
    ASSERT_TRUE(loaded.ok());
    auto library = std::move(loaded).value();
    EXPECT_EQ(
        library.create_instance(config("configure_fail_wait")).status().code(),
        rodaq::StatusCode::Unavailable);
    EXPECT_TRUE(entered());
    EXPECT_EQ(library.create_instance({}).status().code(), rodaq::StatusCode::ResourceExhausted);
    EXPECT_TRUE(release());
    std::optional<plugin::PluginInstance> replacement;
    const auto limit = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < limit) {
        auto initialized = library.create_instance({});
        if (initialized.ok()) {
            replacement.emplace(std::move(initialized).value());
            break;
        }
        EXPECT_EQ(initialized.status().code(), rodaq::StatusCode::ResourceExhausted);
        std::this_thread::sleep_for(1ms);
    }
    ASSERT_TRUE(replacement.has_value());
    EXPECT_TRUE(replacement->close(soon()).ok());
    EXPECT_TRUE(manager.shutdown(soon()).ok());
}

TEST(PluginManagerBasic, ConfigurationCapacityHasExactUint32BoundaryWithoutPreallocation) {
    auto policy = options();
    policy.max_config_size = static_cast<std::size_t>(UINT32_MAX) + 1;
    EXPECT_EQ(
        plugin::PluginManager::create(policy).status().code(), rodaq::StatusCode::InvalidArgument);
    policy.max_config_size = UINT32_MAX;
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    EXPECT_TRUE(created.value().shutdown(soon()).ok());
}

TEST_F(PluginRuntimeTest, DestroyStageSupervisionKeepsOwnershipUntilActualReturn) {
    ASSERT_EQ(mkfifo((control_ / "gate").c_str(), 0600), 0);
    auto policy = options();
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto loaded = manager.load("com.example.lifecycle");
    ASSERT_TRUE(loaded.ok());
    auto library = std::move(loaded).value();
    auto initialized = library.create_instance(config("destroy_wait"));
    ASSERT_TRUE(initialized.ok());
    auto instance = std::move(initialized).value();
    auto future = instance.async_close();
    EXPECT_TRUE(entered());
    const auto limit = std::chrono::steady_clock::now() + 35s;
    while (!manager.restart_required() && std::chrono::steady_clock::now() < limit) {
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_TRUE(manager.restart_required());
    EXPECT_FALSE(future.ready());
    EXPECT_EQ(future.result().status().code(), rodaq::StatusCode::InvalidState);
    EXPECT_TRUE(release());
    ASSERT_EQ(future.wait(soon()), plugin::CloseWaitStatus::Completed);
    EXPECT_TRUE(future.result().ok());
    EXPECT_TRUE(manager.restart_required());
    EXPECT_EQ(events(), "configure\nshutdown\ndestroy\n");
}

class LoadSupervision : public PluginRuntimeTest, public testing::WithParamInterface<bool> {};

TEST_P(LoadSupervision, HungLoadReleasesWaitersAndRollsBackLateLibrary) {
    const bool shutdown_first = GetParam();
    const auto unloaded = control_ / "unloaded";
    ASSERT_EQ(mkfifo((control_ / "gate").c_str(), 0600), 0);
    ASSERT_EQ(setenv("RODAQ_LOADER_FAULT", "hang_load", 1), 0);
    ASSERT_EQ(setenv("RODAQ_LOADER_GATE", (control_ / "gate").c_str(), 1), 0);
    ASSERT_EQ(setenv("RODAQ_LOADER_ENTERED", (control_ / "gate.entered").c_str(), 1), 0);
    ASSERT_EQ(setenv("RODAQ_LOADER_UNLOADED", unloaded.c_str(), 1), 0);
    fs::copy_file(
        RODAQ_LOADER_FAULT_PROVIDER, root_ / "counter/lib/libcounter_cpp.so",
        fs::copy_options::overwrite_existing);

    auto policy = options();
    policy.search_paths = {root_};
    auto created = plugin::PluginManager::create(std::move(policy));
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto library = manager.load("com.example.lifecycle");
    ASSERT_TRUE(library.ok());
    auto healthy = library.value().create_instance(config("normal"));
    ASSERT_TRUE(healthy.ok());

    auto load = [&] { return manager.load("com.example.counter"); };
    auto follower = std::async(std::launch::async, [&] {
        EXPECT_TRUE(entered());
        return load();
    });
    auto leader = std::async(std::launch::async, load);
    EXPECT_TRUE(entered());
    if (shutdown_first) {
        const auto deadline = plugin::Deadline::after(100ms).value();
        EXPECT_EQ(manager.shutdown(deadline).status().code(), rodaq::StatusCode::DeadlineExceeded);
        EXPECT_FALSE(manager.restart_required());
    }

    const auto limit = std::chrono::steady_clock::now() + (shutdown_first ? 2s : 34s);
    EXPECT_EQ(leader.wait_until(limit), std::future_status::ready);
    EXPECT_EQ(follower.wait_until(limit), std::future_status::ready);
    EXPECT_EQ(
        manager.phase(), shutdown_first ? plugin::PluginManagerPhase::ShuttingDown
                                        : plugin::PluginManagerPhase::Degraded);
    EXPECT_EQ(manager.restart_required(), !shutdown_first);
    EXPECT_TRUE(healthy.value().close(soon()).ok());
    EXPECT_FALSE(fs::exists(unloaded));

    EXPECT_TRUE(release());
    const auto expected =
        shutdown_first ? rodaq::StatusCode::InvalidState : rodaq::StatusCode::DeadlineExceeded;
    EXPECT_EQ(leader.get().status().code(), expected);
    EXPECT_EQ(follower.get().status().code(), expected);
    const auto cleanup = std::chrono::steady_clock::now() + 2s;
    while (!fs::exists(unloaded) && std::chrono::steady_clock::now() < cleanup) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_TRUE(fs::exists(unloaded));
    if (shutdown_first) {
        EXPECT_TRUE(manager.shutdown(soon()).ok());
        EXPECT_EQ(manager.phase(), plugin::PluginManagerPhase::Stopped);
    } else {
        EXPECT_TRUE(manager.restart_required());
        EXPECT_EQ(manager.shutdown(soon()).status().code(), rodaq::StatusCode::DeadlineExceeded);
    }
}

INSTANTIATE_TEST_SUITE_P(NativeStages, LoadSupervision, testing::Bool());

TEST_F(PluginRuntimeTest, ConcurrentLoadSingleFlightSharesOnePublishedLibraryState) {
    auto policy = options();
    policy.search_paths = {root_};
    policy.max_loaded_plugins = 1;
    auto created = plugin::PluginManager::create(policy);
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    std::vector<std::future<rodaq::Result<plugin::PluginLibrary>>> pending;
    for (int i = 0; i < 8; ++i) {
        pending.push_back(
            std::async(std::launch::async, [&] { return manager.load("com.example.counter"); }));
    }
    const plugin::PluginInfo* identity = nullptr;
    for (auto& item : pending) {
        auto loaded = item.get();
        ASSERT_TRUE(loaded.ok());
        if (identity == nullptr) {
            identity = &loaded.value().info();
        }
        EXPECT_EQ(&loaded.value().info(), identity);
    }
    EXPECT_EQ(
        manager.load("com.example.lifecycle").status().code(),
        rodaq::StatusCode::ResourceExhausted);
    EXPECT_TRUE(manager.shutdown(soon()).ok());
}

TEST_F(PluginRuntimeTest, CleanBackingReleaseAllowsRecreationWhileMainDsoRemainsResident) {
    auto policy = options();
    policy.search_paths = {root_};
    {
        auto created = plugin::PluginManager::create(policy);
        ASSERT_TRUE(created.ok());
        auto manager = std::move(created).value();
        auto loaded = manager.load("com.example.counter");
        ASSERT_TRUE(loaded.ok());
        EXPECT_TRUE(manager.shutdown(soon()).ok());
    }
    const auto library_path = root_ / "counter/lib/libcounter_cpp.so";
    void* resident = dlopen(library_path.c_str(), RTLD_NOW | RTLD_NOLOAD);
    ASSERT_NE(resident, nullptr);
    EXPECT_NE(dlsym(resident, "rodaq_plugin_abi_version"), nullptr);
    EXPECT_EQ(dlclose(resident), 0);
    auto recreated = plugin::PluginManager::create(policy);
    ASSERT_TRUE(recreated.ok());
    EXPECT_TRUE(recreated.value().load("com.example.counter").ok());
    EXPECT_TRUE(recreated.value().shutdown(soon()).ok());
}

class InitializationSupervision : public PluginRuntimeTest,
                                  public testing::WithParamInterface<bool> {};

TEST_P(
    InitializationSupervision, HungNativeInitializationCannotBlockOtherInstanceCloseOrReopenLate) {
    ASSERT_EQ(mkfifo((control_ / "gate").c_str(), 0600), 0);
    const bool block_create = GetParam();
    if (block_create) {
        ASSERT_EQ(setenv("RODAQ_FIXTURE_CREATE_MODE", "wait", 1), 0);
        ASSERT_EQ(setenv("RODAQ_FIXTURE_CREATE_GATE", (control_ / "gate").c_str(), 1), 0);
        ASSERT_EQ(
            setenv("RODAQ_FIXTURE_CREATE_ENTERED", (control_ / "gate.entered").c_str(), 1), 0);
    }
    auto policy = options();
    policy.search_paths = {root_};
    policy.max_instances = 2;
    auto created = plugin::PluginManager::create(std::move(policy));
    ASSERT_TRUE(created.ok());
    auto manager = std::move(created).value();
    auto healthy_library = manager.load("com.example.counter", "1.0.0");
    ASSERT_TRUE(healthy_library.ok());
    auto healthy_result = healthy_library.value().create_instance({});
    ASSERT_TRUE(healthy_result.ok());
    auto healthy = std::move(healthy_result).value();
    auto blocked_library = manager.load("com.example.lifecycle", "1.0.0");
    ASSERT_TRUE(blocked_library.ok());
    const auto configuration = config(block_create ? "normal" : "configure_wait");
    auto initializing = std::async(
        std::launch::async, [&] { return blocked_library.value().create_instance(configuration); });
    EXPECT_TRUE(entered());
    const auto limit = std::chrono::steady_clock::now() + 35s;
    while (!manager.restart_required() && std::chrono::steady_clock::now() < limit) {
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_TRUE(manager.restart_required());
    EXPECT_EQ(manager.phase(), plugin::PluginManagerPhase::Degraded);
    EXPECT_TRUE(healthy.close(soon()).ok());
    ASSERT_EQ(initializing.wait_for(2s), std::future_status::ready);
    const auto result = initializing.get();
    EXPECT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), rodaq::StatusCode::DeadlineExceeded);
    EXPECT_EQ(events(), block_create ? "" : "configure\n");
    EXPECT_TRUE(release());
    const auto cleaned = std::chrono::steady_clock::now() + 2s;
    while (events() != "configure\nshutdown\ndestroy\n" &&
           std::chrono::steady_clock::now() < cleaned) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(events(), "configure\nshutdown\ndestroy\n");
    EXPECT_TRUE(manager.restart_required());
    EXPECT_EQ(manager.shutdown(soon()).status().code(), rodaq::StatusCode::DeadlineExceeded);
}

INSTANTIATE_TEST_SUITE_P(NativeStages, InitializationSupervision, testing::Bool());

TEST_F(PluginRuntimeTest, PreResetAbiPluginRejectionMatrix) {
    // Cell 1: new manifest (abi.revision == 1) + new SO -> accept.
    {
        auto policy = options();
        policy.search_paths = {root_ / "counter"};
        auto manager = plugin::PluginManager::create(policy);
        ASSERT_TRUE(manager.ok());
        EXPECT_TRUE(manager.value().load("com.example.counter", "1.0.0").ok());
        EXPECT_TRUE(manager.value().shutdown(soon()).ok());
    }

    // Cell 4: old manifest (no abi.revision) + new SO -> rejected by Catalog.
    {
        const auto pkg = root_ / "old_manifest_new_so";
        fs::copy(root_ / "counter", pkg, fs::copy_options::recursive);
        std::ifstream in(pkg / "manifest.json");
        auto doc = nlohmann::json::parse(in);
        doc["plugin"]["abi"].erase("revision");
        std::ofstream(pkg / "manifest.json", std::ios::trunc) << doc.dump();

        auto policy = options();
        policy.search_paths = {pkg};
        auto manager = plugin::PluginManager::create(policy);
        ASSERT_TRUE(manager.ok());
        EXPECT_EQ(
            manager.value().load("com.example.counter", "1.0.0").status().code(),
            rodaq::StatusCode::NotFound);
        EXPECT_FALSE(manager.value().restart_required());
        EXPECT_TRUE(manager.value().shutdown(soon()).ok());
    }

    // Cell 5: wrong abi.revision (1) + new rev2 SO -> rejected by Catalog.
    {
        const auto pkg = root_ / "wrong_rev_new_so";
        fs::copy(root_ / "counter", pkg, fs::copy_options::recursive);
        std::ifstream in(pkg / "manifest.json");
        auto doc = nlohmann::json::parse(in);
        doc["plugin"]["abi"]["revision"] = 1;
        std::ofstream(pkg / "manifest.json", std::ios::trunc) << doc.dump();

        auto policy = options();
        policy.search_paths = {pkg};
        auto manager = plugin::PluginManager::create(policy);
        ASSERT_TRUE(manager.ok());
        EXPECT_EQ(
            manager.value().load("com.example.counter", "1.0.0").status().code(),
            rodaq::StatusCode::NotFound);
        EXPECT_FALSE(manager.value().restart_required());
        EXPECT_TRUE(manager.value().shutdown(soon()).ok());
    }

#if defined(__x86_64__)
    const fs::path fixture(RODAQ_PRE_RESET_PLUGIN_FIXTURE);
    ASSERT_TRUE(fs::is_regular_file(fixture / "lib/libpre_reset_plugin.so"));

    // Cell 2: real pre-reset 1.0 manifest (no revision) + real pre-reset 1.0 SO -> rejected.
    {
        const auto pkg = root_ / "pre_reset_old_manifest";
        fs::copy(fixture, pkg, fs::copy_options::recursive);
        auto policy = options();
        policy.search_paths = {pkg};
        auto manager = plugin::PluginManager::create(policy);
        ASSERT_TRUE(manager.ok());
        EXPECT_EQ(
            manager.value().load("com.example.pre_reset", "1.0.0").status().code(),
            rodaq::StatusCode::NotFound);
        EXPECT_FALSE(manager.value().restart_required());
        EXPECT_TRUE(manager.value().shutdown(soon()).ok());
    }

    // Cell 3: forged new manifest (abi.revision == 2) + real pre-reset 1.0 SO (struct_size 56 < 60)
    // -> rejected cleanly by Loader required-prefix check before create().
    {
        const auto pkg = root_ / "pre_reset_new_manifest";
        fs::copy(fixture, pkg, fs::copy_options::recursive);
        std::ifstream in(pkg / "manifest.json");
        auto doc = nlohmann::json::parse(in);
        doc["plugin"]["abi"]["revision"] = 2;
        std::ofstream(pkg / "manifest.json", std::ios::trunc) << doc.dump();

        auto policy = options();
        policy.search_paths = {pkg};
        auto manager = plugin::PluginManager::create(policy);
        ASSERT_TRUE(manager.ok());
        EXPECT_EQ(
            manager.value().load("com.example.pre_reset", "1.0.0").status().code(),
            rodaq::StatusCode::InvalidArgument);
        EXPECT_FALSE(manager.value().restart_required());
        EXPECT_TRUE(manager.value().shutdown(soon()).ok());
    }

    // Real archived revision 1 DSO built at 252bc2a3 (positive-load verified on rev1 Loader):
    // rejected both with original rev1 manifest (Catalog) and forged rev2 manifest (Loader before
    // create/query).
    const fs::path rev1_fixture(RODAQ_REV1_PLUGIN_FIXTURE);
    ASSERT_TRUE(fs::is_regular_file(rev1_fixture / "lib/libdomain_provider.so"));
    {
        const auto pkg = root_ / "rev1_original_manifest";
        fs::copy(rev1_fixture, pkg, fs::copy_options::recursive);
        auto policy = options();
        policy.search_paths = {pkg};
        auto manager = plugin::PluginManager::create(policy);
        ASSERT_TRUE(manager.ok());
        EXPECT_EQ(
            manager.value().load("com.example.storage.compat", "1.0.0").status().code(),
            rodaq::StatusCode::NotFound);
        EXPECT_FALSE(manager.value().restart_required());
        EXPECT_TRUE(manager.value().shutdown(soon()).ok());
    }
    {
        const auto pkg = root_ / "rev1_forged_rev2_manifest";
        fs::copy(rev1_fixture, pkg, fs::copy_options::recursive);
        std::ifstream in(pkg / "manifest.json");
        auto doc = nlohmann::json::parse(in);
        doc["plugin"]["abi"]["revision"] = 2;
        std::ofstream(pkg / "manifest.json", std::ios::trunc) << doc.dump();

        auto policy = options();
        policy.search_paths = {pkg};
        auto manager = plugin::PluginManager::create(policy);
        ASSERT_TRUE(manager.ok());
        EXPECT_EQ(
            manager.value().load("com.example.storage.compat", "1.0.0").status().code(),
            rodaq::StatusCode::Unavailable);
        EXPECT_FALSE(manager.value().restart_required());
        EXPECT_TRUE(manager.value().shutdown(soon()).ok());
    }
#endif
}

}  // namespace
