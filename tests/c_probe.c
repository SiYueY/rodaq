#include "c_probe.h"

_Static_assert(__STDC_VERSION__ == 201112L, "Compile the C probe in C11 mode");

size_t count_nonzero(const unsigned char* data, size_t size) {
    size_t count = 0;
    for (size_t i = 0; i < size; ++i) {
        if (data[i] != 0) {
            ++count;
        }
    }
    return count;
}
