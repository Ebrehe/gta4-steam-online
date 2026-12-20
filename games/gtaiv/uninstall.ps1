# Restores the files install.ps1 replaced.
param([string]$GameDir = "")

$ErrorActionPreference = "Stop"
if (-not $GameDir) {
    $reg = Get-ItemProperty "HKLM:\SOFTWARE\WOW6432Node\Rockstar Games\Grand Theft Auto IV" -ErrorAction SilentlyContinue
    if ($reg -and $reg.InstallFolder) { $GameDir = $reg.InstallFolder }
}
$backup = Join-Path $GameDir "xlive-steamworks-backup"
if (-not (Test-Path $backup)) { throw "No backup folder at $backup" }

foreach ($f in "xlive_steamworks.json", "steam_appid.txt") {
    $p = Join-Path $GameDir $f
    if (Test-Path $p) { Remove-Item $p }
}
Get-ChildItem $backup -File | ForEach-Object {
    Copy-Item -Force $_.FullName (Join-Path $GameDir $_.Name)
    Write-Host "restored $($_.Name)"
}
Get-ChildItem $GameDir -Filter "*.asi.off" | ForEach-Object {
    $name = $_.Name.Substring(0, $_.Name.Length - 4)
    Move-Item -Force $_.FullName (Join-Path $GameDir $name)
    Write-Host "re-enabled $name"
}
