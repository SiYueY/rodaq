#include <plugin/plugin.hpp>
#include <media/calculator.hpp>
#include <iostream>
int main(int argc, char ** argv) {
  if (argc != 2) {
    return 2;
  }
  try {
    plugin::PluginManager manager(argv[1]);
    manager.register_interface<media::Calculator>();
    manager.activate("arithmetic");
    auto handle = manager.get_shared<media::Calculator>("arithmetic");
    std::cout << handle.add(7, 4) << '\n';
#if COMPILED_MINOR >= 1
    std::cout << handle.sub(7, 4) << '\n';
#endif
#if COMPILED_MINOR >= 2
    std::cout << handle.mul(7, 4) << '\n';
#endif
  } catch (const media::Error & error) {
    if (error.code() != MEDIA_UNSUPPORTED) {
      throw;
    }
    std::cout << "unsupported\n";
  } catch (const plugin::PluginError & error) {
    if (error.code() != PLUGIN_ABI || error.operation() != "activate") {
      throw;
    }
    std::cout << "rejected\n";
  }
}
