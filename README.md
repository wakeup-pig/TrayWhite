# TrayWhite V3

TrayWhite is a lightweight Windows 11 tray-appearance research utility. The target delivery is one portable `TrayWhite.exe`; no installer is produced.

## Required user scope

Keep Windows in Light mode and adapt only these elements to the effective background behind them:

1. Clock
2. Date
3. Wi-Fi
4. Native Windows volume
5. Chinese IME indicator
6. WeChat input-method icon (dark surface: white ring + black center glyph; light surface: black ring + white center glyph)
7. EarTrumpet (separate from native Windows volume)
8. Notification-area overflow chevron

Battery, microphone, and unrelated third-party tray icons are out of scope. Main taskbar and overflow flyout must be evaluated independently. The final behavior must be fast, synchronized, stable, and must not break clicks or menus.

## Current implementation status — not a finished release

Implemented:
- Minimal Win32 tray host and Chinese context menu.
- Single-instance guard.
- Optional per-user startup registration (enabled on first launch).
- Log output to the user's Downloads folder, with a temporary-folder fallback.
- Read-only Microsoft UI Automation inspection of Explorer's main taskbar and overflow flyout. It records exposed element names, class names, control types, native handles, and bounding rectangles for engineering diagnostics.
- CI builds a single portable EXE artifact; no setup installer or ZIP package is generated.

Not implemented:
- Actual background sampling/classification connected to live tray targets.
- Recoloring of clock/date, Wi-Fi, native volume, Chinese IME, WeChat IME, EarTrumpet, or overflow chevron.
- Independent adaptive color state for the main taskbar and overflow flyout.
- Explorer restart recovery and visual restoration behavior.

**Do not treat this build as the requested finished utility.** UI Automation is an accessibility/inspection interface, not a general API for changing the drawing color of Explorer or another process's tray icon. Shell_NotifyIcon modifies the icon registered by the calling application; it does not provide a supported way to rewrite arbitrary third-party tray icons. Each requested target requires a separately validated implementation strategy.

## Diagnostics

Run TrayWhite and inspect `%USERPROFILE%\\Downloads\\TrayWhite.log`. The inspector periodically logs the UI Automation raw-view tree exposed for `Shell_TrayWnd` and `NotifyIconOverflowWindow`. If a surface or element is not exposed by the Windows build, the log will show that limitation.

## Build

```powershell
cmake -S . -B build -A x64 -DBUILD_TESTING=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```
