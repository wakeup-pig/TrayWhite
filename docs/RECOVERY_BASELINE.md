# TrayWhite native clock recovery baseline

## Recovery baseline
- Branch: `recovery/native-clock-run81`
- Baseline commit: `78947ddccbe5ed643232382866703ee3f4e70907`
- Historical successful build: GitHub Actions Run #81
- The baseline uses Explorer XAML TextBlock.Foreground updates for the native clock elements named `TimeInnerTextBlock` and `DateInnerTextBlock`.
- It does not use screenshot capture, pixel masks, substitute glyph drawing, or overlay windows to redraw the clock.

## Fixed product requirements
1. Detect the actual taskbar background luminance and automatically choose white text on dark backgrounds and black text on light backgrounds.
2. Preserve native Windows time/date glyph rendering. No screenshot overlays, no bitmap replacement, no fake glyphs, and no blur.
3. Do not regress the original clock/date behavior while adding support for other tray items.
4. Any future tray-item support must be individually identified and must not use broad matching of generic UIA nodes.
5. **All WeChat-related icons are strictly out of scope and must remain completely unchanged.** This includes both the WeChat Input Method icon and the WeChat application icon. Preserve their original colors and appearance. Never recolor, overlay, redraw, mask, or otherwise modify them.
6. Battery and microphone icons are out of scope.
7. The product should remain lightweight, with Chinese UI/menu labels and startup enabled by default.

## Acceptance gates
- First verify that the baseline compiles and produces both `TrayWhite.exe` and `TrayWhiteExplorerAdapter.dll`.
- Do not describe a CI success as proof of on-device correctness.
- Before adding further tray targets, verify native clock/date behavior on the user's Windows 11 system.
- Any future change that can affect clock/date rendering must preserve the exact native text rendering and pass a regression check.
