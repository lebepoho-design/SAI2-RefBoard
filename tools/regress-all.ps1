$ErrorActionPreference='Stop'
[Console]::OutputEncoding=[Text.UTF8Encoding]::new($false)
$root='F:/sai2-library-portable-20261111'
$stage=Join-Path $root ('regression-'+(Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Path $stage | Out-Null
$failed=0
foreach($test in @('geometry_test','interaction_test','rotation_test','doubleclick_test','mode_load_test','doubleclick_refs_test','image_refs_test','refs_test')) {
  $argv=@('-NoProfile','-File',"$root/work/tools/regress-unit.ps1",'-Test',$test)
  $start=(Get-Date).ToUniversalTime().ToString('o')
  $p=Start-Process powershell.exe -ArgumentList $argv -NoNewWindow -RedirectStandardOutput "$stage/$test.stdout" -RedirectStandardError "$stage/$test.stderr" -PassThru
  $null=$p.Handle
  $p.WaitForExit();$code=$p.ExitCode
  if($null -eq $code){throw "OS exit status unavailable for $test"}
  $record=@{argv=$argv;started=$start;ended=(Get-Date).ToUniversalTime().ToString('o');exit_code=$code}
  $record|ConvertTo-Json -Depth 5|Set-Content -LiteralPath "$stage/$test.json" -Encoding UTF8
  Write-Output "$test exit=$code"
  if($code -ne 0){$failed++;Get-Content -LiteralPath "$stage/$test.stdout" -Tail 25;Get-Content -LiteralPath "$stage/$test.stderr" -Tail 25}
}
Write-Output "RAW_LOG_DIRECTORY=$stage failed=$failed"
exit [int]($failed -gt 0)
