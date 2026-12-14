#pragma once

#include <cstdint>

namespace rodaq {

struct DataId {
    std::uint64_t value{0};
    friend bool operator==(DataId a, DataId b) noexcept { return a.value == b.value; }
};

// Scoped to its Data's immutable, bytewise-sorted file set.
struct DataFileId {
    std::uint32_t value{0};
    friend bool operator==(DataFileId a, DataFileId b) noexcept { return a.value == b.value; }
};

}  // namespace rodaq
