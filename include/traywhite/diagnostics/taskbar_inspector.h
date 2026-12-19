#pragma once

#include <windows.h>

namespace traywhite {
inline constexpr UINT kTrayWhiteTargetsMessage = WM_APP + 11;
inline constexpr UINT kTrayWhiteColorsMessage = WM_APP + 12;
// Diagnostic-only discovery of Explorer taskbar surfaces through Microsoft UI Automation.
// This deliberately does not mutate Explorer controls or third-party icon data.
class TaskbarInspector final {
public:
    static void Start(HWND owner) noexcept;
    static void Stop() noexcept;
};
}
