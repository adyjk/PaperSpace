#pragma once

#include <cstdint>
#include <string>

namespace ps {

constexpr uint8_t kBindingModCtrl = 1;
constexpr uint8_t kBindingModAlt = 2;
constexpr uint8_t kBindingModShift = 4;

// 一个操作键位：mods 为 Ctrl/Alt/Shift 组合，vk 为主键（0 表示只按修饰键本身，如默认的 Ctrl 上升 / Alt 下降）。
// kVkUnbound（0xFF）是"这个功能不绑任何键"的哨兵值：用不上的功能可以彻底解绑，不占任何按键。
constexpr uint32_t kVkUnbound = 0xFF;

struct KeyBinding {
    uint8_t mods = 0;
    uint32_t vk = 0;
};

inline bool IsUnbound(const KeyBinding& b) { return b.vk == kVkUnbound; }
inline KeyBinding UnboundBinding() { return KeyBinding{0, kVkUnbound}; }

// 用户可自定义项：设置页按“场景显示 / 操控手感 / 操作键位 / 窗口与桌面 / 布局与重置”分类。
// 改动即时生效并自动保存到 %LOCALAPPDATA%\PaperSpace\settings.ini。
struct UserSettings {
    // 场景显示
    bool showHint = true;          // 底部操作提示条
    bool showCrosshair = true;     // 3D 中心准星
    bool showRayBeam = true;       // 射线模式光束
    bool showHoverBorder = true;   // 悬停卡片蓝色描边
    // 截图键截什么（min 0 / max 3）：
    //   0 = 场景画面（默认）：3D 场景与射线指针模式都截 PaperSpace 的壳 backbuffer
    //   1 = 场景画面（旧版取值，读取时归一化为 0）
    //   2 = 目标窗口：仅射线指针模式且有聚焦目标时截该窗口原始分辨率，否则退回场景画面
    //   3 = 全屏桌面：真实桌面（排除 3D 壳），必须在设置里显式选择
    // 语义调整原因：旧版 0 是「全屏桌面」，用户在场景里按截图键会截到桌面（见 docs/reports 2026-12-29 报告）。
    int screenshotMode = 0;
    // 操控手感
    bool firstPerson = false;      // 第一人称（关闭 = 第三人称魔方主体）
    float mouseSensDeg = 0.06f;    // 度 / 物理像素
    float moveSpeed = 1.0f;        // m/s
    float rayPointerSpeed = 1.0f;  // 射线指针映射倍率：鼠标物理位移 → 虚拟光标位移（1.0 = 1:1）
    float rayPointerSmoothMs = 0.0f; // 射线指针映射平滑时间常数（毫秒）；0 = 关闭（最跟手）
    // 触控串流（Moonlight/Sunshine）适配：1 = 开启 RayPointer 相对注入增量。
    // 0 = 关闭（默认，现有行为完全不变）；设为 1 后，射线模式下额外采纳 WH_MOUSE_LL 里
    // LLMHF_INJECTED 的相对鼠标位移，不再 ClipCursor 真实光标，空白处注入左键=退出射线。
    // 设置键：[control] touch_mode=1。目前没有设置页入口，只能手改 settings.ini 后重启。
    int touchMode = 0;
    // 操作键位（六个方向 + 退出当前模式 + 截图，均支持修饰键组合）
    KeyBinding moveForward{0, 'W'};
    KeyBinding moveBack{0, 'S'};
    KeyBinding moveLeft{0, 'A'};
    KeyBinding moveRight{0, 'D'};
    KeyBinding moveUp{kBindingModCtrl, 0};     // 默认：按住 Ctrl
    KeyBinding moveDown{kBindingModAlt, 0};    // 默认：按住 Alt
    KeyBinding exitKey{0, 0x1B};               // 默认：Esc，退出射线/卡片指针模式回到 3D 场景
    KeyBinding screenshotKey{0, 0x7B};         // 默认：F12，截图（支持组合键）
    KeyBinding confineKey{0, 0x77};
    // 默认：F8，射线模式下切换“光标限制在当前选中窗口内”（再按解除）
    // 3D 场景快捷操作（同样支持组合键改绑）
    KeyBinding enterCardKey{0, 0x0D};          // 默认：Enter，对悬停卡片进入真实窗口操作
    KeyBinding resetLayoutKey{0, 'R'};          // 默认：R，重置卡片布局
    KeyBinding toggleViewKey{0, 'V'};           // 默认：V，切换第一/第三人称视角
    KeyBinding modelChatKey{0, 0x78};           // 默认：F9，唤出/收起「跟模型对话」输入框（可在设置里改绑）
    // 场景/桌面墙的"接管键"：按一下把系统光标交给 PaperSpace（3D/桌面墙里转头、点卡），
    // 再按一次或按退出键交还。桌面模式(--desk)下墙就是桌面本身，没有这个键就没法操作场景。
    KeyBinding sceneToggleKey{kBindingModCtrl | kBindingModAlt, 0x20};   // 默认：Ctrl+Alt+Space
    // 「回到场景」单向键：从桌面（壳隐藏 / 桌面墙未接管 / 正开着真实窗口）一键回到 3D 场景。
    // 与上面那个双向开关的区别：这个只进不退，连按几次也不会把你踢回桌面。
    KeyBinding enterSceneKey{kBindingModCtrl | kBindingModAlt, '1'};       // 默认：Ctrl+Alt+1
    // 「重新加载场景窗口」：重新枚举一遍桌面窗口，只把场景里还没有的窗口补成卡；
    // 用户已经摆好位置的卡一张都不动、不重排。
    KeyBinding reloadSceneKey{kBindingModCtrl | kBindingModAlt, '2'};      // 默认：Ctrl+Alt+2
    // 「收起墙（回裸桌面）」：把 3D 墙整个收掉直接露出真实桌面，再按一次放回来。
    // 多虚拟桌面时切到别的桌面会自动收（见 autoHideWallOffBirthDesktop），这个键管"我就在桌面 1 但想现在看裸桌面"。
    KeyBinding hideWallKey{kBindingModCtrl | kBindingModAlt, '4'};         // 默认：Ctrl+Alt+4
    // 窗口与桌面
    bool fixStrayTopmostOnDesktop = true;   // 回桌面时清理异常置顶窗口
    // 进墙后自检遮挡：屏幕接近全黑、但壳 backbuffer 有内容 → 判定被外部置顶浮层（NVIDIA Overlay 等）挡住，
    // 逐个试藏候选，藏完恢复则记账并在退出时还原。实测根因见 docs/reports 2026-12-30 黑屏报告。
    bool suppressOverlay = true;
    bool keepInTray = true;                 // 回到桌面后保留后台托盘（关闭则直接退出）
    // 浏览器窗口自动平铺（真实桌面，非场景内）：
    // Chromium 判定窗口被别的窗口完全遮住时会停止出帧（视频暂停、页面不刷新），
    // 场景卡片于是定格。进入/返回场景时自动把浏览器窗口铺成网格去遮挡。
    bool autoTileBrowsers = true;
    // 只抓/只平铺当前虚拟桌面的窗口（其它桌面的窗口用户看不见，抓进来只有冻帧卡）
    bool onlyCurrentDesktop = true;
    // 多虚拟桌面：切到"别的"桌面时自动把墙收起来（壳是 WS_EX_TOOLWINDOW，系统不会替我们 cloaking，
    // 不收就会在每张桌面都看得见墙）。关掉后只在按「收起墙」键时收。
    bool autoHideWallOffBirthDesktop = true;

    void ResetDefaults();
};

std::wstring UserSettingsPath();
bool LoadUserSettings(UserSettings& s);
bool SaveUserSettings(const UserSettings& s);

// 键位名称（显示用）与组合格式化：“Ctrl + W” / “Ctrl” / “Space”
std::wstring KeyName(uint32_t vk);
std::wstring FormatBinding(const KeyBinding& b);

// 判断当前按下的修饰键是否满足该键位；主键由调用方用 GetAsyncKeyState / KeyDown 检查。
// · 纯修饰键（vk==0）：修饰键必须精确匹配（Ctrl 不会被 Ctrl+Shift 触发）。
// · 普通键（mods==0）：允许额外按住 Shift（保留 Shift 加速，Shift+W 仍能前进）。
// · 组合键（mods!=0）：修饰键必须精确匹配。
bool BindingModsMatch(const KeyBinding& b, bool ctrlHeld, bool altHeld, bool shiftHeld);

}  // namespace ps
