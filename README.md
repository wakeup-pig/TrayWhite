# TrayWhite — Windows x64 experimental prototype

> **Status: experimental native clock/date text recoloring. Not a finished tray recoloring utility.**
>
> The current prototype attempts to recolor the native Windows 11 clock and date text through an Explorer-hosted XAML adapter. It does not yet recolor the native network, volume, or battery glyphs. Compilation success is not proof of runtime compatibility; validate on a test machine before relying on it.

## Current prototype behavior

- Creates a small Win32 notification-area application with Auto / White / Black modes.
- Registers the executable in the current user's Run key when it starts.
- In Auto mode, samples a 5-by-3 grid over the primary taskbar surface, estimates median background luminance, and uses hysteresis to select white or black clock/date text. This is an experimental detector and has not been validated for all fullscreen, multi-monitor, wallpaper, or transparency conditions.
- Attempts to change only the native clock/date XAML TextBlocks named `TimeInnerTextBlock` and `DateInnerTextBlock`.
- Saves the original Foreground brushes and attempts to restore them when the application exits.
- Uses a thread-specific Explorer `WH_CALLWNDPROC` hook and a separate `TrayWhiteExplorerAdapter.dll` to perform XAML operations on the taskbar UI thread.
- Reinitializes the adapter hooks after Explorer broadcasts `TaskbarCreated`.
- Samples contrast frequently but throttles Explorer color commands to mode changes or a low-frequency recovery refresh.
- Provides UI Automation and XAML diagnostics, including taskbar window/module information and build-specific taskbar PDB identity checks.
- Writes timestamped logs to `%LOCALAPPDATA%\\TrayWhite\\traywhite.log`.

## Not implemented or not yet validated

- Adaptive foreground targeting for the native volume and network/Wi-Fi glyphs, native language text indicator (`中` / `英` / `A`), and the specifically named EarTrumpet notification icon is implemented as an experimental expansion and still requires on-device validation.
- EarTrumpet image-backed icons may ignore `Foreground`; in that case the current build logs the attempted target but does not use bitmap overlays or touch other app icons.
- Runtime confirmation that every target's native foreground can be changed without affecting hover/pressed states or other system-tray items.
- Reliable EarTrumpet recoloring for image-backed notification icons.
- Reliable Auto classification across fullscreen applications, multiple monitors, dynamic wallpapers, and all TranslucentTB configurations.
- Runtime compatibility and stability on Windows 11 26H2 build 26300.10251 with TranslucentTB.
- Explorer restart and application-exit restoration under real-world repeated use.
- A single-file EXE distribution. The EXE and `TrayWhiteExplorerAdapter.dll` must remain together in the same directory.

## Build

GitHub Actions builds Windows x64 binaries using a hosted Windows runner, CMake, and MSVC. A local Visual Studio installation is not required.

1. Open the repository's **Actions** tab.
2. Select **Build TrayWhite (Windows x64)**.
3. Open a successful run and download `TrayWhite-windows-x64-prototype`.
4. Extract the ZIP.
5. Keep `TrayWhite.exe` and `TrayWhiteExplorerAdapter.dll` in the same folder, then run `TrayWhite.exe`.

## Runtime test guidance

1. Start TrayWhite and verify its notification-area icon appears.
2. Right-click the icon and test **White** and **Black** separately. Confirm only the native time/date text changes.
3. Test **Auto** on both dark and light taskbar backgrounds, including fullscreen transitions.
4. Confirm network, volume, battery, and third-party tray icons remain usable and visually unchanged.
5. Exit TrayWhite and verify the original clock/date colors return.
6. Restart Explorer and verify TrayWhite reinitializes without destabilizing the taskbar.
7. Inspect `%LOCALAPPDATA%\\TrayWhite\\traywhite.log` for adapter errors and target-element counts.

The adapter targets the two named clock/date TextBlocks plus only the explicitly identified native volume/network glyphs, native language text indicator, and EarTrumpet notification icon. It must not recolor arbitrary third-party icons; WeChat icons are explicitly excluded. Battery and microphone remain out of scope.

## Engineering safety

The Windows taskbar is hosted by Explorer and contains XAML elements. This prototype uses undocumented, build-sensitive integration points isolated in the adapter. The adapter must refuse unsupported symbol/layout conditions rather than attempting unsafe writes. Do not treat a successful CI build as evidence of runtime correctness, and do not use the prototype as a production utility until it has passed the target-machine tests above.
