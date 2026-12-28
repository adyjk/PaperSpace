#pragma once

#include <windows.h>

#include <string>
#include <vector>

namespace ps {

enum class WindowKind {
    Normal,              // 普通可抓
    Minimized,           // 最小化：WGC 不出帧
    ExclusiveFullscreen, // 独占全屏 D3D：桌面合成器不合成
    Protected,           // SetWindowDisplayAffinity 禁止抓取
    Popup,               // 悬浮窗 / 右键菜单 / 剪贴板等：作为小卡浮在父卡或焦点卡前
    Unsupported,         // 其它（无标题/工具窗/本进程等已被过滤，不进入列表）
};

const wchar_t* WindowKindName(WindowKind k);

struct WindowInfo {
    HWND         hwnd{};
    std::wstring title;
    RECT         frame{};           // 物理像素（PerMonitorV2）
    WindowKind   kind = WindowKind::Normal;
    bool         capturable = false; // Normal / Popup 为 true
    bool         isPopup = false;    // 顶层弹层：不参与卡片墙排槽，浮在父卡/焦点卡前
    HWND         parentHwnd{};       // 有 owner 的弹层 = root owner 主窗口；空 = 无 owner 系统浮层，挂到当前焦点卡
    bool         systemOverlay = false; // 系统壳浮层（剪贴板 / 输入体验等），WGC 抓不到时显示占位标题
};

// 枚举桌面顶层窗口（Z 序）。基础过滤：不可见 / cloaked / 无标题 / 0 尺寸 / 主显示器外 / 本进程 / 壳与任务栏类。
// 另外把有 owner 的弹层（右键菜单 / 下拉 / 浮动工具面板）与无 owner 的系统浮层（Win+V 剪贴板等）
// 标成 isPopup，由 SceneGraph 作为前景浮层小卡挂到父卡或当前焦点卡上。
class WindowWatcher {
public:
    explicit WindowWatcher(HWND shellHwnd) : shell_(shellHwnd) {}
    std::vector<WindowInfo> Snapshot() const;

private:
    HWND shell_;
};

}  // namespace ps