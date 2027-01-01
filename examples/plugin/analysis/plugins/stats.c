#include <analysis/statistics_plugin.h>
#include <plugin/plugin_error.h>
static int32_t identity(void * state, int32_t value, int64_t * out) {
  (void)state;
  *out = value;
  return PLUGIN_OK;
}
static int32_t negative(void * state, int32_t value, int64_t * out) {
  (void)state;
  *out = -(int64_t)value;
  return PLUGIN_OK;
}
static int32_t increment(void * state, int32_t value, int64_t * out) {
  (void)state;
  *out = (int64_t)value + 1;
  return PLUGIN_OK;
}
static int32_t decrement(void * state, int32_t value, int64_t * out) {
  (void)state;
  *out = (int64_t)value - 1;
  return PLUGIN_OK;
}
static int32_t square(void * state, int32_t value, int64_t * out) {
  (void)state;
  *out = (int64_t)value * value;
  return PLUGIN_OK;
}
static int32_t bounds(
    void * state, analysis_samples_t * samples, int64_t * minimum, int64_t * maximum) {
  (void)state;
  if (!analysis_samples_count(samples)) {
    return PLUGIN_INVALID;
  }
  *minimum = analysis_samples_at(samples, 0);
  *maximum = *minimum;
  for (uint32_t i = 1; i < analysis_samples_count(samples); ++i) {
    int32_t next = analysis_samples_at(samples, i);
    if (next < *minimum) {
      *minimum = next;
    }
    if (next > *maximum) {
      *maximum = next;
    }
  }
  return PLUGIN_OK;
}
const analysis_statistics_ops_t analysis_statistics_operations = {identity,  negative, increment,
                                                                  decrement, square,   bounds};
