using System;
using System.Text;
using System.Collections.Generic;
using System.Diagnostics;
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

public static class VdProbe {
    delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc cb, IntPtr lp);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetWindowTextLength(IntPtr h);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
    public struct RECT { public int L, T, R, B; }

    static IVirtualDesktopManagerPS Mgr() { return (IVirtualDesktopManagerPS)new VirtualDesktopManagerCoClass(); }

    class Item {
        public IntPtr Hwnd;
        public string Title;
        public uint Pid;
        public bool OnCurrent;
        public Guid DeskId;
    }

    static List<Item> Collect() {
        IVirtualDesktopManagerPS mgr = Mgr();
        List<Item> list = new List<Item>();
        EnumWindows(delegate(IntPtr h, IntPtr l) {
            if (!IsWindowVisible(h)) return true;
            int len = GetWindowTextLength(h);
            if (len == 0) return true;
            StringBuilder sb = new StringBuilder(len + 2);
            GetWindowText(h, sb, sb.Capacity);
            Item it = new Item();
            it.Hwnd = h;
            it.Title = sb.ToString();
            uint pid = 0;
            GetWindowThreadProcessId(h, out pid);
            it.Pid = pid;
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

    static bool TryCurrentGuid(out Guid current) {
        current = Guid.Empty;
        List<Item> all = Collect();
        foreach (Item it in all) {
            if (!it.OnCurrent) continue;
            Guid g;
            if (Mgr().GetWindowDesktopId(it.Hwnd, out g) == 0) { current = g; return true; }
        }
        return false;
    }

    static double Brightness(IntPtr hwnd) {
        RECT r;
        GetWindowRect(hwnd, out r);
        int w = Math.Min(480, Math.Max(80, r.R - r.L));
        int hh = Math.Min(360, Math.Max(80, r.B - r.T));
        using (Bitmap bmp = new Bitmap(w, hh)) {
            using (Graphics g = Graphics.FromImage(bmp)) {
                IntPtr hdc = g.GetHdc();
                bool ok = PrintWindow(hwnd, hdc, 2);
                g.ReleaseHdc(hdc);
                double sum = 0; int n = 0;
                for (int y = 0; y < hh; y += 8) {
                    for (int x = 0; x < w; x += 8) {
                        Color c = bmp.GetPixel(x, y);
                        sum += (c.R + c.G + c.B) / 3.0; n++;
                    }
                }
                return n > 0 ? sum / n : -1;
            }
        }
    }

    static byte[] Grab(IntPtr hwnd, out double brightness, out double stddev, out bool ok) {
        RECT r;
        GetWindowRect(hwnd, out r);
        int w = Math.Min(480, Math.Max(80, r.R - r.L));
        int hh = Math.Min(360, Math.Max(80, r.B - r.T));
        using (Bitmap bmp = new Bitmap(w, hh)) {
            using (Graphics g = Graphics.FromImage(bmp)) {
                IntPtr hdc = g.GetHdc();
                ok = PrintWindow(hwnd, hdc, 2);
                g.ReleaseHdc(hdc);
            }
            double sum = 0, sum2 = 0; int n = 0;
            for (int y = 0; y < hh; y += 4) {
                for (int x = 0; x < w; x += 4) {
                    Color c = bmp.GetPixel(x, y);
                    double v = (c.R + c.G + c.B) / 3.0;
                    sum += v; sum2 += v * v; n++;
                }
            }
            double mean = n > 0 ? sum / n : -1;
            brightness = mean;
            stddev = n > 0 ? Math.Sqrt(Math.Max(0, sum2 / n - mean * mean)) : -1;
            using (System.IO.MemoryStream ms = new System.IO.MemoryStream()) {
                bmp.Save(ms, System.Drawing.Imaging.ImageFormat.Png);
                return ms.ToArray();
            }
        }
    }

    static string Same(byte[] a, byte[] b) {
        if (a == null || b == null) return "n/a";
        if (a.Length != b.Length) return "no(len)";
        for (int i = 0; i < a.Length; i++) if (a[i] != b[i]) return "no(byte " + i + ")";
        return "yes(identical)";
    }

    public static void Main() {
        Console.OutputEncoding = Encoding.UTF8;
        List<Item> items = Collect();
        Dictionary<int, string> pidName = new Dictionary<int, string>();
        foreach (Process p in Process.GetProcesses()) {
            try { pidName[(int)p.Id] = p.ProcessName; } catch { }
        }
        string[] browsers = { "msedge", "chrome", "quark", "360se", "360chrome", "sogouexplorer", "qqbrowser", "firefox", "brave", "vivaldi", "opera", "chromium", "huaweibrowser" };

        Item otherDeskBrowser = null, curDeskForeign = null;
        uint selfPid = (uint)Process.GetCurrentProcess().Id;

        Console.WriteLine("{0,-4} {1,-6} {2,-18} {3}", "onCur", "pid", "hwnd", "title");
        foreach (Item it in items) {
            string pname;
            pidName.TryGetValue((int)it.Pid, out pname);
            bool isBrowser = Array.IndexOf(browsers, pname) >= 0;
            string t = it.Title.Length > 40 ? it.Title.Substring(0, 40) : it.Title;
            Console.WriteLine("{0,-4} {1,-6} {2,-18} {3}  [{4}]", it.OnCurrent ? "Y" : "N", it.Pid, "0x" + it.Hwnd.ToInt64().ToString("X"), t, pname);
            if (isBrowser && !it.OnCurrent && otherDeskBrowser == null) otherDeskBrowser = it;
            if (!isBrowser && it.OnCurrent && it.Pid != selfPid && curDeskForeign == null && it.Title.Length > 3) curDeskForeign = it;
        }

        Guid current;
        bool found = TryCurrentGuid(out current);
        Console.WriteLine();
        Console.WriteLine("currentDesktopId found=" + found + " id=" + current.ToString());

        IVirtualDesktopManagerPS mgr = Mgr();
        if (otherDeskBrowser != null) {
            Guid g = current;
            int hr = mgr.MoveWindowToDesktop(otherDeskBrowser.Hwnd, ref g);
            Console.WriteLine("T1 foreign(other desktop) -> current : 0x" + hr.ToString("X8"));
        } else {
            Console.WriteLine("T1 no other-desktop browser window");
        }
        if (curDeskForeign != null) {
            Guid g = current;
            int hr = mgr.MoveWindowToDesktop(curDeskForeign.Hwnd, ref g);
            Console.WriteLine("T2 foreign(current desktop) -> current(no-op) : 0x" + hr.ToString("X8"));
            Guid back; mgr.GetWindowDesktopId(curDeskForeign.Hwnd, out back);
            Console.WriteLine("T2 still on current after call = " + (back == current));
        } else {
            Console.WriteLine("T2 no foreign window on current desktop");
        }
        if (otherDeskBrowser != null) {
            Console.WriteLine("T3 cloaked PrintWindow: brightness=" + Brightness(otherDeskBrowser.Hwnd).ToString("F2"));
        }
        // 收尾：对"别的桌面"上的浏览器做两帧对比，判断 PrintWindow 是真活帧还是最后一帧冻结
        Console.WriteLine();
        List<Item> otherBrowsers = new List<Item>();
        foreach (Item it in items) {
            string pname; pidName.TryGetValue((int)it.Pid, out pname);
            if (Array.IndexOf(browsers, pname) >= 0 && !it.OnCurrent) otherBrowsers.Add(it);
        }
        foreach (Item it in otherBrowsers) {
            double b1, s1, b2, s2; bool ok1, ok2;
            byte[] f1 = Grab(it.Hwnd, out b1, out s1, out ok1);
            System.Threading.Thread.Sleep(2000);
            byte[] f2 = Grab(it.Hwnd, out b2, out s2, out ok2);
            string t = it.Title.Length > 22 ? it.Title.Substring(0, 22) : it.Title;
            Console.WriteLine(string.Format(
                "CLOAKED \"{0}\"  ok={1}/{2} bright={3:F1}/{4:F1} std={5:F1}  frames={6}",
                t, ok1, ok2, b1, b2, s1, Same(f1, f2)));
        }
    }
}
