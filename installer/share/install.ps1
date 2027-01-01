# SAI2 参考图板 安装 / 卸载。只用 Windows 自带的 PowerShell 5.1。
#   安装：双击「安装.cmd」   卸载：双击「卸载.cmd」
#   指定目录：powershell -ExecutionPolicy Bypass -File install.ps1 -Action install -SaiDir "SAI2 所在文件夹"
param([ValidateSet('install', 'uninstall')][string]$Action = 'install', [string]$SaiDir, [switch]$Quiet)
$ErrorActionPreference = 'Stop'
$Version = '0.6.2'
$PluginName = 'userenv.dll'            # 插件：sai2.exe 本来就加载这个名字，Windows 先找程序目录
$LegacyName = 'refboard.dll'           # 0.4.7 及以前：改过 sai2.exe 来加载它
$BackupName = 'sai2.exe.before-refboard'
$MaxSearchDepth = 3
$SupportedSummary = '2026.07.29 / 2026.09.25 / 2026.10.11 / 2026.10.19'

# 已知 sai2.exe 快速校验表（SHA-256）；未命中时回退到与运行时 DLL 完全一致的 PE64 多点代码指纹校验
$Supported = @{
    '041AC5954AA66B37DF7930248775550BF96C23D24120EFC81D97F7E8BAFEF363' = '2026.07.29'
    '502D8AB95FE86AF164C4677CCE0FFF756BA2F2E65F458EF0F3BD8A5200C422A0' = '2026.09.25'
    'BF2747E8F14B44FA2473ADC7FBBE69728CC131575D79587D0F083EDEF0435DB3' = '2026.10.11'
    'DBCC58C6F3FE42139BB5113D917542270AF3C03928536BA3ACF55276F16423C5' = '2026.10.19'
    'AD4F7E66075D15DE5F8CCF86BF04FB91314195C3EF8F4F581823322A1F763CB4' = '2026.09.25（汉化）'
    '3163A7678B3DE5908B0970A07B764FBA0515FB822F80A84B7D92D6B32DDC3283' = '2026.10.11（汉化）'
    'F1CC2C89DDCB30BC0232A2C15D722949E0EE031798C7EF3CADDD13F4BF63EE40' = '2026.10.19（汉化）'
}

function ConvertFrom-Hex([string]$Hex) {
    $count = [int]($Hex.Length / 2)
    $out = New-Object byte[] $count
    for ($i = 0; $i -lt $count; $i++) {
        $out[$i] = [Convert]::ToByte($Hex.Substring($i * 2, 2), 16)
    }
    return ,$out
}

# 共享结构化代码指纹（与 src/sai.cpp、installer/install.py 保持 100% 一致）
$SIG_SAMPLE        = ConvertFrom-Hex '40534883ec304c8b5160488b5168b800010000488bd9668541727409488b89c0000000eb07488b89c80000004885c9'
$SIG_APPLY_PICK    = ConvertFrom-Hex '4883ec28488b51684c8bc1488b4a08488bc148894c243048c1e8303d00400000'
$SIG_POST          = ConvertFrom-Hex '41b820000000e9f5feffffcccccccccc4533c0e9e8feffff'
$SIG_RUN_OP_HEAD   = ConvertFrom-Hex '4883ec384c8bc9c7442428000000004889542420'
$SIG_RUN_OP_TAIL   = ConvertFrom-Hex '4883c438c3'
$SIG_WORKER_PROLOG = ConvertFrom-Hex '48895c2410488974241848897c2420554154415541564157'
$SIG_MODAL_PROLOG  = ConvertFrom-Hex '48895c2408488974241048897c2418'
$SIG_SEL_BOUNDS    = ConvertFrom-Hex '4889542410534881ec900000004c8d442420ba03000000488bd9e881fdffff84c075094881c4900000005bc3'
$SIG_SET_FG_00     = ConvertFrom-Hex '4883ec38f30f1015'
$SIG_SET_FG_0C     = ConvertFrom-Hex 'f30f1005'
$SIG_SET_FG_14     = ConvertFrom-Hex '8bc1c1e8108bd1880d'
$SIG_SET_FG_27     = ConvertFrom-Hex '0fb6c0c1ea08f30f1144242c'
$SIG_HAND_00       = ConvertFrom-Hex '40564883ec2083b90c07000005488bf10f8594000000f20f2c81c8000000448b05'
$SIG_HAND_25       = ConvertFrom-Hex '48895c243041b10133d248897c2438f20f2c99d00000002b05'
$SIG_HAND_42       = ConvertFrom-Hex '488b49482b1d'
$SIG_PAN_VIEW      = ConvertFrom-Hex '48895c2408488974241048897c241841544883ec40418bf0448be2488bd94881c150030000e8'
$SIG_SET_ROT       = ConvertFrom-Hex '4883ec480f104128440fb64910488d44243048894424280fb64111448bc20f294424308b510888442420e821faffff4883c448c3'
$SIG_EDIT_MODE_TAIL = ConvertFrom-Hex 'ffc883f8017718803d'
$OP_48_8B_1D       = ConvertFrom-Hex '488b1d'
$OP_39_53_1C       = ConvertFrom-Hex '39531c'
$OP_48_8D_15       = ConvertFrom-Hex '488d15'
$OP_4C_8D_05       = ConvertFrom-Hex '4c8d05'
$OP_48_8D_0D       = ConvertFrom-Hex '488d0d'
$OP_E8             = ConvertFrom-Hex 'e8'
$OP_88_05          = ConvertFrom-Hex '8805'
$OP_88_15          = ConvertFrom-Hex '8815'
$OP_C6_05          = ConvertFrom-Hex 'c605'
$OP_FF             = ConvertFrom-Hex 'ff'
$OP_8B_05          = ConvertFrom-Hex '8b05'
$TEXT_SEC_NAME     = ConvertFrom-Hex '2e74657874000000'  # .text\0\0\0
$SCN_MEM_EXECUTE   = [int64]0x20000000
$SCN_MEM_WRITE     = [int64]2147483648                   # 0x80000000 (avoid PS 5.1 signed int32)

$CanonicalTargets = @(
    @{
        version = '2026.07.29'
        sample = [int64]0x1f9e10; apply_pick = [int64]0x1ecf30; post = [int64]0xb4c0; run_op = [int64]0xd8a0
        sel_bounds = [int64]0x119250; set_fg_rgb = [int64]0x1923a0; fg_argb = [int64]0x4717d0; cur_tool = [int64]0x48fe30
        edit_mode = [int64]0x471180; hand_drag = [int64]0x1fad60; pan_view = [int64]0x1f5190; set_rot = [int64]0xe1d90
        press_x = [int64]0x477a28; press_y = [int64]0x477a2c; ct_off = [int64]0x69; edit_mode_site = [int64]0x1fa530
    },
    @{
        version = '2026.09.25'
        sample = [int64]0x1fca40; apply_pick = [int64]0x1eef10; post = [int64]0xb550; run_op = [int64]0xdbe0
        sel_bounds = [int64]0x11b580; set_fg_rgb = [int64]0x194870; fg_argb = [int64]0x4786e8; cur_tool = [int64]0x496d70
        edit_mode = [int64]0x478080; hand_drag = [int64]0x1fdac0; pan_view = [int64]0x1f83d0; set_rot = [int64]0xe3f60
        press_x = [int64]0x47e978; press_y = [int64]0x47e97c; ct_off = [int64]0x6e; edit_mode_site = [int64]0x1fd280
    },
    @{
        version = '2026.10.11'
        sample = [int64]0x1fde80; apply_pick = [int64]0x1f0180; post = [int64]0xb8a0; run_op = [int64]0xe000
        sel_bounds = [int64]0x11b760; set_fg_rgb = [int64]0x195000; fg_argb = [int64]0x47a818; cur_tool = [int64]0x498ef0
        edit_mode = [int64]0x47a180; hand_drag = [int64]0x1fef00; pan_view = [int64]0x1f9800; set_rot = [int64]0xe40a0
        press_x = [int64]0x480af8; press_y = [int64]0x480afc; ct_off = [int64]0x6e; edit_mode_site = [int64]0x1fe6c0
    },
    @{
        version = '2026.10.19'
        sample = [int64]0x1fdb70; apply_pick = [int64]0x1efe50; post = [int64]0xb890; run_op = [int64]0xe020
        sel_bounds = [int64]0x11b850; set_fg_rgb = [int64]0x195170; fg_argb = [int64]0x47a818; cur_tool = [int64]0x498ef0
        edit_mode = [int64]0x47a180; hand_drag = [int64]0x1febf0; pan_view = [int64]0x1f9500; set_rot = [int64]0xe4130
        press_x = [int64]0x480af8; press_y = [int64]0x480afc; ct_off = [int64]0x6e; edit_mode_site = [int64]0x1fe3b0
    }
)

$Latin1 = [Text.Encoding]::GetEncoding(28591)
$SaiUtf16Needle = $Latin1.GetString([Text.Encoding]::Unicode.GetBytes('PaintTool SAI Ver.2'))

function Say($text) { Write-Host $text }
function Stop-With($text) { Write-Host ''; Write-Host "没有完成：$text" -ForegroundColor Red; exit 1 }

function Get-Sha256Hex([byte[]]$Bytes) {
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        $digest = $sha.ComputeHash($Bytes)
        return ([BitConverter]::ToString($digest).Replace('-', ''))
    } finally {
        $sha.Dispose()
    }
}

function Hash([string]$Path) {
    return Get-Sha256Hex ([IO.File]::ReadAllBytes($Path))
}

function Test-BytesContainsAscii([byte[]]$Bytes, [string]$Text) {
    if ($null -eq $Bytes -or $Bytes.Length -eq 0) { return $false }
    $hay = $script:Latin1.GetString($Bytes)
    return ($hay.IndexOf($Text, [StringComparison]::OrdinalIgnoreCase) -ge 0)
}

function Has-Bytes([string]$Path, [string]$Text) {
    try {
        if (-not [IO.File]::Exists($Path)) { return $false }
        $bytes = [IO.File]::ReadAllBytes($Path)
        return Test-BytesContainsAscii $bytes $Text
    } catch {
        return $false
    }
}

function Is-Ours([string]$Path) {
    return ([IO.File]::Exists($Path)) -and (Has-Bytes $Path 'rb_anchor')
}

function Test-BytesAt([byte[]]$Bytes, [int64]$Offset, [byte[]]$Pattern) {
    if ($Offset -lt 0 -or ($Offset + $Pattern.Length) -gt [int64]$Bytes.Length) { return $false }
    $base = [int]$Offset
    for ($i = 0; $i -lt $Pattern.Length; $i++) {
        if ($Bytes[$base + $i] -ne $Pattern[$i]) { return $false }
    }
    return $true
}

function Get-CleanSecName([byte[]]$Bytes, [int64]$Offset) {
    $sb = New-Object Text.StringBuilder
    for ($i = 0; $i -lt 8; $i++) {
        $b = $Bytes[[int]($Offset + $i)]
        if ($b -eq 0) { break }
        if ($b -ge 32 -and $b -lt 127) {
            [void]$sb.Append([char]$b)
        } else {
            [void]$sb.Append('?')
        }
    }
    $res = $sb.ToString()
    if ([string]::IsNullOrEmpty($res)) { return '(空)' }
    return $res
}

function Parse-PeInfo([byte[]]$Bytes) {
    $len = [int64]$Bytes.Length
    if ($len -lt 0x40 -or $Bytes[0] -ne 0x4D -or $Bytes[1] -ne 0x5A) { return $null }
    $lfanew = [int64][BitConverter]::ToUInt32($Bytes, 0x3C)
    if ($lfanew -le 0 -or ($lfanew + 24) -gt $len) { return $null }
    if ($Bytes[[int]$lfanew] -ne 0x50 -or $Bytes[[int]($lfanew + 1)] -ne 0x45 -or $Bytes[[int]($lfanew + 2)] -ne 0 -or $Bytes[[int]($lfanew + 3)] -ne 0) {
        return $null
    }
    $machine = [int64][BitConverter]::ToUInt16($Bytes, [int]($lfanew + 4))
    $numSec  = [int64][BitConverter]::ToUInt16($Bytes, [int]($lfanew + 6))
    $optSize = [int64][BitConverter]::ToUInt16($Bytes, [int]($lfanew + 20))
    $magic   = [int64]0
    if ($optSize -ge 2 -and ($lfanew + 26) -le $len) {
        $magic = [int64][BitConverter]::ToUInt16($Bytes, [int]($lfanew + 24))
    }
    $isPe64 = ($machine -eq 0x8664 -and $magic -eq 0x020B -and $optSize -ge 240 -and ($lfanew + 264) -le $len)
    $isPe32 = ($machine -eq 0x014C -or $magic -eq 0x010B)
    $sizeOfImage = [int64]0
    if ($isPe64 -or ($isPe32 -and $optSize -ge 60 -and ($lfanew + 84) -le $len)) {
        $sizeOfImage = [int64][BitConverter]::ToUInt32($Bytes, [int]($lfanew + 24 + 56))
    }
    $tableOff = $lfanew + 24 + $optSize
    $sections = New-Object System.Collections.ArrayList
    if ($numSec -ge 1 -and ($tableOff + $numSec * 40) -le $len) {
        for ($i = 0; $i -lt $numSec; $i++) {
            $o = $tableOff + $i * 40
            $sec = @{
                NameOff  = $o
                Name     = Get-CleanSecName $Bytes $o
                IsText8  = Test-BytesAt $Bytes $o $script:TEXT_SEC_NAME
                VSize    = [int64][BitConverter]::ToUInt32($Bytes, [int]($o + 8))
                VA       = [int64][BitConverter]::ToUInt32($Bytes, [int]($o + 12))
                RawSize  = [int64][BitConverter]::ToUInt32($Bytes, [int]($o + 16))
                RawPtr   = [int64][BitConverter]::ToUInt32($Bytes, [int]($o + 20))
                Chars    = [int64][BitConverter]::ToUInt32($Bytes, [int]($o + 36))
            }
            [void]$sections.Add($sec)
        }
    }
    return @{
        Lfanew      = $lfanew
        Machine     = $machine
        NumSec      = $numSec
        OptSize     = $optSize
        Magic       = $magic
        IsPe64      = $isPe64
        IsPe32      = $isPe32
        SizeOfImage = $sizeOfImage
        Sections    = $sections
    }
}

function Test-StructuralMatch([byte[]]$Bytes, [hashtable]$Pe) {
    if ($null -eq $Pe -or -not $Pe.IsPe64 -or $Pe.Sections.Count -lt 1) { return $null }
    $sec0 = $Pe.Sections[0]
    if (-not $sec0.IsText8 -or $sec0.VA -ne 0x1000) { return $null }
    if (($sec0.Chars -band $script:SCN_MEM_EXECUTE) -eq 0) { return $null }
    if (($sec0.RawPtr + $sec0.RawSize) -gt [int64]$Bytes.Length) { return $null }

    $sizeOfImage = $Pe.SizeOfImage
    $sec0RawPtr  = $sec0.RawPtr
    $sec0RawSize = $sec0.RawSize

    $writable = New-Object System.Collections.ArrayList
    foreach ($s in $Pe.Sections) {
        if (($s.Chars -band $script:SCN_MEM_WRITE) -ne 0) {
            $span = $s.VSize
            if ($s.RawSize -gt $span) { $span = $s.RawSize }
            [void]$writable.Add(@{ Start = $s.VA; End = ($s.VA + $span) })
        }
    }

    function Test-WritableRva([int64]$Rva) {
        if ($Rva -lt 0 -or ($Rva + 8) -gt $sizeOfImage) { return $false }
        foreach ($w in $writable) {
            if ($Rva -ge $w.Start -and ($Rva + 8) -le $w.End) { return $true }
        }
        return $false
    }

    function Test-TextSlice([int64]$Rva, [byte[]]$Pat) {
        if ($Rva -lt 0x1000) { return $false }
        $rel = $Rva - 0x1000
        if (($rel + $Pat.Length) -gt $sec0RawSize) { return $false }
        return Test-BytesAt $Bytes ($sec0RawPtr + $rel) $Pat
    }

    function Get-RipTarget([int64]$BaseRva, [int64]$DispOff, [int64]$InstrEnd) {
        $rva = $BaseRva + $DispOff
        if ($rva -lt 0x1000) { return [int64]-1 }
        $rel = $rva - 0x1000
        if (($rel + 4) -gt $sec0RawSize) { return [int64]-1 }
        $disp = [int64][BitConverter]::ToInt32($Bytes, [int]($sec0RawPtr + $rel))
        $target = $BaseRva + $InstrEnd + $disp
        if ($target -lt 0) { return [int64]-1 }
        return $target
    }

    $matched = New-Object System.Collections.ArrayList
    foreach ($t in $script:CanonicalTargets) {
        # 0. Writable globals.
        if (-not (Test-WritableRva $t.fg_argb))   { continue }
        if (-not (Test-WritableRva $t.cur_tool))  { continue }
        if (-not (Test-WritableRva $t.edit_mode)) { continue }
        if (-not (Test-WritableRva $t.press_x))   { continue }
        if (-not (Test-WritableRva $t.press_y))   { continue }

        # 1. sample.
        if (-not (Test-TextSlice $t.sample $SIG_SAMPLE)) { continue }

        # 2. apply_pick + current_tool.
        if (-not (Test-TextSlice $t.apply_pick $SIG_APPLY_PICK)) { continue }
        $ct = $t.apply_pick + $t.ct_off
        if (-not (Test-TextSlice $ct $OP_48_8B_1D)) { continue }
        if (-not (Test-TextSlice ($ct + 7) $OP_39_53_1C)) { continue }
        if ((Get-RipTarget $ct 3 7) -ne $t.cur_tool) { continue }

        # 3. post.
        if (-not (Test-TextSlice $t.post $SIG_POST)) { continue }

        # 4. run_operation + worker + modal_run.
        if (-not (Test-TextSlice $t.run_op $SIG_RUN_OP_HEAD)) { continue }
        if (-not (Test-TextSlice ($t.run_op + 20) $OP_48_8D_15)) { continue }
        if (-not (Test-TextSlice ($t.run_op + 27) $OP_4C_8D_05)) { continue }
        if (-not (Test-TextSlice ($t.run_op + 34) $OP_48_8D_0D)) { continue }
        if (-not (Test-TextSlice ($t.run_op + 41) $OP_E8)) { continue }
        if (-not (Test-TextSlice ($t.run_op + 46) $SIG_RUN_OP_TAIL)) { continue }
        $workerRva = Get-RipTarget $t.run_op 37 41
        $modalRva  = Get-RipTarget $t.run_op 42 46
        if ($workerRva -lt 0 -or -not (Test-TextSlice $workerRva $SIG_WORKER_PROLOG)) { continue }
        if ($modalRva -lt 0 -or -not (Test-TextSlice $modalRva $SIG_MODAL_PROLOG)) { continue }

        # 5. selection_bounds.
        if (-not (Test-TextSlice $t.sel_bounds $SIG_SEL_BOUNDS)) { continue }

        # 6. set_fg_rgb + fg_argb.
        if (-not (Test-TextSlice $t.set_fg_rgb $SIG_SET_FG_00)) { continue }
        if (-not (Test-TextSlice ($t.set_fg_rgb + 0x0C) $SIG_SET_FG_0C)) { continue }
        if (-not (Test-TextSlice ($t.set_fg_rgb + 0x14) $SIG_SET_FG_14)) { continue }
        if (-not (Test-TextSlice ($t.set_fg_rgb + 0x21) $OP_88_05)) { continue }
        if (-not (Test-TextSlice ($t.set_fg_rgb + 0x27) $SIG_SET_FG_27)) { continue }
        if (-not (Test-TextSlice ($t.set_fg_rgb + 0x33) $OP_88_15)) { continue }
        if (-not (Test-TextSlice ($t.set_fg_rgb + 0x39) $OP_C6_05)) { continue }
        if (-not (Test-TextSlice ($t.set_fg_rgb + 0x3F) $OP_FF)) { continue }
        if ((Get-RipTarget $t.set_fg_rgb 0x1D 0x21) -ne $t.fg_argb) { continue }
        if ((Get-RipTarget $t.set_fg_rgb 0x23 0x27) -ne ($t.fg_argb + 2)) { continue }
        if ((Get-RipTarget $t.set_fg_rgb 0x35 0x39) -ne ($t.fg_argb + 1)) { continue }
        if ((Get-RipTarget $t.set_fg_rgb 0x3B 0x40) -ne ($t.fg_argb + 3)) { continue }

        # 7. hand_drag + press_x + press_y.
        if (-not (Test-TextSlice $t.hand_drag $SIG_HAND_00)) { continue }
        if (-not (Test-TextSlice ($t.hand_drag + 0x25) $SIG_HAND_25)) { continue }
        if (-not (Test-TextSlice ($t.hand_drag + 0x42) $SIG_HAND_42)) { continue }
        if ((Get-RipTarget $t.hand_drag 0x3E 0x42) -ne $t.press_x) { continue }
        if ((Get-RipTarget $t.hand_drag 0x48 0x4C) -ne $t.press_y) { continue }

        # 8. pan_view.
        if (-not (Test-TextSlice $t.pan_view $SIG_PAN_VIEW)) { continue }

        # 9. set_rotation.
        if (-not (Test-TextSlice $t.set_rot $SIG_SET_ROT)) { continue }

        # 10. edit_mode.
        if (-not (Test-TextSlice $t.edit_mode_site $OP_8B_05)) { continue }
        if (-not (Test-TextSlice ($t.edit_mode_site + 6) $SIG_EDIT_MODE_TAIL)) { continue }
        if ((Get-RipTarget $t.edit_mode_site 2 6) -ne $t.edit_mode) { continue }

        [void]$matched.Add($t.version)
    }

    if ($matched.Count -eq 1) { return $matched[0] }
    return $null
}

function Get-SaiVersionString([byte[]]$Bytes, [string]$Path) {
    $hay = $script:Latin1.GetString($Bytes)
    $idx = 0
    $fallback = ''
    while ($true) {
        $pos = $hay.IndexOf($script:SaiUtf16Needle, $idx, [StringComparison]::Ordinal)
        if ($pos -lt 0) { break }
        $end = $pos
        $limit = [Math]::Min($Bytes.Length - 1, $pos + 240)
        while (($end + 1) -lt $limit) {
            if ($Bytes[$end] -eq 0 -and $Bytes[$end + 1] -eq 0) { break }
            $end += 2
        }
        if ($end -gt $pos) {
            $s = [Text.Encoding]::Unicode.GetString($Bytes, $pos, $end - $pos).Trim()
            if ($s) {
                if ($s -match '20\d\d\.\d\d\.\d\d') { return $s }
                if (-not $fallback) { $fallback = $s }
            }
        }
        $idx = $pos + 2
    }
    if ($fallback) { return $fallback }
    if ($Path) {
        try {
            $vi = [Diagnostics.FileVersionInfo]::GetVersionInfo($Path)
            if ($vi -and $vi.FileDescription) { return $vi.FileDescription.Trim() }
        } catch {}
    }
    return ''
}

function Test-LegacyPatched([byte[]]$Bytes, [hashtable]$Pe) {
    if ($null -eq $Pe -or -not $Pe.IsPe64) { return $false }
    foreach ($s in $Pe.Sections) {
        if ($s.Name -eq '.rbimp') { return $true }
    }
    return Test-BytesContainsAscii $Bytes $script:LegacyName
}

function Inspect-Exe([string]$ExePath, [bool]$CheckLegacy = $true) {
    $dir = Split-Path -Path $ExePath -Parent
    try {
        $bytes = [IO.File]::ReadAllBytes($ExePath)
    } catch {
        return @{ Status = 'invalid'; Path = $ExePath; Dir = $dir; ShortHash = '' }
    }
    $hash = Get-Sha256Hex $bytes
    $shortHash = $hash.Substring(0, 12)
    if ($script:Supported.ContainsKey($hash)) {
        return @{
            Status    = 'supported_exact'
            Kind      = 'original'
            Path      = $ExePath
            Dir       = $dir
            Sha256    = $hash
            ShortHash = $shortHash
            Version   = $script:Supported[$hash]
        }
    }

    $pe = Parse-PeInfo $bytes
    $fileName = [IO.Path]::GetFileName($ExePath)
    if ($CheckLegacy -and ($fileName -ieq 'sai2.exe') -and (Test-LegacyPatched $bytes $pe)) {
        $backup = Join-Path $dir $script:BackupName
        if ([IO.File]::Exists($backup)) {
            $bk = Inspect-Exe $backup $false
            if ($bk.Status -eq 'supported_exact' -or $bk.Status -eq 'supported_structural') {
                return @{
                    Status     = 'legacy'
                    Kind       = 'legacy'
                    Path       = $ExePath
                    Dir        = $dir
                    BackupPath = $backup
                    Sha256     = $bk.Sha256
                    ShortHash  = $bk.ShortHash
                    Version    = $bk.Version
                }
            }
        }
        return @{
            Status    = 'legacy_broken'
            Path      = $ExePath
            Dir       = $dir
            ShortHash = $shortHash
        }
    }

    if ($null -eq $pe) {
        return @{ Status = 'invalid'; Path = $ExePath; Dir = $dir; ShortHash = $shortHash }
    }

    if ($pe.IsPe32 -and -not $pe.IsPe64) {
        $verStr = Get-SaiVersionString $bytes $ExePath
        $isSai = (-not [string]::IsNullOrEmpty($verStr)) -or ($script:Latin1.GetString($bytes).IndexOf($script:SaiUtf16Needle, [StringComparison]::Ordinal) -ge 0)
        return @{
            Status        = 'unsupported_32bit'
            Path          = $ExePath
            Dir           = $dir
            Arch          = '32 位 (x86)'
            VersionString = $verStr
            IsSai         = $isSai
            ShortHash     = $shortHash
        }
    }

    if ($pe.IsPe64) {
        $matchedVer = Test-StructuralMatch $bytes $pe
        if ($matchedVer) {
            return @{
                Status    = 'supported_structural'
                Kind      = 'original'
                Path      = $ExePath
                Dir       = $dir
                Sha256    = $hash
                ShortHash = $shortHash
                Version   = "$matchedVer（兼容修改/汉化版）"
            }
        }
        $verStr = Get-SaiVersionString $bytes $ExePath
        $packedHint = ''
        if ($pe.Sections.Count -ge 1 -and -not $pe.Sections[0].IsText8) {
            $packedHint = "可能被加壳/压缩，首节：$($pe.Sections[0].Name)"
        }
        return @{
            Status        = 'unsupported_64bit'
            Path          = $ExePath
            Dir           = $dir
            Arch          = '64 位 (x64)'
            Size          = [int64]$bytes.Length
            VersionString = $verStr
            PackedHint    = $packedHint
            ShortHash     = $shortHash
        }
    }

    return @{ Status = 'invalid'; Path = $ExePath; Dir = $dir; ShortHash = $shortHash }
}

function Get-WalkDirs([string]$Root, [int]$MaxDepth = $script:MaxSearchDepth) {
    $result = New-Object System.Collections.ArrayList
    $seen = @{}
    $queue = New-Object System.Collections.Queue
    $queue.Enqueue(@{ Path = $Root; Depth = 0 })
    while ($queue.Count -gt 0) {
        $cur = $queue.Dequeue()
        $full = $cur.Path
        try { $full = [IO.Path]::GetFullPath($cur.Path) } catch {}
        if ($seen.ContainsKey($full)) { continue }
        $seen[$full] = $true
        [void]$result.Add(@{ Path = $full; Depth = $cur.Depth })
        if ($cur.Depth -ge $MaxDepth) { continue }
        $subs = @()
        try {
            $subs = @([IO.Directory]::GetDirectories($full) | Sort-Object)
        } catch {
            $subs = @()
        }
        foreach ($sub in $subs) {
            $queue.Enqueue(@{ Path = $sub; Depth = ($cur.Depth + 1) })
        }
    }
    return ,$result
}

function Get-RenamedExePrefilter([string]$Path) {
    try {
        $fi = New-Object IO.FileInfo($Path)
        $size = $fi.Length
    } catch {
        return ''
    }
    if ($size -lt 0x40 -or $size -gt (64 * 1024 * 1024)) { return '' }
    $head = New-Object byte[] 4096
    $got = 0
    try {
        $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
        try {
            $got = $fs.Read($head, 0, $head.Length)
        } finally {
            $fs.Dispose()
        }
    } catch {
        return ''
    }
    if ($got -lt 0x40 -or $head[0] -ne 0x4D -or $head[1] -ne 0x5A) { return '' }
    $lfanew = [int64][BitConverter]::ToUInt32($head, 0x3C)
    if ($lfanew -le 0 -or ($lfanew + 26) -gt $got) { return '' }
    if ($head[[int]$lfanew] -ne 0x50 -or $head[[int]($lfanew + 1)] -ne 0x45 -or $head[[int]($lfanew + 2)] -ne 0 -or $head[[int]($lfanew + 3)] -ne 0) {
        return ''
    }
    $machine = [int64][BitConverter]::ToUInt16($head, [int]($lfanew + 4))
    $numSec  = [int64][BitConverter]::ToUInt16($head, [int]($lfanew + 6))
    $optSize = [int64][BitConverter]::ToUInt16($head, [int]($lfanew + 20))
    $magic   = [int64]0
    if ($optSize -ge 2) { $magic = [int64][BitConverter]::ToUInt16($head, [int]($lfanew + 24)) }
    if ($machine -eq 0x8664 -and $magic -eq 0x020B -and $size -ge (1024 * 1024) -and $numSec -ge 1 -and $optSize -ge 240) {
        $tableOff = $lfanew + 24 + $optSize
        if (($tableOff + 40) -le $got) {
            if ((Test-BytesAt $head $tableOff $script:TEXT_SEC_NAME) -and ([int64][BitConverter]::ToUInt32($head, [int]($tableOff + 12)) -eq 0x1000)) {
                return 'pe64_text'
            }
        }
    } elseif (($machine -eq 0x014C -or $magic -eq 0x010B) -and $size -le (32 * 1024 * 1024)) {
        return 'pe32'
    }
    return ''
}

function Format-Diagnostics([string]$Root, $LegacyBroken, $Unsup64, $Unsup32, $InvalidSai) {
    $lb  = if ($null -eq $LegacyBroken) { @() } else { @($LegacyBroken) }
    $u64 = if ($null -eq $Unsup64)      { @() } else { @($Unsup64) }
    $u32 = if ($null -eq $Unsup32)      { @() } else { @($Unsup32) }
    $inv = if ($null -eq $InvalidSai)   { @() } else { @($InvalidSai) }
    if ($lb.Count -gt 0) {
        $paths = ($lb | ForEach-Object { "  $($_.Path)" }) -join "`r`n"
        return "sai2.exe 被旧版参考图板改过，但备份 $($script:BackupName) 缺失或不对，不做自动处理：`r`n$paths`r`n没有改动任何文件。"
    }
    if ($u64.Count -gt 0) {
        $lines = New-Object System.Collections.ArrayList
        [void]$lines.Add('检测到 64 位 sai2.exe，但不在支持的版本范围内，没有改动任何文件：')
        foreach ($item in $u64) {
            [void]$lines.Add("  路径：$($item.Path)")
            [void]$lines.Add("  架构：$($item.Arch)")
            if ($item.ContainsKey('Size')) {
                [void]$lines.Add("  大小：$($item.Size) 字节")
            }
            $verText = if ($item.VersionString) { $item.VersionString } else { '未识别到版本文字' }
            [void]$lines.Add("  版本：$verText")
            if ($item.PackedHint) {
                [void]$lines.Add("  提示：$($item.PackedHint)")
            }
            [void]$lines.Add("  SHA-256 前 12 位：$($item.ShortHash)")
        }
        [void]$lines.Add("目前仅支持 64 位 PaintTool SAI Ver.2：$($script:SupportedSummary)（含官方原版及常见汉化/修改版）。")
        [void]$lines.Add('如确认属于上述日期的 64 位版，请将以上信息反馈给作者排查。')
        return ($lines -join "`r`n")
    }
    if ($u32.Count -gt 0) {
        $lines = New-Object System.Collections.ArrayList
        [void]$lines.Add('检测到的是 32 位版 SAI2，本插件仅支持 64 位版 SAI2（手动复制 userenv.dll 到 32 位目录也不会生效）：')
        foreach ($item in $u32) {
            $verPart = if ($item.VersionString) { "（$($item.VersionString)）" } else { '' }
            [void]$lines.Add("  $($item.Path)$verPart")
        }
        [void]$lines.Add("如果解压包内同时有 64bit 文件夹，请改选 64bit 文件夹；否则请改用 64 位版 SAI2（$($script:SupportedSummary)）。没有改动任何文件。")
        return ($lines -join "`r`n")
    }
    if ($inv.Count -gt 0) {
        return "找到的 sai2.exe 不是有效的 Windows 程序文件（可能已损坏或未完整解压）：$($inv[0].Path)。没有改动任何文件。"
    }
    return "在所选文件夹及往下 $($script:MaxSearchDepth) 层子文件夹里都没有找到 sai2.exe：$Root`r`n请先完整解压 SAI2，并选择装有 sai2.exe 的程序文件夹（不要选快捷方式或压缩包）。没有改动任何文件。"
}

function Find-InstallTarget([string]$Root, [int]$SearchDepth = $script:MaxSearchDepth) {
    if ([IO.File]::Exists($Root) -and ([IO.Path]::GetExtension($Root) -ieq '.exe')) {
        $info = Inspect-Exe $Root $true
        if ($info.Status -eq 'supported_exact' -or $info.Status -eq 'supported_structural' -or $info.Status -eq 'legacy') {
            return @{ Ok = $true; Info = $info }
        }
        $lb  = if ($info.Status -eq 'legacy_broken')     { @($info) } else { @() }
        $u64 = if ($info.Status -eq 'unsupported_64bit') { @($info) } else { @() }
        $u32 = if ($info.Status -eq 'unsupported_32bit') { @($info) } else { @() }
        $inv = if ($info.Status -eq 'invalid')           { @($info) } else { @() }
        return @{ Ok = $false; Message = (Format-Diagnostics (Split-Path $Root -Parent) $lb $u64 $u32 $inv) }
    }
    if (-not [IO.Directory]::Exists($Root)) {
        return @{ Ok = $false; Message = "找不到文件夹：$Root" }
    }

    $dirs = Get-WalkDirs $Root $SearchDepth
    $foundSupported = New-Object System.Collections.ArrayList
    $legacyBroken   = New-Object System.Collections.ArrayList
    $unsup64        = New-Object System.Collections.ArrayList
    $unsup32        = New-Object System.Collections.ArrayList
    $invalidSai     = New-Object System.Collections.ArrayList

    # Pass 1: sai2.exe (depth 0..3)
    foreach ($entry in $dirs) {
        $files = @()
        try {
            $files = @([IO.Directory]::GetFiles($entry.Path) | Sort-Object)
        } catch {
            $files = @()
        }
        foreach ($f in $files) {
            if ([IO.Path]::GetFileName($f) -ine 'sai2.exe') { continue }
            $info = Inspect-Exe $f $true
            if ($info.Status -eq 'supported_exact' -or $info.Status -eq 'supported_structural' -or $info.Status -eq 'legacy') {
                if ($entry.Depth -eq 0) {
                    return @{ Ok = $true; Info = $info }
                }
                [void]$foundSupported.Add($info)
            } elseif ($info.Status -eq 'legacy_broken') {
                [void]$legacyBroken.Add($info)
            } elseif ($info.Status -eq 'unsupported_64bit') {
                [void]$unsup64.Add($info)
            } elseif ($info.Status -eq 'unsupported_32bit') {
                [void]$unsup32.Add($info)
            } else {
                [void]$invalidSai.Add($info)
            }
        }
    }

    if ($foundSupported.Count -eq 1) { return @{ Ok = $true; Info = $foundSupported[0] } }
    if ($foundSupported.Count -gt 1) {
        $listed = ($foundSupported | ForEach-Object { "  $($_.Path)（$($_.Version)）" }) -join "`r`n"
        return @{ Ok = $false; Message = "在所选目录下找到多个支持的 64 位 SAI2，请改选你平时使用的那一个具体文件夹：`r`n$listed" }
    }
    if ($legacyBroken.Count -gt 0) {
        return @{ Ok = $false; Message = (Format-Diagnostics $Root $legacyBroken $unsup64 $unsup32 $invalidSai) }
    }

    # Pass 2: renamed 64-bit SAI2 .exe (only if Pass 1 found no supported/legacy sai2.exe)
    $renamedSupported = New-Object System.Collections.ArrayList
    $renamed32        = New-Object System.Collections.ArrayList
    foreach ($entry in $dirs) {
        $files = @()
        try {
            $files = @([IO.Directory]::GetFiles($entry.Path, '*.exe') | Sort-Object)
        } catch {
            $files = @()
        }
        foreach ($f in $files) {
            if ([IO.Path]::GetFileName($f) -ieq 'sai2.exe') { continue }
            $hint = Get-RenamedExePrefilter $f
            if ($hint -eq 'pe64_text') {
                $info = Inspect-Exe $f $false
                if ($info.Status -eq 'supported_exact' -or $info.Status -eq 'supported_structural') {
                    $info.Renamed = $true
                    $info.Depth = $entry.Depth
                    [void]$renamedSupported.Add($info)
                }
            } elseif ($hint -eq 'pe32') {
                $info = Inspect-Exe $f $false
                if ($info.Status -eq 'unsupported_32bit' -and $info.IsSai) {
                    [void]$renamed32.Add($info)
                }
            }
        }
    }

    $depth0Renamed = @($renamedSupported | Where-Object { $_.Depth -eq 0 })
    if ($depth0Renamed.Count -eq 1) { return @{ Ok = $true; Info = $depth0Renamed[0] } }
    if ($depth0Renamed.Count -gt 1) {
        $listed = ($depth0Renamed | ForEach-Object { "  $($_.Path)（$($_.Version)）" }) -join "`r`n"
        return @{ Ok = $false; Message = "在所选文件夹里找到多个改名后的 64 位 SAI2 主程序，请保留常用的那一个或分目录存放：`r`n$listed" }
    }
    if ($renamedSupported.Count -eq 1) { return @{ Ok = $true; Info = $renamedSupported[0] } }
    if ($renamedSupported.Count -gt 1) {
        $listed = ($renamedSupported | ForEach-Object { "  $($_.Path)（$($_.Version)）" }) -join "`r`n"
        return @{ Ok = $false; Message = "找到多个改名后的 64 位 SAI2 主程序，请改选你平时使用的那一个具体文件夹：`r`n$listed" }
    }

    $u32Final = if ($unsup32.Count -gt 0) { $unsup32 } else { $renamed32 }
    return @{ Ok = $false; Message = (Format-Diagnostics $Root $legacyBroken $unsup64 $u32Final $invalidSai) }
}

function Find-UninstallTarget([string]$Root, [int]$SearchDepth = $script:MaxSearchDepth) {
    if ([IO.File]::Exists($Root)) { $Root = Split-Path $Root -Parent }
    if (-not [IO.Directory]::Exists($Root)) {
        return @{ Ok = $false; HasInstalled = $false; Message = "找不到文件夹：$Root" }
    }
    $dirs = Get-WalkDirs $Root $SearchDepth
    $installedDirs = New-Object System.Collections.ArrayList
    $saiDirs       = New-Object System.Collections.ArrayList

    foreach ($entry in $dirs) {
        $d = $entry.Path
        $dll = Join-Path $d $script:PluginName
        $hasOurs = Is-Ours $dll
        $hasLegacy = ([IO.File]::Exists((Join-Path $d $script:LegacyName))) -or ([IO.File]::Exists((Join-Path $d $script:BackupName))) -or ([IO.File]::Exists((Join-Path $d 'refboard-install.json')))
        $exe = $null
        try {
            $files = @([IO.Directory]::GetFiles($d) | Sort-Object)
            foreach ($f in $files) {
                if ([IO.Path]::GetFileName($f) -ieq 'sai2.exe') { $exe = $f; break }
            }
        } catch {}
        if ($hasOurs -or $hasLegacy) {
            if ($entry.Depth -eq 0) {
                return @{ Ok = $true; HasInstalled = $true; Dir = $d; Exe = $exe }
            }
            [void]$installedDirs.Add(@{ Dir = $d; Exe = $exe })
        } elseif ($exe) {
            [void]$saiDirs.Add(@{ Dir = $d; Exe = $exe; Depth = $entry.Depth })
        }
    }

    if ($installedDirs.Count -eq 1) {
        return @{ Ok = $true; HasInstalled = $true; Dir = $installedDirs[0].Dir; Exe = $installedDirs[0].Exe }
    }
    if ($installedDirs.Count -gt 1) {
        $listed = ($installedDirs | ForEach-Object { "  $($_.Dir)" }) -join "`r`n"
        return @{ Ok = $false; HasInstalled = $false; Message = "在所选目录下找到多个已安装参考图板的文件夹，请改选要卸载的那一个：`r`n$listed" }
    }
    if ($saiDirs.Count -gt 0) {
        $d0 = @($saiDirs | Where-Object { $_.Depth -eq 0 })
        if ($d0.Count -ge 1) {
            return @{ Ok = $true; HasInstalled = $false; Dir = $d0[0].Dir; Exe = $d0[0].Exe }
        }
        $sup = New-Object System.Collections.ArrayList
        foreach ($item in $saiDirs) {
            $info = Inspect-Exe $item.Exe $true
            if ($info.Status -eq 'supported_exact' -or $info.Status -eq 'supported_structural' -or $info.Status -eq 'legacy') {
                [void]$sup.Add($item)
            }
        }
        if ($sup.Count -eq 1) {
            return @{ Ok = $true; HasInstalled = $false; Dir = $sup[0].Dir; Exe = $sup[0].Exe }
        }
        if ($saiDirs.Count -eq 1) {
            return @{ Ok = $true; HasInstalled = $false; Dir = $saiDirs[0].Dir; Exe = $saiDirs[0].Exe }
        }
        $listed = ($saiDirs | ForEach-Object { "  $($_.Dir)" }) -join "`r`n"
        return @{ Ok = $false; HasInstalled = $false; Message = "找到多个 SAI2 目录且均未检测到参考图板插件：`r`n$listed" }
    }
    return @{ Ok = $false; HasInstalled = $false; Message = "在所选文件夹及往下 $($script:MaxSearchDepth) 层子文件夹里都没有找到 sai2.exe 或已安装的 $($script:PluginName)：$Root" }
}

function Test-FileLocked([string]$Path) {
    if (-not $Path -or -not [IO.File]::Exists($Path)) { return $false }
    try {
        $fs = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
        $fs.Dispose()
        return $false
    } catch [IO.IOException] {
        return $true
    } catch {
        return $false
    }
}

function Test-ExeRunning([string]$ExePath, [string]$PluginPath = '') {
    if (-not $ExePath) { return $false }
    $targetFull = $ExePath
    try { $targetFull = [IO.Path]::GetFullPath($ExePath) } catch {}
    $procName = [IO.Path]::GetFileNameWithoutExtension($ExePath)
    $procs = @()
    try { $procs = @(Get-Process -Name $procName -ErrorAction SilentlyContinue) } catch { $procs = @() }
    $accessDenied = $false
    foreach ($p in $procs) {
        $pPath = $null
        try {
            $pPath = $p.Path
        } catch {
            $pPath = $null
            $accessDenied = $true
        }
        if ($pPath) {
            $curFull = $pPath
            try { $curFull = [IO.Path]::GetFullPath($pPath) } catch {}
            if ($curFull -ieq $targetFull) { return $true }
        }
    }
    if ($accessDenied -and $PluginPath -and (Test-FileLocked $PluginPath)) {
        return $true
    }
    return $false
}

function Get-AutoCandidates {
    $list = New-Object System.Collections.ArrayList
    $seen = @{}
    function Add-Candidate([string]$Path) {
        if (-not $Path) { return }
        if (-not [IO.Directory]::Exists($Path)) { return }
        $full = $Path
        try { $full = [IO.Path]::GetFullPath($Path) } catch {}
        if (-not $seen.ContainsKey($full)) {
            $seen[$full] = $true
            [void]$list.Add($full)
        }
    }
    Add-Candidate $PSScriptRoot
    $running = @()
    try { $running = @(Get-Process -Name 'sai2' -ErrorAction SilentlyContinue) } catch { $running = @() }
    foreach ($r in $running) {
        $rPath = $null
        try { $rPath = $r.Path } catch { $rPath = $null }
        if ($rPath) { Add-Candidate (Split-Path $rPath -Parent) }
    }
    foreach ($c in @("$env:ProgramFiles\PaintTool SAI Ver2", "${env:ProgramFiles(x86)}\PaintTool SAI Ver2", 'C:\PaintTool SAI Ver2', 'D:\PaintTool SAI Ver2')) {
        Add-Candidate $c
    }
    return ,$list
}

function Find-Sai {
    if ($SaiDir) { return $SaiDir }
    $scriptDirFull = $PSScriptRoot
    try { $scriptDirFull = [IO.Path]::GetFullPath($PSScriptRoot) } catch {}
    $candidates = Get-AutoCandidates
    foreach ($c in $candidates) {
        $depth = if ($c -ieq $scriptDirFull) { 0 } else { $MaxSearchDepth }
        if ($Action -eq 'install') {
            $res = Find-InstallTarget $c $depth
            if ($res.Ok) { return $c }
        } else {
            $res = Find-UninstallTarget $c $depth
            if ($res.Ok -and $res.HasInstalled) { return $c }
        }
    }
    Say '未在常见位置自动找到 SAI2，请在弹出的窗口中选择 SAI2 文件夹…'
    Add-Type -AssemblyName System.Windows.Forms
    $owner = New-Object System.Windows.Forms.Form
    $owner.TopMost = $true
    $owner.ShowInTaskbar = $false
    $dialog = New-Object System.Windows.Forms.FolderBrowserDialog
    $dialog.Description = '请选择 SAI2 所在的文件夹（含 sai2.exe 的文件夹或其外层解压目录均可）'
    try {
        $dr = $dialog.ShowDialog($owner)
        if ($dr -ne 'OK') { Stop-With '没有选择文件夹。' }
        return $dialog.SelectedPath
    } finally {
        $dialog.Dispose()
        $owner.Dispose()
    }
}

function Restore-Program([string]$ExePath, [string]$BackupPath, [string]$ExpectedHash, [string]$LegacyPath) {
    try {
        [IO.File]::Copy($BackupPath, $ExePath, $true)
    } catch [IO.IOException] {
        Stop-With "无法还原 $ExePath：文件正在被占用（很可能有以管理员身份运行的 SAI2 还没关闭）。请先保存画稿、彻底关闭所有 SAI2 窗口（必要时在任务管理器结束 sai2.exe）后再试。"
    } catch [UnauthorizedAccessException] {
        Stop-With "没有写入权限：$ExePath。请确认 SAI2 已关闭，右键脚本选择「以管理员身份运行」再试。"
    }
    if ((Hash $ExePath) -ne $ExpectedHash) {
        Stop-With "还原后的 sai2.exe 校验不对。请手动用 $BackupName 替换 sai2.exe。"
    }
    if ([IO.File]::Exists($BackupPath)) { [IO.File]::Delete($BackupPath) }
    if ([IO.File]::Exists($LegacyPath)) { [IO.File]::Delete($LegacyPath) }
    Say '旧版参考图板改过的 sai2.exe 已还原成原版。'
}

$picked = Find-Sai

if ($Action -eq 'install') {
    $res = Find-InstallTarget $picked
    if (-not $res.Ok) { Stop-With $res.Message }
    $info = $res.Info
    $dir = $info.Dir
    $exe = $info.Path
    $pickedFull = $picked
    try { $pickedFull = [IO.Path]::GetFullPath($picked) } catch {}
    $dirNorm = $dir.TrimEnd('\', '/')
    $pickedNorm = $pickedFull.TrimEnd('\', '/')
    if (-not ($dirNorm -ieq $pickedNorm)) {
        Say "自动定位到 64 位 SAI2 目录：$dir"
    } else {
        Say "SAI2 文件夹：$dir"
    }
    if ($info.Renamed) {
        Say "检测到改名后的 64 位 SAI2 主程序：$exe"
    }
    $plugin = Join-Path $dir $PluginName
    $legacy = Join-Path $dir $LegacyName
    if (Test-ExeRunning $exe $plugin) {
        Stop-With 'SAI2 正在运行。请先保存作品并彻底关闭所有 SAI2 窗口（必要时在任务管理器结束 sai2.exe），再运行一次。'
    }

    $src = Join-Path $PSScriptRoot $PluginName
    if (-not [IO.File]::Exists($src)) {
        Stop-With "安装包里缺少 $PluginName，请重新解压完整的压缩包。"
    }
    if ([IO.File]::Exists($plugin) -and -not (Is-Ours $plugin)) {
        Stop-With "SAI2 文件夹里已经有一个不属于参考图板的 $PluginName（可能是别的插件）。为免冲突没有安装，没有改动任何文件。"
    }
    $update = [IO.File]::Exists($plugin)
    if ($info.Kind -eq 'legacy') {
        Restore-Program $exe $info.BackupPath $info.Sha256 $legacy
    }
    try {
        [IO.File]::Copy($src, $plugin, $true)
    } catch [IO.IOException] {
        Stop-With "无法覆盖 $plugin：文件正在被占用（很可能有以管理员身份运行的 SAI2 还没关闭）。请先保存画稿、彻底关闭所有 SAI2 窗口（必要时在任务管理器结束 sai2.exe）后再试。"
    } catch [UnauthorizedAccessException] {
        Stop-With "没有写入权限：$plugin。请确认 SAI2 已关闭，右键「安装.cmd」选择「以管理员身份运行」再试。"
    }
    if ((Hash $plugin) -ne (Hash $src)) {
        Stop-With '插件文件复制后校验不对，请再运行一次。'
    }
    Say ''
    if ($update) { Say "参考图板已更新到 $Version。" } else { Say "参考图板 $Version 安装完成。" }
    Say "SAI2 版本：$($info.Version)。sai2.exe 没有被修改。"
    Say '现在可以打开 SAI2 了。'
} else {
    $res = Find-UninstallTarget $picked
    if (-not $res.Ok) { Stop-With $res.Message }
    $dir = $res.Dir
    $exe = $res.Exe
    $plugin = Join-Path $dir $PluginName
    $legacy = Join-Path $dir $LegacyName
    $record = Join-Path $dir 'refboard-install.json'
    Say "SAI2 文件夹：$dir"
    if ($exe) {
        if (Test-ExeRunning $exe $plugin) {
            Stop-With 'SAI2 正在运行。请先保存作品并彻底关闭所有 SAI2 窗口（必要时在任务管理器结束 sai2.exe），再运行一次。'
        }
    } else {
        $exeFiles = @()
        try { $exeFiles = @([IO.Directory]::GetFiles($dir, '*.exe')) } catch { $exeFiles = @() }
        foreach ($f in $exeFiles) {
            if (Test-ExeRunning $f $plugin) {
                Stop-With 'SAI2 正在运行。请先保存作品并彻底关闭所有 SAI2 窗口（必要时在任务管理器结束 sai2.exe），再运行一次。'
            }
        }
    }

    if ($exe) {
        $exeInfo = Inspect-Exe $exe $true
        if ($exeInfo.Status -eq 'legacy') {
            Restore-Program $exe $exeInfo.BackupPath $exeInfo.Sha256 $legacy
        }
    }
    if ([IO.File]::Exists($plugin)) {
        if (Is-Ours $plugin) {
            try {
                [IO.File]::Delete($plugin)
            } catch [IO.IOException] {
                Stop-With "无法删除 $plugin：文件正在被占用（很可能有以管理员身份运行的 SAI2 还没关闭）。请先保存画稿、彻底关闭所有 SAI2 窗口（必要时在任务管理器结束 sai2.exe）后再试。"
            } catch [UnauthorizedAccessException] {
                Stop-With "没有删除权限：$plugin。请确认 SAI2 已关闭，右键「卸载.cmd」选择「以管理员身份运行」再试。"
            }
            Say '参考图板已卸载。'
        } else {
            Say "注意：$PluginName 不属于参考图板，没有删除。"
        }
    } else {
        Say '这个 SAI2 文件夹里没有装参考图板。'
    }
    if ([IO.File]::Exists($legacy)) { try { [IO.File]::Delete($legacy) } catch {} }
    if ([IO.File]::Exists($record)) { try { [IO.File]::Delete($record) } catch {} }
    Say '已保存的参考图资料库（及旧版 .refs 文件）保留不动，重新安装后还能用。'
}
