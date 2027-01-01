#ifndef ANALYSIS_VIEWS_HPP_
#define ANALYSIS_VIEWS_HPP_
#include <analysis/statistics.h>
namespace analysis {
struct Bounds {
  int64_t minimum;
  int64_t maximum;
};
class Samples {
public:
  explicit Samples(analysis_samples_t * samples) : samples_(samples) {}
  uint32_t count() const { return analysis_samples_count(samples_); }
  int32_t at(uint32_t i) const { return analysis_samples_at(samples_, i); }

private:
  analysis_samples_t * samples_;
};
}  // namespace analysis
#endif
