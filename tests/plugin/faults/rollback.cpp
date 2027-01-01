#include <plugin/plugin.hpp>
#include <scalar/scale.hpp>

// Test-process-only ELF interposition. Simulate a dependency that cannot be unloaded.
extern "C" __attribute__((visibility("default"))) int peas_engine_unload_plugin(void *, void *) {
  return 0;
}

int main(int argc, char ** argv) {
  if (argc != 2) {
    return 2;
  }
  plugin::PluginManager manager(argv[1]);
  manager.register_interface<scalar::Scale>();
  manager.activate("scalar_cpp");
  auto existing = manager.create<scalar::Scale>("scalar_cpp");
  try {
    manager.activate("unload_parent");
    return 1;
  } catch (const plugin::PluginError & error) {
    if (error.plugin_id() != "unload_parent" ||
        std::string(error.what()).find("unload_parent -> unload_failure") == std::string::npos ||
        error.code() != PLUGIN_LOAD || !error.cleanup_only() ||
        std::string(error.what()).find("rollback: scalar_c") == std::string::npos) {
      return 1;
    }
  }
  for (const auto & candidate : manager.get_plugins()) {
    if (candidate.active != (candidate.plugin_id == "scalar_cpp")) {
      return 1;
    }
  }
  if (existing.apply(7) != 14) {
    return 1;
  }
  try {
    manager.deactivate("scalar_cpp");
    return 1;
  } catch (const plugin::PluginError & error) {
    if (error.code() != PLUGIN_FAILED || !error.cleanup_only()) {
      return 1;
    }
  }
  try {
    manager.activate("scalar_c");
  } catch (const plugin::PluginError & error) {
    return error.code() == PLUGIN_BUSY ? 0 : 1;
  }
  return 1;
}
