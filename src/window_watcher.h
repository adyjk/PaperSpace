#pragma once

#include <windows.h>

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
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
    // 该窗口在「别的虚拟桌面」上：DWM 把它 cloaked 掉，WGC 拿不到活帧，
    // 只能用 PrintWindow 周期抓静态图（CapturePool 走 GDI 分支）。
    bool         otherDesktop = false;
    // 已被 --desk 隐形的窗口（移到屏幕外，或降级成最小化）。这类窗口 DWM 可能不再合成、
    // WGC 会停帧甚至清空 surface，所以 CapturePool 对它直接走 GDI 静态抓帧
    // （PrintWindow 实测对离屏窗口仍能拿到完整画面：mspaint 99.9%、Chromium 100%）。
    bool         concealed = false;
    HWND         parentHwnd{};       // 有 owner 的弹层 = root owner 主窗口；空 = 无 owner 系统浮层，挂到当前焦点卡
    // 同组标识：同一 owner 链（Win11 XAML 弹层宿主）派生出的多个顶层窗口属于"同一个菜单"，
    // 只保留面积最大的作为场景卡，其余是附属窗口（如"更多选项"条），否则场景里会出现两份菜单。
    HWND         groupKey{};          // = owner 链根（XAML 宿主）；无 owner 时 = hwnd 自身
    bool         systemOverlay = false; // 系统壳浮层（剪贴板 / 输入体验等），WGC 抓不到时显示占位标题
};

// 枚举桌面顶层窗口（Z 序）。基础过滤：不可见 / cloaked / 无标题 / 0 尺寸 / 主显示器外 / 本进程 / 壳与任务栏类。
// 另外把有 owner 的弹层（右键菜单 / 下拉 / 浮动工具面板）与无 owner 的系统浮层（Win+V 剪贴板等）
// 标成 isPopup，由 SceneGraph 作为前景浮层小卡挂到父卡或当前焦点卡上。
// 一次窗口枚举的决策记录，供 GET /debug/enum-trace 复盘真实场景（右键菜单到底是哪一类、
// 有 owner 没有、GetGUIThreadInfo 拿到的 hwndMenuOwner 是不是空、最后被分到哪一档）。
// 只在真实桌面操作时读，不参与任何渲染逻辑。
struct EnumTraceEntry {
    uint64_t       ts = 0;        // 采集时刻（Unix 毫秒）
    HWND           hwnd{};
    wchar_t        cls[64]{};
    LONG_PTR       ex = 0;
    HWND           owner{};       // GW_OWNER
    DWORD          tid = 0;       // 该窗口所属线程
    HWND           menuOwner{};   // GetGUIThreadInfo(tid).hwndMenuOwner（只有菜单决策才填）
    const wchar_t* decision = L"";// skip-menu / skip-overlay / main-card / popup / discard
};

// --desk 把窗口挪到屏幕外之后，GetWindowRect 只剩"屏幕外的那个矩形"，位置信息对卡片布局没有意义，
// 枚举时会被 Intersects(主屏) 当"不在主屏"整窗丢掉（卡片全没）。这里保留它被挪走之前的原始矩形，
// 枚举时优先顶替 frame。存在记录 = 该窗口当前被挪到屏幕外隐形中。
void SetHiddenRect(HWND hwnd, const RECT* rc);   // rc = nullptr 表示清除记录
bool GetHiddenRect(HWND hwnd, RECT* out);

class WindowWatcher {
public:
    explicit WindowWatcher(HWND shellHwnd) : shell_(shellHwnd) {}
    std::vector<WindowInfo> Snapshot() const;

    // 最近一次快照里"弹过右键菜单"的那扇应用主窗（经典菜单问 GetGUIThreadInfo 拿 hwndMenuOwner，
    // Win11 XAML 菜单沿 owner 链找应用主窗）。nullptr = 这一帧没有菜单。
    // 菜单本身不再进场景（真菜单在壳上面本来就看得见），场景只把这张卡亮一下。
    HWND MenuOwnerRoot() const { return menuOwnerRoot_; }

    // 最近 200 条枚举决策的 JSON 数组（渲染线程写、HTTP 线程读，内部加锁）。
    std::string TraceJson() const;
    void TraceClear() const;
    void TracePush(const wchar_t* decision, HWND hwnd, const wchar_t* cls, LONG_PTR ex, HWND owner,
                   DWORD tid, HWND menuOwner) const;
    // 首次见到该窗口的时刻 → 用来判断"刚出现 < 3s 的无标题无激活窗"（未知菜单类的启发式兜底）。
    uint64_t AgeMs(HWND hwnd) const;
    void NoteFirstSeen(HWND hwnd) const;

private:
    HWND shell_;
    mutable HWND menuOwnerRoot_ = nullptr;

    mutable std::mutex                         traceMtx_;
    mutable std::deque<EnumTraceEntry>         trace_;
    mutable std::unordered_map<HWND, uint64_t> firstSeen_;      // hwnd -> 首次被枚举到的时刻（uptime 毫秒）
    mutable std::unordered_map<HWND, const wchar_t*> lastDecision_;  // 同窗同决策不重复记，避免刷爆 200 条
};

}  // namespace ps