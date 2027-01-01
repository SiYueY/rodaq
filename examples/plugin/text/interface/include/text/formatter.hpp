#ifndef TEXT_FORMATTER_HPP_
#define TEXT_FORMATTER_HPP_
#include <text/formatter.h>
#include <plugin/plugin_error.hpp>
#include <cstddef>
#include <memory>
#include <utility>

namespace plugin {
class PluginManager;
}
namespace text {
/// ASCII case conversion preserves non-ASCII UTF-8 bytes. Reject embedded NUL.
class Formatter {
public:
  std::string upper(const std::string & input) const { return call(input, false); }
  std::string lower(const std::string & input) const { return call(input, true); }

private:
  friend class plugin::PluginManager;
  static constexpr const char * interface_id = "org.example.text.Formatter";
  static constexpr uint32_t major_version = 1;
  static constexpr uint32_t minor_version = 1;
  static constexpr bool is_shared = false;
  static const plugin_interface_t * get_descriptor() { return text_formatter_descriptor(); }

  explicit Formatter(std::shared_ptr<void> instance) : instance_(std::move(instance)) {
    extended_ = get_descriptor()->minor_version >= 1;
    const auto size =
        extended_ ? sizeof(text_formatter_ops_t) : offsetof(text_formatter_ops_t, lower);
    if (text_formatter_query(1, extended_, 1, size, &methods_) || !methods_) {
      throw plugin::PluginError(PLUGIN_ABI, "Invalid text method table");
    }
  }
  std::string call(const std::string & input, bool lower) const {
    if (input.find('\0') != std::string::npos) {
      throw plugin::PluginError(PLUGIN_INVALID, "Embedded NUL");
    }
    if (lower && !extended_) {
      throw plugin::PluginError(PLUGIN_UNSUPPORTED, "No lower method");
    }
    char * result = nullptr;
    const auto status =
        (lower ? methods_->lower : methods_->upper)(instance_.get(), input.c_str(), &result);
    if (status) {
      throw plugin::PluginError(status, "Text conversion failed");
    }
    std::unique_ptr<char, decltype(&text_free)> owned(result, text_free);
    return std::string(owned.get());
  }
  std::shared_ptr<void> instance_;
  const text_formatter_ops_t * methods_ = nullptr;
  bool extended_ = false;
};
}  // namespace text
#endif
