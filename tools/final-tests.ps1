$ErrorActionPreference='Stop'
[Console]::OutputEncoding=[Text.UTF8Encoding]::new($false)
$root=(Split-Path (Split-Path $PSScriptRoot)).Replace('\','/')  # tools -> work -> isolated root
$stage=Join-Path $root ('final-tests-'+(Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Path $stage | Out-Null
$failed=0
$new=@('library_test','library_growth_test','library_lifecycle_test','portable_test','management_test','storage_safety_test','concurrency_test','image_portable_test','input_management_test','backup_live_test','failure_notice_test','capacity_test','doc_isolation_test','legacy_notice_test','thread_start_test','package_identity_test','restore_memory_test','restore_atomicity_test','directory_guard_test','image_budget_test','reload_failure_test','management_async_test','close_durability_test','saveas_close_test','management_edit_test','close_input_lifecycle_test','close_settle_test','management_switch_test','host_affinity_test','floating_view_test','bugfix_20261213_test','drop_fix_test')
$old=@('geometry_test','interaction_test','rotation_test','doubleclick_test','mode_load_test','doubleclick_refs_test','image_refs_test','refs_test','host_test')
foreach($test in ($new+$old)) {
  $script=if($test -in $new){'library-unit.ps1'}else{'regress-unit.ps1'}
  $argv=@('-NoProfile','-File',"$root/work/tools/$script",'-Test',$test)
  $start=(Get-Date).ToUniversalTime().ToString('o')
  $p=Start-Process powershell.exe -ArgumentList $argv -NoNewWindow -RedirectStandardOutput "$stage/$test.stdout" -RedirectStandardError "$stage/$test.stderr" -PassThru
  $null=$p.Handle;$p.WaitForExit();$code=$p.ExitCode
  if($null -eq $code){throw "OS exit unavailable: $test"}
  @{argv=$argv;started=$start;ended=(Get-Date).ToUniversalTime().ToString('o');exit_code=$code}|ConvertTo-Json -Depth 5|Set-Content -LiteralPath "$stage/$test.json" -Encoding UTF8
  Write-Output "$test exit=$code"
  if($code -ne 0){$failed++;Get-Content -LiteralPath "$stage/$test.stdout" -Tail 25;Get-Content -LiteralPath "$stage/$test.stderr" -Tail 25}
}
Write-Output "RAW_LOG_DIRECTORY=$stage failed=$failed"
exit [int]($failed -gt 0)
