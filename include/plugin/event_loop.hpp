#ifndef PLUGIN_EVENT_LOOP_HPP_
#define PLUGIN_EVENT_LOOP_HPP_

#include <plugin/event_loop.h>
#include <plugin/plugin_error.hpp>
#include <exception>

namespace plugin {
/// Thread-local context scope. Destroy in reverse order, outside dispatch.
class EventLoop {
public:
  /// Push an isolated context by default. Throws PluginError if unavailable.
  explicit EventLoop(bool isolated = true) {
    const auto status = plugin_context_push(isolated, &context_);
    if (status) {
      throw PluginError(status, "Cannot push event context", "push");
    }
  }
  /// Violating owner or stack order is fatal. A context cannot migrate.
  ~EventLoop() noexcept {
    if (plugin_context_pop(context_) != PLUGIN_OK) {
      std::terminate();
    }
  }
  EventLoop(const EventLoop &) = delete;
  EventLoop & operator=(const EventLoop &) = delete;
  EventLoop(EventLoop &&) = delete;
  EventLoop & operator=(EventLoop &&) = delete;
  /// Return whether an event was dispatched. Wrong thread or reentry throws.
  bool step() {
    uint32_t dispatched = 0;
    const auto status = plugin_context_iteration(context_, &dispatched);
    if (status) {
      throw PluginError(status, "Invalid event dispatch", "step");
    }
    return dispatched != 0;
  }

private:
  plugin_context_t * context_ = nullptr;
};
}  // namespace plugin

#endif  // PLUGIN_EVENT_LOOP_HPP_
