# TrayWhite — Windows cloud-build prototype

**Important status:** this package builds a Windows x64 prototype. It does **not** yet recolor the native Windows 11 clock/date/Wi-Fi/volume/battery controls. Do not treat this as the finished TrayWhite application.

## Build without installing Visual Studio locally

1. Sign in to GitHub and create a new empty repository named `TrayWhite`.
2. Extract this ZIP and upload its contents to the repository root (including the hidden `.github` folder).
3. Open the repository's **Actions** tab.
4. If prompted, enable GitHub Actions.
5. Select **Build TrayWhite (Windows x64)** and click **Run workflow**.
6. When the run completes, open it and download the artifact named `TrayWhite-windows-x64-prototype`.

The cloud runner uses Microsoft's hosted Windows build environment with CMake and MSVC. You do not need to install Visual Studio or a compiler on your PC.

## What this prototype currently does

- Creates a small Win32 tray application.
- Adds a tray menu with Auto / White / Black labels.
- Registers itself in the current user's Run key on launch.
- Samples one pixel near the bottom-right of the primary monitor and writes luminance diagnostics to `%LOCALAPPDATA%\TrayWhite\traywhite.log`.

## What is not implemented

- No Explorer injection.
- No XAML styling or native system tray recoloring.
- Auto/White/Black currently do not change Windows tray colors.
- No validation yet on Windows 11 build 26300.10251 or with TranslucentTB.

The native tray recoloring adapter is the main engineering milestone still outstanding. It must be developed and tested on the target Windows build before claiming the requested feature works.
