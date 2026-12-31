#include "c_probe.h"

#include <array>
#include <cstddef>
#include <cstdio>
#include <thread>

static_assert(__cplusplus == 201703L, "Compile the C++ probe in C++17 mode");

int main() {
    constexpr std::array<unsigned char, 5> kBytes{1, 0, 2, 0, 255};
    std::size_t count = 0;
    std::thread worker([&] { count = count_nonzero(kBytes.data(), kBytes.size()); });
    worker.join();

    if (count != 3) {
        std::fprintf(stderr, "Expected 3 nonzero bytes, got %zu\n", count);
        return 1;
    }
    return 0;
}
