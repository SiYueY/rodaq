#ifndef MEDIA_EVENT_SOURCE_H_
#define MEDIA_EVENT_SOURCE_H_
#include <media/types.h>
typedef struct media_event_source_ops {
  int32_t (*subscribe)(void * self, media_stream_t * stream, uint32_t count);
  int32_t (*stop)(void * self, uint64_t key);
  int32_t (*limit)(void * self, uint32_t count, int64_t * result);
} media_event_source_ops_t;
#endif
