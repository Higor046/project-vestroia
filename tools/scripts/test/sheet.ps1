# Builds a contact sheet (grid of thumbnails labelled dir/name) from the shots of one or more runs.
param([Parameter(Mandatory)][string[]]$Dirs, [Parameter(Mandatory)][string]$Out, [int]$Cols = 6, [int]$W = 300, [int]$H = 175, [string]$Filter = "s*.png")
Add-Type -AssemblyName System.Drawing
$files = @()
foreach ($d in $Dirs) { $files += Get-ChildItem (Join-Path $d $Filter) | Sort-Object Name }
if (-not $files.Count) { "no shots"; return }
$rows = [math]::Ceiling($files.Count / $Cols)
$sheet = New-Object System.Drawing.Bitmap ($W * $Cols), ($H * $rows)
$g = [System.Drawing.Graphics]::FromImage($sheet)
$font = New-Object System.Drawing.Font "Arial", 9
$i = 0
foreach ($f in $files) {
    $img = [System.Drawing.Image]::FromFile($f.FullName)
    $x = ($i % $Cols) * $W; $y = [math]::Floor($i / $Cols) * $H
    $g.DrawImage($img, $x, $y, $W, $H - 14)
    $g.DrawString("$(Split-Path $f.DirectoryName -Leaf)/$($f.BaseName)", $font, [System.Drawing.Brushes]::Yellow, $x + 2, $y + $H - 14)
    $img.Dispose(); $i++
}
$sheet.Save($Out)
"$($files.Count) images -> $Out"
