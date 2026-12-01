param([string]$Out="region.png",[int]$X=0,[int]$Y=0,[int]$W=800,[int]$H=600,[int]$MaxW=1000)
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
$bmp=New-Object System.Drawing.Bitmap $W,$H
$g=[System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen((New-Object System.Drawing.Point $X,$Y),(New-Object System.Drawing.Point 0,0),(New-Object System.Drawing.Size $W,$H))
$sw=$W; if($W -gt $MaxW){ $sw=$MaxW }
$sh=[int]($H*$sw/$W)
$small=New-Object System.Drawing.Bitmap $sw,$sh
$g2=[System.Drawing.Graphics]::FromImage($small)
$g2.InterpolationMode=[System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
$g2.DrawImage($bmp,0,0,$sw,$sh)
$small.Save($Out,[System.Drawing.Imaging.ImageFormat]::Png)
Write-Output "$Out ${sw}x$sh from $X,$Y ${W}x$H"
