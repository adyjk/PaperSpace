#include "window_watcher.h"

#include <dwmapi.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <unordered_map>
#include <unordered_set>
#include <cwctype>

#include "common.h"
#include "desktop_tiler.h"

namespace ps {

const wchar_t* WindowKindName(WindowKind k) {
    switch (k) {
    case WindowKind::Normal:              return L"Normal";
    case WindowKind::Minimized:           return L"Minimized";
    case WindowKind::ExclusiveFullscreen: return L"ExclusiveFullscreen";
    case WindowKind::Protected:           return L"Protected";
    case WindowKind::Popup:               return L"Popup";
    case WindowKind::Unsupported:         return L"Unsupported";
    }
    return L"?";
}

namespace {

// 始终排除的桌面/任务栏/切换器壳类；CoreWindow 单独判断进程（只放行剪贴板/输入体验等系统小浮层）。
const wchar_t* const kExcludedClasses[] = {
    L"Progman",
    L"WorkerW",
    L"Shell_TrayWnd",
    L"Shell_SecondaryTrayWnd",
    L"MultitaskingViewFrame",
    L"ForegroundStaging",
    L"ApplicationManager_DesktopShellWindow",
    L"EdgeUiInputTopWndClass",
};

// 不作为悬浮小卡捕获的噪声弹层（提示气泡、IME 候选/UI、阴影等）。
// 注意：XAML 弹层宿主（XamlExplorerHostIslandWindow 等）已移到白名单，按弹层/系统浮层处理。
const wchar_t* const kJunkPopupClasses[] = {
    L"tooltips_class32",
    L"SysShadow",
    L"IME",
    L"MSCTFIME UI",
    L"Default IME",
};

bool EqualsNoCase(const wchar_t* a, const wchar_t* b) {
    return _wcsicmp(a, b) == 0;
}

// Win11 / WinUI 的 XAML 弹层宿主：常带标题“主机弹出窗口”，且没有 WS_EX_TOOLWINDOW，
// 必须在普通主窗口判定之前拦截，否则会被当普通主卡塞进卡片墙并触发整墙重排。
//
// 本机实测（2026-12-28，枚举 + 真实右键菜单）发现这些类名，精确匹配会全部漏掉：
//   Microsoft.UI.Content.PopupWindowSiteBridge   ← Win11 右键菜单的真实宿主，171x320 / 171x68
//   XamlExplorerHostIslandWindow_WASDK           ← 上述弹层的 owner（root owner）
//   XamlExplorerHostIslandWindow
//   Xaml_WindowedPopupClass
//   Windows.UI.Composition.DesktopWindowContentBridge
// 厂商后缀会随版本变（_WASDK 等），所以这里用前缀/包含匹配而不是全等。
bool ClassNameContains(const wchar_t* cls, const wchar_t* needle) {
    if (!cls || !needle) return false;
    const size_t n = wcslen(needle);
    if (!n) return false;
    // 大小写不敏感的子串匹配
    for (const wchar_t* p = cls; *p; ++p) {
        size_t i = 0;
        while (i < n && p[i] && towlower(p[i]) == towlower(needle[i])) ++i;
        if (i == n) return true;
    }
    return false;
}

// XAML/WinUI 弹层宿主：宿主本身与其子窗口（SiteBridge）都要认出来。
bool IsXamlPopupHostClass(const wchar_t* cls) {
    return ClassNameContains(cls, L"XamlExplorerHostIslandWindow") ||
           ClassNameContains(cls, L"Xaml_WindowedPopupClass") ||
           ClassNameContains(cls, L"Windows.UI.Composition.DesktopWindowContentBridge") ||
           // Win11 右键菜单/下拉的真实可见宿主：explorer.exe 承载，标题“主机弹出窗口”
           ClassNameContains(cls, L"PopupWindowSiteBridge") ||
           ClassNameContains(cls, L"PopupWindowBridge") ||
           // WinUI3 内容岛（菜单/浮层的子级宿主；只认外层会漏掉内层，内层被当成主卡）
           ClassNameContains(cls, L"DesktopChildSiteBridge");
}

bool IsExcludedClass(const wchar_t* cls) {
    for (const auto* name : kExcludedClasses) {
        if (EqualsNoCase(cls, name)) return true;
    }
    return false;
}

bool IsJunkPopupClass(const wchar_t* cls) {
    for (const auto* name : kJunkPopupClasses) {
        if (EqualsNoCase(cls, name)) return true;
    }
    return false;
}

// 这扇菜单是谁弹出的？（用于"菜单属于这张卡"的高亮，不再复制一份假菜单进场景）
// 经典菜单（#32768）：Windows 自己在菜单所属的 GUI 线程里记着 hwndMenuOwner，
//   GetGUIThreadInfo 问它比沿 owner 链猜准（菜单的 GW_OWNER 经常是 NULL）。
// Win11 XAML 菜单：hwndMenuOwner 通常为空，退回 owner 链最外层那扇合格应用主窗。
HWND ResolveMenuOwnerRoot(HWND menuHwnd) {
    HWND up = nullptr;
    DWORD tid = menuHwnd ? GetWindowThreadProcessId(menuHwnd, nullptr) : 0;
    if (tid) {
        GUITHREADINFO gti{};
        gti.cbSize = sizeof(gti);
        if (GetGUIThreadInfo(tid, &gti) && gti.hwndMenuOwner) up = gti.hwndMenuOwner;
    }
    if (!up && menuHwnd) up = GetWindow(menuHwnd, GW_OWNER);

    HWND best = nullptr;
    for (int hops = 0; up && hops < 4; ++hops) {
        const HWND top = GetAncestor(up, GA_ROOT);
        if (!top || top == menuHwnd) break;
        wchar_t cls[160] = {};
        if (!GetClassNameW(top, cls, _countof(cls))) break;
        const LONG_PTR ex = GetWindowLongPtrW(top, GWL_EXSTYLE);
        if (IsWindowVisible(top) && !(ex & WS_EX_TOOLWINDOW) && GetWindowTextLengthW(top) > 0 &&
            !IsExcludedClass(cls) && !EqualsNoCase(cls, L"Windows.UI.Core.CoreWindow") &&
            !IsXamlPopupHostClass(cls)) {
            best = top;   // 不 break：继续向上，留最外层那扇（菜单可能挂在子面板上）
        }
        up = GetWindow(top, GW_OWNER);
    }
    return best;
}

bool GetProcessBaseName(DWORD pid, std::wstring& out) {
    out.clear();
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    wchar_t path[MAX_PATH * 2] = {};
    DWORD len = _countof(path);
    const BOOL ok = QueryFullProcessImageNameW(h, 0, path, &len);
    CloseHandle(h);
    if (!ok || len == 0) return false;
    const wchar_t* base = wcsrchr(path, L'\\');
    base = base ? base + 1 : path;
    out = base;
    for (auto& ch : out) ch = static_cast<wchar_t>(towlower(ch));
    return true;
}

// Win+V 剪贴板 / Win+. 表情 / 输入体验浮层由 TextInputHost.exe 渲染；音量/网络/通知中心等由 ShellExperienceHost.exe 渲染。
bool IsSystemOverlayProcess(const std::wstring& base) {
    return base == L"textinputhost.exe" || base == L"shellexperiencehost.exe";
}

bool GetFrameRect(HWND hwnd, RECT* out) {
    RECT r{};
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) {
        *out = r;
        return true;
    }
    if (GetWindowRect(hwnd, &r)) {
        *out = r;
        return true;
    }
    return false;
}

struct EnumCtx {
    HWND                     shell = nullptr;
    DWORD                    pid = 0;
    RECT                     primary{};
    bool                     d3dFullscreenNow = false;
    HWND                     foreground = nullptr;
    bool                     otherDesktop = false;   // 当前枚举到的窗口是否在别的虚拟桌面
    HWND*                    menuOwner = nullptr;    // 出参：这一帧弹菜单的是哪扇应用主窗
    std::vector<WindowInfo>* out = nullptr;
    const WindowWatcher*     w = nullptr;            // 只用于 /debug/enum-trace 记录决策
};

// 记一条枚举决策（供 GET /debug/enum-trace）。cls 自己现取，调用点不用管。
void TraceDecision(EnumCtx& ctx, const wchar_t* dec, HWND hwnd, HWND menuOwner = nullptr) {
    if (!ctx.w) return;
    wchar_t cls[64] = {};
    GetClassNameW(hwnd, cls, _countof(cls));
    ctx.w->TracePush(dec, hwnd, cls, GetWindowLongPtrW(hwnd, GWL_EXSTYLE), GetWindow(hwnd, GW_OWNER),
                     GetWindowThreadProcessId(hwnd, nullptr), menuOwner);
}

bool Intersects(const RECT& a, const RECT& b) {
    return a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
}

// --desk 隐形窗口的"原始矩形"注册表（渲染线程写、枚举线程读）。见 window_watcher.h 的说明。
// 表的实体放在这个匿名 namespace 里；对外的 SetHiddenRect / GetHiddenRect 定义在内层匿名
// namespace 闭合之后（第 553 行附近），否则会带上 internal linkage，main.cpp 链接不到。
namespace {
std::mutex                     g_hiddenRectMtx;
std::unordered_map<HWND, RECT> g_hiddenRects;
}  // namespace

void ClassifyAndPushMain(EnumCtx& ctx, HWND hwnd, const std::wstring& title) {
    // 最小化的窗口不参与采帧（没有 DWM 表面），但仍算一个窗口：卡片上给灰色占位，
    // 悬停/点击/Enter 会 SW_RESTORE 还原它。最小化时 GetWindowRect 是 -32000 的图标位置，
    // 所以位置取 GetWindowPlacement 的 rcNormalPosition（还原后的矩形），否则会被“不在主屏”误杀。
    //
    // --desk 的离屏隐形（SetWindowPos 到 -32000）有完全相同的问题，但走不了 GetWindowPlacement
    // （非最小化窗口的 rcNormalPosition 是零），所以另立一张"原始矩形"注册表顶替。
    const bool iconic = IsIconic(hwnd) != FALSE;
    RECT frame{};
    RECT saved{};
    if (GetHiddenRect(hwnd, &saved)) {
        frame = saved;
        if (frame.right - frame.left <= 0 || frame.bottom - frame.top <= 0) return;
        if (!Intersects(frame, ctx.primary)) return;
    } else if (iconic) {
        WINDOWPLACEMENT wp{};
        wp.length = sizeof(wp);
        if (!GetWindowPlacement(hwnd, &wp)) return;
        frame = wp.rcNormalPosition;
        if (frame.right - frame.left <= 0 || frame.bottom - frame.top <= 0) return;
        if (!Intersects(frame, ctx.primary)) return;
    } else {
        if (!GetFrameRect(hwnd, &frame)) return;
        if (frame.right - frame.left <= 0 || frame.bottom - frame.top <= 0) return;
        if (!Intersects(frame, ctx.primary)) return;  // Step 1 只做主显示器
    }

    WindowKind kind = WindowKind::Normal;
    if (iconic) {
        kind = WindowKind::Minimized;
    } else {
        DWORD affinity = 0;
        if (SUCCEEDED(GetWindowDisplayAffinity(hwnd, &affinity)) &&
            (affinity & (WDA_MONITOR | WDA_EXCLUDEFROMCAPTURE))) {
            kind = WindowKind::Protected;
        } else if (ctx.d3dFullscreenNow && hwnd == ctx.foreground) {
            kind = WindowKind::ExclusiveFullscreen;
        }
    }

    WindowInfo wi;
    wi.hwnd = hwnd;
    wi.title = title;
    wi.frame = frame;
    wi.kind = kind;
    wi.capturable = (kind == WindowKind::Normal);
    wi.otherDesktop = ctx.otherDesktop;
    ctx.out->push_back(std::move(wi));
}

void PushPopup(EnumCtx& ctx, HWND hwnd, const RECT& frame, std::wstring title, HWND parent,
               bool systemOverlay, HWND groupKey = nullptr) {
    WindowInfo wi;
    wi.hwnd = hwnd;
    wi.title = std::move(title);
    wi.frame = frame;
    wi.kind = WindowKind::Popup;
    wi.capturable = true;
    wi.isPopup = true;
    wi.parentHwnd = parent;
    wi.groupKey = groupKey ? groupKey : hwnd;
    wi.systemOverlay = systemOverlay;
    wi.otherDesktop = ctx.otherDesktop;
    ctx.out->push_back(std::move(wi));
}

BOOL CALLBACK EnumProc(HWND hwnd, LPARAM lp) {
    auto& ctx = *reinterpret_cast<EnumCtx*>(lp);
    if (hwnd == ctx.shell) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == ctx.pid) return TRUE;
    if (ctx.w) ctx.w->NoteFirstSeen(hwnd);   // 记录"第一次被看到"的时刻，供短命窗启发式用

    // 其它虚拟桌面的窗口：DWM 里是 cloaked 的，WGC 拿不到活帧，但 **PrintWindow 仍能拿到画面**（实测非全黑）。
    // 所以默认不再整窗丢弃，而是标记 otherDesktop，由 CapturePool 走 GDI 静态抓帧分支（约 2 s 一次）。
    // 关掉「只抓当前桌面」时，这些窗口按本桌面普通窗口处理。
    const bool otherDesktop = GetOnlyCurrentDesktop() && !IsWindowOnCurrentDesktop(hwnd);
    if (otherDesktop) {
        static std::unordered_set<HWND> logged;
        if (logged.insert(hwnd).second) {
            Logf(L"[window] other virtual desktop (static card) hwnd=%p", hwnd);
        }
    }
    ctx.otherDesktop = otherDesktop;

    DWORD cloaked = 0;
    if (!otherDesktop && SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked != 0)
        return TRUE;

    wchar_t cls[128] = {};
    if (!GetClassNameW(hwnd, cls, _countof(cls))) return TRUE;

    std::wstring procBase;
    GetProcessBaseName(pid, procBase);
    const bool coreWindow = EqualsNoCase(cls, L"Windows.UI.Core.CoreWindow");
    const bool xamlHost = IsXamlPopupHostClass(cls);
    const bool systemOverlayProc = IsSystemOverlayProcess(procBase);
    const bool systemOverlay = (coreWindow || xamlHost) && systemOverlayProc;
    if (coreWindow && !systemOverlay) { TraceDecision(ctx, L"discard", hwnd); return TRUE; }   // 开始菜单/搜索/其他 CoreWindow 仍不抓
    if (IsExcludedClass(cls)) { TraceDecision(ctx, L"discard", hwnd); return TRUE; }
    // 右键菜单 / XAML 菜单宿主：不进场景。
    // 理由（实测 + 两份外部评审一致）：真菜单本来就画在壳上面（z 序实测菜单 32 / 壳 38），
    // 场景里再复制一份，用户第一反应必然是"哪个能点"；菜单是 1~2 秒的短命窗口，
    // 静态镜像的生命周期很难严格同步，容易留"真菜单没了、镜像还在"的幽灵。
    // 这里只记下"菜单属于谁"，由场景把那张卡亮一下 + 说一句话（用已有元素表达关系）。
    if (!systemOverlay && (EqualsNoCase(cls, L"#32768") || xamlHost)) {
        const HWND ownerRoot = ResolveMenuOwnerRoot(hwnd);
        if (ownerRoot && ctx.menuOwner) *ctx.menuOwner = ownerRoot;
        static std::unordered_set<HWND> loggedMenu;
        if (loggedMenu.insert(hwnd).second)   // 菜单每 125ms 就枚举到一次，只记一次，别刷日志
            Logf(L"[window] menu skip hwnd=%p class=%ls owner=%p", hwnd, cls, ownerRoot);
        DWORD tid = GetWindowThreadProcessId(hwnd, nullptr);
        GUITHREADINFO gti{};
        gti.cbSize = sizeof(gti);
        HWND hwndMenuOwner = nullptr;
        if (tid && GetGUIThreadInfo(tid, &gti)) hwndMenuOwner = gti.hwndMenuOwner;
        if (ctx.w)
            ctx.w->TracePush(L"skip-menu", hwnd, cls, GetWindowLongPtrW(hwnd, GWL_EXSTYLE),
                             GetWindow(hwnd, GW_OWNER), tid, hwndMenuOwner);
        return TRUE;
    }
    // junk class 在进入普通主窗口路径之前就排除；XAML 宿主已移出 junk 白名单，下面走弹层路径。
    if (!systemOverlay && !xamlHost && IsJunkPopupClass(cls)) { TraceDecision(ctx, L"discard", hwnd); return TRUE; }

    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    const bool tool = (ex & WS_EX_TOOLWINDOW) != 0;

    const int titleLen = GetWindowTextLengthW(hwnd);
    std::wstring title;
    if (titleLen > 0) {
        title.resize(static_cast<size_t>(titleLen) + 1, L'\0');
        const int got = GetWindowTextW(hwnd, title.data(), titleLen + 1);
        title.resize(static_cast<size_t>(got > 0 ? got : 0));
    }

    // 启发式兜底：类名白名单会随系统/应用版本漏（Win11 菜单宿主就换过三四次，浏览器自绘菜单
    // 更是自己的类名）。菜单/瞬时浮层有一套与类名无关的共同外形：
    //   ① 无标题；② 不抢激活（WS_EX_NOACTIVATE）或 是"无标题的纯 popup"（WS_POPUP 且无 WS_CAPTION，
    //      Chromium 系菜单就长这样）；③ 尺寸远小于屏幕。
    // 三条同时成立一律不进场景：宁可少画一块，也不要让它进墙触发整墙重排
    // （用户看到的“弹窗重复 / 卡全跳”就是它干的）。按住不点也算——不看存活时长。
    {
        const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        const bool noActivate = (ex & WS_EX_NOACTIVATE) != 0;
        const bool barePopup = (style & WS_POPUP) != 0 && (style & WS_CAPTION) == 0;
        if (!systemOverlay && !xamlHost && titleLen == 0 && (noActivate || barePopup)) {
            static std::unordered_set<HWND> loggedShape;
            if (loggedShape.insert(hwnd).second)
                Logf(L"[window] skip menu-shaped hwnd=%p class=%ls ex=0x%llX style=0x%llX age=%llums", hwnd, cls,
                     static_cast<unsigned long long>(ex), static_cast<unsigned long long>(style),
                     static_cast<unsigned long long>(ctx.w ? ctx.w->AgeMs(hwnd) : 0));
            TraceDecision(ctx, L"skip-shape", hwnd);
            return TRUE;
        }
    }

    const long long screenW = static_cast<long long>(ctx.primary.right - ctx.primary.left);
    const long long screenH = static_cast<long long>(ctx.primary.bottom - ctx.primary.top);
    const long long screenArea = screenW > 0 && screenH > 0 ? screenW * screenH : 1;

    // 对话框（有 owner 的顶层窗）不该在墙上占一格：Save As / 设置子窗 / 消息框每开一次
    // 都会塞一张新卡并让整墙重排，用户看到的就是"弹窗重复"（弹窗一张卡 + 父窗一张卡）。
    // 锚点用 GW_OWNER 链自己上溯，而不是 GA_ROOTOWNER：WinForms ShowDialog 的弹窗带
    // WS_EX_APPWINDOW（实测 ex=0x50100），GA_ROOTOWNER 会直接返回它自己。
    // 找不到合格主窗（可见 / 非工具窗 / 有标题 / 非排除类）就退回主窗口路径，别把窗悄悄丢掉。
    // 两道保险，缺一不可：
    //  ① 取链上【最外层】那扇合格主窗当锚点（不是第一个合格的）。浮层不能套浮层，
    //     A(主窗)→B(对话框)→C(B 里再弹的错误框) 里 B、C 都必须落到 A 头上，否则 C 会挂到
    //     B 的浮卡上，SceneGraph 只认“主卡当父卡”，找不到就把 C 甩到焦点卡，层级乱。
    //  ② 判“这是对话框”必须有硬证据（#32770 / WS_EX_DLGMODALFRAME / WS_EX_CONTROLPARENT /
    //     比锚点小），不能只看“有 owner”：有些程序的主窗 owner 是个可见的启动器/splash，
    //     只看 owner 会把主窗从墙上吞掉，比多占一格严重。证据不足宁可多占一格。
    constexpr int kMaxOwnerHops = 4;
    HWND ownerAnchor = nullptr;
    if (!tool && !systemOverlay && !xamlHost && titleLen > 0) {
        const LONG_PTR hex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        bool dialogish = EqualsNoCase(cls, L"#32770") || (hex & WS_EX_DLGMODALFRAME) != 0 ||
                         (hex & WS_EX_CONTROLPARENT) != 0;
        HWND up = GetWindow(hwnd, GW_OWNER);
        int hops = 0;
        for (; up && hops < kMaxOwnerHops; ++hops) {
            const HWND top = GetAncestor(up, GA_ROOT);
            if (!top || top == hwnd || top == ctx.shell) break;
            wchar_t ocls[160] = {};
            if (!GetClassNameW(top, ocls, _countof(ocls))) break;
            const LONG_PTR oex = GetWindowLongPtrW(top, GWL_EXSTYLE);
            if (IsWindowVisible(top) && !(oex & WS_EX_TOOLWINDOW) && GetWindowTextLengthW(top) > 0 &&
                !IsExcludedClass(ocls) && !EqualsNoCase(ocls, L"Windows.UI.Core.CoreWindow") &&
                !IsXamlPopupHostClass(ocls)) {
                ownerAnchor = top;      // 不 break：继续往上走，最后留下最外层那扇
            }
            up = GetWindow(top, GW_OWNER);
        }
        if (up && hops >= kMaxOwnerHops) {
            Logf(L"[window] owner chain truncated hwnd=%p hops=%d -> %s", hwnd, hops,
                 ownerAnchor ? L"popup" : L"main");
        }
        if (!dialogish && ownerAnchor) {   // 真对话框通常比父窗小；主窗被小 splash 拥有时反过来
            RECT af{}, sf{};
            if (GetFrameRect(ownerAnchor, &af) && GetFrameRect(hwnd, &sf)) {
                const long long aarea = static_cast<long long>(af.right - af.left) * (af.bottom - af.top);
                const long long sarea = static_cast<long long>(sf.right - sf.left) * (sf.bottom - sf.top);
                if (aarea > 0 && sarea > 0 && sarea < aarea) dialogish = true;
            }
        }
        if (ownerAnchor && !dialogish) {
            Logf(L"[window] owned, no dialog evidence -> keep main hwnd=%p class=%ls anchor=%p", hwnd, cls, ownerAnchor);
            ownerAnchor = nullptr;
        }
        if (ownerAnchor) {
            Logf(L"[window] dialog -> popup hwnd=%p class=%ls ex=0x%llX anchor=%p", hwnd, cls,
                 static_cast<unsigned long long>(hex), ownerAnchor);
        }
    }

    // 普通主窗口路径：非工具窗 + 有标题 + 不是系统浮层/XAML 弹层宿主 + 不是对话框
    if (!tool && !systemOverlay && !xamlHost && titleLen > 0 && !ownerAnchor) {
        TraceDecision(ctx, L"main-card", hwnd);
        ClassifyAndPushMain(ctx, hwnd, std::move(title));
        return TRUE;
    }

    // ---------------- 弹层 / 悬浮窗路径（必须先于主窗口判定） ----------------
    if (IsIconic(hwnd)) return TRUE;
    if (!systemOverlay && !xamlHost && IsJunkPopupClass(cls)) return TRUE;

    RECT frame{};
    if (!GetFrameRect(hwnd, &frame)) return TRUE;
    const int fw = frame.right - frame.left;
    const int fh = frame.bottom - frame.top;
    if (fw < 16 || fh < 12) return TRUE;
    if (!Intersects(frame, ctx.primary)) return TRUE;

    // 系统浮层（Win+V 剪贴板 / 输入体验 / 音量面板等）先于面积阈值判定。
    //
    // 实测（2026-12-28）：TextInputHost.exe 的 Windows.UI.Core.CoreWindow 是**全屏**宿主
    //   1920x1080 @ (0,0)，剪贴板面板是它用 DirectComposition 画在里面的，不是独立顶层窗。
    // 若把面积阈值放在前面，这个全屏宿主会被当成"通知中心级别的大面板"直接拒掉，
    // 剪贴板就永远进不了场景（日志里 system overlay 一次都没出现过）。
    if (systemOverlay) {
        // 无 owner 的系统浮层：挂到当前焦点卡（由 SceneGraph 根据 RayTarget/悬停/前台决定锚点）
        const wchar_t* fallback = (procBase == L"textinputhost.exe") ? L"剪贴板" : L"系统面板";
        std::wstring t = title.empty() ? std::wstring(fallback) : title;
        Logf(L"[window] system overlay hwnd=%p class=%ls proc=%ls \"%ls\" rect=(%ld,%ld)-(%ld,%ld)",
             hwnd, cls, procBase.c_str(), t.c_str(), frame.left, frame.top, frame.right, frame.bottom);
        TraceDecision(ctx, L"skip-overlay", hwnd);
        PushPopup(ctx, hwnd, frame, std::move(t), nullptr, true);
        return TRUE;
    }

    const HWND directOwner = GetWindow(hwnd, GW_OWNER);
    const bool isClassicMenu = EqualsNoCase(cls, L"#32768");
    // XAML 宿主即使无 owner（Win11 右键菜单常见）也必须走弹层路径，后续按焦点卡做窗口相对定位。
    if (!tool && !directOwner && !isClassicMenu && !xamlHost) return TRUE;   // 其它无 owner 的普通顶层窗交给主路径/忽略

    // 对话框内部的辅助条（文件对话框里那条窄工具条）：无标题、自己还有 owner（即 owner 本身也是被拥有的弹窗）。
    // 画出来看不清也点不了，只是噪音。判据用 owner 链而不是宽高——按尺寸过滤换个 DPI 就失效。
    if (!systemOverlay && !isClassicMenu && !xamlHost && title.empty() && directOwner &&
        GetWindow(directOwner, GW_OWNER)) {
        Logf(L"[window] skip dialog helper hwnd=%p class=%ls owner=%p (无标题且挂在弹窗上)", hwnd, cls, directOwner);
        return TRUE;
    }

    HWND parent = nullptr;
    const HWND root = GetAncestor(hwnd, GA_ROOTOWNER);
    if (root && root != hwnd && root != ctx.shell) {
        // 有 owner：要求最终 root owner 看起来像一扇正常应用主窗（可见、非工具窗、有标题、不在排除类）
        //
        // Win11 XAML 弹层实测（2026-12-28）：右键菜单的真实宿主是
        //   Microsoft.UI.Content.PopupWindowSiteBridge（explorer.exe，标题“主机弹出窗口”），
        //   它的 GW_OWNER / GA_ROOTOWNER 都是 XamlExplorerHostIslandWindow_WASDK —— 一个
        //   WS_EX_TOOLWINDOW、无标题的 XAML 岛宿主。按老规则（root 必须是有标题的正常主窗）
        //   它会被整条拒掉，弹层只能退回主卡路径。
        // 因此：root 若是 XAML 弹层宿主，则沿 owner 链继续上溯，找真正的应用主窗；
        // 找不到就按“无 owner 弹层”处理（挂焦点卡 + 屏幕相对定位）。
        wchar_t rootCls[160] = {};
        const bool rootIsXamlHost = GetClassNameW(root, rootCls, _countof(rootCls)) &&
                                    IsXamlPopupHostClass(rootCls);
        if (rootIsXamlHost) {
            // 同一 XAML 宿主派生的多个顶层窗口属于同一个菜单组（主菜单 + "更多选项"条），
            // 用宿主本身当组键，SceneGraph 据此只保留组内面积最大的那个。
            const HWND groupKey = root;
            // 沿链上溯到的候选（若仍是 XAML 宿主则继续上溯），找到应用主窗就用它当锚点
            HWND up = GetWindow(root, GW_OWNER);
            while (up) {
                wchar_t ucls[160] = {};
                if (!GetClassNameW(up, ucls, _countof(ucls))) break;
                if (IsXamlPopupHostClass(ucls)) { up = GetWindow(up, GW_OWNER); continue; }
                const LONG_PTR ex = GetWindowLongPtrW(up, GWL_EXSTYLE);
                if (IsWindowVisible(up) && !(ex & WS_EX_TOOLWINDOW) && GetWindowTextLengthW(up) > 0 &&
                    !IsExcludedClass(ucls) && !EqualsNoCase(ucls, L"Windows.UI.Core.CoreWindow")) {
                    parent = up;
                    break;
                }
                up = GetWindow(up, GW_OWNER);
            }
            if (!parent) {
                // 找不到应用主窗：按无 owner 弹层处理（挂焦点卡），不能拒掉——右键菜单本身
                // 就是挂在桌面/explorer 上的，无应用主窗可依。
                parent = nullptr;
            }
            std::wstring t = title;
            if (t.empty()) t = (isClassicMenu || xamlHost) ? L"菜单" : L"悬浮窗";
            TraceDecision(ctx, L"popup", hwnd);
            PushPopup(ctx, hwnd, frame, std::move(t), parent, false, groupKey);
            return TRUE;
        } else {
            if (!IsWindowVisible(root)) return TRUE;
            wchar_t rcls[160] = {};
            if (!GetClassNameW(root, rcls, _countof(rcls))) return TRUE;
            if (EqualsNoCase(rcls, L"Windows.UI.Core.CoreWindow") || IsExcludedClass(rcls)) return TRUE;
            const LONG_PTR rex = GetWindowLongPtrW(root, GWL_EXSTYLE);
            if (rex & WS_EX_TOOLWINDOW) return TRUE;
            if (GetWindowTextLengthW(root) <= 0) return TRUE;
            parent = root;
        }
    } else if (ownerAnchor) {
        // GA_ROOTOWNER 不可用时（本例：带 WS_EX_APPWINDOW 的 WinForms 模态弹窗）改用
        // GW_OWNER 链上溯到的那扇应用主窗做锚点，弹层挂它头上，不占墙格。
        parent = ownerAnchor;
    } else if (isClassicMenu || xamlHost) {
        parent = nullptr;   // 无 owner 的传统菜单/XAML 弹层：挂到焦点卡，但按窗口坐标相对定位
    } else {
        return TRUE;        // 无 owner 的工具窗/托盘隐藏窗等不抓
    }    std::wstring t = title;
    if (t.empty()) t = (isClassicMenu || xamlHost) ? L"菜单" : L"悬浮窗";
    if (parent) Logf(L"[window] popup hwnd=%p \"%ls\" parent=%p", hwnd, t.c_str(), parent);
    TraceDecision(ctx, L"popup", hwnd);
    PushPopup(ctx, hwnd, frame, std::move(t), parent, false);
    return TRUE;
}

}  // namespace

// 必须定义在匿名 namespace 之外：main.cpp 的 DeskConceal / DeskReveal 要用它。
void SetHiddenRect(HWND hwnd, const RECT* rc) {
    std::lock_guard<std::mutex> lk(g_hiddenRectMtx);
    if (!rc) g_hiddenRects.erase(hwnd);
    else g_hiddenRects[hwnd] = *rc;
}

bool GetHiddenRect(HWND hwnd, RECT* out) {
    std::lock_guard<std::mutex> lk(g_hiddenRectMtx);
    const auto it = g_hiddenRects.find(hwnd);
    if (it == g_hiddenRects.end()) return false;
    if (out) *out = it->second;
    return true;
}

std::vector<WindowInfo> WindowWatcher::Snapshot() const {
    EnumCtx ctx;
    menuOwnerRoot_ = nullptr;          // 每帧重置：只有这一帧还在的菜单才亮卡
    ctx.menuOwner = &menuOwnerRoot_;
    ctx.shell = shell_;
    ctx.pid = GetCurrentProcessId();
    POINT origin{0, 0};
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY), &mi)) {
        ctx.primary = mi.rcMonitor;
    } else {
        ctx.primary = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }
    ctx.foreground = GetForegroundWindow();
    QUERY_USER_NOTIFICATION_STATE state = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&state))) {
        ctx.d3dFullscreenNow = (state == QUNS_RUNNING_D3D_FULL_SCREEN);
    }

    std::vector<WindowInfo> out;
    ctx.out = &out;
    ctx.w = this;
    EnumWindows(&EnumProc, reinterpret_cast<LPARAM>(&ctx));

    // 同组过滤：Win11 XAML 菜单会开多个顶层窗口（主菜单 + "更多选项"条），同属一个 groupKey。
    // 只保留组内面积最大的那个，其余附属窗口整个丢掉——场景（SceneGraph）和抓帧（CapturePool）
    // 共用这份列表，在这里过滤保证两边一致，附属窗口不会白建 WGC 会话。
    {
        std::unordered_map<HWND, const WindowInfo*> groupPrimary;
        auto areaOf = [](const WindowInfo& w) -> long long {
            return static_cast<long long>(w.frame.right - w.frame.left) * (w.frame.bottom - w.frame.top);
        };
        for (const auto& w : out) {
            if (!w.isPopup) continue;
            HWND key = w.groupKey ? w.groupKey : w.hwnd;
            auto it = groupPrimary.find(key);
            if (it == groupPrimary.end()) groupPrimary.emplace(key, &w);
            else if (areaOf(w) > areaOf(*it->second)) it->second = &w;
        }
        std::unordered_set<HWND> keep;
        for (const auto& kv : groupPrimary) keep.insert(kv.second->hwnd);

        std::vector<WindowInfo> filtered;
        filtered.reserve(out.size());
        for (auto& w : out) {
            if (w.isPopup && !keep.count(w.hwnd)) {
                Logf(L"[window] drop popup companion hwnd=%p group=%p (%dx%d)", w.hwnd,
                     w.groupKey ? w.groupKey : w.hwnd,
                     w.frame.right - w.frame.left, w.frame.bottom - w.frame.top);
                continue;
            }
            filtered.push_back(std::move(w));
        }
        out.swap(filtered);
    }
    return out;
}

namespace {

uint64_t NowEpochMs() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    const uint64_t ticks = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    return ticks / 10000ULL - 11644473600000ULL;   // FILETIME(1601) -> Unix 毫秒
}

std::string JsonEscapeW(const wchar_t* s) {
    std::string out;
    out.reserve(64);
    for (const wchar_t* p = s; p && *p; ++p) {
        const wchar_t c = *p;
        if (c == L'"' || c == L'\\') { out.push_back('\\'); out.push_back(static_cast<char>(c)); }
        else if (c < 0x20) { out += "?"; }
        else if (c < 0x80) { out.push_back(static_cast<char>(c)); }
        else { out += "?"; }   // 类名是 ASCII，非 ASCII 极少，不折腾宽字符转义
    }
    return out;
}

std::string HexPtr(uintptr_t v) {
    char b[32];
    std::snprintf(b, sizeof(b), "0x%llX", static_cast<unsigned long long>(v));
    return std::string(b);
}

}  // namespace

void WindowWatcher::NoteFirstSeen(HWND hwnd) const {
    std::lock_guard<std::mutex> lk(traceMtx_);
    if (firstSeen_.size() > 4096) firstSeen_.clear();   // 长时间跑别无限涨
    firstSeen_.emplace(hwnd, GetTickCount64());
}

uint64_t WindowWatcher::AgeMs(HWND hwnd) const {
    std::lock_guard<std::mutex> lk(traceMtx_);
    auto it = firstSeen_.find(hwnd);
    if (it == firstSeen_.end()) return 0;               // 刚见到的窗：算"刚出现"
    return GetTickCount64() - it->second;
}

void WindowWatcher::TracePush(const wchar_t* decision, HWND hwnd, const wchar_t* cls, LONG_PTR ex,
                              HWND owner, DWORD tid, HWND menuOwner) const {
    std::lock_guard<std::mutex> lk(traceMtx_);
    const wchar_t*& last = lastDecision_[hwnd];
    if (last == decision) return;                        // 同一窗口、同一决策：不重复记，200 条留给真变化
    last = decision;
    if (lastDecision_.size() > 4096) lastDecision_.clear();

    EnumTraceEntry e;
    e.ts = NowEpochMs();
    e.hwnd = hwnd;
    if (cls) {
        wcsncpy_s(e.cls, cls, _TRUNCATE);
    }
    e.ex = ex;
    e.owner = owner;
    e.tid = tid;
    e.menuOwner = menuOwner;
    e.decision = decision;
    trace_.push_back(e);
    while (trace_.size() > 200) trace_.pop_front();
}

void WindowWatcher::TraceClear() const {
    std::lock_guard<std::mutex> lk(traceMtx_);
    trace_.clear();
    lastDecision_.clear();
}

std::string WindowWatcher::TraceJson() const {
    std::lock_guard<std::mutex> lk(traceMtx_);
    std::string j = "{\"ok\":true,\"count\":" + std::to_string(trace_.size()) + ",\"entries\":[";
    bool first = true;
    for (const auto& e : trace_) {
        if (!first) j += ",";
        first = false;
        j += "{\"ts\":" + std::to_string(e.ts) +
             ",\"hwnd\":\"" + HexPtr(reinterpret_cast<uintptr_t>(e.hwnd)) + "\"" +
             ",\"class\":\"" + JsonEscapeW(e.cls) + "\"" +
             ",\"ex\":\"" + HexPtr(static_cast<uintptr_t>(e.ex)) + "\"" +
             ",\"owner\":\"" + HexPtr(reinterpret_cast<uintptr_t>(e.owner)) + "\"" +
             ",\"tid\":" + std::to_string(e.tid) +
             ",\"menuOwner\":\"" + HexPtr(reinterpret_cast<uintptr_t>(e.menuOwner)) + "\"" +
             ",\"decision\":\"" + JsonEscapeW(e.decision) + "\"}";
    }
    j += "]}";
    return j;
}

}  // namespace ps