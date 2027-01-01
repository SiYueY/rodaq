#ifndef ANALYSIS_STATISTICS_H_
#define ANALYSIS_STATISTICS_H_
#include <analysis/visibility.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct _AnalysisSamples analysis_samples_t;
ANALYSIS_PUBLIC analysis_samples_t * analysis_samples_new(const int32_t * data, uint32_t count);
ANALYSIS_PUBLIC uint32_t analysis_samples_count(analysis_samples_t * samples);
ANALYSIS_PUBLIC int32_t analysis_samples_at(analysis_samples_t * samples, uint32_t index);
ANALYSIS_PUBLIC void analysis_samples_release(analysis_samples_t * samples);

typedef struct analysis_statistics_ops {
  int32_t (*identity)(void * state, int32_t value, int64_t * out);
  int32_t (*negative)(void * state, int32_t value, int64_t * out);
  int32_t (*increment)(void * state, int32_t value, int64_t * out);
  int32_t (*decrement)(void * state, int32_t value, int64_t * out);
  int32_t (*square)(void * state, int32_t value, int64_t * out);
  int32_t (*bounds)(
      void * state, analysis_samples_t * samples, int64_t * minimum, int64_t * maximum);
} analysis_statistics_ops_t;
#ifdef __cplusplus
}
#endif
#endif
