#include <media/event_source_plugin.h>
#include <stdlib.h>
void * media_event_source_create(void) { return calloc(1, sizeof(uint64_t)); }
void media_event_source_destroy(void * state) { free(state); }
static int32_t subscribe(void * state, media_stream_t * stream, uint32_t count) {
  uint64_t * key = state;
  if (*key) {
    return MEDIA_BUSY;
  }
  if (!media_stream_sequence(stream, count)) {
    return MEDIA_BUSY;
  }
  *key = media_stream_key(stream);
  return MEDIA_OK;
}
static int32_t stop(void * state, uint64_t key) {
  uint64_t * active = state;
  if (!key || *active != key) {
    return MEDIA_KEY;
  }
  *active = 0;
  return MEDIA_OK;
}
static int32_t limit(void * state, uint32_t count, int64_t * result) {
  (void)state;
  *result = (int64_t)count * 16;
  return MEDIA_OK;
}
const media_event_source_ops_t media_event_source_operations = {subscribe, stop, limit};
