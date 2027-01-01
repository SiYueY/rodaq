#include <media/calculator_plugin.h>
static int32_t add(void * data, int32_t a, int32_t b, int64_t * result) {
  (void)data;
  *result = (int64_t)a + b;
  return MEDIA_OK;
}
static int32_t sub(void * data, int32_t a, int32_t b, int64_t * result) {
  (void)data;
  *result = (int64_t)a - b;
  return MEDIA_OK;
}
static int32_t mul(void * data, int32_t a, int32_t b, int64_t * result) {
  (void)data;
  *result = (int64_t)a * b;
  return MEDIA_OK;
}
const media_calculator_ops_t media_calculator_operations = {add, sub, mul};
