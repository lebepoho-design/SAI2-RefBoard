# Test material for the performance harness: perf_<kind>_<n>.jpg (S 1280x960, HD 1920x1080,
# 4K 3840x2160, 8K 7680x4320; four of each) and a 4000x3000 test canvas. Shapes plus per-pixel
# noise and JPEG quality 92, so files are about as large as camera photos (4K ~ 4-6 MB) and
# decoding / saving cost what real references cost. Re-running keeps existing files.
param([string]$Dir = (Join-Path (Split-Path (Split-Path $PSScriptRoot)) 'reports\perf\images'))
Add-Type -AssemblyName System.Drawing
Add-Type -ReferencedAssemblies System.Drawing -TypeDefinition @'
using System; using System.Drawing; using System.Drawing.Imaging; using System.Runtime.InteropServices;
public static class Noise {
    public static void Add(Bitmap b, int seed, int amount) {
        var d = b.LockBits(new Rectangle(0, 0, b.Width, b.Height), ImageLockMode.ReadWrite, PixelFormat.Format32bppArgb);
        var px = new byte[d.Stride * b.Height];
        Marshal.Copy(d.Scan0, px, 0, px.Length);
        var r = new Random(seed);
        for (int i = 0; i < px.Length; i += 4)
            for (int c = 0; c < 3; c++) px[i + c] = (byte)Math.Max(0, Math.Min(255, px[i + c] + r.Next(-amount, amount + 1)));
        Marshal.Copy(px, 0, d.Scan0, px.Length);
        b.UnlockBits(d);
    }
    public static void SaveJpeg(Bitmap b, string path, long quality) {
        ImageCodecInfo jpg = null;
        foreach (var c in ImageCodecInfo.GetImageEncoders()) if (c.MimeType == "image/jpeg") jpg = c;
        var p = new EncoderParameters(1);
        p.Param[0] = new EncoderParameter(System.Drawing.Imaging.Encoder.Quality, quality);
        b.Save(path, jpg, p);
    }
}
'@
New-Item -ItemType Directory -Force $Dir | Out-Null
$sizes = @{ S = @(1280, 960); HD = @(1920, 1080); '4K' = @(3840, 2160); '8K' = @(7680, 4320) }
foreach ($k in $sizes.Keys) {
    for ($n = 0; $n -lt 4; $n++) {
        $path = Join-Path $Dir "perf_${k}_$n.jpg"
        if (Test-Path $path) { continue }
        $w, $h = $sizes[$k]
        $r = New-Object Random ($n * 31 + $w)
        $b = New-Object Drawing.Bitmap $w, $h
        $g = [Drawing.Graphics]::FromImage($b)
        $g.Clear([Drawing.Color]::FromArgb($r.Next(256), $r.Next(256), $r.Next(256)))
        for ($i = 0; $i -lt 600; $i++) {
            $c = [Drawing.Color]::FromArgb(160, $r.Next(256), $r.Next(256), $r.Next(256))
            $s = $r.Next([int]($w / 40), [int]($w / 6))
            $g.FillEllipse((New-Object Drawing.SolidBrush $c), $r.Next($w) - $s / 2, $r.Next($h) - $s / 2, $s, $s)
        }
        $g.DrawString("$k #$n", (New-Object Drawing.Font 'Arial', ([int]($h / 8))), [Drawing.Brushes]::White, 20, 20)
        $g.Dispose()
        [Noise]::Add($b, $n * 7 + $w, 18)
        [Noise]::SaveJpeg($b, $path, 92); $b.Dispose()
    }
}
$canvas = Join-Path (Split-Path $Dir) 'perf_canvas.png'
if (-not (Test-Path $canvas)) {
    $b = New-Object Drawing.Bitmap 4000, 3000
    $g = [Drawing.Graphics]::FromImage($b)
    $g.Clear([Drawing.Color]::White)
    for ($i = 0; $i -lt 20; $i++) { $g.DrawLine((New-Object Drawing.Pen ([Drawing.Color]::LightGray), 3), $i * 200, 0, $i * 200, 3000) }
    $g.DrawString('PERF CANVAS 4000x3000', (New-Object Drawing.Font 'Arial', 120), [Drawing.Brushes]::Black, 100, 100)
    $g.Dispose(); $b.Save($canvas, [Drawing.Imaging.ImageFormat]::Png); $b.Dispose()
}
Get-ChildItem $Dir | Measure-Object Length -Sum | ForEach-Object { "images=$($_.Count) MB=$([int]($_.Sum / 1MB))" }
