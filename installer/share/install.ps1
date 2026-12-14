# SAI2 参考图板 安装 / 卸载。只用 Windows 自带的 PowerShell。
#   安装：双击「安装.cmd」   卸载：双击「卸载.cmd」
#   指定目录：powershell -ExecutionPolicy Bypass -File install.ps1 -Action install -SaiDir "SAI2 所在文件夹"
param([ValidateSet('install', 'uninstall')][string]$Action = 'install', [string]$SaiDir, [switch]$Quiet)
$ErrorActionPreference = 'Stop'
$Version = '0.6.1'
$PluginName = 'userenv.dll'            # 插件：sai2.exe 本来就加载这个名字，Windows 先找程序目录
$LegacyName = 'refboard.dll'     # 0.4.7 及以前：改过 sai2.exe 来加载它
$BackupName = 'sai2.exe.before-refboard'
# 支持的 sai2.exe（SHA256）
$Supported = @{
    '041AC5954AA66B37DF7930248775550BF96C23D24120EFC81D97F7E8BAFEF363' = '2026.07.29'
    '502D8AB95FE86AF164C4677CCE0FFF756BA2F2E65F458EF0F3BD8A5200C422A0' = '2026.09.25'
    'BF2747E8F14B44FA2473ADC7FBBE69728CC131575D79587D0F083EDEF0435DB3' = '2026.10.11'
    'DBCC58C6F3FE42139BB5113D917542270AF3C03928536BA3ACF55276F16423C5' = '2026.10.19'
    'AD4F7E66075D15DE5F8CCF86BF04FB91314195C3EF8F4F581823322A1F763CB4' = '2026.09.25（汉化）'
    '3163A7678B3DE5908B0970A07B764FBA0515FB822F80A84B7D92D6B32DDC3283' = '2026.10.11（汉化）'
    'F1CC2C89DDCB30BC0232A2C15D722949E0EE031798C7EF3CADDD13F4BF63EE40' = '2026.10.19（汉化）'
}

function Say($text) { Write-Host $text }
function Stop-With($text) { Write-Host ''; Write-Host "没有完成：$text" -ForegroundColor Red; exit 1 }
function Hash($path) { (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash }
function Has-Bytes($path, $text) {
    $bytes = [IO.File]::ReadAllBytes($path)
    $needle = [Text.Encoding]::ASCII.GetBytes($text)
    $s = [Text.Encoding]::GetEncoding(28591).GetString($bytes)
    return $s.Contains([Text.Encoding]::GetEncoding(28591).GetString($needle))
}
function Is-Ours($path) { (Test-Path -LiteralPath $path) -and (Has-Bytes $path 'rb_anchor') }

function Find-Sai {
    if ($SaiDir) { return $SaiDir }
    if (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'sai2.exe')) { return $PSScriptRoot }
    $running = Get-Process sai2 -ErrorAction SilentlyContinue | Where-Object Path | Select-Object -First 1
    if ($running) { return Split-Path $running.Path }
    foreach ($c in @("$env:ProgramFiles\PaintTool SAI Ver2", "${env:ProgramFiles(x86)}\PaintTool SAI Ver2", 'C:\PaintTool SAI Ver2', 'D:\PaintTool SAI Ver2')) {
        if ($c -and (Test-Path -LiteralPath (Join-Path $c 'sai2.exe'))) { return $c }
    }
    Add-Type -AssemblyName System.Windows.Forms
    $dialog = New-Object System.Windows.Forms.FolderBrowserDialog
    $dialog.Description = '请选择 SAI2 所在的文件夹（里面有 sai2.exe）'
    if ($dialog.ShowDialog() -ne 'OK') { Stop-With '没有选择文件夹。' }
    return $dialog.SelectedPath
}

$dir = Find-Sai
$exe = Join-Path $dir 'sai2.exe'
if (-not (Test-Path -LiteralPath $exe)) { Stop-With "这个文件夹里没有 sai2.exe：$dir" }
Say "SAI2 文件夹：$dir"
$open = Get-Process sai2 -ErrorAction SilentlyContinue | Where-Object { $_.Path -and ((Resolve-Path $_.Path).Path -eq (Resolve-Path -LiteralPath $exe).Path) }
if ($open) { Stop-With 'SAI2 正在运行。请先保存作品并关闭 SAI2，再运行一次。' }

$plugin = Join-Path $dir $PluginName
$backup = Join-Path $dir $BackupName
$legacy = Join-Path $dir $LegacyName
$h = Hash $exe
$kind = 'original'
if (-not $Supported.ContainsKey($h)) {
    # 旧版参考图板改过的 sai2.exe：有原版备份，exe 里能找到 refboard.dll
    if ((Test-Path -LiteralPath $backup) -and $Supported.ContainsKey((Hash $backup)) -and (Has-Bytes $exe $LegacyName)) {
        $kind = 'legacy'
        $h = Hash $backup
    } elseif ($Action -eq 'install') {
        Stop-With ('这个 sai2.exe 不在支持的版本里（支持：' + (($Supported.Values | Sort-Object) -join '、') + '），没有改动任何文件。')
    }
}

function Restore-Program {
    Copy-Item -LiteralPath $backup $exe -Force
    if ((Hash $exe) -ne $h) { Stop-With "还原后的 sai2.exe 校验不对。请手动用 $BackupName 替换 sai2.exe。" }
    Remove-Item -LiteralPath $backup, $legacy -Force -ErrorAction SilentlyContinue
    Say '旧版参考图板改过的 sai2.exe 已还原成原版。'
}

if ($Action -eq 'install') {
    $src = Join-Path $PSScriptRoot $PluginName
    if (-not (Test-Path -LiteralPath $src)) { Stop-With "安装包里缺少 $PluginName，请重新解压完整的压缩包。" }
    if ((Test-Path -LiteralPath $plugin) -and -not (Is-Ours $plugin)) {
        Stop-With "SAI2 文件夹里已经有一个不属于参考图板的 $PluginName（可能是别的插件）。为免冲突没有安装，没有改动任何文件。"
    }
    $update = Test-Path -LiteralPath $plugin
    if ($kind -eq 'legacy') { Restore-Program }
    Copy-Item -LiteralPath $src $plugin -Force
    if ((Hash $plugin) -ne (Hash $src)) { Stop-With '插件文件复制后校验不对，请再运行一次。' }
    Say ''
    Say $(if ($update) { "参考图板已更新到 $Version。" } else { "参考图板 $Version 安装完成。" }) 
    Say "SAI2 版本：$($Supported[$h])。sai2.exe 没有被修改。"
    Say '现在可以打开 SAI2 了。'
} else {
    if ($kind -eq 'legacy') { Restore-Program }
    if (Test-Path -LiteralPath $plugin) {
        if (Is-Ours $plugin) { Remove-Item -LiteralPath $plugin -Force; Say '参考图板已卸载。' }
        else { Say "注意：$PluginName 不属于参考图板，没有删除。" }
    } else {
        Say '这个 SAI2 文件夹里没有装参考图板。'
    }
    Remove-Item -LiteralPath $legacy, (Join-Path $dir 'refboard-install.json') -Force -ErrorAction SilentlyContinue
    Say '已保存的参考图资料库（及旧版 .refs 文件）保留不动，重新安装后还能用。'
}
