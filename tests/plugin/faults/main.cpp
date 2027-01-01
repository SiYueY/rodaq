#include <plugin/plugin.hpp>
#include <media/media.hpp>
#include <scalar/scale.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string_view>

namespace {
void require(bool value, const char * message) {
  if (!value) {
    throw std::runtime_error(message);
  }
}

template <typename Error, typename Call>
void reject(int32_t code, Call call) {
  try {
    call();
  } catch (const Error & error) {
    if (error.code() != code) {
      throw;
    }
    return;
  }
  throw std::runtime_error("Missing rejection");
}

void verify_loaders(const std::filesystem::path & dir) {
  const auto sentinel = dir / "imported";
  auto candidate = [&](const std::string & id, bool mismatch) {
    std::ofstream file(dir / (id + ".plugin"));
    file << "[Plugin]\nModule=" << id << "\nName=" << id
         << "\nX-Language=native\nX-Platform=1\nX-Contract=com.example.scalar.Scale\nX-Major=1\nX-"
            "Minor=0\n";
    if (mismatch) {
      file << "Loader=python\n";
      std::ofstream(dir / (id + ".py"))
          << "from pathlib import Path\nPath(__file__).with_name('imported').touch()\n";
    } else {
      file << "Depends=disallowed;\n";
    }
  };
  candidate("disallowed", true);
  candidate("indirect", false);
  plugin::PluginManager first(dir);
  plugin::PluginManager enabled(dir, true);
  plugin::PluginManager last(dir);
  candidate("disallowed_later", true);
  std::ofstream(dir / "shadow.plugin")
      << "[Plugin]\nModule=shadow\nName=shadow\nX-Language=python\nLoader=python\n"
         "X-Platform=1\nX-Contract=com.example.scalar.Scale\nX-Major=1\nX-Minor=0\n";
  std::filesystem::create_directories(dir / "shadow");
  for (const auto & path : {dir / "shadow.py", dir / "shadow/__init__.py"}) {
    std::ofstream(path) << "from pathlib import Path\nPath(r'" << sentinel.string()
                        << "').touch()\n";
  }
  std::ofstream(dir / "uses_shadow.plugin")
      << "[Plugin]\nModule=uses_shadow\nName=parent\nX-Language=native\nDepends=shadow;\n"
         "X-Platform=1\nX-Contract=com.example.scalar.Scale\nX-Major=1\nX-Minor=0\n";
  for (auto * manager : {&first, &enabled, &last}) {
    manager->register_interface<scalar::Scale>();
    manager->rescan();
    for (const auto * id : {"disallowed", "indirect", "disallowed_later"}) {
      reject<plugin::PluginError>(PLUGIN_LOAD, [&] { manager->activate(id); });
    }
    if (manager == &enabled) {
      for (const auto * id : {"uses_shadow", "shadow"}) {
        try {
          manager->activate(id);
          throw std::runtime_error("Ambiguous entry accepted after rescan");
        } catch (const plugin::PluginError & error) {
          require(
              error.code() == PLUGIN_LOAD &&
                  std::string(error.what()).find("Ambiguous Python entry") != std::string::npos,
              "Missed Python entry conflict");
        }
      }
    }
    manager->activate("scalar_c");
    require(manager->create<scalar::Scale>("scalar_c").apply(21) == 42, "Native unavailable");
  }
  require(!std::filesystem::exists(sentinel), "Unexpected Python import");
}

void verify_missing_dependency(const std::filesystem::path & dir) {
  for (const auto * order : {"absent;", "async_c;absent;", "absent;async_c;"}) {
    auto declare = [&](const char * id, const char * dependencies) {
      std::ofstream(dir / (std::string(id) + ".plugin"))
          << "[Plugin]\nModule=" << id
          << "\nName=test\nX-Language=native\nX-Platform=1\n"
             "X-Contract=com.example.media.Calculator\nX-Major=2\nX-Minor=2\nDepends="
          << dependencies << "\n";
    };
    declare("root", "branch;");
    declare("branch", order);
    plugin::PluginManager manager(dir);
    manager.register_interface<media::Calculator>();
    manager.register_interface<media::AsyncService>();
    try {
      manager.activate("root");
      throw std::runtime_error("Missing dependency accepted");
    } catch (const plugin::PluginError & error) {
      require(
          error.code() == PLUGIN_MISSING && error.plugin_id() == "root" &&
              error.interface_id().empty() &&
              std::string_view(error.what()).find("root -> branch -> absent") !=
                  std::string_view::npos,
          "Failure attributed to sibling");
    }
    require(manager.is_drained("async_c"), "Preflight loaded a sibling");
  }
}

void verify_errors(plugin::PluginManager & manager) {
  const void * table = nullptr;
  for (uint32_t length : {0U, 7U, 9U, 24U}) {
    require(
        media_calculator_query(2, 0, 1, length, &table) == MEDIA_ABI && !table, "Bad table length");
  }
  require(
      media_calculator_query(2, 0, 1, sizeof(void *), &table) == 0 && table, "Prefix unavailable");
  require(
      media_calculator_query(2, 0, 2, sizeof(void *), &table) == MEDIA_ABI && !table, "Bad index");
  for (const std::string id : {"fault_c", "fault_cpp", "fault_python"}) {
    manager.activate(id);
    auto calculator = manager.get_shared<media::Calculator>(id);
    reject<media::Error>(MEDIA_INVALID, [&] { calculator.add(11, 0); });
    reject<media::Error>(MEDIA_EXCEPTION, [&] { calculator.add(999, 0); });
    if (id != "fault_c") {
      reject<media::Error>(MEDIA_EXCEPTION, [&] { calculator.add(0, 0); });
      reject<media::Error>(MEDIA_EXCEPTION, [&] { calculator.sub(1, 1); });
      require(calculator.mul(1, 2) == 0, "Successful zero");
    }
  }
  reject<plugin::PluginError>(PLUGIN_FAILED, [&] { manager.activate("broken_cpp"); });
  reject<plugin::PluginError>(PLUGIN_CONTRACT, [&] { manager.activate("broken_python"); });
  require(
      manager.is_drained("broken_python") && manager.is_drained("broken_cpp"), "Constructor leak");
  reject<plugin::PluginError>(PLUGIN_CONTRACT, [&] { manager.activate("wrong_level"); });
  reject<plugin::PluginError>(PLUGIN_ABI, [&] { manager.activate("wrong_major"); });
  for (const std::string id : {"bad_static", "bad_class", "bad_async", "bad_arity", "bad_import"}) {
    reject<plugin::PluginError>(PLUGIN_LOAD, [&] { manager.activate(id); });
  }
  std::cout << "errors: 11 13 0 construction version signature import\n";
}

void retain_task(plugin::PluginManager & manager, plugin::EventLoop & loop) {
  manager.activate("async_c");
  auto service = manager.create<media::AsyncService>("async_c");
  std::optional<media::Task> retained(media::submit(service, 2, [](int32_t, int64_t) {}));
  while (loop.step()) {
  }
  manager.deactivate("async_c");
  service = manager.create<media::AsyncService>("async_cpp");
  require(!manager.is_drained("async_c"), "Lost completed task");
  retained.reset();
  require(manager.is_drained("async_c"), "Task leaked");
  std::cout << "retained completed task\n";
}

void events(plugin::PluginManager & manager, plugin::EventLoop & loop) {
  manager.activate("bad_event");
  auto source = manager.create<media::EventSource>("bad_event");
  media_stream_t * foreign = nullptr;
  {
    plugin::EventLoop nested;
    foreign = media_stream_new(
        7, 1, [](void *, int64_t) { std::terminate(); }, nullptr, nullptr);
  }
  reject<media::Error>(MEDIA_BUSY, [&] { source.subscribe(foreign, 1); });
  require(source.limit(0) == 0, "Provider entered before admission");
  media_stream_close(foreign);
  media_release(foreign);

  int calls = 0;
  auto listener = [&](int64_t) {
    ++calls;
    throw std::runtime_error("Listener");
  };
  reject<media::Error>(
      MEDIA_BUSY, [&] { media::Subscription overflow(source, 7, 2, listener, 1); });
  while (loop.step()) {
  }
  require(!calls && source.limit(0) == 1, "Partial notification or missing provider call");
  {
    media::Subscription active(source, 8, 1, listener, 1);
    while (loop.step()) {
    }
    require(calls == 1 && media::callback_errors == 1, "Listener exception");
  }
  auto busy = manager.create<media::EventSource>("bad_event");
  auto token = std::make_shared<int>(0);
  std::weak_ptr<int> weak = token;
  media::Subscription failed(busy, 98, 1, [token](int64_t) {});
  token.reset();
  require(
      failed.close() == MEDIA_BUSY && failed.close() == MEDIA_BUSY && weak.expired(),
      "Provider failure retained a capture");
  require(media::Subscription::stop_failure(busy, 98) == MEDIA_BUSY, "Lost stop failure");
  media::Subscription bad(source, 99, 1, listener);
  require(bad.close() == MEDIA_KEY && bad.close() == MEDIA_KEY, "Stop failure");
  require(
      media::Subscription::stop_failure(source, 99) == MEDIA_KEY &&
          media::Subscription::stop_failure(source, 8) == MEDIA_OK,
      "bad_event key 99: incorrect retained failure");
  reject<media::Error>(MEDIA_BUSY, [&] { media::Subscription retry(source, 7, 1, listener); });
  manager.deactivate("bad_event");
  require(!manager.is_drained("bad_event"), "Unsafe reuse after failed stop");
  std::cout << "events: overflow retry quarantine\n";
}

void intermediate(plugin::PluginManager & manager, plugin::EventLoop & loop) {
  for (const char * id : {"processor_middle", "events_middle", "async_middle"}) {
    manager.activate(id);
  }
  auto processor = manager.create<media::DataProcessor>("processor_middle", 1);
  auto data = media::packet({3, 4}, 11);
  require(processor.checksum(data.get()) == 18, "2.1 checksum");
  auto source = manager.create<media::EventSource>("events_middle", 1);
  require(source.limit(4) == 64, "2.1 limit");
  auto async = manager.create<media::AsyncService>("async_middle", 1);
  int count = 0;
  auto task = media::submit(async, 9, [&](int32_t status, int64_t value) {
    require(status == MEDIA_SUCCESS && value == 81, "2.1 square");
    ++count;
  });
  while (loop.step()) {
  }
  require(count == 1 && !task.cancel(), "2.1 callback count");
}

void packets() {
  auto output = std::shared_ptr<media_output_t>(media_output_new(), media_release);
  const uint8_t * data = nullptr;
  uint32_t length = 0;
  require(media_output_read(output.get(), &data, &length) == MEDIA_INVALID, "Missing write");
  require(!media_output_write(output.get(), nullptr, 0), "Empty write");
  require(media_output_write(output.get(), nullptr, 0) == MEDIA_INVALID, "Duplicate write");
  require(media_output_read(output.get(), &data, &length) == MEDIA_INVALID, "Corrupt output");
  require(!media_packet_new("\xff", 0, nullptr, 0), "Invalid UTF-8");
}
}  // namespace
int main(int argc, char ** argv) {
  if (argc != 2 && argc != 3) {
    return 2;
  }
  try {
    verify_loaders(argv[1]);
    verify_missing_dependency(argv[1]);
    plugin::EventLoop loop;
    plugin::PluginManager manager(argv[1], true);
    manager.register_interface<media::Calculator>();
    manager.register_interface<media::AsyncService>();
    manager.register_interface<media::EventSource>();
    manager.register_interface<scalar::Scale>();
    manager.register_interface<media::DataProcessor>();
    if (argc == 3) {
      manager.activate("bad_event");
      auto subscription = std::make_unique<media::Subscription>(
          manager.create<media::EventSource>("bad_event"), 1, 1, [](int64_t) {});
      plugin::EventLoop nested;
      std::set_terminate([] { std::_Exit(71); });
      subscription.reset();
      return 0;
    }
    intermediate(manager, loop);
    verify_errors(manager);
    packets();
    manager.activate("async_cpp");
    retain_task(manager, loop);
    for (int i = 0; i < 50; ++i) {
      manager.activate("scalar_python");
      require(manager.create<scalar::Scale>("scalar_python").apply(8) == 16, "Python reactivation");
      manager.deactivate("scalar_python");
      require(manager.is_drained("scalar_python"), "Python retained");
    }
    manager.activate("gc_probe");
    for (int i = 0; i < 20; ++i) {
      auto instance = manager.create<scalar::Scale>("gc_probe");
      require(instance.apply(4) == 8, "Cyclic GC");
    }
    manager.deactivate("gc_probe");
    require(manager.is_drained("gc_probe"), "GC drain");
    // A separate plugin invokes collect() without constructing another Probe.
    manager.activate("gc_collect");
    require(manager.create<scalar::Scale>("gc_collect").apply(0) == 20, "Final Python cycle");
    plugin::PluginManager other(argv[1]);
    other.register_interface<scalar::Scale>();
    reject<plugin::PluginError>(PLUGIN_LOAD, [&] { other.activate("scalar_python"); });
    events(manager, loop);
  } catch (const std::exception & error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
