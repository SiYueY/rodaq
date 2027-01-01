#ifndef PLUGIN_PLUGIN_MANAGER_HPP_
#define PLUGIN_PLUGIN_MANAGER_HPP_

#include <plugin/plugin_error.hpp>
#include <plugin/plugin_interface.h>
#include <plugin/plugin_manager.h>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace plugin {
/// Owned snapshot. Enumeration does not imply that a plugin can be activated.
struct PluginInfo {
  std::string plugin_id;
  std::string name;
  std::string description;
  std::string version;
  std::string interface_id;
  std::optional<uint32_t> interface_major;
  std::optional<uint32_t> interface_minor;
  std::string language;
  std::vector<std::string> dependencies;
  bool active = false;
  bool metadata_valid = false;
};

/// Owner-thread control interface. Failures throw PluginError. Keep the last
/// reference to each handle on this thread until workers and callbacks finish.
/// Destroying the final manager reference on a worker terminates the process.
class PluginManager {
public:
  /// Search one trusted directory. Python is opt-in per manager.
  explicit PluginManager(const std::filesystem::path & directory, bool enable_python = false)
  : PluginManager(std::vector<std::filesystem::path>{directory}, enable_python) {}

  /// Register ordered search paths once. Duplicate canonical paths are ignored.
  explicit PluginManager(
      const std::vector<std::filesystem::path> & directories, bool enable_python = false) {
    if (directories.size() > UINT32_MAX) {
      throw PluginError(PLUGIN_RANGE, "Too many directories");
    }
    std::vector<const char *> paths;
    for (const auto & path : directories) {
      check_string(path.native());
      paths.push_back(path.c_str());
    }
    plugin_manager_handle_t * raw = nullptr;
    char error[512]{};
    const auto status = plugin_manager_create(
        paths.data(), static_cast<uint32_t>(paths.size()), enable_python, &raw, error,
        sizeof(error));
    if (status) {
      throw PluginError(status, error, "create");
    }
    manager_.reset(raw, plugin_manager_destroy);
  }

  PluginManager(const PluginManager &) = delete;
  PluginManager & operator=(const PluginManager &) = delete;
  PluginManager(PluginManager &&) = delete;
  PluginManager & operator=(PluginManager &&) = delete;

  /// Register a process-lived descriptor. The first valid module ID passed to
  /// activate freezes registration, including a lookup that finds no plugin.
  /// Repeating the identical descriptor remains valid outside cleanup-only mode.
  template <typename T>
  void register_interface() {
    check(plugin_register_interface(manager_.get(), descriptor<T>()), "register");
  }

  /// Return an owning snapshot, including incomplete candidates. No instances
  /// are created. Later rescans and manager destruction do not invalidate it.
  std::vector<PluginInfo> get_plugins() const {
    Snapshot snapshot;
    const auto status = plugin_visit(manager_.get(), collect, &snapshot);
    if (snapshot.failure) {
      std::rethrow_exception(snapshot.failure);
    }
    check(status, "visit");
    return std::move(snapshot.plugins);
  }

  /// Discover additional modules in the configured paths.
  void rescan() { check(plugin_rescan(manager_.get()), "rescan"); }
  /// Validate dependencies and commit admission. On failure inspect cleanup_only().
  void activate(const std::string & id) {
    check_string(id);
    check(plugin_activate(manager_.get(), id.c_str()), "activate", id);
  }

  /// Stop new bindings to this module and fixed dependants. Existing objects
  /// remain valid. Release them on the owner thread before reactivating.
  void deactivate(const std::string & id) {
    check_string(id);
    check(plugin_deactivate(manager_.get(), id.c_str()), "deactivate", id);
  }

  /// Return a fresh owned T. minimum_minor applies to this binding only.
  template <typename T>
  T create(const std::string & id, uint32_t minimum_minor = 0) {
    static_assert(!T::is_shared, "Shared interfaces require get_shared()");
    return bind<T>(id, minimum_minor);
  }

  /// Own a reference to this manager's shared T for the current activation.
  template <typename T>
  T get_shared(const std::string & id, uint32_t minimum_minor = 0) {
    static_assert(T::is_shared, "Independent interfaces require create()");
    return bind<T>(id, minimum_minor);
  }

  /// A failed query throws. False means loaded or still holding instances.
  bool is_drained(const std::string & id) const {
    check_string(id);
    uint32_t result = 0;
    check(plugin_is_drained(manager_.get(), id.c_str(), &result), "drain", id);
    return result != 0;
  }

private:
  struct Snapshot {
    std::vector<PluginInfo> plugins;
    std::exception_ptr failure;
  };
  static int32_t collect(const plugin_info_view_t * view, void * context) noexcept {
    auto & snapshot = *static_cast<Snapshot *>(context);
    try {
      PluginInfo info;
      info.plugin_id = view->plugin_id;
      info.name = view->name;
      info.description = view->description;
      info.version = view->version;
      info.interface_id = view->interface_id;
      info.language = view->language;
      if (view->versions_valid) {
        info.interface_major = view->interface_major;
        info.interface_minor = view->interface_minor;
      }
      for (uint32_t i = 0; i < view->dependency_count; ++i) {
        info.dependencies.emplace_back(view->dependencies[i]);
      }
      info.active = view->active != 0;
      info.metadata_valid = view->metadata_valid != 0;
      snapshot.plugins.push_back(std::move(info));
      return PLUGIN_OK;
    } catch (...) {
      snapshot.failure = std::current_exception();
      return PLUGIN_EXCEPTION;
    }
  }

  static void check_string(const std::string & value) {
    if (value.find('\0') != std::string::npos) {
      throw PluginError(PLUGIN_INVALID, "Embedded NUL");
    }
  }

  void check(int32_t status, const char * operation, const std::string & id = {}) const {
    if (!status) {
      return;
    }
    const auto * error = plugin_last_error(manager_.get());
    if (error && error->code == status) {
      throw PluginError(
          status, error->message, error->operation, error->plugin_id, error->interface_id,
          error->cleanup_only != 0);
    }
    throw PluginError(status, "Control call rejected", operation, id);
  }

  template <typename T>
  static const plugin_interface_t * descriptor() {
    const auto * value = T::get_descriptor();
    if (!value || value->size != sizeof(plugin_interface_t) ||
        value->major_version != T::major_version || !value->interface_id) {
      throw PluginError(PLUGIN_ABI, "Incompatible interface library");
    }
    if (std::strcmp(value->interface_id, T::interface_id) != 0 || value->shared != T::is_shared) {
      throw PluginError(PLUGIN_CONTRACT, "Interface identity or policy mismatch");
    }
    return value;
  }

  template <typename T>
  T bind(const std::string & id, uint32_t required) {
    check_string(id);
    if (required > T::minor_version) {
      throw PluginError(PLUGIN_ABI, "Minimum exceeds compiled contract", "bind", id);
    }
    void * raw = nullptr;
    check(plugin_acquire(manager_.get(), id.c_str(), descriptor<T>(), required, &raw), "bind", id);
    // Keep the engine alive through finalization, including constructor failures.
    std::shared_ptr<void> instance(raw, [owner = manager_](void * object) mutable noexcept {
      plugin_release(object);
      owner.reset();
    });
    return T(std::move(instance));
  }

  std::shared_ptr<plugin_manager_handle_t> manager_;
};
}  // namespace plugin

#endif  // PLUGIN_PLUGIN_MANAGER_HPP_
