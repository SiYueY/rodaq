#ifndef EXAMPLE_ASYNC_HPP_
#define EXAMPLE_ASYNC_HPP_
#include <media/views.hpp>

class AsyncService {
public:
  void submit(media::Request request, media::Packet input) const {
    request.defer([input] { return input.gain(); });
  }
  void square(media::Request request, int32_t number) const {
    request.defer([number] { return static_cast<int64_t>(number) * number; });
  }
};
#endif
