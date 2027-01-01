#include <plugin/plugin.hpp>
#include <media/media.hpp>

#include <chrono>
#include <iostream>
#include <optional>
#include <stdexcept>

namespace {
void require(bool condition, const char * message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

template <typename Predicate>
void pump(plugin::EventLoop & loop, Predicate ready) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!ready()) {
    if (std::chrono::steady_clock::now() > end) {
      throw std::runtime_error("Dispatch timeout");
    }
    loop.step();
  }
}

void verify_callbacks(
    plugin::PluginManager & manager, plugin::EventLoop & loop, const std::string & id) {
  auto service = manager.create<media::AsyncService>(id);
  {
    plugin::EventLoop nested;
    try {
      media::submit(service, 1, [](int32_t, int64_t) {});
      throw std::runtime_error("Wrong context accepted");
    } catch (const media::Error & error) {
      require(error.code() == MEDIA_BUSY, "Context status");
    }
  }
  auto input = media::packet({1, 2}, 11);
  int completed = 0;
  int32_t outcome = -1;
  int64_t total = 0;
  auto report = [&](int32_t status, int64_t value) {
    try {
      loop.step();
      throw std::runtime_error("Recursive dispatch");
    } catch (const plugin::PluginError & error) {
      require(error.code() == PLUGIN_BUSY, "Nested step");
    }
    outcome = status;
    total += value;
    ++completed;
  };
  {
    auto task = media::submit(service, input, report);
    input.reset();
    require(!completed, "Inline completion");
    pump(loop, [&] { return completed == 1; });
    require(!task.cancel() && total == 11 && outcome == MEDIA_SUCCESS, "Submit result");
  }
  {
    auto task = media::submit(service, 9, report);
    pump(loop, [&] { return completed == 2; });
    require(total == 92 && outcome == MEDIA_SUCCESS, "Square result");
  }
  {
    auto task = media::submit(service, 10, report);
    require(task.cancel() && !task.cancel(), "Cancellation failed");
    pump(loop, [&] { return completed == 3; });
    require(total == 92 && outcome == MEDIA_CANCELLED, "Cancellation lost");
  }
  int64_t delayed = 0;
  auto * raw = media_request_new(
      [](void * data, int32_t code, int64_t value) {
        *static_cast<int64_t *>(data) = code == MEDIA_SUCCESS ? value : -1;
      },
      &delayed, nullptr);
  auto packet = media::packet({42}, 17);
  service.submit(raw, packet.get());
  try {
    service.square(raw, 5);
    throw std::runtime_error("Request rebound");
  } catch (const media::Error & error) {
    require(error.code() == MEDIA_BUSY, "Duplicate binding");
  }
  media_request_commit(raw, 1);
  packet.reset();
  media_release(raw);
  pump(loop, [&] { return delayed != 0; });
  require(delayed == 17, "Borrowed input expired");

  int drops = 0;
  auto * rejected = media_request_new(
      [](void *, int32_t, int64_t) { std::terminate(); }, &drops,
      [](void * data) { ++*static_cast<int *>(data); });
  media_request_return(media_request_hold(rejected));
  media_request_finish(rejected, 99);
  media_request_commit(rejected, 0);
  media_release(rejected);
  require(drops == 1, "Rejected request retained");
  while (loop.step()) {
  }
  require(completed == 3, "Unexpected rejected callback");
}

void verify_events(
    plugin::PluginManager & manager, plugin::EventLoop & loop, const std::string & id) {
  auto source = manager.create<media::EventSource>(id);
  require(source.limit(4) == 64, "Wrong limit");
  {
    plugin::EventLoop nested;
    try {
      media::Subscription invalid(source, 5, 1, [](int64_t) {});
      throw std::runtime_error("Wrong subscription context accepted");
    } catch (const media::Error & error) {
      require(error.code() == MEDIA_BUSY, "Subscription context");
    }
  }
  // A raw stream can belong to a different context even on the same thread.
  int drops = 0;
  media_stream_t * foreign = nullptr;
  {
    plugin::EventLoop nested;
    foreign = media_stream_new(
        7, 2, [](void *, int64_t) { std::terminate(); }, &drops,
        [](void * data) { ++*static_cast<int *>(data); });
  }
  try {
    source.subscribe(foreign, 1);
    throw std::runtime_error("Accepted a stream from a retired context");
  } catch (const media::Error & error) {
    require(error.code() == MEDIA_BUSY, "Stream context");
  }
  media_stream_close(foreign);
  media_release(foreign);
  require(drops == 1, "Rejected stream retained");
  int events = 0;
  auto listener = [&](int64_t value) {
    require(value == events, "FIFO violation");
    ++events;
  };
  try {
    media::Subscription overflow(source, 7, 2, listener, 1);
    throw std::runtime_error("Queue overflow accepted");
  } catch (const media::Error & error) {
    require(error.code() == MEDIA_BUSY, "Overflow status");
  }
  media::Subscription original(source, 7, 3, listener);
  auto sub = std::move(original);
  {
    plugin::EventLoop nested;
    require(sub.close() == MEDIA_BUSY, "Wrong context must preserve the queue");
    require(!media::Subscription::stop_failure(source, 7), "Local error quarantined provider");
  }
  try {
    media::Subscription duplicate(source, 7, 1, listener);
    throw std::runtime_error("Duplicate accepted");
  } catch (const media::Error & error) {
    require(error.code() == MEDIA_BUSY, "Duplicate status");
  }
  try {
    source.stop(8);
    throw std::runtime_error("Wrong key accepted");
  } catch (const media::Error & error) {
    require(error.code() == MEDIA_KEY, "Wrong-key status");
  }
  pump(loop, [&] { return events == 3; });
  require(!sub.close() && !sub.close(), "Non-idempotent close");
  std::optional<media::Subscription> closing;
  closing.emplace(source, 8, 3, [&](int64_t) {
    ++events;
    closing.reset();
  });
  pump(loop, [&] { return !closing; });
  while (loop.step()) {
  }
  require(events == 4 && !media::callback_errors, "Callback cleanup");
}

void exercise(
    plugin::PluginManager & manager, plugin::EventLoop & loop, const std::string & language) {
  const auto calculator = "calculator_" + language;
  const auto processor = "processor_" + language;
  const auto service = "async_" + language;
  const auto events = "events_" + language;
  for (const auto & id : {calculator, processor, service, events}) {
    manager.activate(id);
  }
  {
    auto first = manager.get_shared<media::Calculator>(calculator);
    auto other = manager.get_shared<media::Calculator>(calculator);
    require(first.same_instance(other), "Shared identity");
    require(
        first.add(INT32_MAX, INT32_MAX) == 4294967294LL &&
            first.mul(INT32_MIN, INT32_MIN) == 4611686018427387904LL,
        "Integer limits");
    require(first.add(7, 4) == 11 && first.sub(7, 4) == 3 && first.mul(7, 4) == 28, "Arithmetic");
    auto a = manager.create<media::DataProcessor>(processor);
    auto b = manager.create<media::DataProcessor>(processor);
    require(!a.same_instance(b), "Independent identity");
    const std::vector<uint8_t> bytes{3, 0, 4};
    auto input = media::packet(bytes, 11, "训练");
    media_packet_info_t info{-1, 99, nullptr};
    require(media_packet_info_read(input.get(), &info, 3) == 0 && info.gain == -1, "Short prefix");
    require(
        media_packet_info_read(input.get(), &info, 7) == 4 && info.gain == 11 && info.size == 99,
        "Old consumer");
    require(
        media_packet_info_read(input.get(), &info, sizeof(info) - 1) == 8 && info.size == 3 &&
            !info.tag,
        "Partial pointer");
    require(
        media_packet_info_read(input.get(), &info, sizeof(info)) == sizeof(info) &&
            info.tag == media_packet_tag(input.get()),
        "Borrowed tag");
    require(media::process(a, input.get()) == bytes && a.checksum(input.get()) == 18, "Packet");
    require(media::process(a, media::packet({}).get()).empty(), "Empty output");
    manager.deactivate(processor);
    require(!manager.is_drained(processor) && a.checksum(input.get()) == 18, "Retained handle");
  }
  verify_callbacks(manager, loop, service);
  verify_events(manager, loop, events);
  for (const auto & id : {calculator, processor, service, events}) {
    manager.deactivate(id);
    require(manager.is_drained(id), "Live object after cleanup");
  }
  std::cout << language << " calculator, processor, request and subscription passed\n";
}
}  // namespace
int main(int argc, char ** argv) {
  if (argc < 2) {
    return 2;
  }
  try {
    plugin::EventLoop loop;
    plugin::PluginManager manager(argv[1], argc == 2);
    manager.register_interface<media::Calculator>();
    manager.register_interface<media::DataProcessor>();
    manager.register_interface<media::AsyncService>();
    manager.register_interface<media::EventSource>();
    exercise(manager, loop, "c");
    exercise(manager, loop, "cpp");
    if (argc == 2) {
      exercise(manager, loop, "python");
    }
    for (const std::string id : {"calculator_old", "calculator_middle"}) {
      if (argc != 2 && id == "calculator_middle") {
        continue;
      }
      manager.activate(id);
      auto math = manager.get_shared<media::Calculator>(id);
      require(math.add(1, 2) == 3, "Old base method");
      if (id == "calculator_middle") {
        require(math.sub(7, 4) == 3, "Old prefix");
      }
      try {
        math.mul(2, 2);
        throw std::runtime_error("Called unavailable method");
      } catch (const media::Error & error) {
        require(error.code() == MEDIA_UNSUPPORTED, "Capability error");
      }
      try {
        manager.get_shared<media::Calculator>(id, 2);
        throw std::runtime_error("Bound unsupported version");
      } catch (const plugin::PluginError & error) {
        require(error.code() == PLUGIN_UNSUPPORTED, "Binding error");
      }
    }
  } catch (const std::exception & error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
