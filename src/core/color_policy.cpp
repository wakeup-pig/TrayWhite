#include "traywhite/core/color_policy.h"
#include <algorithm>

namespace traywhite {
IconColor ColorPolicy::Decide(DisplayMode mode, const SurfaceSample& sample,
                              IconColor previous, double hysteresis) noexcept {
    if (mode == DisplayMode::ForceBlack) return IconColor::Black;
    if (mode == DisplayMode::ForceWhite) return IconColor::White;
    if (!sample.valid) return previous;

    const double threshold = std::clamp(0.50, 0.10, 0.90);
    const double band = std::clamp(hysteresis, 0.0, 0.25);
    if (previous == IconColor::White && sample.luminance < threshold + band)
        return IconColor::White;
    if (previous == IconColor::Black && sample.luminance > threshold - band)
        return IconColor::Black;
    return sample.luminance >= threshold ? IconColor::Black : IconColor::White;
}
}
