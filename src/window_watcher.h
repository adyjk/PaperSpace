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
    Unsupported,         // 其它（无标题/工具窗/本进程等已被过滤，不进入列表）
};

const wchar_t* WindowKindName(WindowKind k);

struct WindowInfo {
    HWND         hwnd{};
    std::wstring title;
    RECT         frame{};           // 物理像素（PerMonitorV2）
    WindowKind   kind = WindowKind::Normal;
    bool         capturable = false; // kind == Normal
};

// 枚举桌面顶层窗口（Z 序）。过滤：不可见 / cloaked / 工具窗 / 无标题 / 0 尺寸 /
// 主显示器外 / 本进程 / 壳与任务栏类。
class WindowWatcher {
public:
    explicit WindowWatcher(HWND shellHwnd) : shell_(shellHwnd) {}
    std::vector<WindowInfo> Snapshot() const;

private:
    HWND shell_;
};

}  // namespace ps