#pragma once
#include <string_view>

namespace traywhite {
class Logger final {
public:
    static void Write(std::string_view level, std::wstring_view message) noexcept;
};
}
