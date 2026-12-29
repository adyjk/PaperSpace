param(
  [string]$TitleContains = '焰色反应是物理变化吗',
  [string]$RestoreTitleContains = '从摩尔斯电码到哈夫曼编码',
  [int]$SampleSec = 8,
  [string]$LogPath = 'C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace\build\Release\paperspace.log'
)

$code = @'
using System;
using System.Text;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public class WinOp {
  [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc lpEnumFunc, IntPtr lParam);
  delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);
  [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] static extern int GetWindowTextLength(IntPtr h);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int cx, int cy, uint flags);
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
  public static bool ToTop(long h) {
    return SetWindowPos(new IntPtr(h), IntPtr.Zero, 0, 0, 0, 0, 0x0002 | 0x0001 | 0x0010);
  }
}
'@
Add-Type -TypeDefinition $code

function Get-FrameOf([string]$sub) {
  foreach ($l in (Get-Content -LiteralPath $LogPath -Tail 200 | Select-String -Pattern '\[stats\]   hwnd')) {
    if ($l.Line -match 'hwnd=(\w{16})\s+\d+x\d+\s+frames=(\d+).*?"(.+)"') {
      if ($matches[3].Contains($sub)) { return @{ Hwnd = [Convert]::ToInt64($matches[1], 16); Frames = [int]$matches[2] } }
    }
  }
  return $null
}

$t = Get-FrameOf $TitleContains
if (-not $t) { Write-Output "未在日志中找到窗口: $TitleContains"; exit 1 }
$before = $t.Frames
Write-Output ("目标 hwnd 0x{0:X}  当前 frames={1}" -f $t.Hwnd, $before)

$ok = [WinOp]::ToTop($t.Hwnd)
Write-Output ("置顶结果: {0}（SWP_NOACTIVATE，不动位置/大小/焦点）" -f $ok)
Start-Sleep -Seconds 3
$s1 = (Get-FrameOf $TitleContains).Frames
Start-Sleep -Seconds $SampleSec
$s2 = (Get-FrameOf $TitleContains).Frames
Write-Output ("置顶后 {0}s 内新增帧: {1}  (≈{2} fps)" -f $SampleSec, ($s2 - $s1), [int](($s2 - $s1) / $SampleSec))

$r = [WinOp]::Find($RestoreTitleContains)
if ($r) { $null = [WinOp]::ToTop($r); Write-Output ("已把原最上层窗口置回: $RestoreTitleContains") }
Start-Sleep -Seconds 3
$s3 = (Get-FrameOf $TitleContains).Frames
Start-Sleep -Seconds $SampleSec
$s4 = (Get-FrameOf $TitleContains).Frames
Write-Output ("还原后 {0}s 内新增帧: {1}  (≈{2} fps)" -f $SampleSec, ($s4 - $s3), [int](($s4 - $s3) / $SampleSec))
