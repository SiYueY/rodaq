#ifndef TEST_COUNTER_INTERFACE_H_
#define TEST_COUNTER_INTERFACE_H_
#include <glib-object.h>
#include <stdint.h>
G_DECLARE_INTERFACE(TestCounter, test_counter, TEST, COUNTER, GObject)
struct _TestCounterInterface {
  GTypeInterface parent;
  int32_t (*next)(void * object);
};
#endif
