# Test reference: 600x400, four quadrants with known colors for pick tests.
param([string]$Path = (Join-Path (Split-Path $PSScriptRoot) 'reports\ref.png'))
Add-Type -AssemblyName System.Drawing
$b = New-Object Drawing.Bitmap 600, 400
$g = [Drawing.Graphics]::FromImage($b)
$q = @(@(0, 0, 200, 30, 30), @(300, 0, 30, 160, 60), @(0, 200, 40, 60, 200), @(300, 200, 230, 200, 40))
foreach ($c in $q) { $g.FillRectangle((New-Object Drawing.SolidBrush ([Drawing.Color]::FromArgb($c[2], $c[3], $c[4]))), $c[0], $c[1], 300, 200) }
$g.DrawString('REF', (New-Object Drawing.Font 'Arial', 40), [Drawing.Brushes]::White, 10, 10)
$g.Dispose(); $b.Save($Path, [Drawing.Imaging.ImageFormat]::Png); $b.Dispose()
$Path
