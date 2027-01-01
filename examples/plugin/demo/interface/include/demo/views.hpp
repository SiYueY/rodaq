#ifndef DEMO_VIEWS_HPP_
#define DEMO_VIEWS_HPP_
#include <demo/flow.h>
#include <plugin/plugin_error.hpp>

namespace demo {
class Input {
public:
  explicit Input(demo_input_t * input) : input_(input) {}
  int64_t compute() const {
    int64_t result = 0;
    auto status = demo_input_compute(input_, &result);
    if (status) {
      throw plugin::PluginError(status, "Service invocation failed");
    }
    return result;
  }

private:
  demo_input_t * input_;
};
}  // namespace demo
#endif
