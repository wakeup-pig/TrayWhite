#include "traywhite/core/color_policy.h"
#include <cassert>
#include <limits>
using namespace traywhite;
int main() {
    const SurfaceSample dark{Surface::MainTaskbar, 0.10, true};
    const SurfaceSample light{Surface::MainTaskbar, 0.90, true};
    const SurfaceSample unknown{Surface::MainTaskbar, 0.0, false};
    const SurfaceSample nan{Surface::MainTaskbar, std::numeric_limits<double>::quiet_NaN(), true};
    assert(ColorPolicy::Decide(DisplayMode::Auto, dark, IconColor::Black) == IconColor::White);
    assert(ColorPolicy::Decide(DisplayMode::Auto, light, IconColor::White) == IconColor::Black);
    assert(ColorPolicy::Decide(DisplayMode::Auto, dark, IconColor::White) == IconColor::White);
    assert(ColorPolicy::Decide(DisplayMode::Auto, light, IconColor::Black) == IconColor::Black);
    assert(ColorPolicy::Decide(DisplayMode::ForceWhite, dark, IconColor::Black) == IconColor::White);
    assert(ColorPolicy::Decide(DisplayMode::ForceBlack, light, IconColor::White) == IconColor::Black);
    assert(ColorPolicy::Decide(DisplayMode::Auto, unknown, IconColor::Black) == IconColor::Black);
    assert(ColorPolicy::Decide(DisplayMode::Auto, nan, IconColor::White) == IconColor::White);
}
