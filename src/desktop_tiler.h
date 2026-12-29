#pragma once

#include <windows.h>

#include <atomic>
#include <string>

namespace ps {

// 是否只抓/只排「当前虚拟桌面」的窗口。
// 其它虚拟桌面的窗口在 DWM 里是 cloaked 的充其量抓到一张冻帧卡，而且用户看不见 → 默认过滤掉。
void SetOnlyCurrentDesktop(bool on);
bool GetOnlyCurrentDesktop();

// 当前窗口是否在用户正在用的那个虚拟桌面（非 Windows 虚拟桌面环境一律返回 true）。
bool IsWindowOnCurrentDesktop(HWND hwnd);

// 把窗口搬到「本进程当前所在的虚拟桌面」（也就是 PaperSpace 壳所在的桌面）。
// 用于把别的虚拟桌面上的浏览器收拢过来：别的桌面的窗口是 cloaked 的，WGC 抓不到活帧，
// Chromium 也会停渲染，卡片只能是冻帧。搬过来才可能真播。
// 已在本桌面时直接返回 true，不做任何移动。
bool MoveWindowToThisDesktop(HWND hwnd);

// 让 PaperSpace 壳跟随用户当前所在的虚拟桌面（切桌面后场景不会"消失"在旧桌面）。
// 已经在本桌面时返回 false（无需动作）。
bool FollowCurrentDesktop(HWND shellHwnd);

// 取「当前虚拟桌面」的 GUID（用桌面上的任意一个窗口反推）。失败返回 false。
bool GetCurrentDesktopId(GUID* out);

// 「浏览器窗口自动平铺」结果
struct TileReport {
    int found = 0;               // 识别到的浏览器顶层窗口数
    int moved = 0;               // 实际被挪动/改尺寸的窗口数
    int alreadyOk = 0;           // 已经在目标格子里的
    int collected = 0;           // 从其它虚拟桌面搬到本桌面的
    int skippedOtherDesktop = 0; // 其它虚拟桌面（未收拢时跳过）
    int skippedMinimized = 0;    // 最小化（不动它，避免抢用户状态）
    int skippedOffPrimary = 0;   // 不在主显示器上（多显示器时不动）
    int skippedProtected = 0;    // 禁止抓取（SetWindowDisplayAffinity）
    bool ok = false;
    std::wstring message;        // 给设置页 toast 的一句话
};

// 把浏览器（Chromium / Gecko 内核）的顶层窗口在「真实桌面主屏工作区」里按网格平铺，
// 目标是让这些窗口互不遮挡。
//
// 为什么必须这么做：Chromium 的 Native Window Occlusion 只看真实桌面的矩形与 Z 序，
// 不看 PaperSpace 场景里卡片前后关系。真实桌面上被别的窗口盖住的浏览器会把自己判成
// occluded → 停止合成（视频暂停、页面不出新帧）→ WGC 抓不到新帧 → 场景里的卡片定格。
// 实测（2026-12-29）：被盖住 ≥ ~95% 的窗口 frames 增量为 0，平铺后恢复。
//
// 只动浏览器进程的窗口；其它应用一律不碰。跨进程调用全部走 async 变体
// （SWP_ASYNCWINDOWPOS + ShowWindowAsync），避免像 12-29 AppHangXProcB1 那样把主线程挂死。
TileReport TileBrowserWindows(HWND shellHwnd, bool collectAcrossDesktops = true);

}  // namespace ps
