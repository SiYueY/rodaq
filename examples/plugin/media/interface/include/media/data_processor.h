#ifndef MEDIA_DATA_PROCESSOR_H_
#define MEDIA_DATA_PROCESSOR_H_
#include <media/types.h>
typedef struct media_data_processor_ops {
  int32_t (*process)(void * self, media_packet_t * input, media_output_t * output);
  int32_t (*checksum)(void * self, media_packet_t * input, int64_t * result);
} media_data_processor_ops_t;
#endif
