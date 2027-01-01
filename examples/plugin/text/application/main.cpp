#include <plugin/plugin.hpp>
#include <text/formatter.hpp>
#include <iostream>

int main(int argc, char ** argv) {
  if (argc != 2) {
    return 2;
  }
  try {
    plugin::PluginManager manager(argv[1], true);
    manager.register_interface<text::Formatter>();
    for (const std::string language : {"c", "cpp", "python"}) {
      for (int minor : {0, 1}) {
        const auto id = "format_" + language + "_" + std::to_string(minor);
        manager.activate(id);
        {
          auto formatter = manager.create<text::Formatter>(id);
          if (formatter.upper("héllo训练") != "HéLLO训练" || !formatter.upper("").empty()) {
            return 1;
          }
          try {
            formatter.upper("\xff");
            return 1;
          } catch (const plugin::PluginError & error) {
            if (error.code() != PLUGIN_INVALID) {
              throw;
            }
          }
          try {
            if (formatter.lower("AbC") != "abc" || !minor) {
              return 1;
            }
          } catch (const plugin::PluginError & error) {
            if (minor || error.code() != PLUGIN_UNSUPPORTED) {
              throw;
            }
          }
        }
        manager.deactivate(id);
        if (!manager.is_drained(id)) {
          return 1;
        }
        std::cout << id << '\n';
      }
    }
  } catch (const std::exception & error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
