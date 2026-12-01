Add-Type @"
using System;
using System.Text;
using System.Runtime.InteropServices;
public class Win {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr l);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern bool IsIconic(IntPtr h);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetClassNameW(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [StructLayout(LayoutKind.Sequential)] public struct RECT { public int L, T, R, B; }
}
"@
$out = New-Object System.Collections.ArrayList
$cb = {
  param($h, $l)
  if ([Win]::IsWindowVisible($h)) {
    $t = New-Object System.Text.StringBuilder 512
    [void][Win]::GetWindowTextW($h, $t, 512)
    $c = New-Object System.Text.StringBuilder 256
    [void][Win]::GetClassNameW($h, $c, 256)
    $r = New-Object Win+RECT
    [void][Win]::GetWindowRect($h, [ref]$r)
    $pid2 = 0
    [void][Win]::GetWindowThreadProcessId($h, [ref]$pid2)
    $pname = ""
    try { $pname = (Get-Process -Id $pid2 -ErrorAction Stop).ProcessName } catch {}
    if ($t.Length -gt 0) {
      [void]$out.Add(("{0,-22} {1,-26} {2,5},{3,5} {4,4}x{5,-4} hwnd={6} {7}" -f $pname, $c.ToString(), $r.L, $r.T, ($r.R-$r.L), ($r.B-$r.T), $h, $t.ToString()))
    }
  }
  return $true
}
[void][Win]::EnumWindows($cb, [IntPtr]::Zero)
$out | Sort-Object
