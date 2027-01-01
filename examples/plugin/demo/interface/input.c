#include "input.h"
#include <demo/flow.h>
#include <demo/math_contract.h>
#include <scalar/scale_contract.h>
#include <plugin/plugin_error.h>

struct _DemoInput {
  GObject parent;
  void * math;
  void * scale;
  const demo_math_ops_t * arithmetic;
  const scalar_scale_ops_t * scaling;
};
G_DEFINE_TYPE(DemoInput, demo_input, G_TYPE_OBJECT)
static void demo_input_class_init(DemoInputClass * type) { (void)type; }
static void demo_input_init(DemoInput * input) { (void)input; }
DemoInput * demo_input_new(void * math, void * scale) {
  const void * arithmetic = NULL;
  const void * scaling = NULL;
  if (!math || !scale || demo_math_query(1, 0, 1, sizeof(demo_math_ops_t), &arithmetic) ||
      scalar_scale_query(1, 0, 1, sizeof(scalar_scale_ops_t), &scaling)) {
    return NULL;
  }
  DemoInput * input = g_object_new(demo_input_get_type(), NULL);
  input->math = math;
  input->scale = scale;
  input->arithmetic = arithmetic;
  input->scaling = scaling;
  return input;
}
static int32_t service_error(int32_t status) {
  switch (status) {
    case PLUGIN_INVALID:
    case PLUGIN_RANGE:
    case PLUGIN_UNSUPPORTED:
      return status;
    default:
      return PLUGIN_EXCEPTION;
  }
}
int32_t demo_input_compute(DemoInput * input, int64_t * result) {
  if (!input || !input->math || !input->scale || !result) {
    return PLUGIN_INVALID;
  }
  int64_t base = 0;
  int64_t delta = 0;
  int32_t status = input->scaling->apply(input->scale, 50, &base);
  if (status) {
    return service_error(status);
  }
  status = input->arithmetic->evaluate(input->math, 8, 3, &delta);
  if (status) {
    return service_error(status);
  }
  int64_t sum = 0;
  if (__builtin_add_overflow(base, delta, &sum)) {
    return PLUGIN_RANGE;
  }
  *result = sum;
  return PLUGIN_OK;
}
void demo_input_release(DemoInput * input) {
  input->math = NULL;
  input->scale = NULL;
  g_object_unref(input);
}
