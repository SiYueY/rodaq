#include <plugin/plugin.hpp>
#include <analysis/statistics.hpp>
#include <iostream>

int main(int argc, char ** argv) {
  if (argc != 2) {
    return 2;
  }
  try {
    plugin::PluginManager manager(argv[1], true);
    manager.register_interface<analysis::Statistics>();
    const int32_t data[] = {7, 2, 9};
    std::shared_ptr<analysis_samples_t> input(
        analysis_samples_new(data, 3), analysis_samples_release);
    std::shared_ptr<analysis_samples_t> empty(
        analysis_samples_new(nullptr, 0), analysis_samples_release);
    for (const auto * id : {"stats_c", "stats_cpp", "stats_python"}) {
      manager.activate(id);
      auto statistics = manager.create<analysis::Statistics>(id);
      const auto result = statistics.bounds(input.get());
      if (result.minimum != 2 || result.maximum != 9 || statistics.identity(5) != 5 ||
          statistics.negative(5) != -5 || statistics.increment(5) != 6 ||
          statistics.decrement(5) != 4 || statistics.square(5) != 25) {
        return 1;
      }
      try {
        statistics.bounds(empty.get());
        return 1;
      } catch (const plugin::PluginError & error) {
        if (error.code() != PLUGIN_INVALID) {
          throw;
        }
      }
      std::cout << id << " " << result.minimum << " " << result.maximum << '\n';
    }
  } catch (const std::exception & error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
