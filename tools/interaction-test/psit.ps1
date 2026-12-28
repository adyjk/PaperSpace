param([string]$Action='info', [string]$Arg1='', [string]$Arg2='')
Add-Type @"
using System;
using System.Text;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public static class PSIT {
  public delegate bool EnumProc(IntPtr h, IntPtr l);
  [DllImport("user32.dll")] public static extern bool SetProcessDpiAwarenessContext(IntPtr v);
  [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc p, IntPtr l);
  [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
  [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
  [DllImport("user32.dll")] public static extern bool GetCursorPos(out POINT p);
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int cx, int cy, uint flags);
  [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern uint SendInput(uint n, INPUT[] inputs, int size);
  [DllImport("user32.dll")] public static extern int GetWindowLong(IntPtr h, int i);
  [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int cmd);
  public struct RECT { public int L,T,R,B; }
  public struct POINT { public int X,Y; }
  [StructLayout(LayoutKind.Sequential)] public struct MOUSEINPUT { public int dx,dy; public uint mouseData,dwFlags,time; public IntPtr dwExtraInfo; }
  [StructLayout(LayoutKind.Sequential)] public struct KEYBDINPUT { public ushort wVk,wScan; public uint dwFlags,time; public IntPtr dwExtraInfo; }
  [StructLayout(LayoutKind.Sequential)] public struct INPUT { public uint type; public MOUSEINPUT mi; public KEYBDINPUT ki; public long pad1,pad2; }
  public static void MoveRel(int dx,int dy){ var a=new INPUT[1]; a[0].type=0; a[0].mi.dx=dx; a[0].mi.dy=dy; a[0].mi.dwFlags=0x0001; SendInput(1,a,Marshal.SizeOf(typeof(INPUT))); }
  public static void Mouse(uint flags){ var a=new INPUT[1]; a[0].type=0; a[0].mi.dwFlags=flags; SendInput(1,a,Marshal.SizeOf(typeof(INPUT))); }
  public static void Wheel(int delta){ var a=new INPUT[1]; a[0].type=0; a[0].mi.dwFlags=0x0800; a[0].mi.mouseData=(uint)delta; SendInput(1,a,Marshal.SizeOf(typeof(INPUT))); }
  public static void Key(byte vk, bool up){ var a=new INPUT[1]; a[0].type=1; a[0].ki.wVk=vk; a[0].ki.dwFlags=(uint)(up?2:0); SendInput(1,a,Marshal.SizeOf(typeof(INPUT))); }
  public static void Char(char ch){ var down=new INPUT[1]; var up=new INPUT[1]; down[0].type=1; down[0].ki.wScan=ch; down[0].ki.dwFlags=0x0004; up[0]=down[0]; up[0].ki.dwFlags=0x0004|0x0002; SendInput(1,down,Marshal.SizeOf(typeof(INPUT))); SendInput(1,up,Marshal.SizeOf(typeof(INPUT))); }
  public static IntPtr Find(string sub){ IntPtr found=IntPtr.Zero; EnumWindows((h,l)=>{ if(!IsWindowVisible(h)) return true; var sb=new StringBuilder(512); GetWindowText(h,sb,512); if(sb.ToString().Contains(sub)){ found=h; return false; } return true; }, IntPtr.Zero); return found; }
  public static string Info(IntPtr h){ if(h==IntPtr.Zero) return "NULL"; RECT w,c; GetWindowRect(h,out w); GetClientRect(h,out c); POINT p=new POINT(); ClientToScreen(h, ref p); POINT cur; GetCursorPos(out cur); var sb=new StringBuilder(300); GetWindowText(h,sb,300); return $"hwnd={h} '{sb}' win=({w.L},{w.T})-({w.R},{w.B}) {w.R-w.L}x{w.B-w.T} client={c.R-c.L}x{c.B-c.T} org=({p.X},{p.Y}) fg={(GetForegroundWindow()==h)} cursor=({cur.X},{cur.Y}) ex=0x{GetWindowLong(h,-20):X}"; }
}
"@
[PSIT]::SetProcessDpiAwarenessContext([IntPtr](-4)) | Out-Null
$log='D:\ps_spike\interaction_events.jsonl'
switch($Action){
  'info' {
    $h=[PSIT]::Find('PSIT READY')
    [PSIT]::Info($h)
  }
  'place' {
    $h=[PSIT]::Find('PSIT READY')
    $a=$Arg1.Split(','); $x=[int]$a[0]; $y=[int]$a[1]; $w=[int]$a[2]; $ht=[int]$a[3]
    [PSIT]::ShowWindow($h,9) | Out-Null
    [PSIT]::SetWindowPos($h,[IntPtr]::Zero,$x,$y,$w,$ht,0x0004) | Out-Null
    Start-Sleep -Milliseconds 500
    [PSIT]::Info($h)
  }
  'ctrlr' {
    $h=[PSIT]::Find('PSIT READY') | Out-Null
    $h=[PSIT]::Find('PSIT READY')
    [PSIT]::SetForegroundWindow($h) | Out-Null
    [PSIT]::Key(0x11,$false); Start-Sleep -Milliseconds 40
    [PSIT]::Key(0x52,$false); Start-Sleep -Milliseconds 40
    [PSIT]::Key(0x52,$true); [PSIT]::Key(0x11,$true)
    Start-Sleep -Milliseconds 1000
    Get-Content $log -Tail 2
  }
  'reload' {
    $h=[PSIT]::Find('PSIT READY')
    [PSIT]::SetForegroundWindow($h) | Out-Null
    [PSIT]::Key(0x74,$false); Start-Sleep -Milliseconds 50; [PSIT]::Key(0x74,$true)
    Start-Sleep -Milliseconds 900
    Get-Content $log -Tail 1
  }
  'cursor' {
    $a=$Arg1.Split(','); [PSIT]::SetCursorPos([int]$a[0],[int]$a[1]) | Out-Null
  }
  'events' {
    Get-Content $log -Tail ([int]($Arg1 ? $Arg1 : '5'))
  }
  'move' { $a=$Arg1.Split(','); [PSIT]::MoveRel([int]$a[0],[int]$a[1]) }
  'click' { [PSIT]::Mouse(2); Start-Sleep -Milliseconds 45; [PSIT]::Mouse(4) }
  'dbl' { 1..2 | ForEach-Object { [PSIT]::Mouse(2); Start-Sleep -Milliseconds 40; [PSIT]::Mouse(4); if($_ -lt 2){Start-Sleep -Milliseconds 70} } }
  'rclick' { [PSIT]::Mouse(8); Start-Sleep -Milliseconds 45; [PSIT]::Mouse(16) }
  'down' { [PSIT]::Mouse(2) }
  'up' { [PSIT]::Mouse(4) }
  'rdown' { [PSIT]::Mouse(8) }
  'rup' { [PSIT]::Mouse(16) }
  'wheel' { [PSIT]::Wheel([int]$Arg1) }
  'key' { [PSIT]::Key([byte][int]$Arg1,$false); Start-Sleep -Milliseconds 50; [PSIT]::Key([byte][int]$Arg1,$true) }
  'type' { foreach($ch in $Arg1.ToCharArray()){ [PSIT]::Char($ch); Start-Sleep -Milliseconds 60 } }
}