#pragma once

#include <windows.h>

namespace traywhite {
// Diagnostic-only discovery of Explorer taskbar surfaces through Microsoft UI Automation.
// This deliberately does not mutate Explorer controls or third-party icon data.
class TaskbarInspector final {
public:
    static void Start(HWND owner) noexcept;
    static void Stop() noexcept;
};
}
