param([long]$Hwnd=0,[int]$X=0,[int]$Y=0,[string]$Text="",[switch]$Enter)
Add-Type -AssemblyName System.Windows.Forms
Add-Type @"
using System; using System.Runtime.InteropServices;
public class IN {
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern void mouse_event(uint f, uint dx, uint dy, uint d, IntPtr e);
  [DllImport("user32.dll")] public static extern bool GetCursorPos(out POINT p);
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
}
"@
$h=[IntPtr]$Hwnd
[void][IN]::ShowWindow($h, 9)
[void][IN]::SetForegroundWindow($h)
Start-Sleep -Milliseconds 500
[void][IN]::SetCursorPos($X,$Y)
Start-Sleep -Milliseconds 200
[IN]::mouse_event(0x0002,0,0,0,[IntPtr]::Zero)
Start-Sleep -Milliseconds 80
[IN]::mouse_event(0x0004,0,0,0,[IntPtr]::Zero)
Start-Sleep -Milliseconds 300
Set-Clipboard -Value $Text
Start-Sleep -Milliseconds 200
$ws = New-Object -ComObject WScript.Shell
$ws.SendKeys("^v")
Start-Sleep -Milliseconds 600
if ($Enter) { $ws.SendKeys("{ENTER}") ; Start-Sleep -Milliseconds 400 }
Write-Output "clicked $X,$Y typed $($Text.Length) chars enter=$Enter"
