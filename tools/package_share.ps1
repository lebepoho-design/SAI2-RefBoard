# Assemble end-user release package (zero Python dependency, PowerShell one-click installer).
#   powershell -ExecutionPolicy Bypass -File tools\package_share.ps1
param([string]$Version = '0.6.0')
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$name = "SAI2-RefBoard-v$Version-win64"
$out = Join-Path $root "dist\$name"
Remove-Item $out -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $out | Out-Null
Copy-Item (Join-Path $root 'build\release\userenv.dll') $out
Get-ChildItem (Join-Path $root 'installer\share') | Copy-Item -Destination $out
$zip = Join-Path $root "dist\$name.zip"
Remove-Item $zip -Force -ErrorAction SilentlyContinue
Compress-Archive -Path "$out\*" -DestinationPath $zip
Get-ChildItem $out | Select-Object Name, Length
