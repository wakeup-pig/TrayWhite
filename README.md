# TrayWhite V3

TrayWhite is a lightweight Windows 11 tray-appearance utility. Delivery is one portable `TrayWhite.exe`; no installer is generated.

## Target scope

Keep Windows in Light mode and adapt the following elements to the effective background behind them:

1. Clock and date
2. Wi-Fi / network
3. Native Windows volume
4. Chinese IME language indicator (preserve the visible 中/英 state)
5. EarTrumpet (separate target from native volume)
6. Notification-area overflow chevron

WeChat Input Method is explicitly excluded and is never modified.

The main taskbar and the overflow flyout are sampled independently. Battery, microphone, and unrelated third-party tray icons are out of scope.

## Implementation in this build

- Samples taskbar and overflow surface pixels every 100 ms and applies a hysteresis-based black/white decision independently to each surface.
- Uses Microsoft UI Automation to discover Windows 11 XAML taskbar elements. It uses explicit class identities for known controls (`SystemTray.AccentButton` for network, `SystemTray.OmniButtonCenter` / `SystemTray.OmniButtonRight` for the volume slot, `SystemTray.OmniButton` for the clock, language-content classes for the IME, and `SystemTray.ChevronIconView` for the overflow glyph). Generic `SystemTray.NormalButton` and generic `AdaptiveTextBlock` are not treated as target identities.
- A recognized button's identity is inherited by its visual descendants; the smallest valid image/path/text bounds are preferred for glyph targets, rather than painting over the entire button hit-area.
- Creates non-activating, click-through layered overlays positioned immediately above the relevant Explorer surface in the Z-order. The overlays are unowned top-level windows, avoiding cross-process parent/owner relationships and input-queue attachment. They replace only recognized target rectangles and leave other tray icons untouched; no code is injected into Explorer or third-party processes.
- Recolors the captured original glyph pixels instead of drawing substitute Wi-Fi, speaker, EarTrumpet, or chevron artwork. A local background estimate is used to retain the source silhouette and anti-aliased edges. Clock/date and IME text are recolored in place using the same pixel-mask pipeline.
- Supports Auto / Force Black / Force White in the Chinese tray menu.
- Logs UTF-8 diagnostics to the Windows Downloads folder as `TrayWhite.log`, with a 4 MB rotation to `TrayWhite.previous.log`.
- Builds one portable x64 executable with a static MSVC runtime. The CI artifact contains only `TrayWhite.exe`.

## Validation status

The Windows x64 build and color-policy tests pass in GitHub Actions. This is not yet a fully device-validated release: Windows taskbar accessibility trees and third-party tray labels vary by Windows build and app version. EarTrumpet can only be targeted when its accessible name/help text is exposed. The current renderer captures the original visible pixels and applies a monochrome mask; this still requires on-device visual validation for the user's Windows build and each detected target.

Before calling a release complete, verify on the target Windows 11 PC:
- black TranslucentTB taskbar and white taskbar after full-screen app transitions;
- main taskbar and overflow flyout independently;
- clock/date, network, volume, language indicator, EarTrumpet, and chevron are each detected and aligned;
- left/right click, hover, tooltips, context menus, and flyouts still work;
- Explorer restart and taskbar auto-hide do not leave stale overlays.

Do not treat CI success alone as proof that every target was detected on a user's desktop.

## Diagnostics

Run TrayWhite and inspect:

- `%USERPROFILE%\\Downloads\\TrayWhite.log`
- `%USERPROFILE%\\Downloads\\TrayWhite.previous.log` (after log rotation)

The log records discovered taskbar windows, UI Automation names/classes/automation IDs/help text/bounds, surface luminance, and color-state changes.

## Build

```powershell
cmake -S . -B build -A x64 -DBUILD_TESTING=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```
