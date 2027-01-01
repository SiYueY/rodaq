#ifndef MEDIA_VIEWS_HPP_
#define MEDIA_VIEWS_HPP_
#include <media/types.h>
#include <stdexcept>
#include <memory>
#include <functional>
#include <thread>

namespace media {
class Error : public std::runtime_error {
public:
  explicit Error(int32_t code, const char * message = "Media operation failed")
  : std::runtime_error(message),
    code_(code >= MEDIA_UNSUPPORTED && code <= MEDIA_KEY ? code : MEDIA_EXCEPTION) {}
  int32_t code() const noexcept { return code_; }

private:
  int32_t code_;
};

/// Only asynchronous interfaces are bound to the creating event context.
class Context {
public:
  void check() const {
    if (thread_ != std::this_thread::get_id() || !media_context_matches(context_.get())) {
      throw Error(MEDIA_BUSY);
    }
  }

private:
  std::thread::id thread_ = std::this_thread::get_id();
  std::shared_ptr<void> context_{media_context_ref(), media_context_release};
};

/// Views borrow their storage. An accepted async packet also remains valid for
/// request-owned work and workers holding a request reference in this library.
class Packet {
public:
  explicit Packet(media_packet_t * packet) : packet_(packet) {}
  int32_t gain() const { return media_packet_gain(packet_); }
  const char * tag() const { return media_packet_tag(packet_); }
  const uint8_t * data() const {
    uint32_t size = 0;
    return media_packet_data(packet_, &size);
  }

  uint32_t size() const {
    uint32_t size = 0;
    media_packet_data(packet_, &size);
    return size;
  }

private:
  media_packet_t * packet_;
};
class Output {
public:
  explicit Output(media_output_t * output) : output_(output) {}
  void write(const uint8_t * data, uint32_t size) const {
    if (media_output_write(output_, data, size)) {
      throw Error(MEDIA_INVALID);
    }
  }

private:
  media_output_t * output_;
};
class Request {
public:
  explicit Request(media_request_t * request) : request_(request) {}
  bool finish(int64_t value) const { return media_request_finish(request_, value) != 0; }
  /// Pin this request and its submitted input until an external worker returns.
  std::shared_ptr<media_request_t> hold() const {
    return {media_request_hold(request_), media_request_return};
  }

  bool cancelled() const { return media_request_cancelled(request_) != 0; }
  /// Transfer one computation to the owner context. Exceptions fail the request.
  void defer(std::function<int64_t()> compute) const {
    struct Job {
      media_request_t * request;
      std::function<int64_t()> compute;
    };
    auto job = std::make_unique<Job>(Job{request_, std::move(compute)});
    if (!media_request_defer(
            request_,
            [](void * data) noexcept {
              auto & task = *static_cast<Job *>(data);
              try {
                media_request_finish(task.request, task.compute());
              } catch (...) {
                media_request_fail(task.request);
              }
            },
            job.get(), [](void * data) { delete static_cast<Job *>(data); })) {
      throw Error(MEDIA_BUSY);
    }
    job.release();
  }

  bool schedule(int64_t value) const { return media_request_schedule(request_, value) != 0; }
  bool fail() const { return media_request_fail(request_) != 0; }

private:
  media_request_t * request_;
};
class Stream {
public:
  explicit Stream(media_stream_t * stream) : stream_(stream) {}
  uint64_t key() const { return media_stream_key(stream_); }
  bool sequence(uint32_t count) const { return media_stream_sequence(stream_, count) != 0; }
  bool post(int64_t value) const { return media_stream_post(stream_, value) != 0; }

private:
  media_stream_t * stream_;
};
}  // namespace media
#endif
