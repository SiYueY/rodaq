#include <plugin/plugin.hpp>
#include <scalar/scale.hpp>
#include <iostream>
#include <string_view>

int main(int argc, char ** argv) {
  const bool python = argc == 4 && std::string_view(argv[3]) == "--python";
  if (argc != 3 && !python) {
    std::cerr << "Usage: scalar_example DIRECTORY ID [--python]\n";
    return 2;
  }
  try {
    plugin::PluginManager manager(argv[1], python);
    manager.register_interface<scalar::Scale>();
    manager.activate(argv[2]);
    auto scale = manager.create<scalar::Scale>(argv[2]);
    if (scale.same_instance(manager.create<scalar::Scale>(argv[2])) ||
        scale.apply(INT32_MIN) != -4294967296LL || scale.apply(0) != 0) {
      return 1;
    }
    std::cout << scale.apply(21) << '\n';
  } catch (const std::exception & e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
