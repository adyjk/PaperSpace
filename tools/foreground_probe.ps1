param(
  [string]$TargetSub = '焰色反应是物理变化吗',
  [int]$SampleSec = 8,
  [string]$LogPath = 'C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace\build\Release\paperspace.log'
)

$code = @'
using System;
using System.Text;
using System.Runtime.InteropServices;
public class WinFo {
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc lpEnumFunc, IntPtr lParam);
  delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);
  [DllImport("user32.dll")] static extern int GetWindowTextLength(IntPtr h);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern IntPtr GetWindowThreadProcessId(IntPtr h, IntPtr pid);
  [DllImport("user32.dll")] public static extern bool AttachThreadInput(uint a, uint b, bool attach);
  [DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();
  public static long Find(string sub) {
    long found = 0;
    EnumWindows((h, l) => {
      int len = GetWindowTextLength(h);
      if (len == 0) return true;
      var sb = new StringBuilder(len + 2);
      GetWindowText(h, sb, sb.Capacity);
      if (sb.ToString().Contains(sub)) { found = h.ToInt64(); return false; }
      return true;
    }, IntPtr.Zero);
    return found;
  }
  public static bool ForceForeground(long h) {
    IntPtr hp = new IntPtr(h);
    uint fgThread = (uint)GetWindowThreadProcessId(GetForegroundWindow(), IntPtr.Zero);
    uint cur = (uint)GetCurrentThreadId();
    AttachThreadInput(cur, fgThread, true);
    bool ok = SetForegroundWindow(hp);
    AttachThreadInput(cur, fgThread, false);
    return ok;
  }
}
'@
Add-Type -TypeDefinition $code

function Get-FrameOf([string]$sub) {
  foreach ($l in (Get-Content -LiteralPath $LogPath -Tail 200 | Select-String -Pattern '\[stats\]   hwnd')) {
    if ($l.Line -match 'hwnd=(\w{16})\s+\d+x\d+\s+frames=(\d+).*?"(.+)"') {
      if ($matches[3].Contains($sub)) { return [int]$matches[2] }
    }
  }
  return $null
}

$fgBefore = [WinFo]::GetForegroundWindow().ToInt64()
$t = [WinFo]::Find($TargetSub)
if (-not $t) { Write-Output "找不到窗口: $TargetSub"; exit 1 }
$f0 = Get-FrameOf $TargetSub
Write-Output ("前置窗口 hwnd=0x{0:X}，目标 hwnd=0x{1:X}，目标当前 frames={2}" -f $fgBefore, $t, $f0)

$ok = [WinFo]::ForceForeground($t)
Write-Output ("切到前台: {0}" -f $ok)
Start-Sleep -Seconds 3
$f1 = Get-FrameOf $TargetSub
Start-Sleep -Seconds $SampleSec
$f2 = Get-FrameOf $TargetSub
Write-Output ("前台状态下 {0}s 新增帧: {1} (≈{2} fps)" -f $SampleSec, ($f2 - $f1), [int](($f2 - $f1) / $SampleSec))

if ($fgBefore -ne 0) { $null = [WinFo]::ForceForeground($fgBefore); Write-Output "已把前台还给原窗口" }
