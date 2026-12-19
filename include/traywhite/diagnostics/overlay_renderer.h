#pragma once

#include <windows.h>
#include <string>
#include <vector>

#include "traywhite/core/color_policy.h"

namespace traywhite {
enum class OverlayKind {
    ClockDate,
    Wifi,
    Volume,
    ChineseIme,
    WeChatIme,
    EarTrumpet,
    OverflowChevron
};

struct OverlayTarget {
    HWND parent{};
    RECT screenRect{};
    OverlayKind kind{};
    IconColor color{IconColor::Black};
    std::wstring accessibleName;
};

class OverlayRenderer final {
public:
    static void Update(const std::vector<OverlayTarget>& targets) noexcept;
    static void Clear() noexcept;
};
}
