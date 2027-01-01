#include <plugin/event_loop.h>
#include <glib.h>
#include <new>

struct plugin_context {
  GMainContext * loop;
  plugin_context_t * previous;
};
namespace {
thread_local plugin_context_t * top = nullptr;
thread_local bool dispatching = false;
}  // namespace
int32_t plugin_context_push(uint32_t isolated, plugin_context_t ** out) {
  if (!out) {
    return PLUGIN_INVALID;
  }
  *out = nullptr;
  if (isolated > 1) {
    return PLUGIN_INVALID;
  }
  if (dispatching) {
    return PLUGIN_BUSY;
  }
  auto * context = new (std::nothrow) plugin_context_t{};
  if (!context) {
    return PLUGIN_FAILED;
  }
  auto * loop = isolated ? g_main_context_new() : g_main_context_ref_thread_default();
  if (!g_main_context_acquire(loop)) {
    g_main_context_unref(loop);
    delete context;
    return PLUGIN_BUSY;
  }
  g_main_context_push_thread_default(loop);
  g_main_context_release(loop);
  *context = {loop, top};
  top = context;
  *out = context;
  return PLUGIN_OK;
}
int32_t plugin_context_pop(plugin_context_t * context) {
  if (!context) {
    return PLUGIN_INVALID;
  }
  if (top != context || dispatching) {
    return PLUGIN_BUSY;
  }
  top = context->previous;
  g_main_context_pop_thread_default(context->loop);
  g_main_context_unref(context->loop);
  delete context;
  return PLUGIN_OK;
}
int32_t plugin_context_iteration(plugin_context_t * context, uint32_t * out) {
  if (out) {
    *out = 0;
  }
  if (!context || !out) {
    return PLUGIN_INVALID;
  }
  if (top != context || dispatching) {
    return PLUGIN_BUSY;
  }
  dispatching = true;
  *out = g_main_context_iteration(context->loop, FALSE) != FALSE;
  dispatching = false;
  return PLUGIN_OK;
}
