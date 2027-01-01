#include <media/calculator_plugin.h>
static int32_t failure(void * state, int32_t a, int32_t b, int64_t * result) {
  (void)state;
  (void)b;
  *result = 42;
  return a;
}
const media_calculator_ops_t media_calculator_operations = {failure, failure, failure};
