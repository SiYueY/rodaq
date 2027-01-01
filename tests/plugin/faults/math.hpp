#ifndef TEST_MATH_HPP_
#define TEST_MATH_HPP_
#include <plugin/plugin_error.hpp>
class Math {
public:
  int64_t evaluate(int32_t, int32_t) {
    switch (count_++ % 5) {
      case 0:
        throw plugin::PluginError(PLUGIN_RANGE, "Range");
      case 1:
        throw plugin::PluginError(PLUGIN_UNSUPPORTED, "Unsupported");
      case 2:
        throw std::runtime_error("Foreign exception");
      case 4:
        return INT64_MAX;
      default:
        return -100;
    }
  }

private:
  unsigned count_ = 0;
};
#endif
