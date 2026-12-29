param([switch]$DoPrintWindow)

$code = @'
using System;
using System.Text;
using System.Collections.Generic;
using System.Drawing;
using System.Runtime.InteropServices;

[ComImport, Guid("AA509086-5CA9-4C25-8F95-589D3C07B48A")]
public class VirtualDesktopManagerCoClass { }

[ComImport, Guid("A5CD92FF-29BE-454C-8D04-D82879FB3F1B"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
public interface IVirtualDesktopManagerPS {
  [PreserveSig] int IsWindowOnCurrentVirtualDesktop(IntPtr hwnd, out int onCurrent);
  [PreserveSig] int GetWindowDesktopId(IntPtr hwnd, out Guid id);
  [PreserveSig] int MoveWindowToDesktop(IntPtr hwnd, ref Guid id);
}

public class VdProbe {
  delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);
  [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc cb, IntPtr lp);
  [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
  [DllImport("user32.dll")] static extern int GetWindowTextLength(IntPtr h);
  [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
  [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr h, out RECT r);
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
  [DllImport("user32.dll")] static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
  public struct RECT { public int L, T, R, B; }

  static IVirtualDesktopManagerPS Mgr() {
    return (IVirtualDesktopManagerPS)new VirtualDesktopManagerCoClass();
  }

  public class Item {
    public IntPtr Hwnd;
    public string Title;
    public uint Pid;
    public bool OnCurrent;
    public Guid DeskId;
  }

  public static List<Item> Collect() {
    var mgr = Mgr();
    var list = new List<Item>();
    EnumWindows((h, l) => {
      if (!IsWindowVisible(h)) return true;
      int len = GetWindowTextLength(h);
      if (len == 0) return true;
      var sb = new StringBuilder(len + 2);
      GetWindowText(h, sb, sb.Capacity);
      var it = new Item();
      it.Hwnd = h;
      it.Title = sb.ToString();
      uint pid = 0; GetWindowThreadProcessId(h, out pid); it.Pid = pid;
      int cur = 1;
      mgr.IsWindowOnCurrentVirtualDesktop(h, out cur);
      it.OnCurrent = cur != 0;
      Guid g;
      mgr.GetWindowDesktopId(h, out g);
      it.DeskId = g;
      list.Add(it);
      return true;
    }, IntPtr.Zero);
    return list;
  }

  // 测试 1：把“别的桌面上的窗口”搬到当前桌面，看返回值
  // 测试 2：把“当前桌面上的别人的窗口”搬到当前桌面（target==source），看返回值
  public static string Run(int hwndOtherDesktop, int hwndCurrentDesktop) {
    var mgr = Mgr();
    var sb = new StringBuilder();
    // 先取当前桌面 GUID：用任意一个 onCurrent 的窗口反推
    Guid current = Guid.Empty;
    bool found = false;
    var all = Collect();
    foreach (var it in all) {
      if (it.OnCurrent) {
        int cur = 0; mgr.IsWindowOnCurrentVirtualDesktop(it.Hwnd, out cur);
        if (cur != 0) {
          Guid g;
          if (mgr.GetWindowDesktopId(it.Hwnd, out g) == 0) { current = g; found = true; break; }
        }
      }
    }
    sb.AppendLine("current desktop guid found=" + found + " id=" + current.ToString());

    var target = new IntPtr(hwndOtherDesktop);
    if (target != IntPtr.Zero) {
      Guid g = current;
      int hr = mgr.MoveWindowToDesktop(target, ref g);
      sb.AppendLine("T1 foreign-on-OTHER-desktop -> current: hr=0x" + hr.ToString("X8"));
    }
    var target2 = new IntPtr(hwndCurrentDesktop);
    if (target2 != IntPtr.Zero) {
      Guid g = current;
      int hr = mgr.MoveWindowToDesktop(target2, ref g);
      sb.AppendLine("T2 foreign-on-CURRENT-desktop -> current(no-op): hr=0x" + hr.ToString("X8"));
      Guid back = Guid.Empty;
      int hr2 = mgr.GetWindowDesktopId(target2, out back);
      sb.AppendLine("T2 after: still same guid=" + (hr2 == 0 && back == current));
    }
    return sb.ToString();
  }

  // 测试 3：cloaked（别的桌面）窗口能不能被 PrintWindow 抓到内容
  public static string PrintWindowBrightness(int hwnd) {
    var h = new IntPtr(hwnd);
    RECT r; GetWindowRect(h, out r);
    int w = Math.Min(480, Math.Max(80, r.R - r.L));
    int hgt = Math.Min(360, Math.Max(80, r.B - r.T));
    using (var bmp = new Bitmap(w, hgt))
    using (var g = Graphics.FromImage(bmp)) {
      IntPtr hdc = g.GetHdc();
      bool ok = PrintWindow(h, hdc, 2 /*PW_RENDERFULLCONTENT*/);
      g.ReleaseHdc(hdc);
      double sum = 0; int n = 0;
      for (int y = 0; y < hgt; y += 8)
        for (int x = 0; x < w; x += 8) {
          Color c = bmp.GetPixel(x, y);
          sum += (c.R + c.G + c.B) / 3.0; n++;
        }
      return "PrintWindow ok=" + ok + " size=" + w + "x" + hgt + " avgBrightness=" + (n > 0 ? (sum / n) : -1);
    }
  }
}
'@

$dll = Join-Path $PSScriptRoot '_probe.dll'
if (Test-Path $dll) {
  Add-Type -Path $dll
} else {
  # 注意：-ReferencedAssemblies 会覆盖默认引用，必须把 System.dll 也带上，否则报"应输入类型"
  Add-Type -TypeDefinition $code -ReferencedAssemblies 'System.dll', 'System.Drawing.dll'
}

$items = [VdProbe]::Collect()
$browserPidMatch = @('msedge','chrome','quark','360se','360chrome','sogouexplorer','qqbrowser','firefox','brave','vivaldi','opera','chromium','huaweibrowser')
$procs = Get-Process | Select-Object Id, ProcessName
$pidToName = @{}
foreach ($p in $procs) { $pidToName[[int]$p.Id] = $p.ProcessName }

$other = $null; $current = $null
Write-Output ('{0,-26} {1,-6} {2}' -f 'title', 'onCur', 'hwnd')
foreach ($it in $items) {
  $name = $pidToName[[int]$it.Pid]
  $isBrowser = ($browserPidMatch -contains $name)
  $short = if ($it.Title.Length -gt 26) { $it.Title.Substring(0, 26) } else { $it.Title }
  Write-Output ('{0,-26} {1,-6} {2}  [{3}]' -f $short, $it.OnCurrent, $it.Hwnd, $name)
  if ($isBrowser -and -not $it.OnCurrent -and $other -eq $null) { $other = $it }
  if ($isBrowser -and $it.OnCurrent -and $current -eq $null) { $current = $it }
  if (-not $isBrowser -and $it.OnCurrent -and $current -eq $null -and $it.Title.Length -gt 3) { $current = $it }
}

Write-Output ''
if ($other) {
  Write-Output ("T1 target(foreign/other desktop) = {0}" -f $other.Hwnd)
} else { Write-Output 'T1 没有别桌面的窗口可测' }
if ($current) {
  Write-Output ("T2 target(foreign/current desktop) = {0}" -f $current.Hwnd)
} else { Write-Output 'T2 没有本桌面的窗口可测' }

Write-Output ''
$h1 = if ($other) { $other.Hwnd.ToInt64() } else { 0 }
$h2 = if ($current) { $current.Hwnd.ToInt64() } else { 0 }
Write-Output ([VdProbe]::Run([int]$h1, [int]$h2))

if ($DoPrintWindow -and $other) {
  Write-Output ('T3 cloaked window PrintWindow: ' + [VdProbe]::PrintWindowBrightness([int]$other.Hwnd.ToInt64()))
}
