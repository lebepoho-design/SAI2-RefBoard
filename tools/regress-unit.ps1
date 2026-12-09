param([string]$Test='doubleclick_test',[string]$Tree='work',[string]$Stage='run')
$ErrorActionPreference='Stop'
$root=(Split-Path (Split-Path $PSScriptRoot)).Replace('\','/')  # tools -> work -> isolated root
Set-Location "$root/$Tree"
$zig = if ($env:ZIG_EXE) { $env:ZIG_EXE } elseif (Test-Path "$root/work/.devtools/ziglang/zig.exe") { "$root/work/.devtools/ziglang/zig.exe" } elseif (Test-Path ".devtools/ziglang/zig.exe") { ".devtools/ziglang/zig.exe" } else { "zig" }
$env:ZIG_GLOBAL_CACHE_DIR="$root/work/.cache/zig-global";$env:ZIG_LOCAL_CACHE_DIR="$root/work/.cache/zig-local"
New-Item -Type Directory -Force build | Out-Null
$common=@('-std=c++17','-target','x86_64-windows-gnu','-O1','-w','-ffunction-sections','-fdata-sections','-Isrc')
$source=@("tools/unit/$Test.cpp",'src/refgeom.cpp','src/refcore.cpp');$extra=@('-luser32','-lgdi32','-Wl,--gc-sections')
if($Test -eq 'host_test'){$source=@('tools/unit/host_test.cpp','src/sai.cpp');$extra+='-municode'}
if($Test -in @('interaction_test','rotation_test','doubleclick_test')){$source+='src/preferences.cpp'}
if($Test -in @('mode_load_test','doubleclick_refs_test')){$source+=@('src/refsfile.cpp','src/library.cpp','src/canvas.cpp','src/preferences.cpp');$extra+=@('-DREFBOARD_TEST','-lbcrypt','-lshell32','-lole32','-luuid')}
if($Test -in @('refs_test','image_refs_test')){$source+=@('src/refsfile.cpp','src/library.cpp','src/canvas.cpp','src/preferences.cpp');$extra+=@('-DREFBOARD_TEST','-municode','-lgdiplus','-lole32','-lshlwapi','-lbcrypt','-lshell32','-luuid')}
Write-Output ('COMPILE_SOURCES='+($source|ConvertTo-Json -Compress))
Write-Output ('SOURCE_SHA256='+(@($source|ForEach-Object {@{path=$_;sha256=(Get-FileHash -LiteralPath $_ -Algorithm SHA256).Hash.ToLowerInvariant()}})|ConvertTo-Json -Depth 4 -Compress))
& $zig c++ @common @source -o "build/$Test.exe" @extra
Write-Output "COMPILE_EXIT=$LASTEXITCODE"
if($LASTEXITCODE -ne 0){Write-Output "COMPILE_FAILED $LASTEXITCODE";exit 90}
Write-Output "COMPILE_OK $Test"
if($Stage -eq 'compile'){exit 0}
$scratch="$root/scratch/$Tree-$Test-$([guid]::NewGuid().ToString('N'))";New-Item -Type Directory -Force $scratch|Out-Null
$env:LOCALAPPDATA=$scratch
$env:REFBOARD_TEST_LIBRARY="$scratch/library"
Write-Output "RUN $Test scratch=$scratch"
Write-Output "RUN_EXE=$root/$Tree/build/$Test.exe RUN_SCRATCH=$scratch"
if($Test -eq 'host_test'){& "./build/$Test.exe" "MALFORMED=$scratch/tiny.exe"}else{& "./build/$Test.exe" $scratch}
exit $LASTEXITCODE
