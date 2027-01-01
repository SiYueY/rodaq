#include <plugin/plugin.hpp>
#include <scalar/scale.hpp>
#include <iostream>

int main(int argc, char ** argv) {
  if (argc != 2) {
    return 2;
  }
  plugin::PluginManager manager(argv[1], true);
  manager.register_interface<scalar::Scale>();
  for (const auto * id : {"scalar_c", "scalar_cpp", "scalar_python"}) {
    manager.activate(id);
    auto scale = manager.create<scalar::Scale>(id);
    for (int code : {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, -1}) {
      try {
        scale.apply(code);
        return 1;
      } catch (const plugin::PluginError & error) {
        if (error.code() != (code > 0 && code <= 6 ? code : 5)) {
          return 1;
        }
        if (code == 1) {
          std::cout << error.code() << '\n';
        }
      }
    }
  }
}
