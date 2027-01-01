#ifndef MEDIA_CALCULATOR_H_
#define MEDIA_CALCULATOR_H_
#include <media/types.h>
typedef struct media_calculator_ops {
  int32_t (*add)(void * self, int32_t a, int32_t b, int64_t * result);
  int32_t (*sub)(void * self, int32_t a, int32_t b, int64_t * result);
  int32_t (*mul)(void * self, int32_t a, int32_t b, int64_t * result);
} media_calculator_ops_t;
#endif
