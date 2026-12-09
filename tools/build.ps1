param([string]$ZigPath)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$zig = if ($ZigPath) { $ZigPath } elseif (Test-Path (Join-Path $root '.devtools\ziglang\zig.exe')) { Join-Path $root '.devtools\ziglang\zig.exe' } else { 'zig' }
$env:ZIG_GLOBAL_CACHE_DIR = Join-Path $root '.cache\zig-global'
$env:ZIG_LOCAL_CACHE_DIR = Join-Path $root '.cache\zig-local'
$libs = '-lws2_32', '-luser32', '-lgdi32', '-lgdiplus', '-lole32', '-luuid', '-lshell32', '-lshlwapi', '-lcomdlg32', '-lbcrypt'
$product = Get-ChildItem (Join-Path $root 'src\*.cpp') | Where-Object Name -notlike 'probe*' | ForEach-Object FullName
$probe = Get-ChildItem (Join-Path $root 'src\probe*.cpp') | ForEach-Object FullName
# Release: what gets installed into SAI. Probe: release + debug command server, for the test copy.
foreach ($b in @(@{ dir = 'release'; extra = @() }, @{ dir = 'probe'; extra = @('-DREFBOARD_PROBE') + $probe })) {
    $out = Join-Path $root "build\$($b.dir)"
    New-Item -ItemType Directory -Force $out | Out-Null
    # userenv.dll: what is installed (src\userenv.def forwards the system DLL's functions, see
    # tools\make_proxy_def.py). refboard.dll: the same file, for test copies that import it.
    & $zig c++ -std=c++17 -target x86_64-windows-gnu -O2 -w -shared -o (Join-Path $out 'userenv.dll') @product @($b.extra) (Join-Path $root 'src\userenv.def') @libs
    if ($LASTEXITCODE -ne 0) { throw "build failed ($($b.dir))" }
    Copy-Item (Join-Path $out 'userenv.dll') (Join-Path $out 'refboard.dll') -Force
}
Get-ChildItem (Join-Path $root 'build\*\refboard.dll') | Select-Object @{n='Build';e={$_.Directory.Name}}, Length
