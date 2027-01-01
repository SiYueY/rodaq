#include <demo/math_plugin.h>
#include <plugin/plugin_error.h>
#include <stdlib.h>
void * demo_math_create(void) { return calloc(1, sizeof(unsigned)); }
void demo_math_destroy(void * data) { free(data); }
static int32_t evaluate(void * data, int32_t left, int32_t right, int64_t * out) {
  (void)left;
  (void)right;
  const int32_t errors[] = {PLUGIN_RANGE, PLUGIN_UNSUPPORTED, 999, PLUGIN_OK, PLUGIN_OK};
  unsigned index = (*(unsigned *)data)++ % 5;
  *out = index == 4 ? INT64_MAX : -100;
  return errors[index];
}

const demo_math_ops_t demo_math_operations = {evaluate};
