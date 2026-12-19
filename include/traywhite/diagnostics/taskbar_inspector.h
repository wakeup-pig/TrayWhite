#pragma once

#include <windows.h>
#include "traywhite/core/color_policy.h"

namespace traywhite {
inline constexpr UINT kTrayWhiteTargetsMessage = WM_APP + 11;
inline constexpr UINT kTrayWhiteColorsMessage = WM_APP + 12;
// Discovers Explorer taskbar surfaces and reports target geometry for a click-through visual overlay.
// It does not inject code into Explorer or modify third-party processes.
class TaskbarInspector final {
public:
    static void Start(HWND owner) noexcept;
    static void SetMode(DisplayMode mode) noexcept;
    static void Stop() noexcept;
};
}
