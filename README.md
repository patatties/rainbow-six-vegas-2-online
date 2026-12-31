# Rainbow Six Vegas 2 Online

Modernisation of *Tom Clancy's Rainbow Six Vegas 2* (2008) as a mod on top of the vanilla game, for the launcher **TwoFly**.

Goals: modern resolutions and ultrawide (Hor+ FOV and aspect-correct HUD/menus), high framerates with a frame cap and mouse-step fix, DPI awareness, all settings and saves in `Documents\My Games\Tom Clancy's Rainbow Six Vegas 2\`, LAN plus internet multiplayer via Steam (lobby browser, F8 menu), and automatic updates (a signed update list on Cloudflare first, GitHub Releases second).

**This repo contains no game files.** You need your own legally obtained copy of the game. No original Ubisoft files are shipped and no copy protection is bypassed.

Status: **v0.2.3** — fresh start on the supplied ISO vanilla (retail 1.00). Works without Steam or an installer: the launcher starts the game from the vanilla folder and injects the mod in memory. Nothing is written into the vanilla folder (verified).

## How it works

- `R6V2Launcher.exe` finds the vanilla folder (see below), starts `Binaries\R6Vegas2_Game.exe` suspended, injects `r6v2mod.dll` in memory and resumes it. The game's writable ini's, logs and profiles are redirected to `Documents\My Games\Tom Clancy's Rainbow Six Vegas 2\{config,logs,saves}`.
- `r6v2mod.dll` sets PerMonitorV2 DPI awareness, hooks D3D9 for the chosen resolution/window mode/fps cap and the small `mod vX.Y.Z` text in the main menu, fixes the 1-count mouse bug at high fps, adds Hor+ FOV/aspect, routes all file writes to My Games and provides the Steam virtual LAN (via `r6v2net.exe`, Spacewar app 480).
- v0.1.4: the VFS also hooks the file APIs of `wxmsw262u.dll` and `MSVCR80.dll` (the CRT path used by wxWidgets `_wopen`/`_wread`/`_wstat64`), so menu images such as `KellerGame\Splash\Splash.bmp` load from the repack `.bins` instead of failing with "file does not exist".
- v0.1.5: `--test` is now completely invisible on the desktop: every top-level window (the D3D window and the wxWidgets splash, also via the window APIs of `wxmsw262u.dll`) is placed beyond the right edge of all monitors as a no-activate tool window, and test mode always uses windowed mode. The offscreen window still gets a real D3D9 device (an inactive desktop cannot create one), so automated runs exercise the same rendering path without showing anything on screen (AGENTS.md 8).
- v0.1.6: the intro movies and the 10 s loading movie (`RainbowRun_MainMenu.bik`) block the game's main thread (the render thread keeps presenting frames), so Windows marks the window "not responding" after 5 s and offers to close the game if the player clicks the black loading screen (exit code `0xCFFFFFFF`). The mod now calls `DisableProcessWindowsGhosting()` so that dialog never appears; the game finishes loading and shows the menu. The VFS also reads ahead in 64 KB blocks for the game's 1 KB `.usdx` streaming reads (tens of thousands of `SetFilePointer`+`ReadFile` calls per package, very slow on OneDrive/HDD storage) and logs slow reads. If the window is hung and Present has stopped for 5 s, the mod dumps every thread's EIP and stack to `r6v2mod.log` once (`HANG:` lines).
- v0.1.7: ultrawide resolutions in the in-game video menu (the D3D9 adapter-mode list is extended with 2560x1080, 3440x1440, 3840x1080, 5120x1440, 2560x1440 and the current desktop mode; choosing one is adopted, saved in `r6v2mod.ini` and written to the game's ini on the next start). An adjustable Field of View (value = horizontal FOV at 16:9, 70-130, vertical FOV follows and stays constant on wider screens via Hor+). The projection hook scales the engine's M00/M11 so the chosen FOV applies live, and the setting is saved in `r6v2mod.ini` (`[display] fov=90`). `--fov N` sets it from the launcher.
- v0.1.8: fix the crash right before the main menu. netui (F8 menu) and fovui (FOV panel) each subclassed the game window separately, so their window procedures pointed at each other and every window message recursed until the stack overflowed (and the log filled with `window procedure had been replaced` / `window hook on` every frame). There is now one central window subclass (`wndhook.cpp`) that keeps the real game procedure, offers each message to the registered handlers in a fixed order (netui, then fovui) and passes it on to the game; a replaced game procedure is chained once, never ping-ponged. The FOV slider also captures the mouse while dragging (keeps tracking outside the slider, releases on mouse-up/capture loss) and focus is dropped when the video menu closes. The `settings:` log line now prints the real `fov=` value (it printed `hud_16x9` in the fov slot).
- v0.1.9: Field of View is now an ordinary row in the in-game Video menu, right below the eight native options (same item area, menu font `R6_TXT`, value column, slider and red selection marker), instead of a floating panel. Normal menu navigation: Up/Down reach it from the last option, Left/Right change the value (+-1, Shift +-5), R resets to 90, a click on the row selects it and a click/drag on the slider sets the value. The old F7 focus toggle and the hover/glitchy mouse-over behaviour are gone; mouse moves that are not a drag are passed straight to the game. The row appears exactly while the game's Video page is open (hooked page constructor/event + destructor). Value still applies live via the projection hook and is saved in `r6v2mod.ini` `[display] fov`.
- v0.2.0: Field of View is now a real native option in the in-game Video menu instead of a drawn overlay row. The Magma video list (`Lst_Options` on the `P_VideoPC` page) gets a 10th native item right below BLUR QUALITY, through the engine's own list API, so the native list widget draws it, highlights it, scrolls it and handles mouse hover/click exactly like the built-in rows. Enter or a click opens the normal native chooser popup, filled with 70-130 in steps of 10 (the current value preselected); picking a value applies it live through the projection hook and saves it in `r6v2mod.ini` (`[display] fov`). There is no own drawing and no own keyboard/mouse hook any more (the v0.1.9 overlay row that made RESOLUTION/other rows race and left a stuck row is gone).
- v0.2.1: the Field of View setting now actually changes the gameplay view. The projection hook from v0.1.7-v0.2.0 patched a matrix helper (RVA `0x1E6580`) that the gameplay renderer never calls, so the value was saved and shown in the menu but had no effect in a level. The real gameplay perspective matrix is built by the engine function at RVA `0x311860`; the scene-view setup (`0x8B1B60`) calls it with the camera's vertical FOV (vanilla gameplay camera: 45 degrees, written by the virtual FOV getter). The mod now patches that call (RVA `0x8B1E7A`) and converts the setting (horizontal degrees at 16:9) to the vertical half-FOV the builder expects, keeping any engine zoom (aim/scope) relative to the vanilla vertical FOV. Look/movement, HUD and the native Video-menu row are unchanged; the chosen value still applies live and is saved in `r6v2mod.ini`.
- v0.2.3: our own programs are signed (`tools\make-release.ps1` signs them before it packs). The repack keeps its mod part and index in `Rainbow Six Vegas 2.dat` next to the exe.
- v0.2.2: `--extract-only` option for TwoFly's UPDATE: the launcher runs the self-updater (installs a newer release in place and restarts itself with the same options) and then exits with code 0 without starting the game. It does not need `--test` and does not need the vanilla folder or a config, so updating works headless and on a PC without the game. `twofly.json` lists it as `args.extract_only`.
- `R6V2Launcher.exe` checks GitHub Releases at start, verifies SHA-256 against `checksums.txt` and updates its own folder in place. Offline or a bad checksum: the current version just starts.
- `dinput8.dll` is an optional proxy build for manual installs next to the game exe (not needed normally).

## Vanilla folder

The launcher looks for a folder that contains `Binaries\R6Vegas2_Game.exe`, in this order:

1. `--vanilla <folder>` (or `--game-dir <folder>`)
2. environment variable `R6V2_VANILLA`
3. `[paths] vanilla=<folder>` in `Documents\My Games\Tom Clancy's Rainbow Six Vegas 2\config\r6v2mod.ini`
4. `vanilla`, `..\vanilla`, `..\..\vanilla`, `..\..\..\vanilla` next to the launcher

Pinned game exe SHA-256: `94F62D74EC9EC4F6CD69C1EB30645B7AD144E8703DEECC4144CFA94714B86CB4`.
On any other build the game starts without the mod (logged; no crash).

## Options

```
R6V2Launcher.exe [--vanilla <folder>]
                 [--res WxH] [--mode windowed|borderless|fullscreen]
                 [--windowed] [--borderless] [--fullscreen]
                 [--fps N] [--vsync on|off] [--hor-plus on|off] [--fov N] [--hud-16x9 on|off]
                 [--show-version on|off] [--mouse-fix on|off]
                 [--test] [--mute] [--no-input-capture]
                 [--no-inject] [--dll <r6v2mod.dll>] [--timeout <s>] [--no-wait]
                 [--prepare-only] [--extract-only] [--diag] [--no-update] [--postpone-updates on|off]
                 [--no-steam-net] [--steam-net on|off] [+connect_lobby <id>]
                 [-- extra game args]
```

Normal runs remember `--res`, `--mode`, `--fps`, `--vsync`, `--hor-plus`, `--hud-16x9`, `--show-version`, `--mouse-fix` in `config\r6v2mod.ini`. `--test` forces windowed, muted and no input capture, never shows dialogs and never changes saved settings (AGENTS.md section 8).

Defaults: 1920x1080 borderless, fps cap 120, vsync off, Hor+ on, version text on, mouse fix on.

QA hooks (environment variables, never set in normal use): `R6V2MOD_PARK=1` runs normal gameplay with every window parked offscreen (no test-mode side effects, no focus); `R6V2MOD_FAKEDESK=WxH` makes the game believe the desktop is WxH (for testing 2560x1440/3440x1440 on a smaller screen); `R6V2MOD_VFSLOG=1` logs VFS opens and large/streaming reads; `R6V2MOD_HANGTEST=1` writes a thread-stack dump 15 s after the window appears. `R6V2MOD_D3D9EX=1` (QA only) lets the mod create the D3D9 device through D3D9Ex when the desktop refuses a legacy Direct3D9 device (used by the automated menu tests).

## Build

Needs Visual Studio 2022 Build Tools (x86) with CMake/Ninja: `build.cmd Release` → output in `..\work\build\` (`R6V2Launcher.exe`, `r6v2mod.dll`, `r6v2net.exe`, `dinput8.dll`).
`steam_api.dll` (Valve, not MIT) comes from the Steamworks SDK and is shipped in the release zip only.

## State and logs

`Documents\My Games\Tom Clancy's Rainbow Six Vegas 2\`:
- `config\` — `r6v2mod.ini`, seeded `PCKeller*.ini` / `Keller*.ini`
- `saves\` — profiles (one-time copy from `Documents\My Games\Ubisoft\R6Vegas2\`, originals untouched)
- `logs\` — `launcher.log`, `r6v2mod.log`, `Launch.log`
- `cache\` — update downloads, Steam helper folder, repack mod cache

## Licence

MIT, see [LICENSE](LICENSE). The release zip also contains Valve's `steam_api.dll` (not MIT, see [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md)); it is not in this repo. Rainbow Six and Ubisoft are trademarks of Ubisoft Entertainment; this project is not affiliated with Ubisoft.
