#include "traywhite/core/color_policy.h"
#include <algorithm>
#include <cmath>

namespace traywhite {
IconColor ColorPolicy::Decide(DisplayMode mode, const SurfaceSample& sample,
                              IconColor previous, double hysteresis) noexcept {
    if (mode == DisplayMode::ForceBlack) return IconColor::Black;
    if (mode == DisplayMode::ForceWhite) return IconColor::White;
    if (!sample.valid || !std::isfinite(sample.luminance)) return previous;

    constexpr double threshold = 0.50;
    const double band = std::clamp(hysteresis, 0.0, 0.25);
    const double luminance = std::clamp(sample.luminance, 0.0, 1.0);
    if (previous == IconColor::White && luminance < threshold + band)
        return IconColor::White;
    if (previous == IconColor::Black && luminance > threshold - band)
        return IconColor::Black;
    return luminance >= threshold ? IconColor::Black : IconColor::White;
}
}
