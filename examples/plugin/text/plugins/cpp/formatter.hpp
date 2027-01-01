#ifndef EXAMPLE_FORMATTER_HPP_
#define EXAMPLE_FORMATTER_HPP_
#include <string>
class Formatter {
public:
  std::string upper(std::string text) const {
    for (auto & c : text) {
      if (c >= 'a' && c <= 'z') {
        c -= 'a' - 'A';
      }
    }
    return text;
  }
  std::string lower(std::string text) const {
    for (auto & c : text) {
      if (c >= 'A' && c <= 'Z') {
        c += 'a' - 'A';
      }
    }
    return text;
  }
};
#endif
