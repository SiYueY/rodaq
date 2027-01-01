#ifndef DEMO_FLOW_H_
#define DEMO_FLOW_H_
#include <demo/visibility.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct _DemoInput demo_input_t;
typedef struct demo_flow_ops {
  int32_t (*run)(void * instance, demo_input_t * input, int64_t * result);
} demo_flow_ops_t;
/// Borrow both service references for a synchronous run only.
DEMO_PUBLIC demo_input_t * demo_input_new(void * math, void * scale);
DEMO_PUBLIC int32_t demo_input_compute(demo_input_t * input, int64_t * result);
DEMO_PUBLIC void demo_input_release(demo_input_t * input);
#ifdef __cplusplus
}
#endif
#endif
