#ifndef DEMO_MATH_H_
#define DEMO_MATH_H_
#include <stdint.h>
typedef struct demo_math_ops {
  int32_t (*evaluate)(void * instance, int32_t left, int32_t right, int64_t * result);
} demo_math_ops_t;
#endif
