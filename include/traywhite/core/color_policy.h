#pragma once
#include <cstdint>

namespace traywhite {
enum class IconColor { Black, White };
enum class DisplayMode { Auto, ForceBlack, ForceWhite };
enum class Surface { MainTaskbar, OverflowFlyout };

struct SurfaceSample {
    Surface surface;
    double luminance; // normalized 0.0 (black) .. 1.0 (white)
    bool valid;
};

class ColorPolicy final {
public:
    static IconColor Decide(DisplayMode mode, const SurfaceSample& sample,
                            IconColor previous, double hysteresis = 0.08) noexcept;
};
}
