#ifndef PLUGIN_PLUGIN_ERROR_H_
#define PLUGIN_PLUGIN_ERROR_H_

#include <stdint.h>

/// Platform status values. ABI calls return int32_t, never a compiler-sized enum.
enum {
  PLUGIN_OK = 0,
  PLUGIN_INVALID = 1,
  PLUGIN_RANGE = 2,
  PLUGIN_MISSING = 3,
  PLUGIN_CYCLE = 4,
  PLUGIN_DEPTH = 5,
  PLUGIN_ABI = 6,
  PLUGIN_LOAD = 7,
  PLUGIN_CONTRACT = 8,
  PLUGIN_UNSUPPORTED = 9,
  PLUGIN_BUSY = 10,
  PLUGIN_CANCELLED = 11,
  PLUGIN_TIMEOUT = 12,
  PLUGIN_EXCEPTION = 13,
  PLUGIN_FAILED = 14,
  PLUGIN_CLOSED = 15
};

/// Borrowed until the next admitted control operation. Copy before cleanup.
typedef struct plugin_error_info {
  uint32_t size;
  int32_t code;
  uint32_t cleanup_only;
  const char * plugin_id;
  const char * interface_id;
  const char * operation;
  const char * message;
} plugin_error_info_t;

#endif  // PLUGIN_PLUGIN_ERROR_H_
