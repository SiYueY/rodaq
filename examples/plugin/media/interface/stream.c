#include "objects.h"
#include "prepare.h"

struct _MediaStream {
  GObject parent;
  GMainContext * context;
  GThread * owner;
  GSource * source;
  guint64 key;
  int64_t * buffer;
  uint32_t capacity;
  uint32_t head;
  uint32_t count;
  uint32_t remaining;
  uint32_t next;
  gboolean open;
  gboolean closed;
  gboolean blocked;
  media_listener_t listener;
  gpointer data;
  media_drop_t drop;
};

G_DEFINE_TYPE(MediaStream, media_stream, G_TYPE_OBJECT)
static void stream_done(GObject * object) {
  MediaStream * stream = MEDIA_STREAM(object);
  if (stream->drop) {
    stream->drop(stream->data);
  }
  g_free(stream->buffer);
  g_main_context_unref(stream->context);
  G_OBJECT_CLASS(media_stream_parent_class)->finalize(object);
}
static void media_stream_class_init(MediaStreamClass * cls) {
  G_OBJECT_CLASS(cls)->finalize = stream_done;
}
static void media_stream_init(MediaStream * stream) {
  stream->context = g_main_context_ref_thread_default();
  stream->owner = g_thread_self();
}
MediaStream * media_stream_new(
    uint64_t key, uint32_t capacity, media_listener_t listener, void * data, media_drop_t drop) {
  if (!key || !capacity || !listener) {
    return NULL;
  }
  int64_t * buffer = g_try_new(int64_t, capacity);
  if (!buffer) {
    return NULL;
  }
  MediaStream * stream = g_object_new(media_stream_get_type(), NULL);
  stream->key = key;
  stream->buffer = buffer;
  stream->capacity = capacity;
  stream->listener = listener;
  stream->data = data;
  stream->drop = drop;
  return stream;
}
uint64_t media_stream_key(MediaStream * stream) { return stream->key; }
static gboolean notify(gpointer data) {
  MediaStream * stream = data;
  const int64_t value = stream->buffer[stream->head];
  stream->head = (stream->head + 1) % stream->capacity;
  --stream->count;
  if (stream->remaining) {
    --stream->remaining;
    media_stream_post(stream, stream->next++);
  }
  // The source holds a reference across close() inside a listener.
  stream->listener(stream->data, value);
  if (!stream->closed && stream->count) {
    return G_SOURCE_CONTINUE;
  }
  stream->source = NULL;
  return G_SOURCE_REMOVE;
}
static void schedule(MediaStream * stream) {
  if (!stream->open || stream->source || !stream->count) {
    return;
  }
  stream->source = g_idle_source_new();
  g_source_set_callback(stream->source, notify, g_object_ref(stream), g_object_unref);
  g_source_attach(stream->source, stream->context);
  g_source_unref(stream->source);
}
int32_t media_stream_post(MediaStream * stream, int64_t value) {
  if (stream->owner != g_thread_self() || stream->closed) {
    return 0;
  }
  if (stream->count == stream->capacity) {
    stream->blocked = TRUE;
    return 0;
  }
  stream->buffer[((uint64_t)stream->head + stream->count) % stream->capacity] = value;
  ++stream->count;
  schedule(stream);
  return 1;
}
int32_t media_stream_sequence(MediaStream * stream, uint32_t count) {
  if (stream->owner != g_thread_self() || stream->open || stream->closed || stream->count ||
      count > stream->capacity) {
    return 0;
  }
  if (count) {
    stream->remaining = count - 1;
    stream->next = 1;
    return media_stream_post(stream, 0);
  }
  return 1;
}
static int32_t check_stream(MediaStream * stream) {
  if (!MEDIA_IS_STREAM(stream)) {
    return MEDIA_INVALID;
  }
  if (stream->owner != g_thread_self() || !media_context_matches(stream->context) ||
      stream->blocked || stream->closed || stream->open) {
    return MEDIA_BUSY;
  }
  return MEDIA_OK;
}

int32_t media_event_source_prepare_subscribe(void * service, MediaStream * stream, uint32_t count) {
  (void)service;
  (void)count;
  const int32_t status = check_stream(stream);
  if (status) {
    return status;
  }
  return stream->count ? MEDIA_BUSY : MEDIA_OK;
}

int32_t media_stream_open(MediaStream * stream) {
  // The provider may already have queued notifications during subscription.
  const int32_t status = check_stream(stream);
  if (status) {
    return status;
  }
  stream->open = TRUE;
  schedule(stream);
  return MEDIA_OK;
}
void media_stream_close(MediaStream * stream) {
  stream->closed = TRUE;
  stream->count = 0;
  if (stream->source) {
    g_source_destroy(stream->source);
    stream->source = NULL;
  }
}
