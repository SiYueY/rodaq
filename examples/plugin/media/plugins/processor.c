#include <media/data_processor_plugin.h>
static int32_t process(void * data, media_packet_t * packet, media_output_t * output) {
  (void)data;
  uint32_t size;
  const uint8_t * bytes = media_packet_data(packet, &size);
  return media_output_write(output, bytes, size);
}
static int32_t checksum(void * data, media_packet_t * packet, int64_t * result) {
  (void)data;
  uint32_t size;
  const uint8_t * bytes = media_packet_data(packet, &size);
  *result = media_packet_gain(packet);
  for (uint32_t i = 0; i < size; ++i) {
    *result += bytes[i];
  }
  return MEDIA_OK;
}
const media_data_processor_ops_t media_data_processor_operations = {process, checksum};
