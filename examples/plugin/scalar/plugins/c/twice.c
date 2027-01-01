#include <scalar/scale_plugin.h>
#include <plugin/plugin_error.h>

static int32_t apply(void * data, int32_t input, int64_t * result) {
  (void)data;
  *result = (int64_t)input * 2;
  return PLUGIN_OK;
}
const scalar_scale_ops_t scalar_scale_operations = {apply};
