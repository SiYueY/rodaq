#ifndef MEDIA_MEDIA_HPP_
#define MEDIA_MEDIA_HPP_
#include <media/async_service.hpp>
#include <media/calculator.hpp>
#include <media/data_processor.hpp>
#include <media/event_source.hpp>

#include <cstdio>
#include <exception>
#include <functional>
#include <variant>
#include <memory>
#include <utility>
#include <vector>

namespace media {
/// Copies an immutable packet into the business library.
inline std::shared_ptr<media_packet_t> packet(
    const std::vector<uint8_t> & bytes, int32_t gain = 0, const char * tag = "") {
  if (bytes.size() > UINT32_MAX) {
    throw Error(MEDIA_RANGE);
  }

  auto * raw = media_packet_new(tag, gain, bytes.data(), static_cast<uint32_t>(bytes.size()));
  if (!raw) {
    throw Error(MEDIA_INVALID);
  }

  return {raw, media_release};
}

/// Publish exactly one successfully written output, including an empty payload.
inline std::vector<uint8_t> process(const DataProcessor & processor, media_packet_t * input) {
  std::unique_ptr<media_output_t, decltype(&media_release)> output(
      media_output_new(), media_release);
  processor.process(input, output.get());
  const uint8_t * data = nullptr;
  uint32_t size = 0;
  if (media_output_read(output.get(), &data, &size)) {
    throw Error(MEDIA_INVALID);
  }

  if (!size) {
    return {};
  }

  return {data, data + size};
}

/// Own the request until release. Dropping the task does not cancel the work.
class Task {
public:
  explicit Task(media_request_t * request) : request_(request, media_release) {}
  bool cancel() const { return media_request_cancel(request_.get()) != 0; }

private:
  std::shared_ptr<media_request_t> request_;
};

using Completion = std::function<void(int32_t, int64_t)>;
inline thread_local unsigned callback_errors = 0;
using Input = std::variant<std::shared_ptr<media_packet_t>, int32_t>;
struct PendingCall {
  AsyncService service;
  Completion callback;
  Input input;
};
/// Pin the service through the completion callback and all deferred cleanup.
inline Task submit(const AsyncService & service, Input input, Completion callback) {
  service.check_context();
  const auto * packet = std::get_if<std::shared_ptr<media_packet_t>>(&input);
  if (!callback || (packet && !*packet)) {
    throw Error(MEDIA_INVALID);
  }

  auto call = std::make_unique<PendingCall>(PendingCall{service, std::move(callback), input});
  auto * request = media_request_new(
      [](void * data, int32_t status, int64_t result) noexcept {
        try {
          static_cast<PendingCall *>(data)->callback(status, result);
        } catch (...) {
          ++callback_errors;
        }
      },
      call.get(), [](void * data) { delete static_cast<PendingCall *>(data); });
  call.release();
  try {
    if (packet) {
      service.submit(request, packet->get());
    } else {
      service.square(request, std::get<int32_t>(input));
    }
  } catch (...) {
    media_request_commit(request, 0);
    media_release(request);
    throw;
  }

  media_request_commit(request, 1);
  return Task(request);
}

/// A move-only subscription. close() reports the provider's stop error without throwing.
class Subscription {
  struct Listener {
    EventSource source;
    std::function<void(int64_t)> callback;
    media_stream_t * stream = nullptr;
    Listener * next = nullptr;
    int32_t failure = 0;
  };
  // A failed stop may still have a live producer. Never reuse or free that instance.
  inline static thread_local Listener * quarantine_ = nullptr;
  struct Stop {
    static int32_t check(const Listener & entry) noexcept {
      try {
        entry.source.check_context();
        return MEDIA_OK;
      } catch (const Error & error) {
        return error.code();
      } catch (...) {
        return MEDIA_EXCEPTION;
      }
    }

    void operator()(Listener * entry) const noexcept {
      if (check(*entry)) {
        std::fputs("Active subscription destroyed outside its event context\n", stderr);
        std::terminate();
      }
      finish(entry);
    }

    static int32_t finish(Listener * entry) noexcept {
      media_stream_close(entry->stream);
      try {
        entry->source.stop(media_stream_key(entry->stream));
      } catch (const Error & error) {
        entry->failure = error.code();
      } catch (...) {
        entry->failure = MEDIA_EXCEPTION;
      }
      if (entry->failure) {
        entry->callback = {};
        entry->next = quarantine_;
        quarantine_ = entry;
        return entry->failure;
      }
      media_release(entry->stream);
      return MEDIA_OK;
    }
  };

public:
  Subscription(
      EventSource source, uint64_t key, uint32_t count, std::function<void(int64_t)> callback,
      uint32_t capacity = 64) {
    if (!key || !capacity || !callback) {
      throw Error(MEDIA_INVALID);
    }
    for (auto * item = quarantine_; item; item = item->next) {
      if (item->source.same_instance(source)) {
        throw Error(MEDIA_BUSY);
      }
    }
    auto entry = std::make_unique<Listener>(Listener{std::move(source), std::move(callback)});
    auto * stream = media_stream_new(
        key, capacity,
        [](void * data, int64_t value) noexcept {
          // A listener can close itself. The source pins the entry during dispatch.
          auto * listener = static_cast<Listener *>(data);
          auto invoke = std::move(listener->callback);
          try {
            invoke(value);
          } catch (...) {
            ++callback_errors;
          }
          if (!listener->failure) {
            listener->callback = std::move(invoke);
          }
        },
        entry.get(), [](void * data) { delete static_cast<Listener *>(data); });
    if (!stream) {
      throw Error(MEDIA_INVALID);
    }
    auto * raw = entry.release();
    raw->stream = stream;
    try {
      raw->source.subscribe(stream, count);
    } catch (...) {
      media_stream_close(stream);
      media_release(stream);
      throw;
    }
    active_.reset(raw);
    if (media_stream_open(stream)) {
      throw Error(MEDIA_BUSY);
    }
  }

  /// Look up a failed stop on this owner thread by bound instance and key.
  /// A successful or unknown subscription has no retained diagnostic.
  static int32_t stop_failure(const EventSource & source, uint64_t key) noexcept {
    for (auto * item = quarantine_; item; item = item->next) {
      if (item->source.same_instance(source) && media_stream_key(item->stream) == key) {
        return item->failure;
      }
    }
    return MEDIA_OK;
  }

  /// Close on the bound context. A context mismatch leaves the subscription
  /// active for retry. Provider errors are final and persist across repeated calls.
  /// Destroy or move-assign an active subscription only on its bound context.
  int32_t close() noexcept {
    if (!active_) {
      return last_status_;
    }
    if (const auto error = Stop::check(*active_)) {
      return error;
    }
    last_status_ = Stop::finish(active_.release());
    return last_status_;
  }

private:
  std::unique_ptr<Listener, Stop> active_;
  int32_t last_status_ = MEDIA_OK;
};
}  // namespace media
#endif
