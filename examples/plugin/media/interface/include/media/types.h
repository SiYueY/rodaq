#ifndef MEDIA_TYPES_H_
#define MEDIA_TYPES_H_
#include <media/visibility.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum {
  MEDIA_OK = 0,
  MEDIA_UNSUPPORTED = 10,
  MEDIA_INVALID = 11,
  MEDIA_BUSY = 12,
  MEDIA_EXCEPTION = 13,
  MEDIA_RANGE = 14,
  MEDIA_ABI = 15,
  MEDIA_KEY = 16
};
typedef struct _MediaPacket media_packet_t;
typedef struct _MediaOutput media_output_t;
typedef struct _MediaRequest media_request_t;
typedef struct _MediaStream media_stream_t;

/// Appended fields are optional. The tag remains borrowed from the packet.
typedef struct media_packet_info {
  int32_t gain;
  uint32_t size;
  const char * tag;
} media_packet_info_t;
/// Copy only whole fields fitting capacity. Return the number of bytes written,
/// or zero for invalid input. Older callers may provide just the gain field.
MEDIA_PUBLIC uint32_t
media_packet_info_read(media_packet_t * packet, void * out, uint32_t capacity);

/// Copies a UTF-8 tag and binary payload. Null data is valid for size zero.
MEDIA_PUBLIC media_packet_t * media_packet_new(
    const char * tag, int32_t gain, const uint8_t * bytes, uint32_t size);
MEDIA_PUBLIC const uint8_t * media_packet_data(media_packet_t * packet, uint32_t * size);
MEDIA_PUBLIC int32_t media_packet_gain(media_packet_t * packet);
MEDIA_PUBLIC const char * media_packet_tag(media_packet_t * packet);
MEDIA_PUBLIC media_output_t * media_output_new(void);
MEDIA_PUBLIC int32_t
media_output_write(media_output_t * output, const uint8_t * data, uint32_t size);
MEDIA_PUBLIC int32_t
media_output_read(media_output_t * output, const uint8_t ** data, uint32_t * size);
/// Release an owned business object on its creating thread.
MEDIA_PUBLIC void media_release(void * object);

typedef void (*media_drop_t)(void * data);
typedef void (*media_complete_t)(void * data, int32_t status, int64_t value);
enum { MEDIA_SUCCESS = 0, MEDIA_CANCELLED = 1, MEDIA_FAILED = 2 };
/// The owner must commit exactly once, then release its reference. A successful
/// submission must be finished, failed or cancelled. Only these three terminal
/// operations may race. Keep an owning reference until all workers have joined.
/// Callbacks and the final drop run on the owner context and must not throw.
MEDIA_PUBLIC media_request_t * media_request_new(
    media_complete_t complete, void * data, media_drop_t drop);
/// On the owner context, commit the first submission once, then release your reference.
/// A rejection discards staged work without a callback. Keep the manager and loop alive
/// through worker retirement. Never commit a duplicate attempt on an in-use request.
MEDIA_PUBLIC void media_request_commit(media_request_t * request, int32_t accepted);
MEDIA_PUBLIC int32_t media_request_finish(media_request_t * request, int64_t value);
MEDIA_PUBLIC int32_t media_request_fail(media_request_t * request);
MEDIA_PUBLIC int32_t media_request_cancel(media_request_t * request);
/// Register one continuation during submission. The request owns data on
/// success only. Work must finish or fail. Drop runs on the owner even on rejection.
typedef void (*media_work_t)(void * data);
MEDIA_PUBLIC int32_t
media_request_defer(media_request_t * request, media_work_t work, void * data, media_drop_t drop);
/// Acquire a worker reference before handing the request to another thread.
/// Return that reference with media_request_return, even after cancellation.
/// The owner releases directly on failed handoff. A worker transfers its last
/// reference to the owner context, which must run through retirement.
MEDIA_PUBLIC media_request_t * media_request_hold(media_request_t * request);
MEDIA_PUBLIC void media_request_return(media_request_t * request);
MEDIA_PUBLIC int32_t media_request_cancelled(media_request_t * request);
MEDIA_PUBLIC int32_t media_request_schedule(media_request_t * request, int64_t value);

typedef void (*media_listener_t)(void * data, int64_t value);
/// Bounded owner-thread FIFO. A successful creation owns data until the last
/// reference is dropped. Close before release, even if admission failed.
MEDIA_PUBLIC media_stream_t * media_stream_new(
    uint64_t key, uint32_t capacity, media_listener_t listener, void * data, media_drop_t drop);
MEDIA_PUBLIC uint64_t media_stream_key(media_stream_t * stream);
MEDIA_PUBLIC int32_t media_stream_post(media_stream_t * stream, int64_t value);
/// Produce count consecutive values after admission, one per dispatch.
MEDIA_PUBLIC int32_t media_stream_sequence(media_stream_t * stream, uint32_t count);
/// Subscribe and open on the creating thread with its original event context.
/// A context mismatch returns MEDIA_BUSY before calling the provider (subscribe)
/// or scheduling notifications (open). Retry open without subscribing again.
MEDIA_PUBLIC int32_t media_stream_open(media_stream_t * stream);
MEDIA_PUBLIC void media_stream_close(media_stream_t * stream);
/// Capture and compare the thread-default context for asynchronous bindings.
MEDIA_PUBLIC void * media_context_ref(void);
MEDIA_PUBLIC int32_t media_context_matches(void * context);
MEDIA_PUBLIC void media_context_release(void * context);
#ifdef __cplusplus
}
#endif
#endif
