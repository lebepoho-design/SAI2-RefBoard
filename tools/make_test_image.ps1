# Test canvas: 1600x1000 with labelled color patches, so offsets/orientation are visible in screenshots.
param([string]$Path = (Join-Path (Split-Path $PSScriptRoot) 'reports\canvas.png'))
Add-Type -AssemblyName System.Drawing
$b = New-Object Drawing.Bitmap 1600, 1000
$g = [Drawing.Graphics]::FromImage($b)
$g.Clear([Drawing.Color]::White)
$colors = 'Red','Lime','Blue','Yellow','Magenta','Cyan','Orange','Purple'
for ($i = 0; $i -lt 8; $i++) { $g.FillRectangle((New-Object Drawing.SolidBrush ([Drawing.Color]::FromName($colors[$i]))), 100 + $i * 175, 100, 150, 150) }
$g.FillRectangle([Drawing.Brushes]::Black, 0, 0, 200, 40)
$g.DrawString('TOP-LEFT', (New-Object Drawing.Font 'Arial', 20), [Drawing.Brushes]::White, 5, 5)
$g.DrawRectangle((New-Object Drawing.Pen ([Drawing.Color]::Black), 6), 3, 3, 1594, 994)
$g.Dispose(); $b.Save($Path, [Drawing.Imaging.ImageFormat]::Png); $b.Dispose()
$Path
