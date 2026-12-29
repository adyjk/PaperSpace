using System;
using System.Text;
using System.Drawing;
using System.Runtime.InteropServices;

public static class PwDiff {
    delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc cb, IntPtr lp);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetWindowTextLength(IntPtr h);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] static extern bool PrintWindow(IntPtr h, IntPtr hdc, uint flags);
    public struct RECT { public int L, T, R, B; }

    static IntPtr FindByTitle(string needle) {
        IntPtr found = IntPtr.Zero;
        EnumWindows(delegate(IntPtr h, IntPtr l) {
            if (!IsWindowVisible(h)) return true;
            int len = GetWindowTextLength(h);
            if (len == 0) return true;
            StringBuilder sb = new StringBuilder(len + 2);
            GetWindowText(h, sb, sb.Capacity);
            if (sb.ToString().IndexOf(needle, StringComparison.OrdinalIgnoreCase) >= 0) { found = h; return false; }
            return true;
        }, IntPtr.Zero);
        return found;
    }

    static byte[] Grab(IntPtr hwnd, out double bright, out bool ok) {
        RECT r; GetWindowRect(hwnd, out r);
        int w = Math.Min(400, Math.Max(64, r.R - r.L));
        int hh = Math.Min(300, Math.Max(64, r.B - r.T));
        using (Bitmap bmp = new Bitmap(w, hh)) {
            using (Graphics g = Graphics.FromImage(bmp)) {
                IntPtr hdc = g.GetHdc();
                ok = PrintWindow(hwnd, hdc, 2);
                g.ReleaseHdc(hdc);
            }
            double sum = 0; int n = 0;
            for (int y = 0; y < hh; y += 4)
                for (int x = 0; x < w; x += 4) { Color c = bmp.GetPixel(x, y); sum += (c.R + c.G + c.B) / 3.0; n++; }
            bright = n > 0 ? sum / n : -1;
            using (System.IO.MemoryStream ms = new System.IO.MemoryStream()) { bmp.Save(ms, System.Drawing.Imaging.ImageFormat.Png); return ms.ToArray(); }
        }
    }

    public static void Main(string[] args) {
        Console.OutputEncoding = Encoding.UTF8;
        string needle = args.Length > 0 ? args[0] : "time.is";
        IntPtr h = FindByTitle(needle);
        if (h == IntPtr.Zero) { Console.WriteLine("window not found: " + needle); return; }
        Console.WriteLine("hwnd = 0x" + h.ToInt64().ToString("X") + "  title-match=" + needle);
        double b1, b2; bool ok1, ok2;
        byte[] f1 = Grab(h, out b1, out ok1);
        System.Threading.Thread.Sleep(1500);
        byte[] f2 = Grab(h, out b2, out ok2);
        bool same = f1.Length == f2.Length;
        if (same) { for (int i = 0; i < f1.Length; i++) if (f1[i] != f2[i]) { same = false; break; } }
        Console.WriteLine("ok=" + ok1 + "/" + ok2 + " bright=" + b1.ToString("F1") + "/" + b2.ToString("F1") +
                          " frames=" + (same ? "IDENTICAL(静态)" : "DIFFERENT(在动)"));
    }
}
