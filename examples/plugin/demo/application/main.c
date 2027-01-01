#include <plugin/plugin.h>
#include <demo/flow_contract.h>
#include <demo/math_contract.h>
#include <scalar/scale_contract.h>
#include <stdio.h>
#include <string.h>

static int32_t bind(
    plugin_manager_handle_t * manager, const char * id, const plugin_interface_t * contract,
    void ** out) {
  int32_t status = plugin_activate(manager, id);
  return status ? status : plugin_acquire(manager, id, contract, 0, out);
}

static int32_t register_role(
    plugin_manager_handle_t * manager, const plugin_interface_t * role, const char * id,
    uint32_t shared) {
  if (!role || role->size != sizeof(*role) || role->major_version != 1 || !role->interface_id ||
      strcmp(id, role->interface_id) || role->shared != shared) {
    return PLUGIN_ABI;
  }
  return plugin_register_interface(manager, role);
}

static int32_t exercise(plugin_manager_handle_t * manager) {
  const plugin_interface_t * math = demo_math_descriptor();
  const plugin_interface_t * flow = demo_flow_descriptor();
  const plugin_interface_t * scale = scalar_scale_descriptor();
  int32_t status = register_role(manager, math, "com.example.demo.Math", 1);
  if (status) {
    return status;
  }
  status = register_role(manager, flow, "com.example.demo.Flow", 0);
  if (status) {
    return status;
  }
  status = register_role(manager, scale, "com.example.scalar.Scale", 0);
  if (status) {
    return status;
  }
  const void * table = NULL;
  status = demo_flow_query(1, 0, 2, sizeof(demo_flow_ops_t), &table);
  if (status) {
    return status;
  }
  const demo_flow_ops_t * ops = table;
  const char * providers[] = {"math_c", "math_cpp", "math_python"};
  const char * consumers[] = {"flow_c", "flow_cpp", "flow_python", "flow_fixed"};
  const int64_t expected[] = {111, 124, 105};
  void * scaler = NULL;
  status = plugin_activate(manager, "flow_fixed");
  if (status) {
    return status;
  }
  status = plugin_acquire(manager, "scalar_c", scale, 0, &scaler);
  for (size_t row = 0; !status && row < 4; ++row) {
    void * consumer = NULL;
    status = bind(manager, consumers[row], flow, &consumer);
    for (size_t col = 0; !status && col < 3; ++col) {
      void * provider = NULL;
      status = bind(manager, providers[col], math, &provider);
      if (status) {
        break;
      }
      demo_input_t * input = demo_input_new(provider, scaler);
      int64_t result = 0;
      status = input ? ops->run(consumer, input, &result) : PLUGIN_CONTRACT;
      if (input) {
        demo_input_release(input);
      }
      plugin_release(provider);
      if (!status && result != expected[col]) {
        status = PLUGIN_FAILED;
      }
      if (!status) {
        printf("%s %s %lld\n", consumers[row], providers[col], (long long)result);
      }
    }
    plugin_release(consumer);
  }
  plugin_release(scaler);
  if (status) {
    return status;
  }
  status = plugin_deactivate(manager, "math_c");
  if (status) {
    return status;
  }
  void * closed = NULL;
  status = plugin_acquire(manager, "flow_fixed", flow, 0, &closed);
  plugin_release(closed);
  return status == PLUGIN_CLOSED ? PLUGIN_OK : PLUGIN_FAILED;
}

int main(int argc, char ** argv) {
  if (argc != 2) {
    return 2;
  }
  char diagnostic[512] = {0};
  const char * directories[] = {argv[1]};
  plugin_manager_handle_t * manager = NULL;
  int32_t status =
      plugin_manager_create(directories, 1, 1, &manager, diagnostic, sizeof(diagnostic));
  if (!status) {
    status = exercise(manager);
    const plugin_error_info_t * error = plugin_last_error(manager);
    if (status && error) {
      snprintf(diagnostic, sizeof(diagnostic), "%s", error->message);
    }
    plugin_manager_destroy(manager);
  }
  if (status) {
    fprintf(stderr, "Operation failed [%d] %s\n", status, diagnostic);
    return 1;
  }
  return 0;
}
