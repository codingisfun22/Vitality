# Publishing Vitality on Steam and the Microsoft Store

The app itself is ready for both stores (version 1.2.0 and later):

- **Settings** live in `%APPDATA%\Vitality\vitality.ini`, never next to the exe (install folders are read-only on Steam, in Program Files and in the Store). Old settings next to the exe are copied over once. A file named `portable` next to the exe keeps the old portable behaviour (direct download only).
- **Crash reports** go to `%LOCALAPPDATA%\Vitality\crashes` (a `.txt` with the call stack and a `.dmp`). The watchdog restores the screens and offers a restart. Settings > General > CRASH REPORTS opens the folder. Keep each release's `Vitality.pdb` (don't ship it) so reports show function names.
- **Store detection.** Vitality knows when it runs from an MSIX package. It then hides the GitHub update check, hides "Unlock full gamma" (it needs admin rights and writes to HKLM), and turns "Start with Windows" into a button that opens Windows' Startup apps page, which controls the package's StartupTask.
- **Steam detection.** When the exe is in a `steamapps` folder (or Steam launched it), the GitHub update check is hidden, because Steam updates the app.
- **No admin rights needed**, no installer, no files written to the install folder, everything restored on exit.

## Steam

1. Join Steamworks and pay the Steam Direct fee ($100 per app, paid back after $1,000 in sales).
2. Create the app as **Software** (Utilities). Fill in the store page, screenshots and capsules.
3. Upload a build with SteamPipe: copy `steam/*.vdf`, put your App ID and Depot ID in them, put `Vitality.exe` in `content/`, then run `steamcmd +login <account> +run_app_build ..\scripts\app_build.vdf +quit`.
4. Launch option: `Vitality.exe`, operating system Windows, 64-bit.
5. Vitality draws with a DirectX swap chain, so the Steam overlay may show up inside it. If it does, turn the overlay off for the app in Steamworks.
6. Steam needs no SDK or DRM for this. Don't ship `steam_appid.txt` to players.

## Microsoft Store

1. Sign up at Partner Center as an individual developer (free) and reserve the name "Vitality".
2. Package the Release `Vitality.exe` as MSIX: use `msix/AppxManifest.xml` (fill in Identity Name and Publisher from Partner Center > Product identity) with logos in `Assets\`, then `makeappx pack /d <folder> /p Vitality.msix`. The MSIX Packaging Tool or a Visual Studio "Windows Application Packaging Project" also work.
3. The manifest declares `runFullTrust` (a normal desktop app). Explain it in the submission notes: Vitality changes display color through NVAPI/ADL, the display gamma table and the Windows Magnification color effect, and puts everything back when it closes.
4. The Store signs the package. Run the Windows App Certification Kit on the .msix before submitting.
5. Age rating questionnaire, privacy policy URL (Vitality collects nothing; the only network request is the GitHub version check, which is off in the Store build).

## Direct download (GitHub)

Unchanged. Signing the exe with a code-signing certificate removes the SmartScreen "unknown publisher" warning.
