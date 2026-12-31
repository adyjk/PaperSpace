#include "desktop_tiler.h"

#include <dwmapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <vector>

#include "common.h"

namespace ps {

namespace {
std::atomic<bool>& OnlyCurrentDesktopFlag() {
    static std::atomic<bool> f{true};
    return f;
}
}  // namespace

void SetOnlyCurrentDesktop(bool on) { OnlyCurrentDesktopFlag().store(on); }
bool GetOnlyCurrentDesktop() { return OnlyCurrentDesktopFlag().load(); }

namespace {

// 公开的 IVirtualDesktopManager（Win10/11 都有，不依赖未公开的 ImmersiveShell 接口）。
// 用显式 GUID 声明，避免不同 SDK 版本里头文件是否带这个定义的问题。
MIDL_INTERFACE("A5CD92FF-29BE-454C-8D04-D82879FB3F1B")
IVirtualDesktopManagerPS : public IUnknown {
public:
    virtual HRESULT STDMETHODCALLTYPE IsWindowOnCurrentVirtualDesktop(HWND topLevelWindow,
                                                                     BOOL* onCurrentDesktop) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetWindowDesktopId(HWND topLevelWindow, GUID* desktopId) = 0;
    virtual HRESULT STDMETHODCALLTYPE MoveWindowToDesktop(HWND topLevelWindow, REFGUID desktopId) = 0;
};

const CLSID kCLSID_VirtualDesktopManager = {
    0xaa509086, 0x5ca9, 0x4c25, {0x8f, 0x95, 0x58, 0x9d, 0x3c, 0x07, 0xb4, 0x8a}};

IVirtualDesktopManagerPS* VirtualDesktopManager() {
    static IVirtualDesktopManagerPS* mgr = nullptr;
    static bool tried = false;
    if (tried) return mgr;
    tried = true;
    IVirtualDesktopManagerPS* p = nullptr;
    const HRESULT hr = CoCreateInstance(kCLSID_VirtualDesktopManager, nullptr, CLSCTX_ALL,
                                        __uuidof(IVirtualDesktopManagerPS),
                                        reinterpret_cast<void**>(&p));
    if (FAILED(hr) || !p) {
        Logf(L"[vdesk] IVirtualDesktopManager unavailable hr=0x%08X (treat all windows as current)",
             static_cast<unsigned>(hr));
        return nullptr;
    }
    mgr = p;
    Logf(L"[vdesk] IVirtualDesktopManager ready");
    return mgr;
}

std::wstring BaseNameLower(DWORD pid) {
    std::wstring out;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return out;
    wchar_t path[MAX_PATH * 2] = {};
    DWORD len = _countof(path);
    if (QueryFullProcessImageNameW(h, 0, path, &len) && len > 0) {
        const wchar_t* base = wcsrchr(path, L'\\');
        base = base ? base + 1 : path;
        out.assign(base);
        for (auto& ch : out) ch = static_cast<wchar_t>(towlower(ch));
    }
    CloseHandle(h);
    return out;
}

// 只平铺浏览器：Chromium 系（Edge / Chrome / 夸克 / 360 / 搜狗 / Brave / Vivaldi / Opera / 华为 …）
// 与 Gecko 系（Firefox）。这些进程才有 Native Window Occlusion 暂停出帧的问题；
// 别的应用（IDE、聊天、游戏启动器）被盖住也一样能用，不去打扰用户布局。
bool IsBrowserProcess(const std::wstring& base) {
    static const wchar_t* const kBrowsers[] = {
        L"msedge.exe",      L"chrome.exe",        L"quark.exe",      L"360se.exe",
        L"360chrome.exe",   L"360chromex.exe",    L"sogouexplorer.exe", L"qqbrowser.exe",
        L"firefox.exe",     L"brave.exe",         L"vivaldi.exe",    L"opera.exe",
        L"chromium.exe",    L"browser.exe",       L"yandex.exe",     L"huaweibrowser.exe",
    };
    for (const auto* n : kBrowsers) {
        if (base == n) return true;
    }
    return false;
}

struct Cand {
    HWND hwnd{};
    RECT frame{};
    int z = 0;
    bool otherDesktop = false;
    std::wstring title;
};

void Collect(HWND shell, std::vector<Cand>& out, TileReport& rep) {
    struct Ctx {
        HWND shell;
        std::vector<Cand>* out;
        TileReport* rep;
        int z = 0;
    } ctx{shell, &out, &rep, 0};

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto& c = *reinterpret_cast<Ctx*>(lp);
            if (hwnd == c.shell) return TRUE;
            if (!IsWindowVisible(hwnd)) return TRUE;

            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (GetCurrentProcessId() == pid) return TRUE;
            if (!IsBrowserProcess(BaseNameLower(pid))) return TRUE;

            const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if (ex & WS_EX_TOOLWINDOW) return TRUE;

            const int tlen = GetWindowTextLengthW(hwnd);
            std::wstring title;
            if (tlen > 0) {
                title.resize(static_cast<size_t>(tlen) + 1, L'\0');
                const int got = GetWindowTextW(hwnd, title.data(), tlen + 1);
                title.resize(static_cast<size_t>(got > 0 ? got : 0));
            }
            if (title.empty()) return TRUE;

            c.rep->found++;

            const bool otherDesktop = GetOnlyCurrentDesktop() && !IsWindowOnCurrentDesktop(hwnd);
            if (otherDesktop) {
                Logf(L"[tile] browser on other virtual desktop hwnd=%p \"%ls\"", hwnd,
                     title.substr(0, 40).c_str());
            }

            if (IsIconic(hwnd)) {
                c.rep->skippedMinimized++;
                return TRUE;
            }

            RECT frame{};
            if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame)))) {
                if (!GetWindowRect(hwnd, &frame)) return TRUE;
            }
            if (frame.right - frame.left < 120 || frame.bottom - frame.top < 90) return TRUE;

            // 只处理主显示器上的窗口（卡片墙也只抓主屏，其它屏的窗口不动）
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            if (!GetMonitorInfoW(mon, &mi)) return TRUE;
            RECT prim{};
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &prim, 0);
            const RECT inter{std::max(frame.left, prim.left), std::max(frame.top, prim.top),
                             std::min(frame.right, prim.right), std::min(frame.bottom, prim.bottom)};
            if (inter.right - inter.left < 80 || inter.bottom - inter.top < 60) {
                c.rep->skippedOffPrimary++;
                return TRUE;
            }

            DWORD affinity = 0;
            if (SUCCEEDED(GetWindowDisplayAffinity(hwnd, &affinity)) &&
                (affinity & (WDA_MONITOR | WDA_EXCLUDEFROMCAPTURE))) {
                c.rep->skippedProtected++;
                return TRUE;
            }

            c.out->push_back(Cand{hwnd, frame, c.z++, otherDesktop, title});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
}

}  // namespace

bool IsWindowOnCurrentDesktop(HWND hwnd) {
    IVirtualDesktopManagerPS* mgr = VirtualDesktopManager();
    if (!mgr || !hwnd) return true;
    BOOL onCurrent = TRUE;
    if (FAILED(mgr->IsWindowOnCurrentVirtualDesktop(hwnd, &onCurrent))) return true;
    return onCurrent != FALSE;
}

bool GetCurrentDesktopId(GUID* out) {
    IVirtualDesktopManagerPS* mgr = VirtualDesktopManager();
    if (!mgr || !out) return false;
    struct Ctx {
        IVirtualDesktopManagerPS* mgr;
        GUID guid{};
        bool found = false;
    } ctx;
    ctx.mgr = mgr;
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto& c = *reinterpret_cast<Ctx*>(lp);
            if (!IsWindowVisible(hwnd)) return TRUE;
            BOOL onCurrent = FALSE;
            if (FAILED(c.mgr->IsWindowOnCurrentVirtualDesktop(hwnd, &onCurrent)) || !onCurrent) return TRUE;
            GUID g{};
            if (FAILED(c.mgr->GetWindowDesktopId(hwnd, &g))) return TRUE;
            // 有一类窗口会同时给出「IsWindowOnCurrentVirtualDesktop=TRUE」和「桌面 GUID=全零」：
            // WinUI 的弹窗宿主（记事本的 Microsoft.UI.Content.PopupWindowSiteBridge）就是这种
            // “不属于任何虚拟桌面”的窗口。它们通常排在 EnumWindows 的 Z 序顶端，一旦被拿来当判据，
            // 当前桌面就会被误读成 00000000 —— 守卫于是认为“用户离开了出生桌面”，
            // 连在出生桌面上都把墙收掉（表现：墙亮一下就没、按回场景键像没用、在场景里反复切）。
            // 判据必须只认“真正归属某张桌面”的窗口，全零 GUID 一律跳过。
            const GUID kNoDesktop{};
            if (IsEqualGUID(g, kNoDesktop)) return TRUE;
            c.guid = g;
            c.found = true;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    if (!ctx.found) {
        Logf(L"[vdesk] cannot resolve current desktop id (no window on current desktop?)");
        return false;
    }
    *out = ctx.guid;
    return true;
}

bool MoveWindowToThisDesktop(HWND hwnd) {
    IVirtualDesktopManagerPS* mgr = VirtualDesktopManager();
    if (!mgr || !hwnd) return true;
    if (IsWindowOnCurrentDesktop(hwnd)) return true;
    GUID cur{};
    if (!GetCurrentDesktopId(&cur)) return false;
    const HRESULT hr = mgr->MoveWindowToDesktop(hwnd, cur);
    Logf(L"[vdesk] move hwnd=%p to current desktop hr=0x%08X", hwnd, static_cast<unsigned>(hr));
    return SUCCEEDED(hr);
}

// 把一个窗口显式钉到指定虚拟桌面（不做"是否已在当前桌面"的前置判断）。
// 关键用途：PaperSpace 壳是 WS_EX_TOOLWINDOW 浮窗，**它不属于任何虚拟桌面**
// （GetWindowDesktopId 返回 0x8002802B TYPE_E_ELEMENTNOTFOUND），系统因此不会在切桌面时 cloak 它
// ——表现出来就是"墙在任何一张桌面上都看得见、按 Win+Ctrl+←/→ 像没切"。
// 归属一次之后，系统才按正常的虚拟桌面语义隐藏/显示它。
bool PinWindowToDesktop(HWND hwnd, const GUID& desktopId) {
    IVirtualDesktopManagerPS* mgr = VirtualDesktopManager();
    if (!mgr || !hwnd) return false;
    const HRESULT hr = mgr->MoveWindowToDesktop(hwnd, desktopId);
    Logf(L"[vdesk] pin hwnd=%p to desktop %08X hr=0x%08X", hwnd, desktopId.Data1, static_cast<unsigned>(hr));
    return SUCCEEDED(hr);
}

// 注：曾经的 FollowCurrentDesktop（每 1.5 s 把壳搬到自己所在的"当前虚拟桌面"）已删除。
// 那等于宣称"壳不属于任何一张桌面"：用户按 Win+Ctrl+←/→ 切桌面时墙跟着走，人永远在场景里，
// 表现为"切不出去 / 在场景里反复切"。窗口本来就跟归属桌面一起隐藏，壳不需要也不应该自己搬家。

TileReport TileBrowserWindows(HWND shellHwnd, bool collectAcrossDesktops) {
    TileReport rep;
    std::vector<Cand> cands;
    Collect(shellHwnd, cands, rep);
    rep.ok = true;

    // 别的虚拟桌面上的窗口是 cloaked 的：WGC 抓不到活帧、Chromium 也会停渲染，
    // 卡片只能定格。所以默认把浏览器收拢到本桌面（壳所在桌面）再平铺。
    if (!cands.empty()) {
        std::vector<Cand> keep;
        keep.reserve(cands.size());
        for (auto& c : cands) {
            if (!c.otherDesktop) {
                keep.push_back(c);
                continue;
            }
            if (collectAcrossDesktops && MoveWindowToThisDesktop(c.hwnd)) {
                c.otherDesktop = false;
                rep.collected++;
                rep.moved++;
                keep.push_back(c);
            } else {
                rep.skippedOtherDesktop++;
                Logf(L"[tile] skip other virtual desktop hwnd=%p \"%ls\"", c.hwnd, c.title.substr(0, 40).c_str());
            }
        }
        cands.swap(keep);
    }

    RECT work{};
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
        work = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    const int margin = 8;
    const int gap = 6;
    const int workW = static_cast<int>(work.right - work.left);
    const int workH = static_cast<int>(work.bottom - work.top);
    const int usableW = std::max(320, workW - 2 * margin);
    const int usableH = std::max(240, workH - 2 * margin);

    const int n = static_cast<int>(cands.size());
    if (n == 0) {
        if (rep.skippedOtherDesktop > 0) {
            rep.message = L"有 " + std::to_wstring(rep.skippedOtherDesktop) +
                          L" 个浏览器在其它虚拟桌面：Windows 不允许跨进程搬窗口"
                          L"（MoveWindowToDesktop 返回 E_ACCESSDENIED），"
                          L"场景也抓不到那些桌面的活帧。请切到那个桌面，"
                          L"或在任务视图里把它们拖到这个桌面。";
        } else {
            rep.message = L"没找到需要平铺的浏览器窗口";
        }
        Logf(L"[tile] nothing to tile (found=%d otherDesktop=%d minimized=%d offPrimary=%d protected=%d)",
             rep.found, rep.skippedOtherDesktop, rep.skippedMinimized, rep.skippedOffPrimary,
             rep.skippedProtected);
        return rep;
    }

    // 选行数/列数：格子长宽比尽量接近 1.6
    int bestRows = 1, bestCols = n;
    double bestScore = 1e9;
    for (int rows = 1; rows <= n; ++rows) {
        const int cols = (n + rows - 1) / rows;
        const double cellW = (usableW - gap * (cols - 1)) / static_cast<double>(cols);
        const double cellH = (usableH - gap * (rows - 1)) / static_cast<double>(rows);
        if (cellW <= 0 || cellH <= 0) continue;
        const double score = std::fabs(cellW / cellH - 1.6) + 0.02 * (cols * rows - n);
        if (score < bestScore) {
            bestScore = score;
            bestRows = rows;
            bestCols = cols;
        }
    }

    const int cellW = static_cast<int>((usableW - gap * (bestCols - 1)) / static_cast<double>(bestCols));
    const int cellH = static_cast<int>((usableH - gap * (bestRows - 1)) / static_cast<double>(bestRows));

    Logf(L"[tile] browsers=%d grid=%dx%d cell=%dx%d work=(%ld,%ld)-(%ld,%ld)", n, bestCols, bestRows,
         cellW, cellH, work.left, work.top, work.right, work.bottom);

    for (int i = 0; i < n; ++i) {
        const Cand& c = cands[static_cast<size_t>(i)];
        const int col = i % bestCols;
        const int row = i / bestCols;
        const int x = work.left + margin + col * (cellW + gap);
        const int y = work.top + margin + row * (cellH + gap);

        const int dw = (c.frame.right - c.frame.left) - cellW;
        const int dh = (c.frame.bottom - c.frame.top) - cellH;
        const int dx = c.frame.left - x;
        const int dy = c.frame.top - y;

        if (std::abs(dw) <= 2 && std::abs(dh) <= 2 && std::abs(dx) <= 2 && std::abs(dy) <= 2) {
            rep.alreadyOk++;
            continue;
        }

        // 最大化窗口先异步还原（对齐 ExtendedFrameBounds 到目标矩形）
        if (IsZoomed(c.hwnd)) ShowWindowAsync(c.hwnd, SW_RESTORE);

        // 跨进程一律 async：SWP_ASYNCWINDOWPOS 让系统排队，不阻塞本进程消息循环
        // （12-29 的 AppHangXProcB1 就是同步等待别的进程窗口造成的）。
        SetWindowPos(c.hwnd, nullptr, x, y, cellW, cellH,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
        rep.moved++;
        Logf(L"[tile] #%d hwnd=%p (%ld,%ld %ldx%ld) -> (%d,%d %dx%d) \"%ls\"", i, c.hwnd,
             c.frame.left, c.frame.top, c.frame.right - c.frame.left, c.frame.bottom - c.frame.top, x, y,
             cellW, cellH, c.title.substr(0, 40).c_str());
    }

    rep.message = L"已平铺 " + std::to_wstring(rep.moved) + L" 个浏览器窗口";
    if (rep.collected > 0) rep.message += L"（" + std::to_wstring(rep.collected) + L" 个从其它桌面收拢）";
    if (rep.alreadyOk > 0) rep.message += L"（" + std::to_wstring(rep.alreadyOk) + L" 个已在格子里）";
    Logf(L"[tile] done moved=%d alreadyOk=%d skipped(otherDesktop=%d minimized=%d offPrimary=%d protected=%d)",
         rep.moved, rep.alreadyOk, rep.skippedOtherDesktop, rep.skippedMinimized, rep.skippedOffPrimary,
         rep.skippedProtected);
    return rep;
}

}  // namespace ps
