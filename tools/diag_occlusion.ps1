param([int]$SampleSec = 8, [string]$LogPath = 'C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace\build\Release\paperspace.log')

$code = @'
using System;
using System.Text;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public class WinDiag2 {
  [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc lpEnumFunc, IntPtr lParam);
  delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);
  [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] static extern int GetWindowTextLength(IntPtr h);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] static extern int GetWindowLong(IntPtr h, int idx);
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  public struct RECT { public int L,T,R,B; }
  public static List<string> List() {
    var outp = new List<string>();
    int idx = 0;
    EnumWindows((h, l) => {
      if (!IsWindowVisible(h)) return true;
      int len = GetWindowTextLength(h);
      if (len == 0) return true;
      var sb = new StringBuilder(len + 2);
      GetWindowText(h, sb, sb.Capacity);
      RECT r; GetWindowRect(h, out r);
      int ex = GetWindowLong(h, -20);
      uint pid; GetWindowThreadProcessId(h, out pid);
      outp.Add(string.Format("{0}|{1}|{2}|{3}|{4}|{5}|{6}|{7}|{8}", idx, h.ToInt64(), r.L, r.T, r.R, r.B, ((ex & 0x80) != 0) ? 1 : 0, pid, sb.ToString()));
      idx++;
      return true;
    }, IntPtr.Zero);
    return outp;
  }
}
'@
Add-Type -TypeDefinition $code

$wins = New-Object System.Collections.ArrayList
foreach ($row in [WinDiag2]::List()) {
  $p = $row -split '\|', 9
  $null = $wins.Add([pscustomobject]@{
    Z = [int]$p[0]; LW = [int64]$p[1]; L = [int]$p[2]; T = [int]$p[3]; R = [int]$p[4]; B = [int]$p[5]
    Tool = [int]$p[6]; Pid = [int]$p[7]; Title = $p[8]
  })
}

function Get-Frames {
  $h = @{}
  foreach ($l in (Get-Content -LiteralPath $LogPath -Tail 200 | Select-String -Pattern '\[stats\]   hwnd')) {
    if ($l.Line -match 'hwnd=(\w{16})\s+\d+x\d+\s+frames=(\d+)') {
      $h[[Convert]::ToInt64($matches[1], 16)] = [int]$matches[2]
    }
  }
  $h
}

$f1 = Get-Frames
Start-Sleep -Seconds $SampleSec
$f2 = Get-Frames

$targets = @()
foreach ($w in $wins) {
  if ($w.Tool -eq 1) { continue }
  $aw = $w.R - $w.L
  $ah = $w.B - $w.T
  if ($aw -le 300 -or $ah -le 200) { continue }
  if ($w.Title -notmatch 'Edge|夸克|豆包|Chrome|Firefox') { continue }
  $targets += $w
}

Write-Output ("{0,-50} {1,3} {2,8} {3,7} {4,10}" -f 'title', 'z', 'covered%', 'fps', 'hwnd')
foreach ($t in $targets) {
  $area = [double](($t.R - $t.L) * ($t.B - $t.T))
  $bestPx = 0.0; $bestWin = ''
  foreach ($o in $wins) {
    if ($o.Tool -eq 1) { continue }
    if ($o.Z -ge $t.Z) { continue }
    $ow = $o.R - $o.L; $oh = $o.B - $o.T
    if ($ow -lt 200 -or $oh -lt 150) { continue }
    $ix = [Math]::Min($t.R, $o.R) - [Math]::Max($t.L, $o.L)
    $iy = [Math]::Min($t.B, $o.B) - [Math]::Max($t.T, $o.T)
    if ($ix -gt 0 -and $iy -gt 0) {
      $px = [double]($ix * $iy)
      if ($px -gt $bestPx) { $bestPx = $px; $bestWin = $o.Title }
    }
  }
  $cov = if ($area -gt 0) { $bestPx / $area } else { 0 }
  $d = if ($f1.ContainsKey($t.LW) -and $f2.ContainsKey($t.LW)) { $f2[$t.LW] - $f1[$t.LW] } else { $null }
  $fps = if ($null -eq $d) { 'n/a' } else { [string]([int]($d / $SampleSec)) }
  Write-Output ("{0,-50} {1,3} {2,8:P0} {3,7} {4,10}" -f $t.Title.Substring(0, [Math]::Min(48, $t.Title.Length)), $t.Z, $cov, $fps, ('0x' + $t.LW.ToString('X16')).Substring(0,10))
  if ($bestWin -ne '') { Write-Output ("      <- covered by: " + $bestWin.Substring(0, [Math]::Min(48, $bestWin.Length))) }
}
