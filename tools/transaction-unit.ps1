# NOT EXECUTED: Windows-only future focused runner. Never invokes SSH/installer/GUI SAI.
param([Parameter(Mandatory=$true)][string]$Scratch,[string]$ZigPath=$(if ($env:ZIG_EXE) { $env:ZIG_EXE } elseif (Test-Path ".devtools\ziglang\zig.exe") { ".devtools\ziglang\zig.exe" } else { "zig" }))
$ErrorActionPreference='Stop'
$work=Split-Path $PSScriptRoot
Set-Location -LiteralPath $work
$env:TEMP=$Scratch;$env:TMP=$Scratch;$env:LOCALAPPDATA=$Scratch;$env:REFBOARD_TEST_LIBRARY="$Scratch\library"
$env:ZIG_GLOBAL_CACHE_DIR="$work\.cache\zig-global";$env:ZIG_LOCAL_CACHE_DIR="$work\.cache\zig-local"
New-Item -ItemType Directory -Force -Path $Scratch,"$work\build"|Out-Null
$src=@('tools/unit/r4_transaction_test.cpp','src/refsfile.cpp','src/management.cpp','src/refcore.cpp','src/library.cpp','src/refgeom.cpp','src/canvas.cpp','src/preferences.cpp')
$src|ForEach-Object {Get-FileHash -LiteralPath $_ -Algorithm SHA256}
& $ZigPath c++ -std=c++17 -target x86_64-windows-gnu -O1 -w -DREFBOARD_TEST -Isrc @src -o build/r4_transaction_test.exe -municode -lbcrypt -lshell32 -lole32 -luuid -luser32 -lgdi32 -lcomdlg32 -lgdiplus -lshlwapi -lpsapi
Write-Output "COMPILE_EXIT=$LASTEXITCODE";if($LASTEXITCODE -ne 0){exit 90}
& ./build/r4_transaction_test.exe $Scratch
Write-Output "RUN_EXIT=$LASTEXITCODE";exit $LASTEXITCODE
