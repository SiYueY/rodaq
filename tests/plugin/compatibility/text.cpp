#include <plugin/plugin.hpp>
#include <text/formatter.hpp>
#include <iostream>

int main(int argc, char ** argv) {
  if (argc != 3) {
    return 2;
  }
  plugin::PluginManager manager(argv[1], true);
  manager.register_interface<text::Formatter>();
  try {
    manager.activate(argv[2]);
    auto formatter = manager.create<text::Formatter>(argv[2]);
    std::cout << formatter.upper("abc") << '\n';
    std::cout << formatter.lower("ABC") << '\n';
  } catch (const plugin::PluginError & error) {
    if (error.code() == PLUGIN_ABI && error.operation() == "activate") {
      std::cout << "rejected\n";
    } else if (error.code() == PLUGIN_UNSUPPORTED) {
      std::cout << "unsupported\n";
    } else if (error.code() == PLUGIN_FAILED) {
      std::cout << "failed\n";
    } else {
      throw;
    }
  }
}
