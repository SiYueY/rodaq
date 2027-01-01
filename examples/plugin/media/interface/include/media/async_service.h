#ifndef MEDIA_ASYNC_SERVICE_H_
#define MEDIA_ASYNC_SERVICE_H_
#include <media/types.h>
/// Submit a fresh request on its original context. This library pins the service
/// and packet through request retirement. With older libraries, retain both explicitly.
/// Rejected providers must return all worker references before returning.
typedef struct media_async_service_ops {
  int32_t (*submit)(void * self, media_request_t * request, media_packet_t * input);
  int32_t (*square)(void * self, media_request_t * request, int32_t number);
} media_async_service_ops_t;
#endif
