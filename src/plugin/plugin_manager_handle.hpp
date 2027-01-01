#ifndef PLUGIN_SRC_PLUGIN_MANAGER_HANDLE_HPP_
#define PLUGIN_SRC_PLUGIN_MANAGER_HANDLE_HPP_
#include <plugin/plugin.h>
#include <plugin/plugin_interface.h>
#include <libpeas.h>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>

#include "plugin_manifest.hpp"

namespace plugin {
template <typename T>
using ObjectPtr = std::unique_ptr<T, decltype(&g_object_unref)>;
struct RegisteredInterface {
  const plugin_interface_t * contract;
  GType type;
  ObjectPtr<PeasExtensionSet> shared{nullptr, g_object_unref};
};
struct Module {
  ObjectPtr<PeasPluginInfo> info{nullptr, g_object_unref};
  bool committed = false;
  std::shared_ptr<std::atomic_uint> live = std::make_shared<std::atomic_uint>(0);
};
PluginManifest read_manifest(PeasPluginInfo * info) noexcept;
}  // namespace plugin

struct plugin_manager_handle {
  const std::thread::id owner = std::this_thread::get_id();
  plugin::ObjectPtr<PeasEngine> engine{peas_engine_new(), g_object_unref};
  std::unordered_map<std::string, plugin::RegisteredInterface> interfaces;
  std::unordered_map<std::string, plugin::Module> modules;
  std::set<std::filesystem::path> roots;
  // Immutable deployment. Never re-admit a mismatched cached PluginInfo.
  std::map<std::string, std::string> rejected;
  bool python = false;
  bool locked = false;
  bool busy = false;
  bool cleanup_only = false;
  plugin_error_info_t error{};
  char message[2048]{};
  std::string target;
  std::string interface_id;

  bool active(PeasPluginInfo * info) const;
  int32_t inspect(
      GObject * object, const plugin::RegisteredInterface & entry, plugin::Module & module,
      const plugin::PluginManifest & manifest);
  int32_t fail(int32_t code, const char * reason) noexcept;
  template <typename Function>
  int32_t control(
      const char * operation, const char * id, bool cleaning, Function action) noexcept {
    if (owner != std::this_thread::get_id() || busy) {
      return PLUGIN_BUSY;
    }
    busy = true;
    struct Reset {
      bool & flag;
      ~Reset() { flag = false; }
    } reset{busy};
    error = {sizeof(plugin_error_info_t),
             0,
             static_cast<uint32_t>(cleanup_only),
             "",
             "",
             operation,
             message};
    message[0] = '\0';
    target.clear();
    interface_id.clear();
    try {
      if (id) {
        target = id;
      }
      if (cleanup_only && !cleaning) {
        return fail(PLUGIN_BUSY, "Manager restricted to cleanup");
      }
      const int32_t status = action();
      if (status && !error.code) {
        return fail(status, "Operation rejected");
      }
      return status;
    } catch (...) {
      return fail(PLUGIN_EXCEPTION, "Exception during control operation");
    }
  }
};
#endif
