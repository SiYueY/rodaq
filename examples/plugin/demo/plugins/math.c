#include <demo/math_plugin.h>
static int32_t add(void * data, int32_t a, int32_t b, int64_t * result) {
  (void)data;
  *result = (int64_t)a + b;
  return 0;
}
const demo_math_ops_t demo_math_operations = {add};
