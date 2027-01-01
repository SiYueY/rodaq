#ifndef PLUGIN_TOOLS_CPP_ADAPTER_HPP_
#define PLUGIN_TOOLS_CPP_ADAPTER_HPP_
#include <type_traits>

namespace plugin {
/// Used only by the generated author translation unit.
template <typename T>
void * construct() noexcept {
  static_assert(std::is_nothrow_destructible_v<T>, "Plugin destructor must not throw");
  try {
    return new T();
  } catch (...) {
    return nullptr;
  }
}
template <typename T>
void destroy(void * state) noexcept {
  delete static_cast<T *>(state);
}
}  // namespace plugin
#endif
