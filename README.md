<p align="center"><img src="Vitality/vitality.ico" width="96" alt="Vitality icon"></p>

# Vitality

**By slep** · **Built with [Claude](https://claude.ai) by Anthropic**

**Driver-level color for gamers.** Boost vibrance, saturation and tone on any screen, per monitor, without touching the game.

Vitality is a small, single-file Windows app (C++, Direct2D) that controls the same color settings as NVIDIA Control Panel and AMD Software, then adds a gamma curve editor, a saturation layer up to 300%, one-click looks and shareable presets, all in a smooth, animated black-and-white interface.

## Features

- **GPU vibrance per monitor.** NVIDIA Digital Vibrance and AMD Radeon Saturation, set at the driver level. Works in exclusive fullscreen.
- **Match screens.** A guided wizard puts the same test panels on every monitor at once (white, grays, shadows) so you can match warmth, tint, brightness, gamma and black level to a reference screen. The correction sits under every profile and works in exclusive fullscreen.
- **Pick your screens.** A live map of your monitor layout. Click a screen to include or exclude it. **Identify** shows a big number on every display.
- **Display tone.** Brightness, contrast, gamma, shadows, highlights and per-channel gain/gamma through the display gamma table, on any GPU, with a live response curve.
- **Color layer.** Saturation up to 300%, hue shift, temperature, tint, exposure and channel mixing (Windows Magnification color effect).
- **Looks.** Vivid, Realistic, Competitive, Shadow Lift, OLED Deep, OLED Vivid, Cinematic, Max Pop, Warm, Cool and Noir. Hover a look to preview it live on your screen.
- **Profiles.** Per-game profiles with automatic switching by window title, undo/redo, and an intensity slider that scales every effect.
- **Share presets.** Export a `VITALITY-...` code or a `.vitality` file. Import by pasting, opening the file, or dropping it on the window.
- **A/B compare.** Hold to see your screen without effects.
- **Compact mode.** A small panel with the essentials.
- **Rebindable global hotkeys,** tray icon, start with Windows, smooth screen transitions.

## Download

Grab `Vitality.exe` from the [Releases](../../releases) page (or [`bin/Vitality.exe`](bin/Vitality.exe)) and run it. The full source is in this repo and attached to every release. There is no installer. Settings are saved to `vitality.ini` next to the exe.

Windows SmartScreen may warn about an unsigned app: click **More info**, then **Run anyway**.

**Requirements:** Windows 10 or 11, 64-bit. NVIDIA or AMD drivers for GPU vibrance (the other features work on any GPU).

## Default hotkeys

| Action | Keys |
| --- | --- |
| Show / hide window | Ctrl+Alt+H |
| Effects on / off | Ctrl+Alt+V |
| Compare A/B | Ctrl+Alt+C |
| Compact mode | Ctrl+Alt+M |
| GPU vibrance up / down | Ctrl+Alt+Up / Down |
| Saturation up / down | Ctrl+Alt+PgUp / PgDn |
| Next / previous profile | Ctrl+Alt+Right / Left |

All hotkeys can be changed in **Settings > Keybinds**. In the window: Ctrl+Z / Ctrl+Y undo and redo, Ctrl+1 to Ctrl+5 switch pages.

## Building from source

No CMake, no dependencies beyond the Windows SDK.

1. Install **Visual Studio 2022** with the **Desktop development with C++** workload.
2. Open `Vitality.sln`.
3. Select **Release** and **x64**, then build (Ctrl+Shift+B).
4. The app is written to `x64/Release/Vitality.exe`.

Everything lives in `Vitality/main.cpp`; `Vitality.rc` adds the icon and version info (publisher: slep). It links against `d2d1`, `dwrite`, `d3d11`, `dxgi`, `user32`, `gdi32`, `shell32`, `advapi32` and `comdlg32`. NVAPI and ADL are loaded at runtime from the installed drivers, so no vendor SDKs are needed.

## How it works

| Layer | API | Scope | Exclusive fullscreen |
| --- | --- | --- | --- |
| GPU vibrance | NVAPI / AMD ADL | Per monitor | Yes |
| Display tone | `SetDeviceGammaRamp` | Per monitor | Yes |
| Color layer | `MagSetFullscreenColorEffect` | All monitors | No (borderless / windowed) |

Hardware changes are applied on a background thread, and the interface renders with Direct2D on a DXGI flip-model swap chain paced to your monitor's refresh rate.

## Anti-cheat note

Vitality does not inject into, hook, read or open any game process. It only changes display-driver and Windows color settings, the same kind of settings NVIDIA Control Panel and AMD Software change. Even so, **no third-party tool can guarantee that a game's anti-cheat will never flag it.** Check your game's rules, and use at your own risk.

## Credits

Vitality is made and published by **slep**.

It was built with **Claude**, Anthropic's AI assistant, which wrote most of the code in conversation with slep. slep came up with the idea, directed the features and design, and tested it.

## Disclaimer

Vitality is an independent project and is not affiliated with, endorsed by, or sponsored by NVIDIA, AMD or Microsoft. All trademarks belong to their owners.

## License

[MIT](LICENSE)
