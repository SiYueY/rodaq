#ifndef RODAQ_TESTS_C_PROBE_H_
#define RODAQ_TESTS_C_PROBE_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

size_t count_nonzero(const unsigned char* data, size_t size);

#ifdef __cplusplus
}
#endif

#endif  // RODAQ_TESTS_C_PROBE_H_
