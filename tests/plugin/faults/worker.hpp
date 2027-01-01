#ifndef TEST_WORKER_HPP_
#define TEST_WORKER_HPP_
#include <media/views.hpp>
#include <future>
#include <thread>

// One in-flight job per instance. The test releases the gate via square()
// after dropping its input, stopping admission and optionally cancelling.
class Worker {
public:
  ~Worker() {
    if (owner_ != std::this_thread::get_id()) {
      std::terminate();
    }
    if (worker_.joinable()) {
      worker_.join();
    }
  }
  void submit(media::Request request, media::Packet packet) {
    if (packet.gain() == -1) {
      const auto pin = request.hold();
      throw std::runtime_error("Worker creation failed");
    }
    if (worker_.joinable()) {
      throw media::Error(MEDIA_BUSY);
    }
    worker_ = std::thread([gate = resume_.get_future(), pin = request.hold(), packet] {
      gate.wait();
      if (media_request_cancelled(pin.get())) {
        if (media_request_finish(pin.get(), -1)) {
          std::terminate();
        }
      } else {
        media_request_finish(pin.get(), packet.gain());
      }
    });
  }
  void square(media::Request request, int32_t number) {
    if (number < 0) {
      request.defer([]() -> int64_t { throw media::Error(MEDIA_INVALID); });
      return;
    }
    resume_.set_value();
    request.finish(static_cast<int64_t>(number) * number);
  }

private:
  std::thread::id owner_ = std::this_thread::get_id();
  std::promise<void> resume_;
  std::thread worker_;
};
#endif
