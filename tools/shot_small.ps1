param([string]$Out="shot_small.png",[int]$MaxW=1100)
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
$r=[System.Windows.Forms.SystemInformation]::VirtualScreen
$bmp=New-Object System.Drawing.Bitmap $r.Width,$r.Height
$g=[System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($r.Location,[System.Drawing.Point]::Empty,$r.Size)
$h=[int]($r.Height*$MaxW/$r.Width)
$small=New-Object System.Drawing.Bitmap $MaxW,$h
$g2=[System.Drawing.Graphics]::FromImage($small)
$g2.InterpolationMode=[System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
$g2.DrawImage($bmp,0,0,$MaxW,$h)
$small.Save($Out,[System.Drawing.Imaging.ImageFormat]::Png)
Write-Output "$Out ${MaxW}x$h"
