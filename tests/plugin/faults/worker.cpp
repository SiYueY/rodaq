#include <plugin/plugin.hpp>
#include <media/media.hpp>
#include <chrono>
#include <iostream>
#include <thread>

namespace {
void check(bool ok) {
  if (!ok) {
    throw std::runtime_error("Worker lifecycle contract violated");
  }
}

void race(plugin::EventLoop & loop) {
  for (int i = 0; i < 100; ++i) {
    struct Outcome {
      int callbacks = 0;
      int32_t status = -1;
    } result;
    bool won = false;
    auto * request = media_request_new(
        [](void * data, int32_t status, int64_t) {
          auto * out = static_cast<Outcome *>(data);
          ++out->callbacks;
          out->status = status;
        },
        &result, nullptr);
    media_request_commit(request, 1);
    media::Task task(request);
    std::thread worker([&] { won = media_request_finish(request, 1) != 0; });
    const bool cancelled = task.cancel();
    worker.join();
    check(won != cancelled);
    while (loop.step()) {
    }
    check(result.callbacks == 1 && result.status == (won ? MEDIA_SUCCESS : MEDIA_CANCELLED));
  }
}
void exercise(plugin::PluginManager & manager, plugin::EventLoop & loop, bool cancel) {
  manager.activate("worker");
  int callbacks = 0;
  int errors = 0;
  int64_t value = -1;
  int32_t status = -1;
  std::weak_ptr<media_packet_t> borrowed;
  {
    auto service = manager.create<media::AsyncService>("worker");
    auto refused = media::packet({}, -1);
    try {
      media::submit(service, refused, [](int32_t, int64_t) { std::terminate(); });
      throw std::runtime_error("Accepted failed worker handoff");
    } catch (const media::Error & error) {
      if (error.code() != MEDIA_EXCEPTION || refused.use_count() != 1) {
        throw std::runtime_error("Failed handoff retained input or returned a wrong status");
      }
    }
    media::submit(service, -1, [&](int32_t code, int64_t) {
      if (code == MEDIA_FAILED) {
        ++errors;
      }
    });
    auto input = media::packet({0, 1}, 73);
    borrowed = input;
    {
      auto task = media::submit(service, input, [&](int32_t code, int64_t output) {
        ++callbacks;
        status = code;
        value = output;
      });
      try {
        media::submit(service, input, [](int32_t, int64_t) { std::terminate(); });
        throw std::runtime_error("Accepted a second job");
      } catch (const media::Error & error) {
        check(error.code() == MEDIA_BUSY);
      }
      input.reset();
      manager.deactivate("worker");
      check(!manager.is_drained("worker"));
      if (cancel) {
        check(task.cancel());
      }
    }
    while (loop.step()) {
    }
    check(!borrowed.expired() && callbacks == static_cast<int>(cancel));
    media::submit(service, 3, [](int32_t, int64_t) {});
  }
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (!manager.is_drained("worker")) {
    check(std::chrono::steady_clock::now() < end);
    loop.step();
  }
  check(borrowed.expired() && callbacks == 1 && errors == 1);
  check(status == (cancel ? MEDIA_CANCELLED : MEDIA_SUCCESS));
  check(cancel || value == 73);
}
}  // namespace

int main(int argc, char ** argv) {
  if (argc != 2) {
    return 2;
  }
  try {
    plugin::EventLoop loop;
    race(loop);
    plugin::PluginManager manager(argv[1]);
    manager.register_interface<media::AsyncService>();
    for (int i = 0; i < 20; ++i) {
      exercise(manager, loop, i % 2 == 0);
    }
  } catch (const std::exception & error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
