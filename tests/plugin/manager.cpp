#include <plugin/plugin.hpp>
#include "contract.h"
#include <libpeas.h>
#include <dlfcn.h>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <future>
#include <fstream>
#include <iostream>
#include <string_view>
#include <thread>
#include <type_traits>

namespace {
enum class Fault { None, DropExisting, PartialCascade };
Fault fault = Fault::None;
thread_local unsigned lookups = 0;
}  // namespace

// Interpose only in the test executable. Exercise changes to libpeas state
// during a real rollback without adding fault hooks to the public library.
extern "C" G_MODULE_EXPORT PeasPluginInfo * peas_engine_get_plugin_info(
    PeasEngine * engine, const char * id) {
  static const auto lookup = reinterpret_cast<decltype(&peas_engine_get_plugin_info)>(
      dlsym(RTLD_NEXT, "peas_engine_get_plugin_info"));
  if (!lookup) {
    std::terminate();
  }
  ++lookups;
  return lookup(engine, id);
}

extern "C" G_MODULE_EXPORT gboolean
peas_engine_unload_plugin(PeasEngine * engine, PeasPluginInfo * info) {
  const auto unload = reinterpret_cast<decltype(&peas_engine_unload_plugin)>(
      dlsym(RTLD_NEXT, "peas_engine_unload_plugin"));
  if (!unload) {
    std::terminate();
  }
  if (std::string_view(peas_plugin_info_get_module_name(info)) == "dependency") {
    if (fault == Fault::DropExisting) {
      unload(engine, peas_engine_get_plugin_info(engine, "existing"));
    } else if (fault == Fault::PartialCascade) {
      unload(engine, peas_engine_get_plugin_info(engine, "dependent"));
      return FALSE;
    }
  }
  return unload(engine, info);
}

namespace {
namespace fs = std::filesystem;
static_assert(!std::is_copy_constructible_v<plugin::PluginManager>);
static_assert(!std::is_copy_assignable_v<plugin::PluginManager>);
static_assert(
    sizeof(void *) != 8 ||
    (sizeof(plugin_interface_t) == 40 && offsetof(plugin_interface_t, validate_instance) == 32));

void require(bool ok, const char * message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

void manifest(const fs::path & dir, const std::string & id, const std::string & deps = "") {
  std::ofstream file(dir / (id + ".plugin"));
  file << "[Plugin]\nModule=" << id << "\nName=" << id
       << "\nX-Language=native\nX-Platform=1\n"
          "X-Contract=test.Counter\nX-Major=1\nX-Minor=0\n";
  if (!deps.empty()) {
    file << "Depends=" << deps << ";\n";
  }
  require(file.good(), "Cannot write fixture");
}

class Counter {
public:
  static constexpr bool is_shared = false;
  static constexpr uint32_t major_version = 1;
  static constexpr uint32_t minor_version = 0;
  static constexpr const char * interface_id = "test.Counter";
  static const plugin_interface_t * get_descriptor() { return counter_contract(); }
  explicit Counter(std::shared_ptr<void> object) : object_(std::move(object)) {}
  int32_t next() const { return counter_next(object_.get()); }

private:
  std::shared_ptr<void> object_;
};
template <typename Call>
void expect(int32_t code, Call call) {
  try {
    call();
  } catch (const plugin::PluginError & error) {
    if (error.code() != code) {
      throw;
    }
    return;
  }
  throw std::runtime_error("Expected rejection");
}

void unload_failure(const fs::path & dir, const fs::path & module, bool cascade) {
  for (const std::string id : {"existing", "dependency", "dependent"}) {
    manifest(dir, id, id == "dependent" ? "dependency" : "");
    fs::copy_file(module, dir / ("lib" + id + ".so"), fs::copy_options::overwrite_existing);
  }
  manifest(dir, "broken", "existing;dependency");
  std::optional<plugin::PluginError> saved;
  {
    plugin::PluginManager manager(dir);
    manager.register_interface<Counter>();
    manager.activate("existing");
    auto handle = manager.create<Counter>("existing");
    if (cascade) {
      manager.activate("dependent");
    }
    fault = cascade ? Fault::PartialCascade : Fault::DropExisting;
    try {
      if (cascade) {
        manager.deactivate("dependency");
      } else {
        manager.activate("broken");
      }
    } catch (const plugin::PluginError & error) {
      saved.emplace(error);
    }
    fault = Fault::None;
    require(saved && saved->cleanup_only(), "Missing cleanup restriction");
    require(handle.next() == 1, "Existing handle invalidated");
    expect(PLUGIN_BUSY, [&] { manager.activate("existing"); });
    for (const auto & info : manager.get_plugins()) {
      require(info.active == (cascade && info.plugin_id == "existing"), "Wrong active snapshot");
    }
    manager.deactivate("dependency");
  }
  require(saved->code() == (cascade ? PLUGIN_FAILED : PLUGIN_LOAD), "Primary failure lost");
  const std::string diagnostic(saved->what());
  require(
      diagnostic.find(cascade ? "dependency" : "rollback: existing") != std::string::npos,
      "Missing rollback cause after manager destruction");
}

void graph(const fs::path & dir, const fs::path & module, bool reverse) {
  for (int i = 0; i <= 65; ++i) {
    const auto id = "z" + std::to_string(i);
    std::string deps;
    if (i == 0) {
      deps = reverse ? "z1;z63" : "z63;z1";
    } else if (i < 65) {
      deps = "z" + std::to_string(i + 1);
    }
    manifest(dir, id, deps);
    fs::copy_file(module, dir / ("lib" + id + ".so"), fs::copy_options::overwrite_existing);
  }
  plugin::PluginManager manager(dir);
  manager.register_interface<Counter>();
  try {
    manager.activate("z0");
    throw std::runtime_error("Overlong path accepted");
  } catch (const plugin::PluginError & error) {
    const std::string_view message(error.what());
    require(
        error.code() == PLUGIN_DEPTH && error.interface_id().empty() &&
            message.find("z0 -> z1 -> z2") != std::string_view::npos &&
            message.find("z62 -> z63 -> z64 -> z65") != std::string_view::npos,
        "Wrong incoming edge or cached suffix");
  }
  for (const auto & info : manager.get_plugins()) {
    require(!info.active, "Partial graph activation");
  }
  manager.activate("z1");
  require(lookups > 0, "Lookup probe was not interposed");
  manager.rescan();
  lookups = 0;
  manager.deactivate("z65");
  manager.deactivate("z65");
  require(!lookups, "Repeated engine lookup during deactivation");
  require(manager.is_drained("z1"), "Dependent still active");
  manager.activate("z63");
  manager.activate("z0");
  require(manager.create<Counter>("z0").next() == 1, "Graph not committed");
}

void test_control(const fs::path & dir) {
  const char * path = dir.c_str();
  plugin_manager_handle_t * manager = nullptr;
  require(plugin_manager_create(&path, 1, 0, &manager, nullptr, 0) == 0, "Manager failed");
  auto contract = *counter_contract();
  --contract.size;
  require(plugin_register_interface(manager, &contract) == PLUGIN_ABI, "Bad bytes");
  require(plugin_activate(manager, "invalid-id") == PLUGIN_INVALID, "Invalid ID");
  require(plugin_register_interface(manager, counter_contract()) == 0, "Register");
  contract = *counter_contract();
  contract.shared = 1;
  require(plugin_register_interface(manager, &contract) == PLUGIN_CONTRACT, "Policy conflict");
  require(
      plugin_visit(
          manager,
          [](const plugin_info_view_t *, void * data) -> int32_t {
            return plugin_rescan(static_cast<plugin_manager_handle_t *>(data));
          },
          manager) == PLUGIN_BUSY,
      "Nested visit");
  require(plugin_activate(manager, "unknown") == PLUGIN_MISSING, "Missing");
  require(plugin_activate(manager, "root") == PLUGIN_MISSING, "Nested dependency missing");
  const auto * missing = plugin_last_error(manager);
  require(
      missing && std::string_view(missing->plugin_id) == "root" && !*missing->interface_id &&
          std::string_view(missing->message).find("root -> branch -> absent") !=
              std::string_view::npos,
      "Incorrect C error attribution");
  const std::string long_id = "unavailable_" + std::string(3000, 'x') + "_tail";
  require(plugin_activate(manager, long_id.c_str()) == PLUGIN_MISSING, "Long missing ID");
  const auto * failure = plugin_last_error(manager);
  require(
      failure && long_id == failure->plugin_id &&
          std::string_view(failure->message).find("_tail") != std::string_view::npos,
      "Failure tail missing");
  require(plugin_register_interface(manager, counter_contract()) == 0, "Repeat registration");
  contract.interface_id = "other.Counter";
  require(
      plugin_register_interface(manager, &contract) == PLUGIN_BUSY,
      "Registration after activation");
  plugin_manager_destroy(manager);
}

void long_path(const fs::path & dir) {
  std::string dependency = "tail_declared_broken";
  manifest(dir, dependency);
  for (int i = 0; i < 60; ++i) {
    const auto id = "plugin_declared_dependency_number_" + std::to_string(i);
    manifest(dir, id, dependency);
    dependency = id;
  }
  manifest(dir, "start", dependency);
  plugin::PluginManager manager(dir);
  manager.register_interface<Counter>();
  try {
    manager.activate("start");
    throw std::runtime_error("Missing dependency was loaded");
  } catch (const plugin::PluginError & error) {
    require(error.code() == PLUGIN_LOAD && error.plugin_id() == "start", "Lost request identity");
    require(
        std::string_view(error.what()).find("tail_declared_broken (1.0)") != std::string_view::npos,
        "Lost failing dependency");
  }
}

Counter lifecycle(const fs::path & dir, const fs::path & module) {
  manifest(dir, "counter");
  manifest(dir, "cycle", "cycle");
  manifest(dir, "root", "branch");
  manifest(dir, "branch", "counter;absent");
  manifest(dir, "broken", "counter");
  fs::copy_file(module, dir / "libcounter.so", fs::copy_options::overwrite_existing);
  test_control(dir);
  const auto diagnostic = dir / "long_chain";
  fs::create_directories(diagnostic);
  long_path(diagnostic);
  plugin::PluginManager manager(dir);
  manager.register_interface<Counter>();
  manager.register_interface<Counter>();
  try {
    manager.activate("cycle");
    throw std::runtime_error("Cycle accepted");
  } catch (const plugin::PluginError & error) {
    require(
        error.code() == PLUGIN_CYCLE &&
            std::string_view(error.what()).find("cycle -> cycle") != std::string_view::npos,
        "Missing cycle endpoint");
  }
  expect(PLUGIN_LOAD, [&] { manager.activate("broken"); });
  require(manager.is_drained("counter"), "Rollback leaked a dependency");
  {
    plugin::PluginManager second(dir);
    second.register_interface<Counter>();
    second.activate("counter");
    manager.activate("counter");
    second.deactivate("counter");
    require(manager.create<Counter>("counter").next() == 1, "Manager scope");
  }
  manifest(dir, "missing_module", "counter");
  manager.rescan();
  manager.activate("counter");
  expect(PLUGIN_LOAD, [&] { manager.activate("missing_module"); });
  require(!manager.is_drained("counter"), "Existing dependency lost");
  for (int i = 0; i < 100; ++i) {
    manager.activate("counter");
    const auto before = counter_destructions();
    {
      auto first = manager.create<Counter>("counter");
      auto second = manager.create<Counter>("counter");
      require(first.next() == 1 && second.next() == 1, "State aliased");
      counter_pause();
      auto worker = std::async(std::launch::async, [&] {
        expect(PLUGIN_BUSY, [&] { manager.rescan(); });
        for (int n = 2; n < 500; ++n) {
          require(first.next() == n, "State changed");
        }
      });
      try {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!counter_entered()) {
          require(std::chrono::steady_clock::now() < deadline, "Worker did not enter");
          std::this_thread::yield();
        }
        manager.deactivate("counter");
        expect(PLUGIN_CLOSED, [&] { manager.create<Counter>("counter"); });
      } catch (...) {
        counter_resume();
        throw;
      }
      counter_resume();
      worker.get();
      expect(PLUGIN_CLOSED, [&] { manager.create<Counter>("counter"); });
      expect(PLUGIN_BUSY, [&] { manager.activate("counter"); });
      require(first.next() == 500 && !manager.is_drained("counter"), "Lost retained object");
    }
    require(counter_destructions() == before + 2, "Destroy count");
    require(manager.is_drained("counter"), "Stale reference");
  }
  manager.activate("counter");
  return manager.create<Counter>("counter");
}
}  // namespace
int main(int argc, char ** argv) {
  if (argc != 4) {
    return 2;
  }
  try {
    const fs::path directory(argv[2]);
    fs::create_directories(directory);
    const std::string scenario(argv[3]);
    // Each misuse is run in a dedicated process. Only reaching the terminate
    // handler after setup counts as rejection, not an arbitrary crash.
    if (scenario == "wrong_thread") {
      auto manager = std::make_unique<plugin::PluginManager>(directory);
      std::thread worker([&] {
        std::set_terminate([] { std::_Exit(EXIT_SUCCESS); });
        manager.reset();
      });
      worker.join();
      return 1;
    }
    if (scenario == "wrong_order") {
      auto outer = std::make_unique<plugin::EventLoop>();
      plugin::EventLoop inner;
      std::set_terminate([] { std::_Exit(EXIT_SUCCESS); });
      outer.reset();
      return 1;
    }
    if (scenario == "lifetime") {
      auto survivor = lifecycle(directory, argv[1]);
      require(survivor.next() == 1, "Handle outlived manager");
    } else {
      if (scenario == "rollback" || scenario == "cascade") {
        unload_failure(directory, argv[1], scenario == "cascade");
        return 0;
      }
      graph(directory, argv[1], scenario == "reverse");
    }
  } catch (const std::exception & error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
