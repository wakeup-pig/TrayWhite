# TrayWhite — Windows x64 engineering prototype

> **Status: diagnostic prototype, not a finished tray recoloring utility.**
> This build does not yet recolor the native Windows 11 clock/date/network/volume/battery controls. Do not use it as evidence that the requested feature is implemented.

## Current prototype behavior

- Creates a small Win32 tray application with an Auto / White / Black menu.
- Registers the executable in the current user's Run key when it starts.
- Samples one pixel near the bottom-right of the primary monitor and records luminance diagnostics.
- Can inspect the native taskbar window through Microsoft UI Automation.
- Logs Windows version/build, primary and secondary taskbar window classes, HWNDs, PIDs, window bounds, monitor bounds, and child HWND information.
- Enumerates Explorer's loaded taskbar-related modules (module names and paths) for primary and secondary taskbars to aid version-aware integration research.
- Logs UI Automation control type, process ID, control/content flags, class name, automation ID, framework ID, accessible name, and bounding rectangle for up to 500 primary-taskbar descendants, and inspects UI Automation descendants of each secondary taskbar (up to 300 per secondary taskbar).
- Opens the diagnostic log after the inspection.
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

The diagnostic is read-only. It does not inject code into Explorer, modify XAML styles, or change native tray colors.

## Not implemented

- Native XAML foreground/color modification for clock, date, network, volume, and battery.
- Automatic light/dark taskbar background classification suitable for production.
- Correct behavior across fullscreen applications, multiple monitors, and dynamic wallpaper/transparency changes.
- Explorer restart detection and reinitialization of the app's own notification-area icon (implemented; native recoloring reinitialization is not implemented).
- Reliable restoration of native XAML values on exit.
- Compatibility validation on Windows 11 26H2 build 26300.10251 with TranslucentTB.

## Engineering constraints

The native taskbar is hosted by Explorer and contains XAML elements. UI Automation can help identify accessible elements, but it does not provide a general-purpose API for changing their XAML properties. A production implementation needs a version-aware and reversible integration with the Explorer-hosted XAML tree. Private offsets or undocumented hooks must be isolated, validated against the target build, and guarded so unsupported layouts fail safely rather than destabilizing Explorer.

Do not claim native recoloring is complete until the implementation has been exercised on the target Windows build and the original tray interactions and colors are verified after mode changes, fullscreen transitions, Explorer restarts, and application exit.
