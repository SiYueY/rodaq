#ifndef EXAMPLE_EVENTS_HPP_
#define EXAMPLE_EVENTS_HPP_
#include <media/views.hpp>
class EventSource {
public:
  void subscribe(media::Stream stream, uint32_t count) {
    if (key_) {
      throw media::Error(MEDIA_BUSY);
    }
    if (!stream.sequence(count)) {
      throw media::Error(MEDIA_BUSY);
    }
    key_ = stream.key();
  }
  void stop(uint64_t key) {
    if (!key || key != key_) {
      throw media::Error(MEDIA_KEY);
    }
    key_ = 0;
  }
  int64_t limit(uint32_t count) const { return static_cast<int64_t>(count) * 16; }

private:
  uint64_t key_ = 0;
};
#endif
