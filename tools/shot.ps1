param(
  [string]$Out = "shot.png",
  [int]$X = -1, [int]$Y = -1
)
Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing
if ($X -lt 0) { $r = [System.Windows.Forms.SystemInformation]::VirtualScreen }
else {
  $r = New-Object System.Drawing.Rectangle
  $r.X = $X; $r.Y = $Y
  $r.Width  = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds.Width
  $r.Height = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds.Height
}
$bmp = New-Object System.Drawing.Bitmap $r.Width, $r.Height
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($r.Location, [System.Drawing.Point]::Empty, $r.Size)
$bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
$g.Dispose(); $bmp.Dispose()
Write-Output "$Out $($r.Width)x$($r.Height)"
