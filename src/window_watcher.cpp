#include "window_watcher.h"

#include <dwmapi.h>
#include <shellapi.h>

#include "common.h"

namespace ps {

const wchar_t* WindowKindName(WindowKind k) {
    switch (k) {
    case WindowKind::Normal:              return L"Normal";
    case WindowKind::Minimized:           return L"Minimized";
    case WindowKind::ExclusiveFullscreen: return L"ExclusiveFullscreen";
    case WindowKind::Protected:           return L"Protected";
    case WindowKind::Unsupported:         return L"Unsupported";
    }
    return L"?";
}

namespace {

const wchar_t* const kExcludedClasses[] = {
    L"Progman",
    L"WorkerW",
    L"Shell_TrayWnd",
    L"Shell_SecondaryTrayWnd",
    L"Windows.UI.Core.CoreWindow",
    L"MultitaskingViewFrame",
    L"ForegroundStaging",
    L"ApplicationManager_DesktopShellWindow",
    L"EdgeUiInputTopWndClass",
};

bool IsExcludedClass(HWND hwnd) {
    wchar_t cls[128] = {};
    if (!GetClassNameW(hwnd, cls, _countof(cls))) return true;
    for (const auto* name : kExcludedClasses) {
        if (wcscmp(cls, name) == 0) return true;
    }
    return false;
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

void ClassifyAndPush(EnumCtx& ctx, HWND hwnd) {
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

    int titleLen = GetWindowTextLengthW(hwnd);
    if (titleLen <= 0) return;
    std::wstring title(static_cast<size_t>(titleLen) + 1, L'\0');
    int got = GetWindowTextW(hwnd, title.data(), titleLen + 1);
    title.resize(static_cast<size_t>(got > 0 ? got : 0));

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
    wi.title = std::move(title);
    wi.frame = frame;
    wi.kind = kind;
    wi.capturable = (kind == WindowKind::Normal);
    ctx.out->push_back(std::move(wi));
}

BOOL CALLBACK EnumProc(HWND hwnd, LPARAM lp) {
    auto& ctx = *reinterpret_cast<EnumCtx*>(lp);
    if (hwnd == ctx.shell) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == ctx.pid) return TRUE;

    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (ex & WS_EX_TOOLWINDOW) return TRUE;

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0)
        return TRUE;

    if (IsExcludedClass(hwnd)) return TRUE;

    ClassifyAndPush(ctx, hwnd);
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