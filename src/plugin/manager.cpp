#include <rodaq/plugin/manager.hpp>

#include <rodaq/plugin/instance.hpp>
#include <rodaq/plugin/library.hpp>

#include "lifecycle.hpp"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <utility>

namespace rodaq::plugin {
namespace {

Result<PluginInstanceId> reserve_instance_id() {
    static std::atomic<PluginInstanceId> next{1};
    auto current = next.load();
    for (;;) {
        if (current == std::numeric_limits<PluginInstanceId>::max()) {
            return Status(StatusCode::ResourceExhausted, "Plugin Instance identity exhausted");
        }
        if (next.compare_exchange_weak(current, current + 1)) {
            return current;
        }
    }
}

Result<std::shared_ptr<LibraryState>> load_library(
    const std::shared_ptr<ManagerState>& manager, std::size_t index) {
    std::unique_lock<std::mutex> lock(manager->mutex);
    if (manager->phase != PluginManagerPhase::Running) {
        return Status(StatusCode::InvalidState, "PluginManager is not Running");
    }

    auto& slot = manager->load_slots[index];
    if (slot.library) {
        return slot.library;
    }
    if (current_manager_invocation(*manager)) {
        return Status(StatusCode::InvalidState, "Load would wait from a Plugin invocation");
    }

    auto work = slot.pending;
    if (!work) {
        if (manager->loaded_count == manager->options.max_loaded_plugins) {
            return Status(StatusCode::ResourceExhausted, "Loaded Plugin capacity");
        }
        try {
            work = std::make_shared<LifecycleWork>();
        } catch (const std::bad_alloc&) {
            return Status(StatusCode::ResourceExhausted, {});
        }
        work->load_index = index;
        if (!enqueue_locked(*manager, *work)) {
            return Status(StatusCode::ResourceExhausted, "Lifecycle queue full");
        }
        slot.pending = work;
        ++manager->loaded_count;
        ++manager->active_loads;
        manager->changed.notify_all();
    }

    manager->changed.wait(
        lock, [&] { return work->done || manager->phase != PluginManagerPhase::Running; });
    if (!work->done) {
        if (manager->restart_required) {
            return Status(manager->failure.code(), {});
        }
        return Status(StatusCode::InvalidState, "Manager stopped during load");
    }
    if (!work->result.ok()) {
        try {
            return work->result;
        } catch (const std::bad_alloc&) {
            return Status(StatusCode::ResourceExhausted, {});
        }
    }
    return slot.library;
}

// A stage can cross its threshold between monitor polls. Check before advancing
// the stage or committing a resident mapping, under the same lock as the monitor.
bool load_allowed_locked(ManagerState& manager, LifecycleWork& work) {
    if (std::chrono::steady_clock::now() - work.stage_started > kLifecycleStageTimeout) {
        work.reported = true;
        degrade_locked(manager, Status(StatusCode::DeadlineExceeded, {}));
        manager.changed.notify_all();
    }
    return manager.phase == PluginManagerPhase::Running;
}

void finish_load_locked(ManagerState& manager, LoadSlot& slot, Status result) {
    auto& work = *slot.pending;
    if (!result.ok()) {
        --manager.loaded_count;
    }
    --manager.active_loads;
    work.result = work.reported ? Status(StatusCode::DeadlineExceeded, {}) : std::move(result);
    work.done = true;
    slot.pending.reset();
    manager.changed.notify_all();
}

}  // namespace

void run_load(const std::shared_ptr<ManagerState>& manager, std::size_t index) noexcept {
    auto& slot = manager->load_slots[index];
    {
        std::lock_guard<std::mutex> lock(manager->mutex);
        if (!load_allowed_locked(*manager, *slot.pending)) {
            finish_load_locked(*manager, slot, Status(StatusCode::InvalidState, {}));
            return;
        }
        slot.pending->stage = WorkStage::NativeLoad;
        slot.pending->stage_started = std::chrono::steady_clock::now();
    }

    Status failure;
    bool violation = false;
    try {
        auto prepared = prepare_library(manager->catalog[index]);
        if (!prepared.ok()) {
            failure = std::move(prepared).status();
        } else {
            // Publication and completion share one linearization point. An unpublished
            // owner must finish dlclose outside the lock before its slot can be reused.
            std::lock_guard<std::mutex> lock(manager->mutex);
            if (load_allowed_locked(*manager, *slot.pending)) {
                auto committed = prepared.value().commit();
                if (committed.ok()) {
                    slot.library = prepared.value().library();
                    finish_load_locked(*manager, slot, Status{});
                    return;
                }
                failure = std::move(committed).status();
            } else {
                failure = Status(StatusCode::InvalidState, {});
            }
        }
    } catch (const std::bad_alloc&) {
        failure = Status(StatusCode::ResourceExhausted, {});
    } catch (...) {
        violation = true;
        failure = Status(StatusCode::Internal, {});
    }

    {
        std::lock_guard<std::mutex> lock(manager->mutex);
        load_allowed_locked(*manager, *slot.pending);
        if (violation) {
            degrade_locked(*manager, Status(StatusCode::Internal, {}));
        }
        finish_load_locked(*manager, slot, std::move(failure));
    }
    if (violation) {
        enqueue_diagnostic(
            manager, "Exception crossed load ABI; restart required", &manager->catalog[index].info,
            0, "native-load");
    }
}

PluginManager::PluginManager(std::shared_ptr<ManagerState> state) noexcept
: state_(std::move(state)) {}

PluginManager::PluginManager(PluginManager&&) noexcept = default;

PluginManager& PluginManager::operator=(PluginManager&& other) noexcept {
    if (this != &other) {
        if (state_) {
            request_shutdown(state_);
        }
        state_ = std::move(other.state_);
    }
    return *this;
}

PluginManager::~PluginManager() noexcept {
    if (state_) {
        bool abandoned = false;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            abandoned = !state_->shutdown_requested;
        }
        if (abandoned) {
            enqueue_diagnostic(
                state_,
                "PluginManager abandoned without explicit shutdown; asynchronous drain requested");
        }
        request_shutdown(state_);
    }
}

Result<PluginManager> PluginManager::create(PluginManagerOptions options) {
    if (options.max_config_size > UINT32_MAX || options.max_instances == 0 ||
        options.max_loaded_plugins == 0 || options.shutdown_timeout.count() < 0) {
        return Status(StatusCode::InvalidArgument, "Invalid PluginManager options");
    }
    if (options.max_instances > 1024 || options.max_loaded_plugins > 256 ||
        options.search_paths.size() > kMaxPluginRoots) {
        return Status(StatusCode::ResourceExhausted, "PluginManager qualification resource limit");
    }
    auto token = []() -> Result<std::uint64_t> {
        try {
            return reserve_authority();
        } catch (const std::bad_alloc&) {
            return Status(StatusCode::ResourceExhausted, {});
        } catch (...) {
            return Status(StatusCode::Internal, {});
        }
    }();
    if (!token.ok()) {
        return token.status();
    }

    // Synchronous bounded catalog scan (trusted local deployment bootstrap).
    auto catalog = discover_plugins(options.search_paths);
    if (!catalog.ok()) {
        release_authority(token.value());
        return catalog.status();
    }

    std::shared_ptr<ManagerState> state;
    try {
        state = std::make_shared<ManagerState>(
            std::move(options), std::move(catalog).value(), token.value());
        state->self_retention = state;
        auto started = start_workers(state);
        if (!started.ok()) {
            return std::move(started).status();
        }
        return PluginManager(std::move(state));
    } catch (const std::bad_alloc&) {
        if (state) {
            request_shutdown(state);
        } else {
            release_authority(token.value());
        }
        return Status(StatusCode::ResourceExhausted, {});
    } catch (...) {
        if (state) {
            request_shutdown(state);
        } else {
            release_authority(token.value());
        }
        return Status(StatusCode::Internal, {});
    }
}

Result<std::vector<PluginInfo>> PluginManager::plugins() const {
    assert(state_);
    try {
        std::vector<PluginInfo> result;
        result.reserve(state_->catalog.size());
        for (const auto& entry : state_->catalog) {
            result.push_back(entry.info);
        }
        return result;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<PluginLibrary> PluginManager::load(std::string_view plugin_id) {
    assert(state_);
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->phase != PluginManagerPhase::Running) {
            return Status(StatusCode::InvalidState, "PluginManager is not Running");
        }
    }
    auto selected = select_plugin(state_->catalog, plugin_id, {});
    if (!selected.ok()) {
        return selected.status();
    }
    auto library = load_library(state_, selected.value());
    if (!library.ok()) {
        return library.status();
    }
    return PluginLibrary(state_, std::move(library).value());
}

Result<PluginLibrary> PluginManager::load(
    std::string_view plugin_id, std::string_view plugin_version) {
    assert(state_);
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->phase != PluginManagerPhase::Running) {
            return Status(StatusCode::InvalidState, "PluginManager is not Running");
        }
    }
    auto selected = select_plugin(state_->catalog, plugin_id, plugin_version);
    if (!selected.ok()) {
        return selected.status();
    }
    auto library = load_library(state_, selected.value());
    if (!library.ok()) {
        return library.status();
    }
    return PluginLibrary(state_, std::move(library).value());
}

PluginManagerPhase PluginManager::phase() const noexcept {
    assert(state_);
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->phase;
}

bool PluginManager::restart_required() const noexcept {
    assert(state_);
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->restart_required;
}

Result<void> PluginManager::shutdown(Deadline deadline) {
    assert(state_);
    if (current_manager_invocation(*state_)) {
        return Status(StatusCode::InvalidState, "Shutdown would await current invocation");
    }
    request_shutdown(state_);
    std::unique_lock<std::mutex> lock(state_->mutex);
    while (state_->phase != PluginManagerPhase::Stopped &&
           state_->phase != PluginManagerPhase::Degraded) {
        if (deadline.is_infinite()) {
            state_->changed.wait(lock);
        } else {
            const auto now = monotonic_now();
            if (now < 0 || now >= deadline.native().monotonic_deadline) {
                return Status(StatusCode::DeadlineExceeded, "Manager shutdown observer timed out");
            }
            state_->changed.wait_for(
                lock, std::chrono::nanoseconds(deadline.native().monotonic_deadline - now));
        }
    }
    if (state_->phase != PluginManagerPhase::Stopped) {
        return state_->failure;
    }
    lock.unlock();
    std::lock_guard<std::mutex> completion(state_->completion_mutex);
    if (state_->monitor.joinable()) {
        state_->monitor.join();
    }
    return {};
}

PluginLibrary::PluginLibrary(
    std::shared_ptr<ManagerState> manager, std::shared_ptr<LibraryState> state) noexcept
: manager_(std::move(manager)), state_(std::move(state)) {}

PluginLibrary::PluginLibrary(PluginLibrary&&) noexcept = default;

PluginLibrary& PluginLibrary::operator=(PluginLibrary&&) noexcept = default;

PluginLibrary::~PluginLibrary() noexcept = default;

PluginLibrary::operator bool() const noexcept { return manager_ && state_; }

const PluginInfo& PluginLibrary::info() const noexcept {
    assert(state_);
    return state_->info;
}

Result<PluginInstance> PluginLibrary::create_instance(std::string_view config) const {
    assert(manager_ && state_);
    if (config.size() > manager_->options.max_config_size) {
        return Status(StatusCode::ResourceExhausted, "Plugin configuration size limit");
    }
    if ((!config.empty() && config.data() == nullptr) ||
        abi::utf8_prefix(config, config.size()) != config.size()) {
        return Status(StatusCode::InvalidArgument, "Plugin configuration is not UTF-8");
    }
    std::size_t slot = 0;
    {
        std::lock_guard<std::mutex> lock(manager_->mutex);
        if (manager_->phase != PluginManagerPhase::Running || state_->faulted) {
            return Status(StatusCode::InvalidState, "Plugin authority is not available");
        }
        while (slot < manager_->reserved_instances.size() && manager_->reserved_instances[slot]) {
            ++slot;
        }
        if (slot == manager_->reserved_instances.size()) {
            return Status(StatusCode::ResourceExhausted, "Plugin Instance capacity");
        }
        manager_->reserved_instances[slot] = true;
        manager_->instance_reserved_at[slot] = std::chrono::steady_clock::now();
        ++manager_->instance_count;
        ++manager_->active_creates;
    }
    std::shared_ptr<InstanceState> instance;
    try {
        const auto identity = reserve_instance_id();
        if (!identity.ok()) {
            throw std::bad_alloc();
        }
        instance = std::make_shared<InstanceState>(
            manager_, state_, config.empty() ? std::string{} : std::string(config), slot,
            identity.value());
        instance->initialization.instance = instance;
    } catch (...) {
        std::lock_guard<std::mutex> lock(manager_->mutex);
        manager_->reserved_instances[slot] = false;
        --manager_->instance_count;
        --manager_->active_creates;
        manager_->changed.notify_all();
        return Status(StatusCode::ResourceExhausted, {});
    }
    bool queued = false;
    {
        std::lock_guard<std::mutex> lock(manager_->mutex);
        manager_->instances[slot] = instance;
        queued = enqueue_locked(*manager_, instance->initialization);
    }
    if (!queued) {
        fail_initialization(manager_, instance, Status(StatusCode::ResourceExhausted, {}), false);
    }
    manager_->changed.notify_all();
    std::unique_lock<std::mutex> lock(manager_->mutex);
    manager_->changed.wait(lock, [&] {
        return instance->initialization.done || manager_->phase != PluginManagerPhase::Running;
    });
    if (instance->initialization.done) {
        if (!instance->initialization.result.ok()) {
            return instance->initialization.result;
        }
        return PluginInstance(instance);
    }
    return manager_->restart_required
               ? manager_->failure
               : Status(StatusCode::InvalidState, "Manager stopped during initialization");
}

}  // namespace rodaq::plugin
