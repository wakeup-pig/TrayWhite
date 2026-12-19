# TrayWhite V2 Architecture

## Layers

- **App lifecycle**: single-instance process, hidden message-only window, orderly shutdown.
- **Tray shell**: notification icon and Chinese context menu.
- **Settings**: mode (Auto/White/Black), startup registration, persisted user preferences.
- **Surface detection**: independent taskbar and overflow-flyout background sampling.
- **Decision engine**: luminance classification with hysteresis/debounce to prevent flicker.
- **Target adapters**: isolated integrations for native clock/date, Wi-Fi, native volume, IME, EarTrumpet, and overflow chevron.
- **Diagnostics**: structured, rate-limited logs under Downloads.

## Required design constraints

- Never conflate EarTrumpet's icon with the native Windows volume icon.
- Never assume taskbar and overflow flyout share the same background.
- Keep undocumented Explorer internals behind replaceable adapters.
- Do not recolor arbitrary third-party icons.
- Restore any changed state and reinitialize after Explorer restarts.

## Current milestone

Milestone 0 is a buildable Win32 process/tray-shell scaffold. Target discovery, luminance sampling, color application, settings persistence, startup registration, diagnostics, tests, and runtime validation remain subsequent milestones.
