#ifndef MEDIA_PREPARE_H_
#define MEDIA_PREPARE_H_

#include <media/types.h>

int32_t media_request_bind(void * service, media_request_t * request, media_packet_t * input);

static inline int32_t media_async_service_prepare_submit(
    void * service, media_request_t * request, media_packet_t * input) {
  return media_request_bind(service, request, input);
}

static inline int32_t media_async_service_prepare_square(
    void * service, media_request_t * request, int32_t number) {
  (void)number;
  return media_request_bind(service, request, NULL);
}

// EventSource has one stream-bearing method. Stop and limit keep their original semantics.
int32_t media_event_source_prepare_subscribe(
    void * service, media_stream_t * stream, uint32_t count);

static inline int32_t media_event_source_prepare_stop(void * service, uint64_t key) {
  (void)service;
  (void)key;
  return MEDIA_OK;
}

static inline int32_t media_event_source_prepare_limit(void * service, uint32_t count) {
  (void)service;
  (void)count;
  return MEDIA_OK;
}

#endif
