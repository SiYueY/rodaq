#ifndef PLUGIN_PLUGIN_ERROR_HPP_
#define PLUGIN_PLUGIN_ERROR_HPP_

#include <plugin/plugin_error.h>
#include <stdexcept>
#include <string>

namespace plugin {
/// Owned diagnostic. Remains valid after the originating manager is destroyed.
class PluginError : public std::runtime_error {
public:
  explicit PluginError(
      int32_t code, const std::string & message, const std::string & operation = {},
      const std::string & id = {}, const std::string & interface_id = {}, bool cleanup_only = false)
  : std::runtime_error(message),
    code_(code),
    plugin_id_(id),
    interface_id_(interface_id),
    operation_(operation),
    cleanup_only_(cleanup_only) {}
  /// Platform status from plugin_error.h.
  int32_t code() const noexcept { return code_; }
  /// Empty for calls unrelated to a specific module.
  const std::string & plugin_id() const noexcept { return plugin_id_; }
  /// Empty when no contract was available.
  const std::string & interface_id() const noexcept { return interface_id_; }
  /// Operation which failed.
  const std::string & operation() const noexcept { return operation_; }
  /// True when new work must stop until a controlled restart.
  bool cleanup_only() const noexcept { return cleanup_only_; }

private:
  int32_t code_;
  std::string plugin_id_;
  std::string interface_id_;
  std::string operation_;
  bool cleanup_only_;
};
}  // namespace plugin

#endif  // PLUGIN_PLUGIN_ERROR_HPP_
