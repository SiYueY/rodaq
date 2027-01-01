#include "contract.h"
#include <plugin/plugin.h>
#include <stddef.h>

#if UINTPTR_MAX == UINT64_MAX
_Static_assert(sizeof(plugin_interface_t) == 40, "interface ABI");
_Static_assert(offsetof(plugin_interface_t, validate_instance) == 32, "validator offset");
_Static_assert(sizeof(plugin_error_info_t) == 48, "error ABI");
_Static_assert(offsetof(plugin_error_info_t, message) == 40, "message offset");
_Static_assert(sizeof(plugin_info_view_t) == 96, "metadata ABI");
_Static_assert(offsetof(plugin_info_view_t, dependencies) == 72, "dependencies offset");
#endif
#include "counter_interface.h"

G_DEFINE_INTERFACE(TestCounter, test_counter, G_TYPE_OBJECT)
static void test_counter_default_init(TestCounterInterface * table) { (void)table; }

static uintptr_t counter_type(void) { return test_counter_get_type(); }
static int32_t valid(void * object, uint32_t minor) {
  return minor == 0 && TEST_IS_COUNTER(object) && TEST_COUNTER_GET_IFACE(object)->next;
}
const plugin_interface_t * counter_contract(void) {
  static const plugin_interface_t descriptor = {
      sizeof(plugin_interface_t), 1, 0, 0, "test.Counter", counter_type, valid};
  return &descriptor;
}
int32_t counter_next(void * object) { return TEST_COUNTER_GET_IFACE(object)->next(object); }

#include <stdatomic.h>
#include <threads.h>
static atomic_int gate;
static atomic_int destructions;
void counter_pause(void) { atomic_store(&gate, 1); }
void counter_enter(void) {
  int expected = 1;
  if (atomic_compare_exchange_strong(&gate, &expected, 2)) {
    while (atomic_load(&gate) == 2) {
      thrd_yield();
    }
  }
}
int counter_entered(void) { return atomic_load(&gate) == 2; }
void counter_resume(void) { atomic_store(&gate, 0); }
void counter_destroyed(void) { atomic_fetch_add(&destructions, 1); }
int counter_destructions(void) { return atomic_load(&destructions); }
