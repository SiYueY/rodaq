#ifndef PLUGIN_EVENT_LOOP_H_
#define PLUGIN_EVENT_LOOP_H_

#include <plugin/plugin_error.h>
#include <plugin/visibility.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct plugin_context plugin_context_t;
/// Push a private (1) or thread-default (0) context. On failure *out is null.
PLUGIN_PUBLIC int32_t plugin_context_push(uint32_t isolated, plugin_context_t ** out);
/// Pop the last pushed context on its owner thread. Failure leaves it intact.
PLUGIN_PUBLIC int32_t plugin_context_pop(plugin_context_t * context);
/// Dispatch once without blocking. *dispatched is valid only on PLUGIN_OK.
/// Nested dispatch and foreign threads return PLUGIN_BUSY.
PLUGIN_PUBLIC int32_t plugin_context_iteration(plugin_context_t * context, uint32_t * dispatched);
#ifdef __cplusplus
}
#endif

#endif  // PLUGIN_EVENT_LOOP_H_
