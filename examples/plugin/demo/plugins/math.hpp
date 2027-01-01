#ifndef DEMO_MATH_AUTHOR_HPP_
#define DEMO_MATH_AUTHOR_HPP_
#include <cstdint>
#include <plugin/plugin_error.hpp>
class Math {
public:
  int64_t evaluate(int32_t a, int32_t b) const { return static_cast<int64_t>(a) * b; }
};
#endif
