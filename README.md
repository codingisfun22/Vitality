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
- **Resolution and refresh rate.** Two 3D scroll wheels with every resolution and refresh rate your screen supports (drag, flick or scroll), with a live preview of stretch vs black bars, pixel savings and frame time. Add your own custom resolutions, stretch 4:3 to fill, jump to native or max refresh in one click. Every change asks "Keep this?" and reverts by itself after 15 seconds.
- **HDR aware.** Detects HDR per screen, shows an HDR badge, pauses gamma on HDR screens (Windows ignores it there) while vibrance and the color layer keep working, and can turn HDR on or off.
- **Crosshair overlay.** 97 hand-designed crosshairs (Classic, Dots, Circles, T-shape, Pro, Shapes, Neon) and a floating editor for every part: lines, outer lines, dot, ring, shapes, outline, soft glow, fading tips, combinable RGB/pulse/spin/breathe effects, spread and color flash when you shoot, scale and position. A full color picker (saturation square, hue, opacity, hex, recent colors), your own library of up to 60, `VXH-` share codes, hide while aiming, hide from capture, and an option to use the crosshair (effects included) as your mouse cursor, with a one-click reset. Ctrl+Alt+X toggles it anywhere.
- **Glass mode.** A see-through window with presets, blur style, frost, grain, tint and an edge light, while buttons, sliders and text stay solid.
- **Zoom lens.** A click-through magnifier on a hotkey: GPU Lanczos upscaling with contrast-adaptive sharpening, round or rectangular, from 40 px up to 1200 px, fixed in the middle or following your mouse. Borderless and windowed games.
- **Exact values and max ranges.** Right-click any slider to type a number. Turn on Max ranges to unlock every slider past the safe limits.
- **Safe exit.** Closing, signing out or shutting down restores your screens. A tiny watchdog also restores gamma and vibrance if Vitality crashes or is ended from Task Manager.
- **Report a bug.** Settings > About > REPORT A BUG opens a GitHub issue with your version and Windows build filled in.
- **Crash reports.** If Vitality ever crashes, a short report and a minidump are saved to `%LOCALAPPDATA%\Vitality\crashes` (Settings > General > CRASH REPORTS), the screens are restored and you can restart it in one click.
- **Update checker.** Tells you when a new release is out (header button, tray notification, Settings > About).
- **Compact mode.** Every page in a small window: an icon tab bar, tabs that slide, and each tab scrolls on its own.
- **Rebindable global hotkeys,** tray icon with a profile menu, start with Windows, smooth screen transitions, animations pause while the window is hidden.

## Download

Grab `Vitality.exe` from the [Releases](../../releases) page (or [`bin/Vitality.exe`](bin/Vitality.exe)) and run it. The full source is in this repo and attached to every release. There is no installer. Settings are saved to `%APPDATA%\Vitality\vitality.ini` (settings from older versions next to the exe are copied over once; put an empty file named `portable` next to the exe to keep them there instead).

Windows SmartScreen may warn about an unsigned app: click **More info**, then **Run anyway**.

**Requirements:** Windows 10 or 11, 64-bit. NVIDIA or AMD drivers for GPU vibrance (the other features work on any GPU).

## Default hotkeys

| Action | Keys |
| --- | --- |
| Show / hide window | Ctrl+Alt+H |
| Effects on / off | Ctrl+Alt+V |
| Compare A/B | Ctrl+Alt+C |
| Crosshair on / off | Ctrl+Alt+X |
| Compact mode | Ctrl+Alt+M |
| GPU vibrance up / down | Ctrl+Alt+Up / Down |
| Saturation up / down | Ctrl+Alt+PgUp / PgDn |
| Next / previous profile | Ctrl+Alt+Right / Left |

All hotkeys can be changed in **Settings > Keybinds**. In the window: Ctrl+Z / Ctrl+Y undo and redo, Ctrl+1 to Ctrl+8 switch pages.

## Building from source

No CMake, no dependencies beyond the Windows SDK.

1. Install **Visual Studio 2022** with the **Desktop development with C++** workload.
2. Open `Vitality.sln`.
3. Select **Release** and **x64**, then build (Ctrl+Shift+B).
4. The app is written to `x64/Release/Vitality.exe`.

Everything lives in `Vitality/main.cpp`; `Vitality.rc` adds the icon and version info (publisher: slep). It links against `d2d1`, `dwrite`, `d3d11`, `dxgi`, `user32`, `gdi32`, `shell32`, `advapi32`, `comdlg32` and `winhttp` (DirectComposition is loaded at runtime for glass mode). NVAPI and ADL are loaded at runtime from the installed drivers, so no vendor SDKs are needed.

## How it works

| Layer | API | Scope | Exclusive fullscreen |
| --- | --- | --- | --- |
| GPU vibrance | NVAPI / AMD ADL | Per monitor | Yes |
| Display tone | `SetDeviceGammaRamp` | Per monitor | Yes |
| Color layer | `MagSetFullscreenColorEffect` | All monitors | No (borderless / windowed) |
| Resolution / HDR | `ChangeDisplaySettingsEx` / `DisplayConfig` | Per monitor | Yes |
| Zoom lens | DXGI Desktop Duplication + Direct3D 11 | Monitor under the lens | No (borderless / windowed) |
| Crosshair | Click-through layered window | Game's screen or window | No (borderless / windowed) |

Hardware changes are applied on a background thread, and the interface renders with Direct2D on a DXGI flip-model swap chain paced to your monitor's refresh rate.

The update checker only asks `api.github.com` for the latest release tag; nothing about you or your PC is sent.

## Anti-cheat note

Vitality does not inject into, hook, read or open any game process. It only changes display-driver and Windows color settings, the same kind of settings NVIDIA Control Panel and AMD Software change. The zoom lens and crosshair are separate on-top windows drawn over the game. Magnifying the screen is a gameplay advantage that many competitive games don't allow, and a few games ban crosshair overlays, so use them only where they're permitted. Even so, **no third-party tool can guarantee that a game's anti-cheat will never flag it.** Check your game's rules, and use at your own risk.

## Credits

Vitality is made and published by **slep**.

It was built with **Claude**, Anthropic's AI assistant, which wrote most of the code in conversation with slep. slep came up with the idea, directed the features and design, and tested it.

## Disclaimer

Vitality is an independent project and is not affiliated with, endorsed by, or sponsored by NVIDIA, AMD or Microsoft. All trademarks belong to their owners.

## License

[MIT](LICENSE)
