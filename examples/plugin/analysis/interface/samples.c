#include "samples.h"
#include <analysis/statistics.h>

struct _AnalysisSamples {
  GObject parent;
  gint32 * values;
  guint32 count;
};
G_DEFINE_TYPE(AnalysisSamples, analysis_samples, G_TYPE_OBJECT)
static void finish(GObject * object) {
  g_free(ANALYSIS_SAMPLES(object)->values);
  G_OBJECT_CLASS(analysis_samples_parent_class)->finalize(object);
}
static void analysis_samples_class_init(AnalysisSamplesClass * cls) {
  G_OBJECT_CLASS(cls)->finalize = finish;
}
static void analysis_samples_init(AnalysisSamples * samples) { (void)samples; }
AnalysisSamples * analysis_samples_new(const int32_t * data, uint32_t count) {
  if (count && !data) {
    return NULL;
  }
  AnalysisSamples * samples = g_object_new(analysis_samples_get_type(), NULL);
  samples->values = g_memdup2(data, sizeof(int32_t) * count);
  samples->count = count;
  return samples;
}
uint32_t analysis_samples_count(AnalysisSamples * samples) { return samples->count; }
int32_t analysis_samples_at(AnalysisSamples * samples, uint32_t index) {
  return index < samples->count ? samples->values[index] : 0;
}
void analysis_samples_release(AnalysisSamples * samples) { g_object_unref(samples); }
