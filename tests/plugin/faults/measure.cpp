#include <plugin/plugin.hpp>
#include <media/media.hpp>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
using Clock = std::chrono::steady_clock;
template <typename Function>
double measure(int count, Function function) {
  const auto begin = Clock::now();
  for (int i = 0; i < count; ++i) {
    function();
  }
  return std::chrono::duration<double, std::nano>(Clock::now() - begin).count() / count;
}

void require(bool pass) {
  if (!pass) {
    throw std::runtime_error("Unexpected operation result");
  }
}

std::string resident() {
  std::ifstream status("/proc/self/status");
  std::string line;
  while (std::getline(status, line)) {
    if (line.rfind("VmRSS:", 0) == 0) {
      return line.substr(6);
    }
  }
  throw std::runtime_error("Cannot read RSS");
}

void wait(plugin::EventLoop & loop, const bool & ready) {
  const auto end = Clock::now() + std::chrono::seconds(2);
  while (!ready) {
    require(Clock::now() < end);
    loop.step();
  }
}

std::size_t descriptors() {
  return std::distance(
      std::filesystem::directory_iterator("/proc/self/fd"), std::filesystem::directory_iterator{});
}

extern "C" int64_t direct(int32_t a, int32_t b) { return static_cast<int64_t>(a) + b; }

template <typename Function>
void distribution(const std::string & label, int batch, Function function) {
  std::vector<double> timings;
  timings.reserve(101);
  for (int n = 0; n < 101; ++n) {
    timings.push_back(measure(batch, function));
  }
  std::sort(timings.begin(), timings.end());
  std::cout << label << " batch " << batch << " p50_ns " << timings[50] << " p99_ns " << timings[99]
            << "\n";
}

void sample(
    plugin::PluginManager & manager, plugin::EventLoop & loop, const std::string & language) {
  const auto calculator = "calculator_" + language;
  const auto processor = "processor_" + language;
  const auto service = "async_" + language;
  const auto events = "events_" + language;
  const auto load = measure(1, [&] {
    for (const auto & id : {calculator, processor, service, events}) {
      manager.activate(id);
    }
  });
  std::cout << language << " activation_ns " << load << "\n";
  {
    auto math = manager.get_shared<media::Calculator>(calculator);
    auto async = manager.create<media::AsyncService>(service);
    auto source = manager.create<media::EventSource>(events);
    distribution(language + " call", 10000, [&] { require(math.add(7, 4) == 11); });
    auto data = manager.create<media::DataProcessor>(processor);
    for (const unsigned size : {4096U, 1048576U}) {
      std::vector<uint8_t> bytes(size);
      for (unsigned i = 0; i < size; ++i) {
        bytes[i] = static_cast<uint8_t>(i * 17U + i / 256U);
      }
      auto input = media::packet(bytes);
      require(media::process(data, input.get()) == bytes);
      distribution(language + " bytes_" + std::to_string(size), 1, [&] {
        const auto output = media::process(data, input.get());
        require(output.size() == size && output.back() == bytes.back());
      });
    }
    distribution(language + " cancel", 1, [&] {
      bool done = false;
      auto task = media::submit(
          async, 9, [&](int32_t status, int64_t) { done = status == MEDIA_CANCELLED; });
      require(task.cancel());
      wait(loop, done);
    });
    for (bool cancel : {false, true}) {
      std::vector<double> samples;
      std::vector<double> retirement;
      for (int i = 0; i < 101; ++i) {
        bool done = false;
        const auto start = Clock::now();
        auto begin = start;
        {
          auto task = media::submit(async, 9, [&](int32_t code, int64_t value) {
            const auto end = Clock::now();
            require(cancel ? code == MEDIA_CANCELLED : (code == MEDIA_SUCCESS && value == 81));
            samples.push_back(std::chrono::duration<double, std::nano>(end - begin).count());
            done = true;
          });
          if (cancel) {
            begin = Clock::now();
            require(task.cancel());
          }
          wait(loop, done);
        }
        retirement.push_back(
            std::chrono::duration<double, std::nano>(Clock::now() - start).count());
      }
      std::sort(samples.begin(), samples.end());
      std::sort(retirement.begin(), retirement.end());
      std::cout << language << (cancel ? " cancel_callback" : " submit_callback")
                << " batch 1 p50_ns " << samples[50] << " p99_ns " << samples[99]
                << " submit_to_release_ns " << retirement[50] << "\n";
    }
    const auto before = descriptors();
    for (int block = 0; block < 11; ++block) {
      const auto create = measure(1000, [&] { manager.create<media::DataProcessor>(processor); });
      const auto call = measure(10000, [&] { require(math.add(7, 4) == 11); });
      const auto completion = measure(1000, [&] {
        bool done = false;
        auto task = media::submit(async, 9, [&](int32_t status, int64_t value) {
          require(!done && status == MEDIA_SUCCESS && value == 81);
          done = true;
        });
        wait(loop, done);
      });
      const auto event = measure(1000, [&] {
        bool done = false;
        media::Subscription subscription(source, 1, 1, [&](int64_t value) {
          require(!done && !value);
          done = true;
        });
        wait(loop, done);
        require(!subscription.close());
      });
      require(!media::callback_errors);
      std::cout << language << ' ' << block << ' ' << create << ' ' << call << ' ' << completion
                << ' ' << event << resident() << "\n";
    }
    std::cout << language << " fd_before " << before << " fd_after " << descriptors() << "\n";
  }
  const auto stop = measure(1, [&] {
    for (const auto & id : {calculator, processor, service, events}) {
      manager.deactivate(id);
      require(manager.is_drained(id));
    }
  });
  std::cout << language << " stop_ns " << stop << "\n";
}
}  // namespace
int main(int argc, char ** argv) {
  if (argc < 2 || argc > 3) {
    return 2;
  }
  try {
    auto * volatile baseline = &direct;
    distribution("direct", 10000, [&] { require(baseline(7, 4) == 11); });
    plugin::EventLoop loop;
    const auto begin = Clock::now();
    plugin::PluginManager manager(argv[1], true);
    std::cout << "scan_ns "
              << std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count()
              << "\n";
    manager.register_interface<media::Calculator>();
    manager.register_interface<media::DataProcessor>();
    manager.register_interface<media::AsyncService>();
    manager.register_interface<media::EventSource>();
    std::cout << "language block create_ns call_ns completion_ns event_ns RSS\n";
    for (const auto * language : {"c", "cpp", "python"}) {
      if (argc == 2 || std::string_view(argv[2]) == language) {
        sample(manager, loop, language);
      }
    }
  } catch (const std::exception & error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
