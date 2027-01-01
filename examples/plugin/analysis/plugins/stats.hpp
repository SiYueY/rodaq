#ifndef ANALYSIS_STATS_HPP_
#define ANALYSIS_STATS_HPP_
#include <analysis/views.hpp>
#include <plugin/plugin_error.hpp>
#include <algorithm>
class Statistics {
public:
  int64_t identity(int32_t value) const { return value; }
  int64_t negative(int32_t value) const { return -static_cast<int64_t>(value); }
  int64_t increment(int32_t value) const { return static_cast<int64_t>(value) + 1; }
  int64_t decrement(int32_t value) const { return static_cast<int64_t>(value) - 1; }
  int64_t square(int32_t value) const { return static_cast<int64_t>(value) * value; }
  analysis::Bounds bounds(analysis::Samples samples) const {
    if (!samples.count()) {
      throw plugin::PluginError(PLUGIN_INVALID, "Empty input");
    }
    auto low = samples.at(0);
    auto high = low;
    for (uint32_t i = 1; i < samples.count(); ++i) {
      low = std::min(low, samples.at(i));
      high = std::max(high, samples.at(i));
    }
    return {low, high};
  }
};
#endif
