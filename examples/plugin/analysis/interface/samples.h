#ifndef ANALYSIS_SAMPLES_H_
#define ANALYSIS_SAMPLES_H_
#include <analysis/visibility.h>
#include <glib-object.h>
ANALYSIS_PUBLIC G_DECLARE_FINAL_TYPE(AnalysisSamples, analysis_samples, ANALYSIS, SAMPLES, GObject)
ANALYSIS_PUBLIC guint32 analysis_samples_count(AnalysisSamples * samples);
ANALYSIS_PUBLIC gint32 analysis_samples_at(AnalysisSamples * samples, guint32 index);
#endif
