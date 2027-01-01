#include <plugin/plugin_registration.h>
#include "counter_interface.h"
#include "contract.h"
#include <stdlib.h>
static void * create(void) { return calloc(1, sizeof(int32_t)); }
static int32_t next(void * object) {
  int32_t * state = plugin_get_instance_data(object);
  counter_enter();
  return ++*state;
}
static void destroy(void * data) {
  free(data);
  counter_destroyed();
}
static void install(void * table, void * context) {
  (void)context;
  TestCounterInterface * methods = table;
  methods->next = next;
}
void plugin_attach(void * module) {
  plugin_register_extension(module, test_counter_get_type(), install, create, destroy, 0);
}
