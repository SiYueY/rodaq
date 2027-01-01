#include <demo/flow_plugin.h>
static int32_t run(void * data, demo_input_t * input, int64_t * result) {
  (void)data;
  return demo_input_compute(input, result);
}
const demo_flow_ops_t demo_flow_operations = {run};
