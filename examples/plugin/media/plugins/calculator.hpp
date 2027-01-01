#ifndef EXAMPLE_CALCULATOR_HPP_
#define EXAMPLE_CALCULATOR_HPP_
#include <cstdint>
class Calculator {
public:
  int64_t add(int32_t a, int32_t b) const { return static_cast<int64_t>(a) + b; }
  int64_t sub(int32_t a, int32_t b) const { return static_cast<int64_t>(a) - b; }
  int64_t mul(int32_t a, int32_t b) const { return static_cast<int64_t>(a) * b; }
};
#endif
