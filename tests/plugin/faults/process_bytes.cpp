#include <plugin/plugin.hpp>
#include <media/media.hpp>
#include <iostream>
int main(int argc, char ** argv) {
  if (argc != 2) {
    return 2;
  }
  try {
    plugin::PluginManager manager(argv[1]);
    manager.register_interface<media::DataProcessor>();
    manager.activate("sort_bytes");
    auto sorter = manager.create<media::DataProcessor>("sort_bytes", 1);
    auto input = media::packet({3, 0, 4});
    for (auto value : media::process(sorter, input.get())) {
      std::cout << static_cast<int>(value) << ' ';
    }
    std::cout << "sum=" << sorter.checksum(input.get()) << '\n';
  } catch (const plugin::PluginError & error) {
    if (error.code() != PLUGIN_MISSING) {
      throw;
    }
    std::cout << "missing\n";
    return 3;
  }
}
