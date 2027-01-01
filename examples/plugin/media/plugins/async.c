#include <media/async_service_plugin.h>
#include <stdlib.h>

typedef struct computation {
  media_request_t * request;
  media_packet_t * packet;
  int32_t number;
} computation_t;

static void compute(void * data) {
  computation_t * job = data;
  int64_t result =
      job->packet ? media_packet_gain(job->packet) : (int64_t)job->number * job->number;
  media_request_finish(job->request, result);
}

static int32_t enqueue(media_request_t * request, media_packet_t * packet, int32_t number) {
  computation_t * job = malloc(sizeof(*job));
  if (!job) {
    return MEDIA_BUSY;
  }
  *job = (computation_t){request, packet, number};
  if (!media_request_defer(request, compute, job, free)) {
    free(job);
    return MEDIA_BUSY;
  }
  return MEDIA_OK;
}
static int32_t submit(void * data, media_request_t * request, media_packet_t * packet) {
  (void)data;
  return enqueue(request, packet, 0);
}
static int32_t square(void * data, media_request_t * request, int32_t number) {
  (void)data;
  return enqueue(request, NULL, number);
}
const media_async_service_ops_t media_async_service_operations = {submit, square};
