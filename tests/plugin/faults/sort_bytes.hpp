#ifndef TEST_SORT_BYTES_HPP_
#define TEST_SORT_BYTES_HPP_
#include <media/views.hpp>
#include <algorithm>
#include <numeric>
#include <vector>
class SortBytes {
public:
  void process(media::Packet input, media::Output output) const {
    const auto size = input.size();
    if (!size) {
      output.write(nullptr, 0);
      return;
    }
    std::vector<uint8_t> bytes(input.data(), input.data() + size);
    std::sort(bytes.begin(), bytes.end());
    output.write(bytes.data(), size);
  }
  int64_t checksum(media::Packet input) const {
    if (!input.size()) {
      return input.gain();
    }
    const auto * first = input.data();
    return std::accumulate(first, first + input.size(), int64_t{input.gain()});
  }
};
#endif
