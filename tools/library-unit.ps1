param([string]$Test='library_test',[string]$Mode='run',[string]$Scratch='')
$ErrorActionPreference='Stop'
[Console]::OutputEncoding=[Text.UTF8Encoding]::new($false)
$root=(Split-Path (Split-Path $PSScriptRoot)).Replace('\','/')  # tools -> work -> isolated root
Set-Location "$root/work"
$zig = if ($env:ZIG_EXE) { $env:ZIG_EXE } elseif (Test-Path "$root/work/.devtools/ziglang/zig.exe") { "$root/work/.devtools/ziglang/zig.exe" } elseif (Test-Path ".devtools/ziglang/zig.exe") { ".devtools/ziglang/zig.exe" } else { "zig" }
$env:ZIG_GLOBAL_CACHE_DIR="$root/work/.cache/zig-global"
$env:ZIG_LOCAL_CACHE_DIR="$root/work/.cache/zig-local"
New-Item -Type Directory -Force build | Out-Null
$source=@("tools/unit/$Test.cpp",'src/library.cpp','src/refcore.cpp')
if($Test -in @('image_budget_test','reload_failure_test','r2_gdi_test','bugfix_20261213_test','drop_fix_test')){$source+=@('src/refmem.cpp','src/refsfile.cpp','src/refgeom.cpp','src/canvas.cpp','src/preferences.cpp')}
if($Test -eq 'bugfix_20261213_test'){$source+=@('src/sai.cpp')}
if($Test -eq 'drop_fix_test'){$source+=@('src/dropfix.cpp','src/sai.cpp')}
if($Test -eq 'floating_view_test'){$source+=@('src/dropfix.cpp')}
if($Test -in @('management_test','concurrency_test','input_management_test','backup_live_test','thread_start_test','management_async_test','management_edit_test','close_input_lifecycle_test','management_switch_test','host_affinity_test','r2_protocol_test','r2_exit_test','floating_view_test')){$source+=@('src/management.cpp')}
if($Test -in @('library_lifecycle_test','portable_test','management_test','storage_safety_test','concurrency_test','image_portable_test','input_management_test','backup_live_test','failure_notice_test','doc_isolation_test','legacy_notice_test','thread_start_test','management_async_test','management_edit_test','close_input_lifecycle_test','close_durability_test','saveas_close_test','close_settle_test','management_switch_test','host_affinity_test','r2_protocol_test','r2_exit_test','floating_view_test')){$source+=@('src/refsfile.cpp','src/refgeom.cpp','src/canvas.cpp','src/preferences.cpp')}
Write-Output ('COMPILE_SOURCES='+($source|ConvertTo-Json -Compress))
Write-Output ('SOURCE_SHA256='+(@($source|ForEach-Object {@{path=$_;sha256=(Get-FileHash -LiteralPath $_ -Algorithm SHA256).Hash.ToLowerInvariant()}})|ConvertTo-Json -Depth 4 -Compress))
& $zig c++ -std=c++17 -target x86_64-windows-gnu -O1 -w -DREFBOARD_TEST -Isrc @source -o "build/$Test.exe" -municode -lbcrypt -lshell32 -lole32 -luuid -luser32 -lgdi32 -lcomdlg32 -lgdiplus -lshlwapi -lpsapi
Write-Output "COMPILE_EXIT=$LASTEXITCODE"
if($LASTEXITCODE -ne 0){exit 90}
Write-Output "COMPILE_OK $Test"
if($Mode -eq 'compile'){exit 0}
if(!$Scratch){$Scratch="$root/s/$($Test.Substring(0,[Math]::Min(8,$Test.Length)))-$([guid]::NewGuid().ToString('N').Substring(0,6))"}
New-Item -Type Directory -Force $Scratch | Out-Null
$env:LOCALAPPDATA=$Scratch
$env:REFBOARD_TEST_LIBRARY="$Scratch/library"
Write-Output ('RUN_ARGV='+(@("$root/work/build/$Test.exe",$Scratch)|ConvertTo-Json -Compress))
Write-Output "RUN_SCRATCH=$Scratch"
& "./build/$Test.exe" $Scratch
exit $LASTEXITCODE
