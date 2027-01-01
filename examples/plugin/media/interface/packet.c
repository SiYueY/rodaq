#include "objects.h"
#include <media/types.h>
#include <stddef.h>
#include <string.h>

struct _MediaPacket {
  GObject parent;
  GBytes * bytes;
  gchar * tag;
  gint32 gain;
};
G_DEFINE_TYPE(MediaPacket, media_packet, G_TYPE_OBJECT)
static void packet_done(GObject * object) {
  MediaPacket * packet = MEDIA_PACKET(object);
  g_clear_pointer(&packet->bytes, g_bytes_unref);
  g_free(packet->tag);
  G_OBJECT_CLASS(media_packet_parent_class)->finalize(object);
}
static void media_packet_class_init(MediaPacketClass * cls) {
  G_OBJECT_CLASS(cls)->finalize = packet_done;
}
static void media_packet_init(MediaPacket * packet) { (void)packet; }
MediaPacket * media_packet_new(
    const char * tag, int32_t gain, const uint8_t * data, uint32_t size) {
  if (!tag || !g_utf8_validate(tag, -1, NULL) || (!data && size)) {
    return NULL;
  }
  MediaPacket * packet = g_object_new(media_packet_get_type(), NULL);
  packet->bytes = g_bytes_new(data, size);
  packet->tag = g_strdup(tag);
  packet->gain = gain;
  return packet;
}
uint32_t media_packet_info_read(MediaPacket * packet, void * out, uint32_t capacity) {
  if (!packet || !out || capacity < sizeof(int32_t)) {
    return 0;
  }
  const media_packet_info_t info = {
      packet->gain, (uint32_t)g_bytes_get_size(packet->bytes), packet->tag};
  uint32_t count = sizeof(info);
  if (capacity < count) {
    count = capacity < offsetof(media_packet_info_t, tag) ? sizeof(info.gain)
                                                          : offsetof(media_packet_info_t, tag);
  }
  memcpy(out, &info, count);
  return count;
}
const uint8_t * media_packet_data(MediaPacket * packet, uint32_t * size) {
  *size = (uint32_t)g_bytes_get_size(packet->bytes);
  return g_bytes_get_data(packet->bytes, NULL);
}
int32_t media_packet_gain(MediaPacket * packet) { return packet->gain; }
const char * media_packet_tag(MediaPacket * packet) { return packet->tag; }
GBytes * media_packet_bytes(MediaPacket * packet) { return packet->bytes; }

struct _MediaOutput {
  GObject parent;
  GBytes * data;
  gboolean failed;
};
G_DEFINE_TYPE(MediaOutput, media_output, G_TYPE_OBJECT)
static void output_done(GObject * object) {
  MediaOutput * output = MEDIA_OUTPUT(object);
  g_clear_pointer(&output->data, g_bytes_unref);
  G_OBJECT_CLASS(media_output_parent_class)->finalize(object);
}
static void media_output_class_init(MediaOutputClass * cls) {
  G_OBJECT_CLASS(cls)->finalize = output_done;
}
static void media_output_init(MediaOutput * output) { (void)output; }
MediaOutput * media_output_new(void) { return g_object_new(media_output_get_type(), NULL); }
int32_t media_output_write_bytes(MediaOutput * output, GBytes * data) {
  if (!data || output->data || g_bytes_get_size(data) > UINT32_MAX) {
    output->failed = TRUE;
    return MEDIA_INVALID;
  }
  output->data = g_bytes_ref(data);
  return MEDIA_OK;
}
int32_t media_output_write(MediaOutput * output, const uint8_t * data, uint32_t size) {
  if (!data && size) {
    output->failed = TRUE;
    return MEDIA_INVALID;
  }
  GBytes * bytes = g_bytes_new(data, size);
  int32_t status = media_output_write_bytes(output, bytes);
  g_bytes_unref(bytes);
  return status;
}
int32_t media_output_read(MediaOutput * output, const uint8_t ** data, uint32_t * size) {
  if (!output || !data || !size || !output->data || output->failed) {
    return MEDIA_INVALID;
  }
  *size = (uint32_t)g_bytes_get_size(output->data);
  *data = g_bytes_get_data(output->data, NULL);
  return MEDIA_OK;
}
void media_release(void * object) {
  if (object) {
    g_object_unref(object);
  }
}
void * media_context_ref(void) { return g_main_context_ref_thread_default(); }
int32_t media_context_matches(void * context) {
  GMainContext * current = g_main_context_ref_thread_default();
  gboolean matches = current == context;
  g_main_context_unref(current);
  return matches;
}
void media_context_release(void * context) { g_main_context_unref(context); }
