# TrayWhite V3 Architecture

## Pipeline

1. **Surface discovery** — identify the main taskbar and each overflow/flyout surface independently.
2. **Background sampling** — estimate effective composited luminance, including transparency and acrylic effects.
3. **Decision engine** — map luminance to black/white with hysteresis; retain the last known state when a sample is invalid.
4. **Target adapters** — apply only to explicitly supported icons and text elements.
5. **Lifecycle manager** — detect Explorer restart, rebind handles, and restore state on shutdown.
6. **Diagnostics** — rate-limited logs in Downloads; never pollute unrelated user folders.

## Target registry

- Windows clock/date
- Wi-Fi
- Native Windows volume
- Chinese IME indicator
- EarTrumpet (separate adapter)
- Overflow chevron

No generic recoloring of unrelated third-party icons. Battery and microphone are excluded.

## Engineering constraints

- Detection, policy, and application are separate modules.
- Each surface has its own state.
- No unconditional high-frequency full-tree scanning.
- Documented Win32 APIs are preferred; undocumented Explorer behavior is isolated behind replaceable adapters.
- A successful CI build is not proof of correct rendering. Each adapter requires in-session validation on the user's Windows build.
