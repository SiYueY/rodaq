#ifndef EXAMPLE_PROCESSOR_HPP_
#define EXAMPLE_PROCESSOR_HPP_
#include <media/views.hpp>
#include <numeric>
class DataProcessor {
public:
  void process(media::Packet input, media::Output output) const {
    output.write(input.data(), input.size());
  }
  int64_t checksum(media::Packet input) const {
    const auto size = input.size();
    if (!size) {
      return input.gain();
    }
    const auto * bytes = input.data();
    return std::accumulate(bytes, bytes + size, int64_t{input.gain()});
  }
};
#endif
