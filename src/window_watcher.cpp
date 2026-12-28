#include "window_watcher.h"

#include <dwmapi.h>
#include <shellapi.h>

#include <algorithm>
#include <cwctype>

#include "common.h"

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

// 不作为悬浮小卡捕获的噪声弹层（提示气泡、IME 候选/UI、阴影、开始菜单输入岛等）。
const wchar_t* const kJunkPopupClasses[] = {
    L"tooltips_class32",
    L"SysShadow",
    L"IME",
    L"MSCTFIME UI",
    L"Default IME",
    L"XamlExplorerHostIslandWindow",
    L"Xaml_WindowedPopupClass",
    L"Windows.UI.Composition.DesktopWindowContentBridge",
};

bool EqualsNoCase(const wchar_t* a, const wchar_t* b) {
    return _wcsicmp(a, b) == 0;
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
    std::vector<WindowInfo>* out = nullptr;
};

bool Intersects(const RECT& a, const RECT& b) {
    return a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
}

void ClassifyAndPushMain(EnumCtx& ctx, HWND hwnd, const std::wstring& title) {
    // 最小化的窗口不参与采帧（没有 DWM 表面），但仍算一个窗口：卡片上给灰色占位，
    // 悬停/点击/Enter 会 SW_RESTORE 还原它。最小化时 GetWindowRect 是 -32000 的图标位置，
    // 所以位置取 GetWindowPlacement 的 rcNormalPosition（还原后的矩形），否则会被“不在主屏”误杀。
    const bool iconic = IsIconic(hwnd) != FALSE;
    RECT frame{};
    if (iconic) {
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
    ctx.out->push_back(std::move(wi));
}

void PushPopup(EnumCtx& ctx, HWND hwnd, const RECT& frame, std::wstring title, HWND parent,
               bool systemOverlay) {
    WindowInfo wi;
    wi.hwnd = hwnd;
    wi.title = std::move(title);
    wi.frame = frame;
    wi.kind = WindowKind::Popup;
    wi.capturable = true;
    wi.isPopup = true;
    wi.parentHwnd = parent;
    wi.systemOverlay = systemOverlay;
    ctx.out->push_back(std::move(wi));
}

BOOL CALLBACK EnumProc(HWND hwnd, LPARAM lp) {
    auto& ctx = *reinterpret_cast<EnumCtx*>(lp);
    if (hwnd == ctx.shell) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == ctx.pid) return TRUE;

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0)
        return TRUE;

    wchar_t cls[128] = {};
    if (!GetClassNameW(hwnd, cls, _countof(cls))) return TRUE;

    std::wstring procBase;
    GetProcessBaseName(pid, procBase);
    const bool coreWindow = EqualsNoCase(cls, L"Windows.UI.Core.CoreWindow");
    const bool systemOverlay = coreWindow && IsSystemOverlayProcess(procBase);
    if (coreWindow && !systemOverlay) return TRUE;   // 开始菜单/搜索/其他 CoreWindow 仍不抓
    if (IsExcludedClass(cls)) return TRUE;

    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    const bool tool = (ex & WS_EX_TOOLWINDOW) != 0;

    const int titleLen = GetWindowTextLengthW(hwnd);
    std::wstring title;
    if (titleLen > 0) {
        title.resize(static_cast<size_t>(titleLen) + 1, L'\0');
        const int got = GetWindowTextW(hwnd, title.data(), titleLen + 1);
        title.resize(static_cast<size_t>(got > 0 ? got : 0));
    }

    const long long screenW = static_cast<long long>(ctx.primary.right - ctx.primary.left);
    const long long screenH = static_cast<long long>(ctx.primary.bottom - ctx.primary.top);
    const long long screenArea = screenW > 0 && screenH > 0 ? screenW * screenH : 1;

    // 普通主窗口路径：非工具窗 + 有标题（保持原有行为）
    if (!tool && !systemOverlay && titleLen > 0) {
        ClassifyAndPushMain(ctx, hwnd, std::move(title));
        return TRUE;
    }

    // ---------------- 弹层 / 悬浮窗路径 ----------------
    if (IsIconic(hwnd)) return TRUE;
    if (!systemOverlay && IsJunkPopupClass(cls)) return TRUE;

    RECT frame{};
    if (!GetFrameRect(hwnd, &frame)) return TRUE;
    const int fw = frame.right - frame.left;
    const int fh = frame.bottom - frame.top;
    if (fw < 16 || fh < 12) return TRUE;
    if (!Intersects(frame, ctx.primary)) return TRUE;
    const long long area = static_cast<long long>(fw) * fh;
    // 全屏/半屏级的大浮层不当小卡（通知中心等大面板）；小浮窗/菜单/剪贴板都远小于该阈值
    if (area > screenArea * 60 / 100) return TRUE;

    if (systemOverlay) {
        // 无 owner 的系统浮层：挂到当前焦点卡（由 SceneGraph 根据 RayTarget/悬停/前台决定锚点）
        const wchar_t* fallback = (procBase == L"textinputhost.exe") ? L"剪贴板" : L"系统面板";
        std::wstring t = title.empty() ? std::wstring(fallback) : title;
        Logf(L"[window] system overlay hwnd=%p class=%ls proc=%ls \"%ls\" rect=(%ld,%ld)-(%ld,%ld)",
             hwnd, cls, procBase.c_str(), t.c_str(), frame.left, frame.top, frame.right, frame.bottom);
        PushPopup(ctx, hwnd, frame, std::move(t), nullptr, true);
        return TRUE;
    }

    const HWND directOwner = GetWindow(hwnd, GW_OWNER);
    const bool isClassicMenu = EqualsNoCase(cls, L"#32768");
    if (!tool && !directOwner && !isClassicMenu) return TRUE;   // 其它无 owner 的普通顶层窗交给主路径/忽略

    HWND parent = nullptr;
    const HWND root = GetAncestor(hwnd, GA_ROOTOWNER);
    if (root && root != hwnd && root != ctx.shell) {
        // 有 owner：要求最终 root owner 看起来像一扇正常应用主窗（可见、非工具窗、有标题、不在排除类）
        if (!IsWindowVisible(root)) return TRUE;
        wchar_t rcls[128] = {};
        if (!GetClassNameW(root, rcls, _countof(rcls))) return TRUE;
        if (EqualsNoCase(rcls, L"Windows.UI.Core.CoreWindow") || IsExcludedClass(rcls)) return TRUE;
        const LONG_PTR rex = GetWindowLongPtrW(root, GWL_EXSTYLE);
        if (rex & WS_EX_TOOLWINDOW) return TRUE;
        if (GetWindowTextLengthW(root) <= 0) return TRUE;
        parent = root;
    } else if (isClassicMenu) {
        parent = nullptr;   // 无 owner 的传统菜单：按系统浮层处理，挂到焦点卡
    } else {
        return TRUE;        // 无 owner 的工具窗/托盘隐藏窗等不抓
    }

    std::wstring t = title;
    if (t.empty()) t = isClassicMenu ? L"菜单" : L"悬浮窗";
    PushPopup(ctx, hwnd, frame, std::move(t), parent, false);
    return TRUE;
}

}  // namespace

std::vector<WindowInfo> WindowWatcher::Snapshot() const {
    EnumCtx ctx;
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
    EnumWindows(&EnumProc, reinterpret_cast<LPARAM>(&ctx));
    return out;
}

}  // namespace ps