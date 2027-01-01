#ifndef MEDIA_OBJECTS_H_
#define MEDIA_OBJECTS_H_
#include <media/visibility.h>
#include <gio/gio.h>
MEDIA_PUBLIC G_DECLARE_FINAL_TYPE(MediaPacket, media_packet, MEDIA, PACKET, GObject)
MEDIA_PUBLIC G_DECLARE_FINAL_TYPE(MediaOutput, media_output, MEDIA, OUTPUT, GObject)
MEDIA_PUBLIC G_DECLARE_FINAL_TYPE(MediaRequest, media_request, MEDIA, REQUEST, GObject)
MEDIA_PUBLIC G_DECLARE_FINAL_TYPE(MediaStream, media_stream, MEDIA, STREAM, GObject)
MEDIA_PUBLIC gint32 media_packet_gain(MediaPacket * packet);
MEDIA_PUBLIC const gchar * media_packet_tag(MediaPacket * packet);
/**
 * media_packet_bytes:
 * @packet: input
 * Returns: (transfer none): borrowed binary payload
 */
MEDIA_PUBLIC GBytes * media_packet_bytes(MediaPacket * packet);
MEDIA_PUBLIC gint32 media_output_write_bytes(MediaOutput * output, GBytes * data);
MEDIA_PUBLIC gint32 media_request_finish(MediaRequest * request, gint64 value);
MEDIA_PUBLIC gint32 media_request_fail(MediaRequest * request);
/**
 * MediaWork:
 * @data: (closure): continuation state
 */
typedef void (*MediaWork)(gpointer data);
/**
 * media_request_defer:
 * @request: pending request
 * @work: (scope notified) (closure data) (destroy drop): continuation
 * @data: (nullable): continuation state
 * @drop: (nullable): destructor
 */
MEDIA_PUBLIC gint32
media_request_defer(MediaRequest * request, MediaWork work, gpointer data, GDestroyNotify drop);
MEDIA_PUBLIC gint32 media_request_cancelled(MediaRequest * request);
MEDIA_PUBLIC gint32 media_stream_sequence(MediaStream * stream, guint32 count);
MEDIA_PUBLIC gint32 media_request_schedule(MediaRequest * request, gint64 value);
MEDIA_PUBLIC guint64 media_stream_key(MediaStream * stream);
MEDIA_PUBLIC gint32 media_stream_post(MediaStream * stream, gint64 value);
#endif
