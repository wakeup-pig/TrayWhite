# TrayWhite — Windows x64 engineering prototype

> **Status: diagnostic prototype, not a finished tray recoloring utility.**
> This build does not yet recolor the native Windows 11 clock/date/network/volume/battery controls. Do not use it as evidence that the requested feature is implemented.

## Current prototype behavior

- Creates a small Win32 tray application with an Auto / White / Black menu.
- Registers the executable in the current user's Run key when it starts.
- Samples a 5-by-3 grid across the primary taskbar surface, estimates background luminance with the median, and applies hysteresis to log an Auto contrast target. This is a detector prototype only; it is not connected to native tray styling.
- Can inspect the native taskbar window through Microsoft UI Automation.
- Logs Windows version/build, primary and secondary taskbar window classes, HWNDs, PIDs, window bounds, monitor bounds, and child HWND information.
- Enumerates Explorer's loaded taskbar-related modules (module names and paths) for primary and secondary taskbars. For `taskbar.dll`, it also records the file version and CodeView PDB GUID/age so build-specific private-symbol availability can be checked.
- Logs UI Automation control type, process ID, control/content flags, class name, automation ID, framework ID, accessible name, and bounding rectangle for up to 500 primary-taskbar descendants, and inspects UI Automation descendants of each secondary taskbar (up to 300 per secondary taskbar).
- Writes timestamped logs with a 1 MB rotation limit, and opens the diagnostic log after inspection.
- Re-registers its own notification-area icon after Explorer broadcasts `TaskbarCreated` following a shell restart.

The UI Automation inspection starts from the actual `Shell_TrayWnd` HWND using `IUIAutomation::ElementFromHandle`, rather than searching the desktop automation tree for a matching AutomationId.

## Build

The GitHub Actions workflow builds a Windows x64 executable using the hosted Windows runner, CMake, and MSVC. A local Visual Studio installation is not required.

1. Open the repository's **Actions** tab.
2. Select **Build TrayWhite (Windows x64)**.
3. Open a successful run and download `TrayWhite-windows-x64-prototype`.
4. Extract the ZIP and run `TrayWhite.exe` on a Windows test machine.

## Collecting taskbar diagnostics

1. Start TrayWhite.
2. Right-click its notification-area icon.
3. Select **Inspect taskbar UI (diagnostic)**.
4. TrayWhite writes the inspection output to:
   `%LOCALAPPDATA%\TrayWhite\traywhite.log`
5. The log opens automatically when the inspection completes.

The diagnostic is read-only. It does not inject code into Explorer, modify XAML styles, or change native tray colors. The taskbar.dll PDB identity is included because the XAML integration approach used by current Windows 11 taskbar mods depends on build-matched private symbols; a missing or mismatched PDB must cause a safe refusal to apply styles.

## Not implemented

- Native XAML foreground/color modification for clock, date, network, volume, and battery.
- Automatic light/dark taskbar background classification suitable for production.
- Production-grade Auto classification across fullscreen applications, multiple monitors, and dynamic wallpaper/transparency changes. The current sampler only inspects the primary taskbar and only reports a proposed contrast mode.
- Reinitialization of native tray recoloring after Explorer restarts (the app re-registers only its own notification-area icon).
- Reliable restoration of native XAML values on exit.
- Compatibility validation on Windows 11 26H2 build 26300.10251 with TranslucentTB.

## Engineering constraints

The native taskbar is hosted by Explorer and contains XAML elements. UI Automation can help identify accessible elements, but it does not provide a general-purpose API for changing their XAML properties. A production implementation needs a version-aware and reversible integration with the Explorer-hosted XAML tree. Private offsets or undocumented hooks must be isolated, validated against the target build, and guarded so unsupported layouts fail safely rather than destabilizing Explorer.

Do not claim native recoloring is complete until the implementation has been exercised on the target Windows build and the original tray interactions and colors are verified after mode changes, fullscreen transitions, Explorer restarts, and application exit.


## Native XAML inspection prototype

- Adds an explicit `Inspect native taskbar XAML (read-only)` command. It also records the current `Foreground` brush for native XAML `TextBlock` and `Control` elements (including date/time nodes), so the next development step can be based on observed runtime brush types and RGBA values rather than assumptions. When selected, it temporarily installs a thread-specific `WH_CALLWNDPROC` hook into the verified Explorer taskbar thread, loads the matching-symbol adapter, requests a one-shot XAML tree inspection, then removes the hook. The adapter refuses to probe when the embedded PDB GUID/Age or expected taskbar symbols do not match.

This is a diagnostic-only operation. It does not change any native taskbar foreground, background, icon, or theme properties. It is not the production recoloring feature.

The foreground diagnostic records element class/name, dimensions, and brush type/RGBA only; it deliberately does not record displayed text contents.
