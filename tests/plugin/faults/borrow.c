#include <plugin/plugin.h>
#include <media/async_service_contract.h>
#include <media/event_source_contract.h>
#include <glib-object.h>
#include <stdlib.h>

typedef struct observation {
  GThread * owner;
  unsigned calls;
  unsigned drops;
  unsigned finalized;
} observation_t;

static void require(int condition) {
  if (!condition) {
    abort();
  }
}

static void complete(void * data, int32_t code, int64_t value) {
  observation_t * state = data;
  require(state->owner == g_thread_self() && !state->finalized);
  require(code == MEDIA_SUCCESS && value == 42);
  ++state->calls;
}

static void drop(void * data) {
  observation_t * state = data;
  require(state->owner == g_thread_self());
  ++state->drops;
}

static void finalized(void * data, GObject * object) {
  (void)object;
  observation_t * state = data;
  require(state->owner == g_thread_self());
  ++state->finalized;
}

static void notify(void * data, int64_t value) {
  observation_t * state = data;
  require(state->owner == g_thread_self() && value == state->calls);
  ++state->calls;
}

typedef struct subscription {
  const media_event_source_ops_t * ops;
  void * source;
  media_stream_t * stream;
} subscription_t;

static gpointer subscribe_elsewhere(gpointer data) {
  const subscription_t * request = data;
  require(request->ops->subscribe(request->source, request->stream, 2) == MEDIA_BUSY);
  return NULL;
}

static gpointer open_elsewhere(gpointer data) {
  require(media_stream_open(data) == MEDIA_BUSY);
  return NULL;
}

static void check_stream(
    plugin_manager_handle_t * manager, plugin_context_t * context, const char * id) {
  const void * table = NULL;
  require(!media_event_source_query(2, 1, 4, sizeof(media_event_source_ops_t), &table));
  const media_event_source_ops_t * ops = table;
  void * source = NULL;
  require(!plugin_activate(manager, id));
  require(!plugin_acquire(manager, id, media_event_source_descriptor(), 0, &source));
  observation_t state = {g_thread_self(), 0, 0, 0};
  media_stream_t * stream = media_stream_new(7, 2, notify, &state, drop);
  g_object_weak_ref(G_OBJECT(stream), finalized, &state);
  plugin_context_t * nested = NULL;
  require(!plugin_context_push(1, &nested));
  require(ops->subscribe(source, stream, 2) == MEDIA_BUSY);
  require(!plugin_context_pop(nested));
  subscription_t request = {ops, source, stream};
  g_thread_join(g_thread_new("subscribe", subscribe_elsewhere, &request));
  require(!ops->subscribe(source, stream, 2));
  require(!plugin_context_push(1, &nested));
  require(media_stream_open(stream) == MEDIA_BUSY);
  require(!plugin_context_pop(nested));
  g_thread_join(g_thread_new("open", open_elsewhere, stream));
  require(!state.calls && !media_stream_open(stream));
  uint32_t dispatched = 0;
  do {
    require(!plugin_context_iteration(context, &dispatched));
  } while (dispatched);
  require(state.calls == 2);
  media_stream_close(stream);
  require(!ops->stop(source, 7));
  media_release(stream);
  require(!plugin_context_iteration(context, &dispatched));
  require(state.calls == 2 && state.drops == 1 && state.finalized == 1);
  plugin_release(source);
  require(!plugin_deactivate(manager, id));
  uint32_t drained = 0;
  require(!plugin_is_drained(manager, id, &drained) && drained);
}

int main(int argc, char ** argv) {
  require(argc == 2 || argc == 3);
  const char * directory = argv[1];
  plugin_manager_handle_t * manager = NULL;
  plugin_context_t * context = NULL;
  require(!plugin_context_push(1, &context));
  require(!plugin_manager_create(&directory, 1, argc == 2, &manager, NULL, 0));
  require(!plugin_register_interface(manager, media_async_service_descriptor()));
  require(!plugin_register_interface(manager, media_event_source_descriptor()));
  const char * events[] = {"events_c", "events_cpp", "events_python"};
  for (int i = 0; i < (argc == 2 ? 3 : 2); ++i) {
    check_stream(manager, context, events[i]);
  }
  const void * raw = NULL;
  require(!media_async_service_query(2, 0, 3, offsetof(media_async_service_ops_t, square), &raw));
  const media_async_service_ops_t * ops = raw;
  const char * ids[] = {"async_c", "async_cpp", "async_python"};
  for (int i = 0; i < (argc == 2 ? 3 : 2); ++i) {
    observation_t state = {g_thread_self(), 0, 0, 0};
    void * service = NULL;
    require(!plugin_activate(manager, ids[i]));
    require(!plugin_acquire(manager, ids[i], media_async_service_descriptor(), 0, &service));
    media_packet_t * input = media_packet_new("packet", 42, NULL, 0);
    g_object_weak_ref(G_OBJECT(input), finalized, &state);
    media_request_t * request = media_request_new(complete, &state, drop);
    plugin_context_t * nested = NULL;
    require(!plugin_context_push(1, &nested));
    require(ops->submit(service, request, input) == MEDIA_BUSY);
    require(!plugin_context_pop(nested));
    require(!ops->submit(service, request, input));
    media_request_commit(request, 1);
    media_release(input);
    media_release(request);
    plugin_release(service);
    require(!plugin_deactivate(manager, ids[i]));
    uint32_t drained = 0;
    require(!plugin_is_drained(manager, ids[i], &drained) && !drained && !state.finalized);
    uint32_t dispatched = 0;
    do {
      require(!plugin_context_iteration(context, &dispatched));
    } while (dispatched);
    require(state.calls == 1 && state.drops == 1 && state.finalized == 1);
    require(!plugin_is_drained(manager, ids[i], &drained) && drained);
  }
  plugin_manager_destroy(manager);
  require(!plugin_context_pop(context));
  return 0;
}
