# TrayWhite V3

A clean-room Windows 11 tray appearance utility. The previous implementation has been removed from the current source tree; Git history is intentionally retained.

## User requirements

- Keep Windows in Light mode; support transparent taskbars such as TranslucentTB.
- Detect the effective background independently for the main taskbar and overflow flyout.
- Adapt only these targets: clock/date, Wi-Fi, native Windows volume, Chinese IME indicator, EarTrumpet, and overflow chevron.
- EarTrumpet and native Windows volume are separate targets.
- Leave unrelated third-party icons unchanged. Battery and microphone are out of scope.
- Auto / force white / force black modes; Auto is the default.
- Fast, synchronized transitions without flicker or long delays.
- Chinese tray menu, optional startup, Explorer restart recovery, and restoration on exit.
- Logs automatically under the user's Downloads folder, with a safe fallback.

## Current status

V3 is a new, minimal Win32 application shell plus a color-decision core and CI. It is **not yet the finished color-adaptation utility**. Explorer surface detection and each icon-target adapter must be implemented and validated on a real Windows 11 session before release.

## Build

```powershell
cmake -S . -B build -A x64 -DBUILD_TESTING=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

GitHub Actions runs the x64 build and unit tests on every push to `main`.
