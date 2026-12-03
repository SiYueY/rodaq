#include "config.hpp"

#include <array>
#include <iostream>
#include <string_view>

int main() {
    std::array<char, 512 * 1024 + 1> bytes{};
    std::cin.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    const auto size = static_cast<std::size_t>(std::cin.gcount());
    if (size == bytes.size()) {
        return 2;
    }
    const auto parsed = rodaq::ros2_acquisition::parse_config(std::string_view(bytes.data(), size));
    if (!parsed.ok()) {
        std::cout << parsed.status().message() << '\n';
        return 1;
    }
    return 0;
}
