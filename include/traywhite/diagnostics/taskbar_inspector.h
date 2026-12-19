#pragma once

namespace traywhite {
// Diagnostic-only discovery of Explorer taskbar surfaces through Microsoft UI Automation.
// This deliberately does not mutate Explorer controls or third-party icon data.
class TaskbarInspector final {
public:
    static void Start() noexcept;
    static void Stop() noexcept;
};
}
