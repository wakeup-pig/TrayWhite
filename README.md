# TrayWhite

TrayWhite is a lightweight Windows 11 system-tray appearance utility.

## Project reset

This repository is the clean V2 development baseline. Previous implementations are intentionally not carried forward. The current code is a small, buildable Win32 foundation; it is not yet the finished tray-color adaptation product.

## Product direction

- Keep Windows in Light mode and remain compatible with transparent taskbars (including TranslucentTB).
- In Auto mode, determine the effective background luminance independently for the main taskbar and each overflow flyout.
- Adapt only explicitly supported tray targets: Windows clock/date, Wi-Fi, native volume, Chinese IME indicator, EarTrumpet icon, and the overflow chevron.
- Treat EarTrumpet and Windows native volume as separate targets.
- Do not recolor unlisted third-party tray icons. Battery and microphone are out of scope.
- Provide Auto, Force White, and Force Black modes; default to Auto.
- Keep transitions fast, synchronized, and free of visible flicker.
- Restore modified state on exit and recover after Explorer restarts.
- Provide a Chinese tray context menu and start-with-Windows option.
- Write diagnostic logs under the current user's Downloads directory, with a safe fallback.

## Architecture

```
src/
  app/          Win32 process lifetime, message loop, single-instance guard
  tray/         Tray icon and menu
  settings/     Mode and startup preferences
  platform/     Windows/Explorer integration adapters
  detection/    Background luminance sampling and per-surface state
  targets/      Explicit target adapters (native volume, IME, EarTrumpet, etc.)
  diagnostics/  Rotating log writer (Downloads)
tests/          Unit tests for luminance decisions and state transitions
```

Implementation rules:
1. Prefer documented Win32 APIs; isolate undocumented Explorer/UIA behavior behind adapters.
2. Never use one global brightness state for independent surfaces.
3. Separate detection, decision, and target-application stages.
4. Add target adapters incrementally and verify each on the user's Windows build.
5. A successful CI build is not proof of correct in-session rendering.

## Build

Windows 11 / Windows Server 2022 runner with CMake and MSVC:

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
```

GitHub Actions builds the x64 Release executable on each push and pull request.
