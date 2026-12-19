# TrayWhite — Windows x64 experimental prototype

> **Status: experimental clock/date and selected tray-image recoloring. Not yet a finished tray recoloring utility.**
>
> The current prototype adapts native Windows 11 clock/date text and attempts to recolor only specifically identified image-backed tray icons. CI compilation does not prove that Explorer's XAML runtime will accept every operation; validate on the target Windows build before relying on it.

## Current prototype behavior

- Creates a small Win32 notification-area application with Auto / White / Black modes.
- Registers the executable in the current user's Run key when it starts.
- In Auto mode, samples a 5-by-3 grid over the primary taskbar surface, estimates median background luminance, and uses hysteresis to select white or black clock/date text. This remains experimental across fullscreen, multi-monitor, wallpaper, and transparency conditions.
- Attempts to change the native clock/date XAML TextBlocks named `TimeInnerTextBlock` and `DateInnerTextBlock`.
- Attempts to recolor native monochrome tray glyphs exposed as `SystemTray.AdaptiveTextBlock`.
- Identifies EarTrumpet and WeChat input-method tray buttons by their UI Automation accessible names, then matches their screen rectangles to the corresponding XAML `Image` controls. Only an exact rectangle match is eligible for image recoloring.
- For a matched image, renders the XAML image to a bitmap, preserves its alpha mask, and creates a black or white `WriteableBitmap`. The existing `Image` control is retained, so its parent tray button and click target are not replaced.
- Unmatched third-party icons, including the microphone icon, are not intentionally modified.
- Saves original clock/date brushes and image sources so the application can attempt to restore them on exit.
- Uses a thread-specific Explorer `WH_CALLWNDPROC` hook and a separate `TrayWhiteExplorerAdapter.dll` to perform XAML operations on the taskbar UI thread.
- Reinitializes adapter hooks after Explorer broadcasts `TaskbarCreated`.
- Samples contrast frequently but throttles Explorer color commands to mode changes or a low-frequency recovery refresh.
- Writes timestamped logs to the Windows **Downloads** known folder as `traywhite.log` (the default folder normally used by Edge); falls back to `%LOCALAPPDATA%\\TrayWhite\\traywhite.log` only if Downloads cannot be resolved. The app displays the resolved log-file path, and **Open log folder** opens its containing folder.

## Not implemented or not yet validated

- Runtime success of EarTrumpet and WeChat image recoloring on the target machine. WeChat matching depends on its UI Automation name being exposed by Windows.
- Native Wi-Fi/network, volume, and battery icon recoloring. These are not claimed as complete.
- Preservation of all third-party tray icon update states and click/hover behavior after image-source replacement.
- Reliable Auto classification across fullscreen applications, multiple monitors, dynamic wallpapers, and all TranslucentTB configurations.
- Runtime compatibility and stability on Windows 11 26H2 build 26300.10251 with TranslucentTB.
- Explorer restart and application-exit restoration under repeated real-world use.
- A single-file EXE distribution. The EXE and `TrayWhiteExplorerAdapter.dll` must remain together in the same directory.

## Build

GitHub Actions builds Windows x64 binaries using a hosted Windows runner, CMake, and MSVC. A local Visual Studio installation is not required.

1. Open the repository's **Actions** tab.
2. Select **Build TrayWhite (Windows x64)**.
3. Open a successful run and download `TrayWhite-windows-x64-prototype`.
4. Extract the ZIP.
5. Keep `TrayWhite.exe` and `TrayWhiteExplorerAdapter.dll` in the same folder, then run `TrayWhite.exe`.

## Runtime test guidance

1. Test **White** and **Black** separately and confirm that the native time/date text changes immediately.
2. Check whether EarTrumpet and WeChat input-method icons change to the matching black/white color.
3. Click EarTrumpet and the WeChat input icon to confirm their original tray interactions still work.
4. Confirm unrelated icons remain unchanged, especially the microphone icon.
5. Switch modes repeatedly, and verify that an EarTrumpet volume/icon refresh does not leave a stale or blank image.
6. Exit TrayWhite and verify that original clock/date colors and image sources return.
7. Restart Explorer and verify TrayWhite reinitializes without destabilizing the taskbar.
8. Use the tray menu's **Open log folder** command and inspect `traywhite.log` for UIA target matches, XAML image matches, and render/recolor errors.

## Engineering safety

The Windows taskbar is hosted by Explorer and contains XAML elements. This prototype uses undocumented, build-sensitive integration points isolated in the adapter. The adapter only recolors image-backed tray icons when UI Automation names and XAML image bounds match; it must not guess from icon enumeration order or recolor unidentified images. Do not treat a successful CI build as evidence of runtime correctness, and do not use the prototype as a production utility until it has passed the target-machine tests above.
