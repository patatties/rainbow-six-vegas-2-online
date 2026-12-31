# Builds the release assets for a mod version (release-sub-agent tool).
# Usage: powershell -ExecutionPolicy Bypass -File tools\make-release.ps1 [-Version 0.1.0] [-CreateRelease] [-SignTool <sign.ps1>]
# Right after the GitHub release, never before it, put the same release on the signed update list: python C:\DEV\GamesDev\_tools\r2\updates.py publish rainbow-six-vegas-2-online
param(
    [string]$Version = "",
    [switch]$CreateRelease,
    [string]$SignTool = "C:\DEV\GamesDev\twofly\tools\sign.ps1"
)
$ErrorActionPreference = "Stop"
$mod = Split-Path -Parent $PSScriptRoot
$game = Split-Path -Parent $mod
if (-not $Version) { $Version = (Get-Content "$mod\VERSION" -Raw).Trim() }
$build = Join-Path $game "work\build"
$repackBuild = Join-Path $game "work\repack-build"
$steamApi = "C:\DEV\GamesDev\_tools\steamworks-sdk\redistributable_bin\steam_api.dll"
$out = Join-Path $game "work\release\v$Version"
if (Test-Path $out) { Remove-Item $out -Recurse -Force }
New-Item -ItemType Directory -Path $out | Out-Null
$stage = Join-Path $out "stage"
New-Item -ItemType Directory -Path $stage | Out-Null

# Our own programs are signed right after the build, before anything is packed or hashed: every byte written to them
# later breaks the signature. steam_api.dll is Valve's and has Valve's signature. The local repack (build-repack.ps1)
# takes the same signed files, so run this first.
$own = "$build\R6V2Launcher.exe", "$build\r6v2mod.dll", "$build\r6v2net.exe", "$repackBuild\r6v2stub.exe"
foreach ($f in $own) {
    $v = (Get-Item -LiteralPath $f).VersionInfo.ProductVersion
    if ($v -ne $Version) { throw "$f says version $v, not ${Version}: build mod and repack first" }
}
$todo = @($own | Where-Object { (Get-AuthenticodeSignature -LiteralPath $_).Status -ne "Valid" })
if ($todo) {
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $SignTool @todo
    if ($LASTEXITCODE) { throw "signing failed or is not set up (exit $LASTEXITCODE): no release without signatures" }
}

foreach ($f in "R6V2Launcher.exe", "r6v2mod.dll", "r6v2net.exe") {
    Copy-Item (Join-Path $build $f) $stage
}
Copy-Item $steamApi $stage
foreach ($f in "README.md", "LICENSE", "THIRD-PARTY-NOTICES.md", "r6v2mod.ini.example", "twofly.json") {
    Copy-Item (Join-Path $mod $f) $stage
}
$zipName = "rainbow-six-vegas-2-online-v$Version.zip"
$zipPath = Join-Path $out $zipName
Push-Location $stage
& "$env:SystemRoot\System32\tar.exe" -a -cf $zipPath *
Pop-Location
Remove-Item $stage -Recurse -Force

$pack = Join-Path $repackBuild "r6v2pack.exe"
$modpart = Join-Path $out "modpart.r6v2"
& $pack modpart `
    --mod "R6V2Launcher.exe=$build\R6V2Launcher.exe" `
    --mod "r6v2mod.dll=$build\r6v2mod.dll" `
    --mod "r6v2net.exe=$build\r6v2net.exe" `
    --mod "steam_api.dll=$steamApi" `
    --mod-version $Version --out $modpart
if ($LASTEXITCODE -ne 0) { throw "modpart failed" }
Copy-Item (Join-Path $repackBuild "r6v2stub.exe") (Join-Path $out "repack-stub.exe")
Copy-Item (Join-Path $mod "twofly.json") (Join-Path $out "twofly.json")

$assets = @("$zipName", "modpart.r6v2", "repack-stub.exe", "twofly.json")
$lines = foreach ($a in $assets) {
    $h = (Get-FileHash (Join-Path $out $a) -Algorithm SHA256).Hash.ToLower()
    "$h  $a"
}
Set-Content -Path (Join-Path $out "checksums.txt") -Value $lines -Encoding ascii
Get-Content (Join-Path $out "checksums.txt")

if ($CreateRelease) {
    $notes = @"
Rainbow Six Vegas 2 Online v$Version - fresh start on the ISO vanilla (retail 1.00).

- Works without Steam or an installer: R6V2Launcher.exe starts the game from the vanilla folder and injects r6v2mod.dll in memory.
- Modern display: 1080p/1440p/4K/ultrawide back buffer, windowed/borderless/fullscreen, fps cap (default 120), PerMonitorV2 DPI, Hor+ FOV and aspect-correct HUD/menus, mouse small-step fix.
- Stateless: all config, logs and saves go to Documents\My Games\Tom Clancy's Rainbow Six Vegas 2\; nothing is written into the vanilla folder.
- Small mod version text in the main menu.
- LAN fixes plus optional Steam virtual LAN (r6v2net.exe, Spacewar 480, F8 menu with host/lobby browser/invite).
- Auto-update from GitHub Releases with SHA-256 check; offline starts the current version.
- Repack stub: repack-stub.exe and modpart.r6v2 are for the local repack self-update (the repack itself is never published).
- v0.1.6: no more Windows 'not responding' prompt during the intro/loading movies (window ghosting disabled; the game finishes loading and shows the menu); VFS read-ahead for the 1 KB .usdx streaming reads; hang stack dump in r6v2mod.log.
- v0.1.7: ultrawide resolutions in the in-game video menu (2560x1080, 3440x1440, 3840x1080, 5120x1440, 2560x1440, desktop mode) and an adjustable Field of View panel in the Video menu (F7, arrows, slider, R reset, saved in r6v2mod.ini, --fov N).
- v0.1.8: fix the crash right before the main menu (netui and fovui each subclassed the game window, so their window procedures recursed into each other on every message; now one central window subclass passes messages to netui/fovui in a fixed order and then to the game); FOV slider keeps tracking while dragging; the settings log line shows the real fov value.
- v0.1.9: Field of View is a normal option row in the in-game Video menu (below the eight native options, same style, normal Up/Down/Left/Right and click/drag slider; no F7 toggle, no floating panel, no mouse-over glitch).
- v0.2.0: Field of View is now a real native option in the in-game Video menu: a 10th native list item right below BLUR QUALITY, with the same native font, red selection highlight, mouse hover/click and chooser popup as the built-in rows (70-130 in steps of 10, picked value applies live and is saved in r6v2mod.ini). The old drawn overlay row and its own input hook are gone, so clicking RESOLUTION (or any row) no longer makes the screen race or leave a stuck row.
- v0.2.1: the Field of View option now actually changes the gameplay view: the projection hook is patched onto the real gameplay perspective builder (RVA 0x311860, called by the scene-view setup at 0x8B1B60) instead of the unused matrix helper, converting the setting (horizontal degrees at 16:9) to the engine's vertical half-FOV and keeping aim/scope zoom relative to the vanilla 45 degree camera; the HUD and menus stay correct.
- v0.2.2: --extract-only option: runs the self-updater and exits 0 without starting the game (used by TwoFly UPDATE on the mod launcher); works without --test, vanilla folder or ini config.
- v0.2.3: our own programs are signed. The repack exe is now the signed starter itself: its mod part and index moved to "Rainbow Six Vegas 2.dat" next to it (the first start after the update does this by itself). Keep that file together with the exe and the .bin files.
"@
    $files = $assets + "checksums.txt"
    $paths = $files | ForEach-Object { Join-Path $out $_ }
    gh release create "v$Version" @paths -R patatties/rainbow-six-vegas-2-online -t "v$Version" -n $notes
    if ($LASTEXITCODE -ne 0) { throw "gh release create failed" }
}
