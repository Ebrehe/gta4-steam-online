# Copies GTA IV saves from an old GFWL / offline profile folder to the Steam-based profile.
# GTA IV keeps saves in %LOCALAPPDATA%\Rockstar Games\GTA IV\savegames\user_<XUID>. With
# xlive-steamworks the XUID is 0x0009000000000000 | <Steam account id>.
$ErrorActionPreference = "Stop"

$root = Join-Path $env:LOCALAPPDATA "Rockstar Games\GTA IV\savegames"
$active = (Get-ItemProperty "HKCU:\Software\Valve\Steam\ActiveProcess" -ErrorAction SilentlyContinue).ActiveUser
if (-not $active) { throw "Steam is not running or no user is signed in." }
$xuid = [UInt64]0x0009000000000000 -bor [UInt64]$active
$target = Join-Path $root ("user_{0:x16}" -f $xuid)
Write-Host "Steam profile folder: $target"

$candidates = Get-ChildItem $root -Directory |
    Where-Object { $_.FullName -ne $target -and (Get-ChildItem $_.FullName -Filter "SGTA*" -File -ErrorAction SilentlyContinue) }
if (-not $candidates) { Write-Host "No other profile with saves found."; exit 0 }

for ($i = 0; $i -lt $candidates.Count; $i++) {
    $saves = Get-ChildItem $candidates[$i].FullName -Filter "SGTA*" -File
    $latest = ($saves | Sort-Object LastWriteTime -Descending | Select-Object -First 1).LastWriteTime
    Write-Host ("[{0}] {1}  ({2} saves, latest {3})" -f $i, $candidates[$i].Name, $saves.Count, $latest)
}
$pick = Read-Host "Profile to import"
$src = $candidates[[int]$pick].FullName

New-Item -ItemType Directory -Force $target | Out-Null
Get-ChildItem $src -File | ForEach-Object {
    $dst = Join-Path $target $_.Name
    if (Test-Path $dst) { Copy-Item $dst "$dst.bak" -Force }
    Copy-Item $_.FullName $dst -Force
    Write-Host "copied $($_.Name)"
}
Write-Host "Done. The originals stay in $src."
