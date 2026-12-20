# Installs the xlive-steamworks build into a GTA IV (1.0.7.0 / 1.0.8.0, GFWL) folder.
# Run from the release folder:  powershell -ExecutionPolicy Bypass -File install.ps1 [-GameDir <path>]
param([string]$GameDir = "")

$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path

if (-not $GameDir) {
    $reg = Get-ItemProperty "HKLM:\SOFTWARE\WOW6432Node\Rockstar Games\Grand Theft Auto IV" -ErrorAction SilentlyContinue
    if ($reg -and $reg.InstallFolder) { $GameDir = $reg.InstallFolder }
}
if (-not $GameDir -or -not (Test-Path (Join-Path $GameDir "GTAIV.exe"))) {
    throw "GTAIV.exe not found. Pass -GameDir '<...>\Grand Theft Auto IV\GTAIV'."
}

$backup = Join-Path $GameDir "xlive-steamworks-backup"
New-Item -ItemType Directory -Force $backup | Out-Null

# Original files, backed up once so a second install never overwrites the real GFWL dll.
foreach ($f in "xlive.dll", "steam_api.dll", "steam_appid.txt") {
    $src = Join-Path $GameDir $f
    $dst = Join-Path $backup $f
    if ((Test-Path $src) -and -not (Test-Path $dst)) {
        Copy-Item $src $dst
        Write-Host "backed up $f"
    }
}

# Plugins that patch or activate the real GFWL xlive.dll; they must not touch ours.
foreach ($asi in "GFWLActivator.asi", "GFWLProtectionDisabler2019.asi", "XLivelessAddon.asi") {
    $p = Join-Path $GameDir $asi
    if (Test-Path $p) {
        Move-Item -Force $p "$p.off"
        Write-Host "disabled $asi (renamed to $asi.off)"
    }
}

foreach ($f in "xlive.dll", "steam_api.dll", "xlive_steamworks.json") {
    Copy-Item -Force (Join-Path $here $f) (Join-Path $GameDir $f)
    Write-Host "installed $f"
}
# No steam_appid.txt needed: xlive.dll sets SteamAppId=12210 from xlive_steamworks.json before SteamAPI_Init.

Write-Host ""
Write-Host "Done. Start the game with Steam running. Log: $GameDir\xlive_steamworks.log"
Write-Host "Saves move with the new Steam-based profile: run import-save.ps1 to carry an old one over."
