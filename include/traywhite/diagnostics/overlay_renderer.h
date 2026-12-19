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
    WifiVolumeGroup,
    ChineseIme,
    WeChatIme,
    EarTrumpet,
    OverflowChevron
};

struct OverlayTarget {
    HWND parent{};
    RECT screenRect{};
    OverlayKind kind{};
    Surface surface{Surface::MainTaskbar};
    IconColor color{IconColor::Black};
    std::wstring accessibleName;
};

class OverlayRenderer final {
public:
    static void Update(const std::vector<OverlayTarget>& targets) noexcept;
    static void SetSurfaceColors(IconColor main, IconColor overflow) noexcept;
    static void Refresh() noexcept;
    static void Clear() noexcept;
};
}
