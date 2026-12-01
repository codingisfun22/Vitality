# Vitality 1.1.0

By **slep** · built with **Claude** by Anthropic

## New in 1.1.0

### Resolution page
- Two 3D scroll wheels with **every resolution and refresh rate** your screen supports. Drag, flick, scroll or click.
- **Custom resolutions:** type width x height (and Hz), they're saved and show up in the wheel.
- **All driver modes** option to list every mode your graphics driver has.
- Live preview: screen shape, stretched vs black bars, pixel savings and frame time.
- **Max refresh rate** and **Native resolution** buttons, plus **Stretch to fill** for 4:3.
- Every change asks "Keep this display mode?" and **changes back by itself after 15 seconds** if you don't answer.
- One-time tip when a screen is running below its best refresh rate.

### HDR
- Detects HDR on each screen and shows an HDR badge.
- Gamma (Display page, screen matching) pauses on HDR screens automatically; GPU vibrance and the color layer keep working.
- Turn HDR on or off per screen.

### Zoom lens (new Zoom page)
- Click-through magnifier on a hotkey (default: mouse side button), hold or toggle.
- Captures with Desktop Duplication, upscales on the GPU with **Lanczos-3** (anti-halo) and gentle **contrast-adaptive sharpening**. Quality is automatic.
- **Follow mouse** or fixed in the middle; round or rectangular; **40 px to 1200 px**; zoom 1.2x to 8x; glow and offset.

### Precision
- **Right-click any slider to type an exact value.**
- **Max ranges** setting unlocks every slider far past the normal limits.
- Gets the strongest gamma Windows allows and shows how much was applied; optional full-gamma unlock.

### Safe exit, updates, tray
- Closing, signing out or shutting down restores your screens; a watchdog also restores them after a crash or Task Manager kill.
- **Update checker** (automatic every 12 hours, or Settings > About > Check now).
- Tray menu: switch profiles, Start with Windows, check for updates. Tooltip shows the active profile.
- Animations stop completely while the window is hidden or minimized.

### Fixes
- Builds cleanly with Visual Studio's SDL checks on.

## Download
- **Vitality.exe** - run it, no installer. If SmartScreen appears: More info > Run anyway.
- **Source code** - full source + Visual Studio 2022 project (auto-generated archives below).

## Requirements
Windows 10/11 64-bit. NVIDIA or AMD drivers for GPU vibrance; everything else works on any GPU.

## Note
Vitality never injects into, hooks or opens a game process. No third-party tool can guarantee a game's anti-cheat won't flag it, so check your game's rules. The zoom lens is a gameplay advantage in many competitive games; use it only where it's allowed.
