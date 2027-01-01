#include <plugin/plugin.h>
#include <demo/flow_contract.h>
#include <demo/math_contract.h>
#include <scalar/scale_contract.h>
#include <stdlib.h>

static void check(int32_t status) {
  if (status) {
    exit(EXIT_FAILURE);
  }
}

int main(int argc, char ** argv) {
  if (argc != 2) {
    return 2;
  }
  const char * dir = argv[1];
  plugin_manager_handle_t * manager = NULL;
  check(plugin_manager_create(&dir, 1, 1, &manager, NULL, 0));
  check(plugin_register_interface(manager, demo_flow_descriptor()));
  check(plugin_register_interface(manager, demo_math_descriptor()));
  check(plugin_register_interface(manager, scalar_scale_descriptor()));
  check(plugin_activate(manager, "flow_fixed"));
  void * scaler = NULL;
  check(plugin_acquire(manager, "scalar_c", scalar_scale_descriptor(), 0, &scaler));
  const void * raw = NULL;
  check(demo_flow_query(1, 0, 2, sizeof(demo_flow_ops_t), &raw));
  const demo_flow_ops_t * ops = raw;
  const char * consumers[] = {"flow_c", "flow_cpp", "flow_python", "flow_fixed"};
  const char * providers[] = {"error_math_c", "error_math_cpp", "error_math_python"};
  const int32_t expected[] = {
      PLUGIN_RANGE, PLUGIN_UNSUPPORTED, PLUGIN_EXCEPTION, PLUGIN_OK, PLUGIN_RANGE};
  for (size_t i = 0; i < 4; ++i) {
    void * consumer = NULL;
    check(plugin_activate(manager, consumers[i]));
    check(plugin_acquire(manager, consumers[i], demo_flow_descriptor(), 0, &consumer));
    for (size_t j = 0; j < 3; ++j) {
      void * math = NULL;
      check(plugin_activate(manager, providers[j]));
      check(plugin_acquire(manager, providers[j], demo_math_descriptor(), 0, &math));
      demo_input_t * input = demo_input_new(math, scaler);
      for (size_t k = 0; k < 5; ++k) {
        int64_t result = 777;
        if (ops->run(consumer, input, &result) != expected[k] ||
            result != (expected[k] ? 777 : 0)) {
          return 1;
        }
      }
      demo_input_release(input);
      plugin_release(math);
    }
    plugin_release(consumer);
  }
  plugin_release(scaler);
  plugin_manager_destroy(manager);
  return 0;
}
