#ifndef SCALAR_SCALE_H_
#define SCALAR_SCALE_H_
#include <stdint.h>

/// Borrow self for one call. Write the doubled value on success.
typedef struct scalar_scale_ops {
  int32_t (*apply)(void * self, int32_t input, int64_t * result);
} scalar_scale_ops_t;
#endif
