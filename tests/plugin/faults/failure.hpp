#ifndef TEST_FAILURE_HPP_
#define TEST_FAILURE_HPP_
#include <media/views.hpp>
class Failure {
public:
  int64_t add(int32_t code, int32_t) const { throw media::Error(code); }
  int64_t sub(int32_t, int32_t) const { throw std::runtime_error("foreign domain"); }
  int64_t mul(int32_t, int32_t) const { return 0; }
};
class Broken : public Failure {
public:
  Broken() { throw std::runtime_error("construction failed"); }
};
class BadEvent {
public:
  void subscribe(media::Stream stream, uint32_t count) {
    ++subscriptions_;
    if (key_) {
      throw media::Error(MEDIA_BUSY);
    }
    key_ = stream.key();
    for (uint32_t i = 0; i < count; ++i) {
      stream.post(i);
    }
  }

  void stop(uint64_t key) {
    if (key == 98) {
      throw media::Error(MEDIA_BUSY);
    }
    if (key != key_ || key == 99) {
      throw media::Error(MEDIA_KEY);
    }
    key_ = 0;
  }

  // The fault fixture exposes entry counts without adding a platform test hook.
  int64_t limit(uint32_t) const { return subscriptions_; }

private:
  uint64_t key_ = 0;
  int64_t subscriptions_ = 0;
};
#endif
