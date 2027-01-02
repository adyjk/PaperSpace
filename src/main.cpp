// PaperSpace Step 2.10: 3D 游戏式操控 + 场景内“卡片鼠标”模式
//   - 主体：一个可操作的“点” Player{pos, yaw, pitch}，第三称画成一个自动逐层扭动的 3 阶魔方
//   - 鼠标 = 转头（准星锁定）；方向键/WASD = 前后左右；Ctrl 上升 / Alt 下降；Shift ×3
//   - V = 切换第一/第三人称（第一人称不画魔方）
//   - 准星射线悬停卡片：放大 1.1× + 描边；左键按住 + 转头 = 以主体为原点拖着卡片绕自己转（卡片始终面向你）
//   - 左键单击可抓卡片 或 Enter：进入“场景内指针模式”——壳保持显示、鼠标释放为系统箭头，直接在 3D 卡片上
//     做桌面式鼠标操作（移动/左键点击/右键/拖拽/滚轮/键盘），事件按卡片 UV→客户区坐标 PostMessage 给真实窗口
//   - ESC 分段：指针模式 → 3D 准星 → 桌面逻辑（壳隐藏）→ 退出程序
//   - R：卡片回槽位；Ctrl+Alt+Space：显隐壳

#include <windows.h>
#include <shellapi.h>
#include <imm.h>
#include <shobjidl.h>
#include <propsys.h>
#include <propkey.h>
#include <propvarutil.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "capture_pool.h"
#include "common.h"
#include "crosshair_input.h"
#include "desktop_tiler.h"
#include "entity_bridge.h"
#include "entity_agent.h"
#include "interactor.h"
#include "model_adapter.h"
#include "renderer.h"
#include "scene_graph.h"
#include "screenshot.h"
#include "touch_ws.h"
#include "user_settings.h"
#include "window_watcher.h"

using namespace ps;
using namespace DirectX;
using DirectX::XMFLOAT3;
using DirectX::XMMATRIX;
using DirectX::XMVECTOR;

namespace {

constexpr wchar_t kClassName[]  = L"PaperSpaceShell";
constexpr UINT    kHotkeyToggle = 1;   // Ctrl+Alt+Space（接管/交还，双向）
constexpr UINT    kHotkeyEnterScene = 2;   // 回到场景（单向：只进不退）
constexpr UINT    kHotkeyReloadScene = 3;  // 重新加载场景窗口（只补未上墙的窗口）
constexpr UINT    kHotkeyHideWall = 4;     // 收起墙（回裸桌面）/放回来
constexpr UINT    kMsgShowShell = WM_APP + 1;   // 第二次启动 exe 时通知已在跑的实例把 3D 壳叫回来

constexpr float kDeg            = 3.14159265358979f / 180.0f;
constexpr float kBaseTanHalfX   = 0.50f;    // 4K 27" @ 0.60 m 的等效焦距（f = 3840 px）
constexpr float kMouseSensDeg   = 0.06f;    // 度 / 物理像素
constexpr float kPitchLimit     = 75.0f * kDeg;
constexpr float kMoveSpeed      = 1.00f;    // m/s
constexpr float kBoostMul       = 3.0f;     // Shift
constexpr float kDragThreshold  = 0.01f;    // 10 mm 以内算单击
constexpr float kHoverGrow      = 0.0f;     // 悬停不再放大：一碰边框卡片就长大，边框被顶开，指针永远够不着边缘
constexpr float kBorderGrow     = 0.035f;   // 描边外扩
constexpr float kMinCardScale   = 0.30f, kMaxCardScale = 6.0f;
constexpr float kMinTanHalfX    = 0.28f, kMaxTanHalfX  = 0.90f;
// /touch/* 射线模式合成鼠标事件的固定掩码：钩子用它识别“本程序自己发的事件”，
// 不把这些事件当成 Moonlight/触摸注入位移，也不重复计数/误触退出。
constexpr ULONG_PTR kTouchExtraInfo = static_cast<ULONG_PTR>(0x50530054);

// 第三人称相机：在主体后上方跟随
constexpr float kCamDist        = 0.90f;    // 相机在主体后方沿视线反方向 0.90 m
constexpr float kCamUp          = 0.10f;    // 再抬高 0.10 m
constexpr float kCubeSide       = 0.065f;   // 主体魔方：3x3x3，总边长 6.5 cm

// 初始位置：主体站在 (0, 0.42, 0)，相机在 z=-0.90、y=0.52，正对墙上第 0 行中心（y=0.52）
constexpr float kPlayerStartY   = 0.42f;

struct Player {
    XMFLOAT3 pos{0.0f, kPlayerStartY, 0.0f};
    float    yaw = 0.0f;      // 绕世界 Y，正 = 向右转
    float    pitch = 0.0f;    // 正 = 向上看
};

// 相机（由 Player 派生）
struct Camera {
    XMFLOAT3 pos{};
    float    yaw = 0.0f;
    float    pitch = 0.0f;
};

HWND           g_shell = nullptr;
Renderer       g_renderer;
CrosshairInput g_input;
SceneGraph     g_scene;
Interactor     g_interactor;   // 用户与模型共用同一套拾取/悬停/按下/拖动/松开逻辑
bool           g_running = true;
bool           g_shellShown = true;
bool           g_prevLButton = true;
bool           g_prevRButton = false;
bool           g_enterKey = false;
bool           g_resetKey = false;
bool           g_reloadSceneKey = false;   // 「重新加载场景窗口」按下边沿：下一拍快照强制补卡（不动已有卡）
// 新键位如果绑的是组合键，RegisterHotKey 抢下来（系统先吃掉，不会漏给前台窗口）；
// 绑成单键时注册不上，退回逐帧读键态。这两个标记记录注册结果。
bool           g_hotEnterSceneOk = false;
bool           g_hotReloadSceneOk = false;
bool           g_hotHideWallOk = false;
// 「收起墙」手动状态：在出生桌面上也想看裸桌面时按一下收起、再按放回。
// 与自动守卫互相独立：自动只在"离开出生桌面"时收，这个键在哪儿按都生效。
bool           g_manualHideWall = false;
bool           g_toggleView = false;
bool           g_firstPerson = false;   // false = 第三人称（默认）
bool           g_selfTest = false;      // --entity-selftest：固定初始相机/忽略输入，用于自动截图验收实体
bool           g_wallpaperMode = false; // --wallpaper：把壳挂到桌面背后的 WorkerW（可行性探针）
bool           g_wallpaperProgman = false; // --wallpaper-progman：挂 Progman 而不是 0x052C 生成的 WorkerW
bool           g_deskMode = false;         // --desk：墙纸层 + 真窗口隐形贴片（不挡桌面、不挡点击，仍在出帧）
bool           g_deskArmed = false;        // --desk：是否“接管”了墙（true 才抓光标/能转头点卡；默认 false = 鼠标完全归用户）
int            g_processExitCode = 0;      // 非 0 = 要求“退出并重建”（kDeskShellLostExit：壳被父窗销毁，等看门狗拉起新实例）
constexpr int  kDeskShellLostExit = 3;
int            g_wheelAccum = 0;
bool           g_appActive = false;      // 已把某个真实窗口叫到前台，正在用原版鼠标操作它

// 虚拟桌面归属：壳是 WS_EX_TOOLWINDOW 浮窗，天生"不属于任何虚拟桌面"，
// 系统不会在切桌面时 cloak 它 → 墙在所有桌面都可见、像切不出去。
// 所以启动时给壳钉一次"出生桌面"，之后固定不动（不再跟随）。
GUID           g_birthDesktop{};
bool           g_birthDesktopPinned = false;
int            g_birthDesktopTries = 0;
// 用户切到了别的虚拟桌面：壳（tool window）无法被系统 cloak，只能自己收起来。
// 这时一切"显示壳"的路径都要拒掉，否则热键/托盘会把墙又拉到别人的桌面上。
bool           g_offBirthDesktop = false;
bool           g_shellWantShown = true;   // 离开出生桌面时壳原本是否可见，回来时按原样恢复
bool           g_prevEscInApp = false;
bool           g_prevEscDesktop = false; // 桌面逻辑状态下 ESC 边沿（再按一次才退出程序）
ULONGLONG      g_suppressAltUntil = 0;   // BringShellFront 轻敲 Alt / 热键后 250ms 内屏蔽 Ctrl、Alt

// ---------------- 自检 B/C（ps-stability-2-selfcheck） ----------------
constexpr UINT kMsgTrayIcon = WM_APP + 2;
std::atomic<ULONGLONG> g_lastHeartbeatMs{0};
std::atomic<uint32_t>  g_frameNo{0};
std::atomic<int>       g_loopPhase{0};       // 0=init 1=input 2=snapshot 3=render 4=present 5=sleep
std::atomic<bool>      g_watchdogStop{false};
int                    g_testStallMs = 0;    // --selfcheck-stall-ms=N：启动 3 帧后注入一次卡死做红测
bool                   g_forceRedCard = false; // --selfcheck-red-card：A 自检故意绑 backdropPs_ 做红测
bool                   g_standalone = false;   // --selfcheck-standalone：绕过单实例并隐藏壳，仅跑自检不干扰现有实例
NOTIFYICONDATAW        g_tray{};
bool                   g_trayAdded = false;
std::atomic<unsigned long long> g_modeSeq{0};

const wchar_t* LoopPhaseName(int p) {
    switch (p) {
    case 0: return L"init"; case 1: return L"input"; case 2: return L"snapshot";
    case 3: return L"render"; case 4: return L"present"; case 5: return L"sleep";
    default: return L"unknown";
    }
}

// 场景内指针模式：壳保持显示，光标作为桌面指针直接落在卡片上，鼠标/键盘事件转发给卡片对应的真实窗口
enum class InputMode { Scene, CardPointer, RayPointer, Settings };
InputMode g_mode = InputMode::Scene;
UserSettings g_settings;
struct SettingsHit { RECT rc; int id; };
std::vector<SettingsHit> g_settingsHits;
int          g_settingsTab = 0;
int          g_settingsHover = -1;
int          g_settingsBuiltHover = -2;
bool         g_prevSettingsLButton = true;
bool         g_prevSettingsEsc = false;
std::wstring g_settingsToast;
ULONGLONG    g_settingsToastUntil = 0;
ID3D11ShaderResourceView* g_settingsSrv = nullptr;
bool         g_keyCaptureActive = false;
int          g_keyCaptureAction = -1;      // 0..5 = 前/后/左/右/上/下
bool         g_keyCapturePrev[256]{};      // 改绑录制时的上一帧按键状态
uint8_t      g_keyCaptureHeldMods = 0;     // 纯修饰键绑定用：记录按住过的修饰键
HWND      g_ptrDragHwnd = nullptr;   // 左键按下中的目标窗口（拖拽锁定）
HWND      g_ptrKeyHwnd = nullptr;    // 键盘转发目标（最近悬停/进入时的卡片窗口）
HWND      g_ptrTopHwnd = nullptr;    // 指针模式下临时浮到壳之上的真实窗口（让原生输入直达）
int       g_ptrLastX = -1, g_ptrLastY = -1;   // 最近一次发给目标窗口的客户区坐标
int       g_ptrDragOffX = 0, g_ptrDragOffY = 0;   // 锁定的子窗口客户区原点 相对 顶层客户区原点 的偏移
bool      g_ptrLeftDown = false;     // 指针模式下真实左键是否已按下（避免重复 SendInput）
bool      g_prevEscPtr = false;      // 指针模式下 ESC 边沿（壳不在前台时收不到 WM_KEYDOWN，改用轮询）

// ---------------- 射线指针模式（RayPointer：壳照常全屏显示但命中穿透，真实光标钉到壳后面的目标窗口） ----------------
HWND               g_rayTarget = nullptr;      // 被选中的真实窗口（已置前台，仍在置顶壳后面）
int                g_rayPx = 0, g_rayPy = 0;   // 虚拟光标像素（由平滑后的浮点位置取整）
float              g_rayPosX = 0.0f, g_rayPosY = 0.0f;     // 平滑后的虚拟光标精确位置
float              g_rayTargetX = 0.0f, g_rayTargetY = 0.0f; // 未平滑的目标位置（物理位移 × 映射速度累加）
int                g_rayClientX = 0, g_rayClientY = 0;   // 目标窗口客户区像素坐标（真实输入落点/可见光标位置唯一来源）
bool               g_rayCursorValid = false;
float              g_rayCursorNdcX = 0.0f, g_rayCursorNdcY = 0.0f;
std::atomic<long>  g_rawDx{0};
std::atomic<long>  g_rawDy{0};
std::atomic<bool>  g_rayEsc{false};            // 低级键盘钩子：退出组合键被吞掉并置位 → 退出射线模式
std::atomic<uint32_t> g_rayExitDownVk{0};      // 已吞掉 keydown 的退出键主键，keyup 时一并吞掉
std::atomic<bool>  g_rayShot{false};           // 低级键盘钩子：截图键被吞掉并置位 → 截当前目标窗口
std::atomic<uint32_t> g_rayShotDownVk{0};      // 已吞掉 keydown 的截图键主键，keyup 时一并吞掉
bool               g_rayShotDown = false;      // 防止截图键长按重复触发截图
std::atomic<bool>  g_rayConfine{false};          // 低级键盘钩子：光标限窗键被吞掉并置位 → 切换限窗开关
std::atomic<uint32_t> g_rayConfineDownVk{0};     // 已吞掉 keydown 的限窗键主键，keyup 时一并吞掉
bool               g_rayConfineDown = false;     // 防止限窗键长按重复切换
bool               g_rayConfineOn = false;       // 射线模式下是否把虚拟光标限制在选中的窗口内
HWND               g_rayConfineHwnd = nullptr;   // 光标被限制在其中的卡片窗口
HWND               g_raySelectedHwnd = nullptr;  // 进入射线模式时选中的卡片窗口
HWND               g_rayLastHitHwnd = nullptr;   // 最近一次虚拟光标命中的可抓卡片窗口
bool               g_prevScreenshotKey = false; // 场景模式截图键边沿检测
HHOOK              g_rayKbHook = nullptr;
HHOOK              g_rayMouseHook = nullptr;   // 低级鼠标钩子：虚拟光标在空白区时吞掉点击，避免误点到上一个目标窗口
std::atomic<bool>  g_rayOnCard{false};         // 当前虚拟光标是否落在某个可抓帧卡片上（真实点击应送达）
// ---------------- 触控串流（touch_mode=1）RayPointer 注入适配 ----------------
// Moonlight/Sunshine 用 SendInput 注入相对鼠标位移，不保证进 WM_INPUT（RawInput）。
// 这里在已有的 WH_MOUSE_LL 钩子里取 LLMHF_INJECTED 的 MSLLHOOKSTRUCT.pt 增量，单独累加，
// 每帧与 RawInput 的物理位移合并。物理鼠标/本程序 SetCursorPos 产生的移动不是注入事件，
// 只更新基线 pt、不产生增量，因此不会形成“钉光标 → 又当成触摸位移”的反馈环。
std::atomic<long>  g_touchDx{0};
std::atomic<long>  g_touchDy{0};
std::atomic<uint32_t> g_touchInjectedEvents{0};  // 注入鼠标事件总数（诊断）
std::atomic<uint32_t> g_touchHookCalls{0};       // 低级鼠标钩子 HC_ACTION 调用总数（诊断）
std::atomic<uint32_t> g_touchInjectedLmbDowns{0};
std::atomic<uint32_t> g_touchInjectedLmbUps{0};
long               g_touchBaseX = 0, g_touchBaseY = 0;   // 上次“已知光标位置”（钩子与帧循环同一线程）
bool               g_touchBaseValid = false;
bool               g_touchSwallowLmbUp = false;   // 空白注入左键触发了退出：配对吞掉这次 up
ULONGLONG          g_touchMoveLogTick = 0;        // [touch] 注入移动日志限频
long               g_touchMoveLogAccDx = 0, g_touchMoveLogAccDy = 0;
int                g_touchMoveLogCount = 0;
ULONGLONG          g_touchSourceLogTick = 0;      // 每帧位移来源日志限频
int                g_touchSourceLogSkipped = 0;
uint32_t           g_prevTouchInjLmbDowns = 0;
uint32_t           g_prevTouchInjLmbUps = 0;
// 本程序 /touch/button 自己用 SendInput 发的左键事件（带 kTouchExtraInfo）：钩子不计数，
// 但帧循环仍要把它们和 Moonlight 注入区分开，日志上不误报成 physical。
std::atomic<uint32_t> g_touchSynthLmbDowns{0};
std::atomic<uint32_t> g_touchSynthLmbUps{0};
uint32_t           g_prevTouchSynthLmbDowns = 0;
uint32_t           g_prevTouchSynthLmbUps = 0;
// ---------------- /touch/* 命令队列（渲染线程独占，HTTP 线程只经 EntityBridge 队列入队） ----------------
std::deque<TouchCommand> g_touchPending;       // 已从桥接队列取出、等待本帧/后续帧执行的命令
bool               g_touchRayButtonPending = false;   // 射线按键：已设目标，等本帧 Pick/钉光标后发送
TouchCommand       g_touchRayButton;
bool               g_touchMoveActive = false;   // /touch/move 限时摇杆
float              g_touchMoveForward = 0.0f, g_touchMoveRight = 0.0f, g_touchMoveUp = 0.0f;
ULONGLONG          g_touchMoveUntil = 0;
ULONGLONG          g_touchCmdMoveLogTick = 0;
int                g_touchCmdMoveLogSkipped = 0;
ULONGLONG          g_touchLookLogTick = 0;
float              g_touchLookLogAccDx = 0.0f, g_touchLookLogAccDy = 0.0f;
int                g_touchLookLogCount = 0;
ULONGLONG          g_touchPointerLogTick = 0;
int                g_touchPointerLogSkipped = 0;
bool               g_touchHeldDown[3] = {false, false, false};   // /touch/button 合成的按下中左/右/中键
bool TouchSendButton(TouchButton button, bool down);
void TouchReleaseHeldButtons();
bool               g_rayBlanked = false;       // 已用 SetSystemCursor 把系统光标全局换空白
bool               g_rayHasHit = false;        // 上一帧射线是否落在目标卡片上
HWND               g_rayLastFg = nullptr;      // 本帧之前记录的射线模式前台窗口（每次进入/退出重置，避免残留导致壳不再置顶）
std::unordered_map<HWND, bool> g_rayOrigTopmost;   // 本次射线会话中碰过的窗口：进入前的真实置顶状态
HWND               g_rayFocusHwnd = nullptr;   // 当前通过 AttachThreadInput 附着并持有键盘焦点的目标窗口
DWORD              g_rayFocusTid = 0;          // 当前附着的目标线程 ID（退出/切目标时解除附着）
XMFLOAT3           g_rayDrawA{}, g_rayDrawB{};
bool               g_rayDrawValid = false;
std::wstring       g_rayTest;                  // --ray-test=<标题子串>：启动后自动对该卡片进入射线模式（验收用）
bool               g_rayTestDone = false;
ULONGLONG          g_startTick = 0;

// 真实鼠标事件（SendInput）：Chromium/WebView2 对 PostMessage 合成鼠标做真实输入校验，
// 合成消息会被忽略；指针模式下目标窗口浮在壳之上，原生鼠标直达，只需补真实按键注入。
void SendRealMouse(DWORD flags, DWORD data = 0) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = flags;
    in.mi.mouseData = data;
    SendInput(1, &in, sizeof(INPUT));
}

// ---------------- 模型实体（第二实体） ----------------
// 独立的第二主体：由本地/云端模型通过本机回环 HTTP（entity_bridge）驱动移动/指向卡片，
// 用户自己的 Player/鼠标/相机始终归用户，两者互不抢控制权。
// PaperSpace 只读渲染它，不接模型、不解析 DOM、不注入输入。
struct ModelEntity {
    XMFLOAT3    startPos{0.38f, 0.78f, 1.15f};   // 默认站在玩家右前上方、卡片墙前
    XMFLOAT3    pos{0.38f, 0.78f, 1.15f};
    XMFLOAT3    targetPos{0.38f, 0.78f, 1.15f};
    XMFLOAT3    moveFrom{0.38f, 0.78f, 1.15f};
    bool        moving = false;
    float       moveT = 0.0f;
    float       moveDur = 0.55f;
    EntityOwner owner = EntityOwner::Cloud;      // 与 8081 网页开关默认（不点亮=云端）一致
    EntityPhase phase = EntityPhase::Idle;
    HWND        focusHwnd = nullptr;
    int         focusIndex = -1;
    std::wstring focusTitle;
    uint64_t    seq = 1;
    float       animTime = 0.0f;
    XMFLOAT3    prevPos{0.38f, 0.78f, 1.15f};  // 上一渲染帧位置，用于无滑滚动
    XMFLOAT4    rollQuat{0.0f, 0.0f, 0.0f, 1.0f}; // 珠内星河累计滚动姿态（相机空间四元数）
};
ModelEntity   g_entity;
EntityBridge  g_entityBridge;
TouchWsBridge g_touchWs;                 // 手机手势语义 WebSocket（默认 127.0.0.1:8078/ws）
uint16_t      g_wsPort = 8078;           // --ws-port=（dev 实例避开 8078 冲突）

// 渲染线程持有的 WS 单指状态。WS 线程只入队；这里的 down/pressed/released 由每帧
// TouchWsPollFrame() 按序推进，再喂给 Interactor::Submit 的 User 通道（不新增 InputSource）。
struct TouchWsInputState {
    uint64_t conn = 0;
    uint32_t epoch = 0;
    bool     down = false;
    bool     pressed = false;
    bool     released = false;
    float    x = 0.5f;
    float    y = 0.5f;
};
TouchWsInputState g_wsTouch;

// 模型实体的操作意图：只描述“想指向/按住哪张卡”，真正的命中、hover、按下、拖动
// 全部交给 Interactor 用同一条 Pick/状态机完成。
struct ModelIntent {
    HWND      targetHwnd = nullptr;   // 意图目标（按 HWND 存，卡片增删/重排不漂移）
    float     u = 0.0f, v = 0.0f;     // 卡片内归一化偏移（-0.5..0.5）
    bool      pressed = false;        // 模型按键状态
    bool      prevDown = false;       // 上一帧按键状态（用于生成按下/抬起沿）
    bool      aimFrozen = false;      // 按下后冻结瞄准方向：平移实体 = 拖动卡片（与用户拖卡同一 Grab 逻辑）
    XMFLOAT3  aimWorld{};             // 未按下时的瞄准世界点
    XMFLOAT3  frozenDir{0.0f, 0.0f, 1.0f};   // 按下瞬间的指针射线方向
};
ModelIntent   g_modelIntent;

// ---------------- 实体决策槽（壳内的“谁在决策”） ----------------
// 上游 DecisionAdapter 只表达“想干什么”，下游 IntentQueue→闸门→Interactor→ApplyEntityCommand
// 决定“能不能干”。8077 命令流保持原样，槽位只是多了一个本地来源，两者共用同一执行出口。
ps::RuleAdapter   g_ruleAdapter;
ps::IntentQueue   g_intentQueue;
uint16_t          g_bridgePort = 8077;          // --bridge-port=（dev 实例用 8078，避开在跑的那份）
bool              g_agentEnabled = false;        // 决策槽是否接管实体
std::wstring      g_agentPendingTitle;           // --agent-drag="标题|u|v" 待场景就绪后生效
float             g_agentPendingU = 0.0f, g_agentPendingV = 0.0f;
int               g_agentDragOk = 0, g_agentDragBad = 0;
bool              g_agentAbortFlag = false;    // 驱动端 stop/reset 触发（第 4 种让位条件）
HWND              g_lastMenuOwner = nullptr;   // 上一帧弹过菜单的应用主窗（只在"新弹一次"时亮卡+说话）
int               g_agentDwellMs = 0;          // 到位后等多久再量（判别“卡还没收敛”还是“几何就不对”）
float             g_agentDragDur = 0.35f;      // 拖动那一段的 entity 位移时长（判别时序截断）
int               g_agentRepeatLeft = 0;       // 同一目标连拖几次（测 gain 收敛与 claim 归还）
std::vector<std::wstring> g_agentDragSeq;      // --agent-drag-seq="标题|u|v;标题|u|v"：连续拖不同卡（repeat 做不到跨卡）
int               g_testStateLogMs = 0;        // --state-log=<ms>：定期打 [state] 断言行，边界测试全靠它事后判据
bool              g_agentDragDirect = true;    // true=直设卡心（单写路径）；false=老射线推卡（对照开关）
std::wstring      g_agentGoalTitle;
float             g_agentGoalU = 0.0f, g_agentGoalV = 0.0f;

// ---------------- 模型 I/O 边界（S2：先把链路跑通，provider 后接） ----------------
// 当前只有空适配器：Submit 丢弃、Poll 恒空。状态机照旧由 rule 驱动，
// wake / infer/s / duty 三个计数在这里有数，换成 Ollama 实现类后调用代码一行不改。
std::unique_ptr<ps::ModelAdapter> g_modelAdapter;
ps::ModelStats    g_modelStatsPrev{};      // 上一统计窗口的快照（算 infer/s、duty 用）
int64_t           g_modelRatesT0 = 0;      // 上一窗口的起点 tick
uint64_t          g_modelWakes = 0;        // 业务层判定"该想一次"的次数
int64_t           g_modelLastWakeMs = 0;   // 上次醒来的 tick（≥500ms 冷却）
uint64_t          g_modelSeq = 0;          // 请求序号（对账用）

inline bool KeyDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
inline float Clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// 退出键/截图键使用“精确修饰键匹配”：默认单键不会被额外修饰键误触发，
// 组合键也只有在修饰键完全一致时才算按下。
bool ExactModsMatch(const ps::KeyBinding& b, bool ctrlHeld, bool altHeld, bool shiftHeld) {
    if (ps::IsUnbound(b)) return false;   // 解绑：任何修饰键组合都不算按下
    const unsigned cur = (ctrlHeld ? ps::kBindingModCtrl : 0u) |
                         (altHeld ? ps::kBindingModAlt : 0u) |
                         (shiftHeld ? ps::kBindingModShift : 0u);
    return b.vk != 0 && cur == b.mods;
}

bool KeyHeldExactAsync(const ps::KeyBinding& b) {
    if (b.vk == 0 || ps::IsUnbound(b)) return false;
    if (!ExactModsMatch(b, KeyDown(VK_CONTROL), KeyDown(VK_MENU), KeyDown(VK_SHIFT))) return false;
    return KeyDown(static_cast<int>(b.vk));
}

bool ExitKeyHeldAsync() {
    return KeyHeldExactAsync(g_settings.exitKey);
}

bool ScreenshotKeyHeldAsync() {
    return KeyHeldExactAsync(g_settings.screenshotKey);
}

bool SaveScreenshot(HWND owner, const std::wstring& prefix, const std::vector<uint8_t>& bgra, UINT w, UINT h) {
    if (!bgra.empty() && w > 0 && h > 0) {
        const std::wstring path = MakeScreenshotPath(prefix);
        const UINT pitch = w * 4;
        const bool saved = SaveBgraToPng(path, bgra.data(), w, h, pitch);
        const bool clip = CopyBgraToClipboard(owner, bgra.data(), w, h, pitch);
        Logf(L"[shot] %ls %ux%u saved=%d clipboard=%d", path.c_str(), w, h, saved ? 1 : 0, clip ? 1 : 0);
        return saved || clip;
    }
    return false;
}

void EntityOwnerColor(EntityOwner o, float rgba[4]) {
    switch (o) {
    case EntityOwner::Local: rgba[0] = 0.10f; rgba[1] = 0.82f; rgba[2] = 1.00f; break;   // 本地：青蓝
    case EntityOwner::Cloud: rgba[0] = 0.82f; rgba[1] = 0.32f; rgba[2] = 1.00f; break;   // 云端：紫
    default:                 rgba[0] = 0.62f; rgba[1] = 0.68f; rgba[2] = 0.80f; break;   // 无主：灰
    }
    rgba[3] = 1.0f;
}

void EntityStartMove(const XMFLOAT3& target, float duration) {
    g_entity.moveFrom = g_entity.pos;
    g_entity.targetPos = target;
    g_entity.moveDur = Clampf(duration, 0.05f, 30.0f);
    g_entity.moveT = 0.0f;
    g_entity.moving = true;
    g_entity.phase = EntityPhase::Moving;
    ++g_entity.seq;
    Logf(L"[entity] move start -> (%.3f, %.3f, %.3f) dur=%.2f", target.x, target.y, target.z, g_entity.moveDur);
}

XMFLOAT3 CardAimPoint(const Card& c, float u, float v) {
    const float s = c.scale;
    const float dx = u * 2.0f * c.halfW * s;
    const float dy = v * 2.0f * c.halfH * s;
    return {c.center.x + c.right.x * dx + c.up.x * dy,
            c.center.y + c.right.y * dx + c.up.y * dy,
            c.center.z + c.right.z * dx + c.up.z * dy};
}

void SetModelTarget(Card* c, float u = 0.0f, float v = 0.0f) {
    g_modelIntent.targetHwnd = c ? c->hwnd : nullptr;
    g_modelIntent.u = u;
    g_modelIntent.v = v;
    g_modelIntent.aimFrozen = false;
    if (c) g_modelIntent.aimWorld = CardAimPoint(*c, u, v);
    ++g_entity.seq;
}

void ActivateWindow(HWND hwnd);   // 定义在下方（选4：隐藏壳、原地激活真实窗口）

void ApplyEntityCommand(const EntityCommand& cmd) {
    using T = EntityCommand::Type;
    switch (cmd.type) {
    case T::MoveTo:
        EntityStartMove({cmd.x, cmd.y, cmd.z}, cmd.duration);
        break;
    case T::MoveToCard: {
        Card* c = g_scene.At(cmd.card);
        if (!c) { Logf(L"[entity] move card=%d ignored (no such card)", cmd.card); break; }
        const float s = c->scale;
        const float dx = cmd.u * 2.0f * c->halfW * s;
        const float dy = cmd.v * 2.0f * c->halfH * s;
        XMFLOAT3 target{
            c->center.x + c->normal.x * cmd.standoff + c->right.x * dx + c->up.x * dy,
            c->center.y + c->normal.y * cmd.standoff + c->right.y * dx + c->up.y * dy,
            c->center.z + c->normal.z * cmd.standoff + c->right.z * dx + c->up.z * dy};
        // 保持在默认相机视野内，避免停到最左/最右列外侧后跑出屏幕
        target.x = Clampf(target.x, -1.08f, 1.08f);
        target.y = Clampf(target.y, -0.35f, 0.95f);
        Logf(L"[entity] move to card=%d hwnd=%p \"%s\" standoff=%.2f", cmd.card, c->hwnd, c->title.substr(0, 24).c_str(), cmd.standoff);
        EntityStartMove(target, cmd.duration);
        // 走到卡片前 = 指向这张卡；hover 仍由 Interactor 的 Pick 决定，不是按索引赋值。
        SetModelTarget(c, 0.0f, 0.0f);
        Logf(L"[entity] target card=%d hwnd=%p \"%s\" (via interactor Pick)", cmd.card, c->hwnd, c->title.substr(0, 24).c_str());
        break;
    }
    case T::AimCard: {
        if (cmd.card < 0) {
            g_modelIntent.targetHwnd = nullptr;
            g_modelIntent.aimFrozen = false;
            g_modelIntent.pressed = false;
            ++g_entity.seq;
            Logf(L"[entity] aim cleared");
        } else {
            Card* c = g_scene.At(cmd.card);
            if (!c) { Logf(L"[entity] aim card=%d ignored (no such card)", cmd.card); break; }
            SetModelTarget(c, 0.0f, 0.0f);
            Logf(L"[entity] aim card=%d hwnd=%p \"%s\" (via interactor Pick)", cmd.card, c->hwnd, c->title.substr(0, 24).c_str());
        }
        break;
    }
    case T::AimHwnd: {
        Card* c = g_scene.Find(reinterpret_cast<HWND>(cmd.hwnd));
        if (!c) { Logf(L"[entity] aim hwnd=0x%llX ignored (no such card)", static_cast<unsigned long long>(cmd.hwnd)); break; }
        SetModelTarget(c, 0.0f, 0.0f);
        Logf(L"[entity] aim hwnd=0x%llX \"%s\" (via interactor Pick)", static_cast<unsigned long long>(cmd.hwnd), c->title.substr(0, 24).c_str());
        break;
    }
    case T::Activate: {
        Card* c = nullptr;
        if (cmd.card >= 0) c = g_scene.At(cmd.card);
        else if (cmd.hwnd) c = g_scene.Find(reinterpret_cast<HWND>(cmd.hwnd));
        if (!c || !IsWindow(c->hwnd)) {
            Logf(L"[entity] activate ignored (card=%d hwnd=0x%llX not in scene)",
                 cmd.card, static_cast<unsigned long long>(cmd.hwnd));
            break;
        }
        Logf(L"[entity] activate card=%d hwnd=%p \"%s\" -> ActivateWindow",
             cmd.card, c->hwnd, c->title.substr(0, 24).c_str());
        ActivateWindow(c->hwnd);
        break;
    }
    case T::Press: {
        Card* c = nullptr;
        if (cmd.card >= 0) c = g_scene.At(cmd.card);
        else if (cmd.hwnd) c = g_scene.Find(reinterpret_cast<HWND>(cmd.hwnd));
        else c = g_scene.Find(g_modelIntent.targetHwnd);
        if (!c) { Logf(L"[entity] press ignored (no target card)"); break; }
        if (cmd.card >= 0 || cmd.hwnd || c->hwnd != g_modelIntent.targetHwnd) {
            SetModelTarget(c, 0.0f, 0.0f);
        }
        g_modelIntent.u = cmd.u;
        g_modelIntent.v = cmd.v;
        g_modelIntent.aimWorld = CardAimPoint(*c, cmd.u, cmd.v);
        XMFLOAT3 fd{g_modelIntent.aimWorld.x - g_entity.pos.x,
                    g_modelIntent.aimWorld.y - g_entity.pos.y,
                    g_modelIntent.aimWorld.z - g_entity.pos.z};
        const float fl = sqrtf(fd.x * fd.x + fd.y * fd.y + fd.z * fd.z);
        if (fl > 1e-5f) { fd.x /= fl; fd.y /= fl; fd.z /= fl; g_modelIntent.frozenDir = fd; }
        g_modelIntent.aimFrozen = true;
        g_modelIntent.pressed = true;
        ++g_entity.seq;
        Logf(L"[entity] press card=%d hwnd=%p u=%.2f v=%.2f (interactor press path)", g_scene.IndexOf(c->hwnd), c->hwnd, cmd.u, cmd.v);
        break;
    }
    case T::Release:
        g_modelIntent.pressed = false;
        g_modelIntent.aimFrozen = false;
        ++g_entity.seq;
        Logf(L"[entity] release (interactor release path)");
        break;
    case T::SetOwner:
        g_entity.owner = cmd.owner;
        ++g_entity.seq;
        Logf(L"[entity] owner -> %s", EntityOwnerName(cmd.owner));
        break;
    case T::Stop:
        g_agentAbortFlag = true;      // 驱动端断开/叫停 → 决策槽让位（第 4 种让位条件）
        g_entity.moving = false;
        g_entity.targetPos = g_entity.pos;
        ++g_entity.seq;
        Logf(L"[entity] stop at (%.3f, %.3f, %.3f)", g_entity.pos.x, g_entity.pos.y, g_entity.pos.z);
        break;
    case T::Reset:
        g_entity.pos = g_entity.startPos;
        g_entity.prevPos = g_entity.startPos;
        g_entity.rollQuat = {0.0f, 0.0f, 0.0f, 1.0f};
        g_entity.targetPos = g_entity.startPos;
        g_entity.moving = false;
        g_modelIntent = ModelIntent{};
        ++g_entity.seq;
        Logf(L"[entity] reset to start");
        break;
    }
}

void UpdateEntity(float dt) {
    g_entity.animTime += dt;
    // 目标卡可能重排/关闭：按 HWND 重新校验；目标卡还在且未按下时，瞄准点跟着卡片走。
    if (g_modelIntent.targetHwnd) {
        Card* c = g_scene.Find(g_modelIntent.targetHwnd);
        if (!c) {
            Logf(L"[entity] target card closed hwnd=%p -> clear", g_modelIntent.targetHwnd);
            g_modelIntent = ModelIntent{};
            ++g_entity.seq;
        } else if (!g_modelIntent.pressed && !g_modelIntent.aimFrozen) {
            g_modelIntent.aimWorld = CardAimPoint(*c, g_modelIntent.u, g_modelIntent.v);
        }
    }
    if (g_entity.moving) {
        g_entity.moveT += dt / std::max(g_entity.moveDur, 0.05f);
        if (g_entity.moveT >= 1.0f) {
            g_entity.pos = g_entity.targetPos;
            g_entity.moving = false;
            g_entity.moveT = 1.0f;
            ++g_entity.seq;
            Logf(L"[entity] arrived at (%.3f, %.3f, %.3f)", g_entity.pos.x, g_entity.pos.y, g_entity.pos.z);
        } else {
            // 只做平滑位移，不再画“跳一下”的弧线：实体是场景里的操作者，不是表演动画。
            const float t = g_entity.moveT;
            const float s = t * t * (3.0f - 2.0f * t);
            g_entity.pos.x = g_entity.moveFrom.x + (g_entity.targetPos.x - g_entity.moveFrom.x) * s;
            g_entity.pos.y = g_entity.moveFrom.y + (g_entity.targetPos.y - g_entity.moveFrom.y) * s;
            g_entity.pos.z = g_entity.moveFrom.z + (g_entity.targetPos.z - g_entity.moveFrom.z) * s;
            ++g_entity.seq;
        }
    }
}

// 模型实体的焦点/阶段不再是独立状态机：全部由 Interactor 的 Model source 结果投影出来。
void SyncEntityFromInteractor() {
    const InteractorState& ms = g_interactor.State(InputSource::Model);
    HWND fh = nullptr;
    std::wstring title;
    int idx = -1;
    if (ms.valid && ms.hover >= 0) {
        if (const Card* c = g_scene.At(ms.hover)) {
            fh = c->hwnd;
            title = c->title;
            idx = ms.hover;
        }
    }
    if (fh != g_entity.focusHwnd || title != g_entity.focusTitle) {
        g_entity.focusHwnd = fh;
        g_entity.focusTitle = title;
        ++g_entity.seq;
    }
    g_entity.focusIndex = idx;
    if (g_entity.moving) g_entity.phase = EntityPhase::Moving;
    else if (ms.blocked) g_entity.phase = EntityPhase::Blocked;
    else if (ms.dragging) g_entity.phase = EntityPhase::Acting;
    else if (fh) g_entity.phase = EntityPhase::Aiming;
    else g_entity.phase = EntityPhase::Idle;
}

FrameContext MakeFrameContext(const Player& pl, const Camera& cam, const XMFLOAT3& camFwd,
                              float tanHalfX, int vpW, int vpH) {
    FrameContext fc;
    fc.userPos = pl.pos;
    fc.camPos = cam.pos;
    fc.camYaw = cam.yaw;
    fc.camPitch = cam.pitch;
    fc.camFwd = camFwd;
    fc.modelPos = g_entity.pos;
    fc.tanHalfX = tanHalfX;
    fc.vpW = vpW;
    fc.vpH = vpH;
    return fc;
}

// 模型实体的输入采样：原点 = 实体自己的位置，方向 = 指向意图世界点。
// 命中哪张卡由 Interactor 里的同一条 SceneGraph::Pick 决定，意图本身不能指定命中结果。
PointerSample MakeModelSample() {
    PointerSample s;
    s.source = InputSource::Model;
    const bool hadTarget = g_modelIntent.targetHwnd != nullptr;
    const Card* c = hadTarget ? g_scene.Find(g_modelIntent.targetHwnd) : nullptr;
    s.lmbDown = g_modelIntent.pressed;
    s.lmbPressed = g_modelIntent.pressed && !g_modelIntent.prevDown;
    s.lmbReleased = !g_modelIntent.pressed && g_modelIntent.prevDown;
    g_modelIntent.prevDown = g_modelIntent.pressed;
    if (g_entity.owner == EntityOwner::None || !hadTarget || !c) {
        s.valid = false;
        return s;
    }
    // 按下期间方向冻结：平移实体本身，指针射线随之平移，拖动平面上的命中点 1:1 跟手（= 拖动卡片）。
    if (g_modelIntent.aimFrozen) {
        s.valid = true;
        s.origin = g_entity.pos;
        s.dir = g_modelIntent.frozenDir;
        return s;
    }
    if (!g_modelIntent.aimFrozen) {
        g_modelIntent.aimWorld = CardAimPoint(*c, g_modelIntent.u, g_modelIntent.v);
    }
    XMFLOAT3 dir{g_modelIntent.aimWorld.x - g_entity.pos.x,
                 g_modelIntent.aimWorld.y - g_entity.pos.y,
                 g_modelIntent.aimWorld.z - g_entity.pos.z};
    const float len = sqrtf(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
    if (len < 1e-4f) dir = {0.0f, 0.0f, 1.0f};
    else { dir.x /= len; dir.y /= len; dir.z /= len; }
    s.valid = true;
    s.origin = g_entity.pos;
    s.dir = dir;
    return s;
}

void PublishEntityState() {
    std::vector<EntityCardRef> cards;
    cards.reserve(g_scene.Cards().size());
    for (size_t i = 0; i < g_scene.Cards().size(); ++i) {
        const Card& c = g_scene.Cards()[i];
        EntityCardRef r;
        r.index = static_cast<int>(i);
        r.hwnd = reinterpret_cast<uintptr_t>(c.hwnd);
        r.title = c.title;
        r.popup = c.isPopup;
        r.x = c.center.x; r.y = c.center.y; r.z = c.center.z;
        cards.push_back(std::move(r));
    }
    g_entityBridge.Publish(g_entity.seq, g_entity.owner, g_entity.phase, g_entity.pos, g_entity.targetPos,
                           g_entity.moving, reinterpret_cast<uintptr_t>(g_entity.focusHwnd),
                           g_entity.focusIndex, g_entity.focusTitle, cards);
}

// ================= 实体决策槽执行侧 =================
// 一条线：Adapter.Submit/Poll → IntentQueue(TTL) → 闸门 → Interactor → ApplyEntityCommand。
// 不另开执行路径：这里所有动作最终都落到 ApplyEntityCommand。
struct AgentPlan {
    bool       active = false;
    int        step = 0;
    int        pass = 0;                 // 已经拖了几趟
    ps::Intent it;
    HWND       hwnd = nullptr;
    XMFLOAT3   passCenter{};             // 本趟按下瞬间的卡心（量残差用）
    XMFLOAT3   startCenter0{};           // 整个目标的起点卡心
    XMFLOAT3   dragTo{};
    float      planDx = 0.0f, planDy = 0.0f;   // 本趟实际下发的位移
    float      totalPlanX = 0.0f, totalPlanY = 0.0f;
    float      remainX = 0.0f, remainY = 0.0f; // 还差多少（闭环修正）
    float      cardW = 1.0f;
    int64_t    t0 = 0;
    int64_t    stepT0 = 0;
    int64_t    arriveT0 = 0;              // 到位时刻（dwell 从这里算）
    // ---- 直设卡心模式（单一写路径）----
    bool       direct = false;
    DirectX::XMFLOAT3 fr{}, fu{};         // 按下瞬间冻结的卡片基向量（不是世界轴）
    DirectX::XMFLOAT3 pressCenter{};      // 按下瞬间的卡心
    DirectX::XMFLOAT3 handOffset{};       // 实体相对卡心的固定偏移（表观“手”跟着卡走）
    int64_t    dragT0 = 0;
    int        wallClamp = 0;             // 连续被约束拦下的帧数 → WALL_CLAMP
};
AgentPlan g_plan;
// 实体平移 → 卡片位移的实测比例（第一趟量出来，之后反向补偿）。
// 开环算出来的位移和实际跟手量不是 1:1，必须有这个系数，否则只能靠调参蒙。
float     g_dragGain = 1.0f;
int64_t   g_agentFreezeUntil = 0;      // 让位后冻结这段时间，避免一停就抢回来

int64_t AgentNow() { return static_cast<int64_t>(GetTickCount64()); }

// 场景内表达层（定义在后面「跟模型对话 / 头顶气泡」一节）：
// 模型把话直接说在自己头顶，不在角落堆仪表盘。
void SayBubble(const std::wstring& text, int ms = 2000);

// 场景内对话框：WndProc 要能在字符/输入法消息到达时把字塞进输入框（实现在后面「跟模型对话」一节）
bool ChatIsOpen();
bool ChatIsComposingIme();
void ChatAppendText(const wchar_t* s, int len);
void ChatBackspace();
void ChatSubmit();
void ChatCloseChat();
void ChatSetImeComposing(bool on);
void ChatSetCompText(const wchar_t* s, int len);   // 输入法正在拼的组合串（GCS_COMPSTR）
// 附件（图片/视频）：粘贴、选文件（实现在同一节）
void ChatPasteClipboard();
void ChatPickFiles();
void ChatSyncImeWindow(HWND hwnd);   // 让输入法候选窗贴着面板光标，而不是飘在屏幕角落
bool ChatAddExternalFile(const std::wstring& path);   // 验收/外部投喂：按白名单收一个文件
void ChatClearAttachments();

// 验收开关（wWinMain 参数解析时置位）：启动即打开对话输入框 / 预填文字
bool g_chatBootOpen = false;
std::wstring g_chatBootText;
std::vector<std::wstring> g_chatBootAttach;   // 验收：--chat-attach=<路径>（可多次）启动即挂附件
int g_bootShotAtMs = 0;
int g_bootSettingsTab = -1;   // 验收：>=0 时启动直接进设置页并切到该分类
int g_testTakeoverAtMs = 0;   // 验收：到点强制一次“用户介入”（真机注入键鼠被全局钩子吃掉，用这条通路验证反应）
int g_testEnterAtMs = 0;      // 验收：到点自动提交对话输入框里的文字
int g_testPasteAtMs = 0;      // 验收：到点自动走一次「剪贴板粘贴」通路（键鼠注入被全局钩子吞，只能从内部触发）

bool AgentTitleMatch(const std::wstring& title, const std::wstring& needle) {
    if (needle.empty()) return false;
    std::wstring t = title, n = needle;
    for (auto& ch : t) ch = static_cast<wchar_t>(towlower(ch));
    for (auto& ch : n) ch = static_cast<wchar_t>(towlower(ch));
    return t.find(n) != std::wstring::npos;
}

Card* AgentFindCard(const std::wstring& title, int preferIndex) {
    const auto& cards = g_scene.Cards();
    if (preferIndex >= 0 && preferIndex < static_cast<int>(cards.size())) {
        const Card& c = cards[static_cast<size_t>(preferIndex)];
        if (!c.isPopup && AgentTitleMatch(c.title, title)) return g_scene.At(preferIndex);
    }
    // 标题不唯一时取离实体最近的那张（消歧规则固定，不靠手感）
    Card* best = nullptr;
    float bestD = 0.0f;
    for (size_t i = 0; i < cards.size(); ++i) {
        const Card& c = cards[i];
        if (c.isPopup) continue;   // 浮层是静态贴图：能匹配上但不能拖，否则数值 0.00% 通过、现实没动（假绿）
        if (!AgentTitleMatch(c.title, title)) continue;
        const float dx = c.center.x - g_entity.pos.x;
        const float dy = c.center.y - g_entity.pos.y;
        const float dz = c.center.z - g_entity.pos.z;
        const float d = dx * dx + dy * dy + dz * dz;
        if (!best || d < bestD) { best = g_scene.At(static_cast<int>(i)); bestD = d; }
    }
    return best;
}

// 意图只在浮层里命中（例如用户说"另存为"）——要能给一句人话，而不是静默丢弃
bool AgentTitleOnlyInPopups(const std::wstring& title) {
    for (const Card& c : g_scene.Cards())
        if (c.isPopup && AgentTitleMatch(c.title, title)) return true;
    return false;
}

void AgentAbort(const wchar_t* why) {
    const bool grabActive = g_interactor.GrabOf(ps::InputSource::Model).active;
    const bool hadPlan = g_plan.active;
    if (!grabActive && !hadPlan && g_intentQueue.Size() == 0) return;
    if (grabActive) {
        // 只清意图不清 Grab = 拖拽残影；这里必须真的把那只手放开。
        g_interactor.ForceRelease(ps::InputSource::Model, g_scene);
        Logf(L"[agent] guard hit -> CancelGrab(Model) (%s)", why);
    } else if (hadPlan) {
        Logf(L"[agent] guard hit -> plan dropped step=%d (%s)", g_plan.step, why);
        if (wcscmp(why, L"user took over") == 0) SayBubble(L"让位给你，我停手了", 2200);
    }
    g_modelIntent = ModelIntent{};
    // 直设模式没有 Grab，让位时必须自己把 claim 交回 Free，否则用户下一次按同一张卡会被拒。
    if (hadPlan && g_plan.direct) {
        const int idx = g_scene.IndexOf(g_plan.hwnd);
        if (idx >= 0) {
            g_scene.TrySetDragging(idx, false, CardClaim::Model);
            g_scene.ReleaseClaim(idx, CardClaim::Model);
        }
        Logf(L"[agent] direct release -> claim back to Free (smooth exit, keep pos)");
    }
    // 让位时实体本身也要停：否则它会照着旧计划的终点继续滑过去，
    // 松手后卡不动了、实体还在飘，看起来像“拖着空气走”。
    g_entity.moving = false;
    g_entity.targetPos = g_entity.pos;
    g_intentQueue.Clear();
    g_plan = AgentPlan{};
    ++g_entity.seq;
}

// 四种让位条件：用户介入 / 目标卡消失 / TTL 到期（在队列里） / 驱动端断开。
// 挂在渲染循环里每帧跑 → 响应是 16ms 级，满足“用户输入后 50ms 内 Grab.active == false”。
// 明确级只认“按左键 / 已经按住”（悬停不算接手，保持模型动作连续）。
void GuardTick(bool userActive) {
    if (g_testTakeoverAtMs > 0 && AgentNow() - g_startTick >= g_testTakeoverAtMs) {
        g_testTakeoverAtMs = 0;
        userActive = true;
        Logf(L"[agent] TEST takeover injected (--takeover-at)");
    }
    const Grab& mGrab = g_interactor.GrabOf(ps::InputSource::Model);
    const Grab& uGrab = g_interactor.GrabOf(ps::InputSource::User);
    const int64_t now = AgentNow();
    // 暗示级：射线停在模型正在动的卡上超过 300ms → 只问一句，不撒手。
    {
        static int64_t hoverSince = 0;
        static HWND    hoverHwnd = nullptr;
        static bool    hintSaid = false;
        const HWND moving = uGrab.active ? nullptr : (mGrab.active ? mGrab.hwnd : (g_plan.active ? g_plan.hwnd : nullptr));
        const int uh = g_interactor.State(ps::InputSource::User).hover;
        Card* hc = g_scene.At(uh);
        if (!moving || !hc || hc->hwnd != moving) {
            hoverSince = 0; hoverHwnd = nullptr;
        } else if (hoverHwnd != moving) {
            hoverHwnd = moving; hoverSince = now; hintSaid = false;
        } else if (!hintSaid && now - hoverSince > 300) {
            hintSaid = true;
            SayBubble(L"要我让开吗？按左键我就退", 2600);
            Logf(L"[agent] hover hint hwnd=%p (>300ms, no release)", moving);
        }
    }
    if (g_agentAbortFlag) { g_agentAbortFlag = false; AgentAbort(L"driver stop/reset"); return; }
    if (userActive || uGrab.active) {
        if (mGrab.active || g_plan.active) {
            AgentAbort(L"user took over");
            // 让位后不自动重抢：目标当场作废，只有“新目标 / 明说 continue”才再动（TRAE 状态机口径）。
            g_ruleAdapter.Abandon();
            g_agentFreezeUntil = now + 3000;   // 冷却 3s（元宝的兜底值），期间即使有新目标也压着
            Logf(L"[agent] freeze until +3000ms (goal abandoned, no auto-resume)");
        }
        return;
    }
    if (now < g_agentFreezeUntil) { if (mGrab.active || g_plan.active) AgentAbort(L"freezing"); return; }
    if (g_plan.active && !g_scene.Find(g_plan.hwnd)) { AgentAbort(L"target card closed"); return; }
    if (mGrab.active && !g_plan.active) {
        // 没有计划却还按着 = 上一次流程没收尾，直接放开
        AgentAbort(L"orphan grab");
    }
}

void AgentBuildObservation(ps::EntityObservation& o, bool userActive) {
    o.entityPos = g_entity.pos;
    o.entityBusy = g_entity.moving;
    o.focusIndex = g_entity.focusIndex;
    o.focusHwnd = g_entity.focusHwnd;
    const Grab& mGrab = g_interactor.GrabOf(ps::InputSource::Model);
    o.grabActive = mGrab.active;
    o.grabHwnd = mGrab.hwnd;
    o.userInputActive = userActive;
    o.nowMs = AgentNow();
    o.cards.clear();
    const auto& cards = g_scene.Cards();
    o.cards.reserve(cards.size());
    for (size_t i = 0; i < cards.size(); ++i) {
        const Card& c = cards[i];
        ps::CardView v;
        v.index = static_cast<int>(i);
        v.hwnd = c.hwnd;
        v.title = c.title;
        v.center = c.center;
        v.right = c.right;
        v.up = c.up;
        v.halfW = c.halfW;
        v.halfH = c.halfH;
        v.scale = c.scale;
        v.claim = static_cast<int>(c.claim);
        const float dx = c.center.x - g_entity.pos.x;
        const float dy = c.center.y - g_entity.pos.y;
        const float dz = c.center.z - g_entity.pos.z;
        v.distToEntity = dx * dx + dy * dy + dz * dz;
        o.cards.push_back(std::move(v));
    }
}

// 上游：投递观测 + 取一条意图入队。两段都不阻塞（Rule 当场算完）。
void EntityAgentSubmit(bool userActive) {
    if (!g_agentEnabled) return;
    if (!g_ruleAdapter.HasGoal() && !g_agentPendingTitle.empty() && !g_scene.Cards().empty()) {
        g_ruleAdapter.SetGoal(g_agentPendingTitle, g_agentPendingU, g_agentPendingV);
        g_agentGoalTitle = g_agentPendingTitle;      // 记住目标，供 --agent-repeat 连续重跑
        g_agentGoalU = g_agentPendingU;
        g_agentGoalV = g_agentPendingV;
        g_agentPendingTitle.clear();
        g_entity.owner = EntityOwner::Local;   // 槽位接管时实体必须有主，否则 MakeModelSample 直接 invalid
        ++g_entity.seq;
        Logf(L"[agent] goal set title=\"%s\" target uv(%.2f,%.2f) owner=local",
             g_ruleAdapter.GoalTitle().c_str(), g_agentPendingU, g_agentPendingV);
        SayBubble(L"接到目标：" + g_ruleAdapter.GoalTitle(), 2000);
    }
    if (!g_ruleAdapter.HasGoal()) return;
    if (g_plan.active) return;              // 一个动作没走完，上游不许再产意图（防重复排队）
    if (AgentNow() < g_agentFreezeUntil) return;
    ps::EntityObservation obs;
    AgentBuildObservation(obs, userActive);
    g_ruleAdapter.Submit(obs);
    if (std::optional<ps::Intent> it = g_ruleAdapter.Poll()) {
        // uv 契约是 [-0.5,0.5]（卡面上的归一化位置）。越界不静默：夹住 + 记一笔，
        // 否则 u=0.9 这种请求会把卡整个推出网格、压到隔壁那张上，误差还报 0.00% PASS。
        if (it->uTarget < -0.5f || it->uTarget > 0.5f || it->vTarget < -0.5f || it->vTarget > 0.5f) {
            Logf(L"[agent] WARN target uv(%.2f,%.2f) out of [-0.5,0.5] -> clamped", it->uTarget, it->vTarget);
            it->uTarget = std::max(-0.5f, std::min(0.5f, it->uTarget));
            it->vTarget = std::max(-0.5f, std::min(0.5f, it->vTarget));
            Logf(L"[agent] WARN clamped uv -> (%.2f,%.2f)", it->uTarget, it->vTarget);
            // 不静默改写：说一句到哪为止，否则事后对不上账
            SayBubble(L"到头了，最远只能到卡边", 2000);
        }
        Logf(L"[agent] intent src=%s target=%s title=\"%s\" press(%.2f,%.2f)->(%.2f,%.2f) ttl=%dms matches=%zu%s",
             ps::IntentSourceName(it->source), ps::TargetSourceName(it->targetSource),
             it->titleMatch.c_str(), it->pressU, it->pressV, it->uTarget, it->vTarget, it->ttlMs,
             g_ruleAdapter.LastMatchCount(), g_ruleAdapter.LastMatchAmbiguous() ? L" (ambiguous->nearest)" : L"");
        g_intentQueue.Push(*it, ++g_entity.seq);
    }
}

// ---------------- 模型层泵 ----------------
// 只回答两件事：这一拍该不该"想"（wake），以及把已完成的回执取回来。
// 空适配器下 Poll 恒空，所以这里不会改变任何现有行为；它存在的意义是把口径先冻住。

std::string WideToUtf8(const std::wstring& s) {
    if (s.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

// prompt = WorldState 摘要 + Attention 集（按实体距离最近的 6 张卡）。
// 故意用纯文本、字段名固定，方便事后对日志逐字复现。
std::string BuildModelPrompt(const ps::EntityObservation& obs) {
    std::string p;
    char head[512];
    snprintf(head, sizeof(head),
             "WorldState: cards=%zu focusIndex=%d entityBusy=%d grabActive=%d userInputActive=%d "
             "entityPos=(%.2f,%.2f,%.2f)\nAttention(nearest 6 by distToEntity):\n",
             obs.cards.size(), obs.focusIndex, obs.entityBusy ? 1 : 0, obs.grabActive ? 1 : 0,
             obs.userInputActive ? 1 : 0, obs.entityPos.x, obs.entityPos.y, obs.entityPos.z);
    p += head;

    std::vector<size_t> idx(obs.cards.size());
    for (size_t i = 0; i < idx.size(); ++i) idx[i] = i;
    std::stable_sort(idx.begin(), idx.end(), [&](size_t a, size_t b) {
        return obs.cards[a].distToEntity < obs.cards[b].distToEntity;
    });
    const size_t kMax = 6;
    for (size_t n = 0; n < idx.size() && n < kMax; ++n) {
        const ps::CardView& c = obs.cards[idx[n]];
        char line[512];
        snprintf(line, sizeof(line), "- [%d] claim=%d scale=%.2f dist2=%.3f title=%s\n",
                 c.index, c.claim, c.scale, c.distToEntity, WideToUtf8(c.title).c_str());
        p += line;
    }
    p += "Output: one JSON object matching the provided schema, no markdown fence, no prose.\n";
    return p;
}

// 模型泵：每帧一次（和 EntityAgentSubmit 同拍）。真的能思考才投，避免把模型当定时器用。
void ModelPump(bool userActive) {
    if (!g_modelAdapter) return;
    const int64_t now = AgentNow();

    ps::EntityObservation obs;
    AgentBuildObservation(obs, userActive);

    // wake 判定：手上有卡、用户没在操作、实体没在忙、没有动作在执行、距上次想 ≥500ms。
    const bool idle = !userActive && !obs.grabActive && !obs.entityBusy && !g_plan.active;
    if (!idle || obs.cards.empty()) return;
    if (now - g_modelLastWakeMs < 500) return;
    g_modelLastWakeMs = now;
    ++g_modelWakes;

    ps::ModelRequest req;
    req.schemaJson = ps::kIntentSchemaJson;
    req.prompt = BuildModelPrompt(obs);
    req.deadlineMs = now + 1200;            // 业务层给截止，适配器据此设 HTTP 超时
    req.seq = ++g_modelSeq;
    g_modelAdapter->Submit(req);

    std::optional<ps::ModelReply> rep;
    g_modelAdapter->Poll(&rep);             // 非阻塞：这一拍没有就继续走
    if (rep) {
        Logf(L"[model] reply seq=%llu status=%ls latency=%lldms bytes=%zu",
             static_cast<unsigned long long>(rep->seq), ps::ModelReplyStatusName(rep->status),
             static_cast<long long>(rep->latencyMs), rep->rawJson.size());
    }
}

// 3 秒一行的模型统计：S2 验收就认 wake / infer/s / duty 这三个数。
// 口径：infer/s = 本窗口 Submit 次数 ÷ 秒；duty = 在途毫秒 ÷ 窗口毫秒（空适配器恒 0）。
void ModelStatsTick() {
    if (!g_modelAdapter) return;
    const int64_t now = AgentNow();
    if (g_modelRatesT0 == 0) {
        g_modelRatesT0 = now;
        g_modelStatsPrev = g_modelAdapter->S();
        return;
    }
    const int64_t dt = now - g_modelRatesT0;
    if (dt < 3000) return;
    const ps::ModelStats cur = g_modelAdapter->S();
    const ps::ModelRates rates = ps::ComputeModelRates(g_modelStatsPrev, cur, dt);
    Logf(L"[model] adapter=%ls wake=%llu infer/s=%.2f duty=%.3f | queued=%llu replied=%llu ok=%llu "
         L"timeout=%llu parseFail=%llu httpErr=%llu abandoned=%llu discarded=%llu abandonReq=%llu",
         g_modelAdapter->Name(), static_cast<unsigned long long>(g_modelWakes), rates.inferPerSec,
         rates.duty, static_cast<unsigned long long>(cur.submitted),
         static_cast<unsigned long long>(cur.replies), static_cast<unsigned long long>(cur.ok),
         static_cast<unsigned long long>(cur.timeout), static_cast<unsigned long long>(cur.parseFail),
         static_cast<unsigned long long>(cur.httpError), static_cast<unsigned long long>(cur.abandoned),
         static_cast<unsigned long long>(cur.discarded),
         static_cast<unsigned long long>(cur.abandonedInFlight));
    g_modelStatsPrev = cur;
    g_modelRatesT0 = now;
}

// 一个目标收尾：标记规则完成（不自动重试）+ 清计划 + 打统计。
void AgentFinishPlan() {
    g_ruleAdapter.Abandon();
    g_plan = AgentPlan{};
    Logf(L"[agent] plan finished ok=%d bad=%d queue(gen=%llu exec=%llu ttl=%llu gate=%llu sup=%llu) gain=%.3f",
         g_agentDragOk, g_agentDragBad,
         g_intentQueue.S().generated, g_intentQueue.S().executed, g_intentQueue.S().droppedTtl,
         g_intentQueue.S().droppedGate, g_intentQueue.S().droppedSuperseded, g_dragGain);
    if (!g_agentDragSeq.empty()) {   // 跨卡连续：用的才是“换卡时基向量/claim 缓存有没有清”这条判据
        const std::wstring spec = g_agentDragSeq.front();
        g_agentDragSeq.erase(g_agentDragSeq.begin());
        const size_t b1 = spec.find(L'|');
        const size_t b2 = (b1 == std::wstring::npos) ? std::wstring::npos : spec.find(L'|', b1 + 1);
        if (b1 != std::wstring::npos && b2 != std::wstring::npos) {
            const std::wstring t = spec.substr(0, b1);
            const float u = static_cast<float>(_wtof(spec.substr(b1 + 1, b2 - b1 - 1).c_str()));
            const float v = static_cast<float>(_wtof(spec.substr(b2 + 1).c_str()));
            g_ruleAdapter.SetGoal(t, u, v);
            g_agentGoalTitle = t;
            g_agentGoalU = u;
            g_agentGoalV = v;
            Logf(L"[agent] seq next title=\"%s\" uv(%.2f,%.2f) left=%zu", t.c_str(), u, v, g_agentDragSeq.size());
        }
    } else if (g_agentRepeatLeft > 0) {   // 同一目标连拖：验 gain 跨趟收敛 + CardClaim 是否真的归还
        --g_agentRepeatLeft;
        g_ruleAdapter.SetGoal(g_agentGoalTitle, g_agentGoalU, g_agentGoalV);
        Logf(L"[agent] repeat queued left=%d title=\"%s\"", g_agentRepeatLeft, g_agentGoalTitle.c_str());
    } else {
        SayBubble(g_agentDragBad == 0 ? L"弄好了" : L"没弄成，要我再试一次吗", 2000);
    }
}

// 下游：一次推进一步（等上一步完成再动，不抢帧）。
void EntityAgentStep() {
    if (!g_plan.active) {
        const bool busy = g_entity.moving || g_interactor.GrabOf(ps::InputSource::Model).active;
        ps::Intent it;
        if (!g_intentQueue.PopReady(AgentNow(), busy, it)) return;
        Card* c = AgentFindCard(it.titleMatch, it.preferIndex);
        if (!c) {
            g_intentQueue.NoteGateDrop();
            if (AgentTitleOnlyInPopups(it.titleMatch)) {
                Logf(L"[agent] gate: title \"%s\" only in popup (static, not draggable), drop seq=%llu",
                     it.titleMatch.c_str(), it.seq);
                // 规则适配器每帧都会产一条，气泡不能跟着每帧喊：2 秒最多说一次
                static uint64_t popupSaidAtMs = 0;
                if (AgentNow() - popupSaidAtMs > 2000) {
                    popupSaidAtMs = AgentNow();
                    SayBubble(L"这是弹窗，我碰不了", 2500);
                }
            } else {
                Logf(L"[agent] gate: title \"%s\" not in scene, drop seq=%llu", it.titleMatch.c_str(), it.seq);
            }
            return;
        }
        if (c->claim == CardClaim::User) {
            g_intentQueue.NoteGateDrop();
            Logf(L"[agent] gate: card \"%s\" held by user, drop seq=%llu", c->title.substr(0, 24).c_str(), it.seq);
            return;
        }
        g_plan = AgentPlan{};
        g_plan.active = true;
        g_plan.step = 1;
        g_plan.it = it;
        g_plan.hwnd = c->hwnd;
        g_plan.cardW = std::max(c->halfW * 2.0f * c->scale, 1e-4f);
        // 总目标位移：按下点 (pressU,pressV) 要落到 (uTarget,vTarget)
        g_plan.totalPlanX = (it.uTarget - it.pressU) * 2.0f * c->halfW * c->scale;
        g_plan.totalPlanY = (it.vTarget - it.pressV) * 2.0f * c->halfH * c->scale;
        g_plan.remainX = g_plan.totalPlanX;
        g_plan.remainY = g_plan.totalPlanY;
        g_plan.startCenter0 = c->center;
        g_plan.t0 = AgentNow();
        g_plan.stepT0 = g_plan.t0;
        EntityCommand mv;
        mv.type = EntityCommand::Type::MoveToCard;
        mv.card = g_scene.IndexOf(c->hwnd);
        mv.standoff = it.standoff;
        mv.duration = it.duration;
        Logf(L"[agent] plan start card=%d hwnd=%p \"%s\" cardW=%.4f total=(%.4f,%.4f) gain=%.3f",
             mv.card, c->hwnd, c->title.substr(0, 24).c_str(), g_plan.cardW,
             g_plan.totalPlanX, g_plan.totalPlanY, g_dragGain);
        ApplyEntityCommand(mv);
        return;
    }

    Card* c = g_scene.Find(g_plan.hwnd);
    if (!c) { AgentAbort(L"target card closed"); return; }
    const int64_t now = AgentNow();

    switch (g_plan.step) {
    case 1: {  // 走到位 → 按下；本趟下发的位移 = 剩余量 / 已学到的手感比
        if (g_entity.moving) return;
        if (now - g_plan.stepT0 > 2500) { AgentAbort(L"move timeout"); return; }
        if (g_agentDragDirect) {
            // 直设卡心：不靠“推实体→射线扫平面”，拿 claim 后由时间轴直接算出卡心。
            // 基向量在按下瞬间从**当前卡**冻结，拖动中不重算，保证映射 1:1 线性。
            const int idx = g_scene.IndexOf(g_plan.hwnd);
            if (idx < 0) { AgentAbort(L"target card closed"); return; }
            if (!g_scene.TryClaim(idx, CardClaim::Model)) { AgentAbort(L"claim denied"); return; }
            g_scene.TrySetDragging(idx, true, CardClaim::Model);
            g_plan.direct = true;
            g_plan.fr = c->right;
            g_plan.fu = c->up;
            g_plan.pressCenter = c->center;
            g_plan.handOffset.x = g_entity.pos.x - c->center.x;
            g_plan.handOffset.y = g_entity.pos.y - c->center.y;
            g_plan.handOffset.z = g_entity.pos.z - c->center.z;
            g_plan.dragT0 = now;
            g_plan.wallClamp = 0;
            g_plan.step = 4;
            Logf(L"[agent] direct press card=%d uv(%.2f,%.2f) total=(%.4f,%.4f) dur=%.2fs hand-offset=(%.3f,%.3f,%.3f)",
                 idx, g_plan.it.pressU, g_plan.it.pressV, g_plan.totalPlanX, g_plan.totalPlanY,
                 g_agentDragDur, g_plan.handOffset.x, g_plan.handOffset.y, g_plan.handOffset.z);
            return;
        }
        EntityCommand press;
        press.type = EntityCommand::Type::Press;
        press.card = g_scene.IndexOf(g_plan.hwnd);
        press.u = g_plan.it.pressU;
        press.v = g_plan.it.pressV;
        ApplyEntityCommand(press);
        g_plan.passCenter = c->center;
        const float gain = Clampf(g_dragGain, 0.3f, 3.0f);
        g_plan.planDx = g_plan.remainX / gain;
        g_plan.planDy = g_plan.remainY / gain;
        g_plan.dragTo = {g_entity.pos.x + c->right.x * g_plan.planDx + c->up.x * g_plan.planDy,
                         g_entity.pos.y + c->right.y * g_plan.planDx + c->up.y * g_plan.planDy,
                         g_entity.pos.z + c->right.z * g_plan.planDx + c->up.z * g_plan.planDy};
        g_plan.step = 2;
        g_plan.stepT0 = now;
        g_plan.arriveT0 = 0;
        Logf(L"[agent] pass=%d press uv(%.2f,%.2f) remain=(%.4f,%.4f) gain=%.3f -> move (%.4f,%.4f)",
             g_plan.pass, g_plan.it.pressU, g_plan.it.pressV, g_plan.remainX, g_plan.remainY, gain,
             g_plan.planDx, g_plan.planDy);
        return;
    }
    case 2: {  // 平移实体 = 拖动卡片（frozenDir 保证 1:1 跟手）
        EntityCommand mv;
        mv.type = EntityCommand::Type::MoveTo;
        mv.x = g_plan.dragTo.x;
        mv.y = g_plan.dragTo.y;
        mv.z = g_plan.dragTo.z;
        mv.duration = g_agentDragDur;
        g_plan.step = 3;
        g_plan.stepT0 = now;
        g_plan.arriveT0 = 0;
        ApplyEntityCommand(mv);
        return;
    }
    case 3: {  // 到位（+dwell）→ 量本趟实际位移 → 不够就“保持按住”继续补，够准再松手
        if (g_entity.moving) { g_plan.arriveT0 = 0; return; }
        if (g_plan.arriveT0 == 0) g_plan.arriveT0 = now;
        if (now - g_plan.arriveT0 < g_agentDwellMs) return;   // dwell：判别“卡还在收敛”还是“几何就不对”
        if (now - g_plan.stepT0 > 4000) { AgentAbort(L"drag timeout"); return; }
        const float dx = c->center.x - g_plan.passCenter.x;
        const float dy = c->center.y - g_plan.passCenter.y;
        const float remainX = g_plan.remainX - dx;
        const float remainY = g_plan.remainY - dy;
        if (fabsf(g_plan.planDx) > 1e-4f) {
            // 学到“下发多少 → 实际走多少”，下一趟用它反向补偿
            const float g = Clampf(dx / g_plan.planDx, 0.3f, 3.0f);
            g_dragGain = g_dragGain * 0.5f + g * 0.5f;
            if (g_dragGain < 0.85f || g_dragGain > 1.15f) {
                Logf(L"[agent] WARN gain=%.3f out of [0.85,1.15] (ray mode only, 只记录)", g_dragGain);
            }
        }
        const float remLen = sqrtf(remainX * remainX + remainY * remainY);
        const float errPct = remLen / g_plan.cardW * 100.0f;
        Logf(L"[agent] pass=%d actual=(%.4f,%.4f) remain=(%.4f,%.4f) err=%.2f%%cardwidth gain=%.3f",
             g_plan.pass, dx, dy, remainX, remainY, errPct, g_dragGain);
        g_plan.passCenter = c->center;
        g_plan.remainX = remainX;
        g_plan.remainY = remainY;
        if (remLen < 0.05f * g_plan.cardW || g_plan.pass >= 2) {
            EntityCommand rel;
            rel.type = EntityCommand::Type::Release;
            ApplyEntityCommand(rel);
            const bool ok = remLen < 0.05f * g_plan.cardW;   // 验收①：落点误差 < 卡宽 5%
            if (ok) ++g_agentDragOk; else ++g_agentDragBad;
            Logf(L"[agent] drag %s after %d pass(es), err=%.2f%%cardwidth",
                 ok ? L"PASS" : L"FAIL", g_plan.pass + 1, errPct);
            AgentFinishPlan();
            return;
        }
        // 关键：修正期间不松手、不重按。重按会撞 CardClaim 闸门（实测第二趟位移恒为 0），
        // 保持按住只平移实体，卡跟着手，闭环才成立。
        ++g_plan.pass;
        const float gain = Clampf(g_dragGain, 0.3f, 3.0f);
        g_plan.planDx = remainX / gain;
        g_plan.planDy = remainY / gain;
        g_plan.dragTo = {g_entity.pos.x + c->right.x * g_plan.planDx + c->up.x * g_plan.planDy,
                         g_entity.pos.y + c->right.y * g_plan.planDx + c->up.y * g_plan.planDy,
                         g_entity.pos.z + c->right.z * g_plan.planDx + c->up.z * g_plan.planDy};
        g_plan.step = 2;
        g_plan.stepT0 = now;
        Logf(L"[agent] correct pass=%d remain=(%.4f,%.4f) gain=%.3f -> move (%.4f,%.4f) (holding)",
             g_plan.pass, remainX, remainY, gain, g_plan.planDx, g_plan.planDy);
        return;
    }
    case 4: {  // 直设卡心：卡由同一条时间轴 1:1 驱动，实体按同一 t 跟随（不是每帧追卡心）
        if (now - g_plan.dragT0 > 20000) { AgentAbort(L"direct drag timeout"); return; }
        const int idx = g_scene.IndexOf(g_plan.hwnd);
        if (idx < 0) { AgentAbort(L"target card closed"); return; }
        const float durS = std::max(g_agentDragDur, 0.05f);
        float t = static_cast<float>(now - g_plan.dragT0) / (durS * 1000.0f);
        if (t > 1.0f) t = 1.0f;
        const float s = t * t * (3.0f - 2.0f * t);            // smoothstep，起停都软
        const float wx = g_plan.totalPlanX * s;
        const float wy = g_plan.totalPlanY * s;
        const XMFLOAT3 want{g_plan.pressCenter.x + g_plan.fr.x * wx + g_plan.fu.x * wy,
                            g_plan.pressCenter.y + g_plan.fr.y * wx + g_plan.fu.y * wy,
                            g_plan.pressCenter.z + g_plan.fr.z * wx + g_plan.fu.z * wy};
        if (!g_interactor.SetCardCenter(idx, want, ps::InputSource::Model, g_scene)) {
            AgentAbort(L"write gate denied");
            return;
        }
        // 约束被违反要报错，不要静默夹住：连续 8 帧写不进去 = WALL_CLAMP，直接收手。
        const float devx = c->center.x - want.x, devy = c->center.y - want.y, devz = c->center.z - want.z;
        const float dev = sqrtf(devx * devx + devy * devy + devz * devz);
        if (dev > 1e-3f) {
            if (++g_plan.wallClamp >= 8) {
                Logf(L"[agent] WALL_CLAMP card=%d dev=%.4f -> abort", idx, dev);
                AgentAbort(L"WALL_CLAMP");
                return;
            }
        } else {
            g_plan.wallClamp = 0;
        }
        // 表观“手”：位置由同一个 t 算出来，不是每帧追卡心（否则会卡先走、手后到）
        g_entity.pos = {c->center.x + g_plan.handOffset.x,
                        c->center.y + g_plan.handOffset.y,
                        c->center.z + g_plan.handOffset.z};
        g_entity.moving = false;
        g_entity.targetPos = g_entity.pos;
        if (t >= 1.0f) {
            const float ex = c->center.x - want.x, ey = c->center.y - want.y;
            const float errPct = sqrtf(ex * ex + ey * ey) / g_plan.cardW * 100.0f;
            const bool ok = errPct < 1.5f;      // 新机制口径：首次就该 ≤1.5% 卡宽
            if (ok) ++g_agentDragOk; else ++g_agentDragBad;
            Logf(L"[agent] direct done card=%d err=%.2f%%cardwidth -> %s (shot=%.0fms)",
                 idx, errPct, ok ? L"PASS" : L"FAIL", static_cast<double>(now - g_plan.t0));
            g_scene.TrySetDragging(idx, false, CardClaim::Model);
            g_scene.ReleaseClaim(idx, CardClaim::Model);
            AgentFinishPlan();
        }
        return;
    }
    default:
        AgentFinishPlan();
        return;
    }
}

// 向目标窗口投递消息并检查返回值：UIPI（目标窗口以管理员/更高完整性级别运行，而 PaperSpace 不是）
// 会让 PostMessage 静默失败返回 FALSE + ERROR_ACCESS_DENIED；每个 hwnd 只记一次日志。
bool PostTo(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, const wchar_t* what) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    if (PostMessageW(hwnd, msg, wp, lp)) return true;
    const DWORD err = GetLastError();
    static HWND lastHwnd = nullptr;
    static DWORD lastErr = 0;
    if (hwnd != lastHwnd || err != lastErr) {
        lastHwnd = hwnd;
        lastErr = err;
        Logf(L"[pointer] PostMessage(%s) hwnd=%p FAILED err=%lu%s", what, hwnd, err,
             err == ERROR_ACCESS_DENIED ? L" (UIPI: 目标窗口提权，需以管理员身份运行 PaperSpace)" : L"");
    }
    return false;
}

// 顶层客户区坐标 → 光标处最深层子窗口及其客户区坐标（最多下钻 8 层）
struct PointerTarget { HWND hwnd = nullptr; int x = 0; int y = 0; };
PointerTarget ResolvePointerTarget(HWND top, int x, int y) {
    PointerTarget t{top, x, y};
    for (int depth = 0; depth < 8 && t.hwnd; ++depth) {
        POINT cp{t.x, t.y};
        POINT sp{t.x, t.y};
        if (!ClientToScreen(t.hwnd, &sp)) break;
        HWND child = RealChildWindowFromPoint(t.hwnd, cp);
        if (!child || child == t.hwnd) break;
        POINT origin{0, 0};
        if (!ClientToScreen(child, &origin)) break;
        t.x = sp.x - origin.x;
        t.y = sp.y - origin.y;
        t.hwnd = child;
    }
    return t;
}

// 视线方向：local(0,0,1) * Rx(-pitch) * Ry(yaw)（先绕相机自身右轴俯仰，再绕世界 Y 偏航）。
// 顺序不能反：写成 Ry(yaw)*Rx(-pitch) 时 pitch 是绕世界 X 轴转，yaw≠0 就像素级耦合到水平方向，
// 鼠标纯上下滑 → 画面右上/左下斜着飘。
XMVECTOR LookDir(float yaw, float pitch) {
    const XMMATRIX w = XMMatrixRotationX(-pitch) * XMMatrixRotationY(yaw);
    return XMVector3Normalize(XMVector3TransformNormal(XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f), w));
}

// view = T(-pos) * Ry(-yaw) * Rx(pitch)；clip = v * view * proj
// Ry(-yaw)*Rx(pitch) 是 LookDir 的逆：right 始终水平（不滚转），pitch 只绕相机右轴。
XMMATRIX CamViewProj(const Camera& c, float tanHalfX, float tanHalfY) {
    const XMMATRIX view = XMMatrixTranslation(-c.pos.x, -c.pos.y, -c.pos.z) *
                          XMMatrixRotationY(-c.yaw) *
                          XMMatrixRotationX(c.pitch);
    const float vfovY  = 2.0f * atanf(tanHalfY);
    const float aspect = tanHalfX / tanHalfY;
    const XMMATRIX proj = XMMatrixPerspectiveFovLH(vfovY, aspect, 0.03f, 500.0f);
    return view * proj;
}

// 由主体位置/朝向求相机位姿：第一人称相机=主体；第三人称相机=主体 - fwd*0.90 + (0,0.10,0)
Camera MakeCamera(const Player& pl) {
    Camera c;
    c.yaw = pl.yaw;
    c.pitch = pl.pitch;
    if (g_firstPerson) {
        c.pos = pl.pos;
    } else {
        XMFLOAT3 f;
        XMStoreFloat3(&f, LookDir(pl.yaw, pl.pitch));
        c.pos = {pl.pos.x - f.x * kCamDist, pl.pos.y - f.y * kCamDist + kCamUp, pl.pos.z - f.z * kCamDist};
    }
    return c;
}

// ---------------- 被临时置顶窗口的持久化恢复 ----------------
// 射线/卡片指针模式会临时把目标窗口设为 TOPMOST。除内存表外同步写一份状态文件：
// 即使程序被强杀/崩溃，下次启动也能把残留置顶窗口恢复原状，避免桌面窗口层级混乱。
bool IsWindowTopmost(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    return (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
}

std::wstring TopmostStatePath() {
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    return std::wstring(tmp) + L"paperspace_topmost.flag";
}

void SaveTopmostStateFile() {
    const std::wstring path = TopmostStatePath();
    if (g_rayOrigTopmost.empty()) {
        DeleteFileW(path.c_str());
        return;
    }
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"w, ccs=UTF-8") != 0 || !f) return;
    for (const auto& kv : g_rayOrigTopmost) {
        fwprintf(f, L"%llx %d\n",
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(kv.first)),
                 kv.second ? 1 : 0);
    }
    fclose(f);
}

int RestoreAllTrackedTopmost(const wchar_t* reason) {
    if (g_rayOrigTopmost.empty()) return 0;
    int restored = 0;
    for (const auto& kv : g_rayOrigTopmost) {
        HWND h = kv.first;
        if (!h || !IsWindow(h)) continue;
        SetWindowPos(h, kv.second ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        Logf(L"[topmost] restore hwnd=%p orig_topmost=%d", h, kv.second ? 1 : 0);
        ++restored;
    }
    g_rayOrigTopmost.clear();
    SaveTopmostStateFile();
    Logf(L"[topmost] restored %d windows (%ls)", restored, reason ? reason : L"");
    return restored;
}

void RecoverStaleTopmostAtStartup() {
    const std::wstring path = TopmostStatePath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"r, ccs=UTF-8") != 0 || !f) {
        DeleteFileW(path.c_str());
        return;
    }
    int restored = 0;
    unsigned long long hnum = 0;
    int orig = 0;
    while (fwscanf_s(f, L"%llx %d", &hnum, &orig) == 2) {
        HWND h = reinterpret_cast<HWND>(static_cast<uintptr_t>(hnum));
        if (h && IsWindow(h)) {
            SetWindowPos(h, orig ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            Logf(L"[topmost] crash-recovery restore hwnd=%p orig_topmost=%d", h, orig ? 1 : 0);
            ++restored;
        }
    }
    fclose(f);
    DeleteFileW(path.c_str());
    Logf(L"[topmost] stale state file recovered (%d windows)", restored);
}

struct StrayTopmostCtx { int fixed = 0; };

BOOL CALLBACK FixStrayTopmostProc(HWND h, LPARAM lp) {
    if (!h || h == g_shell) return TRUE;
    const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    if (!(ex & WS_EX_TOPMOST)) return TRUE;
    // 只清理普通应用窗口（浏览器/资源管理器/聊天/记事本），不碰任务栏、输入法、录屏 OSD 等系统 UI。
    wchar_t cls[128] = {};
    GetClassNameW(h, cls, 128);
    const bool appClass = wcscmp(cls, L"Chrome_WidgetWin_1") == 0 ||
                          wcscmp(cls, L"CabinetWClass") == 0 ||
                          wcsncmp(cls, L"Qt5", 3) == 0 ||
                          wcscmp(cls, L"Notepad") == 0;
    if (!appClass) return TRUE;
    wchar_t title[256] = {};
    GetWindowTextW(h, title, 256);
    if (!title[0]) return TRUE;
    SetWindowPos(h, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    Logf(L"[topmost] fix stray hwnd=%p class=%ls \"%ls\"", h, cls, title);
    auto* ctx = reinterpret_cast<StrayTopmostCtx*>(lp);
    if (ctx) ++ctx->fixed;
    return TRUE;
}

int FixStrayTopmost() {
    StrayTopmostCtx ctx;
    EnumWindows(FixStrayTopmostProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.fixed;
}

// 把壳推到 z 序顶并抢前台。后台进程（终端/Trae 启动）的新窗口会被系统压到底层，且
// SetForegroundWindow 受前台锁限制；三步依次尝试：
//   ① 临时 TOPMOST→NOTOPMOST 推到 z 序顶；
//   ② SendInput 轻敲一次 Alt，让系统认为本进程“刚收到输入”，解除前台锁后再 SetForegroundWindow；
//   ③ 仍不行就 AttachThreadInput 附着到当前前台线程再抢。
// 抢到前台才能收到 WM_MOUSEWHEEL（滚轮消息按前台/光标下窗口路由）。
// ---- --wallpaper 可行性探针 ------------------------------------------------
// 经典手法（Wallpaper Engine 同款）：给 Progman 发 0x052C，让它生成一个位于图标层后面的
// WorkerW；再把我们的窗口 SetParent 进去 → 画面变成"桌面墙纸"，所有真实窗口都在它上面。
// 这样做是为了验证一条路线：壳不再是 topmost，右键菜单/对话框/输入法全部原生，
// 就不需要 owner 链、菜单 skip、亮卡、气泡这一整套补丁。
static BOOL CALLBACK FindWorkerWProc(HWND h, LPARAM lp) {
    HWND def = FindWindowExW(h, nullptr, L"SHELLDLL_DefView", nullptr);
    if (def) {
        HWND w = FindWindowExW(nullptr, h, L"WorkerW", nullptr);
        if (w) {
            *reinterpret_cast<HWND*>(lp) = w;
            return FALSE;
        }
    }
    return TRUE;
}

bool AttachShellToWallpaper(HWND shell, const RECT& rc, int w, int h, bool useProgman) {
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman) {
        Logf(L"[wallpaper] no Progman window");
        return false;
    }
    DWORD_PTR res = 0;
    SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1500, &res);
    HWND worker = nullptr;
    if (useProgman) {
        worker = progman;   // 变体 B：直接挂在 Progman 上（Progman 不随桌面重排消失）
    } else {
        EnumWindows(FindWorkerWProc, reinterpret_cast<LPARAM>(&worker));
        if (!worker) worker = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);   // Win11 变体
    }
    if (!worker) {
        Logf(L"[wallpaper] no WorkerW after 0x052C");
        return false;
    }

    LONG_PTR style = GetWindowLongPtrW(shell, GWL_STYLE);
    style = (style & ~static_cast<LONG_PTR>(WS_POPUP)) | WS_CHILD;
    SetWindowLongPtrW(shell, GWL_STYLE, style);
    SetParent(shell, worker);
    SetWindowPos(shell, nullptr, 0, 0, w, h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    // 变体 B（挂 Progman）时的 z 序：Progman 里 DefView(桌面图标) 在上、WorkerW(壁纸绘制) 在下。
    // 直接放最底会被壁纸盖住，放最上会盖住图标 —— 插到 DefView 正下方：图标在上，我们在中间，壁纸在下。
    if (useProgman) {
        HWND defView = FindWindowExW(worker, nullptr, L"SHELLDLL_DefView", nullptr);
        SetWindowPos(shell, defView ? defView : HWND_TOP, 0, 0, w, h,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    LONG_PTR ex = GetWindowLongPtrW(shell, GWL_EXSTYLE);
    ex &= ~static_cast<LONG_PTR>(WS_EX_TOPMOST);
    SetWindowLongPtrW(shell, GWL_EXSTYLE, ex);

    const HWND parent = GetParent(shell);
    const bool top = (GetWindowLongPtrW(shell, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
    Logf(L"[wallpaper] attached shell=%p worker=%p parent=%p topmost=%d monitor=(%d,%d)-(%d,%d) size=%dx%d",
         shell, worker, parent, top ? 1 : 0, rc.left, rc.top, rc.right, rc.bottom, w, h);
    return parent == worker;
}

// ---------------- --desk 桌面模式：真窗口"隐形贴片" ----------------
// 墙挂在 Progman 的最底层，任何真实顶层窗口都在它上面 → 只要窗口还在屏幕上，就必然"浮在 3D 桌面上挡事"。
// 实测（2026-12-30，Doubao 客户端 0xC03D8）：给窗口加 WS_EX_LAYERED | WS_EX_TRANSPARENT 且 alpha=0 之后，
//   ① 窗口在桌面上完全看不见；② 鼠标点击穿透（点桌面上的位置不会被它接走）；
//   ③ 但窗口尺寸/位置不变、IsWindowVisible 仍为 true，WGC 帧数继续增长（14607→14757/4s），PrintWindow 也照常拿到画面（93.8% 非黑）。
// 所以"不挡我、但场景里还是活的"是能做到的。点卡时把这个窗口揭开并激活，离开（ESC）再盖回去。
struct DeskConcealRec {
    LONG_PTR exStyle = 0;
    bool     wasLayered = false;
    bool     minimized = false;   // 兜底手法：最小化（SW_MINIMIZE），还原时 SW_SHOWNOACTIVATE
    bool     rgnEmpty = false;    // 兼容上一版状态文件：靠空裁剪区隐形的，还原时要清掉 region
    bool     offscreen = false;   // 首选手法：SetWindowPos 挪到屏幕外（见 DeskConceal 注释）
    bool     broughtBack = false; // 用户把它叫到前台时临时挪回原位，失焦再挪走
    bool     armed = false;       // 允许因"成为前台"被搬回：只有先离开过前台才置 true
    ULONGLONG concealedAtMs = 0;  // 挪走的时刻（进墙瞬间的前台窗口用它算兜底时限）
    RECT     origRect{};          // 挪走之前的原始矩形（还原、落盘、卡片布局都用它）
};
// 挪出所有显示器的坐标。Windows 自己给最小化窗口用的就是 -32000，这里借同一个值。
constexpr int kDeskOffscreenX = -32000;
constexpr int kDeskOffscreenY = -32000;
std::map<HWND, DeskConcealRec> g_concealed;
HWND   g_deskActive = nullptr;     // 当前被“揭开”的那扇窗口（其余全部隐形）

// ================= --desk 兜底：隐形状态落盘 + 独立看门狗子进程 =================
// 隐形贴片（LAYERED|TRANSPARENT alpha=0）的还原只发生在“正常退出”路径（DeskRevealAll）。
// 强杀/崩溃时不跑；explorer 重启会把 Progman 连我们的壳一起销毁，进程变“僵尸”。两层兜底：
//   1) 落盘：每次 conceal/reveal 变化都把“窗口列表 + 原始样式”写状态文件；正常退出删文件。
//   2) 看门狗：desk 启动时拉一个同 exe 子进程（--desk-watchdog=<pid>）。主进程退出后读状态文件，
//      逐个把窗口还原回原样式；若主进程是“壳被销毁”主动退出（exit code 3），再带限次重新拉起
//      主进程（新实例重新挂 Progman、重新隐形 → 完成 explorer 重启后的“重建墙”）。
std::wstring DeskStatePath() {
    wchar_t local[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) return std::wstring();
    std::wstring p = std::wstring(local) + L"\\PaperSpace\\desk_concealed";
    wchar_t prof[64] = {};
    if (GetEnvironmentVariableW(L"PAPERSPACE_PROFILE", prof, 64) > 0 && prof[0]) { p += L"_"; p += prof; }
    return p + L".txt";
}

std::wstring DeskRelaunchPath() {
    wchar_t local[MAX_PATH] = {};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) return std::wstring();
    std::wstring p = std::wstring(local) + L"\\PaperSpace\\desk_relaunch";
    wchar_t prof[64] = {};
    if (GetEnvironmentVariableW(L"PAPERSPACE_PROFILE", prof, 64) > 0 && prof[0]) { p += L"_"; p += prof; }
    return p + L".txt";
}

void DeskPersistState() {
    if (!g_deskMode) return;
    const std::wstring path = DeskStatePath();
    if (path.empty()) return;
    // 注意：用宽字符流写（ccs=UTF-16LE）。历史 bug：原先写 L"wb, ccs=UTF-8" 但用的是 fwprintf，
    // CRT 实际落的是 UTF-16LE 字节流，而读侧用窄字符 std::ifstream 解析 —— tag 永远对不上，
    // "强杀后桌面不还原"就是这么来的（本机实测：状态文件 18 条记录，看门狗读完一条也没还原）。
    // 现在读写两侧都用宽字符 FILE* + ccs=UTF-16LE。格式版本 v3：多出隐形手法与原始矩形
    //（"挪到屏幕外"的窗口，还原时必须用原始矩形把它搬回来，否则它会永远停在 -32000）。
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"w, ccs=UTF-16LE") != 0 || !f) return;
    fwprintf(f, L"v3 %zu\r\n", g_concealed.size());
    for (const auto& kv : g_concealed) {
        const int state = kv.second.offscreen ? 3 : (kv.second.minimized ? 2 : (kv.second.rgnEmpty ? 1 : 0));
        fwprintf(f, L"%016llX %016llX %d %d %d %d %d %d\r\n",
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(kv.first)),
                 static_cast<unsigned long long>(kv.second.exStyle),
                 kv.second.wasLayered ? 1 : 0,
                 state,   // 3=挪到屏幕外 2=最小化 1=空裁剪区 0=仅改扩展样式
                 kv.second.origRect.left, kv.second.origRect.top,
                 kv.second.origRect.right, kv.second.origRect.bottom);
    }
    fclose(f);
}

// 读状态文件并把窗口还原回原样式，然后删文件。返回是否处理过至少一个窗口。
// 主进程启动时（上一次实例的看门狗没来得及跑）和看门狗子进程都会用它。
bool DeskRestoreFromState(const wchar_t* why) {
    const std::wstring path = DeskStatePath();
    if (path.empty()) return false;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"r, ccs=UTF-16LE") != 0 || !f) return false;   // 没有状态文件 = 无遗留
    wchar_t tag[8] = {};
    int n = 0;
    if (fwscanf(f, L"%7ls %d", tag, &n) != 2 ||
        (wcscmp(tag, L"v3") != 0 && wcscmp(tag, L"v2") != 0 && wcscmp(tag, L"v1") != 0) ||
        n < 0 || n > 4096) {
        fclose(f);
        DeleteFileW(path.c_str());
        return false;
    }
    const bool isV3 = (wcscmp(tag, L"v3") == 0);
    const bool isV2 = isV3 || (wcscmp(tag, L"v2") == 0);
    int restored = 0;
    for (int i = 0; i < n; ++i) {
        unsigned long long hh = 0, ex = 0;
        int wasLayered = 0, hidden = 0;
        int rl = 0, rt = 0, rr = 0, rb = 0;
        if (fwscanf(f, L"%llx %llx %d", &hh, &ex, &wasLayered) != 3) break;
        if (isV2 && fwscanf(f, L"%d", &hidden) != 1) break;
        if (isV3 && fwscanf(f, L"%d %d %d %d", &rl, &rt, &rr, &rb) != 4) break;
        const HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(hh));
        if (IsWindow(hwnd)) {
            if (hidden == 1) SetWindowRgn(hwnd, nullptr, TRUE);       // 空裁剪区（上一版手法）
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, static_cast<LONG_PTR>(ex));
            if (wasLayered) SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
            // 3 = 挪到屏幕外：按原始矩形搬回来。不带激活，看门狗是在主进程死后跑，
            // 一激活就会把用户正在用的窗口压下去。
            if (hidden == 3 && rr > rl && rb > rt) {
                SetWindowPos(hwnd, nullptr, rl, rt, rr - rl, rb - rt,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                ps::SetHiddenRect(hwnd, nullptr);
            }
            // 2 = 最小化。用 SW_SHOWNOACTIVATE 从最小化恢复：不动焦点、不抢前台（同上）。
            if (hidden == 2) ShowWindow(hwnd, SW_SHOWNOACTIVATE);
            ++restored;
            Logf(L"[desk-restore] restored hwnd=%p ex=0x%016llX wasLayered=%d state=%d rect=(%d,%d)-(%d,%d) (%ls)",
                 hwnd, ex, wasLayered, hidden, rl, rt, rr, rb, why ? why : L"");
        }
    }
    fclose(f);
    DeleteFileW(path.c_str());
    DeleteFileW(DeskRelaunchPath().c_str());
    Logf(L"[desk-restore] state file consumed (%ls): restored %d/%d", why ? why : L"", restored, n);
    return restored > 0;
}

// 看门狗子进程主体：只等主进程、只还原窗口（必要时拉起），不碰渲染/输入/COM。
static int RunDeskWatchdog(DWORD mainPid) {
    Logf(L"[desk-watchdog] child up, watching main pid=%lu", mainPid);
    // 必须带 PROCESS_QUERY_LIMITED_INFORMATION：只有 SYNCHRONIZE 的句柄能 wait 但查不了退出码，
    // GetExitCodeProcess 会失败并把 code 留在 0 —— explorer 重启后看门狗因此永远判不出
    // "壳被父窗销毁(code=3)"，墙就再也重建不起来（本机实测踩过）。
    HANDLE hProc = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, mainPid);
    if (!hProc) {
        Logf(L"[desk-watchdog] OpenProcess failed err=%lu", GetLastError());
        return 2;
    }
    const DWORD wr = WaitForSingleObject(hProc, INFINITE);
    if (wr != WAIT_OBJECT_0) {
        Logf(L"[desk-watchdog] wait rc=%lu", wr);
        CloseHandle(hProc);
        return 3;
    }
    DWORD code = 0;
    GetExitCodeProcess(hProc, &code);
    CloseHandle(hProc);
    Logf(L"[desk-watchdog] main exited code=%lu", code);
    Sleep(2000);   // 给主进程正常退出时的清理/删文件留时间
    DeskRestoreFromState(L"watchdog after main exit");
    if (code != kDeskShellLostExit) return 0;
    // 主进程是“壳被父窗销毁”后主动退出的（典型：explorer 重启）→ 重建：重新拉起主进程。
    // 限次（环境变量计数，每次拉起 +1）：连拉 3 次说明环境不对（explorer 起不来？），停下来留日志。
    wchar_t cntEnv[32] = {};
    GetEnvironmentVariableW(L"PAPERSPACE_DESK_RELAUNCH", cntEnv, 32);
    const int cnt = _wtoi(cntEnv);
    if (cnt >= 3) {
        Logf(L"[desk-watchdog] relaunch count %d >= 3 -> give up rebuilding (leave windows restored)", cnt);
        return 0;
    }
    // 重建命令行 = 本 exe（带引号）+ 主进程当年的参数串。
    // 不能用自己（看门狗）的命令行去反推：那串是 "--desk-watchdog=<pid>"，既会把看门狗参数
    // 复制给新实例，又会因为原命令行里的闭合引号被带进来拼出 `"exe"" --desk-watchdog=..."`
    // 这种非法命令行（实测 CreateProcess err=87）。主进程拉起看门狗时把原始参数存进了环境变量。
    std::wstring cmd;
    {
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        wchar_t args[1024] = {};
        GetEnvironmentVariableW(L"PAPERSPACE_DESK_ARGS", args, _countof(args));
        std::wstring argsW(args);
        if (argsW.empty()) argsW = L"--desk";   // 兜底：至少还是桌面模式
        cmd = L"\"" + std::wstring(exe) + L"\" " + argsW;   // 注意 exe 后必须有空格，否则拼成 `"exe"--desk`（err=87）
    }
    // 子环境：PAPERSPACE_DESK_RELAUNCH = cnt+1
    std::wstring env;
    {
        LPWSTR raw = GetEnvironmentStringsW();
        if (raw) {
            LPWSTR p = raw;
            while (*p) { env += p; env += L'\0'; p += wcslen(p) + 1; }
            FreeEnvironmentStringsW(raw);
        }
        const std::wstring kv = L"PAPERSPACE_DESK_RELAUNCH=" + std::to_wstring(cnt + 1);
        bool replaced = false;
        for (size_t it = env.find_first_not_of(L'\0'); it != std::wstring::npos;) {
            const size_t e0 = env.find(L'\0', it);
            const std::wstring entry = env.substr(it, e0 - it);
            if (entry.rfind(L"PAPERSPACE_DESK_RELAUNCH=", 0) == 0) {
                env.replace(it, e0 - it, kv);
                replaced = true;
                break;
            }
            it = (e0 == std::wstring::npos) ? std::wstring::npos : e0 + 1;
        }
        if (!replaced) env += kv;
        env += L'\0';
    }
    Logf(L"[desk-watchdog] relaunch (%d/3) in 5s: %ls", cnt + 1, cmd.c_str());
    Sleep(5000);   // 等 explorer 把新的 Progman 造出来
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    // 直接继承看门狗自身环境（已含 PAPERSPACE_DESK_ARGS）。不用手工拼的 env 块：
    // 拼块只要少一个 \0、或顺序不对，CreateProcessW 就直接返回 ERROR_INVALID_PARAMETER(87)。
    const bool ok = CreateProcessW(nullptr, const_cast<LPWSTR>(cmd.c_str()), nullptr, nullptr, FALSE,
                                   CREATE_NO_WINDOW,
                                   nullptr, nullptr, &si, &pi);
    if (ok) {
        Logf(L"[desk-watchdog] relaunched main pid=%lu", pi.dwProcessId);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        return 0;
    }
    Logf(L"[desk-watchdog] relaunch failed err=%lu", GetLastError());
    return 1;
}

void DeskLaunchWatchdog() {
    if (!g_deskMode) return;
    // 重建用：把本进程的完整命令行写下来（看门狗拉起新实例时用）
    const std::wstring relaunchPath = DeskRelaunchPath();
    if (!relaunchPath.empty()) {
        FILE* f = nullptr;
        if (_wfopen_s(&f, relaunchPath.c_str(), L"wb, ccs=UTF-8") == 0 && f) {
            const wchar_t* cl = GetCommandLineW();
            if (cl) fwprintf(f, L"%ls\n", cl);
            fclose(f);
        }
    }
    DeskPersistState();
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    // 把本次的参数串存进环境变量，看门狗重建新实例时照抄。
    // 不能让看门狗从自己的命令行反推：那串是 "--desk-watchdog=<pid>"，会把看门狗参数复制给新实例，
    // 还会把原命令行闭合引号带进来拼成非法命令行（实测 CreateProcess err=87）。
    {
        const std::wstring full(GetCommandLineW());
        const std::wstring exeW(exe);
        const size_t pos = full.find(exeW);
        std::wstring args = (pos != std::wstring::npos) ? full.substr(pos + exeW.size()) : std::wstring();
        while (!args.empty() && (args.front() == L'"' || args.front() == L' ')) args.erase(args.begin());
        SetEnvironmentVariableW(L"PAPERSPACE_DESK_ARGS", args.c_str());
    }
    const std::wstring cmd = std::wstring(L"\"") + exe + L"\" --desk-watchdog=" + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const bool ok = CreateProcessW(exe, const_cast<LPWSTR>(cmd.c_str()), nullptr, nullptr, FALSE,
                                   CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB, nullptr, nullptr, &si, &pi);
    if (ok) {
        Logf(L"[desk-watchdog] launched, child pid=%lu main pid=%lu", pi.dwProcessId, GetCurrentProcessId());
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    } else {
        Logf(L"[desk-watchdog] launch failed err=%lu (state file still protects a manual restart)", GetLastError());
    }
}

// ================= --desk 遮挡自检：自动压制挡墙的外部全屏覆盖层 =================
// 实测根因（2026-12-30，进墙全黑 P0）：NVIDIA GeForce Overlay（CEF-OSC-WIDGET）一层全屏不透明黑面
// 压在墙纸上面 —— 壳自身 backbuffer 有内容（55.7%），屏幕采样只有 3.7%。
// 策略：desk 模式下周期采样“屏幕 vs 壳 backbuffer”：屏幕接近全黑 + backbuffer 有内容 → 有东西挡在上面。
// 枚举候选（可见/顶级/盖住主屏 ≥75%/置顶且像浮层、排除桌面自身组件），逐个 ShowWindow(SW_HIDE) 试藏，
// 藏完等一帧再采样验证：恢复了就记账（退出时还原），没恢复就放回来试下一个；全试完放弃并冷却。
struct SuppressedOverlay {
    HWND hwnd = nullptr;
    bool wasTopmost = false;
    wchar_t cls[64] = {};
};
std::vector<SuppressedOverlay> g_suppressedOverlays;
std::set<HWND> g_overlayFailed;      // 试过没用的（或藏不住的），本会话不再试
std::vector<HWND> g_overlayPending;  // 本回合的候选队列
int g_overlayPendingIdx = -1;
ULONGLONG g_overlayVerifyMs = 0;
ULONGLONG g_overlayNextTryMs = 0;
ULONGLONG g_overlayLastBlackLog = 0;

static double ScreenNonBlackFraction() {
    const HDC screen = GetDC(nullptr);
    if (!screen) return -1.0;
    const int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
    const int sw = 192, sh = 108;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = sw;
    bi.bmiHeader.biHeight = -sh;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    const HDC mem = CreateCompatibleDC(screen);
    const HBITMAP dib = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    double frac = -1.0;
    if (mem && dib && bits && StretchBlt(mem, 0, 0, sw, sh, screen, 0, 0, w, h, SRCCOPY)) {
        const auto* p = static_cast<const uint32_t*>(bits);
        size_t hit = 0;
        for (int i = 0; i < sw * sh; ++i) {
            const uint32_t c = p[i];
            if (static_cast<int>(c & 0xFF) + ((c >> 8) & 0xFF) + ((c >> 16) & 0xFF) > 51) ++hit;
        }
        frac = static_cast<double>(hit) / static_cast<double>(sw * sh);
    }
    if (dib) DeleteObject(dib);
    if (mem) DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    return frac;
}

static double BackbufferNonBlackFraction() {
    std::vector<uint8_t> bgra;
    UINT sw = 0, sh = 0;
    if (!g_renderer.CaptureBackBuffer(bgra, sw, sh)) return -1.0;
    size_t hit = 0, n = 0;
    for (size_t i = 0; i + 3 < bgra.size(); i += 8 * 4) {
        const uint8_t* p = bgra.data() + i;
        if (static_cast<int>(p[0]) + p[1] + p[2] > 51) ++hit;
        ++n;
    }
    return n ? static_cast<double>(hit) / static_cast<double>(n) : -1.0;
}

struct OverlayCandidate {
    HWND hwnd = nullptr;
    wchar_t cls[64] = {};
    bool topmost = false;
};
static BOOL CALLBACK OverlayCandidateProc(HWND hwnd, LPARAM lp) {
    auto* out = reinterpret_cast<std::vector<OverlayCandidate>*>(lp);
    if (!IsWindowVisible(hwnd) || hwnd == g_shell) return TRUE;
    WCHAR cls[64] = {};
    GetClassNameW(hwnd, cls, 64);
    const wchar_t* deny[] = { L"Progman", L"WorkerW", L"SHELLDLL_DefView", L"Shell_TrayWnd",
                              L"Shell_SecondaryTrayWnd", L"Windows.UI.Input", L"Windows.UI.Core.CoreWindow",
                              kClassName };
    for (const wchar_t* d : deny) if (lstrcmpW(cls, d) == 0) return TRUE;
    // 已知全屏覆盖层白名单：只认类名，不靠"置顶/覆盖率"去猜。
    // 本机实测 NVIDIA GeForce Overlay 的 CEF-OSC-WIDGET：ex=0x8000080（NOACTIVATE|TOOLWINDOW，**不是 TOPMOST**），
    // rect 1920x1080 在主屏 3840x2160 里只占 25% —— 按"置顶 + 覆盖率≥75%"这两条会双重漏掉它。
    static const wchar_t* kOverlayWhitelist[] = {
        L"CEF-OSC-WIDGET",          // NVIDIA GeForce Overlay
        L"OverlayWindowClass",      // RTSS / RivaTuner
        L"D3DOverlayWindow",
        L"NvContainerWindowClass",
    };
    for (const wchar_t* w : kOverlayWhitelist) {
        if (lstrcmpW(cls, w) == 0) {
            if (g_overlayFailed.count(hwnd)) return TRUE;
            for (const auto& s : g_suppressedOverlays) if (s.hwnd == hwnd) return TRUE;
            OverlayCandidate c;
            c.hwnd = hwnd;
            wcscpy_s(c.cls, cls);
            c.topmost = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
            out->push_back(c);
            return TRUE;
        }
    }
    RECT r{};
    if (!GetWindowRect(hwnd, &r)) return TRUE;
    const LONG vw = GetSystemMetrics(SM_CXSCREEN), vh = GetSystemMetrics(SM_CYSCREEN);
    const LONG ix0 = (std::max)(0L, r.left), iy0 = (std::max)(0L, r.top);
    const LONG ix1 = (std::min)(vw, r.right), iy1 = (std::min)(vh, r.bottom);
    const double cover = (ix1 > ix0 && iy1 > iy0) ? static_cast<double>((ix1 - ix0) * (iy1 - iy0)) / static_cast<double>(vw * vh) : 0.0;
    if (cover < 0.75) return TRUE;
    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    const bool topmost = (ex & WS_EX_TOPMOST) != 0;
    const bool layered = (ex & WS_EX_LAYERED) != 0;
    const bool overlayLike = (ex & (WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW)) != 0;
    if (!topmost || !(layered || overlayLike)) return TRUE;   // 只动“像浮层的置顶窗”，不动普通应用
    if (g_overlayFailed.count(hwnd)) return TRUE;
    for (const auto& s : g_suppressedOverlays) if (s.hwnd == hwnd) return TRUE;
    OverlayCandidate c;
    c.hwnd = hwnd;
    wcscpy_s(c.cls, cls);
    c.topmost = topmost;
    out->push_back(c);
    return TRUE;
}

static void OverlayShow(const SuppressedOverlay* s) {
    if (s && s->hwnd && IsWindow(s->hwnd)) {
        ShowWindow(s->hwnd, SW_SHOW);
        if (s->wasTopmost) SetWindowPos(s->hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

void DeskRestoreSuppressedOverlays(const wchar_t* why) {
    for (const auto& s : g_suppressedOverlays) {
        Logf(L"[desk-guard] restoring overlay hwnd=%p class=%ls (%ls)", s.hwnd, s.cls, why ? why : L"");
        OverlayShow(&s);
    }
    g_suppressedOverlays.clear();
    g_overlayPending.clear();
    g_overlayPendingIdx = -1;
}

void DeskOverlayGuardTick() {
    if (!g_deskMode || !g_settings.suppressOverlay || !g_shell) return;
    const ULONGLONG now = GetTickCount64();
    if (AgentNow() - g_startTick < 6000) return;    // 启动后等墙先稳定几秒
    static ULONGLONG last = 0;
    if (now - last < 3000) return;
    last = now;

    if (g_overlayPendingIdx >= 0 && static_cast<size_t>(g_overlayPendingIdx) < g_overlayPending.size()) {
        // 刚藏了一个候选：等 DWM 合成后再采样验证
        if (now < g_overlayVerifyMs) return;
        const HWND tried = g_overlayPending[g_overlayPendingIdx];
        const double f = ScreenNonBlackFraction();
        if (f >= 0.20) {
            // 挡住了的就是它：记账，退出时还原
            SuppressedOverlay s{};
            s.hwnd = tried;
            s.wasTopmost = (GetWindowLongPtrW(tried, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
            WCHAR cls[64] = {};
            GetClassNameW(tried, cls, 64);
            wcscpy_s(s.cls, cls);
            g_suppressedOverlays.push_back(s);
            g_overlayPendingIdx = -1;
            g_overlayNextTryMs = 0;
            Logf(L"[desk-guard] wall occlusion fixed by hiding hwnd=%p class=%ls (screen now %.1f%%)", tried, s.cls, f * 100.0);
            SayBubble(L"挡住了墙的覆盖层已自动隐藏（退出时自动还原）", 4000);
            return;
        }
        // 还是黑：放回来，试下一个
        Logf(L"[desk-guard] hwnd=%p did not clear the wall (screen %.1f%%) -> restore, try next",
             tried, f < 0 ? -1.0 : f * 100.0);
        g_overlayFailed.insert(tried);
        ShowWindow(tried, SW_SHOW);
        SetWindowPos(tried, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        ++g_overlayPendingIdx;
        if (static_cast<size_t>(g_overlayPendingIdx) < g_overlayPending.size()) {
            ShowWindow(g_overlayPending[g_overlayPendingIdx], SW_HIDE);
            g_overlayVerifyMs = now + 700;
        } else {
            g_overlayPendingIdx = -1;
            g_overlayNextTryMs = now + 15000;   // 全试完没用：冷却 15s 再整轮
            Logf(L"[desk-guard] all %d candidates failed; wall stays black until next check (15s cooldown)",
                 static_cast<int>(g_overlayPending.size()));
        }
        return;
    }

    // 判据只看壳自己的 backbuffer，**不看屏幕抓取**。
    // 本机实测（2026-12-30）：GDI StretchBlt 抓屏幕对 D3D flip 交换链内容不可靠 ——
    // 壳明明在出图（backbuffer 38%），ScreenNonBlackFraction 却恒为 0.0%，
    // 于是"墙被遮挡"永远成立，守卫就会去藏用户正在用的窗口。这条路径必须废弃。
    const double bbF = BackbufferNonBlackFraction();
    if (bbF < 0 || bbF >= 0.25) return;   // 墙在出图 → 什么都不用做
    if (now - g_overlayLastBlackLog > 15000) {
        g_overlayLastBlackLog = now;
        Logf(L"[desk-guard] wall backbuffer only %.1f%% -> wall itself is not rendering (not an occlusion); "
             L"leaving other windows untouched", bbF * 100.0);
    }
    // 墙自己不出图时，才清一次"已知全屏覆盖层"白名单：只认类名，不猜、不试、不碰普通应用窗口
    static bool triedOnce = false;
    if (triedOnce) return;
    triedOnce = true;
    std::vector<OverlayCandidate> cands;
    EnumWindows(OverlayCandidateProc, reinterpret_cast<LPARAM>(&cands));
    for (const auto& c : cands) {
        SuppressedOverlay s{};
        s.hwnd = c.hwnd;
        s.wasTopmost = c.topmost;
        wcscpy_s(s.cls, c.cls);
        g_suppressedOverlays.push_back(s);
        ShowWindow(c.hwnd, SW_HIDE);
        Logf(L"[desk-guard] hid known overlay hwnd=%p class=%ls (restored on exit)", c.hwnd, c.cls);
    }
    if (cands.empty()) Logf(L"[desk-guard] no known fullscreen overlay present");
}

void DeskConceal(HWND hwnd) {
    if (!g_deskMode || !hwnd || !IsWindow(hwnd)) return;
    if (hwnd == g_shell || hwnd == g_deskActive) return;
    if (g_concealed.count(hwnd)) return;
    DeskConcealRec rec;
    rec.exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    rec.wasLayered = (rec.exStyle & WS_EX_LAYERED) != 0;
    // 隐形手法（2026-12-30 第二次定稿）：「挪到屏幕外」优先，最小化兜底。
    // 前两版被三次实测否掉（alpha=0 假成功 / 空 region 被 DWM 补色块 / SW_HIDE 被 watcher 丢弃），
    // 之后一度定「最小化」——它三件事都成立，但代价是卡面只能给灰卡：DWM 会废弃最小化窗口的表面，
    // WGC 与 PrintWindow 都拿不到内容。
    // 「挪到屏幕外」不一样：窗口表面不被废弃，本机实测 PrintWindow 仍能抓完整画面
    // （mspaint 非黑 99.9%、Cherry Studio 100%，与可见时逐项相同），且 IsWindowVisible=true、
    // IsIconic=false、应用不会自己纠回位置 —— 屏幕上看不见、watcher 不丢、卡片能上真画面。
    // 少数不接受 SetWindowPos 的窗口（独占全屏/特殊外壳）退回最小化。
    RECT rc{};
    const bool gotRect = GetWindowRect(hwnd, &rc) && rc.right > rc.left && rc.bottom > rc.top;
    bool moved = false;
    if (gotRect) {
        moved = SetWindowPos(hwnd, nullptr, kDeskOffscreenX, kDeskOffscreenY,
                             rc.right - rc.left, rc.bottom - rc.top,
                             SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING) != FALSE;
        if (moved) {
            rec.offscreen = true;
            rec.origRect = rc;
            rec.concealedAtMs = GetTickCount64();
            ps::SetHiddenRect(hwnd, &rc);   // 枚举时用它当"真实位置"，否则卡片会按 -32000 排到屏幕外
        }
    }
    if (!moved) {
        if (rec.rgnEmpty) SetWindowRgn(hwnd, nullptr, TRUE);   // 清掉上一版留下的空裁剪区
        ShowWindow(hwnd, SW_MINIMIZE);
        rec.minimized = IsIconic(hwnd) != FALSE;
    }
    g_concealed[hwnd] = rec;
    DeskPersistState();   // 隐形状态落盘：强杀/崩溃后由看门狗子进程照单还原
}

void DeskReveal(HWND hwnd) {
    auto it = g_concealed.find(hwnd);
    if (it == g_concealed.end()) return;
    const DeskConcealRec rec = it->second;   // 先拷一份：下面要 erase，不能再用迭代器里的引用
    if (IsWindow(hwnd)) {
        if (rec.rgnEmpty) SetWindowRgn(hwnd, nullptr, TRUE);   // 清掉裁剪区，让窗口重新绘制
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, rec.exStyle);
        if (rec.wasLayered) SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
        if (rec.offscreen) {
            SetWindowPos(hwnd, nullptr, rec.origRect.left, rec.origRect.top,
                         rec.origRect.right - rec.origRect.left,
                         rec.origRect.bottom - rec.origRect.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            ps::SetHiddenRect(hwnd, nullptr);
        }
        if (rec.minimized) ShowWindow(hwnd, SW_RESTORE);        // 用户点卡：还原并激活
    }
    g_concealed.erase(it);
    DeskPersistState();
}

// 把"当前已被隐形"的标记回写到窗口列表。CapturePool 据此把这些窗口从 WGC 切到 PrintWindow：
// 隐形窗口 DWM 不再合成，WGC 停帧 + surface 被清空会让卡片永远是空白（实测确认）。
void MarkConcealed(std::vector<WindowInfo>& ws) {
    for (auto& w : ws) w.concealed = (g_concealed.find(w.hwnd) != g_concealed.end());
}

void DeskRevealAll(const wchar_t* why) {
    // 先还原被遮挡自检压制的外部覆盖层：它和隐形贴片是两条独立的账，可能只有这一条有货
    DeskRestoreSuppressedOverlays(why);
    if (g_concealed.empty()) return;
    Logf(L"[desk] reveal-all (%ls) n=%zu", why, g_concealed.size());
    // 不能在遍历 g_concealed 时直接调 DeskReveal —— 它会 erase 当前元素，迭代器当场失效。
    std::vector<HWND> all;
    all.reserve(g_concealed.size());
    for (const auto& kv : g_concealed) all.push_back(kv.first);
    for (HWND h : all) DeskReveal(h);
    g_concealed.clear();
}

// 每帧节流调用：把场景里的可抓窗口全部盖成隐形，已消失的清账
void DeskConcealTick(const std::vector<WindowInfo>& wins) {
    if (!g_deskMode) return;
    // "离开即盖回"：被揭开的那扇窗口一旦不再是前台（用户点了别处/切了虚拟桌面/ESC 生效），
    // 立刻让它回到隐形让位，不依赖 ESC 一定能被本进程读到。
    if (g_deskActive && GetForegroundWindow() != g_deskActive) {
        Logf(L"[desk] active lost foreground fg=%p was=%p -> conceal back", GetForegroundWindow(), g_deskActive);
        g_deskActive = nullptr;
    }
    static ULONGLONG last = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - last < 400) return;
    last = now;
    // 挪到屏幕外的窗口，用户从任务栏 / Alt+Tab 把它叫到前台时，它在屏幕外就"点了没反应"。
    // 但也不能"只要它是前台就搬回来" —— 进墙那一刻必有一个窗口是前台，那样它会一直浮在墙上，
    // 墙就白做了（本机实测第一次跑就踩到：元宝整窗浮在墙中间）。
    // 所以用 armed 区分：只有"先离开过前台、之后又成为前台"才算用户主动叫回。
    {
        const HWND fg = GetForegroundWindow();
        const HWND fgRoot = fg ? GetAncestor(fg, GA_ROOT) : nullptr;
        for (auto& kv : g_concealed) {
            if (!kv.second.offscreen || !IsWindow(kv.first)) continue;
            const bool isFg = (fgRoot == kv.first);
            const RECT& r = kv.second.origRect;
            if (!isFg) kv.second.armed = true;   // 离开过前台，之后被叫回就算用户主动
            if (isFg && kv.second.armed && !kv.second.broughtBack) {
                SetWindowPos(kv.first, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                kv.second.broughtBack = true;
                Logf(L"[desk] offscreen hwnd=%p came to foreground -> brought back on screen", kv.first);
            } else if (!isFg && kv.second.broughtBack) {
                SetWindowPos(kv.first, nullptr, kDeskOffscreenX, kDeskOffscreenY,
                             r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
                kv.second.broughtBack = false;
                Logf(L"[desk] offscreen hwnd=%p lost foreground -> sent offscreen again", kv.first);
            } else if (isFg && !kv.second.armed && !kv.second.broughtBack &&
                       kv.second.concealedAtMs && now - kv.second.concealedAtMs > 5000) {
                // 进墙时就在前台的窗口：先让它安静待在屏幕外（墙要干净）；但用户可能是想继续用它，
                // 5 秒内前台一直没变化、也没有别的窗口接手，就搬回来兜底，避免"点了没反应"。
                SetWindowPos(kv.first, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                kv.second.broughtBack = true;
                Logf(L"[desk] offscreen hwnd=%p stayed foreground 5s -> brought back (fallback)", kv.first);
            }
        }
    }
    size_t newly = 0;
    for (const auto& w : wins) {
        // 注意：墙上有些窗口会被 watcher 标成 otherDesktop（capturable=false），它们同样是真窗口、同样会挡桌面，
        // 所以按 "capturable || otherDesktop" 一起盖，弹层（isPopup，右键菜单/下拉）不碰。
        if (!(w.capturable || w.otherDesktop) || w.isPopup) continue;
        if (w.hwnd == g_deskActive) { DeskReveal(w.hwnd); continue; }
        if (!g_concealed.count(w.hwnd)) ++newly;
        DeskConceal(w.hwnd);
    }
    for (auto it = g_concealed.begin(); it != g_concealed.end();) {
        if (!IsWindow(it->first)) {
            ps::SetHiddenRect(it->first, nullptr);   // 窗口没了，别把它的原始矩形留在注册表里
            it = g_concealed.erase(it);
        } else {
            ++it;
        }
    }
    // 进墙后把前台交还给壳：否则"进墙时正在用"的那扇窗口会一直占着前台，下面的兜底又会把它
    // 搬回屏幕，墙上就莫名跳出一个窗口。只在"本轮新盖了窗口"时尝试一次，避免每帧刷、抖任务栏。
    // SetForegroundWindow 在本进程不拥有前台时会被系统直接拒（实测 ok=0），所以要依次退：
    // ① 直接 SetForegroundWindow → ② AttachThreadInput 共享输入队列后再设 → ③ SwitchToThisWindow。
    if (newly) {
        const HWND fgRoot = GetForegroundWindow() ? GetAncestor(GetForegroundWindow(), GA_ROOT) : nullptr;
        if (fgRoot && g_concealed.count(fgRoot) && fgRoot != g_deskActive && g_shell) {
            BOOL ok = SetForegroundWindow(g_shell);
            const wchar_t* how = L"plain";
            if (!ok) {
                const DWORD fgTid = GetWindowThreadProcessId(fgRoot, nullptr);
                const DWORD myTid = GetCurrentThreadId();
                if (fgTid && fgTid != myTid && AttachThreadInput(myTid, fgTid, TRUE)) {
                    ok = SetForegroundWindow(g_shell);
                    AttachThreadInput(myTid, fgTid, FALSE);
                    how = L"attach-thread-input";
                }
            }
            if (!ok || GetForegroundWindow() == fgRoot) {
                SwitchToThisWindow(g_shell, TRUE);
                ok = (GetForegroundWindow() != fgRoot);
                how = L"switch-to-this-window";
            }
            if (!ok) {
                // 壳是壁纸下的子窗，上面三种都被前台锁拒（实测全 ok=0）。沿用 ActivateWindow 里
                // 已验证过的老办法：轻敲一次 Alt 让系统认为"本进程刚收到输入"，再抢前台；
                // 抢到的会落在壳的顶层祖先（Progman/WorkerW，即桌面）身上，墙就不会被压着。
                INPUT in[2]{};
                in[0].type = INPUT_KEYBOARD; in[0].ki.wVk = VK_MENU;
                in[1].type = INPUT_KEYBOARD; in[1].ki.wVk = VK_MENU; in[1].ki.dwFlags = KEYEVENTF_KEYUP;
                SendInput(2, in, sizeof(in[0]));
                g_suppressAltUntil = GetTickCount64() + 250;
                SetForegroundWindow(g_shell);
                ok = (GetForegroundWindow() != fgRoot);
                how = L"tap-alt";
            }
            Logf(L"[desk] foreground was concealed window %p -> hand off to shell ok=%d via=%ls",
                 fgRoot, ok ? 1 : 0, how);
        }
    }
    if (newly) Logf(L"[desk] conceal +%zu (total=%zu active=%p)", newly, g_concealed.size(), g_deskActive);
}

// --desk 的"接管/交还"开关：墙是桌面本身，默认绝不能把系统光标锁死（否则用户整台电脑都动不了）。
// only arm=1（默认 Ctrl+Alt+Space，设置页可改绑）时才 Capture：此时才有准星、才能转头/点卡；点卡揭开真窗或按 ESC 立刻交还。
// 接管键的系统注册：带修饰键的组合必须 RegisterHotKey 抢下来，否则 Windows 会自己吃掉
// Alt+Space（弹出"任务切换/系统菜单"覆盖层，全屏黑、还卡住不走 —— 实测就是"来回切有 bug"的真因）。
// 改绑时先 UnregisterHotKey 再按新键位注册；只能绑单键（不带修饰键）时没法注册，退回逐帧读键态。
bool RegisterOneHotkey(UINT id, const ps::KeyBinding& k, const wchar_t* tag, const wchar_t* name) {
    UnregisterHotKey(g_shell, id);
    if (ps::IsUnbound(k)) {
        Logf(L"[hotkey] %ls=未绑定（不占键），已注销该热键 (%ls)", tag, name);
        return false;
    }
    if (k.vk == 0 || k.mods == 0) {
        Logf(L"[hotkey] %ls=%ls 无修饰键/无主键，改用逐帧读键态 (%ls)", tag,
             ps::FormatBinding(k).c_str(), name);
        return false;
    }
    UINT mods = 0;
    if (k.mods & ps::kBindingModCtrl) mods |= MOD_CONTROL;
    if (k.mods & ps::kBindingModAlt) mods |= MOD_ALT;
    if (k.mods & ps::kBindingModShift) mods |= MOD_SHIFT;
    const bool ok = RegisterHotKey(g_shell, id, mods | MOD_NOREPEAT, k.vk) != 0;
    Logf(L"[hotkey] %ls=%ls RegisterHotKey ok=%d (%ls)", tag, ps::FormatBinding(k).c_str(), ok ? 1 : 0, name);
    return ok;
}

bool RegisterSceneToggleHotkey() {
    // 四颗键一起按当前键位重注册：接管/交还（双向）、回到场景（单向）、重新加载场景窗口、收起墙。
    // 改绑任意一颗后都走这里，免得只重注册了一颗、另一颗还挂在旧组合上。
    const bool ok = RegisterOneHotkey(kHotkeyToggle, g_settings.sceneToggleKey, L"sceneToggle", L"接管/交还");
    g_hotEnterSceneOk = RegisterOneHotkey(kHotkeyEnterScene, g_settings.enterSceneKey, L"enterScene", L"回到场景");
    g_hotReloadSceneOk = RegisterOneHotkey(kHotkeyReloadScene, g_settings.reloadSceneKey, L"reloadScene", L"重新加载窗口");
    g_hotHideWallOk = RegisterOneHotkey(kHotkeyHideWall, g_settings.hideWallKey, L"hideWall", L"收起墙");
    return ok;
}

void DeskArmToggle() {
    if (!g_deskMode) return;
    g_deskArmed = !g_deskArmed;
    if (g_deskArmed) {
        // 回到墙里时，把上一次揭开的那扇真窗口重新盖成隐形贴片。
        // 否则"点卡 → 真窗上台 → 再按切换键回墙"这一趟，真窗会继续压着墙，看起来像"切不回去"。
        if (g_deskActive) {
            DeskReveal(g_deskActive);
            g_deskActive = nullptr;
            Logf(L"[desk] re-conceal revealed window on arm");
        }
        g_input.Capture(g_shell);
        g_prevLButton = true;   // 接管瞬间的残留按键不当成一次点击
    } else {
        g_input.Release();
    }
    Logf(L"[desk] arm=%d (%ls 切换；arm 时抓光标可转头/点卡)", g_deskArmed ? 1 : 0,
         ps::FormatBinding(g_settings.sceneToggleKey).c_str());
    // 头顶气泡把"现在能按什么"直接摆在墙上：桌面模式下用户看不到任何窗口提示，不知道按哪颗键
    const std::wstring key = ps::FormatBinding(g_settings.sceneToggleKey);
    if (g_deskArmed) {
        SayBubble(L"墙里：移动鼠标转头，点屏幕正中打开卡片；再按 " + key + L" 回桌面", 4200);
    } else {
        SayBubble(L"桌面：鼠标归你。按 " + key + L" 回墙里（设置→键位可改绑）", 4200);
    }
}

void BringShellFront() {
    ShowWindow(g_shell, SW_SHOW);
    // 墙纸态（--wallpaper / --desk）：壳是 Progman 的子窗，置顶/抢前台会把它从墙纸层拉出来，直接破坏桌面形态。
    if (g_wallpaperMode || g_deskMode) return;
    // 壳是“全屏置顶 3D 壳”：恢复前台时保持 WS_EX_TOPMOST，不能先置顶再取消，
    // 否则残留的置顶目标窗口会盖在 3D 十字准星场景上面（用户看到的“十字键时才有浮窗”）。
    SetWindowPos(g_shell, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

    if (GetForegroundWindow() != g_shell) {
        INPUT in[2]{};
        in[0].type = INPUT_KEYBOARD;
        in[0].ki.wVk = VK_MENU;
        in[1].type = INPUT_KEYBOARD;
        in[1].ki.wVk = VK_MENU;
        in[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, in, sizeof(INPUT));
        g_suppressAltUntil = GetTickCount64() + 250;
        SetForegroundWindow(g_shell);
    }
    if (GetForegroundWindow() != g_shell) {
        const HWND fg = GetForegroundWindow();
        const DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
        const DWORD myTid = GetCurrentThreadId();
        if (fgTid && fgTid != myTid) {
            AttachThreadInput(myTid, fgTid, TRUE);
            BringWindowToTop(g_shell);
            SetForegroundWindow(g_shell);
            SetFocus(g_shell);
            AttachThreadInput(myTid, fgTid, FALSE);
        }
    }
    Logf(L"[front] fg=%p shell=%p ok=%d", GetForegroundWindow(), g_shell, GetForegroundWindow() == g_shell ? 1 : 0);
}

void RestoreTopWindow() {
    if (g_ptrTopHwnd && IsWindow(g_ptrTopHwnd)) {
        auto it = g_rayOrigTopmost.find(g_ptrTopHwnd);
        const bool wasTopmost = (it != g_rayOrigTopmost.end()) && it->second;
        SetWindowPos(g_ptrTopHwnd, wasTopmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    RestoreAllTrackedTopmost(L"restore_top_window");
    g_ptrTopHwnd = nullptr;
    g_ptrLeftDown = false;
    g_ptrDragHwnd = nullptr;
}

void LogModeSwitch(const wchar_t* from, const wchar_t* to, const wchar_t* reason) {
    const unsigned long long seq = ++g_modeSeq;
    const HWND fg = GetForegroundWindow();
    Logf(L"[selfcheck] MODE_SWITCH{from=%ls, to=%ls, reason=%ls, shell_visible=%d, fg_hwnd=0x%llX, seq=%llu}",
         from, to, reason, g_shellShown ? 1 : 0, reinterpret_cast<unsigned long long>(fg), seq);
}

void LogShellHidden(const wchar_t* reason) {
    const unsigned long long seq = ++g_modeSeq;
    const HWND fg = GetForegroundWindow();
    Logf(L"[selfcheck] SHELL_HIDDEN{reason=%ls, shell_visible=%d, fg_hwnd=0x%llX, seq=%llu}",
         reason, g_shellShown ? 1 : 0, reinterpret_cast<unsigned long long>(fg), seq);
}

void AddTrayIcon() {
    if (g_trayAdded || !g_shell) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_shell;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kMsgTrayIcon;
    nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    lstrcpynW(nid.szTip, L"PaperSpace：点击唤回 3D 壳（Ctrl+Alt+Space）", 128);
    if (Shell_NotifyIconW(NIM_ADD, &nid)) {
        g_tray = nid;
        g_trayAdded = true;
        Logf(L"[selfcheck] TRAY_ADD{ok=1}");
    } else {
        Logf(L"[selfcheck] TRAY_ADD{ok=0, err=%lu}", GetLastError());
    }
}

void RemoveTrayIcon() {
    if (!g_trayAdded) return;
    Shell_NotifyIconW(NIM_DELETE, &g_tray);
    g_trayAdded = false;
    Logf(L"[selfcheck] TRAY_REMOVE{ok=1}");
}

void ExitPointerMode();
void ExitRayPointer();
void EnterSettings(const wchar_t* why);
void LeaveSettingsToScene();
void RebuildSettingsSrv();
void ApplySettingsAction(int id);
void StartKeyCapture(int action);
void CancelKeyCapture(const wchar_t* why);
void PollKeyCapture();

// 自动平铺浏览器窗口（真实桌面）：只在场景重新出现时做，避免用户摆好窗口后被反复打乱。
void AutoTileBrowsersIfEnabled(const wchar_t* why) {
    if (!g_settings.autoTileBrowsers) {
        Logf(L"[tile] auto skipped (auto_tile_browsers=0) why=%ls", why ? why : L"");
        return;
    }
    const TileReport r = TileBrowserWindows(g_shell);
    Logf(L"[tile] auto(%ls) -> %ls", why ? why : L"", r.message.c_str());
}

// 敲一次系统级 Win+Ctrl+←/→（虚拟桌面左右切换）。keybd_event 必须成对发 KEYUP，
// 否则修饰键会卡在按下状态（之后整台机器的输入都会带 Win/Ctrl）。
static void TapWinCtrlArrow(bool left) {
    const BYTE vk = (BYTE)(left ? VK_LEFT : VK_RIGHT);
    // 修饰键必须比方向键早一点点按下：一古脑发完，系统收到方向键时还认为没按住 Win+Ctrl，
    // 于是被当成普通左/右箭头（实测：不加延时 5 次全失败）。
    keybd_event((BYTE)VK_LWIN, 0, 0, 0);
    Sleep(30);
    keybd_event((BYTE)VK_CONTROL, 0, 0, 0);
    Sleep(30);
    keybd_event(vk, 0, 0, 0);
    Sleep(40);
    keybd_event(vk, 0, KEYEVENTF_KEYUP, 0);
    Sleep(30);
    keybd_event((BYTE)VK_CONTROL, 0, KEYEVENTF_KEYUP, 0);
    Sleep(20);
    keybd_event((BYTE)VK_LWIN, 0, KEYEVENTF_KEYUP, 0);
}

// 把用户送回墙所在的虚拟桌面（壳是 WS_EX_TOOLWINDOW、不属于任何桌面，只在这儿可见）。
// 只走公开行为：模拟系统快捷键 Win+Ctrl+←/→，逐张试到回到出生桌面为止（最多 5 步）。
// 不用未公开的 IVirtualDesktopManagerInternal::SwitchDesktop —— 那玩意儿每次 Windows 更新都可能变。
bool ReturnToBirthDesktop(const wchar_t* why) {
    if (!g_birthDesktopPinned) {
        Logf(L"[vdesk] return_birth(%ls): birth desktop unknown, cannot switch", why ? why : L"");
        return false;
    }
    GUID cur{};
    if (!ps::GetCurrentDesktopId(&cur)) {
        Logf(L"[vdesk] return_birth(%ls): cannot read current desktop id", why ? why : L"");
        return false;
    }
    if (memcmp(&cur, &g_birthDesktop, sizeof(GUID)) == 0) {
        g_offBirthDesktop = false;   // 本来就在出生桌面：顺手把"离开"标志清干净
        return true;
    }
    // 有界双向扫描：先往上次成功过的方向找（最多 6 步），再反方向兜（最多 6 步）。
    // 出生桌面在右侧（用户从别处切到墙的右边）时，老的"先左 3 后右 2"会走空。
    static int lastGoodDir = -1;   // -1 向左，+1 向右
    int steps = 0;
    GUID last{};
    for (int pass = 0; pass < 2; ++pass) {
        const bool left = (pass == 0) ? (lastGoodDir < 0) : (lastGoodDir > 0);
        for (int i = 0; i < 6; ++i) {
            TapWinCtrlArrow(left);
            Sleep(180);
            ++steps;
            GUID got{};
            if (!ps::GetCurrentDesktopId(&got)) continue;   // 读不出来不算走错，继续试
            last = got;
            if (memcmp(&got, &g_birthDesktop, sizeof(GUID)) == 0) {
                g_offBirthDesktop = false;
                lastGoodDir = left ? -1 : 1;
                Logf(L"[vdesk] return_birth(%ls) -> back on birth desktop after %d step(s)", why ? why : L"", steps);
                return true;
            }
        }
    }
    Logf(L"[vdesk] return_birth(%ls): still not on birth desktop after %d steps (birth=%08X cur=%08X)",
         why ? why : L"", steps, g_birthDesktop.Data1, last.Data1);
    return false;
}

void ToggleShell() {
    // 用户正在别的虚拟桌面上：壳已经被收起来了。这里不再像旧版那样静默拒绝（按了等于没反应），
    // 而是先把用户送回墙所在的桌面，再照常把墙亮起来。
    if (g_offBirthDesktop && !g_shellShown) {
        if (!ReturnToBirthDesktop(L"toggle_show")) {
            SayBubble(L"墙在桌面 1：按 Win+Ctrl+← 切回去就有了", 2600);
            return;
        }
    }
    // 任何隐藏/切桌面路径都必须先完整退出射线模式：否则目标窗口会留在置顶层/空白光标不恢复，
    // 壳一隐藏就变成用户看到的“浮窗”。
    if (g_mode == InputMode::RayPointer) ExitRayPointer();
    else if (g_mode == InputMode::CardPointer) ExitPointerMode();
    RestoreTopWindow();
    const bool wasShown = g_shellShown;
    g_shellShown = !g_shellShown;
    g_mode = InputMode::Scene;
    g_ptrDragHwnd = nullptr;
    if (g_shellShown) {
        g_manualHideWall = false;   // 用户主动把墙叫回来 → 不再算"手动收起"
        g_appActive = false;
        g_prevEscInApp = false;
        BringShellFront();
        g_input.Capture(g_shell);
        g_prevLButton = true;   // 避免拉起瞬间的残留按键被当成点击
        // 回到场景：桌面上的浏览器窗口先铺开，避免它们互相遮挡（被完全盖住的浏览器会停止出帧）
        AutoTileBrowsersIfEnabled(L"toggle_show");
        LogModeSwitch(wasShown ? L"3D" : L"hidden", L"3D", L"toggle_show");
    } else {
        g_input.Release();
        ShowWindow(g_shell, SW_HIDE);
        g_prevEscDesktop = KeyDown(VK_ESCAPE);   // 隐藏后处于桌面逻辑：ESC 需重新按一次才退出程序
        LogModeSwitch(L"3D", L"hidden", L"toggle_hide");
        LogShellHidden(L"toggle_hide");
    }
    Logf(L"shell toggled -> %s", g_shellShown ? L"shown" : L"hidden");
}

// 退出 3D 十字键控制 → 回到普通桌面鼠标逻辑：壳隐藏、光标恢复正常，程序仍在后台
// （桌面逻辑下：再按一次 ESC 才退出程序；Ctrl+Alt+Space 随时回到 3D）
void EnterDesktopLogic(const wchar_t* why) {
    if (g_mode == InputMode::RayPointer) ExitRayPointer();
    else if (g_mode == InputMode::CardPointer) ExitPointerMode();
    RestoreTopWindow();
    RestoreAllTrackedTopmost(L"desktop_logic");
    if (g_settings.fixStrayTopmostOnDesktop) {
        const int fixed = FixStrayTopmost();
        if (fixed > 0) Logf(L"[topmost] desktop cleanup fixed %d stray topmost windows", fixed);
    }
    g_mode = InputMode::Scene;
    g_ptrDragHwnd = nullptr;
    g_input.Release();
    ShowWindow(g_shell, SW_HIDE);
    g_shellShown = false;
    g_appActive = false;
    g_prevEscDesktop = true;   // 当前这次 ESC 不算“第二次”，必须松开再按
    g_prevLButton = true;
    Logf(L"[exit] %s -> desktop logic (still running=%d; Ctrl+Alt+Space = back to 3D)", why,
         g_settings.keepInTray ? 1 : 0);
    LogModeSwitch(L"3D", L"hidden", why);
    LogShellHidden(why);
    if (!g_settings.keepInTray) {
        Logf(L"[exit] keep_in_tray=0 -> quit PaperSpace after restoring desktop windows");
        g_running = false;
    }
}

// 「收起墙（回裸桌面）」：把 3D 墙整个收掉露出真实桌面，再按一次放回来。
// 多虚拟桌面的自动收墙走主循环守卫；这个键管"我就在出生桌面、现在想看裸桌面"。
// --desk / --wallpaper 没有独立壳（墙就是桌面层），按键无意义，直接提示。
void ToggleHideWall() {
    if (g_deskMode || g_wallpaperMode) {
        SayBubble(L"墙纸层模式没有可收起的壳：墙就是桌面本身", 2600);
        Logf(L"[vdesk] hideWall ignored: deskMode=%d wallpaper=%d", g_deskMode ? 1 : 0, g_wallpaperMode ? 1 : 0);
        return;
    }
    // 判据用"墙此刻到底看不看得见"（g_shellShown），不能只看 g_manualHideWall 猜：
    // 用户在别的虚拟桌面/点了真窗口时，壳早被守卫收起来了，此时按这个键应当等价于"把墙叫回来"
    // （ToggleShell 会先切回出生桌面）。老写法只把 g_manualHideWall 置真、屏幕毫无变化，
    // 用户感知就是"按了没反应"。
    if (!g_shellShown) {
        g_manualHideWall = false;
        g_shellWantShown = true;
        Logf(L"[vdesk] hideWall key -> wall not visible, bring it back (offBirthDesktop=%d shown=%d)",
             g_offBirthDesktop ? 1 : 0, g_shellShown ? 1 : 0);
        ToggleShell();
        return;
    }
    g_manualHideWall = true;
    g_shellWantShown = false;   // 手动收起 → 之后从别的桌面切回来也不再自动弹墙，直到用户按一次放回来
    Logf(L"[vdesk] hideWall key -> hide shell (was shown=%d)", g_shellShown ? 1 : 0);
    if (g_shellShown) EnterDesktopLogic(L"hide_wall_key");
}

// 激活真实窗口：Release 光标（剪切解除、系统鼠标恢复显示）→ SetForegroundWindow(目标)
// （此刻本进程仍在前台，不会被前台锁拒）→ 隐藏壳。之后用户在真实窗口里用原版鼠标/键盘操作
// （桌面逻辑）；按 ESC 退出十字键/操作状态，回到普通桌面逻辑，再按一次 ESC 才退出程序。
void ActivateWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    if (g_deskMode) {
        // 桌面模式：把要用的这扇窗口从“隐形贴片”揭出来（保留其他窗口继续隐形），
        // 壳是墙纸层、不隐藏（隐藏了墙会跟着消失一帧）。
        if (!ps::IsWindowOnCurrentDesktop(hwnd)) {
            // 卡片上的窗口可能在别的虚拟桌面（cloak 状态）：先搬到本桌面，否则揭开也看不见。
            const bool moved = ps::MoveWindowToThisDesktop(hwnd);
            Logf(L"[desk] activate: window was on another virtual desktop, moved=%d hwnd=%p", moved ? 1 : 0, hwnd);
            if (!moved) {
                // 搬不动就坚决不揭开：揭开的窗口在别的桌面是 DWM cloaked 的——“看不见但会抢前台”，
                // 用户感知就是“点了没反应 + 墙回不去”。保持隐形，把原因直接说在墙上。
                SayBubble(L"这扇窗口在另一个虚拟桌面，切不过来：先 Win+← / Win+→ 切过去，再回墙里点卡", 4500);
                Logf(L"[desk] activate: cross-virtual-desktop move failed -> leave concealed, no reveal hwnd=%p", hwnd);
                return;
            }
        }
        g_deskActive = hwnd;
        DeskReveal(hwnd);
    }
    g_mode = InputMode::Scene;
    g_ptrDragHwnd = nullptr;
    g_input.Release();
    const BOOL ok = SetForegroundWindow(hwnd);
    if (!ok && g_deskMode) {
        // 墙纸态壳是 Progman 子窗，本进程不在前台 → 前台锁会拒绝。沿用 BringShellFront 的老办法：
        // 轻敲一次 Alt 让系统认为"本进程刚收到输入"，再 AttachThreadInput 抢一次前台。
        INPUT in[2]{};
        in[0].type = INPUT_KEYBOARD; in[0].ki.wVk = VK_MENU;
        in[1].type = INPUT_KEYBOARD; in[1].ki.wVk = VK_MENU; in[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, in, sizeof(in[0]));
        g_suppressAltUntil = GetTickCount64() + 250;
        SetForegroundWindow(hwnd);
        if (GetForegroundWindow() != hwnd) {
            const HWND fgNow = GetForegroundWindow();
            const DWORD fgTid = fgNow ? GetWindowThreadProcessId(fgNow, nullptr) : 0;
            const DWORD myTid = GetCurrentThreadId();
            if (fgTid && fgTid != myTid) {
                AttachThreadInput(myTid, fgTid, TRUE);
                BringWindowToTop(hwnd);
                SetForegroundWindow(hwnd);
                SetFocus(hwnd);
                AttachThreadInput(myTid, fgTid, FALSE);
            }
        }
        Logf(L"[desk] activate focus retry: fg=%p targetOk=%d", GetForegroundWindow(), GetForegroundWindow() == hwnd ? 1 : 0);
    }
    if (!g_deskMode) {
        ShowWindow(g_shell, SW_HIDE);
        g_shellShown = false;
    }
    g_appActive = true;
    g_prevEscInApp = KeyDown(VK_ESCAPE);   // 需要重新按一次 ESC 才退出
    const HWND fg = GetForegroundWindow();
    Logf(L"[activate] target=%p SetForegroundWindow=%d fg=%p ok=%d (desktop logic; ESC=leave crosshair)", hwnd,
         ok ? 1 : 0, fg, fg == hwnd ? 1 : 0);
    LogModeSwitch(L"3D", L"desktop_active", L"activate_real_window");
    LogShellHidden(L"activate_real_window");
}

// 在真实窗口里按了 ESC：从“真实窗口操作”返回 3D 壳（选4 路径）。
// 回到 3D 后，再按 ESC 才按原规则进入桌面逻辑/退出程序。
void ReturnTo3DFromActivatedWindow() {
    // 被激活的窗口可能在别的虚拟桌面（用户点的是跨桌面卡片）：在那张桌面上直接亮壳，
    // 墙就会"闪一下又被守卫收走"（表现：按 ESC 回场景没效果/在场景反复切）。
    // 先切回出生桌面再亮壳；切不回来就把原因说清楚，人留在原窗口。
    if (g_offBirthDesktop && !g_deskMode && !g_wallpaperMode) {
        if (!ReturnToBirthDesktop(L"esc_from_active")) {
            SayBubble(L"墙在桌面 1：按 Win+Ctrl+← 切回去，再按 ESC 回场景", 3000);
            return;
        }
    }
    g_appActive = false;
    g_mode = InputMode::Scene;
    g_ptrDragHwnd = nullptr;
    g_shellShown = true;
    if (g_deskMode) {
        g_deskActive = nullptr;   // 下一拍 DeskConcealTick 会把它重新盖成隐形
    }
    BringShellFront();
    g_input.Capture(g_shell);
    g_prevLButton = true;
    g_prevRButton = false;
    g_wheelAccum = 0;
    g_prevEscDesktop = KeyDown(VK_ESCAPE);
    Logf(L"[exit] ESC in activated window -> return to 3D shell (foreground ok=%d)",
         GetForegroundWindow() == g_shell ? 1 : 0);
    LogModeSwitch(L"desktop_active", L"3D", L"esc_return_to_3d");
}

// 「回到场景」单向键（设置页可改绑，默认 Ctrl+Alt+1）：
// 跟 Ctrl+Alt+Space 那个双向开关相反——这个只进不退，已在场景里就是无动作，连按几次也不会被踢回桌面。
// 覆盖三种"人还在外面"的状态：①3D 壳被隐藏（桌面逻辑）②桌面墙没接管 ③正在用某扇真实窗口（--desk 揭开态）。
void EnterSceneFromDesktop(const wchar_t* why) {
    if (g_selfTest || g_mode == InputMode::Settings) return;   // 设置页有自己的「返回 3D 场景」按钮
    // 用户人在别的虚拟桌面上：这里同样不能把墙叫出来（壳已经收起、热键仍全局有效）。
    if (g_offBirthDesktop && !g_shellShown && !g_deskMode) {
        Logf(L"[vdesk] enterScene(%ls) on another desktop -> switching back to birth desktop",
             why ? why : L"");
        if (!ReturnToBirthDesktop(why)) {
            SayBubble(L"墙在桌面 1：按 Win+Ctrl+← 切回去就有了", 2600);
            return;
        }
        // 桌面切换是异步的：给系统一点时间把视图切完再亮壳，避免闪在旧桌面上。
        Sleep(120);
    }
    if (g_mode == InputMode::RayPointer) ExitRayPointer();
    else if (g_mode == InputMode::CardPointer) ExitPointerMode();

    if (g_deskMode) {
        // 桌面墙：把揭开的真窗盖回隐形贴片，再把光标交给 PaperSpace（=接管），墙立刻能转头/点卡
        const bool wasOutside = !g_deskArmed || g_deskActive != nullptr || g_appActive;
        if (g_deskActive) {
            DeskReveal(g_deskActive);
            g_deskActive = nullptr;
        }
        g_appActive = false;
        if (!g_deskArmed) {
            g_deskArmed = true;
            g_input.Capture(g_shell);
            g_prevLButton = true;   // 接管瞬间的残留按键不当成一次点击
        }
        g_mode = InputMode::Scene;
        const std::wstring back = ps::FormatBinding(g_settings.sceneToggleKey);
        Logf(L"[scene] enterScene(%ls) desk: wasOutside=%d armed=%d", why ? why : L"", wasOutside ? 1 : 0,
             g_deskArmed ? 1 : 0);
        SayBubble(wasOutside ? (L"回到墙里：移动鼠标转头，点卡打开窗口（" + back + L" = 回桌面）")
                             : L"已经在墙里了（" + back + L" = 回桌面）", wasOutside ? 3200 : 1600);
        return;
    }

    if (!g_shellShown) {
        ToggleShell();                 // 隐藏态 → 显示 3D 壳（内部含 BringShellFront + 抓光标）
    } else if (g_appActive) {
        ReturnTo3DFromActivatedWindow();   // 正在用真实窗口 → 回到 3D 壳
    } else {
        g_mode = InputMode::Scene;
        BringShellFront();
        g_input.Capture(g_shell);
        g_prevLButton = true;
    }
    Logf(L"[scene] enterScene(%ls) -> shell shown=%d mode=Scene", why ? why : L"", g_shellShown ? 1 : 0);
}

// 「重新加载场景窗口」（设置页可改绑，默认 Ctrl+Alt+2）：
// 重新枚举一遍桌面窗口，只把场景里还没有的窗口补成卡（落最小空闲槽位）；
// 用户已经摆好位置的卡一张都不动、不重排、不重置布局。
// 真正的补卡由主循环下一次窗口快照执行（那里才拿得到 watcher 与采集池）。
void RequestSceneReload(const wchar_t* why) {
    g_reloadSceneKey = true;
    Logf(L"[scene] reload windows requested (%ls)", why ? why : L"");
}


// 进入“场景内指针模式”：壳不隐藏、3D 场景不动，只解除鼠标锁定并显示系统箭头光标。
// 之后帧循环用光标在屏幕上的位置射线拾取卡片，把鼠标/键盘事件按坐标转发给卡片对应的真实窗口。
void EnterPointerMode(Card* c) {
    if (!c) return;
    // UIPI 探测：目标窗口以管理员/更高完整性级别运行时，非提权的 PaperSpace 发的消息会被系统静默丢弃。
    // 这种情况场景内操作不可能生效，直接回退到“还原真实窗口”，并写日志说明原因。
    if (!PostMessageW(c->hwnd, WM_NULL, 0, 0)) {
        Logf(L"[pointer] UIPI blocked hwnd=%p err=%lu -> fallback activate real window (以管理员身份运行 PaperSpace 才能在场景内操作)",
             c->hwnd, GetLastError());
        ActivateWindow(c->hwnd);
        return;
    }
    g_mode = InputMode::CardPointer;
    g_ptrDragHwnd = nullptr;
    g_ptrKeyHwnd = c->hwnd;
    g_ptrLastX = g_ptrLastY = -1;
    g_prevLButton = true;   // 这次点击的左键还按着，等松开后的下一次按下才算对卡片点击
    g_prevRButton = KeyDown(VK_RBUTTON);
    g_wheelAccum = 0;
    g_input.Release();
    // 真实输入直通：目标窗口临时 TOPMOST 浮到壳之上，壳退为 NOTOPMOST；
    // 键盘（含中文输入法）、鼠标、滚轮全部由系统原生路由到真实窗口，
    // 不再用 PostMessage 合成消息（Chromium/WebView2 会做真实输入校验而丢弃合成事件）。
    g_ptrTopHwnd = c->hwnd;
    if (g_rayOrigTopmost.find(c->hwnd) == g_rayOrigTopmost.end()) {
        g_rayOrigTopmost[c->hwnd] = IsWindowTopmost(c->hwnd);
        SaveTopmostStateFile();
    }
    SetWindowPos(g_shell, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(c->hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    const BOOL fgOk = SetForegroundWindow(c->hwnd);
    g_prevEscPtr = ExitKeyHeldAsync();
    Logf(L"[pointer] enter card hwnd=%p \"%s\" (real input passthrough: target TOPMOST, shell NOTOPMOST); "
         L"SetForegroundWindow=%d fg=%p ok=%d",
         c->hwnd, c->title.substr(0, 24).c_str(), fgOk ? 1 : 0, GetForegroundWindow(),
         GetForegroundWindow() == c->hwnd ? 1 : 0);
    LogModeSwitch(L"3D", L"card_pointer", L"enter_card_pointer");
}

void ExitPointerMode() {
    if (g_ptrLeftDown) {
        SendRealMouse(MOUSEEVENTF_LEFTUP);
        g_ptrLeftDown = false;
    }
    if (g_ptrTopHwnd && IsWindow(g_ptrTopHwnd)) {
        auto it = g_rayOrigTopmost.find(g_ptrTopHwnd);
        const bool wasTopmost = (it != g_rayOrigTopmost.end()) && it->second;
        SetWindowPos(g_ptrTopHwnd, wasTopmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    RestoreAllTrackedTopmost(L"exit_pointer");
    g_ptrTopHwnd = nullptr;
    g_ptrDragHwnd = nullptr;
    g_mode = InputMode::Scene;
    g_ptrLastX = g_ptrLastY = -1;
    // 指针模式把前台给了真实窗口：退出时把前台和焦点抢回壳，3D 里的键盘（WASD/R/V 轮询 + ESC 消息）才有意义
    BringShellFront();
    g_input.Capture(g_shell);
    g_prevLButton = true;
    g_prevRButton = false;
    g_wheelAccum = 0;
    g_prevEscPtr = ExitKeyHeldAsync();
    Logf(L"[pointer] exitKey -> back to 3D crosshair (foreground -> shell ok=%d)", GetForegroundWindow() == g_shell ? 1 : 0);
    LogModeSwitch(L"card_pointer", L"3D", L"esc_from_card_pointer");
}

// ================= 射线指针模式（RayPointer） =================
// 用户选的卡片窗口被叫到前台，但仍盖在置顶壳后面（看不见它的真实窗口）；壳切成
// WS_EX_LAYERED|WS_EX_TRANSPARENT：D3D 画面照旧显示，系统命中测试跳过壳落到目标窗口。
// 场景里的“光标”= 一条从相机射出的射线（物理鼠标位移由 RawInput 读取后移动射线）；
// 射线命中卡片的点经 UV→真实窗口客户区坐标，用 SetCursorPos 把真实系统光标钉在那里 →
// 目标窗口收到系统级真实鼠标移动/点击/滚轮，键盘与 IME 因它已在前台也原样直达；
// 窗口自己画的光标/悬停由 WGC 抓帧回到卡片上。系统箭头用全局空白光标藏掉，退出恢复。
std::wstring CursorBlankFlagPath() {
    wchar_t tmp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    return std::wstring(tmp) + L"paperspace_cursor_blank.flag";
}

void SetBlankSystemCursors(bool blank) {
    if (blank) {
        const DWORD ids[] = {32512 /*OCR_NORMAL*/, 32513 /*IBEAM*/, 32514 /*WAIT*/, 32515 /*CROSS*/, 32516 /*UP*/,
                             32642 /*SIZENWSE*/, 32643 /*SIZENESW*/, 32644 /*SIZEWE*/, 32645 /*SIZENS*/,
                             32646 /*SIZEALL*/, 32648 /*NO*/, 32649 /*HAND*/, 32650 /*APPSTARTING*/, 32651 /*HELP*/};
        BYTE andMask[32 * 4];
        BYTE xorMask[32 * 4];
        memset(andMask, 0xFF, sizeof(andMask));   // AND=1：保留屏幕
        memset(xorMask, 0x00, sizeof(xorMask));   // XOR=0：不反色 → 完全不可见
        int ok = 0;
        for (DWORD id : ids) {
            HCURSOR cur = CreateCursor(GetModuleHandleW(nullptr), 0, 0, 32, 32, andMask, xorMask);
            if (!cur) continue;
            if (SetSystemCursor(cur, id)) ++ok;   // 成功时由系统接管并销毁句柄
            else DestroyCursor(cur);
        }
        g_rayBlanked = true;
        HANDLE h = CreateFileW(CursorBlankFlagPath().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        Logf(L"[ray] blank system cursors ok=%d err=%lu", ok, GetLastError());
    } else {
        const BOOL ok = SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0);
        DeleteFileW(CursorBlankFlagPath().c_str());
        g_rayBlanked = false;
        Logf(L"[ray] system cursors restored ok=%d", ok ? 1 : 0);
    }
}

void SetShellHitThrough(bool on) {
    const LONG_PTR ex = GetWindowLongPtrW(g_shell, GWL_EXSTYLE);
    const LONG_PTR n = on ? (ex | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST)
                          : ((ex & ~static_cast<LONG_PTR>(WS_EX_LAYERED | WS_EX_TRANSPARENT)) | WS_EX_TOPMOST);
    SetLastError(0);
    SetWindowLongPtrW(g_shell, GWL_EXSTYLE, n);
    BOOL alphaOk = FALSE;
    if (on) alphaOk = SetLayeredWindowAttributes(g_shell, 0, 255, LWA_ALPHA);
    // 重新压回最顶层但不激活壳：保证目标窗口被点击激活后也盖不住 3D 画面
    SetWindowPos(g_shell, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    const LONG_PTR actual = GetWindowLongPtrW(g_shell, GWL_EXSTYLE);
    const int hasL = (actual & WS_EX_LAYERED) ? 1 : 0;
    const int hasT = (actual & WS_EX_TRANSPARENT) ? 1 : 0;
    const int hasTop = (actual & WS_EX_TOPMOST) ? 1 : 0;
    if (on) {
        Logf(L"[ray] hit-through ON exStyle=0x%llX alphaOk=%d layered=%d transparent=%d topmost=%d fg==shell:%d err=%lu",
             static_cast<unsigned long long>(actual), alphaOk ? 1 : 0, hasL, hasT, hasTop,
             GetForegroundWindow() == g_shell ? 1 : 0, GetLastError());
    } else {
        Logf(L"[ray] hit-through OFF exStyle=0x%llX layered=%d transparent=%d topmost=%d err=%lu",
             static_cast<unsigned long long>(actual), hasL, hasT, hasTop, GetLastError());
    }
}

bool ForceWindowForeground(HWND hwnd) {
    if (GetForegroundWindow() == hwnd) return true;
    SetForegroundWindow(hwnd);
    if (GetForegroundWindow() == hwnd) return true;
    const HWND fg = GetForegroundWindow();
    const DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    const DWORD myTid = GetCurrentThreadId();
    if (fgTid && fgTid != myTid) AttachThreadInput(myTid, fgTid, TRUE);
    BringWindowToTop(hwnd);
    SetForegroundWindow(hwnd);
    if (fgTid && fgTid != myTid) AttachThreadInput(myTid, fgTid, FALSE);
    return GetForegroundWindow() == hwnd;
}

void RayDetachFocus() {
    g_rayFocusHwnd = nullptr;
    g_rayFocusTid = 0;
}

// 把壳放到当前射线目标窗口的正上方，而不是整条置顶带的最顶：
// 既保证选中/点击目标窗口后场景不被真实窗口盖住，也不会压住输入法候选窗/系统 UI 等位于目标之上的窗口。
// 注意 SetWindowPos(hwnd, after) 是把 hwnd 放到 after 的“下面”：
// 要放到目标上面，应插在“当前紧挨目标上方的那个窗口”下面；目标已在置顶带最顶时则直接 HWND_TOPMOST。
void RayRaiseShell() {
    if (!g_rayTarget || !IsWindow(g_rayTarget)) {
        SetWindowPos(g_shell, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        return;
    }
    // 壳已经紧挨在目标正上方：不重复调用 SetWindowPos（避免每帧无谓重排/重绘）
    if (GetWindow(g_rayTarget, GW_HWNDPREV) == g_shell) return;
    const HWND aboveTarget = GetWindow(g_rayTarget, GW_HWNDPREV);
    SetWindowPos(g_shell, aboveTarget ? aboveTarget : HWND_TOPMOST,
                 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

// 让目标窗口成为真正的前台窗口：
// 中文/英文输入法切换（Shift、Ctrl+Space、Win+Space）、IME 组合与候选窗都依附前台窗口；
// 只 AttachThreadInput + SetFocus 而让壳占着前台，输入法状态会切不过去或候选不跟随。
// 目标成为前台后立刻把壳压回目标上方（SWP_NOACTIVATE 不抢前台），画面仍由场景在最上层。
void RayFocusTarget(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    const bool wasFg = GetForegroundWindow() == hwnd;
    if (!wasFg) {
        ForceWindowForeground(hwnd);
    }
    RayRaiseShell();
    const HWND fgNow = GetForegroundWindow();
    Logf(L"[ray] focus target=%p method=%ls ok=%d fg=%p",
         hwnd, wasFg ? L"already_fg" : L"foreground", fgNow == hwnd ? 1 : 0, fgNow);
}

void RayRestoreTargetTopmost(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    auto it = g_rayOrigTopmost.find(hwnd);
    const bool wasTopmost = (it != g_rayOrigTopmost.end()) && it->second;
    SetWindowPos(hwnd, wasTopmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

bool RegisterRayRawInput(bool on) {
    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01;   // Generic Desktop
    rid.usUsage = 0x02;       // Mouse
    rid.dwFlags = on ? RIDEV_INPUTSINK : RIDEV_REMOVE;
    rid.hwndTarget = on ? g_shell : nullptr;
    SetLastError(0);
    const BOOL ok = RegisterRawInputDevices(&rid, 1, sizeof(rid));
    Logf(L"[ray] rawinput %s ok=%d err=%lu", on ? L"register" : L"unregister", ok ? 1 : 0, GetLastError());
    return ok;
}

LRESULT CALLBACK RayKeyboardProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION) {
        const KBDLLHOOKSTRUCT* k = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        if (k && (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN)) {
            const bool ctrlDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool altDown = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
            const bool shiftDown = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            const ps::KeyBinding& eb = g_settings.exitKey;
            if (eb.vk != 0 && k->vkCode == static_cast<DWORD>(eb.vk)) {
                if (ExactModsMatch(eb, ctrlDown, altDown, shiftDown)) {
                    g_rayExitDownVk.store(k->vkCode);
                    g_rayEsc.store(true);
                    return 1;   // 吞掉退出组合键，不让它进目标窗口
                }
            }
            const ps::KeyBinding& sb = g_settings.screenshotKey;
            if (sb.vk != 0 && k->vkCode == static_cast<DWORD>(sb.vk)) {
                if (ExactModsMatch(sb, ctrlDown, altDown, shiftDown)) {
                    g_rayShotDownVk.store(k->vkCode);
                    if (!g_rayShotDown) {
                        g_rayShotDown = true;
                        g_rayShot.store(true);
                    }
                    return 1;   // 吞掉截图组合键，避免目标窗口收到 F12/组合键
                }
            }
            const ps::KeyBinding& cb = g_settings.confineKey;
            if (cb.vk != 0 && k->vkCode == static_cast<DWORD>(cb.vk)) {
                if (ExactModsMatch(cb, ctrlDown, altDown, shiftDown)) {
                    g_rayConfineDownVk.store(k->vkCode);
                    if (!g_rayConfineDown) {
                        g_rayConfineDown = true;
                        g_rayConfine.store(true);
                    }
                    return 1;   // 吞掉限窗键，避免目标窗口收到该按键
                }
            }
        } else if (k && (wp == WM_KEYUP || wp == WM_SYSKEYUP)) {
            if (g_rayExitDownVk.load() == k->vkCode) {
                g_rayExitDownVk.store(0);
                return 1;   // 与上面吞掉的 keydown 配对吞 keyup
            }
            if (g_rayShotDownVk.load() == k->vkCode) {
                g_rayShotDownVk.store(0);
                g_rayShotDown = false;
                return 1;
            }
            if (g_rayConfineDownVk.load() == k->vkCode) {
                g_rayConfineDownVk.store(0);
                g_rayConfineDown = false;
                return 1;
            }
        }
    }
    return CallNextHookEx(g_rayKbHook, code, wp, lp);
}

// 射线模式会话开始/结束时清空触摸位移状态（RawInput 的 g_rawDx/g_rawDy 另行清零）。
void TouchResetRayState() {
    g_touchDx.store(0);
    g_touchDy.store(0);
    g_touchInjectedEvents.store(0);
    g_touchHookCalls.store(0);
    g_touchInjectedLmbDowns.store(0);
    g_touchInjectedLmbUps.store(0);
    g_touchBaseX = g_touchBaseY = 0;
    g_touchBaseValid = false;
    g_touchSwallowLmbUp = false;
    g_touchMoveLogTick = 0;
    g_touchMoveLogAccDx = g_touchMoveLogAccDy = 0;
    g_touchMoveLogCount = 0;
    g_touchSourceLogTick = 0;
    g_touchSourceLogSkipped = 0;
    g_prevTouchInjLmbDowns = 0;
    g_prevTouchInjLmbUps = 0;
    g_touchSynthLmbDowns.store(0);
    g_touchSynthLmbUps.store(0);
    g_prevTouchSynthLmbDowns = 0;
    g_prevTouchSynthLmbUps = 0;
    g_touchHeldDown[0] = g_touchHeldDown[1] = g_touchHeldDown[2] = false;
}

// 程序自己把系统光标钉到目标位置后调用：以实际落点作为下一次注入位移的基线。
// 这一步是去重的关键：下一帧 SetCursorPos 造成的位置跳变不会被算进注入增量。
void TouchNotePinnedCursor() {
    POINT p{};
    if (GetCursorPos(&p)) {
        g_touchBaseX = p.x;
        g_touchBaseY = p.y;
        g_touchBaseValid = true;
    }
}

// 处理一条低级鼠标钩子样本（仅 touch_mode=1 时调用）。返回 true 表示应吞掉该事件。
// · 非注入事件（真实鼠标、本程序 SetCursorPos、系统）只更新基线，不累加任何位移；真实鼠标仍走 RawInput。
// · 注入 WM_MOUSEMOVE：增量 = 当前 pt - 上次已知 pt。基线在每次钉光标后以及每个注入事件后更新，
//   所以钉光标的跳变不会被重复计入，也不会形成反馈环。
// · 注入左键落在空白（g_rayOnCard==false）：置 g_rayEsc 退出射线；down/up 都吞掉，避免误点上一次钉住的目标窗口。
// · 其余注入按键/滚轮/移动原样放行，落在钉住的坐标上。
bool TouchHandleHookEvent(WPARAM wp, const MSLLHOOKSTRUCT* ms) {
    if (!ms) return false;
    // /touch/button 的 SendInput 合成事件带固定 dwExtraInfo。它们只应被系统送到已钉住的
    // 目标窗口（onCard 时）；这里不累计位移、不更新注入计数/日志，也不参与“空白退出”
    // 判定（空白由渲染线程自己置 g_rayEsc）。返回 false 后仍会经过下面 RayMouseProc 的
    // !g_rayOnCard 吞点击逻辑，所以不会漏给旧窗口。
    if (ms->dwExtraInfo == kTouchExtraInfo) {
        g_touchBaseX = ms->pt.x;
        g_touchBaseY = ms->pt.y;
        g_touchBaseValid = true;
        if (wp == WM_LBUTTONDOWN) g_touchSynthLmbDowns.fetch_add(1);
        else if (wp == WM_LBUTTONUP) g_touchSynthLmbUps.fetch_add(1);
        return false;
    }
    const DWORD kInjectedMask = LLMHF_INJECTED | LLMHF_LOWER_IL_INJECTED;
    const bool injected = (ms->flags & kInjectedMask) != 0;
    if (!injected) {
        g_touchBaseX = ms->pt.x;
        g_touchBaseY = ms->pt.y;
        g_touchBaseValid = true;
        return false;
    }
    const long dx = g_touchBaseValid ? static_cast<long>(ms->pt.x) - g_touchBaseX : 0;
    const long dy = g_touchBaseValid ? static_cast<long>(ms->pt.y) - g_touchBaseY : 0;
    g_touchInjectedEvents.fetch_add(1);
    if (wp == WM_MOUSEMOVE) {
        if (g_touchBaseValid && (dx != 0 || dy != 0)) {
            g_touchDx.fetch_add(dx);
            g_touchDy.fetch_add(dy);
        }
        g_touchMoveLogAccDx += dx;
        g_touchMoveLogAccDy += dy;
        ++g_touchMoveLogCount;
        const ULONGLONG now = GetTickCount64();
        if (g_touchMoveLogTick == 0 || now - g_touchMoveLogTick >= 200) {   // 限频：最多约 5 条/秒
            Logf(L"[touch] injected move flags=0x%lX pt=(%ld,%ld) mouseData=0x%lX d=(%ld,%ld) accum=(%ld,%ld) n=%d baseValid=%d",
                 ms->flags, ms->pt.x, ms->pt.y, ms->mouseData, dx, dy, g_touchMoveLogAccDx, g_touchMoveLogAccDy,
                 g_touchMoveLogCount, g_touchBaseValid ? 1 : 0);
            g_touchMoveLogTick = now;
            g_touchMoveLogAccDx = 0;
            g_touchMoveLogAccDy = 0;
            g_touchMoveLogCount = 0;
        }
    } else if (wp == WM_LBUTTONDOWN || wp == WM_LBUTTONUP || wp == WM_RBUTTONDOWN || wp == WM_RBUTTONUP ||
               wp == WM_MBUTTONDOWN || wp == WM_MBUTTONUP || wp == WM_MOUSEWHEEL || wp == WM_MOUSEHWHEEL ||
               wp == WM_XBUTTONDOWN || wp == WM_XBUTTONUP) {
        if (wp == WM_LBUTTONDOWN) g_touchInjectedLmbDowns.fetch_add(1);
        if (wp == WM_LBUTTONUP) g_touchInjectedLmbUps.fetch_add(1);
        Logf(L"[touch] injected button wp=0x%04X flags=0x%lX pt=(%ld,%ld) mouseData=0x%lX onCard=%d",
             static_cast<unsigned>(wp), ms->flags, ms->pt.x, ms->pt.y, ms->mouseData, g_rayOnCard.load() ? 1 : 0);
    }
    g_touchBaseX = ms->pt.x;
    g_touchBaseY = ms->pt.y;
    g_touchBaseValid = true;

    if (wp == WM_LBUTTONDOWN) {
        g_touchSwallowLmbUp = false;
        if (!g_rayOnCard.load()) {
            // 手机上点空白墙面 = 退出射线（等价 ESC）。down 和配对的 up 都吞掉：
            // 此时系统光标仍钉在上一个卡片位置，放行会误点旧目标窗口。
            g_rayEsc.store(true);
            g_touchSwallowLmbUp = true;
            Logf(L"[touch] injected LMB on blank -> exit ray (pt=(%ld,%ld), onCard=0, down+up swallowed)",
                 ms->pt.x, ms->pt.y);
            return true;
        }
    } else if (wp == WM_LBUTTONUP && g_touchSwallowLmbUp) {
        g_touchSwallowLmbUp = false;
        return true;
    }
    return false;
}

LRESULT CALLBACK RayMouseProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION) {
        if (g_settings.touchMode == 1) {
            g_touchHookCalls.fetch_add(1);
            if (lp) {
                const MSLLHOOKSTRUCT* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
                if (TouchHandleHookEvent(wp, ms)) return 1;
            }
        }
        if (!g_rayOnCard.load()) {
            switch (wp) {
            case WM_LBUTTONDOWN: case WM_LBUTTONUP:
            case WM_RBUTTONDOWN: case WM_RBUTTONUP:
            case WM_MBUTTONDOWN: case WM_MBUTTONUP:
            case WM_MOUSEWHEEL:  case WM_MOUSEHWHEEL:
                return 1;   // 虚拟光标没落在卡片上：不把按键/滚轮漏给真实桌面上的旧目标窗口
            default: break;
            }
        }
    }
    return CallNextHookEx(g_rayMouseHook, code, wp, lp);
}

// --touch-selftest：不创建壳、不读写用户设置，只安装真实使用的 RayMouseProc（WH_MOUSE_LL），
// 用 SendInput 注入相对移动，验证：
//   1) 注入事件带 LLMHF_INJECTED 到达低级鼠标钩子，且增量 = pt 差累加进 g_touchDx/g_touchDy；
//   2) 模拟逐帧 SetCursorPos“钉光标”（TouchNotePinnedCursor）后，位置跳变不计入触摸增量。
// 通过返回 0，失败返回 1。结果写入 exe 同目录 paperspace.log（[touch] selftest 前缀），不留下进程/热键。
int RunTouchSelfTest() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    POINT saved{};
    GetCursorPos(&saved);
    const int sw = GetSystemMetrics(SM_CXSCREEN);
    const int sh = GetSystemMetrics(SM_CYSCREEN);
    const LONG cx = sw / 2, cy = sh / 2;
    SetLastError(0);
    const BOOL centerOk = SetCursorPos(cx, cy);
    const DWORD centerErr = GetLastError();
    Logf(L"[touch] selftest begin screen=%dx%d center=(%ld,%ld) centerOk=%d err=%lu (inject phase needs an unlocked interactive desktop)",
         sw, sh, cx, cy, centerOk ? 1 : 0, centerErr);
    Sleep(30);

    const int savedTouchMode = g_settings.touchMode;
    g_settings.touchMode = 1;
    g_rayOnCard.store(true);
    g_rayEsc.store(false);
    TouchResetRayState();
    g_rawDx.store(0);
    g_rawDy.store(0);
    TouchNotePinnedCursor();

    g_rayMouseHook = SetWindowsHookExW(WH_MOUSE_LL, RayMouseProc, GetModuleHandleW(nullptr), 0);
    if (!g_rayMouseHook) {
        Logf(L"[touch] selftest FAIL hook install err=%lu", GetLastError());
        g_settings.touchMode = savedTouchMode;
        g_rayOnCard.store(false);
        TouchResetRayState();
        SetCursorPos(saved.x, saved.y);
        return 1;
    }

    auto pumpFor = [](unsigned ms) {
        const ULONGLONG t0 = GetTickCount64();
        while (GetTickCount64() - t0 < ms) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            Sleep(1);
        }
    };
    LONGLONG expectDx = 0, expectDy = 0;
    auto injectMove = [&](LONG dx, LONG dy) {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dx = dx;
        in.mi.dy = dy;
        in.mi.dwFlags = MOUSEEVENTF_MOVE;
        if (SendInput(1, &in, sizeof(in)) == 1) {
            expectDx += dx;
            expectDy += dy;
            return true;
        }
        return false;
    };

    bool sendOk = true;
    sendOk = injectMove(6, 3) && sendOk;
    sendOk = injectMove(7, 4) && sendOk;
    sendOk = injectMove(4, 2) && sendOk;
    pumpFor(220);
    POINT afterA{};
    GetCursorPos(&afterA);

    // 模拟一帧里 SetCursorPos 把空白光标钉到另一处：这个跳变不应进入触摸增量。
    SetCursorPos(cx + 40, cy - 25);
    TouchNotePinnedCursor();
    pumpFor(60);

    sendOk = injectMove(-9, 11) && sendOk;
    sendOk = injectMove(2, -4) && sendOk;
    pumpFor(250);
    POINT afterB{};
    GetCursorPos(&afterB);

    const long gotDx = g_touchDx.exchange(0);
    const long gotDy = g_touchDy.exchange(0);
    const uint32_t events = g_touchInjectedEvents.load();
    const uint32_t hookCalls = g_touchHookCalls.load();
    UnhookWindowsHookEx(g_rayMouseHook);
    g_rayMouseHook = nullptr;
    const bool injectPass = sendOk && events > 0 && gotDx == expectDx && gotDy == expectDy;
    Logf(L"[touch] selftest inject %ls sendOk=%d hookCalls=%u injectedEvents=%u expected=(%lld,%lld) got=(%ld,%ld) cursorA=(%ld,%ld) cursorB=(%ld,%ld) pinJumpNotCounted=%d",
         injectPass ? L"PASS" : L"FAIL", sendOk ? 1 : 0, hookCalls, events, expectDx, expectDy, gotDx, gotDy,
         afterA.x, afterA.y, afterB.x, afterB.y,
         (gotDx == expectDx && gotDy == expectDy) ? 1 : 0);

    // ---- 确定性钩子逻辑自测：直接以合成 MSLLHOOKSTRUCT 调 RayMouseProc，不依赖 OS 注入 ----
    // 覆盖：注入 pt 增量累加、钉光标基线跳变不计入、非注入只跟基线、空白注入左键退出并吞 down/up、
    // 真实鼠标空白左键仍只吞掉不退出。
    TouchResetRayState();
    g_rayOnCard.store(true);
    g_rayEsc.store(false);
    auto makeMs = [](LONG x, LONG y, DWORD flags) {
        MSLLHOOKSTRUCT m{};
        m.pt.x = x;
        m.pt.y = y;
        m.flags = flags;
        return m;
    };
    auto callMouse = [&](WPARAM wp, LONG x, LONG y, DWORD flags, ULONG_PTR extra = 0) {
        MSLLHOOKSTRUCT m = makeMs(x, y, flags);
        m.dwExtraInfo = extra;
        return RayMouseProc(HC_ACTION, wp, reinterpret_cast<LPARAM>(&m));
    };
    const LONG bx = 400, by = 400;
    callMouse(WM_MOUSEMOVE, bx, by, 0);                     // 非注入位移：建立基线，不累加
    callMouse(WM_MOUSEMOVE, bx + 6, by + 3, LLMHF_INJECTED);
    callMouse(WM_MOUSEMOVE, bx + 13, by + 7, LLMHF_INJECTED);
    // 模拟程序自己 SetCursorPos 钉光标后的基线跳变（TouchNotePinnedCursor 做同样的事）
    g_touchBaseX = bx + 100;
    g_touchBaseY = by + 100;
    g_touchBaseValid = true;
    callMouse(WM_MOUSEMOVE, bx + 105, by + 98, LLMHF_INJECTED);
    callMouse(WM_MOUSEMOVE, bx + 300, by + 300, 0);         // 非注入大跳变：只更新基线
    callMouse(WM_MOUSEMOVE, bx + 303, by + 304, LLMHF_INJECTED);
    const long logicDx = g_touchDx.exchange(0);
    const long logicDy = g_touchDy.exchange(0);
    const bool moveLogicPass = (logicDx == 21 && logicDy == 9);

    g_rayOnCard.store(false);
    g_rayEsc.store(false);
    const LRESULT injectedBlankDown = callMouse(WM_LBUTTONDOWN, bx, by, LLMHF_INJECTED);
    const bool injectedExit = g_rayEsc.load();
    const LRESULT injectedBlankUp = callMouse(WM_LBUTTONUP, bx, by, LLMHF_INJECTED);
    const bool injectedBlankPass = injectedBlankDown == 1 && injectedBlankUp == 1 && injectedExit;
    g_rayEsc.store(false);
    const LRESULT physicalBlankDown = callMouse(WM_LBUTTONDOWN, bx, by, 0);
    const bool physicalExit = g_rayEsc.load();
    const bool physicalBlankPass = physicalBlankDown == 1 && !physicalExit;
    // /touch/button 的同步 SendInput 带 kTouchExtraInfo：空白处仍应被吞，但不得走“触摸注入
    // 空白左键退出”分支；卡片上应原样放行；两种情况下都不计入 Moonlight 注入计数。
    g_rayOnCard.store(false);
    g_rayEsc.store(false);
    const uint32_t injDownsBeforeOwn = g_touchInjectedLmbDowns.load();
    const uint32_t synthDownsBeforeOwn = g_touchSynthLmbDowns.load();
    const LRESULT ownBlankDown = callMouse(WM_LBUTTONDOWN, bx, by, LLMHF_INJECTED, kTouchExtraInfo);
    const bool ownBlankPass = ownBlankDown == 1 && !g_rayEsc.load() &&
                              g_touchInjectedLmbDowns.load() == injDownsBeforeOwn &&
                              g_touchSynthLmbDowns.load() == synthDownsBeforeOwn + 1;
    g_rayOnCard.store(true);
    g_rayEsc.store(false);
    const LRESULT ownCardDown = callMouse(WM_LBUTTONDOWN, bx, by, LLMHF_INJECTED, kTouchExtraInfo);
    const bool ownCardPass = ownCardDown == 0 && !g_rayEsc.load() &&
                             g_touchInjectedLmbDowns.load() == injDownsBeforeOwn &&
                             g_touchSynthLmbDowns.load() == synthDownsBeforeOwn + 2;
    const bool ownEventPass = ownBlankPass && ownCardPass;
    const bool logicPass = moveLogicPass && injectedBlankPass && physicalBlankPass && ownEventPass;
    Logf(L"[touch] selftest logic %ls moves=(%ld,%ld) expect=(21,9) injectedBlankDown=%lld injectedBlankUp=%lld injectedExit=%d physicalBlankDown=%lld physicalExit=%d ownBlankDown=%lld ownCardDown=%lld ownEvents=%ls",
         logicPass ? L"PASS" : L"FAIL", logicDx, logicDy, static_cast<long long>(injectedBlankDown),
         static_cast<long long>(injectedBlankUp), injectedExit ? 1 : 0, static_cast<long long>(physicalBlankDown),
         physicalExit ? 1 : 0, static_cast<long long>(ownBlankDown), static_cast<long long>(ownCardDown),
         ownEventPass ? L"PASS" : L"FAIL");

    const bool pass = injectPass && logicPass;
    g_settings.touchMode = savedTouchMode;
    g_rayOnCard.store(false);
    g_rayEsc.store(false);
    TouchResetRayState();
    SetCursorPos(saved.x, saved.y);
    Logf(L"[touch] selftest %ls inject=%ls logic=%ls", pass ? L"PASS" : L"FAIL",
         injectPass ? L"PASS" : L"FAIL", logicPass ? L"PASS" : L"FAIL");
    return pass ? 0 : 1;
}

struct ScreenQuad {
    float x[4]{}, y[4]{};
    bool valid = false;
};

// 把卡片四角投影到全屏像素坐标（与射线拾取共用同一相机投影矩阵）。
bool ProjectCardScreenQuad(const Card& c, const XMMATRIX& vp, int w, int h, ScreenQuad& q) {
    XMFLOAT3 wc[4];
    SceneGraph::Corners(c, 1.0f, wc);
    for (int i = 0; i < 4; ++i) {
        const XMVECTOR clip = XMVector3Transform(XMLoadFloat3(&wc[i]), vp);
        const float cw = XMVectorGetW(clip);
        if (cw <= 1e-5f) return false;
        const float nx = XMVectorGetX(clip) / cw;
        const float ny = XMVectorGetY(clip) / cw;
        q.x[i] = (nx * 0.5f + 0.5f) * static_cast<float>(w);
        q.y[i] = (1.0f - (ny * 0.5f + 0.5f)) * static_cast<float>(h);
    }
    q.valid = true;
    return true;
}

// 把屏幕点钳制到卡片屏幕四边形内部，并留 1.5px 内边距，避免贴边时拾取落空。
void ClampPointToScreenQuad(float& x, float& y, const ScreenQuad& q) {
    if (!q.valid) return;
    float area = 0.0f;
    for (int i = 0; i < 4; ++i) {
        const int j = (i + 1) & 3;
        area += q.x[i] * q.y[j] - q.x[j] * q.y[i];
    }
    const float sign = area >= 0.0f ? 1.0f : -1.0f;
    bool inside = true;
    for (int i = 0; i < 4; ++i) {
        const int j = (i + 1) & 3;
        const float cross = (q.x[j] - q.x[i]) * (y - q.y[i]) - (q.y[j] - q.y[i]) * (x - q.x[i]);
        if (cross * sign < -0.01f) { inside = false; break; }
    }
    float cx = 0.0f, cy = 0.0f;
    for (int i = 0; i < 4; ++i) { cx += q.x[i]; cy += q.y[i]; }
    cx *= 0.25f;
    cy *= 0.25f;

    float bestD2 = 1e30f, bestX = x, bestY = y;
    for (int i = 0; i < 4; ++i) {
        const int j = (i + 1) & 3;
        const float ex = q.x[j] - q.x[i], ey = q.y[j] - q.y[i];
        const float len2 = ex * ex + ey * ey;
        float t = len2 > 1e-6f ? ((x - q.x[i]) * ex + (y - q.y[i]) * ey) / len2 : 0.0f;
        t = Clampf(t, 0.0f, 1.0f);
        const float px = q.x[i] + ex * t, py = q.y[i] + ey * t;
        const float d2 = (x - px) * (x - px) + (y - py) * (y - py);
        if (d2 < bestD2) { bestD2 = d2; bestX = px; bestY = py; }
    }
    const float inset = 1.5f;
    if (inside && bestD2 >= inset * inset) return;

    float ix = cx - bestX, iy = cy - bestY;
    const float ilen = sqrtf(ix * ix + iy * iy);
    if (ilen > 1e-4f) { ix /= ilen; iy /= ilen; } else { ix = iy = 0.0f; }
    if (!inside) {
        x = bestX + ix * inset;
        y = bestY + iy * inset;
    } else {
        const float d = sqrtf(bestD2);
        const float push = inset - d;
        x += ix * push;
        y += iy * push;
    }
}

// 射线模式切换活动目标窗口：旧目标降回普通层（如果原本不是置顶），新目标临时置顶，
// 壳立刻重新压到最上面。这样虚拟光标滑到别的卡片上时，输入也跟着切到那个窗口。
void RayActivateTarget(HWND hwnd, Card* card) {
    if (!hwnd || hwnd == g_rayTarget) return;
    HWND old = g_rayTarget;
    if (old && IsWindow(old)) {
        // 恢复旧目标的原始层级：原本置顶的保持置顶，原本普通窗的降回普通层
        RayRestoreTargetTopmost(old);
    }
    if (g_rayOrigTopmost.find(hwnd) == g_rayOrigTopmost.end()) {
        g_rayOrigTopmost[hwnd] = IsWindowTopmost(hwnd);
        SaveTopmostStateFile();
    }
    // 新目标临时置顶、壳立刻压到它上面；退出时按原始状态恢复
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    g_rayTarget = hwnd;
    g_ptrKeyHwnd = hwnd;
    RayRaiseShell();
    RayFocusTarget(hwnd);   // 首次进入/切换目标即把目标设为前台并交接键盘/IME，无需先点击
    // 目标获得焦点时可能被系统提升到置顶带顶部；焦点交接后立刻再把壳压回它上面
    RayRaiseShell();
    ClipCursor(nullptr);   // 旧目标窗口的裁剪范围必须先解除，才能把系统光标钉到新目标
    Logf(L"[ray] active target -> %p \"%s\" (old=%p) orig_topmost=%d",
         hwnd, card ? card->title.substr(0, 24).c_str() : L"", old,
         g_rayOrigTopmost[hwnd] ? 1 : 0);
}

void EnterRayPointer(Card* c, const Camera& cam, float tanHalfX, int w, int h) {
    if (!c || !c->hwnd || !IsWindow(c->hwnd)) return;
    if (!c->capturable) {
        if (c->isPopup) return;   // 弹层绝不能直接 ActivateWindow（会瞬间关掉菜单）
        ActivateWindow(c->hwnd);
        return;
    }   // 最小化灰卡等不能抓帧的，仍走原地激活
    g_mode = InputMode::RayPointer;
    g_rayTarget = nullptr;   // 统一由 RayActivateTarget 登记/切换
    g_rayOrigTopmost.clear();
    RayDetachFocus();
    g_rayOnCard.store(false);
    // 弹层（右键菜单/剪贴板等）绝不当成 RayActivateTarget 的目标：
    // 对 #32768 菜单、Chromium popup 置顶/抢前台会让它失活立刻 dismiss。
    // 有 owner 就激活 owner 主窗（菜单本来就挂在它上面），无 owner 系统浮层则一个窗口状态都不动。
    Card* rayOwner = c;
    if (c->isPopup) {
        rayOwner = nullptr;
        for (auto& x : g_scene.Cards()) {
            if (!x.isPopup && x.hwnd == c->popupParent) { rayOwner = &x; break; }
        }
    }
    g_ptrKeyHwnd = rayOwner ? rayOwner->hwnd : nullptr;
    g_ptrDragHwnd = nullptr;
    g_ptrLeftDown = false;
    g_prevLButton = true;
    g_prevRButton = KeyDown(VK_RBUTTON);
    g_wheelAccum = 0;
    g_rayHasHit = false;
    g_rayLastFg = nullptr;   // 新一次射线会话：必须重新评估前台变化并压回壳
    g_rawDx.store(0);
    g_rawDy.store(0);
    TouchResetRayState();
    g_rayEsc.store(false);
    g_rayExitDownVk.store(0);
    g_rayShot.store(false);
    g_rayShotDown = false;
    g_rayShotDownVk.store(0);
    g_rayConfine.store(false);
    g_rayConfineDown = false;
    g_rayConfineDownVk.store(0);
    g_rayConfineOn = false;
    g_rayConfineHwnd = nullptr;
    g_raySelectedHwnd = c->hwnd;
    g_rayLastHitHwnd = c->hwnd;
    // 虚拟光标在场景屏幕空间的起点 = 选中卡片中心的投影；之后 RawInput 位移自由移动这个虚拟光标，
    // 可以滑到别的卡片/窗口上（不再锁死在当前目标窗口客户区里）。
    {
        const float tanHalfY = tanHalfX * static_cast<float>(h) / static_cast<float>(w);
        const XMMATRIX vp = CamViewProj(cam, tanHalfX, tanHalfY);
        const XMVECTOR clip = XMVector3Transform(XMLoadFloat3(&c->center), vp);
        const float cw = XMVectorGetW(clip);
        float ndcx = 0.0f, ndcy = 0.0f;
        if (fabsf(cw) > 1e-6f) {
            ndcx = XMVectorGetX(clip) / cw;
            ndcy = XMVectorGetY(clip) / cw;
        }
        g_rayPx = static_cast<int>(lroundf((ndcx * 0.5f + 0.5f) * static_cast<float>(w)));
        g_rayPy = static_cast<int>(lroundf((1.0f - (ndcy * 0.5f + 0.5f)) * static_cast<float>(h)));
        if (g_rayPx < 0) g_rayPx = 0;
        if (g_rayPx > w - 1) g_rayPx = w - 1;
        if (g_rayPy < 0) g_rayPy = 0;
        if (g_rayPy > h - 1) g_rayPy = h - 1;
        g_rayPosX = g_rayTargetX = static_cast<float>(g_rayPx);
        g_rayPosY = g_rayTargetY = static_cast<float>(g_rayPy);
    }
    g_rayCursorValid = false;
    g_input.Release();   // 解除 3D 准星的鼠标裁剪
    SetBlankSystemCursors(true);   // 隐藏真实系统光标；场景里只显示程序绘制的虚拟光标
    const bool rawOk = RegisterRayRawInput(true);
    g_rayKbHook = SetWindowsHookExW(WH_KEYBOARD_LL, RayKeyboardProc, GetModuleHandleW(nullptr), 0);
    g_rayMouseHook = SetWindowsHookExW(WH_MOUSE_LL, RayMouseProc, GetModuleHandleW(nullptr), 0);
    if (!g_rayKbHook) Logf(L"[ray] keyboard hook failed err=%lu", GetLastError());
    if (!g_rayMouseHook) Logf(L"[ray] mouse hook failed err=%lu", GetLastError());
    // 不调用 SetForegroundWindow(target)：壳保持最顶层并在前台；目标窗口在壳下面临时置顶；
    // 虚拟光标滑到哪张卡，RayActivateTarget 就把哪张卡的窗口置顶并钉系统光标进去。
    SetShellHitThrough(true);
    if (rayOwner) {
        if (IsIconic(rayOwner->hwnd)) ShowWindow(rayOwner->hwnd, SW_RESTORE);
        RayActivateTarget(rayOwner->hwnd, rayOwner);
    } else {
        // 无 owner 的弹层（如 Win+V 剪贴板）：不置顶、不设前台、不 ClipCursor，壳本来就在它上面且已穿透
        Logf(L"[ray] enter popup=%p without touching its window state (owner=0)", c->hwnd);
    }
    Logf(L"[ray] enter target=%p \"%s\" rawOk=%d hook=%p fg=%p (shell=%p fgIsShell=%d) virtual=(%d,%d)",
         rayOwner ? rayOwner->hwnd : c->hwnd, c->title.substr(0, 24).c_str(), rawOk ? 1 : 0, g_rayKbHook,
         GetForegroundWindow(), g_shell, GetForegroundWindow() == g_shell ? 1 : 0, g_rayPx, g_rayPy);
    LogModeSwitch(L"3D", L"ray_pointer", L"enter_ray_pointer");
}

void ExitRayPointer() {
    if (g_mode != InputMode::RayPointer) return;
    g_mode = InputMode::Scene;
    if (g_rayKbHook) { UnhookWindowsHookEx(g_rayKbHook); g_rayKbHook = nullptr; }
    if (g_rayMouseHook) { UnhookWindowsHookEx(g_rayMouseHook); g_rayMouseHook = nullptr; }
    TouchReleaseHeldButtons();   // 手机按着键时退出（返回/ESC）：先补发 up，避免系统左键卡在按下态
    g_rayOnCard.store(false);
    RegisterRayRawInput(false);
    SetShellHitThrough(false);
    ClipCursor(nullptr);
    // 恢复本次会话碰过的所有窗口（不只当前目标）：切目标时旧窗口已降回，但统一兜底可避免任何残留置顶。
    RestoreAllTrackedTopmost(L"exit_ray");
    RayDetachFocus();
    if (g_rayBlanked) SetBlankSystemCursors(false);
    g_rayTarget = nullptr;
    g_ptrDragHwnd = nullptr;
    g_ptrLeftDown = false;
    g_rayHasHit = false;
    g_rayLastFg = nullptr;   // 退出后清空，下一次进入同一目标也能重新触发置顶
    g_rayDrawValid = false;
    g_rayCursorValid = false;
    TouchResetRayState();
    g_rayEsc.store(false);
    g_rayExitDownVk.store(0);
    g_rayShot.store(false);
    g_rayShotDown = false;
    g_rayShotDownVk.store(0);
    g_rayConfine.store(false);
    g_rayConfineDown = false;
    g_rayConfineDownVk.store(0);
    g_rayConfineOn = false;
    g_rayConfineHwnd = nullptr;
    g_raySelectedHwnd = nullptr;
    g_rayLastHitHwnd = nullptr;
    BringShellFront();
    g_input.Capture(g_shell);
    g_prevLButton = true;
    g_prevRButton = false;
    g_wheelAccum = 0;
    Logf(L"[ray] exitKey -> back to 3D crosshair (foreground -> shell ok=%d)", GetForegroundWindow() == g_shell ? 1 : 0);
    LogModeSwitch(L"ray_pointer", L"3D", L"esc_from_ray_pointer");
}

// ================= /touch/*：渲染线程执行（HTTP 线程只解析入队/读快照） =================
const wchar_t* TouchButtonName(TouchButton b) {
    switch (b) {
    case TouchButton::Right:  return L"right";
    case TouchButton::Middle: return L"middle";
    case TouchButton::Wheel:  return L"wheel";
    default:                  return L"left";
    }
}

const wchar_t* TouchActionName(TouchAction a) {
    switch (a) {
    case TouchAction::Down:  return L"down";
    case TouchAction::Up:    return L"up";
    case TouchAction::Wheel: return L"wheel";
    default:                 return L"click";
    }
}

int TouchModeCode() {
    switch (g_mode) {
    case InputMode::RayPointer:  return 1;
    case InputMode::Settings:    return 2;
    case InputMode::CardPointer: return 1;   // 契约只有 scene/ray/settings；指针模式归到最接近的 ray
    default:                     return 0;
    }
}

const wchar_t* TouchModeNameW() {
    switch (TouchModeCode()) {
    case 1:  return L"ray";
    case 2:  return L"settings";
    default: return L"scene";
    }
}

// 渲染线程每帧发布：/touch/state 的唯一数据来源。
void PublishTouchState(const Player& pl, int w, int h) {
    TouchState s;
    s.mode = TouchModeCode();
    s.yawDeg = pl.yaw / kDeg;
    s.pitchDeg = pl.pitch / kDeg;
    s.pos[0] = pl.pos.x;
    s.pos[1] = pl.pos.y;
    s.pos[2] = pl.pos.z;
    s.w = w;
    s.h = h;
    s.rayOnCard = (g_mode == InputMode::RayPointer) && g_rayOnCard.load();
    g_entityBridge.PublishTouch(s);
}

void TouchResetMove() {
    g_touchMoveActive = false;
    g_touchMoveForward = g_touchMoveRight = g_touchMoveUp = 0.0f;
    g_touchMoveUntil = 0;
}

// /touch/look：与键盘/鼠标转头同一套灵敏度、pitch clamp、yaw 回绕；不碰 g_input/系统光标。
void TouchApplyLook(Player& pl, const TouchCommand& c) {
    if (g_mode != InputMode::Scene && g_mode != InputMode::RayPointer) return;
    pl.yaw += c.dx * g_settings.mouseSensDeg * kDeg;
    pl.pitch -= c.dy * g_settings.mouseSensDeg * kDeg;
    pl.pitch = Clampf(pl.pitch, -kPitchLimit, kPitchLimit);
    if (pl.yaw > 3.14159265f * 2.0f) pl.yaw -= 3.14159265f * 2.0f;
    if (pl.yaw < -3.14159265f * 2.0f) pl.yaw += 3.14159265f * 2.0f;

    g_touchLookLogAccDx += c.dx;
    g_touchLookLogAccDy += c.dy;
    ++g_touchLookLogCount;
    const ULONGLONG now = GetTickCount64();
    if (g_touchLookLogTick == 0 || now - g_touchLookLogTick >= 250) {   // 限频：最多约 4 条/秒
        Logf(L"[touch] look dx=%.2f dy=%.2f mode=%ls yaw=%.2f pitch=%.2f (acc dx=%.2f dy=%.2f n=%d)",
             c.dx, c.dy, TouchModeNameW(), pl.yaw / kDeg, pl.pitch / kDeg,
             g_touchLookLogAccDx, g_touchLookLogAccDy, g_touchLookLogCount);
        g_touchLookLogTick = now;
        g_touchLookLogAccDx = g_touchLookLogAccDy = 0.0f;
        g_touchLookLogCount = 0;
    }
}

// /touch/move：限时模拟摇杆。只在 scene 模式生效，按现有 WASD 公式（不含 Shift 加速）。
void TouchApplyMoveTick(Player& pl, float dt) {
    if (!g_touchMoveActive) return;
    const ULONGLONG now = GetTickCount64();
    if (now >= g_touchMoveUntil) {
        Logf(L"[touch] move expire -> stop (mode=%ls pos=(%.3f,%.3f,%.3f))", TouchModeNameW(),
             pl.pos.x, pl.pos.y, pl.pos.z);
        TouchResetMove();
        return;
    }
    if (g_mode != InputMode::Scene) return;   // settings/ray 忽略（计时照常走，到点清掉）
    float mf = g_touchMoveForward, ms = g_touchMoveRight, mu = g_touchMoveUp;
    if (mf == 0.0f && ms == 0.0f && mu == 0.0f) { TouchResetMove(); return; }
    const float len = sqrtf(mf * mf + ms * ms);
    if (len > 1.0f) { mf /= len; ms /= len; }   // 与键盘一致：水平分量超过单位圆才归一化
    const float v = g_settings.moveSpeed * dt;  // 不受 Shift 影响
    const float sy = sinf(pl.yaw), cy = cosf(pl.yaw);
    pl.pos.x += (sy * mf + cy * ms) * v;
    pl.pos.z += (cy * mf - sy * ms) * v;
    pl.pos.y += mu * v;
}

// 射线模式：SendInput 只发按键/滚轮，不发坐标移动；光标已在帧循环里 SetCursorPos 钉好。
bool TouchSendInputs(const INPUT* inputs, UINT count, const wchar_t* what) {
    const UINT sent = SendInput(count, const_cast<INPUT*>(inputs), sizeof(INPUT));
    if (sent != count) {
        Logf(L"[touch] SendInput %ls failed sent=%u/%u err=%lu", what, sent, count, GetLastError());
        return false;
    }
    return true;
}

bool TouchSendButton(TouchButton button, bool down) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    int heldIdx = -1;
    switch (button) {
    case TouchButton::Left:   in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; heldIdx = 0; break;
    case TouchButton::Right:  in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; heldIdx = 1; break;
    case TouchButton::Middle: in.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; heldIdx = 2; break;
    default: return false;
    }
    in.mi.dwExtraInfo = kTouchExtraInfo;
    const bool ok = TouchSendInputs(&in, 1, down ? L"button-down" : L"button-up");
    if (ok && heldIdx >= 0) g_touchHeldDown[heldIdx] = down;
    return ok;
}

// 射线退出（手机按着键时触发 ESC/返回/空白退出）时补发 up；调用前鼠标钩子必须已摘掉，
// 否则 up 可能被“空白吞点击”拦截，系统按键会卡在按下态。
void TouchReleaseHeldButtons() {
    static const TouchButton kButtons[3] = {TouchButton::Left, TouchButton::Right, TouchButton::Middle};
    for (int i = 0; i < 3; ++i) {
        if (!g_touchHeldDown[i]) continue;
        Logf(L"[touch] release held button=%ls on ray exit", TouchButtonName(kButtons[i]));
        TouchSendButton(kButtons[i], false);
    }
}

bool TouchSendClick(TouchButton button) {
    INPUT ins[2]{};
    int heldIdx = -1;
    for (int i = 0; i < 2; ++i) {
        ins[i].type = INPUT_MOUSE;
        const bool down = (i == 0);
        switch (button) {
        case TouchButton::Left:   ins[i].mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; heldIdx = 0; break;
        case TouchButton::Right:  ins[i].mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; heldIdx = 1; break;
        case TouchButton::Middle: ins[i].mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; heldIdx = 2; break;
        default: return false;
        }
        ins[i].mi.dwExtraInfo = kTouchExtraInfo;
    }
    const bool ok = TouchSendInputs(ins, 2, L"click");
    if (ok && heldIdx >= 0) g_touchHeldDown[heldIdx] = false;   // click 自己成对 down+up
    return ok;
}

bool TouchSendWheel(int notches) {
    if (notches == 0) return true;
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = MOUSEEVENTF_WHEEL;
    in.mi.mouseData = static_cast<DWORD>(static_cast<LONG>(notches) * WHEEL_DELTA);   // 向上为正
    in.mi.dwExtraInfo = kTouchExtraInfo;
    return TouchSendInputs(&in, 1, L"wheel");
}

// 射线按键：调用点必须在本帧 Pick + SetCursorPos 钉光标 + g_rayOnCard 更新之后。
void TouchExecutePendingRayButton(bool onCard, int hitIndex) {
    if (!g_touchRayButtonPending) return;
    const TouchCommand c = g_touchRayButton;
    g_touchRayButtonPending = false;
    if (g_mode != InputMode::RayPointer) {
        // 极少数情况（本帧模式被别处改掉）：放回队首，下一帧按新模式的语义处理。
        g_touchPending.push_front(c);
        return;
    }
    if (!onCard) {
        if (c.button == TouchButton::Left) {
            // 空白处左键：绝不转发给任何窗口，等价 ESC（与触摸注入空白退出同一语义）。
            g_rayEsc.store(true);
            Logf(L"[touch] button blank button=%ls action=%ls -> exit ray (g_rayEsc, nothing forwarded)",
                 TouchButtonName(c.button), TouchActionName(c.action));
        } else {
            Logf(L"[touch] button blank button=%ls action=%ls ignored (not left)",
                 TouchButtonName(c.button), TouchActionName(c.action));
        }
        return;
    }
    int sent = 0;
    bool ok = false;
    if (c.button == TouchButton::Wheel) {
        if (c.action == TouchAction::Wheel) {
            ok = TouchSendWheel(c.notches);
            sent = 1;
        }
    } else {
        switch (c.action) {
        case TouchAction::Down:  ok = TouchSendButton(c.button, true);  sent = 1; break;
        case TouchAction::Up:    ok = TouchSendButton(c.button, false); sent = 1; break;
        case TouchAction::Click: ok = TouchSendClick(c.button);         sent = 2; break;
        default: break;
        }
    }
    Logf(L"[touch] button hit=1 card=%d button=%ls action=%ls notches=%d sent=%d ok=%d cursor=(%d,%d) extra=0x%llX",
         hitIndex, TouchButtonName(c.button), TouchActionName(c.action), c.notches, sent, ok ? 1 : 0,
         g_rayPx, g_rayPy, static_cast<unsigned long long>(kTouchExtraInfo));
}

// scene 模式左键：按屏幕归一化点做一次与射线模式相同的相机投影 + SceneGraph::Pick；
// 命中可抓卡片才 EnterRayPointer，并把虚拟光标放到手指点。绝不 SetCursorPos/SendInput。
void TouchSceneButton(const Player& pl, const TouchCommand& c, float tanHalfX, int w, int h) {
    if (c.button != TouchButton::Left || (c.action != TouchAction::Click && c.action != TouchAction::Down)) {
        Logf(L"[touch] scene button ignored button=%ls action=%ls (only left click/down enters ray)",
             TouchButtonName(c.button), TouchActionName(c.action));
        return;
    }
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    const Camera cam = MakeCamera(pl);
    const float tanHalfY = tanHalfX * static_cast<float>(h) / static_cast<float>(w);
    const float px = Clampf(c.x * static_cast<float>(w - 1), 0.0f, static_cast<float>(w - 1));
    const float py = Clampf(c.y * static_cast<float>(h - 1), 0.0f, static_cast<float>(h - 1));
    const float ndcx = 2.0f * px / static_cast<float>(w) - 1.0f;
    const float ndcy = 1.0f - 2.0f * py / static_cast<float>(h);
    const XMMATRIX invRot = XMMatrixRotationX(-cam.pitch) * XMMatrixRotationY(cam.yaw);
    XMFLOAT3 rayDir{};
    XMStoreFloat3(&rayDir, XMVector3Normalize(XMVector3TransformNormal(
        XMVectorSet(ndcx * tanHalfX, ndcy * tanHalfY, 1.0f, 0.0f), invRot)));
    const PickResult p = g_scene.Pick(cam.pos, rayDir);
    Card* hit = g_scene.At(p.index);
    if (hit && hit->capturable && p.index >= 0 && p.t > 0.0f && IsWindow(hit->hwnd)) {
        Logf(L"[touch] scene button hit card=%d hwnd=%p at=(%.3f,%.3f) -> EnterRayPointer",
             p.index, hit->hwnd, c.x, c.y);
        EnterRayPointer(hit, cam, tanHalfX, w, h);
        g_rayTargetX = g_rayPosX = px;
        g_rayTargetY = g_rayPosY = py;
        g_rayPx = static_cast<int>(lroundf(px));
        g_rayPy = static_cast<int>(lroundf(py));
        g_rayPx = std::clamp(g_rayPx, 0, w - 1);
        g_rayPy = std::clamp(g_rayPy, 0, h - 1);
    } else {
        Logf(L"[touch] scene button miss at=(%.3f,%.3f) pick=%d t=%.3f -> ignored", c.x, c.y, p.index, p.t);
    }
}

// ---------------- 手机 WS 语义触控（S1-04/S1-05） ----------------
// 顺序：WS 线程只入队 → 渲染线程 TouchWsPollFrame() 每帧最多推进一个按下/抬起沿 →
// 主循环把状态翻成 PointerSample{source=User} 交给 Interactor::Submit()。
// 这里不调用 SceneGraph::Pick，不直接 EnterRayPointer，不碰任何 Windows 输入注入 API。
void TouchWsCancelUserPointer(const wchar_t* why) {
    if (!g_wsTouch.down) {
        g_wsTouch.pressed = false;
        g_wsTouch.released = false;
        return;
    }
    // 断线/切模式/离开 Scene：取消触摸按住而不是模拟一次“松开”，否则会误触发单击。
    g_interactor.ForceRelease(InputSource::User, g_scene);
    (void)g_interactor.TakeClick(InputSource::User);   // 丢弃未消费的旧单击
    g_wsTouch.down = false;
    g_wsTouch.pressed = false;
    g_wsTouch.released = false;
    Logf(L"[touch-ws] cancel active touch pointer (%s)", why);
}

void TouchWsPollFrame() {
    const uint32_t epoch = g_touchWs.Epoch();
    const uint64_t conn = g_touchWs.ActiveConn();
    if (epoch != g_wsTouch.epoch || conn != g_wsTouch.conn) {
        TouchWsCancelUserPointer(L"epoch/conn changed");
        g_wsTouch = TouchWsInputState{};
        g_wsTouch.epoch = epoch;
        g_wsTouch.conn = conn;
    }

    if (!g_touchWs.OwnsInput()) {
        TouchWsCancelUserPointer(L"ownership lost");
        TouchWsEvent stale;
        while (g_touchWs.PopEvent(stale)) {}
        g_wsTouch.pressed = false;
        g_wsTouch.released = false;
        return;
    }

    if (g_mode != InputMode::Scene) {
        TouchWsCancelUserPointer(L"left scene");
        TouchWsEvent stale;
        while (g_touchWs.PopEvent(stale)) {}
        g_wsTouch.pressed = false;
        g_wsTouch.released = false;
        return;
    }

    g_wsTouch.pressed = false;
    g_wsTouch.released = false;
    TouchWsEvent ev;
    while (g_touchWs.PopEvent(ev)) {
        if (ev.connId != conn || ev.epoch != epoch) continue;
        if (ev.action == TouchWsAction::Move) {
            g_wsTouch.x = ev.x;
            g_wsTouch.y = ev.y;
            continue;
        }
        if (ev.action == TouchWsAction::Down) {
            if (!g_wsTouch.down) {
                g_wsTouch.down = true;
                g_wsTouch.x = ev.x;
                g_wsTouch.y = ev.y;
                g_wsTouch.pressed = true;
                break;   // 本帧只推进一步沿；后面的 up/move 留到下一帧，避免同帧 down+up 被吞
            }
            continue;
        }
        if (ev.action == TouchWsAction::Up) {
            if (g_wsTouch.down) {
                g_wsTouch.down = false;
                g_wsTouch.x = ev.x;
                g_wsTouch.y = ev.y;
                g_wsTouch.released = true;
                break;
            }
            continue;
        }
    }
}

// 壳隐藏/桌面逻辑下没有可操作的卡片墙：清空 WS 队列并取消按下态，避免恢复后执行陈旧手势。
void TouchWsDiscardPending(const wchar_t* why) {
    TouchWsCancelUserPointer(why);
    TouchWsEvent stale;
    int dropped = 0;
    while (g_touchWs.PopEvent(stale)) ++dropped;
    g_wsTouch.pressed = false;
    g_wsTouch.released = false;
    if (dropped > 0) Logf(L"[touch-ws] dropped %d queued event(s) while shell hidden", dropped);
}

// 渲染线程每帧调用：先排空 HTTP 队列，再按到达顺序执行。射线按键会停在队首语义处，
// 等本帧射线 Pick/钉光标完成后再发（同一帧或下一帧），保证后面的命令不乱序。
void TouchDrainCommands(Player& pl, float tanHalfX, int w, int h) {
    // 显式输入归属仲裁：WS 语义会话在线且处于 touch/auto 时，旧的 8077 /touch/* 不应再驱动用户状态。
    // 已发出的 HTTP 按住按钮要补 up；队列里的旧命令全部丢弃。
    if (g_touchWs.OwnsInput()) {
        TouchCommand dropped;
        while (g_entityBridge.PopTouchCommand(dropped)) {}
        g_touchPending.clear();
        g_touchRayButtonPending = false;
        TouchReleaseHeldButtons();
        TouchResetMove();
        return;
    }
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (g_touchRayButtonPending) {
        g_touchPending.push_front(g_touchRayButton);
        g_touchRayButtonPending = false;
    }
    TouchCommand cmd;
    while (g_entityBridge.PopTouchCommand(cmd)) g_touchPending.push_back(cmd);

    while (!g_touchPending.empty()) {
        const TouchCommand c = g_touchPending.front();
        g_touchPending.pop_front();
        switch (c.type) {
        case TouchCommand::Type::Look:
            TouchApplyLook(pl, c);
            break;
        case TouchCommand::Type::Move: {
            g_touchMoveForward = c.forward;
            g_touchMoveRight = c.right;
            g_touchMoveUp = c.up;
            if (c.ms <= 0 || (c.forward == 0.0f && c.right == 0.0f && c.up == 0.0f)) {
                Logf(L"[touch] move stop (zero vector or ms=0) mode=%ls", TouchModeNameW());
                TouchResetMove();
            } else {
                g_touchMoveActive = true;
                g_touchMoveUntil = GetTickCount64() + static_cast<ULONGLONG>(c.ms);
                const ULONGLONG now = GetTickCount64();
                if (g_touchCmdMoveLogTick == 0 || now - g_touchCmdMoveLogTick >= 500) {   // 限频
                    Logf(L"[touch] move forward=%.2f right=%.2f up=%.2f ms=%d mode=%ls skipped=%d pos=(%.3f,%.3f,%.3f)",
                         c.forward, c.right, c.up, c.ms, TouchModeNameW(), g_touchCmdMoveLogSkipped,
                         pl.pos.x, pl.pos.y, pl.pos.z);
                    g_touchCmdMoveLogTick = now;
                    g_touchCmdMoveLogSkipped = 0;
                } else {
                    ++g_touchCmdMoveLogSkipped;
                }
            }
            break;
        }
        case TouchCommand::Type::Pointer:
            if (g_mode == InputMode::RayPointer) {
                g_rayTargetX = Clampf(c.x * static_cast<float>(w - 1), 0.0f, static_cast<float>(w - 1));
                g_rayTargetY = Clampf(c.y * static_cast<float>(h - 1), 0.0f, static_cast<float>(h - 1));
                const ULONGLONG now = GetTickCount64();
                if (g_touchPointerLogTick == 0 || now - g_touchPointerLogTick >= 250) {   // 限频
                    Logf(L"[touch] pointer xy=(%.3f,%.3f) -> target=(%.1f,%.1f) skipped=%d",
                         c.x, c.y, g_rayTargetX, g_rayTargetY, g_touchPointerLogSkipped);
                    g_touchPointerLogTick = now;
                    g_touchPointerLogSkipped = 0;
                } else {
                    ++g_touchPointerLogSkipped;
                }
            }
            break;
        case TouchCommand::Type::Button:
            if (g_mode == InputMode::Scene) {
                TouchSceneButton(pl, c, tanHalfX, w, h);
            } else if (g_mode == InputMode::RayPointer) {
                g_rayTargetX = Clampf(c.x * static_cast<float>(w - 1), 0.0f, static_cast<float>(w - 1));
                g_rayTargetY = Clampf(c.y * static_cast<float>(h - 1), 0.0f, static_cast<float>(h - 1));
                g_touchRayButton = c;
                g_touchRayButtonPending = true;
                return;   // 等本帧射线逻辑 Pick/钉光标之后再发；后续命令下一帧再按序执行
            }
            break;
        case TouchCommand::Type::Back:
            if (g_mode == InputMode::RayPointer) {
                Logf(L"[touch] back -> exit ray");
                ExitRayPointer();
            }
            break;
        }
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_HOTKEY:
        // 射线模式下前台是目标窗口、热键会进目标；此处只处理 3D/桌面逻辑下的呼出/隐藏
        if (wp == kHotkeyToggle && g_mode != InputMode::RayPointer) {
            // --desk：Ctrl+Alt+Space 不是"隐藏壳"（墙就是桌面，隐藏了只剩裸桌面），而是"接管/交还"光标
            if (g_deskMode) DeskArmToggle();
            else ToggleShell();
        } else if (wp == kHotkeyEnterScene) {
            EnterSceneFromDesktop(L"hotkey");
        } else if (wp == kHotkeyReloadScene) {
            RequestSceneReload(L"hotkey");
        } else if (wp == kHotkeyHideWall) {
            ToggleHideWall();
        }
        return 0;
    case WM_INPUT: {
        // 射线模式：物理鼠标位移走 RawInput（与光标被 SetCursorPos 钉住无关），累积后移动虚拟瞄准点
        RAWINPUT ri{};
        UINT sz = sizeof(ri);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) !=
            static_cast<UINT>(-1)) {
            if (ri.header.dwType == RIM_TYPEMOUSE) {
                const RAWMOUSE& rm = ri.data.mouse;
                if ((rm.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
                    g_rawDx.fetch_add(rm.lLastX);
                    g_rawDy.fetch_add(rm.lLastY);
                }
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    case WM_MOUSEACTIVATE:
        // 指针模式下真实键盘已经交给前台的目标窗口：鼠标点壳时不要激活壳，否则前台被抢回来键盘就断了
        if (g_mode == InputMode::CardPointer) return MA_NOACTIVATE;
        break;
    case kMsgShowShell:
        // 已有实例在“桌面逻辑”（壳隐藏）或后台时，再次双击 exe：把它拉回 3D 壳并抢回前台
        // 若当时正处于射线模式，必须先做完整退出清理（恢复目标层级/系统光标/输入钩子）
        if (g_mode == InputMode::RayPointer) ExitRayPointer();
        else if (g_mode == InputMode::CardPointer) ExitPointerMode();
        if (!g_shellShown) {
            ToggleShell();
        } else {
            g_mode = InputMode::Scene;
            g_ptrDragHwnd = nullptr;
            BringShellFront();
            g_input.Capture(g_shell);
            g_prevLButton = true;
        }
        Logf(L"[init] re-show request from 2nd launch -> shell shown=%d", g_shellShown ? 1 : 0);
        return 0;
    case kMsgTrayIcon: {
        const UINT ev = LOWORD(lp);
        if (ev == WM_LBUTTONUP || ev == WM_LBUTTONDBLCLK) {
            Logf(L"[selfcheck] TRAY_CLICK{shell_visible=%d}", g_shellShown ? 1 : 0);
            if (!g_shellShown) ToggleShell();
            else BringShellFront();
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        const int d = GET_WHEEL_DELTA_WPARAM(wp);
        g_wheelAccum += d;
        return 0;
    }
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        return 0;   // 吞掉 Alt 触发的系统菜单/提示音；Alt 升降在帧循环里轮询
    case WM_KEYDOWN:
    case WM_KEYUP:
        if (ChatIsOpen() && wp == VK_ESCAPE && msg == WM_KEYDOWN) {
            if (!ChatIsComposingIme()) { ChatCloseChat(); return 0; }   // 输入法正在拼字时 ESC 让给输入法取消组合
        }
        if (ChatIsOpen() && msg == WM_KEYDOWN && !ChatIsComposingIme()) {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (ctrl && wp == 'V') { ChatPasteClipboard(); return 0; }
            if (ctrl && wp == 'O') { ChatPickFiles(); return 0; }
            // 退格不在这里处理：WM_CHAR 0x08 自带按键重复，按住就是连删
        }
        if (wp == VK_ESCAPE) {
            if (msg == WM_KEYDOWN) {
                if (g_mode == InputMode::Settings) {
                    if (g_keyCaptureActive) {
                        const bool hasMods = KeyDown(VK_CONTROL) || KeyDown(VK_MENU) || KeyDown(VK_SHIFT);
                        if (!hasMods) CancelKeyCapture(L"esc_keydown");   // 纯 ESC 取消；带修饰键的 ESC 留给录制组合键
                    } else {
                        LeaveSettingsToScene();   // 设置页 ESC 固定保留：回到 3D 场景
                    }
                } else if (g_mode == InputMode::Scene) {
                    if (!g_deskMode) EnterSettings(L"ESC in 3D");   // 3D 第一下：先进入设置页（固定保留）
                    // --desk：ESC 是"交还鼠标"，由帧循环里的 DeskArmToggle 处理（墙纸态设置页拿不到键盘焦点）
                }
                // 射线/卡片指针模式：退出键由 RayKeyboardProc / 帧循环轮询 exitKey 处理，
                // 不再硬编码 ESC（改绑后 ESC 可原样传给目标窗口）
            }
            return 0;
        }
        if (g_mode == InputMode::CardPointer || g_mode == InputMode::RayPointer) {
            // 指针模式下目标窗口已是前台，键盘（含输入法/组合键）由系统原生送达，不再 PostMessage 转发
            return 0;
        }
        if (msg == WM_KEYUP) break;
        break;   // Enter / R / V 改为帧循环轮询边沿：中文输入法激活时会吞掉字母/回车的 WM_KEYDOWN
    case WM_CHAR:
        if (g_mode == InputMode::CardPointer) return 0;
        if (ChatIsOpen()) {
            // 输入框要的是字符，不是按键：这里收 WM_CHAR（含中文输入法提交后的字），不再靠轮询 VK
            if (wp == 0x0D) { ChatSubmit(); return 0; }
            if (wp == 0x08) { ChatBackspace(); return 0; }
            if (wp >= 0x20 && wp != 0x7F) { const wchar_t ch = static_cast<wchar_t>(wp); ChatAppendText(&ch, 1); return 0; }
        }
        return 0;
    case WM_IME_STARTCOMPOSITION:
        if (ChatIsOpen()) {
            ChatSetImeComposing(true);
            ChatSyncImeWindow(hwnd);   // 候选窗贴面板光标
            return 0;                  // 组合串自己画在面板里，不让 DefWindowProc 画一份飘着的
        }
        break;
    case WM_IME_ENDCOMPOSITION:
        if (ChatIsOpen()) ChatSetImeComposing(false);
        break;
    case WM_IME_COMPOSITION: {
        if (!ChatIsOpen()) break;
        HIMC himc = ImmGetContext(hwnd);
        if (!himc) break;
        if (lp & GCS_RESULTSTR) {
            const LONG n = ImmGetCompositionStringW(himc, GCS_RESULTSTR, nullptr, 0);
            if (n > 0) {
                std::wstring s(static_cast<size_t>(n / sizeof(wchar_t)), L'\0');
                ImmGetCompositionStringW(himc, GCS_RESULTSTR, &s[0], n);
                ChatAppendText(s.c_str(), static_cast<int>(s.size()));   // 中文上屏：整段追加
            }
            ChatSetCompText(nullptr, 0);
        }
        if (lp & GCS_COMPSTR) {
            const LONG n = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
            if (n > 0) {
                std::wstring s(static_cast<size_t>(n / sizeof(wchar_t)), L'\0');
                ImmGetCompositionStringW(himc, GCS_COMPSTR, &s[0], n);
                ChatSetCompText(s.c_str(), static_cast<int>(s.size()));   // 拼音阶段（还没上屏）
            } else {
                ChatSetCompText(nullptr, 0);
            }
        }
        ImmReleaseContext(hwnd, himc);
        ChatSyncImeWindow(hwnd);
        return 0;
    }
    case WM_CLOSE:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// 主体：3 阶魔方（3×3×3 = 27 个小立方体，黑色塑料块 + 6 面彩色贴纸）。
// 不是整块自转，而是像真魔方一样自动扭：每次随机挑一层（轴 0/1/2 × 层 ±1 × 方向 ±1）拧 90°，
// 0.26 s 拧完（smoothstep），停 0.10 s 再拧下一层；拧完把小方块的位置/朝向按 90° 整数矩阵落位。
float g_sceneEnvStrength = 1.0f;   // shared scene light state (1 = lit room, 0 = furnace)
bool  g_furnaceMode = false;       // --furnace launch flag: no global hotkeys

struct RubikCube {
    struct Cubie {
        int           pos[3];   // 逻辑坐标 -1..1
        int           rot[3][3];// 局部→逻辑 朝向（行向量：w = v * rot），初值单位阵
        unsigned char col[6];   // 贴在局部 6 个面上的颜色编号：0:+x 1:-x 2:+y 3:-y 4:+z 5:-z；0=无贴纸
    };
    Cubie cubies[27];
    int   axis = -1, layer = 0, dir = 0;   // 当前正在拧的层；axis=-1 = 停顿中
    float t = 0.0f;                        // 当前这一拧的进度 0..1
    float pause = 0.35f;                   // 停顿剩余秒
    int   lastAxis = -1, lastLayer = 0;
    unsigned rng = 0x9E3779B9u;

    const float pitch = kCubeSide / 3.0f;
    const float ch    = pitch * 0.475f;        // 小块半边（块间留 ~5% 黑缝）
    const float sh    = pitch * 0.475f * 0.86f;// 贴纸半边
    const float eps   = pitch * 0.475f * 0.04f;// 贴纸外移，避免与塑料面同深度闪烁

    // 绕轴 ax 拧 d*90° 的整数矩阵（与 DirectXMath 同一旋转约定，保证动画末帧与落位一致）
    static void Rot90(int ax, int d, int out[3][3]) {
        const XMMATRIX M = XMMatrixRotationAxis(
            XMVectorSet(ax == 0 ? 1.0f : 0.0f, ax == 1 ? 1.0f : 0.0f, ax == 2 ? 1.0f : 0.0f, 0.0f),
            d * XM_PIDIV2);
        XMFLOAT4X4 m;
        XMStoreFloat4x4(&m, M);
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j)
                out[i][j] = static_cast<int>(lroundf(m.m[i][j]));
    }

    unsigned NextRand() { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

    void Init() {
        int n = 0;
        for (int i = -1; i <= 1; ++i) {
            for (int j = -1; j <= 1; ++j) {
                for (int k = -1; k <= 1; ++k) {
                    Cubie& c = cubies[n++];
                    c.pos[0] = i; c.pos[1] = j; c.pos[2] = k;
                    for (int a = 0; a < 3; ++a)
                        for (int b = 0; b < 3; ++b) c.rot[a][b] = (a == b) ? 1 : 0;
                    for (int f = 0; f < 6; ++f) c.col[f] = 0;
                    if (i ==  1) c.col[0] = 1;   // +X 红
                    if (i == -1) c.col[1] = 2;   // -X 橙
                    if (j ==  1) c.col[2] = 3;   // +Y 白
                    if (j == -1) c.col[3] = 4;   // -Y 黄
                    if (k ==  1) c.col[4] = 5;   // +Z 绿
                    if (k == -1) c.col[5] = 6;   // -Z 蓝
                }
            }
        }
    }

    // 把当前转动的层按 90° 落位：位置 pos = pos * R，朝向 rot = rot * R
    void Snap() {
        int R[3][3];
        Rot90(axis, dir, R);
        for (Cubie& c : cubies) {
            if (c.pos[axis] != layer) continue;
            int np[3] = {0, 0, 0};
            for (int a = 0; a < 3; ++a)
                for (int j = 0; j < 3; ++j) np[j] += c.pos[a] * R[a][j];
            memcpy(c.pos, np, sizeof(np));
            int nr[3][3];
            for (int a = 0; a < 3; ++a) {
                for (int j = 0; j < 3; ++j) {
                    nr[a][j] = 0;
                    for (int k = 0; k < 3; ++k) nr[a][j] += c.rot[a][k] * R[k][j];
                }
            }
            memcpy(c.rot, nr, sizeof(nr));
        }
    }

    void Update(float dt) {
        if (axis < 0) {
            pause -= dt;
            if (pause <= 0.0f) {
                do {
                    axis  = static_cast<int>(NextRand() % 3);
                    layer = (NextRand() & 1) ? 1 : -1;
                } while (axis == lastAxis && layer == lastLayer);   // 不连续拧同一层
                dir = (NextRand() & 1) ? 1 : -1;
                lastAxis = axis; lastLayer = layer;
                t = 0.0f;
            }
            return;
        }
        t += dt / 0.26f;
        if (t >= 1.0f) {
            t = 1.0f;
            Snap();
            axis = -1;
            pause = 0.10f;
        }
    }

    // 魔方本体朝向随相机（相当于挂在视野里）：固定的展示倾角再乘相机朝向 Ry(camYaw)*Rx(-camPitch)，
    // 这样转视角时魔方始终以同样的角度对着你，不会在世界里固定着、侧着看很怪。
    void Draw(Renderer& r, const XMFLOAT3& center, float camYaw, float camPitch) const {
        static const float kCol[7][3] = {
            {0.060f, 0.060f, 0.068f},   // 0 塑料
            {0.86f, 0.10f, 0.10f},      // 1 红
            {1.00f, 0.45f, 0.04f},      // 2 橙
            {0.95f, 0.95f, 0.95f},      // 3 白
            {1.00f, 0.84f, 0.05f},      // 4 黄
            {0.06f, 0.62f, 0.24f},      // 5 绿
            {0.08f, 0.34f, 0.86f},      // 6 蓝
        };
        // 固定展示角度（整体不自转）：同时能看到三个面；再乘相机世界旋转，使魔方与视野平行
        const XMMATRIX camRot = XMMatrixRotationX(-camPitch) * XMMatrixRotationY(camYaw);
        const XMMATRIX tilt = XMMatrixRotationX(-0.40f) * XMMatrixRotationZ(0.16f) * XMMatrixRotationY(0.62f) * camRot;
        XMFLOAT3 L;
        // Same world-space sun direction as the shared SceneLight rig (no 5th light direction).
        XMStoreFloat3(&L, XMVector3TransformNormal(XMVector3Normalize(XMVectorSet(-0.08f, 0.50f, -0.86f, 0.0f)), camRot));
        XMStoreFloat3(&L, XMVector3Normalize(XMLoadFloat3(&L)));

        XMMATRIX anim = XMMatrixIdentity();
        if (axis >= 0) {
            const float s = t * t * (3.0f - 2.0f * t);
            anim = XMMatrixRotationAxis(
                XMVectorSet(axis == 0 ? 1.0f : 0.0f, axis == 1 ? 1.0f : 0.0f, axis == 2 ? 1.0f : 0.0f, 0.0f),
                dir * XM_PIDIV2 * s);
        }
        static const float kCornerSgn[4][2] = {{-1.0f, 1.0f}, {1.0f, 1.0f}, {1.0f, -1.0f}, {-1.0f, -1.0f}};
        const XMMATRIX toCenter = XMMatrixTranslation(center.x, center.y, center.z);

        for (const Cubie& c : cubies) {
            float of[3][3];
            for (int a = 0; a < 3; ++a)
                for (int b = 0; b < 3; ++b) of[a][b] = static_cast<float>(c.rot[a][b]);
            const XMMATRIX ori = XMMatrixSet(of[0][0], of[0][1], of[0][2], 0.0f,
                                             of[1][0], of[1][1], of[1][2], 0.0f,
                                             of[2][0], of[2][1], of[2][2], 0.0f,
                                             0.0f, 0.0f, 0.0f, 1.0f);
            const XMMATRIX moving = (axis >= 0 && c.pos[axis] == layer) ? anim : XMMatrixIdentity();
            const XMMATRIX M = ori *
                               XMMatrixTranslation(c.pos[0] * pitch, c.pos[1] * pitch, c.pos[2] * pitch) *
                               moving * tilt * toCenter;
            const XMMATRIX N = ori * moving * tilt;   // 法线变换（纯旋转）

            for (int f = 0; f < 6; ++f) {
                const int a = f / 2;
                const float sg = (f % 2 == 0) ? 1.0f : -1.0f;   // f=0:+x 1:-x 2:+y 3:-y 4:+z 5:-z
                const int t1 = (a + 1) % 3, t2 = (a + 2) % 3;
                float nl[3] = {0.0f, 0.0f, 0.0f};
                nl[a] = sg;
                XMFLOAT3 nw;
                XMStoreFloat3(&nw, XMVector3TransformNormal(XMVectorSet(nl[0], nl[1], nl[2], 0.0f), N));
                const float diff = nw.x * L.x + nw.y * L.y + nw.z * L.z;
                const float amb = 0.55f * (0.5f + 0.5f * nw.y) + 0.35f * (0.5f - 0.5f * nw.y);
                const float br = g_sceneEnvStrength * (amb + 0.45f * (diff > 0.0f ? diff : 0.0f))
                               + (1.0f - g_sceneEnvStrength) * 0.02f;

                auto drawFace = [&](float out, float half, int ci) {
                    XMFLOAT3 q4[4];
                    for (int q = 0; q < 4; ++q) {
                        float l[3] = {0.0f, 0.0f, 0.0f};
                        l[a]  = sg * out;
                        l[t1] = kCornerSgn[q][0] * half;
                        l[t2] = kCornerSgn[q][1] * half;
                        XMStoreFloat3(&q4[q], XMVector3TransformCoord(XMVectorSet(l[0], l[1], l[2], 1.0f), M));
                    }
                    const float rgba[4] = {kCol[ci][0] * br, kCol[ci][1] * br, kCol[ci][2] * br, 1.0f};
                    r.DrawQuad(q4, nullptr, rgba, nw);
                };
                drawFace(ch, ch, 0);                             // 塑料块体
                if (c.col[f] != 0) drawFace(ch + eps, sh, c.col[f]);   // 贴纸
            }
        }
    }
};

RubikCube g_rubik;

// 不能抓帧的卡片（最小化/受保护/独占全屏）：GDI 画一张“标题栏条 + 标题文字”的 BGRA 纹理，
// 按 hwnd 缓存（标题变了才重画），贴到灰卡上——否则七八张灰卡长得一模一样，根本数不清开了几个窗口。
struct GreyLabel {
    std::wstring title;
    unsigned char kind = 255;
    ComPtr<ID3D11ShaderResourceView> srv;
};
std::unordered_map<HWND, GreyLabel> g_greyLabels;

ID3D11ShaderResourceView* GreyLabelSrv(const Card& c) {
    GreyLabel& e = g_greyLabels[c.hwnd];
    const unsigned char k = static_cast<unsigned char>(c.kind);
    if (e.srv && e.title == c.title && e.kind == k) return e.srv.Get();

    float bg[3];
    switch (c.kind) {
    case WindowKind::Minimized:           bg[0] = 0.30f; bg[1] = 0.30f; bg[2] = 0.34f; break;
    case WindowKind::Protected:           bg[0] = 0.45f; bg[1] = 0.16f; bg[2] = 0.16f; break;
    case WindowKind::ExclusiveFullscreen: bg[0] = 0.16f; bg[1] = 0.24f; bg[2] = 0.45f; break;
    case WindowKind::Popup:               bg[0] = 0.14f; bg[1] = 0.18f; bg[2] = 0.28f; break;
    default:                              bg[0] = 0.32f; bg[1] = 0.26f; bg[2] = 0.14f; break;
    }
    const int W = 512;
    int H = static_cast<int>(lroundf(512.0f / (c.aspect > 0.2f ? c.aspect : 1.78f)));
    H = H < 160 ? 160 : (H > 768 ? 768 : H);

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;   // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!dc || !bmp || !bits) {
        if (dc) DeleteDC(dc);
        return nullptr;
    }
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    auto to8 = [](float v) { return static_cast<unsigned int>(Clampf(v, 0.0f, 1.0f) * 255.0f); };
    const unsigned int px = (255u << 24) | (to8(bg[2]) << 16) | (to8(bg[1]) << 8) | to8(bg[0]);
    const unsigned int bar = (255u << 24) | (to8(bg[2] + 0.16f) << 16) | (to8(bg[1] + 0.16f) << 8) | to8(bg[0] + 0.16f);
    auto* p = static_cast<unsigned int*>(bits);
    for (int i = 0; i < W * H; ++i) p[i] = px;
    const int barH = H / 7;
    for (int y = 0; y < barH && y < H; ++y)
        for (int x = 0; x < W; ++x) p[y * W + x] = bar;

    HFONT font = CreateFontW(-(std::max)(18, H / 7), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
                             L"Microsoft YaHei UI");
    HGDIOBJ oldFont = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(236, 238, 244));
    RECT tr{H / 9, barH + H / 12, W - H / 9, H - H / 12};
    std::wstring t = c.title.empty() ? L"(无标题)" : c.title;
    DrawTextW(dc, t.c_str(), static_cast<int>(t.size()), &tr, DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, oldFont);
    DeleteObject(font);
    GdiFlush();

    ID3D11ShaderResourceView* srv = g_renderer.CreateBgraSrv(bits, W, H, W * 4);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);

    e.title = c.title;
    e.kind = k;
    e.srv.Attach(srv);
    return e.srv.Get();
}

// ================= 「跟模型对话」输入框 + 头顶气泡（L3 表达层） =================
// 设计口径（TRAE + 元宝两份评审合并）：
//   * 模型不靠角落仪表盘说话，把话直接说在自己头顶（气泡），2 秒淡出；
//   * 用户用可改绑的快捷键（默认 F9）唤出输入框下达目标 / stop / continue；
//   * 输入框打开时场景操控暂停（避免打字触发 R/V/Enter 等场景键）。

static ID3D11ShaderResourceView* BuildHudTextSrv(const std::wstring& text, int W, int H, int fontPx,
                                                 COLORREF bg, COLORREF fg, COLORREF edge) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!dc || !bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        if (dc) DeleteDC(dc);
        return nullptr;
    }
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    {
        HBRUSH b = CreateSolidBrush(bg);
        RECT all{0, 0, W, H};
        FillRect(dc, &all, b);
        DeleteObject(b);
    }
    {
        HPEN p = CreatePen(PS_SOLID, 2, edge);
        HGDIOBJ op = SelectObject(dc, p);
        HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
        RoundRect(dc, 2, 2, W - 2, H - 2, 24, 24);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(p);
    }
    HFONT font = CreateFontW(-fontPx, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
                             L"Microsoft YaHei UI");
    HGDIOBJ oldFont = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, fg);
    RECT tr{20, 12, W - 20, H - 10};
    DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &tr,
              DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, oldFont);
    DeleteObject(font);
    GdiFlush();
    // GDI 不写 alpha：这里统一补成不透明，避免 HUD 混合后整块消失
    unsigned char* p = static_cast<unsigned char*>(bits);
    for (int i = 0; i < W * H; ++i) p[i * 4 + 3] = 255;
    ID3D11ShaderResourceView* srv = g_renderer.CreateBgraSrv(bits, W, H, W * 4);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
    return srv;
}

struct SpeechBubbleState {
    std::wstring text;
    std::wstring drawn;
    int64_t      until = 0;
    ID3D11ShaderResourceView* srv = nullptr;
};
SpeechBubbleState g_bubbleState;

void SayBubble(const std::wstring& text, int ms) {
    g_bubbleState.text = text;
    g_bubbleState.until = AgentNow() + (ms > 0 ? ms : 2000);
    Logf(L"[bubble] %s", text.c_str());
}

// 输入框里的一个附件：一期只做「收集 + 落盘 + 回执」，不喂给模型（Intent 不碰附件）
struct ChatAttachment {
    std::wstring kind;      // L"image" / L"video"
    std::wstring path;      // 图片：已复制进 attachments/<时间戳>/；视频：记原路径（不搬大文件）
    std::wstring name;      // 显示名（文件名）
    std::wstring summary;   // 例 L"1024×768" / L"00:12 · 1920×1080"
    std::vector<uint8_t> px;   // 96×54 BGRA 缩略图（CPU 侧，直接 blit 进面板 DIB）
    int tw = 0, th = 0;
};

struct ModelChatState {
    bool         open = false;
    std::wstring input;
    std::wstring comp;          // 输入法正在拼、还没上屏的组合串（GCS_COMPSTR）
    std::wstring status;
    int64_t      statusUntil = 0;
    std::wstring drawnKey;
    ID3D11ShaderResourceView* srv = nullptr;
    std::vector<ChatAttachment> attach;
    std::wstring sessionDir;    // attachments/<时间戳>/，每次提交后重置
    float        caretPxX = 0, caretPxY = 0;   // 面板里光标的客户区像素坐标（InputMethod 候选窗贴它）
};
ModelChatState g_chat;
bool g_imeComposing = false;

void ChatExecute();   // 实现在下面（解析指令 → 决策槽）

bool ChatIsOpen() { return g_chat.open; }
bool ChatIsComposingIme() { return g_imeComposing; }
void ChatSetImeComposing(bool on) {
    g_imeComposing = on;
    if (!on) g_chat.comp.clear();
}
void ChatSetCompText(const wchar_t* s, int len) {
    if (!g_chat.open) return;
    if (!s || len <= 0) {
        g_chat.comp.clear();
        return;
    }
    g_chat.comp.assign(s, static_cast<size_t>(len));
}
void ChatAppendText(const wchar_t* s, int len) {
    if (!g_chat.open || len <= 0) return;
    g_chat.input.append(s, static_cast<size_t>(len));
}
void ChatBackspace() {
    if (!g_chat.open || g_chat.input.empty()) return;
    g_chat.input.pop_back();
}
void ChatSubmit() {
    if (!g_chat.open) return;
    ChatExecute();
}
void ChatCloseChat() {
    g_chat.open = false;
    g_imeComposing = false;
    g_chat.comp.clear();
    ChatClearAttachments();   // ESC 是"算了"，草稿附件一并丢弃
    Logf(L"[chat] console closed (esc)");
}

void ChatSetStatus(const std::wstring& s) {
    g_chat.status = s;
    g_chat.statusUntil = AgentNow() + 2600;
    Logf(L"[chat] %s", s.c_str());
}

// ================= 附件收集层（图片 / 视频） =================
// 一期口径（TRAE + 元宝 评审合并）：模型侧现在没有受理人——Intent 只有 title/uv，
// 8712 那套 V-JEPA 看的是"接下来发生什么物理变化"而不是"图里是什么"。
// 所以这里只做「能贴进来 / 能收住 / 有回执」，不做「喂给模型」：
//   图片 → 复制进 %LOCALAPPDATA%\PaperSpace\attachments\<时间戳>\（原件可能被移走）
//   视频 → 只记原路径 + 首帧缩略图 + 时长/分辨率（不搬大文件、不抽帧、不引 FFmpeg）
//   每次提交 → 追加一条 chatlog.jsonl（将来接 VLM 直接读这段，不用改协议）
using Microsoft::WRL::ComPtr;

static constexpr int kThumbW = 150;
static constexpr int kThumbH = 84;
static constexpr int kWholePanelH = 336;   // 有附件时面板长高（190 塞不下缩略条）

static std::wstring PsLowerPath(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}
static bool PsImageExt(const std::wstring& low) {
    return low.ends_with(L".png") || low.ends_with(L".jpg") || low.ends_with(L".jpeg") ||
           low.ends_with(L".bmp") || low.ends_with(L".gif") || low.ends_with(L".webp");
}
static bool PsVideoExt(const std::wstring& low) {
    return low.ends_with(L".mp4") || low.ends_with(L".mov") || low.ends_with(L".webm") ||
           low.ends_with(L".mkv") || low.ends_with(L".avi") || low.ends_with(L".m4v");
}
// 文件类附件（文档/表格/压缩包/代码/文本）：除了"可执行/脚本"，一律当普通文件收
static bool PsBlockedExt(const std::wstring& low) {
    return low.ends_with(L".exe") || low.ends_with(L".bat") || low.ends_with(L".cmd") ||
           low.ends_with(L".com") || low.ends_with(L".scr") || low.ends_with(L".msi") ||
           low.ends_with(L".dll") || low.ends_with(L".lnk") || low.ends_with(L".ps1") ||
           low.ends_with(L".vbs") || low.ends_with(L".sys") || low.ends_with(L".ocx");
}

static std::wstring PsAttachRoot() {
    const std::wstring sp = ps::UserSettingsPath();
    const size_t p = sp.find_last_of(L'\\');
    std::wstring dir = (p == std::wstring::npos) ? std::wstring(L".") : sp.substr(0, p);
    dir += L"\\attachments";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

static std::wstring ChatSessionDir() {
    if (!g_chat.sessionDir.empty()) return g_chat.sessionDir;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[64] = {};
    swprintf(buf, 64, L"%04d%02d%02d_%02d%02d%02d", st.wYear, st.wMonth, st.wDay, st.wHour,
             st.wMinute, st.wSecond);
    std::wstring d = PsAttachRoot() + L"\\" + buf;
    CreateDirectoryW(d.c_str(), nullptr);
    g_chat.sessionDir = d;
    return d;
}

static bool PsComReady() {
    static int st = 0;
    if (st) return st > 0;
    // 壳里可能有别的组件先 CoInitialize 了不同模型，RPC_E_CHANGED_MODE 也算能用
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    st = (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) ? 1 : -1;
    return st > 0;
}

// 取缩略图原始像素（BGRA）。shellFirst=true 时先用系统缩略图（视频最省事，零解码），
// 拿不到再退回 WIC 解码。ow/oh 是原始尺寸（图片用于显示 1024×768 这类摘要）。
static bool PsDecodeThumb(const std::wstring& path, bool shellFirst, std::vector<uint8_t>& raw,
                          int& rw, int& rh, int& ow, int& oh) {
    raw.clear();
    rw = rh = ow = oh = 0;
    if (!PsComReady()) return false;
    constexpr UINT kMaxSide = 192;
    if (shellFirst) {
        ComPtr<IShellItemImageFactory> fac;
        if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&fac)))) {
            HBITMAP hbm = nullptr;
            const SIZE sz{kMaxSide, kMaxSide * 9 / 16};
            if (SUCCEEDED(fac->GetImage(sz, SIIGBF_BIGGERSIZEOK, &hbm)) && hbm) {
                BITMAP bm{};
                bool ok = false;
                if (GetObjectW(hbm, sizeof(bm), &bm) && bm.bmWidth > 0 && bm.bmHeight > 0) {
                    const int w = bm.bmWidth, h = bm.bmHeight;
                    BITMAPINFO bi{};
                    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    bi.bmiHeader.biWidth = w;
                    bi.bmiHeader.biHeight = -h;
                    bi.bmiHeader.biPlanes = 1;
                    bi.bmiHeader.biBitCount = 32;
                    bi.bmiHeader.biCompression = BI_RGB;
                    std::vector<uint8_t> tmp(static_cast<size_t>(w) * h * 4);
                    if (HDC dc = CreateCompatibleDC(nullptr)) {
                        ok = GetDIBits(dc, hbm, 0, static_cast<UINT>(h), tmp.data(), &bi, DIB_RGB_COLORS) ==
                             static_cast<UINT>(h);
                        DeleteDC(dc);
                    }
                    if (ok) {
                        raw.swap(tmp);
                        rw = ow = w;
                        rh = oh = h;
                        DeleteObject(hbm);
                        return true;
                    }
                }
                DeleteObject(hbm);
            }
        }
        raw.clear();
    }
    ComPtr<IWICImagingFactory> fac;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac))))
        return false;
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(fac->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                              WICDecodeMetadataCacheOnDemand, &dec)))
        return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return false;
    UINT fw = 0, fh = 0;
    if (FAILED(frame->GetSize(&fw, &fh)) || fw == 0 || fh == 0) return false;
    ow = static_cast<int>(fw);
    oh = static_cast<int>(fh);
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(fac->CreateFormatConverter(&conv))) return false;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr,
                                0.0, WICBitmapPaletteTypeCustom)))
        return false;
    const double sc = (std::min)(1.0, static_cast<double>(kMaxSide) / static_cast<double>((std::max)(fw, fh)));
    const UINT tw = static_cast<UINT>((std::max)(1.0, fw * sc));
    const UINT th2 = static_cast<UINT>((std::max)(1.0, fh * sc));
    ComPtr<IWICBitmapScaler> scaler;
    if (SUCCEEDED(fac->CreateBitmapScaler(&scaler)) &&
        SUCCEEDED(scaler->Initialize(frame.Get(), tw, th2, WICBitmapInterpolationModeFant))) {
        ComPtr<IWICFormatConverter> cv2;
        if (SUCCEEDED(fac->CreateFormatConverter(&cv2)) &&
            SUCCEEDED(cv2->Initialize(scaler.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                      nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            raw.resize(static_cast<size_t>(tw) * th2 * 4);
            if (SUCCEEDED(cv2->CopyPixels(nullptr, tw * 4, static_cast<UINT>(raw.size()), raw.data()))) {
                rw = static_cast<int>(tw);
                rh = static_cast<int>(th2);
                return true;
            }
        }
    }
    raw.resize(static_cast<size_t>(fw) * fh * 4);
    if (FAILED(conv->CopyPixels(nullptr, fw * 4, static_cast<UINT>(raw.size()), raw.data()))) return false;
    rw = static_cast<int>(fw);
    rh = static_cast<int>(fh);
    return true;
}

// 等比居中铺进 96×54 画布（深色底，避免缩略图空块看着像坏图）
static void PsFitCanvas(const std::vector<uint8_t>& raw, int rw, int rh, std::vector<uint8_t>& out) {
    out.assign(static_cast<size_t>(kThumbW) * kThumbH * 4, 0);
    for (int i = 0; i < kThumbW * kThumbH; ++i) {
        out[i * 4 + 0] = 20;
        out[i * 4 + 1] = 26;
        out[i * 4 + 2] = 38;
        out[i * 4 + 3] = 255;
    }
    if (rw <= 0 || rh <= 0 || raw.empty()) return;
    const double sc = (std::min)(static_cast<double>(kThumbW) / rw, static_cast<double>(kThumbH) / rh);
    const int dw = (std::max)(1, static_cast<int>(rw * sc));
    const int dh = (std::max)(1, static_cast<int>(rh * sc));
    const int ox = (kThumbW - dw) / 2, oy = (kThumbH - dh) / 2;
    for (int y = 0; y < dh; ++y) {
        const int sy = (std::min)(rh - 1, static_cast<int>(y / sc));
        for (int x = 0; x < dw; ++x) {
            const int sx = (std::min)(rw - 1, static_cast<int>(x / sc));
            const size_t si = (static_cast<size_t>(sy) * rw + sx) * 4;
            const size_t di = (static_cast<size_t>(oy + y) * kThumbW + (ox + x)) * 4;
            out[di + 0] = raw[si + 0];
            out[di + 1] = raw[si + 1];
            out[di + 2] = raw[si + 2];
            out[di + 3] = 255;
        }
    }
}

static bool PsSaveBgraPng(const std::wstring& path, const uint8_t* px, int w, int h) {
    if (!PsComReady() || w <= 0 || h <= 0) return false;
    ComPtr<IWICImagingFactory> fac;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac))))
        return false;
    ComPtr<IWICBitmap> bmp;
    if (FAILED(fac->CreateBitmapFromMemory(static_cast<UINT>(w), static_cast<UINT>(h),
                                           GUID_WICPixelFormat32bppBGRA, static_cast<UINT>(w) * 4,
                                           static_cast<UINT>(w) * 4 * static_cast<UINT>(h),
                                           const_cast<BYTE*>(px), &bmp)))
        return false;
    ComPtr<IWICStream> stream;
    if (FAILED(fac->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(fac->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc))) return false;
    if (FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (FAILED(enc->CreateNewFrame(&frame, &props))) return false;
    if (FAILED(frame->Initialize(props.Get()))) return false;
    if (FAILED(frame->SetSize(static_cast<UINT>(w), static_cast<UINT>(h)))) return false;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&fmt))) return false;
    if (FAILED(frame->WritePixels(static_cast<UINT>(h), static_cast<UINT>(w) * 4,
                                  static_cast<UINT>(w) * 4 * static_cast<UINT>(h),
                                  const_cast<BYTE*>(px))))
        return false;
    if (FAILED(frame->Commit())) return false;
    return SUCCEEDED(enc->Commit());
}

// 视频的时长/分辨率走属性系统（比起 Media Foundation 轻，拿到什么算什么）
static void PsProbeMedia(const std::wstring& path, double& durSec, int& vw, int& vh) {
    durSec = 0;
    vw = vh = 0;
    if (!PsComReady()) return;
    ComPtr<IPropertyStore> store;
    if (FAILED(SHGetPropertyStoreFromParsingName(path.c_str(), nullptr, GPS_DEFAULT, IID_PPV_ARGS(&store))))
        return;
    PROPVARIANT pv{};
    PropVariantInit(&pv);
    if (SUCCEEDED(store->GetValue(PKEY_Media_Duration, &pv)) && pv.vt == VT_UI8 && pv.uhVal.QuadPart > 0)
        durSec = static_cast<double>(pv.uhVal.QuadPart) / 10000000.0;
    PropVariantClear(&pv);
    PropVariantInit(&pv);
    if (SUCCEEDED(store->GetValue(PKEY_Video_FrameWidth, &pv)) && pv.vt == VT_UI4)
        vw = static_cast<int>(pv.ulVal);
    PropVariantClear(&pv);
    PropVariantInit(&pv);
    if (SUCCEEDED(store->GetValue(PKEY_Video_FrameHeight, &pv)) && pv.vt == VT_UI4)
        vh = static_cast<int>(pv.ulVal);
    PropVariantClear(&pv);
}

static std::wstring PsBaseName(const std::wstring& path) {
    const size_t p = path.find_last_of(L"\\/");
    return p == std::wstring::npos ? path : path.substr(p + 1);
}

// 普通文件的缩略图：画一张"纸片"带扩展名，没有解码器也能一眼看出来是什么格式
static void PsFileBadge(const std::wstring& name, std::vector<uint8_t>& out) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = kThumbW;
    bi.bmiHeader.biHeight = -kThumbH;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    out.assign(static_cast<size_t>(kThumbW) * kThumbH * 4, 0);
    if (!dc || !bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        if (dc) DeleteDC(dc);
        for (size_t i = 0; i < out.size() / 4; ++i) out[i * 4 + 3] = 255;
        return;
    }
    HGDIOBJ old = SelectObject(dc, bmp);
    {
        HBRUSH bg = CreateSolidBrush(RGB(24, 30, 44));
        RECT all{0, 0, kThumbW, kThumbH};
        FillRect(dc, &all, bg);
        DeleteObject(bg);
    }
    // 三条"文字行"，暗示这是个文档
    {
        HBRUSH bar = CreateSolidBrush(RGB(76, 92, 118));
        for (int i = 0; i < 3; ++i) {
            RECT r{14, 16 + i * 12, kThumbW - 34, 20 + i * 12};
            FillRect(dc, &r, bar);
        }
        DeleteObject(bar);
    }
    const size_t dot = name.find_last_of(L'.');
    std::wstring ext = (dot == std::wstring::npos || dot + 1 >= name.size()) ? L"FILE" : name.substr(dot + 1);
    if (ext.size() > 5) ext.resize(5);
    for (auto& c : ext) c = static_cast<wchar_t>(towupper(c));
    HFONT f = CreateFontW(-30, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                          OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
                          L"Microsoft YaHei UI");
    HGDIOBJ of = SelectObject(dc, f);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(150, 190, 240));
    RECT tr{10, kThumbH - 40, kThumbW - 10, kThumbH - 6};
    DrawTextW(dc, ext.c_str(), static_cast<int>(ext.size()), &tr,
              DT_SINGLELINE | DT_RIGHT | DT_VCENTER | DT_NOPREFIX);
    SelectObject(dc, of);
    DeleteObject(f);
    {
        HPEN p = CreatePen(PS_SOLID, 1, RGB(70, 130, 210));
        HGDIOBJ op = SelectObject(dc, p);
        HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
        Rectangle(dc, 0, 0, kThumbW, kThumbH);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(p);
    }
    GdiFlush();
    memcpy(out.data(), bits, out.size());
    unsigned char* p = out.data();
    for (int i = 0; i < kThumbW * kThumbH; ++i) p[i * 4 + 3] = 255;
    SelectObject(dc, old);
    DeleteObject(bmp);
    DeleteDC(dc);
}

static std::wstring PsSizeText(uint64_t size) {
    wchar_t b[64] = {};
    if (size >= (1ull << 20))
        swprintf(b, 64, L"%.1f MB", static_cast<double>(size) / 1048576.0);
    else if (size >= 1024)
        swprintf(b, 64, L"%llu KB", static_cast<unsigned long long>(size / 1024));
    else
        swprintf(b, 64, L"%llu B", static_cast<unsigned long long>(size));
    return b;
}

// 收一个附件：
//   图片 → 复制进本次会话目录（原件可能被移走），WIC 出缩略图
//   视频 → 只记原路径（不搬大文件），系统缩略图 + 时长/分辨率
//   其它文件（pdf/docx/xlsx/zip/代码/文本…）→ 小于 32 MB 复制进来，缩略图画成带扩展名的纸片
//   可执行/脚本一律不收（防手滑把程序当附件发出去）
static bool ChatAddPath(const std::wstring& src) {
    const std::wstring low = PsLowerPath(src);
    if (PsBlockedExt(low)) {
        ChatSetStatus(L"可执行文件不收（exe/bat/msi/ps1 这类）");
        Logf(L"[chat] attach rejected (blocked ext): %s", src.c_str());
        return false;
    }
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &fad) == 0) {
        ChatSetStatus(L"文件不存在：" + PsBaseName(src));
        return false;
    }
    const bool isDir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (isDir) {
        ChatSetStatus(L"只收文件，不收文件夹");
        return false;
    }
    const uint64_t size = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    const bool img = PsImageExt(low);
    const bool vid = PsVideoExt(low);

    ChatAttachment a;
    a.kind = img ? L"image" : (vid ? L"video" : L"file");
    a.name = PsBaseName(src);

    const bool copyIn = img || (a.kind == L"file" && size <= 32ull * 1024 * 1024);
    if (copyIn) {
        std::wstring dst = ChatSessionDir() + L"\\" + a.name;
        // 同名去重：a.png / a_1.png
        if (GetFileAttributesW(dst.c_str()) != INVALID_FILE_ATTRIBUTES) {
            const size_t dot = a.name.find_last_of(L'.');
            const std::wstring stem = dot == std::wstring::npos ? a.name : a.name.substr(0, dot);
            const std::wstring ext = dot == std::wstring::npos ? L"" : a.name.substr(dot);
            for (int i = 1; i < 100; ++i) {
                wchar_t suf[16] = {};
                swprintf(suf, 16, L"_%d", i);
                dst = ChatSessionDir() + L"\\" + stem + suf + ext;
                if (GetFileAttributesW(dst.c_str()) == INVALID_FILE_ATTRIBUTES) break;
            }
        }
        if (!CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
            ChatSetStatus(L"复制失败：" + a.name);
            Logf(L"[chat] attach copy failed (%lu): %s", GetLastError(), src.c_str());
            return false;
        }
        a.path = dst;
        a.name = PsBaseName(dst);   // 去重后可能叫 a_1.png，显示名跟着实际文件走
    } else {
        a.path = src;   // 视频/大文件不搬，避免动辄几百 MB 的复制
    }

    a.tw = kThumbW;
    a.th = kThumbH;
    if (a.kind == L"file") {
        PsFileBadge(a.name, a.px);
        a.summary = PsSizeText(size);
    } else {
        std::vector<uint8_t> raw;
        int rw = 0, rh = 0, ow = 0, oh = 0;
        const bool gotThumb = PsDecodeThumb(a.path, !img, raw, rw, rh, ow, oh);
        PsFitCanvas(raw, rw, rh, a.px);
        if (img) {
            wchar_t b[64] = {};
            swprintf(b, 64, L"%d×%d", ow, oh);
            a.summary = b;
        } else {
            double dur = 0;
            int vw = 0, vh = 0;
            PsProbeMedia(a.path, dur, vw, vh);
            wchar_t b[96] = {};
            const int sec = static_cast<int>(dur + 0.5);
            if (vw > 0 && vh > 0)
                swprintf(b, 96, L"%02d:%02d · %d×%d", sec / 60, sec % 60, vw, vh);
            else if (sec > 0)
                swprintf(b, 96, L"%02d:%02d", sec / 60, sec % 60);
            else
                swprintf(b, 96, L"视频");
            a.summary = b;
            if (!gotThumb) Logf(L"[chat] video thumb not available: %s", a.path.c_str());
        }
    }

    g_chat.attach.push_back(std::move(a));
    Logf(L"[chat] attach +%s (%s) %s", g_chat.attach.back().kind.c_str(),
         g_chat.attach.back().summary.c_str(), g_chat.attach.back().path.c_str());
    ChatSetStatus(L"已加入：" + g_chat.attach.back().name);
    return true;
}

bool ChatAddExternalFile(const std::wstring& path) { return ChatAddPath(path); }

void ChatClearAttachments() {
    g_chat.attach.clear();
    g_chat.sessionDir.clear();
}

// 剪贴板粘贴：只读、不清空、不写入，所以不需要"备份还原"（那是往剪贴板写东西时的规矩）
void ChatPasteClipboard() {
    if (!g_chat.open) return;
    if (!OpenClipboard(g_shell)) {
        ChatSetStatus(L"剪贴板被别的程序占着，稍后再试");
        return;
    }
    int added = 0;
    if (const HANDLE h = GetClipboardData(CF_HDROP)) {
        HDROP drop = static_cast<HDROP>(h);
        const UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < n; ++i) {
            wchar_t buf[MAX_PATH * 2] = {};
            if (DragQueryFileW(drop, i, buf, MAX_PATH * 2) > 0 && ChatAddPath(buf)) ++added;
        }
    } else if (const HANDLE h = GetClipboardData(CF_DIB)) {
        const BITMAPINFO* pbi = static_cast<const BITMAPINFO*>(h);
        const int bw = static_cast<int>(pbi->bmiHeader.biWidth);
        const int bh2 = std::abs(static_cast<int>(pbi->bmiHeader.biHeight));
        const int bitCount = pbi->bmiHeader.biBitCount <= 8
                                 ? (pbi->bmiHeader.biClrUsed ? static_cast<int>(pbi->bmiHeader.biClrUsed)
                                                            : (1 << pbi->bmiHeader.biBitCount))
                                 : 0;
        const BYTE* bits = reinterpret_cast<const BYTE*>(pbi) + pbi->bmiHeader.biSize + bitCount * 4;
        HDC screen = GetDC(nullptr);
        HBITMAP hb = screen ? CreateDIBitmap(screen, &pbi->bmiHeader, CBM_INIT, bits, pbi, DIB_RGB_COLORS) : nullptr;
        if (screen) ReleaseDC(nullptr, screen);
        if (hb && bw > 0 && bh2 > 0) {
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = bw;
            bi.bmiHeader.biHeight = -bh2;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            void* dstBits = nullptr;
            HDC dc = CreateCompatibleDC(nullptr);
            HBITMAP dst = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &dstBits, nullptr, 0) : nullptr;
            bool ok = false;
            if (dst && dstBits) {
                HGDIOBJ o1 = SelectObject(dc, dst);
                HDC srcDc = CreateCompatibleDC(nullptr);
                HGDIOBJ o2 = srcDc ? SelectObject(srcDc, hb) : nullptr;
                ok = srcDc && BitBlt(dc, 0, 0, bw, bh2, srcDc, 0, 0, SRCCOPY);
                GdiFlush();
                if (srcDc) {
                    SelectObject(srcDc, o2);
                    DeleteDC(srcDc);
                }
                SelectObject(dc, o1);
            }
            if (ok && dstBits) {
                wchar_t name[64] = {};
                swprintf(name, 64, L"paste_%02zu.png", g_chat.attach.size() + 1);
                const std::wstring out = ChatSessionDir() + L"\\" + name;
                if (PsSaveBgraPng(out, static_cast<const uint8_t*>(dstBits), bw, bh2)) {
                    if (ChatAddPath(out)) ++added;
                }
            }
            if (dst) DeleteObject(dst);
            if (dc) DeleteDC(dc);
        }
        if (hb) DeleteObject(hb);
    } else if (const HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
        if (const wchar_t* t = static_cast<const wchar_t*>(GlobalLock(h))) {
            ChatAppendText(t, static_cast<int>(wcsnlen(t, 4096)));
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    Logf(L"[chat] paste done: added=%d, total=%zu", added, g_chat.attach.size());
    if (added > 0) ChatSetStatus(L"已粘贴 " + std::to_wstring(added) + L" 个附件");
}

// 选文件：弹窗前把壳临时降 topmost，弹完恢复（不然对话框藏在壳下面，用户以为没反应）
void ChatPickFiles() {
    if (!g_chat.open) return;
    if (!PsComReady()) {
        ChatSetStatus(L"选文件失败：COM 没起来");
        return;
    }
    SetWindowPos(g_shell, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    int added = 0;
    {
        ComPtr<IFileOpenDialog> dlg;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&dlg)))) {
            const COMDLG_FILTERSPEC filters[] = {
                {L"图片 / 视频 / 文件", L"*.*"},
                {L"图片与视频", L"*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.webp;*.mp4;*.mov;*.webm;*.mkv"},
                {L"文档与表格", L"*.pdf;*.doc;*.docx;*.xls;*.xlsx;*.ppt;*.pptx;*.txt;*.md;*.csv"},
                {L"压缩包", L"*.zip;*.7z;*.rar"},
            };
            dlg->SetFileTypes(4, filters);
            dlg->SetTitle(L"选择要发给模型的图片 / 视频 / 文件");
            DWORD opts = 0;
            if (SUCCEEDED(dlg->GetOptions(&opts)))
                dlg->SetOptions(opts | FOS_ALLOWMULTISELECT | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM);
            if (SUCCEEDED(dlg->Show(g_shell))) {
                ComPtr<IShellItemArray> items;
                if (SUCCEEDED(dlg->GetResults(&items))) {
                    DWORD n = 0;
                    items->GetCount(&n);
                    for (DWORD i = 0; i < n; ++i) {
                        ComPtr<IShellItem> item;
                        if (FAILED(items->GetItemAt(i, &item))) continue;
                        LPWSTR psz = nullptr;
                        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz)) && psz) {
                            if (ChatAddPath(psz)) ++added;
                            CoTaskMemFree(psz);
                        }
                    }
                }
            }
        }
    }
    SetWindowPos(g_shell, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (GetForegroundWindow() != g_shell) SetForegroundWindow(g_shell);
    Logf(L"[chat] pick files done: added=%d, total=%zu", added, g_chat.attach.size());
}

// 输入法候选窗贴着面板光标：不调这个，候选窗会飘在屏幕角落，中文根本没法用
void ChatSyncImeWindow(HWND hwnd) {
    if (!hwnd) return;
    HIMC himc = ImmGetContext(hwnd);
    if (!himc) return;
    POINT pt{static_cast<LONG>(g_chat.caretPxX), static_cast<LONG>(g_chat.caretPxY)};
    ClientToScreen(hwnd, &pt);
    COMPOSITIONFORM cf{};
    cf.dwStyle = CFS_POINT;
    cf.ptCurrentPos = pt;
    ImmSetCompositionWindow(himc, &cf);
    CANDIDATEFORM cdf{};
    cdf.dwIndex = 0;
    cdf.dwStyle = CFS_CANDIDATEPOS;
    cdf.ptCurrentPos = pt;
    cdf.rcArea = RECT{pt.x, pt.y, pt.x, pt.y};
    ImmSetCandidateWindow(himc, &cdf);
    ImmReleaseContext(hwnd, himc);
}

static std::wstring PsJsonEsc(const std::wstring& s) {
    std::wstring o;
    o.reserve(s.size() + 8);
    for (wchar_t c : s) {
        if (c == L'"' || c == L'\\') {
            o.push_back(L'\\');
            o.push_back(c);
        } else if (c == L'\n') {
            o += L"\\n";
        } else if (c >= 0x20) {
            o.push_back(c);
        }
    }
    return o;
}

// 每次提交留一条档：将来接 VLM 直接读 refs，不用改协议；现在模型侧忽略它
static void ChatLogSubmission(const std::wstring& text) {
    const std::wstring p = PsAttachRoot() + L"\\chatlog.jsonl";
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t ts[64] = {};
    swprintf(ts, 64, L"%04d-%02d-%02d %02d:%02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour,
             st.wMinute, st.wSecond);
    std::wstring line = L"{\"ts\":\"" + std::wstring(ts) + L"\",\"text\":\"" + PsJsonEsc(text) + L"\",\"refs\":[";
    for (size_t i = 0; i < g_chat.attach.size(); ++i) {
        if (i) line += L",";
        line += L"{\"kind\":\"" + g_chat.attach[i].kind + L"\",\"path\":\"" +
                PsJsonEsc(g_chat.attach[i].path) + L"\",\"summary\":\"" + PsJsonEsc(g_chat.attach[i].summary) +
                L"\"}";
    }
    line += L"]}\r\n";
    FILE* f = _wfopen(p.c_str(), L"ab");
    if (!f) {
        Logf(L"[chat] chatlog open failed: %s", p.c_str());
        return;
    }
    std::string utf8;
    utf8.resize(line.size() * 3 + 4);
    const int n = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), &utf8[0],
                                      static_cast<int>(utf8.size()), nullptr, nullptr);
    if (n > 0) fwrite(utf8.data(), 1, static_cast<size_t>(n), f);
    fclose(f);
    Logf(L"[chat] chatlog +1 (%zu refs)", g_chat.attach.size());
}

void ChatExecute() {
    std::wstring cmd = g_chat.input;
    const size_t b = cmd.find_first_not_of(L" \t");
    const size_t e = cmd.find_last_not_of(L" \t");
    int nImg = 0, nVid = 0, nFile = 0;
    for (const auto& a : g_chat.attach) {
        if (a.kind == L"image") ++nImg;
        else if (a.kind == L"video") ++nVid;
        else ++nFile;
    }
    const int nAtt = nImg + nVid + nFile;

    if (b == std::wstring::npos) {
        // 只挂了附件没说要干什么：收住、记档、问一句，别装作听懂了
        if (nAtt > 0) {
            ChatLogSubmission(L"");
            ChatSetStatus(L"附件收到了，但没说要干什么");
            SayBubble(L"收到 " + std::to_wstring(nAtt) + L" 个附件，你要我做什么？", 2400);
            g_chat.input.clear();
            ChatClearAttachments();
            return;
        }
        g_chat.input.clear();
        return;
    }
    cmd = cmd.substr(b, e - b + 1);
    {   // 先记档再执行：附件是"说给模型听的话"的一部分，执行层（Intent）不碰它
        ChatLogSubmission(cmd);
    }
    std::wstring low = cmd;
    for (auto& ch : low) ch = static_cast<wchar_t>(towlower(ch));
    std::wstring tail;   // 回执里"附带 N 图 M 视频"的尾巴
    if (nImg) tail += std::to_wstring(nImg) + L" 图";
    if (nVid) {
        if (!tail.empty()) tail += L" ";
        tail += std::to_wstring(nVid) + L" 视频";
    }
    if (nFile) {
        if (!tail.empty()) tail += L" ";
        tail += std::to_wstring(nFile) + L" 文件";
    }
    if (low == L"stop" || low == L"停" || low == L"停手") {
        AgentAbort(L"user stop via chat");
        g_ruleAdapter.Abandon();
        g_agentFreezeUntil = AgentNow() + 3000;
        ChatSetStatus(L"已停手（目标作废，3 秒冷却）");
        SayBubble(L"停手了", 1800);
    } else if (low == L"continue" || low == L"继续") {
        if (g_agentGoalTitle.empty()) {
            ChatSetStatus(L"没有可继续的目标");
            SayBubble(L"没有能继续的目标", 1800);
        } else {
            g_agentEnabled = true;
            g_agentPendingTitle = g_agentGoalTitle;
            g_agentPendingU = g_agentGoalU;
            g_agentPendingV = g_agentGoalV;
            ChatSetStatus(L"继续：" + g_agentGoalTitle);
            SayBubble(L"接着来：" + g_agentGoalTitle, 2000);
        }
    } else if (low == L"help" || low == L"帮助") {
        ChatSetStatus(L"用法：<标题> <u> <v>（如 QQ 0.30 -0.20）／stop／continue");
        SayBubble(L"说「标题 u v」我就动；Ctrl+V 贴图，Ctrl+O 选文件", 2600);
    } else {
        // 取最后两个浮点数为目标 uv，前面全部当标题
        std::vector<std::wstring> tok;
        size_t i = 0;
        while (i < cmd.size()) {
            while (i < cmd.size() && cmd[i] == L' ') ++i;
            if (i >= cmd.size()) break;
            const size_t j = cmd.find(L' ', i);
            tok.push_back(cmd.substr(i, j == std::wstring::npos ? std::wstring::npos : j - i));
            i = (j == std::wstring::npos) ? cmd.size() : j + 1;
        }
        if (tok.size() >= 3) {
            float uv[2] = {0.0f, 0.0f};
            bool ok = true;
            for (int k = 0; k < 2; ++k) {
                try { uv[k] = std::stof(tok[tok.size() - 2 + k]); }
                catch (...) { ok = false; break; }
            }
            if (ok) {
                std::wstring title;
                for (size_t k = 0; k + 2 < tok.size(); ++k) {
                    if (!title.empty()) title += L' ';
                    title += tok[k];
                }
                g_agentEnabled = true;
                g_agentPendingTitle = title;
                g_agentPendingU = uv[0];
                g_agentPendingV = uv[1];
                ChatSetStatus(L"目标已下发：" + title + (tail.empty() ? L"" : L"（" + tail + L"）"));
                // 元宝那条：提交后必须有回执，用户才知道"它听见了"
                SayBubble(L"收到，去拖" + title + (tail.empty() ? L"" : L"（" + tail + L"）"), 2400);
            } else {
                ChatSetStatus(L"用法：<标题> <u> <v>（如 QQ 0.30 -0.20）");
                SayBubble(L"没听明白要往哪拖", 2000);
            }
        } else {
            ChatSetStatus(L"用法：<标题> <u> <v>／stop／continue");
            SayBubble(L"说「标题 u v」我才好动", 2000);
        }
    }
    g_chat.input.clear();
    g_chat.comp.clear();
    ChatClearAttachments();
}

// 打字：只处理可打印 ASCII + 退格/回车/ESC（轮询边沿，绕开中文输入法吞 WM_KEYDOWN 的老问题）
void ChatTick() {
    static bool prevHot = false;
    static bool prevKey[256] = {};
    static bool bootDone = false;
    if (!bootDone) {
        bootDone = true;
        if (g_chatBootOpen) {
            g_chat.open = true;
            g_chat.input = g_chatBootText;
            for (const auto& p : g_chatBootAttach) ChatAddPath(p);   // 验收：--chat-attach 直接灌附件
            if (g_plan.active || g_interactor.GrabOf(ps::InputSource::Model).active) {
                AgentAbort(L"chat opened");
                g_ruleAdapter.Abandon();
                SayBubble(L"先停一下，听你说", 1800);
            }
            Logf(L"[chat] boot open (arg) text=\"%s\"", g_chat.input.c_str());
        }
    }
    const bool hot = KeyHeldExactAsync(g_settings.modelChatKey);
    if (hot && !prevHot) {
        g_chat.open = !g_chat.open;
        if (g_chat.open) {
            g_chat.input.clear();
            g_imeComposing = false;
            // 给壳开输入法上下文：否则中文输入法在游戏式窗口里根本不出候选窗
            if (g_shell) {
                ImmAssociateContextEx(g_shell, nullptr, IACE_DEFAULT);
                if (GetForegroundWindow() == g_shell) SetFocus(g_shell);
                Logf(L"[chat] ime context associated (himc=%p)",
                     static_cast<void*>(ImmGetContext(g_shell)));
            }
            // 输入框打开 = 场景操控暂停：正在动的动作就地收尾，别让卡停在半空
            if (g_plan.active || g_interactor.GrabOf(ps::InputSource::Model).active) {
                AgentAbort(L"chat opened");
                g_ruleAdapter.Abandon();
                SayBubble(L"先停一下，听你说", 1800);
            }
        } else {
            g_imeComposing = false;
            g_chat.comp.clear();
            ChatClearAttachments();   // 收起 = 草稿作废，别把上一轮的图带到下一次
            // 收起来就把输入法解绑，回到场景时中文输入法不再弹候选框/吞按键
            if (g_shell) ImmAssociateContext(g_shell, nullptr);
        }
        Logf(L"[chat] console %s", g_chat.open ? L"open" : L"closed");
    }
    prevHot = hot;
    if (g_testPasteAtMs > 0 && AgentNow() - g_startTick >= g_testPasteAtMs) {
        g_testPasteAtMs = 0;
        Logf(L"[chat] TEST auto-paste (--chat-paste-at)");
        ChatPasteClipboard();
    }
    if (g_testEnterAtMs > 0 && AgentNow() - g_startTick >= g_testEnterAtMs) {
        g_testEnterAtMs = 0;
        Logf(L"[chat] TEST auto-enter (--chat-enter-at) input=\"%s\"", g_chat.input.c_str());
        ChatExecute();
    }
}

// 面板签名：输入文字 + 组合串 + 附件 + 状态 + 光标相位，任一变化才重画 DIB
static std::wstring ChatPanelSig() {
    std::wstring s = g_chat.input;
    s += L'\x01';
    s += g_chat.comp;
    s += L'\x02';
    for (const auto& a : g_chat.attach) {
        s += a.kind;
        s += L'|';
        s += a.name;
        s += L'|';
        s += a.summary;
        s += L'#';
    }
    s += L'\x03';
    if (!g_chat.status.empty() && AgentNow() < g_chat.statusUntil) s += g_chat.status;
    return s;
}

static int PsTextW(HDC dc, const std::wstring& s) {
    if (s.empty()) return 0;
    SIZE sz{};
    GetTextExtentPoint32W(dc, s.c_str(), static_cast<int>(s.size()), &sz);
    return sz.cx;
}

// 画整个对话面板：输入行（含输入法组合串下划线、闪烁光标）+ 附件缩略条 + 状态行 + 快捷键提示。
// 有附件时面板从 190 长高到 268（190 塞不下缩略条，元宝那条成立）。
static ID3D11ShaderResourceView* BuildChatPanelSrv(int W, int H, bool caretOn, float panelX0, float panelY0) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!dc || !bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        if (dc) DeleteDC(dc);
        return nullptr;
    }
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    {
        HBRUSH b = CreateSolidBrush(RGB(10, 16, 28));
        RECT all{0, 0, W, H};
        FillRect(dc, &all, b);
        DeleteObject(b);
    }
    {
        HPEN p = CreatePen(PS_SOLID, 2, RGB(70, 130, 210));
        HGDIOBJ op = SelectObject(dc, p);
        HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
        RoundRect(dc, 2, 2, W - 2, H - 2, 24, 24);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(p);
    }
    SetBkMode(dc, TRANSPARENT);

    const bool hasAttach = !g_chat.attach.empty();
    const int lineTop = 12;
    const int fInput = 40;
    HFONT fBig = CreateFontW(-fInput, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH,
                             L"Microsoft YaHei UI");
    HFONT fSmall = CreateFontW(-20, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH,
                               L"Microsoft YaHei UI");
    HFONT fStatus = CreateFontW(-26, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH,
                                L"Microsoft YaHei UI");

    const int x0 = 26;
    const std::wstring prefix = L"跟模型说： ";
    // --- 输入行 ---
    HGDIOBJ oldFont = SelectObject(dc, fBig);
    SetTextColor(dc, RGB(232, 240, 255));
    TextOutW(dc, x0, lineTop, prefix.c_str(), static_cast<int>(prefix.size()));
    const int prefixW = PsTextW(dc, prefix);
    int caretX = x0 + prefixW + PsTextW(dc, g_chat.input);
    if (!g_chat.input.empty()) TextOutW(dc, x0 + prefixW, lineTop, g_chat.input.c_str(),
                                       static_cast<int>(g_chat.input.size()));
    if (g_chat.input.empty() && g_chat.comp.empty()) {
        SetTextColor(dc, RGB(120, 140, 170));
        const std::wstring ph = L"（说一句话，也可以先贴张图 / 拖个文件）";
        TextOutW(dc, caretX, lineTop, ph.c_str(), static_cast<int>(ph.size()));
    }
    if (!g_chat.comp.empty()) {
        // 输入法正在拼的那串：浅蓝 + 下划线（只取结果串的话，拼音阶段框里是空的，用户会以为输入法坏了）
        SetTextColor(dc, RGB(150, 200, 255));
        TextOutW(dc, caretX, lineTop, g_chat.comp.c_str(), static_cast<int>(g_chat.comp.size()));
        const int cw = PsTextW(dc, g_chat.comp);
        HPEN up = CreatePen(PS_SOLID, 2, RGB(150, 200, 255));
        HGDIOBJ oup = SelectObject(dc, up);
        MoveToEx(dc, caretX, lineTop + fInput + 4, nullptr);
        LineTo(dc, caretX + cw, lineTop + fInput + 4);
        SelectObject(dc, oup);
        DeleteObject(up);
        caretX += cw;
    }
    if (caretOn) {
        HPEN cp = CreatePen(PS_SOLID, 3, RGB(232, 240, 255));
        HGDIOBJ ocp = SelectObject(dc, cp);
        MoveToEx(dc, caretX + 2, lineTop + 2, nullptr);
        LineTo(dc, caretX + 2, lineTop + fInput + 8);
        SelectObject(dc, ocp);
        DeleteObject(cp);
    }
    // 输入法候选窗要贴着这个位置：记成客户区像素，WndProc 再用 ClientToScreen 换算
    g_chat.caretPxX = panelX0 + static_cast<float>(caretX);
    g_chat.caretPxY = panelY0 + static_cast<float>(lineTop + fInput + 6);
    SelectObject(dc, oldFont);

    // --- 附件缩略条 ---
    if (hasAttach) {
        const int ty = 76;
        int tx = x0;
        for (const auto& a : g_chat.attach) {
            if (tx + kThumbW > W - x0) break;   // 一排放满就截断，不做横向滚动（一期够用）
            if (a.px.size() >= static_cast<size_t>(kThumbW) * kThumbH * 4) {
                BITMAPINFO tb{};
                tb.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                tb.bmiHeader.biWidth = kThumbW;
                tb.bmiHeader.biHeight = -kThumbH;
                tb.bmiHeader.biPlanes = 1;
                tb.bmiHeader.biBitCount = 32;
                tb.bmiHeader.biCompression = BI_RGB;
                SetDIBitsToDevice(dc, tx, ty, static_cast<DWORD>(kThumbW), static_cast<DWORD>(kThumbH), 0, 0,
                                  0, static_cast<UINT>(kThumbH), a.px.data(), &tb, DIB_RGB_COLORS);
            }
            HPEN bp = CreatePen(PS_SOLID, 1, RGB(70, 130, 210));
            HGDIOBJ obp = SelectObject(dc, bp);
            HGDIOBJ obb = SelectObject(dc, GetStockObject(NULL_BRUSH));
            Rectangle(dc, tx, ty, tx + kThumbW, ty + kThumbH);
            SelectObject(dc, obb);
            SelectObject(dc, obp);
            DeleteObject(bp);
            oldFont = SelectObject(dc, fSmall);
            SetTextColor(dc, RGB(170, 190, 220));
            RECT r{tx, ty + kThumbH + 4, tx + kThumbW, ty + kThumbH + 26};
            DrawTextW(dc, a.name.c_str(), static_cast<int>(a.name.size()), &r,
                      DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            SetTextColor(dc, RGB(130, 150, 180));
            RECT r2{tx, ty + kThumbH + 24, tx + kThumbW, ty + kThumbH + 44};
            DrawTextW(dc, a.summary.c_str(), static_cast<int>(a.summary.size()), &r2,
                      DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            SelectObject(dc, oldFont);
            tx += kThumbW + 12;
        }
    }

    // --- 状态行 ---
    oldFont = SelectObject(dc, fStatus);
    const std::wstring status = (!g_chat.status.empty() && AgentNow() < g_chat.statusUntil)
                                    ? g_chat.status
                                    : L"例：QQ 0.30 -0.20　｜　stop　｜　continue";
    SetTextColor(dc, RGB(150, 190, 240));
    RECT sr{x0, hasAttach ? 216 : 112, W - x0, hasAttach ? 246 : 144};
    DrawTextW(dc, status.c_str(), static_cast<int>(status.size()), &sr,
              DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(dc, oldFont);

    // --- 快捷键提示 ---
    oldFont = SelectObject(dc, fSmall);
    SetTextColor(dc, RGB(110, 130, 160));
    const std::wstring hint = hasAttach
        ? L"Ctrl+V 贴图/文件　·　Ctrl+O 选文件　·　Enter 发送　·　ESC 收起"
        : L"Ctrl+V 贴图/文件　·　Ctrl+O 选文件　·　Enter 发送　·　ESC 收起";
    RECT hr{x0, hasAttach ? 296 : 152, W - x0, hasAttach ? 320 : 174};
    DrawTextW(dc, hint.c_str(), static_cast<int>(hint.size()), &hr, DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, oldFont);

    DeleteObject(fBig);
    DeleteObject(fSmall);
    DeleteObject(fStatus);
    GdiFlush();
    // GDI 不写 alpha：统一补成不透明，否则 HUD 混合后整块看不见
    unsigned char* p = static_cast<unsigned char*>(bits);
    for (int i = 0; i < W * H; ++i) p[i * 4 + 3] = 255;
    ID3D11ShaderResourceView* srv = g_renderer.CreateBgraSrv(bits, W, H, W * 4);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
    return srv;
}

void DrawAgentSpeech(const FrameContext& fc) {
    const int64_t now = AgentNow();
    // --- 头顶气泡 ---
    if (!g_bubbleState.text.empty() && now <= g_bubbleState.until) {
        if (!g_bubbleState.srv || g_bubbleState.drawn != g_bubbleState.text) {
            if (g_bubbleState.srv) { g_bubbleState.srv->Release(); g_bubbleState.srv = nullptr; }
            g_bubbleState.srv = BuildHudTextSrv(g_bubbleState.text, 620, 96, 40, RGB(14, 22, 36),
                                                RGB(230, 240, 255), RGB(92, 148, 220));
            g_bubbleState.drawn = g_bubbleState.text;
        }
        if (g_bubbleState.srv) {
            XMFLOAT3 head = g_entity.pos;
            head.y += 0.32f;   // 头顶
            const float sy = sinf(fc.camYaw), cy = cosf(fc.camYaw);
            const float sp = sinf(fc.camPitch), cp = cosf(fc.camPitch);
            const XMFLOAT3 right{cy, 0.0f, -sy};
            const XMFLOAT3 up{-sy * sp, cp, -cy * sp};
            const float dx = head.x - fc.camPos.x, dy = head.y - fc.camPos.y, dz = head.z - fc.camPos.z;
            const float depth = dx * fc.camFwd.x + dy * fc.camFwd.y + dz * fc.camFwd.z;
            if (depth > 0.06f) {
                const float tanHalfX = fc.tanHalfX;
                const float tanHalfY = tanHalfX * static_cast<float>(fc.vpH) / static_cast<float>(fc.vpW);
                const float u = (dx * right.x + dy * right.y + dz * right.z) / (depth * tanHalfX);
                const float v = (dx * up.x + dy * up.y + dz * up.z) / (depth * tanHalfY);
                const float sx = (u * 0.5f + 0.5f) * static_cast<float>(fc.vpW);
                const float syPix = (0.5f - v * 0.5f) * static_cast<float>(fc.vpH);
                const float bw = 440.0f, bh = 68.0f;
                const float x0 = sx - bw * 0.5f, y0 = syPix - bh - 34.0f;
                const float nx0 = x0 / fc.vpW * 2.0f - 1.0f;
                const float nx1 = (x0 + bw) / fc.vpW * 2.0f - 1.0f;
                const float ny0 = 1.0f - y0 / fc.vpH * 2.0f;
                const float ny1 = 1.0f - (y0 + bh) / fc.vpH * 2.0f;
                const XMFLOAT3 q[4] = {{nx0, ny0, 0.1f}, {nx1, ny0, 0.1f}, {nx1, ny1, 0.1f}, {nx0, ny1, 0.1f}};
                const float left = static_cast<float>(g_bubbleState.until - now);
                const float a = left < 600.0f ? (left / 600.0f) : 1.0f;
                const float col[4] = {1.0f, 1.0f, 1.0f, a};
                g_renderer.DrawHudQuad(g_bubbleState.srv, q, col);
            }
        }
    }
    // --- 对话输入框（底部居中；有附件时面板长高）---
    if (g_chat.open) {
        const bool hasAttach = !g_chat.attach.empty();
        const int bhI = hasAttach ? kWholePanelH : 190;
        const bool caretOn = ((now / 500) & 1) == 0;
        const std::wstring want = ChatPanelSig() + (caretOn ? L"1" : L"0") +
                                  (hasAttach ? L"A" : L"B") + std::to_wstring(bhI);
        const float bw = 1240.0f, bh = static_cast<float>(bhI);
        const float x0 = fc.vpW * 0.5f - bw * 0.5f;
        const float y0 = fc.vpH * 0.96f - bh;
        if (!g_chat.srv || g_chat.drawnKey != want) {
            if (g_chat.srv) { g_chat.srv->Release(); g_chat.srv = nullptr; }
            g_chat.srv = BuildChatPanelSrv(1240, bhI, caretOn, x0, y0);
            g_chat.drawnKey = want;
        }
        if (g_chat.srv) {
            const float nx0 = x0 / fc.vpW * 2.0f - 1.0f;
            const float nx1 = (x0 + bw) / fc.vpW * 2.0f - 1.0f;
            const float ny0 = 1.0f - y0 / fc.vpH * 2.0f;
            const float ny1 = 1.0f - (y0 + bh) / fc.vpH * 2.0f;
            const XMFLOAT3 q[4] = {{nx0, ny0, 0.1f}, {nx1, ny0, 0.1f}, {nx1, ny1, 0.1f}, {nx0, ny1, 0.1f}};
            const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            g_renderer.DrawHudQuad(g_chat.srv, q, white);
        }
    }
}

// ================= 场景内设置页（GDI 文本贴图 + 全屏 HUD overlay） =================
// ESC 进入；鼠标系统箭头可见，点击分类/开关/加减/按钮；ESC 返回 3D。
// 所有改动写入 %LOCALAPPDATA%\PaperSpace\settings.ini 并即时生效。
constexpr int kSetW = 1600;
constexpr int kSetH = 900;

enum : int {
    kSetTabBase = 10,
    kSetShowHint = 20, kSetShowCrosshair = 21, kSetShowRayBeam = 22, kSetShowHoverBorder = 23,
    kSetFirstPerson = 24, kSetFixStray = 25, kSetKeepTray = 26,
    kSetShotFull = 27, kSetShotScene = 28, kSetShotWindow = 29,
    kSetSensMinus = 30, kSetSensPlus = 31, kSetSpeedMinus = 32, kSetSpeedPlus = 33,
    kSetRaySpeedMinus = 34, kSetRaySpeedPlus = 35, kSetRaySmoothMinus = 36, kSetRaySmoothPlus = 37,
    kSetResetLayout = 40, kSetFixWindows = 41, kSetResetDefaults = 42, kSetResetKeys = 43,
    kSetAutoTile = 44, kSetTileNow = 45, kSetOnlyCurrentDesk = 46,
    kSetBackScene = 50, kSetGoDesktop = 51, kSetQuitApp = 52,
    kSetKeyBase = 60,   // 60..76 = 前/后/左/右/上/下/退出/截图/限窗/进入窗口/重置布局/切换视角/模型对话/接管场景/回场景/重载窗口/收起墙 改绑
    kSetUnbindBase = 80,   // 80..96 = 同一批动作的「解绑」（点一下就不再占任何键）
};
constexpr int kKeyActionCount = 17;   // 0..5 六方向 + 6 退出当前模式 + 7 截图 + 8 光标限窗 + 9 进入窗口 + 10 重置布局 + 11 切换视角 + 12 唤出模型对话 + 13 接管场景 + 14 回到场景（单向）+ 15 重新加载场景窗口 + 16 收起墙（回裸桌面）

struct SetTabInfo { const wchar_t* title; const wchar_t* sub; const wchar_t* desc; };
constexpr SetTabInfo kSetTabs[5] = {
    {L"场景显示", L"提示 / 准星 / 光束", L"控制场景内叠加的辅助显示，改动立即生效。"},
    {L"操控手感", L"灵敏度 / 映射 / 速度", L"调整转头与移动手感，以及射线指针的映射速度与平滑（0 = 最跟手）。"},
    {L"操作键位", L"方向 / 场景键 / 截图 / 限窗", L"点「改绑」按新键或组合键（Ctrl / Alt / Shift）；点「解绑」让用不上的功能不占任何键（录制中按 Backspace 也能解绑）。"},
    {L"窗口与桌面", L"窗口层级 / 退出行为", L"退出到桌面前先经过这里；可一键修复被临时置顶的窗口。"},
    {L"布局与重置", L"卡片布局 / 默认设置 / 键位", L"重置卡片位置、恢复默认键位，或把全部自定义项恢复为默认值。"},
};

int SettingsHitAt(int vx, int vy) {
    for (auto it = g_settingsHits.rbegin(); it != g_settingsHits.rend(); ++it) {
        if (PtInRect(&it->rc, POINT{vx, vy})) return it->id;
    }
    return -1;
}

void ShowSettingsToast(const std::wstring& msg) {
    g_settingsToast = msg;
    g_settingsToastUntil = GetTickCount64() + 2600;
}

// 0..5 = 前进/后退/左移/右移/上升/下降，6 = 退出当前模式，7 = 截图，8 = 光标限窗，
// 9 = 进入窗口操作（Enter），10 = 重置卡片布局（R），11 = 切换第一/第三人称（V）
const wchar_t* KeyActionName(int action) {
    static const wchar_t* kNames[kKeyActionCount] = {
        L"前进", L"后退", L"左移", L"右移", L"上升", L"下降", L"退出当前模式", L"截图", L"锁定光标在窗口",
        L"进入窗口操作", L"重置卡片布局", L"切换第一/第三人称", L"唤出模型对话", L"接管场景（光标交给 PaperSpace）",
        L"回到场景（只进不退）", L"加载场景新窗口", L"收起墙（回裸桌面）"};
    return (action >= 0 && action < kKeyActionCount) ? kNames[action] : L"按键";
}

ps::KeyBinding* GetKeyBindingRef(int action) {
    switch (action) {
    case 0: return &g_settings.moveForward;
    case 1: return &g_settings.moveBack;
    case 2: return &g_settings.moveLeft;
    case 3: return &g_settings.moveRight;
    case 4: return &g_settings.moveUp;
    case 5: return &g_settings.moveDown;
    case 6: return &g_settings.exitKey;
    case 7: return &g_settings.screenshotKey;
    case 8: return &g_settings.confineKey;
    case 9: return &g_settings.enterCardKey;
    case 10: return &g_settings.resetLayoutKey;
    case 11: return &g_settings.toggleViewKey;
    case 12: return &g_settings.modelChatKey;
    case 13: return &g_settings.sceneToggleKey;
    case 14: return &g_settings.enterSceneKey;
    case 15: return &g_settings.reloadSceneKey;
    case 16: return &g_settings.hideWallKey;
    default: return nullptr;
    }
}

void RebuildSettingsSrv() {
    if (g_settingsSrv) { g_settingsSrv->Release(); g_settingsSrv = nullptr; }
    g_settingsHits.clear();

    const int W = kSetW, H = kSetH;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;   // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC dc = CreateCompatibleDC(nullptr);
    HBITMAP bmp = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!dc || !bmp || !bits) {
        if (dc) DeleteDC(dc);
        return;
    }
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    const COLORREF cBg = RGB(12, 17, 27);
    const COLORREF cSide = RGB(16, 23, 36);
    const COLORREF cPanel = RGB(19, 27, 42);
    const COLORREF cRow = RGB(26, 36, 54);
    const COLORREF cRowHover = RGB(33, 47, 70);
    const COLORREF cBtn = RGB(31, 43, 62);
    const COLORREF cBtnHover = RGB(44, 62, 88);
    const COLORREF cAccent = RGB(56, 189, 248);
    const COLORREF cAccentDim = RGB(20, 78, 105);
    const COLORREF cText = RGB(237, 242, 252);
    const COLORREF cMuted = RGB(148, 163, 184);
    const COLORREF cGreen = RGB(52, 211, 153);
    const COLORREF cRed = RGB(248, 113, 113);
    auto* px = static_cast<unsigned int*>(bits);
    const unsigned int bg32 = (255u << 24) | (12u << 16) | (17u << 8) | 27u;
    for (int i = 0; i < W * H; ++i) px[i] = bg32;

    SetBkMode(dc, TRANSPARENT);
    auto fillRect = [&](int x, int y, int w, int h, COLORREF c) {
        RECT r{x, y, x + w, y + h};
        HBRUSH b = CreateSolidBrush(c);
        FillRect(dc, &r, b);
        DeleteObject(b);
    };
    auto roundRect = [&](int x, int y, int w, int h, int rad, COLORREF fill, COLORREF border, int penW = 1) {
        HPEN pen = CreatePen(PS_SOLID, penW, border);
        HBRUSH br = CreateSolidBrush(fill);
        HGDIOBJ op = SelectObject(dc, pen);
        HGDIOBJ ob = SelectObject(dc, br);
        RoundRect(dc, x, y, x + w, y + h, rad, rad);
        SelectObject(dc, op);
        SelectObject(dc, ob);
        DeleteObject(pen);
        DeleteObject(br);
    };
    auto ellipse = [&](int x, int y, int w, int h, COLORREF fill) {
        HPEN pen = CreatePen(PS_SOLID, 1, fill);
        HBRUSH br = CreateSolidBrush(fill);
        HGDIOBJ op = SelectObject(dc, pen);
        HGDIOBJ ob = SelectObject(dc, br);
        Ellipse(dc, x, y, x + w, y + h);
        SelectObject(dc, op);
        SelectObject(dc, ob);
        DeleteObject(pen);
        DeleteObject(br);
    };
    auto drawText = [&](const std::wstring& s, int x, int y, int w, int h, int size, int weight,
                        COLORREF color, DWORD flags = DT_LEFT | DT_VCENTER | DT_SINGLELINE) {
        if (s.empty()) return;
        HFONT f = CreateFontW(-size, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                              DEFAULT_PITCH, L"Microsoft YaHei UI");
        HGDIOBJ of = SelectObject(dc, f);
        SetTextColor(dc, color);
        RECT r{x, y, x + w, y + h};
        DrawTextW(dc, s.c_str(), static_cast<int>(s.size()), &r, flags | DT_NOPREFIX);
        SelectObject(dc, of);
        DeleteObject(f);
    };
    auto addHit = [&](int x, int y, int w, int h, int id) {
        g_settingsHits.push_back(SettingsHit{RECT{x, y, x + w, y + h}, id});
    };
    auto hovered = [&](int id) { return g_settingsHover == id; };

    // 背景：左侧导航栏 + 右侧内容面板
    fillRect(0, 0, W, H, cBg);
    fillRect(0, 0, 368, H, cSide);
    fillRect(368, 0, 2, H, RGB(30, 41, 59));
    fillRect(396, 150, 1140, 620, cPanel);
    roundRect(396, 150, 1140, 620, 18, cPanel, RGB(35, 48, 70));

    // 顶部标题
    roundRect(64, 46, 8, 52, 4, cAccent, cAccent);
    drawText(L"PaperSpace 设置", 88, 34, 640, 58, 44, FW_BOLD, cText);
    drawText(L"ESC 返回 3D 场景  ·  鼠标点击操作  ·  改动即时生效并自动保存", 90, 94, 900, 32, 19, FW_NORMAL, cMuted);
    roundRect(1376, 52, 160, 38, 19, RGB(17, 48, 63), RGB(28, 86, 110));
    drawText(L"设置 · 即时保存", 1376, 52, 160, 38, 16, FW_SEMIBOLD, cAccent, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    // 左侧分类导航（5 类）
    for (int i = 0; i < 5; ++i) {
        const int x = 64, y = 160 + i * 92, w = 300, h = 80;
        const bool active = (g_settingsTab == i);
        const bool hov = hovered(kSetTabBase + i);
        roundRect(x, y, w, h, 14, active ? RGB(24, 53, 78) : (hov ? RGB(25, 36, 55) : RGB(20, 29, 45)),
                  active ? RGB(40, 112, 150) : RGB(31, 44, 64));
        if (active) roundRect(x, y + 12, 6, h - 24, 3, cAccent, cAccent);
        drawText(kSetTabs[i].title, x + 28, y + 10, w - 40, 32, 23, FW_SEMIBOLD, active ? cText : RGB(203, 213, 225));
        drawText(kSetTabs[i].sub, x + 28, y + 44, w - 40, 22, 13, FW_NORMAL, active ? RGB(125, 211, 252) : cMuted);
        addHit(x, y, w, h, kSetTabBase + i);
    }
    drawText(L"低干扰 · 可随时按 ESC 回到场景", 64, 648, 300, 28, 15, FW_NORMAL, cMuted);
    drawText(L"PaperSpace", 64, 682, 300, 24, 14, FW_NORMAL, RGB(100, 116, 139));

    // 右侧面板标题
    drawText(kSetTabs[g_settingsTab].title, 440, 174, 700, 44, 31, FW_BOLD, cText);
    drawText(kSetTabs[g_settingsTab].desc, 440, 218, 1040, 28, 17, FW_NORMAL, cMuted);
    fillRect(440, 260, 1052, 1, RGB(38, 52, 74));

    const int rowX = 436, rowW = 1060, rowH = 86;
    const int controlRight = rowX + rowW - 24;
    auto rowY = [&](int idx) { return 282 + idx * 94; };
    auto drawRowBg = [&](int idx) {
        const int y = rowY(idx);
        roundRect(rowX, y, rowW, rowH, 14, cRow, RGB(36, 50, 72));
        return y;
    };
    auto drawRowLabels = [&](int y, const std::wstring& title, const std::wstring& desc) {
        drawText(title, rowX + 28, y + 12, 720, 34, 24, FW_SEMIBOLD, cText);
        drawText(desc, rowX + 28, y + 46, 760, 26, 16, FW_NORMAL, cMuted);
    };
    auto drawToggle = [&](int y, int id, bool on) {
        const int swW = 88, swH = 44, sx = controlRight - swW, sy = y + (rowH - swH) / 2;
        drawText(on ? L"已开启" : L"已关闭", sx - 108, sy, 92, swH, 17, FW_NORMAL, on ? cGreen : cMuted,
                 DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        const bool hov = hovered(id);
        roundRect(sx, sy, swW, swH, 22, on ? (hov ? RGB(74, 222, 160) : RGB(34, 197, 134)) : (hov ? RGB(71, 90, 118) : RGB(51, 65, 88)),
                  on ? RGB(52, 211, 153) : RGB(71, 85, 105));
        if (on) ellipse(sx + swW - 38, sy + 6, 32, 32, RGB(245, 252, 250));
        else ellipse(sx + 6, sy + 6, 32, 32, RGB(203, 213, 225));
    };
    auto drawStepper = [&](int y, int minusId, int plusId, const std::wstring& value) {
        const int bw = 48, bh = 44, by = y + (rowH - bh) / 2;
        const int plusX = controlRight - bw;
        const int valX = plusX - 8 - 132;
        const int minusX = valX - 8 - bw;
        auto smallBtn = [&](int bx, const wchar_t* label, int id) {
            roundRect(bx, by, bw, bh, 10, hovered(id) ? RGB(51, 74, 104) : RGB(38, 54, 78), RGB(64, 86, 118));
            drawText(label, bx, by, bw, bh, 26, FW_BOLD, cText, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        };
        smallBtn(minusX, L"−", minusId);
        roundRect(valX, by, 132, bh, 10, RGB(13, 21, 34), RGB(45, 62, 88));
        drawText(value, valX, by, 132, bh, 23, FW_SEMIBOLD, cAccent, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        smallBtn(plusX, L"+", plusId);
    };
    auto drawAction = [&](int y, int id, const std::wstring& label, bool danger = false) {
        const int bw = 220, bh = 48, bx = controlRight - bw, by = y + (rowH - bh) / 2;
        const bool hov = hovered(id);
        const COLORREF fill = danger ? (hov ? RGB(127, 29, 29) : RGB(83, 24, 30))
                                     : (hov ? RGB(37, 99, 135) : RGB(29, 72, 100));
        const COLORREF border = danger ? RGB(185, 28, 28) : (hov ? cAccent : RGB(48, 110, 145));
        roundRect(bx, by, bw, bh, 12, fill, border);
        drawText(label, bx, by, bw, bh, 19, FW_SEMIBOLD, danger ? RGB(254, 202, 202) : cText,
                 DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        addHit(bx, by, bw, bh, id);
    };

    if (g_settingsTab == 0) {
        struct Row { const wchar_t* t; const wchar_t* d; int id; bool val; } rows[] = {
            {L"中心准星", L"在 3D 瞄准模式中心显示十字准星", kSetShowCrosshair, g_settings.showCrosshair},
            {L"射线光束", L"射线指针模式下显示从相机射向卡片的蓝色光束", kSetShowRayBeam, g_settings.showRayBeam},
            {L"悬停描边", L"鼠标悬停卡片时显示蓝色高亮描边", kSetShowHoverBorder, g_settings.showHoverBorder},
        };
        for (int i = 0; i < 3; ++i) {
            const int y = drawRowBg(i);
            drawRowLabels(y, rows[i].t, rows[i].d);
            drawToggle(y, rows[i].id, rows[i].val);
            addHit(rowX, y, rowW, rowH, rows[i].id);
        }
        {
            const int y = drawRowBg(3);
            drawRowLabels(y, L"截图键截什么", L"默认截 PaperSpace 场景画面（3D 场景与指针模式一致）；全屏桌面=真实桌面(含菜单/剪贴板，排除3D壳)、目标窗口=射线聚焦窗口的原始分辨率，都需要在这里显式选择");
            const wchar_t* opts[3] = {L"场景画面", L"全屏桌面", L"目标窗口"};
            const int ids[3] = {kSetShotScene, kSetShotFull, kSetShotWindow};
            const int vals[3] = {0, 3, 2};
            const int bw = 104, bh = 42, gap = 8;
            const int by = y + (rowH - bh) / 2;
            int bx = controlRight - (bw * 3 + gap * 2);
            for (int i = 0; i < 3; ++i) {
                const bool active = (g_settings.screenshotMode == vals[i]);
                const bool hov = hovered(ids[i]);
                roundRect(bx, by, bw, bh, 10,
                          active ? RGB(24, 78, 108) : (hov ? RGB(44, 62, 88) : RGB(31, 43, 62)),
                          active ? cAccent : RGB(55, 74, 100));
                drawText(opts[i], bx, by, bw, bh, 16, active ? FW_SEMIBOLD : FW_NORMAL,
                         active ? cAccent : cText, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                addHit(bx, by, bw, bh, ids[i]);
                bx += bw + gap;
            }
        }
        {
            const int y = drawRowBg(4);
            drawRowLabels(y, L"只抓当前虚拟桌面", L"关闭后会把其它虚拟桌面的窗口也抓进场景；那些窗口用户看不见，只会得到一张冻帧卡，还白占一条抓帧会话");
            drawToggle(y, kSetOnlyCurrentDesk, g_settings.onlyCurrentDesktop);
            addHit(rowX, y, rowW, rowH, kSetOnlyCurrentDesk);
        }
    } else if (g_settingsTab == 1) {
        auto addStepperHits = [&](int y, int minusId, int plusId) {
            const int bw = 48, bh = 44, by = y + (rowH - bh) / 2;
            const int plusX = controlRight - bw, valX = plusX - 8 - 132, minusX = valX - 8 - bw;
            addHit(minusX, by, bw, bh, minusId);
            addHit(plusX, by, bw, bh, plusId);
        };
        {
            const int y = drawRowBg(0);
            drawRowLabels(y, L"鼠标灵敏度", L"转头速度：数值越大，鼠标移动同样距离转得越快");
            wchar_t buf[32] = {};
            swprintf_s(buf, L"%.2f", g_settings.mouseSensDeg);
            drawStepper(y, kSetSensMinus, kSetSensPlus, buf);
            addStepperHits(y, kSetSensMinus, kSetSensPlus);
        }
        {
            const int y = drawRowBg(1);
            drawRowLabels(y, L"移动速度", L"各方向移动键的移动速度（Shift 对普通键仍为 3× 加速）");
            wchar_t buf[32] = {};
            swprintf_s(buf, L"%.1f", g_settings.moveSpeed);
            drawStepper(y, kSetSpeedMinus, kSetSpeedPlus, buf);
            addStepperHits(y, kSetSpeedMinus, kSetSpeedPlus);
        }
        {
            const int y = drawRowBg(2);
            drawRowLabels(y, L"第一人称视角", L"开启后相机位于主体位置；关闭则显示第三人称魔方主体（与场景切换视角键同效）");
            drawToggle(y, kSetFirstPerson, g_settings.firstPerson);
            addHit(rowX, y, rowW, rowH, kSetFirstPerson);
        }
        {
            const int y = drawRowBg(3);
            drawRowLabels(y, L"指针映射速度", L"射线指针模式下，鼠标物理位移 → 虚拟光标位移的倍率（1.0 = 1:1）");
            wchar_t buf[32] = {};
            swprintf_s(buf, L"%.1f×", g_settings.rayPointerSpeed);
            drawStepper(y, kSetRaySpeedMinus, kSetRaySpeedPlus, buf);
            addStepperHits(y, kSetRaySpeedMinus, kSetRaySpeedPlus);
        }
        {
            const int y = drawRowBg(4);
            drawRowLabels(y, L"指针映射平滑", L"射线指针虚拟光标缓动时间：0 = 关闭（最跟手），越大越稳但延迟增加");
            wchar_t buf[32] = {};
            if (g_settings.rayPointerSmoothMs < 0.5f) swprintf_s(buf, L"关闭");
            else swprintf_s(buf, L"%.0f ms", g_settings.rayPointerSmoothMs);
            drawStepper(y, kSetRaySmoothMinus, kSetRaySmoothPlus, buf);
            addStepperHits(y, kSetRaySmoothMinus, kSetRaySmoothPlus);
        }
    } else if (g_settingsTab == 2) {
        struct KeyRow { const wchar_t* t; const wchar_t* d; };
        const KeyRow rows[kKeyActionCount] = {
            {L"前进", L"向相机朝向水平前进"},
            {L"后退", L"向相机朝向水平后退"},
            {L"左移", L"向相机左侧水平平移"},
            {L"右移", L"向相机右侧水平平移"},
            {L"上升", L"垂直上升（默认 Ctrl）"},
            {L"下降", L"垂直下降（默认 Alt）"},
            {L"退出当前模式", L"射线/卡片指针回 3D；默认 Esc"},
            {L"截图", L"场景/操作模式截图；默认 F12"},
            {L"锁定光标在窗口", L"射线模式光标限制在当前窗口；默认 F8"},
            {L"进入窗口操作", L"3D 准星选中卡片后进入操作；默认 Enter"},
            {L"重置卡片布局", L"把所有卡片放回初始卡槽墙；默认 R"},
            {L"切换第一/第三人称", L"切换主视角（同操控页开关）；默认 V"},
            {L"唤出模型对话", L"打开场景内对话框，给模型下目标或说 stop；默认 F9"},
            {L"接管场景（来回切）", L"进墙 / 回桌面，来回切"},
            {L"回到场景（只进不退）", L"从桌面一键进 3D 场景，只进不退"},
            {L"加载场景新窗口", L"把没上墙的窗口补成卡；已摆好的不动"},
            {L"收起墙（回裸桌面）", L"把墙收掉直接露出真实桌面，再按一次放回来；默认 Ctrl+Alt+4"},
        };
        // 只露出真正会用到的键位：射线指针专用的（退出当前模式/锁光标/切视角/模型对话）不再占位。
        // 顺序 = 界面上的阅读顺序；这里存的是 action 下标，绑定仍走 GetKeyBindingRef。
        const int shown[] = {14, 15, 13, 16, 0, 1, 2, 3, 4, 5, 9, 10, 7};
        constexpr int kShownCount = static_cast<int>(sizeof(shown) / sizeof(shown[0]));
        constexpr int kCols = 2, kRowsPerCol = (kShownCount + kCols - 1) / kCols;
        const int kColGap = 16, kColW = (rowW - kColGap) / 2;
        const int kY0 = 250, kRowStep = 76, kRowH = 70;   // 13 项 = 7 行：避开副标题(<=250)、底部让出 800 起的按钮区
        for (int i = 0; i < kShownCount; ++i) {
            const int act = shown[i];
            const int col = i / kRowsPerCol, rowIdx = i % kRowsPerCol;
            const int x = rowX + col * (kColW + kColGap);
            const int y = kY0 + rowIdx * kRowStep;
            const int id = kSetKeyBase + act;
            const bool rec = g_keyCaptureActive && g_keyCaptureAction == act;
            const bool hov = hovered(id);
            roundRect(x, y, kColW, kRowH, 14, rec ? RGB(46, 36, 24) : (hov ? cRowHover : cRow),
                      rec ? RGB(245, 158, 11) : RGB(36, 50, 72));
            const int bw = 74, bh = 34, by = y + (kRowH - bh) / 2;
            const int bx = x + kColW - 14 - bw;
            const int cw = 144, cx = bx - 6 - cw;
            const int uw = 58, ux = cx - 6 - uw;   // 「解绑」小按钮：让用不上的功能不占键
            const int dw = ux - (x + 16) - 10;     // 说明文字不许压到「解绑」
            const ps::KeyBinding* bind = GetKeyBindingRef(act);
            const bool unbound = bind && ps::IsUnbound(*bind);
            drawText(rows[act].t, x + 16, y + 6, dw, 24, 17, FW_SEMIBOLD, cText,
                     DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            drawText(rows[act].d, x + 16, y + 30, dw, 36, 12, FW_NORMAL, cMuted,
                     DT_LEFT | DT_TOP | DT_WORDBREAK | DT_END_ELLIPSIS);
            roundRect(cx, by, cw, bh, 10, rec ? RGB(70, 42, 12) : RGB(13, 21, 34),
                      rec ? RGB(245, 158, 11) : RGB(52, 72, 102));
            const std::wstring combo = rec ? L"按下新按键…" : (unbound ? L"未绑定" : ps::FormatBinding(*bind));
            drawText(combo, cx + 6, by, cw - 12, bh, rec ? 13 : (unbound ? 12 : 14), FW_SEMIBOLD,
                     rec ? RGB(253, 186, 116) : (unbound ? cMuted : cAccent),
                     DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            roundRect(bx, by, bw, bh, 10,
                      rec ? RGB(146, 64, 14) : (hov ? RGB(37, 99, 135) : RGB(29, 72, 100)),
                      rec ? RGB(245, 158, 11) : (hov ? cAccent : RGB(48, 110, 145)));
            drawText(rec ? L"录制中" : L"改绑", bx, by, bw, bh, 14, FW_SEMIBOLD, cText,
                     DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            roundRect(ux, by, uw, bh, 10, unbound ? RGB(22, 30, 42) : RGB(36, 22, 30),
                      unbound ? RGB(52, 72, 102) : RGB(92, 44, 56));
            drawText(unbound ? L"已解绑" : L"解绑", ux, by, uw, bh, 12, FW_SEMIBOLD,
                     unbound ? cMuted : RGB(252, 165, 165), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            addHit(cx, by, cw + 6 + bw, bh, id);
            addHit(ux, by, uw, bh, kSetUnbindBase + act);
        }
    } else if (g_settingsTab == 3) {
        {
            const int y = drawRowBg(0);
            drawRowLabels(y, L"回到桌面后保留后台托盘", L"开启：回到桌面后 PaperSpace 留在托盘，可用 Ctrl+Alt+Space 唤回；关闭：回到桌面即彻底退出");
            drawToggle(y, kSetKeepTray, g_settings.keepInTray);
            addHit(rowX, y, rowW, rowH, kSetKeepTray);
        }
        {
            const int y = drawRowBg(1);
            drawRowLabels(y, L"回桌面时自动清理异常置顶", L"清除被临时置顶后残留的浏览器/资源管理器/聊天窗口，避免桌面窗口层级混乱");
            drawToggle(y, kSetFixStray, g_settings.fixStrayTopmostOnDesktop);
            addHit(rowX, y, rowW, rowH, kSetFixStray);
        }
        {
            const int y = drawRowBg(2);
            drawRowLabels(y, L"立即修复窗口层级", L"立刻把 PaperSpace 临时置顶过的窗口恢复原层级，并清理残留的异常置顶");
            drawAction(y, kSetFixWindows, L"立即修复窗口层级");
        }
        {
            const int y = drawRowBg(3);
            drawRowLabels(y, L"自动平铺浏览器窗口", L"进入/返回场景时，把浏览器窗口在真实桌面上铺成网格，互不遮挡（被完全盖住的浏览器会停止出帧，卡片定格）");
            drawToggle(y, kSetAutoTile, g_settings.autoTileBrowsers);
            addHit(rowX, y, rowW, rowH, kSetAutoTile);
        }
        {
            const int y = drawRowBg(4);
            drawRowLabels(y, L"立刻平铺浏览器窗口", L"只动浏览器（Edge / Chrome / 夸克 / Firefox 等），其它应用不碰；按主屏工作区网格排列");
            drawAction(y, kSetTileNow, L"立刻平铺浏览器");
        }
    } else {
        {
            const int y = drawRowBg(0);
            drawRowLabels(y, L"重置卡片布局", L"把所有卡片放回初始卡槽墙位置（与场景重置布局键同效）");
            drawAction(y, kSetResetLayout, L"重置卡片布局");
        }
        {
            const int y = drawRowBg(1);
            drawRowLabels(y, L"恢复默认设置", L"把场景显示、操控手感、窗口与桌面选项全部恢复默认值");
            drawAction(y, kSetResetDefaults, L"恢复默认设置", true);
        }
        {
            const int y = drawRowBg(2);
            drawRowLabels(y, L"恢复默认键位", L"全部按键恢复默认（方向、退出、截图、限窗、进入窗口、重置布局、切换视角）");
            drawAction(y, kSetResetKeys, L"恢复默认键位");
        }
        {
            const int y = drawRowBg(3);
            drawRowLabels(y, L"设置保存位置", L"%LOCALAPPDATA%\\PaperSpace\\settings.ini  ·  自动保存");
            drawText(L"自动保存", controlRight - 180, y, 180, rowH, 18, FW_NORMAL, cGreen,
                     DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        }
    }

    // 底部操作区
    const int fY = 800, fH = 58;
    {
        const bool hov = hovered(kSetBackScene);
        roundRect(64, fY, 300, fH, 14, hov ? RGB(125, 211, 252) : cAccent, RGB(125, 211, 252));
        drawText(L"← 返回 3D 场景 (ESC)", 64, fY, 300, fH, 22, FW_BOLD, RGB(8, 22, 34),
                 DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        addHit(64, fY, 300, fH, kSetBackScene);
    }
    {
        const bool hov = hovered(kSetGoDesktop);
        roundRect(382, fY, 220, fH, 14, hov ? cBtnHover : cBtn, RGB(66, 86, 116));
        drawText(L"回到桌面", 382, fY, 220, fH, 21, FW_SEMIBOLD, cText, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        addHit(382, fY, 220, fH, kSetGoDesktop);
    }
    {
        const bool hov = hovered(kSetQuitApp);
        roundRect(620, fY, 190, fH, 14, hov ? RGB(100, 32, 38) : RGB(58, 27, 34), RGB(153, 45, 55));
        drawText(L"退出程序", 620, fY, 190, fH, 21, FW_SEMIBOLD, RGB(252, 165, 165),
                 DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        addHit(620, fY, 190, fH, kSetQuitApp);
    }

    // 改绑录制提示框：居中覆盖，捕获期间不响应点击
    if (g_keyCaptureActive && g_keyCaptureAction >= 0 && g_keyCaptureAction < kKeyActionCount) {
        const int mx = 450, my = 310, mw = 700, mh = 240;
        roundRect(mx, my, mw, mh, 18, RGB(10, 18, 30), RGB(245, 158, 11), 2);
        const std::wstring title = std::wstring(L"正在改绑：") + KeyActionName(g_keyCaptureAction);
        drawText(title, mx + 36, my + 28, mw - 72, 44, 30, FW_BOLD, RGB(253, 186, 116));
        drawText(L"请按下新的按键或组合键…", mx + 36, my + 84, mw - 72, 36, 24, FW_SEMIBOLD, cText);
        drawText(L"支持 Ctrl / Alt / Shift 组合，例如 Ctrl + W、Alt + Space、Shift + A", mx + 36, my + 128,
                 mw - 72, 28, 18, FW_NORMAL, cMuted);
        drawText(L"只按修饰键并松开，可绑定为 Ctrl / Alt / Shift 本身", mx + 36, my + 160,
                 mw - 72, 28, 18, FW_NORMAL, cMuted);
        drawText(L"按 Backspace = 解绑（这个功能不占任何键）· 按 ESC 取消改绑", mx + 36, my + 194, mw - 72, 28,
                 18, FW_SEMIBOLD, RGB(251, 146, 60));
    }

    // 右下角：操作提示 / Toast
    if (!g_settingsToast.empty() && GetTickCount64() < g_settingsToastUntil) {
        roundRect(980, 808, 552, 44, 12, RGB(17, 48, 63), RGB(32, 98, 122));
        drawText(g_settingsToast, 996, 808, 520, 44, 18, FW_SEMIBOLD, RGB(165, 243, 252),
                 DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else {
        drawText(L"提示：鼠标移动到选项上高亮，点击切换；按 ESC 返回场景", 820, 812, 712, 34, 17,
                 FW_NORMAL, cMuted, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }

    GdiFlush();
    ID3D11ShaderResourceView* srv = g_renderer.CreateBgraSrv(bits, W, H, W * 4);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
    g_settingsSrv = srv;
    g_settingsBuiltHover = g_settingsHover;
    Logf(L"[settings] UI texture rebuilt tab=%d hover=%d hits=%zu srv=%p", g_settingsTab, g_settingsHover,
         g_settingsHits.size(), srv);
}

bool IsBindableCaptureKey(int vk) {
    if (vk <= 0 || vk >= 255) return false;
    // VK_ESCAPE 允许在按住 Ctrl/Alt/Shift 时作为组合键主键录制；纯 ESC 在 PollKeyCapture 里当取消。
    if (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON ||
        vk == VK_XBUTTON1 || vk == VK_XBUTTON2) return false;           // 鼠标键
    if (vk >= 0x10 && vk <= 0x12) return false;                         // Shift/Ctrl/Alt（修饰键单独处理）
    if (vk >= 0xA0 && vk <= 0xA5) return false;                         // 左右修饰键
    if (vk == VK_LWIN || vk == VK_RWIN || vk == VK_APPS) return false;  // 系统键
    if (vk == VK_CAPITAL || vk == VK_NUMLOCK || vk == VK_SCROLL) return false;  // 切换键
    if (vk == VK_PAUSE || vk == VK_SNAPSHOT) return false;              // 不可靠
    if (vk == 0xE5 || vk == 0xE6 || vk == 0xE7) return false;           // 进程/IME/Packet
    return true;
}

bool FindBindingConflict(const ps::KeyBinding& nb, int action, int& otherAction) {
    if (ps::IsUnbound(nb)) return false;   // 解绑不占任何键，不会和别处冲突
    for (int i = 0; i < kKeyActionCount; ++i) {
        if (i == action) continue;
        const ps::KeyBinding* bp = GetKeyBindingRef(i);
        if (!bp) continue;
        const ps::KeyBinding& b = *bp;
        if (ps::IsUnbound(b)) continue;    // 对方已解绑，也谈不上冲突
        bool clash = false;
        if (nb.vk == 0 && b.vk == 0) {
            clash = (nb.mods == b.mods);
        } else if (nb.vk == 0 || b.vk == 0) {
            // 纯修饰键（如默认 Ctrl 上升）与带同修饰键的组合键（如 Ctrl+W 前进）可以共存：
            // 运行时只要该组合键按下，纯修饰键动作会被自动让位，不会同时触发两个方向。
            clash = false;
        } else if (nb.vk == b.vk) {
            clash = (nb.mods == b.mods) ||
                    (b.mods == 0 && nb.mods == ps::kBindingModShift) ||
                    (nb.mods == 0 && b.mods == ps::kBindingModShift);
        }
        if (clash) { otherAction = i; return true; }
    }
    return false;
}

// 「解绑」：把某个动作设成"什么都不绑"。目的就是用不上的功能（比如用不到的截图键、限窗键）别占按键。
// 解绑后：不走 RegisterHotKey（并主动注销旧热键）、逐帧读键态一律返回 false、冲突检测也跳过。
void ApplyKeyUnbind(int action, const wchar_t* via) {
    if (action < 0 || action >= kKeyActionCount) return;
    ps::KeyBinding* bp = GetKeyBindingRef(action);
    if (!bp) return;
    *bp = ps::UnboundBinding();
    SaveUserSettings(g_settings);
    if (action == 13 || action == 14 || action == 15 || action == 16) RegisterSceneToggleHotkey();   // 场景相关键解绑后立刻注销热键
    g_keyCaptureActive = false;
    g_keyCaptureAction = -1;
    g_keyCaptureHeldMods = 0;
    Logf(L"[settings] key unbound action=%d (%ls) via=%ls", action, KeyActionName(action), via ? via : L"");
    ShowSettingsToast(std::wstring(KeyActionName(action)) + L" 已解绑：不再占任何键");
    RebuildSettingsSrv();
}

void StartKeyCapture(int action) {
    if (action < 0 || action >= kKeyActionCount) return;
    g_keyCaptureActive = true;
    g_keyCaptureAction = action;
    g_keyCaptureHeldMods = 0;
    for (int vk = 0; vk < 256; ++vk) {
        g_keyCapturePrev[vk] = (GetAsyncKeyState(vk) & 0x8000) != 0;
    }
    g_settingsToast.clear();
    Logf(L"[settings] key capture start action=%d (%ls)", action, KeyActionName(action));
    RebuildSettingsSrv();
}

void CancelKeyCapture(const wchar_t* why) {
    if (!g_keyCaptureActive) return;
    Logf(L"[settings] key capture cancel (%ls)", why ? why : L"");
    g_keyCaptureActive = false;
    g_keyCaptureAction = -1;
    g_keyCaptureHeldMods = 0;
    ShowSettingsToast(L"已取消改绑");
    RebuildSettingsSrv();
}

void PollKeyCapture() {
    if (!g_keyCaptureActive || g_keyCaptureAction < 0 || g_keyCaptureAction >= kKeyActionCount) return;

    const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
    const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    const uint8_t modsNow = static_cast<uint8_t>(
        (ctrl ? ps::kBindingModCtrl : 0) | (alt ? ps::kBindingModAlt : 0) | (shift ? ps::kBindingModShift : 0));

    // 录制时按 Backspace / Delete = 直接解绑（和点「解绑」同一个入口，不用先取消再点按钮）
    for (int vk : {VK_BACK, VK_DELETE}) {
        const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
        const bool edge = down && !g_keyCapturePrev[vk];
        g_keyCapturePrev[vk] = down;
        if (edge) {
            const int act = g_keyCaptureAction;
            ApplyKeyUnbind(act, vk == VK_BACK ? L"backspace" : L"delete");
            return;
        }
    }

    // 扫描主键按下边沿（修饰键/鼠标/系统键已过滤；ESC 仅在带修饰键时作为组合键主键）
    int newVk = 0;
    for (int vk = 1; vk < 255; ++vk) {
        if (!IsBindableCaptureKey(vk)) continue;
        const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
        const bool edge = down && !g_keyCapturePrev[vk];
        g_keyCapturePrev[vk] = down;
        if (edge && newVk == 0) newVk = vk;
    }
    if (newVk == VK_ESCAPE && modsNow == 0) { CancelKeyCapture(L"esc_poll"); return; }

    auto applyBinding = [&](const ps::KeyBinding& nb) {
        if (g_keyCaptureAction >= 6 && nb.vk == 0) {
            const wchar_t* msg = L"该键位必须包含主键，不能只绑修饰键";
            if (g_keyCaptureAction == 6) msg = L"退出键必须包含主键，不能只绑修饰键";
            else if (g_keyCaptureAction == 7) msg = L"截图键必须包含主键，不能只绑修饰键";
            else if (g_keyCaptureAction == 8) msg = L"锁定光标键必须包含主键，不能只绑修饰键";
            ShowSettingsToast(msg);
            g_keyCaptureHeldMods = 0;
            RebuildSettingsSrv();
            return false;
        }
        int conflict = -1;
        if (FindBindingConflict(nb, g_keyCaptureAction, conflict)) {
            ShowSettingsToast(std::wstring(L"冲突：键位已用于「") + KeyActionName(conflict) + L"」");
            g_keyCaptureHeldMods = 0;
            Logf(L"[settings] key capture conflict action=%d with=%d combo=%ls", g_keyCaptureAction, conflict,
                 ps::FormatBinding(nb).c_str());
            RebuildSettingsSrv();
            return false;
        }
        const int action = g_keyCaptureAction;
        *GetKeyBindingRef(action) = nb;
        SaveUserSettings(g_settings);
        if (action == 13 || action == 14 || action == 15 || action == 16) RegisterSceneToggleHotkey();   // 场景相关键改绑后立刻按新组合重注册
        Logf(L"[settings] key rebound action=%d (%ls) -> %ls (mods=%u vk=%u)", action, KeyActionName(action),
             ps::FormatBinding(nb).c_str(), static_cast<unsigned>(nb.mods), static_cast<unsigned>(nb.vk));
        g_keyCaptureActive = false;
        g_keyCaptureAction = -1;
        g_keyCaptureHeldMods = 0;
        ShowSettingsToast(std::wstring(KeyActionName(action)) + L" 已改绑为 " + ps::FormatBinding(nb));
        RebuildSettingsSrv();
        return true;
    };

    if (newVk != 0) {
        ps::KeyBinding nb;
        nb.mods = modsNow;
        nb.vk = static_cast<uint32_t>(newVk);
        applyBinding(nb);
        return;
    }

    if (modsNow != 0) {
        g_keyCaptureHeldMods = modsNow;
    } else if (g_keyCaptureHeldMods != 0) {
        // 只按了修饰键并全部松开 → 绑定为纯修饰键（如按住 Ctrl 上升）
        ps::KeyBinding nb;
        nb.mods = g_keyCaptureHeldMods;
        nb.vk = 0;
        if (!applyBinding(nb)) return;
    }
}

void ApplySettingsAction(int id) {
    auto saveAndToast = [&](const std::wstring& toast) {
        SaveUserSettings(g_settings);
        if (!toast.empty()) ShowSettingsToast(toast);
    };
    if (id >= kSetTabBase && id < kSetTabBase + 5) {
        g_settingsTab = id - kSetTabBase;
        g_settingsHover = -1;
        g_settingsToast.clear();
        g_keyCaptureActive = false;
        g_keyCaptureAction = -1;
        RebuildSettingsSrv();
        return;
    }
    if (id >= kSetKeyBase && id < kSetKeyBase + kKeyActionCount) {
        StartKeyCapture(id - kSetKeyBase);
        return;
    }
    if (id >= kSetUnbindBase && id < kSetUnbindBase + kKeyActionCount) {
        ApplyKeyUnbind(id - kSetUnbindBase, L"button");
        return;
    }
    switch (id) {
    case kSetShowCrosshair: g_settings.showCrosshair = !g_settings.showCrosshair; saveAndToast(g_settings.showCrosshair ? L"已开启中心准星" : L"已关闭中心准星"); break;
    case kSetShowRayBeam: g_settings.showRayBeam = !g_settings.showRayBeam; saveAndToast(g_settings.showRayBeam ? L"已开启射线光束" : L"已关闭射线光束"); break;
    case kSetShowHoverBorder: g_settings.showHoverBorder = !g_settings.showHoverBorder; saveAndToast(g_settings.showHoverBorder ? L"已开启悬停描边" : L"已关闭悬停描边"); break;
    case kSetShotFull:
    case kSetShotScene:
    case kSetShotWindow:
        g_settings.screenshotMode = (id == kSetShotFull) ? 3 : (id == kSetShotWindow ? 2 : 0);
        saveAndToast(g_settings.screenshotMode == 3 ? L"截图键：全屏桌面" :
                     (g_settings.screenshotMode == 2 ? L"截图键：目标窗口" : L"截图键：场景画面"));
        break;
    case kSetFirstPerson:
        g_settings.firstPerson = !g_settings.firstPerson;
        g_firstPerson = g_settings.firstPerson;
        saveAndToast(g_settings.firstPerson ? L"已切换到第一人称视角" : L"已切换到第三人称视角");
        break;
    case kSetFixStray: g_settings.fixStrayTopmostOnDesktop = !g_settings.fixStrayTopmostOnDesktop; saveAndToast(g_settings.fixStrayTopmostOnDesktop ? L"回桌面时将自动清理异常置顶" : L"已关闭自动清理异常置顶"); break;
    case kSetKeepTray: g_settings.keepInTray = !g_settings.keepInTray; saveAndToast(g_settings.keepInTray ? L"回到桌面后保留后台托盘" : L"回到桌面将直接退出程序"); break;
    case kSetSensMinus:
    case kSetSensPlus: {
        const float d = (id == kSetSensPlus) ? 0.01f : -0.01f;
        g_settings.mouseSensDeg = Clampf(roundf((g_settings.mouseSensDeg + d) * 100.0f) / 100.0f, 0.02f, 0.20f);
        saveAndToast(L"");
        break;
    }
    case kSetSpeedMinus:
    case kSetSpeedPlus: {
        const float d = (id == kSetSpeedPlus) ? 0.2f : -0.2f;
        g_settings.moveSpeed = Clampf(roundf((g_settings.moveSpeed + d) * 10.0f) / 10.0f, 0.4f, 3.0f);
        saveAndToast(L"");
        break;
    }
    case kSetRaySpeedMinus:
    case kSetRaySpeedPlus: {
        const float d = (id == kSetRaySpeedPlus) ? 0.1f : -0.1f;
        g_settings.rayPointerSpeed = Clampf(roundf((g_settings.rayPointerSpeed + d) * 10.0f) / 10.0f, 0.2f, 3.0f);
        saveAndToast(L"");
        break;
    }
    case kSetRaySmoothMinus:
    case kSetRaySmoothPlus: {
        const float d = (id == kSetRaySmoothPlus) ? 10.0f : -10.0f;
        g_settings.rayPointerSmoothMs = Clampf(roundf((g_settings.rayPointerSmoothMs + d) / 10.0f) * 10.0f, 0.0f, 200.0f);
        saveAndToast(L"");
        break;
    }
    case kSetAutoTile:
        g_settings.autoTileBrowsers = !g_settings.autoTileBrowsers;
        saveAndToast(g_settings.autoTileBrowsers ? L"已开启：返回场景时自动平铺浏览器窗口"
                                                 : L"已关闭自动平铺（卡片可能因窗口互相遮挡而定格）");
        break;
    case kSetOnlyCurrentDesk:
        g_settings.onlyCurrentDesktop = !g_settings.onlyCurrentDesktop;
        ps::SetOnlyCurrentDesktop(g_settings.onlyCurrentDesktop);
        saveAndToast(g_settings.onlyCurrentDesktop ? L"只抓当前虚拟桌面" : L"会抓取所有虚拟桌面的窗口");
        break;
    case kSetTileNow: {
        const TileReport r = TileBrowserWindows(g_shell);
        Logf(L"[settings] manual tile -> %ls", r.message.c_str());
        ShowSettingsToast(r.message);
        break;
    }
    case kSetResetLayout:
        g_scene.ResetLayout();
        Logf(L"[settings] reset card layout");
        ShowSettingsToast(L"已重置卡片布局");
        break;
    case kSetFixWindows: {
        RestoreTopWindow();
        int n = RestoreAllTrackedTopmost(L"settings_fix");
        n += FixStrayTopmost();
        Logf(L"[settings] fix window z-order -> %d windows", n);
        ShowSettingsToast(n > 0 ? (L"已修复 " + std::to_wstring(n) + L" 个窗口的层级") : L"窗口层级正常，无需修复");
        break;
    }
    case kSetResetDefaults:
        g_settings.ResetDefaults();
        g_firstPerson = g_settings.firstPerson;
        SaveUserSettings(g_settings);
        Logf(L"[settings] restored default settings");
        ShowSettingsToast(L"已恢复默认设置");
        break;
    case kSetResetKeys: {
        const UserSettings d;
        g_settings.moveForward = d.moveForward;
        g_settings.moveBack = d.moveBack;
        g_settings.moveLeft = d.moveLeft;
        g_settings.moveRight = d.moveRight;
        g_settings.moveUp = d.moveUp;
        g_settings.moveDown = d.moveDown;
        g_settings.exitKey = d.exitKey;
        g_settings.screenshotKey = d.screenshotKey;
        g_settings.confineKey = d.confineKey;
        g_settings.enterCardKey = d.enterCardKey;
        g_settings.resetLayoutKey = d.resetLayoutKey;
        g_settings.toggleViewKey = d.toggleViewKey;
        g_settings.modelChatKey = d.modelChatKey;
        g_settings.enterSceneKey = d.enterSceneKey;
        g_settings.reloadSceneKey = d.reloadSceneKey;
        SaveUserSettings(g_settings);
        RegisterSceneToggleHotkey();   // 三颗场景键按默认组合重新注册
        Logf(L"[settings] restored default key bindings (exitKey=%ls, shotKey=%ls, confineKey=%ls, enterKey=%ls, resetKey=%ls, viewKey=%ls)",
             ps::FormatBinding(g_settings.exitKey).c_str(), ps::FormatBinding(g_settings.screenshotKey).c_str(),
             ps::FormatBinding(g_settings.confineKey).c_str(), ps::FormatBinding(g_settings.enterCardKey).c_str(),
             ps::FormatBinding(g_settings.resetLayoutKey).c_str(), ps::FormatBinding(g_settings.toggleViewKey).c_str());
        ShowSettingsToast(L"已恢复默认键位（含 Enter / R / V 场景键）");
        break;
    }
    case kSetBackScene:
        LeaveSettingsToScene();
        return;
    case kSetGoDesktop:
        Logf(L"[settings] user clicked -> back to desktop");
        EnterDesktopLogic(L"settings_back_to_desktop");
        return;
    case kSetQuitApp:
        Logf(L"[settings] user clicked -> quit program");
        RestoreTopWindow();
        RestoreAllTrackedTopmost(L"settings_quit");
        if (g_settings.fixStrayTopmostOnDesktop) FixStrayTopmost();
        g_running = false;
        return;
    default:
        return;
    }
    RebuildSettingsSrv();
}

void EnterSettings(const wchar_t* why) {
    if (g_mode == InputMode::RayPointer) ExitRayPointer();
    else if (g_mode == InputMode::CardPointer) ExitPointerMode();
    if (!g_shellShown) return;
    g_mode = InputMode::Settings;
    g_ptrDragHwnd = nullptr;
    g_input.Release();   // 显示系统箭头并解除鼠标裁剪
    RECT cr{};
    if (GetClientRect(g_shell, &cr)) {
        POINT ctr{(cr.left + cr.right) / 2, (cr.top + cr.bottom) / 2};
        ClientToScreen(g_shell, &ctr);
        SetCursorPos(ctr.x, ctr.y);
    }
    g_prevSettingsLButton = KeyDown(VK_LBUTTON);
    g_prevSettingsEsc = KeyDown(VK_ESCAPE);
    g_keyCaptureActive = false;
    g_keyCaptureAction = -1;
    g_keyCaptureHeldMods = 0;
    g_settingsHover = -1;
    g_settingsToast.clear();
    g_settingsToastUntil = 0;
    RebuildSettingsSrv();
    Logf(L"[settings] enter (%ls) tab=%d shellShown=%d", why ? why : L"", g_settingsTab, g_shellShown ? 1 : 0);
    LogModeSwitch(L"3D", L"settings", why ? why : L"enter_settings");
}

void LeaveSettingsToScene() {
    if (g_mode != InputMode::Settings) return;
    g_keyCaptureActive = false;
    g_keyCaptureAction = -1;
    g_keyCaptureHeldMods = 0;
    g_mode = InputMode::Scene;
    g_input.Capture(g_shell);
    g_prevLButton = true;
    g_prevRButton = false;
    g_wheelAccum = 0;
    g_settingsHover = -1;
    Logf(L"[settings] ESC -> back to 3D scene");
    LogModeSwitch(L"settings", L"3D", L"esc_from_settings");
}

bool InitConsole() {
    if (!AllocConsole()) return false;
    FILE* dummy = nullptr;
    freopen_s(&dummy, "CONOUT$", "w", stdout);
    freopen_s(&dummy, "CONOUT$", "w", stderr);
    return true;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    // 独立的触摸注入自测：不进壳初始化/单实例/渲染，只验证 WH_MOUSE_LL 注入增量，跑完立即返回。
    if (wcsstr(GetCommandLineW(), L"--touch-selftest")) return RunTouchSelfTest();
    // 独立的 /touch/* 自测：不建壳、不读设置，起临时回环端口验证 JSON/队列/快照/HTTP 路由。
    if (wcsstr(GetCommandLineW(), L"--touch-api-selftest")) return ps::RunTouchApiSelfTest();
    // 独立的 WebSocket 协议自测：只验证 SHA1/Base64/JSON 解析，不建壳、不联网。
    if (wcsstr(GetCommandLineW(), L"--touch-ws-selftest")) return ps::RunTouchWsSelfTest() ? 0 : 1;
    // dev 实例隔离 + 决策槽目标：端口 / 配置 profile / 目标全走命令行，代码里不写死任何一处。
    //   --bridge-port=8078              默认 8077；dev 实例换端口，避免和正在跑的那份撞
    //   --profile=dev                  settings_dev.ini，和主实例的 settings.ini 分开
    //   --agent-drag="标题|uT|vT"      决策槽接管：按标题选卡，把按下点拖到目标 uv
    {
        const wchar_t* cl = GetCommandLineW();
        auto valueOf = [cl](const wchar_t* key) -> std::wstring {
            const wchar_t* p = wcsstr(cl, key);
            if (!p) return std::wstring();
            std::wstring s = p + wcslen(key);
            if (!s.empty() && s[0] == L'"') {
                s.erase(0, 1);
                const size_t e = s.find(L'"');
                if (e != std::wstring::npos) s.resize(e);
            } else {
                const size_t e = s.find(L' ');
                if (e != std::wstring::npos) s.resize(e);
            }
            return s;
        };
        const std::wstring port = valueOf(L"--bridge-port=");
        if (!port.empty()) {
            const int p = _wtoi(port.c_str());
            if (p > 1024 && p < 65535) g_bridgePort = static_cast<uint16_t>(p);
        }
        const std::wstring wsPort = valueOf(L"--ws-port=");
        if (!wsPort.empty()) {
            const int p = _wtoi(wsPort.c_str());
            if (p > 1024 && p < 65535) g_wsPort = static_cast<uint16_t>(p);
        }
        const std::wstring prof = valueOf(L"--profile=");
        if (!prof.empty()) _wputenv_s(L"PAPERSPACE_PROFILE", prof.c_str());
        const std::wstring drag = valueOf(L"--agent-drag=");
        if (!drag.empty()) {
            const size_t b1 = drag.find(L'|');
            const size_t b2 = (b1 == std::wstring::npos) ? std::wstring::npos : drag.find(L'|', b1 + 1);
            if (b1 != std::wstring::npos && b2 != std::wstring::npos) {
                g_agentPendingTitle = drag.substr(0, b1);
                g_agentPendingU = static_cast<float>(_wtof(drag.substr(b1 + 1, b2 - b1 - 1).c_str()));
                g_agentPendingV = static_cast<float>(_wtof(drag.substr(b2 + 1).c_str()));
                g_agentEnabled = true;
            }
        }
        // 诊断参数：dwell / 拖动时长 / 重复次数，用来把 0.741 的根因钉死
        if (const std::wstring v = valueOf(L"--agent-dwell="); !v.empty()) {
            g_agentDwellMs = _wtoi(v.c_str());
        }
        if (const std::wstring v = valueOf(L"--agent-dur="); !v.empty()) {
            g_agentDragDur = static_cast<float>(_wtof(v.c_str()));
        }
        if (const std::wstring v = valueOf(L"--agent-repeat="); !v.empty()) {
            g_agentRepeatLeft = _wtoi(v.c_str());
        }
        if (const std::wstring v = valueOf(L"--agent-drag-mode="); !v.empty()) {
            g_agentDragDirect = (v != L"ray");   // ray = 老路径，做 A/B 对照
        }
        // 连续拖不同卡：--agent-drag-seq="QQ|0.3|-0.2;微信|0.6|0.1"
        if (const std::wstring seq = valueOf(L"--agent-drag-seq="); !seq.empty()) {
            size_t pos = 0;
            while (pos <= seq.size()) {
                const size_t semi = seq.find(L';', pos);
                const std::wstring one = seq.substr(pos, semi == std::wstring::npos ? std::wstring::npos : semi - pos);
                if (!one.empty()) g_agentDragSeq.push_back(one);
                if (semi == std::wstring::npos) break;
                pos = semi + 1;
            }
            if (!g_agentDragSeq.empty()) {
                const std::wstring first = g_agentDragSeq.front();
                g_agentDragSeq.erase(g_agentDragSeq.begin());
                const size_t b1 = first.find(L'|');
                const size_t b2 = (b1 == std::wstring::npos) ? std::wstring::npos : first.find(L'|', b1 + 1);
                if (b1 != std::wstring::npos && b2 != std::wstring::npos) {
                    g_agentPendingTitle = first.substr(0, b1);
                    g_agentPendingU = static_cast<float>(_wtof(first.substr(b1 + 1, b2 - b1 - 1).c_str()));
                    g_agentPendingV = static_cast<float>(_wtof(first.substr(b2 + 1).c_str()));
                    g_agentEnabled = true;
                }
            }
        }
        // 边界测试断言行：[state] cards/free/user/model/grabM/grabU/moving/plan
        if (const std::wstring v = valueOf(L"--state-log="); !v.empty()) {
            g_testStateLogMs = _wtoi(v.c_str());
            if (g_testStateLogMs < 50) g_testStateLogMs = 50;
        }
        // 验收参数：启动即打开对话输入框（并可选预填文字），用于真机截图取证
        if (const std::wstring v = valueOf(L"--chat-text="); !v.empty()) {
            g_chatBootText = v;
        }
        // 验收：--chat-attach=<路径>，可重复，启动即把图片/视频挂进输入框
        {
            const std::wstring key = L"--chat-attach=";
            const wchar_t* p = cl;
            while ((p = wcsstr(p, key.c_str())) != nullptr) {
                p += key.size();
                std::wstring s = p;
                if (!s.empty() && s[0] == L'"') {
                    s.erase(0, 1);
                    const size_t e = s.find(L'"');
                    if (e != std::wstring::npos) s.resize(e);
                } else {
                    const size_t e = s.find(L' ');
                    if (e != std::wstring::npos) s.resize(e);
                }
                if (!s.empty()) g_chatBootAttach.push_back(s);
                p += s.size();
            }
            if (!g_chatBootAttach.empty()) g_chatBootOpen = true;
        }
        if (const std::wstring v = valueOf(L"--shot-at="); !v.empty()) {
            g_bootShotAtMs = _wtoi(v.c_str());
        }
        if (const std::wstring v = valueOf(L"--takeover-at="); !v.empty()) {
            g_testTakeoverAtMs = _wtoi(v.c_str());
        }
        if (const std::wstring v = valueOf(L"--chat-enter-at="); !v.empty()) {
            g_testEnterAtMs = _wtoi(v.c_str());
        }
        if (const std::wstring v = valueOf(L"--chat-paste-at="); !v.empty()) {
            g_testPasteAtMs = _wtoi(v.c_str());
        }
        if (const std::wstring v = valueOf(L"--settings-tab="); !v.empty()) {
            g_bootSettingsTab = _wtoi(v.c_str());
        }
        if (wcsstr(GetCommandLineW(), L"--chat")) { g_chatBootOpen = true; }
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    g_selfTest = wcsstr(GetCommandLineW(), L"--entity-selftest") != nullptr;
    g_wallpaperMode = wcsstr(GetCommandLineW(), L"--wallpaper") != nullptr;
    g_wallpaperProgman = wcsstr(GetCommandLineW(), L"--wallpaper-progman") != nullptr;
    g_deskMode = wcsstr(GetCommandLineW(), L"--desk") != nullptr;
    // --desk 自己就是“墙纸层 + 挂 Progman”，不再借道 --wallpaper/--wallpaper-progman 两个标志位
    // （它们仍保留给纯探针路径），避免“--desk 其实是 progman 变体”这种耦合。
    g_furnaceMode = wcsstr(GetCommandLineW(), L"--furnace") != nullptr;
    g_startTick = GetTickCount64();
    // 看门狗子进程（--desk-watchdog=<主进程 pid>）：只等服务、只还原窗口，
    // 绝不建窗、不进渲染、不碰输入 —— 所以必须在这里就分流，早于任何窗口/渲染初始化。
    if (const wchar_t* wdArg = wcsstr(GetCommandLineW(), L"--desk-watchdog=")) {
        wdArg += wcslen(L"--desk-watchdog=");
        const DWORD watchPid = static_cast<DWORD>(_wtoi(wdArg));
        if (watchPid) return RunDeskWatchdog(watchPid);
    }
    if (g_deskMode) {
        // 上一次实例被强杀/崩溃（看门狗没来得及跑）留下的隐形贴片：启动时照单还原，先于建窗。
        // 用命名互斥体保证"同一 profile 同时只有一个 desk 实例"，否则会把正在运行的实例的窗口掀开。
        wchar_t profMut[64] = {};
        GetEnvironmentVariableW(L"PAPERSPACE_PROFILE", profMut, 64);
        static const std::wstring s_deskMutexName =
            std::wstring(L"Local\\PaperSpace.DeskSingle_") + (profMut[0] ? profMut : L"default");
        static HANDLE s_deskMutex = CreateMutexW(nullptr, FALSE, s_deskMutexName.c_str());
        const bool another = (GetLastError() == ERROR_ALREADY_EXISTS);
        if (another) {
            Logf(L"[desk] another instance holds %ls -> skip startup restore", s_deskMutexName.c_str());
        } else if (DeskRestoreFromState(L"startup")) {
            Logf(L"[desk] startup restore done (previous instance left concealed windows)");
        }
    }
    if (const wchar_t* rt = wcsstr(GetCommandLineW(), L"--ray-test=")) {
        rt += wcslen(L"--ray-test=");
        std::wstring s;
        while (*rt && *rt != L' ' && *rt != L'"') s.push_back(*rt++);
        g_rayTest = s;
    }
    // 上一次射线模式异常退出（系统光标被换空白）时，启动先恢复鼠标指针方案
    if (GetFileAttributesW(CursorBlankFlagPath().c_str()) != INVALID_FILE_ATTRIBUTES) {
        SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0);
        DeleteFileW(CursorBlankFlagPath().c_str());
        Logf(L"[ray] stale blank-cursor flag found at startup -> system cursors restored");
    }
    // 上次异常退出（强杀/崩溃）遗留的临时置顶窗口恢复原层级；用户设置自动加载
    RecoverStaleTopmostAtStartup();
    LoadUserSettings(g_settings);
    ps::SetOnlyCurrentDesktop(g_settings.onlyCurrentDesktop);
    g_firstPerson = g_settings.firstPerson;
    if (g_deskMode && g_firstPerson) {
        // --desk 强制第三人称总览：第一人称会站在卡片中间，桌面只剩两三张卡（用户感知=场景没渲染了）
        g_firstPerson = false;
        g_settings.firstPerson = false;
        Logf(L"[desk] force third-person overview (first-person unavailable in --desk)");
    }
    Logf(L"[settings] loaded hints=%d crosshair=%d beam=%d hoverBorder=%d firstPerson=%d sens=%.2f touchMode=%d speed=%.1f fixTopmost=%d keepTray=%d shotMode=%d exitKey=%ls shotKey=%ls confineKey=%ls enterKey=%ls resetKey=%ls viewKey=%ls",
         g_settings.showHint ? 1 : 0, g_settings.showCrosshair ? 1 : 0, g_settings.showRayBeam ? 1 : 0,
         g_settings.showHoverBorder ? 1 : 0, g_settings.firstPerson ? 1 : 0, g_settings.mouseSensDeg, g_settings.touchMode,
         g_settings.moveSpeed, g_settings.fixStrayTopmostOnDesktop ? 1 : 0, g_settings.keepInTray ? 1 : 0,
         g_settings.screenshotMode, ps::FormatBinding(g_settings.exitKey).c_str(),
         ps::FormatBinding(g_settings.screenshotKey).c_str(), ps::FormatBinding(g_settings.confineKey).c_str(),
         ps::FormatBinding(g_settings.enterCardKey).c_str(), ps::FormatBinding(g_settings.resetLayoutKey).c_str(),
         ps::FormatBinding(g_settings.toggleViewKey).c_str());
    Logf(L"[settings] sceneToggleKey=%ls (接管场景/桌面墙)", ps::FormatBinding(g_settings.sceneToggleKey).c_str());

    // 模型适配器：先只上空的（Submit 丢弃 / Poll 恒空），把接口形状冻住。
    // 换 Ollama / DeepSeek 时只换这一行的实现类，ModelPump 与统计口径不动。
    if (!g_modelAdapter) {
        g_modelAdapter = std::make_unique<ps::NullModelAdapter>();
        g_modelRatesT0 = AgentNow();
        g_modelStatsPrev = g_modelAdapter->S();
        Logf(L"[model] adapter=%ls ready (schema=%zu bytes, 空实现: Submit 丢弃 / Poll 恒空)",
             g_modelAdapter->Name(), strlen(ps::kIntentSchemaJson));
    }
    g_forceRedCard = wcsstr(GetCommandLineW(), L"--selfcheck-red-card") != nullptr;
    g_standalone = wcsstr(GetCommandLineW(), L"--selfcheck-standalone") != nullptr;
    if (const wchar_t* sp = wcsstr(GetCommandLineW(), L"--selfcheck-stall-ms=")) {
        g_testStallMs = _wtoi(sp + wcslen(L"--selfcheck-stall-ms="));
    }
    if (wcsstr(GetCommandLineW(), L"--console")) InitConsole();

    // 单实例：两个实例互抓对方 4K 全屏壳会形成递归镜像 + 双份 WGC 会话白烧 GPU
    // 例外：--profile=xxx 的实例是隔离出来的 dev 实例（不同端口/不同 ini/不同日志目录），
    // 它必须能和正在用的那份同时跑，所以互斥名带上 profile。
    HANDLE instMutex = nullptr;
    if (!g_standalone) {
        std::wstring mutexName = L"Local\\PaperSpace.SingleInstance";
        wchar_t profileEnv[64] = {};
        if (GetEnvironmentVariableW(L"PAPERSPACE_PROFILE", profileEnv, 64) > 0 && profileEnv[0]) {
            mutexName += L".";
            mutexName += profileEnv;
        }
        instMutex = CreateMutexW(nullptr, TRUE, mutexName.c_str());
        if (instMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            // 不是静默退出：找到已在跑的实例，让它把 3D 壳叫回前台（可能它正躲在“桌面逻辑”里壳隐藏）
            HWND existing = FindWindowW(kClassName, nullptr);
            const BOOL posted = existing ? PostMessageW(existing, kMsgShowShell, 0, 0) : FALSE;
            Logf(L"[init] another PaperSpace instance is running (hwnd=%p posted=%d) -> ask it to re-show shell, exit this one",
                 existing, posted ? 1 : 0);
            return 0;
        }
    }

    winrt::init_apartment(winrt::apartment_type::multi_threaded);

    POINT origin{0, 0};
    HMONITOR mon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    const RECT rc = mi.rcMonitor;
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClassName;
    if (!RegisterClassExW(&wc)) {
        LogHr(L"RegisterClassExW", HRESULT_FROM_WIN32(GetLastError()));
        return 1;
    }

    // WS_EX_TOOLWINDOW：壳是全屏不透明窗口，Chromium（Edge/元宝等）的 Native Window Occlusion
    // 会枚举它上面的窗口来判遮挡；tool 浮窗在它的过滤名单里（"floating windows / WS_EX_TOOLBAR"），
    // 被跳过 → 被壳盖住的浏览器窗口不会判 occluded → 视频/渲染照常出帧，WGC 才能抓到刷新后的画面。
    // 副作用：壳不出现在任务栏和 Alt-Tab（对这种 3D 壳反而正好）。
    g_shell = CreateWindowExW(WS_EX_TOOLWINDOW, kClassName, L"PaperSpace Shell", WS_POPUP | WS_VISIBLE,
                              rc.left, rc.top, w, h, nullptr, nullptr, hInst, nullptr);
    if (!g_shell) {
        LogHr(L"CreateWindowExW", HRESULT_FROM_WIN32(GetLastError()));
        return 1;
    }

    // --wallpaper：可行性探针。把壳挂到桌面背后的 WorkerW 上（Wallpaper Engine 同一手法），
    // 壳从"全屏置顶"变成"桌面墙纸"：真实窗口、右键菜单、对话框、输入法全在壳前面、全部原生，
    // 再不需要 owner 链/菜单 skip/亮卡这一整套补丁。代价：视角不能飞（飞行态仍需镜像）。
    if (g_wallpaperMode || g_deskMode) {
        if (!AttachShellToWallpaper(g_shell, rc, w, h, g_wallpaperProgman || g_deskMode)) {
            Logf(L"[wallpaper] attach failed (falling back to normal topmost shell)");
        }
    }

    if (g_deskMode) DeskLaunchWatchdog();   // 拉独立看门狗子进程：主进程被强杀/壳被销毁后负责还原贴片与重建墙

    if (!g_renderer.Init(g_shell, static_cast<UINT>(w), static_cast<UINT>(h))) {
        MessageBoxW(g_shell, L"Renderer init failed, see paperspace.log", L"PaperSpace", MB_ICONERROR);
        return 2;
    }
    // 壳不接收文本输入：解绑输入法上下文，中文输入法（微软拼音等）不会再弹 V 模式候选框/吞按键
    ImmAssociateContext(g_shell, nullptr);

    AddTrayIcon();
    if (g_standalone) {
        g_shellShown = false;
        ShowWindow(g_shell, SW_HIDE);
        LogModeSwitch(L"init", L"hidden", L"selfcheck_standalone");
        LogShellHidden(L"selfcheck_standalone");
    } else {
        LogModeSwitch(L"init", L"3D", L"startup_visible");
    }
    g_renderer.SelfCheckCardPipeline(L"startup", -1, nullptr, g_forceRedCard);

    CapturePool pool;
    if (!pool.Init(g_renderer.Device(), g_renderer.Context())) {
        MessageBoxW(g_shell, L"CapturePool init failed, see paperspace.log", L"PaperSpace", MB_ICONERROR);
        return 3;
    }

    WindowWatcher watcher(g_shell);
    // 先铺开浏览器窗口，再第一次枚举：卡片拿到的就是平铺后的矩形与真实 Z 序
    AutoTileBrowsersIfEnabled(L"startup");
    std::vector<WindowInfo> windows = watcher.Snapshot();
    MarkConcealed(windows);
    g_scene.Sync(windows);
    pool.Sync(windows);
    for (const auto& c : g_scene.Cards()) {
        Logf(L"[card] slot=%d hwnd=%p kind=%s \"%s\"", c.slot, c.hwnd, WindowKindName(c.kind), c.title.c_str());
    }
    Logf(L"[scene] flat wall at z=2.40 m, 5 cols, card %.1f x %.1f cm, colPitch 64.0 cm, rowPitch %.2f cm, %zu cards",
         SceneGraph::CardWidthM() * 100.0f, SceneGraph::CardHeightM() * 100.0f,
         SceneGraph::SlotPitchY() * 100.0f, g_scene.Cards().size());

    // 接管键：重启后按用户键位注册（RegisterHotKey 会把这个组合从系统那里截走，不会再漏出 Alt+Space 的系统菜单）
    RegisterSceneToggleHotkey();
    if (!(g_wallpaperMode || g_deskMode) && wcsstr(GetCommandLineW(), L"--no-front") == nullptr) BringShellFront();
    if (!g_selfTest && !g_deskMode) g_input.Capture(g_shell);
    else if (g_deskMode) Logf(L"[desk] cursor left FREE at startup (sceneToggle=%ls = 接管墙；ESC = 交还)",
                              ps::FormatBinding(g_settings.sceneToggleKey).c_str());
    if (g_deskMode) {
        // 桌面模式下没有任何窗口/托盘提示能告诉用户"按哪颗键"，直接把这行话摆到墙上
        SayBubble(L"桌面墙：按 " + ps::FormatBinding(g_settings.sceneToggleKey) +
                  L" 接管（转头/点卡），设置→键位可改绑", 6000);
    }

    if (!g_entityBridge.Start(g_bridgePort)) {
        Logf(L"[entity] bridge start failed on 127.0.0.1:%u (continuing without HTTP control)", g_bridgePort);
    } else {
        Logf(L"[entity] bridge listening on 127.0.0.1:%u; POST /entity/move|aim|owner, GET /entity/state", g_bridgePort);
        // 真实场景观测端点：GET /debug/enum-trace 返回最近 200 条窗口枚举决策
        g_entityBridge.SetEnumTraceProvider([&watcher]() { return watcher.TraceJson(); });
    }
    if (!g_touchWs.Start(g_wsPort)) {
        Logf(L"[touch-ws] bridge start failed on 127.0.0.1:%u (continuing without WS touch)", g_wsPort);
    } else {
        Logf(L"[touch-ws] listening on ws://127.0.0.1:%u/ws (S1: single-finger down/move/up + mode)", g_touchWs.Port());
    }
    if (g_selfTest) {
        // 自动验收模式：固定初始相机、忽略真实键鼠；实体本地青色，指向 0 号卡并移到它前方
        g_entity.owner = EntityOwner::Local;
        Card* c = g_scene.At(0);
        if (c) {
            SetModelTarget(c, 0.0f, 0.0f);
            const XMFLOAT3 t{Clampf(c->center.x + 0.18f, -1.08f, 1.08f), Clampf(c->center.y - 0.04f, -0.35f, 0.95f), c->center.z - 0.45f};
            EntityStartMove(t, 0.45f);
        }
        Logf(L"[entity] selftest mode: fixed camera, local cyan, aiming card 0 via interactor Pick");
    }
    PublishEntityState();

    Logf(L"Shell up: %dx%d at (%d,%d). ESC=quit  Ctrl+Alt+Space=toggle  V=view  R=reset", w, h, rc.left, rc.top);

    Player pl;
    PublishTouchState(pl, w, h);   // 首帧之前 /touch/state 就有合法的 scene 快照
    g_rubik.Init();
    float viewTanHalfX = kBaseTanHalfX;

    // ---------------- 自检 B：主循环心跳 + 独立看门狗 ----------------
    g_lastHeartbeatMs = GetTickCount64();
    std::thread watchdog([&]() {
        bool reported = false;
        while (!g_watchdogStop.load()) {
            Sleep(250);
            if (g_watchdogStop.load()) break;
            const ULONGLONG last = g_lastHeartbeatMs.load();
            const ULONGLONG now = GetTickCount64();
            if (last != 0 && now > last + 2000) {
                if (!reported) {
                    reported = true;
                    const uint32_t fr = g_frameNo.load();
                    const int ph = g_loopPhase.load();
                    const wchar_t* phase = LoopPhaseName(ph);
                    Logf(L"[selfcheck] LOOP_STALL{frame=%u, elapsed_ms=%llu, phase=%ls, last_logs_below=1}",
                         fr, static_cast<unsigned long long>(now - last), phase);
                    wchar_t exePath[MAX_PATH] = {};
                    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
                    std::wstring base(exePath);
                    const auto slash = base.find_last_of(L'\\');
                    if (slash != std::wstring::npos) base.resize(slash + 1);
                    const std::wstring dir = base + L"logs\\";
                    CreateDirectoryW(dir.c_str(), nullptr);
                    SYSTEMTIME st{};
                    GetLocalTime(&st);
                    wchar_t fn[96] = {};
                    swprintf_s(fn, L"watchdog_%04u%02u%02u_%02u%02u%02u.log",
                               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
                    const std::wstring path = dir + fn;
                    FILE* f = nullptr;
                    if (_wfopen_s(&f, path.c_str(), L"w, ccs=UTF-8") == 0 && f) {
                        fwprintf(f, L"LOOP_STALL frame=%u elapsed_ms=%llu phase=%ls hwnd=%p\n",
                                 fr, static_cast<unsigned long long>(now - last), phase, g_shell);
                        fwprintf(f, L"recent_logs:\n%ls\n", RecentLogLines().c_str());
                        fclose(f);
                        Logf(L"[selfcheck] LOOP_STALL_DUMP{path=%ls}", path.c_str());
                    }
                    if (g_shell) SetWindowTextW(g_shell, L"PaperSpace Shell - LOOP_STALL");
                }
            } else {
                reported = false;
            }
        }
    });

    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    auto nowTicks = [&]() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return static_cast<int64_t>(t.QuadPart); };
    int64_t lastFrame = nowTicks();
    int64_t lastSnapshot = lastFrame;
    int64_t lastBirthPin = lastFrame;
    int64_t lastDesktopGuard = lastFrame;
    int64_t lastStats = lastFrame;
    int64_t lastCamLog = lastFrame;

    std::unordered_set<HWND> selfCheckSeen;
    for (const auto& c : g_scene.Cards()) selfCheckSeen.insert(c.hwnd);

    while (g_running) {
        g_loopPhase.store(1);   // input
        g_lastHeartbeatMs.store(GetTickCount64());
        const uint32_t frameNo = ++g_frameNo;
        if (g_testStallMs > 0 && frameNo == 3) {
            Logf(L"[selfcheck] STALL_INJECT_BEGIN{frame=%u, ms=%d}", frameNo, g_testStallMs);
            Sleep(static_cast<DWORD>(g_testStallMs));
            Logf(L"[selfcheck] STALL_INJECT_END{frame=%u}", frameNo);
        }
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                g_running = false;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!g_running) break;

        const int64_t now = nowTicks();
        float dt = static_cast<float>(now - lastFrame) / static_cast<float>(freq.QuadPart);
        lastFrame = now;
        if (dt > 0.05f) dt = 0.05f;
        if (dt < 0.0f) dt = 0.0f;

        // 虚拟桌面：壳既不跟随用户，也不是"处处都在"。
        // ① 旧做法（每 1.5 s 把壳搬到"当前桌面"）已删——那会让墙跟着用户走，人永远在场景里，
        //    表现就是"切不出去 / 在场景里反复切"。
        // ② 光删掉还不够：壳是 WS_EX_TOOLWINDOW 浮窗，天生不属于任何虚拟桌面
        //    （GetWindowDesktopId 返回 0x8002802B TYPE_E_ELEMENTNOTFOUND），系统不会在切桌面时 cloak 它，
        //    结果墙在每一张桌面上都看得见。所以启动时给壳钉一次"出生桌面"，之后固定不动。
        // --wallpaper / --desk 把壳挂在 WorkerW（墙纸层），不参与虚拟桌面语义，跳过。
        if (!g_birthDesktopPinned && g_shell && !g_wallpaperMode && !g_deskMode &&
            g_birthDesktopTries < 30 && now - lastBirthPin >= freq.QuadPart) {
            lastBirthPin = now;
            g_birthDesktopTries++;
            GUID cur{};
            if (ps::GetCurrentDesktopId(&cur)) {
                g_birthDesktop = cur;
                g_birthDesktopPinned = ps::PinWindowToDesktop(g_shell, cur);
                Logf(L"[vdesk] shell birth desktop resolved (try=%d) pinned=%d",
                     g_birthDesktopTries, g_birthDesktopPinned ? 1 : 0);
            } else if (g_birthDesktopTries == 1 || g_birthDesktopTries == 30) {
                Logf(L"[vdesk] cannot resolve birth desktop yet (try=%d) — shell stays desktop-less, "
                     L"it will be visible on every virtual desktop", g_birthDesktopTries);
            }
        }

        // ③ 桌面守卫：每一张"别的虚拟桌面"上都不该看见墙。
        //    公开 API 无法让 tool window 获得桌面归属（MoveWindowToDesktop 返回 S_OK 但 deskId 仍是
        //    0x8002802B），系统也不会 cloak 它，所以只能自己判：当前桌面 ≠ 出生桌面 → 收起壳。
        //    判据是 GetCurrentDesktopId（枚举本桌面上任一可归属窗口反推）；空桌面判不出来时不动，
        //    宁可多显示一帧也不要在用户桌面上闪一下。
        //    设置页「窗口与桌面」可关掉自动收（autoHideWallOffBirthDesktop），手动键仍可用。
        if (g_birthDesktopPinned && g_shell && !g_wallpaperMode && !g_deskMode &&
            now - lastDesktopGuard >= freq.QuadPart * 3 / 5) {
            lastDesktopGuard = now;
            GUID cur{};
            if (ps::GetCurrentDesktopId(&cur)) {
                const bool off = memcmp(&cur, &g_birthDesktop, sizeof(GUID)) != 0;
                if (off != g_offBirthDesktop) {
                    g_offBirthDesktop = off;
                    if (off) {
                        if (!g_settings.autoHideWallOffBirthDesktop) {
                            Logf(L"[vdesk] user left birth desktop (auto hide disabled -> keep shell)");
                        } else {
                            // 壳也可能是"点了卡、激活真窗口"时藏起来的（g_appActive）：那种情况下用户
                            // 只是去操作了一下窗口，切回出生桌面时墙应当自己回来。手动收起（hideWall 键）不算。
                            g_shellWantShown = g_shellShown || (g_appActive && !g_manualHideWall);
                            Logf(L"[vdesk] user left birth desktop -> hide shell (was shown=%d)",
                                 g_shellWantShown ? 1 : 0);
                            if (g_shellShown) EnterDesktopLogic(L"left_birth_desktop");
                        }
                    } else {
                        Logf(L"[vdesk] user back on birth desktop -> restore shell (want=%d)",
                             g_shellWantShown ? 1 : 0);
                        if (g_shellWantShown && !g_shellShown && !g_manualHideWall) ToggleShell();
                    }
                }
            }
        }

        if (now - lastSnapshot >= freq.QuadPart / 8) {
            g_loopPhase.store(2);   // snapshot
            lastSnapshot = now;
            windows = watcher.Snapshot();
            // 无 owner 系统浮层（Win+V 剪贴板等）挂到当前正在交互的卡：射线目标 > 3D 悬停卡 > 前台窗口
            HWND activeAnchor = nullptr;
            if (g_mode == InputMode::RayPointer && g_rayTarget && IsWindow(g_rayTarget)) {
                activeAnchor = g_rayTarget;
            } else {
                const int uh = g_interactor.State(InputSource::User).hover;
                if (Card* hc = g_scene.At(uh); hc && !hc->isPopup) activeAnchor = hc->hwnd;
                if (!activeAnchor) {
                    const HWND fg = GetForegroundWindow();
                    if (fg && fg != g_shell) activeAnchor = fg;
                }
            }
            // 「重新加载场景窗口」：本拍强补——把场景里还没有的窗口当拍补成卡（不等 2 快照防抖），
            // 已有卡（含用户自己摆好位置的）位置一律不动、不重排、不重置布局。
            const bool forceReload = g_reloadSceneKey;
            g_reloadSceneKey = false;
            const size_t addedCards = g_scene.Sync(windows, activeAnchor, forceReload);
            if (forceReload) {
                Logf(L"[scene] reload done: cards=%zu added=%zu (existing positions untouched)",
                     g_scene.Cards().size(), addedCards);
                SayBubble(L"新窗口已加载：场景共 " + std::to_wstring(g_scene.Cards().size()) + L" 张卡，本次新补 " +
                              std::to_wstring(addedCards) + L" 张（已摆好的位置没动）",
                          3600);
            }
            // 右键菜单不画进场景（真菜单在壳上面本来就看得见，复制一份只会让人问"哪个能点"）。
            // 改成用已有元素表达关系：把"菜单属于的那张卡"亮一圈 + 说一句。
            const HWND menuOwner = watcher.MenuOwnerRoot();
            if (menuOwner && menuOwner != g_lastMenuOwner) {
                if (Card* mc = g_scene.Find(menuOwner)) {
                    mc->menuGlowUntil = AgentNow() + 2200;
                    SayBubble(L"菜单属于这张卡", 2200);
                    Logf(L"[menu] glow card hwnd=%p \"%s\"", mc->hwnd, mc->title.substr(0, 24).c_str());
                } else {
                    Logf(L"[menu] owner not on wall hwnd=%p (no card to glow)", menuOwner);
                }
            }
            g_lastMenuOwner = menuOwner;
            // 自检 A：新卡首帧走同一渲染管线读回（启动时已测过初始卡）
            for (size_t ci = 0; ci < g_scene.Cards().size(); ++ci) {
                const Card& c = g_scene.Cards()[ci];
                if (selfCheckSeen.insert(c.hwnd).second) {
                    g_renderer.SelfCheckCardPipeline(L"newcard", static_cast<int>(ci), c.hwnd, g_forceRedCard);
                }
            }
            MarkConcealed(windows);
            pool.Sync(windows);
            DeskConcealTick(windows);   // --desk：把场景里的真窗口盖成隐形贴片（点卡才揭开）
            // 灰卡标题纹理缓存：卡片消失就释放对应纹理
            for (auto it = g_greyLabels.begin(); it != g_greyLabels.end();) {
                if (!g_scene.Find(it->first)) it = g_greyLabels.erase(it);
                else ++it;
            }
        }
        pool.Tick();   // resize 去抖：尺寸稳定 300ms 才 Recreate 帧池
        if (now - lastStats >= freq.QuadPart * 3) {
            lastStats = now;
            pool.LogStats();
        }

        g_rubik.Update(dt);

        // ---------------- 模型实体：排空控制命令 → 移动/意图更新 ----------------
        // 即使壳隐藏（桌面逻辑）也照常处理，这样外部控制端随时可查询/排队动作。
        {
            EntityCommand ecmd;
            while (g_entityBridge.PopCommand(ecmd)) ApplyEntityCommand(ecmd);
            UpdateEntity(dt);
        }
        auto currentFrameContext = [&]() {
            const Camera c0 = MakeCamera(pl);
            XMFLOAT3 f0{};
            XMStoreFloat3(&f0, LookDir(c0.yaw, c0.pitch));
            return MakeFrameContext(pl, c0, f0, viewTanHalfX, w, h);
        };

        // 「回到场景」「重新加载场景窗口」两键的兜底读键：RegisterHotKey 装不上时（绑成单键/组合被别的程序占着）
        // 在这里逐帧读键态，边沿触发。位置在"壳隐藏"分支之前 —— 桌面逻辑下壳是隐藏的，这两颗键照样得能按。
        if (!g_selfTest && !g_chat.open && g_mode != InputMode::RayPointer && g_mode != InputMode::CardPointer) {
            static bool prevEnterSceneKey = false, prevReloadSceneKey = false, prevHideWallKey = false;
            if (!g_hotEnterSceneOk) {
                const bool now = KeyHeldExactAsync(g_settings.enterSceneKey);
                if (now && !prevEnterSceneKey) EnterSceneFromDesktop(L"key-poll");
                prevEnterSceneKey = now;
            }
            if (!g_hotReloadSceneOk) {
                const bool now = KeyHeldExactAsync(g_settings.reloadSceneKey);
                if (now && !prevReloadSceneKey) RequestSceneReload(L"key-poll");
                prevReloadSceneKey = now;
            }
            if (!g_hotHideWallOk) {
                const bool now = KeyHeldExactAsync(g_settings.hideWallKey);
                if (now && !prevHideWallKey) ToggleHideWall();
                prevHideWallKey = now;
            }
        }

        if (!g_shellShown) {
            // 壳隐藏也运行模型交互：用户输入源 invalid（取消用户拖动），模型仍走同一 Pick/闸门。
            FrameContext fch = currentFrameContext();
            g_interactor.BeginFrame(fch);
            GuardTick(false);
            EntityAgentSubmit(false);
            EntityAgentStep();
            PointerSample uoff;
            uoff.source = InputSource::User;
            uoff.valid = false;
            g_interactor.Submit(uoff, g_scene);
            g_interactor.Submit(MakeModelSample(), g_scene);
            g_interactor.EndFrame(g_scene, dt);
            SyncEntityFromInteractor();
            PublishEntityState();
            PublishTouchState(pl, w, h);   // 壳隐藏期间 /touch/state 仍返回真实快照
            {
                // 壳隐藏（桌面逻辑 / --desk / 自检）时没有可操作的卡片墙：排空并丢弃，避免恢复后执行陈旧手势。
                TouchCommand stale;
                int dropped = 0;
                while (g_entityBridge.PopTouchCommand(stale)) ++dropped;
                if (dropped > 0) Logf(L"[touch] dropped %d queued command(s) while shell hidden", dropped);
                TouchWsDiscardPending(L"shell hidden");
            }
            if (const int mc = g_interactor.TakeClick(InputSource::Model); mc >= 0) {
                Logf(L"[click] src=model card=%d (shell hidden; click logged only)", mc);
            }
            // 桌面逻辑状态（壳隐藏，系统鼠标可用）：
            //   · 刚点了真实窗口（g_appActive）：按 ESC = 退出十字键逻辑 → 普通桌面逻辑，不退出程序
            //   · 普通桌面逻辑：再按一次 ESC = 退出程序；Ctrl+Alt+Space 回 3D
            const bool esc = KeyDown(VK_ESCAPE);
            if (g_appActive) {
                if (esc && !g_prevEscInApp) {
                    g_prevEscInApp = true;
                    ReturnTo3DFromActivatedWindow();
                    g_prevEscInApp = KeyDown(VK_ESCAPE);
                } else {
                    g_prevEscInApp = esc;
                }
            } else {
                if (esc && !g_prevEscDesktop) {
                    g_prevEscDesktop = true;
                    Logf(L"[exit] ESC in desktop logic -> quit program");
                    g_running = false;
                    break;
                }
                g_prevEscDesktop = esc;
            }
            g_wheelAccum = 0;
            g_enterKey = false;
            g_resetKey = false;
            g_toggleView = false;
            g_prevLButton = true;
            Sleep(16);
            continue;
        }

        // 截图键（默认 F12，可改绑组合键）：默认截 PaperSpace 场景画面；
        // 全屏桌面 / 目标窗口只按设置里的显式选择走（screenshot_mode = 3 / 2）
        bool wantSceneShot = false;
        bool wantFullShot = false;
        // 验收：--shot-at=<ms> 启动后自动截一次场景图（不用抢前台、不受窗口叠放影响）
        if (g_bootShotAtMs > 0 && AgentNow() - g_startTick >= g_bootShotAtMs) {
            g_bootShotAtMs = 0;
            wantSceneShot = true;
            Logf(L"[shot] boot auto scene shot");
        }
        {
            const bool shotKey = ScreenshotKeyHeldAsync();
            const bool shotEdge = shotKey && !g_prevScreenshotKey;
            g_prevScreenshotKey = shotKey;
            bool shotTriggered = false;
            if (g_mode == InputMode::RayPointer) {
                shotTriggered = g_rayShot.exchange(false) || shotEdge;
            } else if (g_mode == InputMode::Scene) {
                shotTriggered = shotEdge;
            }
            if (shotTriggered && !g_selfTest) {
                const int mode = g_settings.screenshotMode;
                if (mode == 2) {
                    if (g_mode == InputMode::RayPointer && g_rayTarget && IsWindow(g_rayTarget)) {
                        std::vector<BYTE> bgra;
                        UINT sw = 0, sh = 0;
                        if (pool.CaptureLatestBgra(g_rayTarget, bgra, sw, sh)) {
                            wchar_t title[256]{};
                            GetWindowTextW(g_rayTarget, title, 256);
                            SaveScreenshot(g_shell, L"window_" + SafeFilenamePart(title), bgra, sw, sh);
                        } else {
                            Logf(L"[shot] window capture failed hwnd=%p", g_rayTarget);
                        }
                    } else {
                        Logf(L"[shot] screenshot mode=target_window without ray target -> fallback scene");
                        wantSceneShot = true;
                    }
                } else if (mode == 3) {
                    wantFullShot = true;
                } else {
                    wantSceneShot = true;
                }
            }
        }

        ChatTick();
        if (g_bootSettingsTab >= 0 && g_mode == InputMode::Scene && g_shellShown) {
            const int tab = g_bootSettingsTab;
            g_bootSettingsTab = -1;
            EnterSettings(L"--settings-tab");
            g_settingsTab = tab;
            RebuildSettingsSrv();
        }
        // --desk 未"接管"时不跑 3D 操控轮询：Poll 会把系统光标拉回屏幕中心（用户感知=鼠标被墙抢走）。
        // 这时候墙只是一张活的桌面画，鼠标键盘全归用户；接管键一按才有准星。
        // 接管/交还键（默认 Ctrl+Alt+Space，设置页「接管场景」可改绑）：带修饰键的组合走 RegisterHotKey
        // （系统先吃掉，不会漏给 Alt+Space 弹任务切换）；只有绑成单键时才在这里逐帧读键态兜底。
        if (g_settings.sceneToggleKey.mods == 0 && g_mode == InputMode::Scene && !g_selfTest && !g_chat.open && g_shellShown) {
            static bool prevSceneToggle = false;
            const bool toggleNow = KeyHeldExactAsync(g_settings.sceneToggleKey);
            if (toggleNow && !prevSceneToggle) {
                if (g_deskMode) DeskArmToggle();
                else ToggleShell();
            }
            prevSceneToggle = toggleNow;
        }
        const bool deskPassive = g_deskMode && !g_deskArmed;
        float mdx = 0.0f, mdy = 0.0f;
        if (g_mode == InputMode::Scene && !g_selfTest && !g_chat.open && !deskPassive) {
        // --desk 接管态：ESC = 交还鼠标（不是进设置、不是退出），因为墙纸态壳抢不到前台、设置页也用不了键盘。
        if (g_deskMode) {
            static bool prevEscArmed = false;
            const bool escNow = KeyDown(VK_ESCAPE);
            if (escNow && !prevEscArmed) { prevEscArmed = true; DeskArmToggle(); }
            else if (!escNow) prevEscArmed = false;
        }
        // 3D 场景快捷操作（默认 Enter 进入选中窗口 / R 重置布局 / V 切换视角），均可在设置里改绑
        {
            static bool prevEnter = false, prevReset = false, prevView = false;
            const bool enterNow = KeyHeldExactAsync(g_settings.enterCardKey);
            const bool resetNow = KeyHeldExactAsync(g_settings.resetLayoutKey);
            const bool viewNow = KeyHeldExactAsync(g_settings.toggleViewKey);
            if (enterNow && !prevEnter) g_enterKey = true;
            if (resetNow && !prevReset) g_resetKey = true;
            if (viewNow && !prevView) g_toggleView = true;
            prevEnter = enterNow; prevReset = resetNow; prevView = viewNow;
        }

        // ---------------- 1. 鼠标转头（操作主体的朝向；拖卡时也保留，可继续调实体前后俯仰）----------------
        g_input.Poll(mdx, mdy);
        pl.yaw   += mdx * g_settings.mouseSensDeg * kDeg;
        pl.pitch -= mdy * g_settings.mouseSensDeg * kDeg;
        pl.pitch = Clampf(pl.pitch, -kPitchLimit, kPitchLimit);
        if (pl.yaw > 3.14159265f * 2.0f) pl.yaw -= 3.14159265f * 2.0f;
        if (pl.yaw < -3.14159265f * 2.0f) pl.yaw += 3.14159265f * 2.0f;

        // ---------------- 2. 移动主体：六方向键位绑定（默认 W/S/A/D + Ctrl 升 / Alt 降），Shift ×3 ----------------
        {
            // 热键本身是 Ctrl+Alt+Space，且 BringShellFront 会轻敲 Alt：
            // 这两个时刻的 Ctrl/Alt 必须屏蔽，否则会误触发上升/下降。
            const bool modsSuppressed = GetTickCount64() <= g_suppressAltUntil;
            const bool ctrlHeld = KeyDown(VK_CONTROL) && !modsSuppressed;
            const bool altHeld  = KeyDown(VK_MENU) && !modsSuppressed;
            const bool shiftHeld = KeyDown(VK_SHIFT);
            const ps::KeyBinding* allBindings[6] = {
                &g_settings.moveForward, &g_settings.moveBack, &g_settings.moveLeft,
                &g_settings.moveRight, &g_settings.moveUp, &g_settings.moveDown};
            // 先看有没有“带修饰键的组合键”正被按下（如 Ctrl+W 前进）；
            // 有的话，占用同一修饰键的纯修饰键动作（如默认 Ctrl 上升）本帧让位，避免同时触发两个方向。
            unsigned activeComboMods = 0;
            for (const ps::KeyBinding* b : allBindings) {
                if (b->vk != 0 && b->mods != 0 &&
                    ps::BindingModsMatch(*b, ctrlHeld, altHeld, shiftHeld) &&
                    KeyDown(static_cast<int>(b->vk))) {
                    activeComboMods |= b->mods;
                }
            }
            auto active = [&](const ps::KeyBinding& b) -> bool {
                if (!ps::BindingModsMatch(b, ctrlHeld, altHeld, shiftHeld)) return false;
                if (b.vk == 0) return (activeComboMods & b.mods) == 0;
                return KeyDown(static_cast<int>(b.vk));
            };
            float mf = (active(g_settings.moveForward) ? 1.0f : 0.0f) -
                       (active(g_settings.moveBack) ? 1.0f : 0.0f);
            float ms = (active(g_settings.moveRight) ? 1.0f : 0.0f) -
                       (active(g_settings.moveLeft) ? 1.0f : 0.0f);
            const float mu = (active(g_settings.moveUp) ? 1.0f : 0.0f) -
                             (active(g_settings.moveDown) ? 1.0f : 0.0f);
            if (mf != 0.0f || ms != 0.0f || mu != 0.0f) {
                const float len = sqrtf(mf * mf + ms * ms);
                if (len > 1.0f) { mf /= len; ms /= len; }
                const float v = g_settings.moveSpeed * (shiftHeld ? kBoostMul : 1.0f) * dt;
                const float sy = sinf(pl.yaw), cy = cosf(pl.yaw);
                pl.pos.x += (sy * mf + cy * ms) * v;
                pl.pos.z += (cy * mf - sy * ms) * v;
                pl.pos.y += mu * v;
            }
        }

        // ---------------- 2b. V 切换第一/第三人称 ----------------
        if (g_toggleView) {
            g_toggleView = false;
            g_firstPerson = !g_firstPerson;
            g_settings.firstPerson = g_firstPerson;
            SaveUserSettings(g_settings);
            Logf(L"[view] -> %s (saved to settings)", g_firstPerson ? L"first-person" : L"third-person");
        }
        }   // end if (g_mode == InputMode::Scene)

        // ---------------- 手机 WS 语义输入：推进按下/抬起沿（真正 Pick/单击由 Interactor 统一处理）----------------
        TouchWsPollFrame();
        // ---------------- /touch/*：排空 HTTP 命令队列（到达顺序），再推进限时摇杆 ----------------
        TouchDrainCommands(pl, viewTanHalfX, w, h);
        TouchApplyMoveTick(pl, dt);

        // ---------------- 设置页输入：系统箭头可见，鼠标点击分类/开关/按钮 ----------------
        if (g_mode == InputMode::Settings && !g_selfTest) {
            if (g_keyCaptureActive) {
                PollKeyCapture();
                g_prevSettingsLButton = KeyDown(VK_LBUTTON);
                g_prevSettingsEsc = KeyDown(VK_ESCAPE);
            } else {
                POINT sp{};
                GetCursorPos(&sp);
                ScreenToClient(g_shell, &sp);
                RECT cr{};
                GetClientRect(g_shell, &cr);
                const int cw = std::max(1, static_cast<int>(cr.right - cr.left));
                const int ch = std::max(1, static_cast<int>(cr.bottom - cr.top));
                int vx = static_cast<int>((sp.x - cr.left) * static_cast<long long>(kSetW) / cw);
                int vy = static_cast<int>((sp.y - cr.top) * static_cast<long long>(kSetH) / ch);
                vx = std::clamp(vx, 0, kSetW - 1);
                vy = std::clamp(vy, 0, kSetH - 1);
                const int hov = SettingsHitAt(vx, vy);
                if (hov != g_settingsHover || g_settingsBuiltHover != g_settingsHover) {
                    g_settingsHover = hov;
                    RebuildSettingsSrv();
                }
                const bool lb = KeyDown(VK_LBUTTON);
                if (lb && !g_prevSettingsLButton && hov >= 0) {
                    Logf(L"[settings] click id=%d virtual=(%d,%d)", hov, vx, vy);
                    ApplySettingsAction(hov);
                }
                g_prevSettingsLButton = lb;
                const bool escNow = KeyDown(VK_ESCAPE);
                if (escNow && !g_prevSettingsEsc) LeaveSettingsToScene();
                g_prevSettingsEsc = escNow;
            }
        }

        if (g_selfTest) {
            // 自动验收：相机/视角/主体固定，忽略真实鼠标键盘和指针模式
            pl = Player{};
            viewTanHalfX = kBaseTanHalfX;
            g_firstPerson = false;
            g_mode = InputMode::Scene;
            g_enterKey = g_resetKey = g_toggleView = false;
            g_wheelAccum = 0;
        }

        // ---------------- 3. 相机（由主体派生）→ 统一交互层（用户 + 模型同一条 Pick） ----------------
        const Camera cam = MakeCamera(pl);
        // 验收钩子：--ray-test=<标题子串> 启动约 3 秒后自动对匹配卡片进入射线指针模式
        if (!g_rayTest.empty() && !g_rayTestDone && GetTickCount64() - g_startTick > 3000) {
            for (Card& c : g_scene.Cards()) {
                if (c.capturable && c.title.find(g_rayTest) != std::wstring::npos) {
                    g_rayTestDone = true;
                    Logf(L"[ray-test] auto-enter card hwnd=%p \"%s\"", c.hwnd, c.title.c_str());
                    EnterRayPointer(&c, cam, viewTanHalfX, w, h);
                    break;
                }
            }
            if (!g_rayTestDone && GetTickCount64() - g_startTick > 20000) g_rayTestDone = true;   // 超时放弃
        }
        XMFLOAT3 fwd3{};
        XMStoreFloat3(&fwd3, LookDir(cam.yaw, cam.pitch));
        const FrameContext frameCtx = MakeFrameContext(pl, cam, fwd3, viewTanHalfX, w, h);
        g_interactor.BeginFrame(frameCtx);

        // S1-05：WS 触摸与鼠标共用同一条用户输入通道。WS 拥有输入时，只把归一化坐标换成
        // 相机射线和 down 沿，后续 Pick/拖动/单击全部由 Interactor::Submit 统一判定。
        const bool wsOwnsUser = g_touchWs.OwnsInput() && g_mode == InputMode::Scene && !g_selfTest;
        PointerSample userSample;
        userSample.source = InputSource::User;
        userSample.valid = (g_mode == InputMode::Scene);
        userSample.origin = cam.pos;
        userSample.dir = fwd3;
        const bool userLmb = (g_mode == InputMode::Scene) && !g_selfTest && KeyDown(VK_LBUTTON);
        if (wsOwnsUser) {
            const float ndcx = 2.0f * g_wsTouch.x - 1.0f;
            const float ndcy = 1.0f - 2.0f * g_wsTouch.y;
            const float tanHalfY = viewTanHalfX * static_cast<float>(h) / static_cast<float>(std::max(1, w));
            const XMMATRIX invRot = XMMatrixRotationX(-cam.pitch) * XMMatrixRotationY(cam.yaw);
            const XMVECTOR dirV = XMVector3Normalize(XMVector3TransformNormal(
                XMVectorSet(ndcx * viewTanHalfX, ndcy * tanHalfY, 1.0f, 0.0f), invRot));
            XMStoreFloat3(&userSample.dir, dirV);
            userSample.lmbDown = g_wsTouch.down;
            userSample.lmbPressed = g_wsTouch.pressed;
            userSample.lmbReleased = g_wsTouch.released;
            userSample.dxPixels = 0.0f;   // 0-1 只做点选；拖动在阶段2按 Interactor 口径再接
            userSample.dyPixels = 0.0f;
        } else {
            userSample.lmbDown = userLmb;
            userSample.lmbPressed = userLmb && !g_prevLButton;
            userSample.lmbReleased = !userLmb && g_prevLButton;
            userSample.dxPixels = mdx;
            userSample.dyPixels = mdy;
        }
        // 顺序即仲裁：用户先写，模型后写且被 CardClaim 闸门拒绝；两套状态互不覆盖。
        // 决策槽接在这一步之前：让位判定 → 产意图 → 推进当前动作，全部在同一渲染帧内完成（16ms 级）。
        if (g_agentEnabled && g_mode == InputMode::Scene) GuardTick(userLmb);
        EntityAgentSubmit(userLmb);
        ModelPump(userLmb);
        ModelStatsTick();
        EntityAgentStep();
        g_interactor.Submit(userSample, g_scene);
        g_interactor.Submit(MakeModelSample(), g_scene);
        g_interactor.EndFrame(g_scene, dt);
        SyncEntityFromInteractor();
        PublishEntityState();
        // 边界测试断言行：每趟都查 claim == Free / Grab.active == false / entity.moving == false
        if (g_testStateLogMs > 0) {
            static int64_t nextStateLog = 0;
            static bool    stateListed = false;
            const int64_t  nowMs = AgentNow();
            if (nowMs >= nextStateLog) {
                nextStateLog = nowMs + g_testStateLogMs;
                int cFree = 0, cUser = 0, cModel = 0;
                const auto& cards = g_scene.Cards();
                for (const Card& cc : cards) {
                    if (cc.claim == CardClaim::Free) ++cFree;
                    else if (cc.claim == CardClaim::User) ++cUser;
                    else ++cModel;
                }
                const ps::Grab& mg = g_interactor.GrabOf(ps::InputSource::Model);
                const ps::Grab& ug = g_interactor.GrabOf(ps::InputSource::User);
                Logf(L"[state] cards=%zu free=%d user=%d model=%d grabM=%d grabU=%d moving=%d plan=%d focus=%d held=%d",
                     cards.size(), cFree, cUser, cModel, mg.active ? 1 : 0, ug.active ? 1 : 0,
                     g_entity.moving ? 1 : 0, g_plan.active ? 1 : 0, g_entity.focusIndex,
                     mg.active ? g_scene.IndexOf(mg.hwnd) : -1);
                if (!stateListed && !cards.empty()) {
                    stateListed = true;
                    for (size_t i = 0; i < cards.size(); ++i)
                        Logf(L"[state] card#%zu claim=%d \"%s\"", i, static_cast<int>(cards[i].claim),
                             cards[i].title.substr(0, 28).c_str());
                }
            }
        }
        const int modelClick = g_interactor.TakeClick(InputSource::Model);
        if (modelClick >= 0) {
            const Card* mc = g_scene.At(modelClick);
            Logf(L"[click] src=model card=%d hwnd=%p（已进入同一 click 判定；卡内注入留给后续 CDP/PostMessage 分流）",
                 modelClick, mc ? mc->hwnd : nullptr);
        }

        PickResult pick = g_interactor.State(InputSource::User).pick;
        Card* hoverCard = g_scene.At(g_interactor.State(InputSource::User).hover);

        if (now - lastCamLog >= freq.QuadPart) {
            lastCamLog = now;
            Logf(L"[cam] player=(%.3f, %.3f, %.3f) cam=(%.3f, %.3f, %.3f) yaw=%.1f pitch=%.1f tanHalfX=%.3f hover=%d%s view=%s",
                 pl.pos.x, pl.pos.y, pl.pos.z, cam.pos.x, cam.pos.y, cam.pos.z, pl.yaw / kDeg, pl.pitch / kDeg,
                 viewTanHalfX, hoverCard ? 1 : 0,
                 hoverCard ? (L" \"" + hoverCard->title.substr(0, 12) + L"\"").c_str() : L"",
                 g_firstPerson ? L"1st" : L"3rd");
        }

        // ---------------- 指针模式：光标 = 桌面指针，事件转发给卡片对应真实窗口 ----------------
        // 指针模式下前台是真实窗口（键盘原生送过去），壳收不到 WM_KEYDOWN → ESC 用轮询边沿判定
        if (g_mode == InputMode::CardPointer) {
            const bool exitDown = ExitKeyHeldAsync();
            const bool exitEdge = exitDown && !g_prevEscPtr;
            g_prevEscPtr = exitDown;
            if (exitEdge) ExitPointerMode();
        }
        if (g_mode == InputMode::RayPointer && g_rayEsc.exchange(false)) ExitRayPointer();

        if (g_mode == InputMode::RayPointer) {
            // 虚拟光标 = 场景屏幕空间里的一个自由点，RawInput 物理位移 × 映射速度 移动它。
            // 它可以在所有卡片之间自由滑动（和桌面光标在多个窗口间移动一致）；每帧：
            //   屏幕点 → 相机射线 → 场景 Pick → 命中卡片 UV → 该窗口客户区坐标 → 空白系统光标钉过去
            // 可见箭头直接画在虚拟屏幕点上；因为命中的世界点就在同一条射线上，
            // 箭头所在像素 = 卡片画面里真正被点中的像素，不会再出现“光标在这、选中在另一边”。
            const bool touchRay = (g_settings.touchMode == 1);
            const long rawDx = g_rawDx.exchange(0);
            const long rawDy = g_rawDy.exchange(0);
            const long touchDx = g_touchDx.exchange(0);
            const long touchDy = g_touchDy.exchange(0);
            const long dx = rawDx + touchDx;
            const long dy = rawDy + touchDy;
            const float tanHalfY = viewTanHalfX * static_cast<float>(h) / static_cast<float>(w);
            const XMMATRIX vp = CamViewProj(cam, viewTanHalfX, tanHalfY);

            // 自定义“光标限窗”键：再按一次切换 开/关；只限制在当前选中/命中过的可抓窗口内。
            if (g_rayConfine.exchange(false)) {
                if (!g_rayConfineOn) {
                    Card* lock = nullptr;
                    if (g_rayLastHitHwnd) lock = g_scene.Find(g_rayLastHitHwnd);
                    if (!lock && g_rayTarget) lock = g_scene.Find(g_rayTarget);
                    if (!lock && g_raySelectedHwnd) lock = g_scene.Find(g_raySelectedHwnd);
                    if (lock && lock->capturable && IsWindow(lock->hwnd)) {
                        g_rayConfineOn = true;
                        g_rayConfineHwnd = lock->hwnd;
                        Logf(L"[ray] confine ON hwnd=%p \"%s\" key=%ls", lock->hwnd,
                             lock->title.substr(0, 24).c_str(), ps::FormatBinding(g_settings.confineKey).c_str());
                    } else {
                        Logf(L"[ray] confine key ignored: no capturable selected card");
                    }
                } else {
                    g_rayConfineOn = false;
                    g_rayConfineHwnd = nullptr;
                    Logf(L"[ray] confine OFF");
                }
            }

            bool confineOn = false;
            ScreenQuad confineQuad{};
            Card* confineCard = nullptr;
            if (g_rayConfineOn && g_rayConfineHwnd) {
                confineCard = g_scene.Find(g_rayConfineHwnd);
                if (confineCard && IsWindow(confineCard->hwnd) &&
                    ProjectCardScreenQuad(*confineCard, vp, w, h, confineQuad)) {
                    confineOn = true;
                } else {
                    g_rayConfineOn = false;
                    g_rayConfineHwnd = nullptr;
                    Logf(L"[ray] confine auto-off (card or window gone)");
                }
            }

            const float mapSpeed = Clampf(g_settings.rayPointerSpeed, 0.2f, 3.0f);
            g_rayTargetX += static_cast<float>(dx) * mapSpeed;
            g_rayTargetY += static_cast<float>(dy) * mapSpeed;
            if (g_rayTargetX < 0.0f) g_rayTargetX = 0.0f;
            if (g_rayTargetX > static_cast<float>(w - 1)) g_rayTargetX = static_cast<float>(w - 1);
            if (g_rayTargetY < 0.0f) g_rayTargetY = 0.0f;
            if (g_rayTargetY > static_cast<float>(h - 1)) g_rayTargetY = static_cast<float>(h - 1);
            if (confineOn) ClampPointToScreenQuad(g_rayTargetX, g_rayTargetY, confineQuad);
            if (touchRay && (dx != 0 || dy != 0)) {
                const ULONGLONG now = GetTickCount64();
                if (g_touchSourceLogTick == 0 || now - g_touchSourceLogTick >= 250) {   // 限频：最多约 4 条/秒
                    const wchar_t* src = (rawDx != 0 || rawDy != 0)
                                             ? ((touchDx != 0 || touchDy != 0) ? L"rawin+injected" : L"rawin")
                                             : L"injected-hook";
                    Logf(L"[touch] ray move src=%ls raw=(%ld,%ld) injected=(%ld,%ld) dx=(%ld,%ld) skipped=%d target=(%.1f,%.1f)",
                         src, rawDx, rawDy, touchDx, touchDy, dx, dy, g_touchSourceLogSkipped,
                         g_rayTargetX, g_rayTargetY);
                    g_touchSourceLogTick = now;
                    g_touchSourceLogSkipped = 0;
                } else {
                    ++g_touchSourceLogSkipped;
                }
            }
            const float smoothMs = Clampf(g_settings.rayPointerSmoothMs, 0.0f, 200.0f);
            if (smoothMs < 0.5f) {
                g_rayPosX = g_rayTargetX;
                g_rayPosY = g_rayTargetY;
            } else {
                // 指数缓动：alpha = 1 - e^(-dt/tau)，与帧率无关；tau 越大越稳但跟手延迟越明显
                const float alpha = 1.0f - expf(-dt / (smoothMs * 0.001f));
                g_rayPosX += (g_rayTargetX - g_rayPosX) * alpha;
                g_rayPosY += (g_rayTargetY - g_rayPosY) * alpha;
            }
            if (confineOn) ClampPointToScreenQuad(g_rayPosX, g_rayPosY, confineQuad);
            int px = static_cast<int>(lroundf(g_rayPosX));
            int py = static_cast<int>(lroundf(g_rayPosY));
            if (px < 0) px = 0;
            if (px > w - 1) px = w - 1;
            if (py < 0) py = 0;
            if (py > h - 1) py = h - 1;
            g_rayPx = px;
            g_rayPy = py;

            const float ndcx = 2.0f * static_cast<float>(g_rayPx) / static_cast<float>(w) - 1.0f;
            const float ndcy = 1.0f - 2.0f * static_cast<float>(g_rayPy) / static_cast<float>(h);
            const XMMATRIX invRot = XMMatrixRotationX(-cam.pitch) * XMMatrixRotationY(cam.yaw);
            XMFLOAT3 rayDir{};
            XMStoreFloat3(&rayDir, XMVector3Normalize(XMVector3TransformNormal(
                XMVectorSet(ndcx * viewTanHalfX, ndcy * tanHalfY, 1.0f, 0.0f), invRot)));

            pick = g_scene.Pick(cam.pos, rayDir);
            if (confineOn && confineCard) {
                // 锁定状态下强制命中锁定的卡片，避免重叠弹层/近处卡片把目标抢走
                const int lockIdx = g_scene.IndexOf(confineCard->hwnd);
                const XMVECTOR n = XMLoadFloat3(&confineCard->normal);
                const float denom = XMVectorGetX(XMVector3Dot(XMLoadFloat3(&rayDir), n));
                if (lockIdx >= 0 && fabsf(denom) > 1e-6f) {
                    const float t = XMVectorGetX(XMVector3Dot(
                        XMVectorSubtract(XMLoadFloat3(&confineCard->center), XMLoadFloat3(&cam.pos)), n)) / denom;
                    if (t > 0.0f) {
                        pick.index = lockIdx;
                        pick.t = t;
                        XMStoreFloat3(&pick.point, XMVectorAdd(XMLoadFloat3(&cam.pos), XMVectorScale(XMLoadFloat3(&rayDir), t)));
                    }
                }
            }
            Card* hitCard = g_scene.At(pick.index);
            hoverCard = hitCard;

            // 可见虚拟光标：就画在 (g_rayPx, g_rayPy) 对应的 NDC 上，悬停空白区也照常显示
            g_rayCursorNdcX = ndcx;
            g_rayCursorNdcY = ndcy;
            g_rayCursorValid = true;

            // 射线光束：命中卡片到命中点，否则沿射线画 3m
            XMFLOAT3 farPt{cam.pos.x + rayDir.x * 3.0f, cam.pos.y + rayDir.y * 3.0f, cam.pos.z + rayDir.z * 3.0f};
            g_rayDrawA = {cam.pos.x + rayDir.x * 0.25f, cam.pos.y + rayDir.y * 0.25f, cam.pos.z + rayDir.z * 0.25f};
            g_rayDrawB = (pick.index >= 0 && pick.t > 0.0f) ? pick.point : farPt;
            g_rayDrawValid = true;

            bool onCard = false;
            if (hitCard && hitCard->capturable && pick.index >= 0 && pick.t > 0.0f && IsWindow(hitCard->hwnd)) {
                // 命中点 → 命中卡片 UV → 对应真实窗口客户区坐标
                const float s = hitCard->scale * (1.0f + kHoverGrow * hitCard->hover);
                const XMFLOAT3& hp = pick.point;
                const float dxh = hp.x - hitCard->center.x, dyh = hp.y - hitCard->center.y, dzh = hp.z - hitCard->center.z;
                const float du = (dxh * hitCard->right.x + dyh * hitCard->right.y + dzh * hitCard->right.z) / (hitCard->halfW * s);
                const float dv = (dxh * hitCard->up.x + dyh * hitCard->up.y + dzh * hitCard->up.z) / (hitCard->halfH * s);
                const float u = Clampf(0.5f + 0.5f * du, 0.0f, 1.0f);
                const float v = Clampf(0.5f - 0.5f * dv, 0.0f, 1.0f);
                const float fw = static_cast<float>(hitCard->frame.right - hitCard->frame.left);
                const float fh = static_cast<float>(hitCard->frame.bottom - hitCard->frame.top);
                RECT cr{}, org{};
                if (fw > 1.0f && fh > 1.0f &&
                    GetClientRect(hitCard->hwnd, &cr) && ClientToScreen(hitCard->hwnd, reinterpret_cast<POINT*>(&org))) {
                    const float px = u * fw - static_cast<float>(org.left - hitCard->frame.left);
                    const float py = v * fh - static_cast<float>(org.top - hitCard->frame.top);
                    int clx = static_cast<int>(lroundf(px));
                    int cly = static_cast<int>(lroundf(py));
                    const int cw = cr.right - cr.left, chh = cr.bottom - cr.top;
                    if (clx < 0) clx = 0;
                    if (cly < 0) cly = 0;
                    if (cw > 0 && clx > cw - 1) clx = cw - 1;
                    if (chh > 0 && cly > chh - 1) cly = chh - 1;

                    // 弹层：什么窗口状态都别动（不置顶、不设前台、不抢激活），
                    // 菜单弹出时自己 SetCapture 住了鼠标，壳穿透 + 光标钉进弹层像素，真实点击就会落到菜单上。
                    // 普通卡：滑到另一张卡时切换活动目标（旧目标降回普通层，新目标临时置顶）。
                    if (!hitCard->isPopup && hitCard->hwnd != g_rayTarget) {
                        RayActivateTarget(hitCard->hwnd, hitCard);
                    }
                    POINT sp{clx, cly};
                    if (ClientToScreen(hitCard->hwnd, &sp)) {
                        if (hitCard->isPopup) {
                            // 不保留父窗口的 ClipCursor，否则菜单伸出父窗口的部分会被夹回
                            ClipCursor(nullptr);
                        } else if (!touchRay) {
                            // 触控注入的相对位移到屏幕/窗口边缘会被真实光标裁剪卡住；
                            // touch_mode=1 时不做窗口级 ClipCursor（退出/切目标/弹层的 ClipCursor(nullptr) 保留）。
                            RECT wr{};
                            if (GetWindowRect(hitCard->hwnd, &wr)) ClipCursor(&wr);
                        }
                        SetCursorPos(sp.x, sp.y);   // 空白系统光标钉进当前卡片对应真实窗口
                        if (touchRay) TouchNotePinnedCursor();   // 以钉住后的真实落点为基线，防注入增量反馈环
                        if (!g_rayHasHit) {
                            Logf(L"[ray] hit target=%p \"%s\" client=(%d,%d) uv=(%.3f,%.3f) virtual=(%d,%d) screen=(%ld,%ld)",
                                 hitCard->hwnd, hitCard->title.substr(0, 16).c_str(), clx, cly, u, v,
                                 g_rayPx, g_rayPy, sp.x, sp.y);
                        }
                        g_ptrLastX = clx;
                        g_ptrLastY = cly;
                        g_rayHasHit = true;
                        g_rayLastHitHwnd = hitCard->hwnd;
                        onCard = true;
                    }
                }
            }
            g_rayOnCard.store(onCard);
            if (!onCard && g_rayHasHit) {
                Logf(L"[ray] virtual cursor left cards (pick=%d) -> click suppressed, active target stays %p",
                     pick.index, g_rayTarget);
                g_rayHasHit = false;
            }
            // /touch/button（射线模式）：目标已在本帧 Pick/钉光标前设好，这里拿到落点后发送。
            // 空白左键只置 g_rayEsc（下一帧退出），任何按键都不会发给旧目标窗口。
            TouchExecutePendingRayButton(onCard, pick.index);
            // 真实按键：虚拟光标落在卡片上时，空白光标正钉在该窗口的原生位置上，点击/滚轮原生送达；
            // 没落在任何卡片上时由 RayMouseProc 吞掉，避免漏给桌面上的旧窗口。
            const bool lb = KeyDown(VK_LBUTTON);
            const uint32_t injDownsNow = g_touchInjectedLmbDowns.load();
            const uint32_t synthDownsNow = g_touchSynthLmbDowns.load();
            const bool injectedDownSinceFrame =
                (injDownsNow != g_prevTouchInjLmbDowns) || (synthDownsNow != g_prevTouchSynthLmbDowns);
            g_prevTouchInjLmbDowns = injDownsNow;
            g_prevTouchSynthLmbDowns = synthDownsNow;
            const uint32_t injUpsNow = g_touchInjectedLmbUps.load();
            const uint32_t synthUpsNow = g_touchSynthLmbUps.load();
            const bool injectedUpSinceFrame =
                (injUpsNow != g_prevTouchInjLmbUps) || (synthUpsNow != g_prevTouchSynthLmbUps);
            g_prevTouchInjLmbUps = injUpsNow;
            g_prevTouchSynthLmbUps = synthUpsNow;
            if (lb && !g_prevLButton) {
                if (injectedDownSinceFrame) {
                    Logf(L"[touch] injected LMB down (native -> %p popup=%d onCard=%d)",
                         hitCard ? hitCard->hwnd : g_rayTarget, (hitCard && hitCard->isPopup) ? 1 : 0, onCard ? 1 : 0);
                } else if (onCard) {
                    Logf(L"[ray] physical LMB down (native -> %p popup=%d)",
                         hitCard ? hitCard->hwnd : g_rayTarget, (hitCard && hitCard->isPopup) ? 1 : 0);
                } else {
                    Logf(L"[ray] physical LMB down (suppressed: virtual cursor not on card)");
                }
            }
            if (!lb && g_prevLButton) {
                if (injectedUpSinceFrame) Logf(L"[touch] injected LMB up");
                else Logf(L"[ray] physical LMB up");
            }
            // 前台变化追踪：点击/焦点交接会让目标窗口成为前台；每次变化后立刻把壳重新压回最顶层（不抢激活）
            const HWND fgNow = GetForegroundWindow();
            if (fgNow != g_rayLastFg) {
                g_rayLastFg = fgNow;
                if (g_rayTarget && IsWindow(g_rayTarget)) {
                    SetWindowPos(g_rayTarget, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                }
                RayRaiseShell();
                Logf(L"[ray] foreground -> %p (shell=%d target=%d) shell re-asserted topmost",
                     fgNow, fgNow == g_shell ? 1 : 0, fgNow == g_rayTarget ? 1 : 0);
            }
            // 点击已在前台的目标窗口时，前台 HWND 不变，但系统仍会把目标窗口提到置顶带顶部；
            // 每帧把壳插回目标窗口正上方：仍保证目标盖不住场景，也不会压住 IME 候选窗等目标弹窗。
            if (g_rayTarget && IsWindow(g_rayTarget)) {
                RayRaiseShell();
            }
            g_prevLButton = lb;
            g_prevRButton = KeyDown(VK_RBUTTON);
        } else if (g_mode == InputMode::CardPointer) {
            POINT sp{};
            GetCursorPos(&sp);
            POINT cp = sp;
            ScreenToClient(g_shell, &cp);
            // 屏幕光标 → 世界射线：ndc 经当前相机投影反变换
            const float tanHalfY = viewTanHalfX * static_cast<float>(h) / static_cast<float>(w);
            const float ndcx = 2.0f * static_cast<float>(cp.x) / static_cast<float>(w) - 1.0f;
            const float ndcy = 1.0f - 2.0f * static_cast<float>(cp.y) / static_cast<float>(h);
            const XMMATRIX invRot = XMMatrixRotationX(-cam.pitch) * XMMatrixRotationY(cam.yaw);
            XMFLOAT3 rayDir{};
            XMStoreFloat3(&rayDir, XMVector3Normalize(XMVector3TransformNormal(
                XMVectorSet(ndcx * viewTanHalfX, ndcy * tanHalfY, 1.0f, 0.0f), invRot)));

            pick = g_scene.Pick(cam.pos, rayDir);
            hoverCard = g_scene.At(pick.index);

            // 操作目标：左键拖拽中固定为起始卡（光标移出卡片也继续跟），否则是光标下的可抓卡
            Card* opCard = nullptr;
            XMFLOAT3 hitPt = pick.point;
            if (g_ptrDragHwnd) {
                opCard = g_scene.Find(g_ptrDragHwnd);
                if (opCard) {
                    const float den = rayDir.x * opCard->normal.x + rayDir.y * opCard->normal.y + rayDir.z * opCard->normal.z;
                    if (fabsf(den) > 1e-6f) {
                        const float t = ((opCard->center.x - cam.pos.x) * opCard->normal.x +
                                         (opCard->center.y - cam.pos.y) * opCard->normal.y +
                                         (opCard->center.z - cam.pos.z) * opCard->normal.z) / den;
                        if (t > 0.0f) hitPt = {cam.pos.x + rayDir.x * t, cam.pos.y + rayDir.y * t, cam.pos.z + rayDir.z * t};
                    }
                }
            } else if (hoverCard && hoverCard->capturable) {
                opCard = hoverCard;
            }

            // 命中点 → 卡片 UV → 真实窗口客户区坐标
            int clx = 0, cly = 0;
            bool haveClient = false;
            if (opCard) {
                const float s = opCard->scale * (1.0f + kHoverGrow * opCard->hover);
                const float dx = hitPt.x - opCard->center.x, dy = hitPt.y - opCard->center.y, dz = hitPt.z - opCard->center.z;
                const float du = (dx * opCard->right.x + dy * opCard->right.y + dz * opCard->right.z) / (opCard->halfW * s);
                const float dv = (dx * opCard->up.x + dy * opCard->up.y + dz * opCard->up.z) / (opCard->halfH * s);
                const float u = Clampf(0.5f + 0.5f * du, 0.0f, 1.0f);
                const float v = Clampf(0.5f - 0.5f * dv, 0.0f, 1.0f);
                const float fw = static_cast<float>(opCard->frame.right - opCard->frame.left);
                const float fh = static_cast<float>(opCard->frame.bottom - opCard->frame.top);
                RECT cr{}, org{};
                if (fw > 0.0f && fh > 0.0f && IsWindow(opCard->hwnd) &&
                    GetClientRect(opCard->hwnd, &cr) && ClientToScreen(opCard->hwnd, reinterpret_cast<POINT*>(&org))) {
                    // WGC 抓的是整个窗口（含标题栏/边框），frame 左上 = 抓帧像素 (0,0)
                    const float px = u * fw - static_cast<float>(org.left - opCard->frame.left);
                    const float py = v * fh - static_cast<float>(org.top - opCard->frame.top);
                    clx = static_cast<int>(lroundf(px));
                    cly = static_cast<int>(lroundf(py));
                    const int cw = cr.right - cr.left, chh = cr.bottom - cr.top;
                    if (clx < 0) clx = 0;
                    if (cly < 0) cly = 0;
                    if (cw > 0 && clx > cw - 1) clx = cw - 1;
                    if (chh > 0 && cly > chh - 1) cly = chh - 1;
                    haveClient = true;
                }
            }

            // 命中顶层窗口后还要下钻到光标处的子窗口（微信 webview、Win32 编辑框、自带浏览器的应用等
            // 都是子窗口自己处理鼠标；只给顶层窗口 PostMessage 这类页面就点不动）
            // 真实输入直通：目标窗口已 TOPMOST 浮在壳之上，鼠标移动/点击/拖拽/滚轮由系统原生送达；
            // 这里只注入真实按键（SendInput），不再用 PostMessage 合成鼠标消息。
            const bool lb = KeyDown(VK_LBUTTON), rb = KeyDown(VK_RBUTTON);
            if (opCard && haveClient) g_ptrKeyHwnd = opCard->hwnd;
            g_ptrLastX = clx;
            g_ptrLastY = cly;
            if (lb && !g_prevLButton) {
                if (opCard && haveClient) {
                    SendRealMouse(MOUSEEVENTF_LEFTDOWN);
                    g_ptrLeftDown = true;
                    g_ptrDragHwnd = opCard->hwnd;
                    Logf(L"[pointer] real LMB down -> hwnd=%p screen=(%ld,%ld)", opCard->hwnd, sp.x, sp.y);
                } else if (hoverCard && !hoverCard->capturable) {
                    // 最小化灰卡不能抓帧/不能场景内操作：还原为真实窗口
                    g_ptrDragHwnd = nullptr;
                    g_mode = InputMode::Scene;
                    ActivateWindow(hoverCard->hwnd);
                    g_prevLButton = true;
                    g_prevRButton = false;
                    g_wheelAccum = 0;
                    continue;
                }
            }
            if (!lb && g_prevLButton && g_ptrLeftDown) {
                SendRealMouse(MOUSEEVENTF_LEFTUP);
                g_ptrLeftDown = false;
                g_ptrDragHwnd = nullptr;
                Logf(L"[pointer] real LMB up screen=(%ld,%ld)", sp.x, sp.y);
            }
            if (opCard && haveClient) {
                if (rb && !g_prevRButton) SendRealMouse(MOUSEEVENTF_RIGHTDOWN);
                if (!rb && g_prevRButton) SendRealMouse(MOUSEEVENTF_RIGHTUP);
            }
            if (g_wheelAccum != 0) {
                // Ctrl+滚轮仍可缩放场景视野；否则滚轮由系统原生送给浮在壳上的目标窗口
                if (KeyDown(VK_CONTROL)) {
                    const float steps = static_cast<float>(g_wheelAccum) / static_cast<float>(WHEEL_DELTA);
                    Card* zc = (opCard && opCard->capturable) ? opCard : hoverCard;
                    if (zc) {
                        zc->scale = Clampf(zc->scale * powf(1.1f, steps), kMinCardScale, kMaxCardScale);
                        Logf(L"[zoom] card hwnd=%p scale=%.2f (pointer mode Ctrl+wheel)", zc->hwnd, zc->scale);
                    } else {
                        viewTanHalfX = Clampf(viewTanHalfX * powf(0.92f, steps), kMinTanHalfX, kMaxTanHalfX);
                    }
                } else {
                    SendRealMouse(MOUSEEVENTF_WHEEL, static_cast<DWORD>(g_wheelAccum));
                    Logf(L"[pointer] real wheel delta=%d", g_wheelAccum);
                }
                g_wheelAccum = 0;
            }
            g_prevLButton = lb;
            g_prevRButton = rb;
        } else if (g_mode == InputMode::Scene) {
        // ---------------- 4. 滚轮：卡片缩放 / 视野缩放 ----------------
        if (g_wheelAccum != 0) {
            const float steps = static_cast<float>(g_wheelAccum) / static_cast<float>(WHEEL_DELTA);
            g_wheelAccum = 0;
            if (hoverCard) {
                hoverCard->scale = Clampf(hoverCard->scale * powf(1.1f, steps), kMinCardScale, kMaxCardScale);
                Logf(L"[zoom] card hwnd=%p scale=%.2f", hoverCard->hwnd, hoverCard->scale);
            } else {
                viewTanHalfX = Clampf(viewTanHalfX * powf(0.92f, steps), kMinTanHalfX, kMaxTanHalfX);
                Logf(L"[zoom] view tanHalfX=%.3f", viewTanHalfX);
            }
        }

        // ---------------- 5. R 重置布局 ----------------
        if (g_resetKey) {
            g_resetKey = false;
            g_scene.ResetLayout();
            if (g_deskMode) {
                // 桌面模式多一条：把相机也"回正"朝向墙。否则在别处转头/低头之后再按 R，
                // 墙还是看不见（用户会觉得"场景不渲染了"）。
                pl.pos = XMFLOAT3(0.0f, kPlayerStartY, 0.0f);
                pl.yaw = 0.0f;
                pl.pitch = 0.0f;
                Logf(L"[desk] camera reset -> facing wall (yaw=0 pitch=0)");
            }
        }

        // ---------------- 6. 单击（松开且未拖动）→ 进入真实窗口（选4：不搬/不缩窗口，原生操作，ESC 回 3D）----------------
        // 按下/拖动/松开已在 Submit(userSample) 中与模型共用同一状态机；这里只消费单击结果。
        const int userClick = g_interactor.TakeClick(InputSource::User);
        if (userClick >= 0) {
            Card* c = g_scene.At(userClick);
            if (c) {
                if (g_deskMode && !c->isPopup) {
                    // --desk：点卡 = 把那扇窗口从隐形贴片里揭上来并抢前台（走 ActivateWindow 的 desk 分支）。
                    // 不走射线指针：射线指针要"把系统光标钉到壳后面看得见的真窗口"，而 desk 下它是 alpha=0，
                    // 钉过去只会得到一个看不见、点不到的目标（用户感知就是"点了没反应"）。
                    Logf(L"[click] src=user card=%d hwnd=%p -> ActivateWindow (--desk 揭开真窗)", userClick, c->hwnd);
                    g_deskArmed = false;
                    ActivateWindow(c->hwnd);
                } else {
                    Logf(L"[click] src=user card=%d hwnd=%p -> EnterRayPointer (射线指针模式，ESC 回 3D)", userClick, c->hwnd);
                    EnterRayPointer(c, cam, viewTanHalfX, w, h);
                }
            }
        }
        g_prevLButton = userLmb;

        // ---------------- 7. Enter：对悬停卡片进入射线指针模式（ESC 回 3D）----------------
        if (g_enterKey) {
            g_enterKey = false;
            if (hoverCard) {
                if (g_deskMode && !hoverCard->isPopup) {
                    Logf(L"[click] src=user-enter card hwnd=%p -> ActivateWindow (--desk)", hoverCard->hwnd);
                    g_deskArmed = false;
                    ActivateWindow(hoverCard->hwnd);
                } else {
                    Logf(L"[click] src=user-enter card hwnd=%p -> EnterRayPointer", hoverCard->hwnd);
                    EnterRayPointer(hoverCard, cam, viewTanHalfX, w, h);
                }
            }
        }
        }   // end else (g_mode == InputMode::Scene)

        // /touch/state 快照：模式/朝向/位置/客户区尺寸/射线是否落在卡片上，均以本帧最终状态为准。
        PublishTouchState(pl, w, h);

        // 悬停动画已由 Interactor::EndFrame 统一结算（用户/模型各自 hoverBy，互不覆盖）。

        // ---------------- 8. 渲染 ----------------
        if (!g_shellShown) continue;

        const float tanHalfY = viewTanHalfX * static_cast<float>(h) / static_cast<float>(w);
        g_loopPhase.store(3);   // render
        g_renderer.SetViewProj(CamViewProj(cam, viewTanHalfX, tanHalfY));

        // ---------------- 7.5 统一场景光（背景/卡片/魔方/珠子共用一套） ----------------
        // 世界空间太阳固定，每帧投影到相机空间；相机->世界旋转锁住环境探针方向。
        const XMVECTOR vRightL = XMVectorSet(cosf(cam.yaw), 0.0f, -sinf(cam.yaw), 0.0f);
        const float spL = sinf(cam.pitch), cpL = cosf(cam.pitch);
        const XMVECTOR vUpL = XMVectorSet(-sinf(cam.yaw) * spL, cpL, -cosf(cam.yaw) * spL, 0.0f);
        const XMVECTOR vTowardCamL = XMVectorNegate(XMVector3Normalize(LookDir(cam.yaw, cam.pitch)));
        const XMVECTOR sunW = XMVector3Normalize(XMVectorSet(-0.08f, 0.50f, -0.86f, 0.0f));
        const float sunCL[3] = {
            XMVectorGetX(XMVector3Dot(sunW, vRightL)),
            XMVectorGetX(XMVector3Dot(sunW, vUpL)),
            XMVectorGetX(XMVector3Dot(sunW, vTowardCamL))
        };
        // Furnace state is selected at launch via --furnace (no global hotkeys, never touches player input).
        ps::Renderer::SceneLightData light{};
        float* L = light.data;
        L[0] = sunCL[0]; L[1] = sunCL[1]; L[2] = sunCL[2]; L[3] = 0.50f;      // gSunDir + intensity
        L[4] = 1.00f;    L[5] = 0.97f;    L[6] = 0.92f;    L[7] = 0.180f;    // gSunColor + angular radius
        L[8] = 0.82f;    L[9] = 0.89f;    L[10] = 1.00f;   L[11] = 1.05f;    // gSkyTop
        L[12] = 0.52f;   L[13] = 0.62f;   L[14] = 0.78f;   L[15] = 0.65f;    // gSkyBot (cool bounce)
        L[16] = XMVectorGetX(vRightL);     L[17] = XMVectorGetY(vRightL);     L[18] = XMVectorGetZ(vRightL);     L[19] = 0.0f;
        L[20] = XMVectorGetX(vUpL);        L[21] = XMVectorGetY(vUpL);        L[22] = XMVectorGetZ(vUpL);        L[23] = 0.0f;
        L[24] = XMVectorGetX(vTowardCamL); L[25] = XMVectorGetY(vTowardCamL); L[26] = XMVectorGetZ(vTowardCamL); L[27] = 0.0f;
        g_sceneEnvStrength = g_furnaceMode ? 0.0f : 1.0f;
        L[28] = g_sceneEnvStrength; L[29] = 0.0f; L[30] = 0.0f; L[31] = 0.0f;  // gAmbient.x = envStrength

        // Card wall patches baked into the environment probe from real open windows.
        float probeDirs[ps::Renderer::kMaxProbeCards][4]{};
        float probeCols[ps::Renderer::kMaxProbeCards][4]{};
        {
            int n = 0;
            for (const Card& c : g_scene.Cards()) {
                if (n >= ps::Renderer::kMaxProbeCards) break;
                const float dx = c.center.x - g_entity.pos.x;
                const float dy = c.center.y - g_entity.pos.y;
                const float dz = c.center.z - g_entity.pos.z;
                const float len = sqrtf(dx * dx + dy * dy + dz * dz);
                if (len < 1e-4f) continue;
                probeDirs[n][0] = dx / len; probeDirs[n][1] = dy / len; probeDirs[n][2] = dz / len;
                probeDirs[n][3] = c.capturable ? 1.0f : 0.45f;
                uint32_t hh = 2166136261u;
                for (wchar_t ch : c.title) hh = (hh ^ static_cast<uint32_t>(ch)) * 16777619u;
                const float br = c.capturable ? 0.42f : 0.16f;
                probeCols[n][0] = br * (0.72f + 0.55f * ((hh >> 8) & 0xFF) / 255.0f);
                probeCols[n][1] = br * (0.72f + 0.55f * ((hh >> 16) & 0xFF) / 255.0f);
                probeCols[n][2] = br * (0.72f + 0.55f * ((hh >> 24) & 0xFF) / 255.0f);
                probeCols[n][3] = 1.0f;
                ++n;
            }
        }
        g_renderer.SetProbeCards(probeDirs, probeCols);
        g_renderer.SetSceneLight(light);

        const float clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        g_renderer.BeginFrame(clear);

        // 卡片：先画非悬停卡，最后画悬停/拖动卡（同一墙面上同深度，后画的盖住先画的，描边不会被邻卡切掉）
        float entityCol[4];
        EntityOwnerColor(g_entity.owner, entityCol);

        auto drawCard = [&](const Card& c) {
            const float grow = 1.0f;   // 不再随悬停放大，卡片边界稳定，边缘也能点/拖
            XMFLOAT3 quad[4];
            SceneGraph::Corners(c, grow, quad);

            // 描边：用户和模型两个来源各自独立、同一形状/同一描边宽度，只按来源着色不同。
            // 用户（蓝，拖动橙）只在 3D 准星模式；模型（青蓝本地/紫云端）任何模式都亮。
            auto drawBorder = [&](float hv, const float col[4]) {
                if (hv <= 0.02f) return;
                XMFLOAT3 border[4];
                SceneGraph::Corners(c, grow + kBorderGrow * hv, border);
                // 描边沿法线往后退 2 mm：深度测试下卡片本体永远压在描边上，不会被同平面深度精度切掉
                for (int i = 0; i < 4; ++i) {
                    border[i].x -= c.normal.x * 0.002f;
                    border[i].y -= c.normal.y * 0.002f;
                    border[i].z -= c.normal.z * 0.002f;
                }
                g_renderer.DrawQuad(border, nullptr, col, c.normal);
            };
            const float hl[4] = {1.0f, 0.55f, 0.15f, 1.0f};   // 用户拖动中：橙
            const float nb[4] = {0.25f, 0.70f, 1.00f, 1.0f};   // 用户悬停：蓝
            const float popCol[4] = {1.00f, 0.72f, 0.22f, 1.0f};   // 弹层常驻：琥珀
            if (g_mode == InputMode::Scene && g_settings.showHoverBorder) {
                drawBorder(c.hoverBy[0], (c.claim == CardClaim::User && c.dragging) ? hl : nb);
            }
            drawBorder(c.hoverBy[1], entityCol);
            // 弹层是静态贴图（点了不会真的动对话框）：常驻琥珀描边，先让人看出"这是预览不是活窗口"，
            // 否则用户会去点、会以为卡死。（二期开活帧 + 输入直通后再换成正常描边）
            if (c.isPopup) drawBorder(1.0f, popCol);
            // 右键菜单刚弹出：把"菜单属于的那张卡"亮一圈亮黄（不画假菜单，用已有元素表达关系）
            if (c.menuGlowUntil > AgentNow()) {
                const float menuCol[4] = {1.00f, 0.88f, 0.30f, 1.0f};
                drawBorder(1.0f, menuCol);
            }

            ID3D11ShaderResourceView* srv = nullptr;
            UINT tw = 0, th = 0;
            if (c.capturable) srv = pool.Latest(c.hwnd, &tw, &th);
            if (srv) {
                const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                g_renderer.DrawQuad(quad, srv, white, c.normal);
                srv->Release();
            } else {
                const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                ID3D11ShaderResourceView* lsrv = nullptr;
                // 灰卡/受保护等画占位；弹层小卡若 WGC 暂未出帧（如系统剪贴板权限限制）也画带标题的占位卡
                if (!c.capturable || c.isPopup) lsrv = GreyLabelSrv(c);
                if (lsrv) {
                    g_renderer.DrawQuad(quad, lsrv, white, c.normal);
                } else {
                    float rgba[4] = {0.18f, 0.18f, 0.20f, 1.0f};
                    if (!c.capturable) {
                        switch (c.kind) {
                        case WindowKind::Minimized:           rgba[0] = 0.30f; rgba[1] = 0.30f; rgba[2] = 0.34f; break;
                        case WindowKind::Protected:           rgba[0] = 0.45f; rgba[1] = 0.16f; rgba[2] = 0.16f; break;
                        case WindowKind::ExclusiveFullscreen: rgba[0] = 0.16f; rgba[1] = 0.24f; rgba[2] = 0.45f; break;
                        case WindowKind::Popup:               rgba[0] = 0.14f; rgba[1] = 0.18f; rgba[2] = 0.28f; break;
                        default:                              rgba[0] = 0.32f; rgba[1] = 0.26f; rgba[2] = 0.14f; break;
                        }
                    }
                    g_renderer.DrawQuad(quad, nullptr, rgba, c.normal);
                }
            }
        };
        // 普通卡先画；弹层小卡最后画且关闭深度测试（永远压在最上层），
        // 与 SceneGraph::Pick 优先弹层一致：看得见就点得中，不会被更靠前的卡挡住。
        for (const Card& c : g_scene.Cards()) if (!c.isPopup && c.hover <= 0.02f) drawCard(c);
        for (const Card& c : g_scene.Cards()) if (!c.isPopup && c.hover >  0.02f) drawCard(c);
        g_renderer.SetDepthTest(false);
        for (const Card& c : g_scene.Cards()) if (c.isPopup && c.hover <= 0.02f) drawCard(c);
        for (const Card& c : g_scene.Cards()) if (c.isPopup && c.hover >  0.02f) drawCard(c);
        g_renderer.SetDepthTest(true);

        // 模型实体（第二实体）：自转玻璃珠 + 呼吸光晕 + 指向目标卡的射线；颜色 = owner（本地青蓝/云端紫/无主灰）
        {
            const XMVECTOR vRight = XMVectorSet(cosf(cam.yaw), 0.0f, -sinf(cam.yaw), 0.0f);
            const float sp = sinf(cam.pitch), cp = cosf(cam.pitch);
            const XMVECTOR vUp = XMVectorSet(-sinf(cam.yaw) * sp, cp, -cosf(cam.yaw) * sp, 0.0f);
            const XMVECTOR vTowardCam = XMVectorNegate(XMVector3Normalize(LookDir(cam.yaw, cam.pitch)));

            // 无滑滚动：只在珠子实际移动时，按相机平面内的位移弧长滚过 s / R，静止则姿态完全不动。
            // 滚动轴在相机平面内垂直于运动方向，所以屏幕/卡片墙上往哪边移就往哪边滚。
            XMFLOAT4 rollRows[3]{};
            {
                const XMFLOAT3 d{g_entity.pos.x - g_entity.prevPos.x,
                                 g_entity.pos.y - g_entity.prevPos.y,
                                 g_entity.pos.z - g_entity.prevPos.z};
                const float dx = d.x * XMVectorGetX(vRight) + d.y * XMVectorGetY(vRight) + d.z * XMVectorGetZ(vRight);
                const float dy = d.x * XMVectorGetX(vUp)    + d.y * XMVectorGetY(vUp)    + d.z * XMVectorGetZ(vUp);
                const float s = sqrtf(dx * dx + dy * dy);
                if (s > 1e-6f) {
                    const float angle = s / 0.092f;   // 弧长 / 珠半径 = 无滑滚动角
                    static ULONGLONG lastRollLog = 0;
                    const ULONGLONG now = GetTickCount64();
                    if (now - lastRollLog > 120) {
                        lastRollLog = now;
                        Logf(L"[entity] roll ds=%.4f angle=%.4f", s, angle);
                    }
                    const XMVECTOR axis = XMVector3Normalize(XMVectorSet(-dy, dx, 0.0f, 0.0f));
                    const XMVECTOR dq = XMQuaternionRotationAxis(axis, angle);
                    const XMVECTOR q = XMQuaternionNormalize(XMQuaternionMultiply(dq, XMLoadFloat4(&g_entity.rollQuat)));
                    XMStoreFloat4(&g_entity.rollQuat, q);
                }
                g_entity.prevPos = g_entity.pos;
                const XMMATRIX rollM = XMMatrixRotationQuaternion(XMLoadFloat4(&g_entity.rollQuat));
                XMStoreFloat4(&rollRows[0], rollM.r[0]);
                XMStoreFloat4(&rollRows[1], rollM.r[1]);
                XMStoreFloat4(&rollRows[2], rollM.r[2]);
            }

            auto drawOrb = [&](const XMFLOAT3& ctr, float half, const float rgba[4], float pulse, bool halo) {
                const XMVECTOR c = XMVectorAdd(XMLoadFloat3(&ctr), XMVectorScale(vTowardCam, 0.010f));
                const XMVECTOR vr = XMVectorScale(vRight, half);
                const XMVECTOR vu = XMVectorScale(vUp, half);
                XMFLOAT3 q[4];
                XMStoreFloat3(&q[0], XMVectorAdd(XMVectorSubtract(c, vr), vu));  // 左上
                XMStoreFloat3(&q[1], XMVectorAdd(XMVectorAdd(c, vr), vu));       // 右上
                XMStoreFloat3(&q[2], XMVectorSubtract(XMVectorAdd(c, vr), vu));  // 右下
                XMStoreFloat3(&q[3], XMVectorSubtract(XMVectorSubtract(c, vr), vu));  // 左下
                g_renderer.DrawGlassOrb(q, rgba, rollRows, pulse, g_entity.animTime, halo);
            };

            // 指向射线 = 真实拾取：终点是 Interactor 里同一条 Pick 的命中点（遮挡时自然打到前面那张卡）。
            const InteractorState& modelState = g_interactor.State(InputSource::Model);
            if (modelState.valid && modelState.pick.index >= 0) {
                const XMFLOAT3 start = g_entity.pos;
                const XMFLOAT3 end = modelState.pick.point;
                XMVECTOR a = XMLoadFloat3(&start), b = XMLoadFloat3(&end);
                XMVECTOR dir = XMVectorSubtract(b, a);
                const float len = XMVectorGetX(XMVector3Length(dir));
                if (len > 0.02f) {
                    dir = XMVectorScale(dir, 1.0f / len);
                    XMVECTOR toCam = XMVector3Normalize(XMVectorSubtract(XMLoadFloat3(&cam.pos), a));
                    XMVECTOR side = XMVector3Cross(dir, toCam);
                    const float slen = XMVectorGetX(XMVector3Length(side));
                    if (slen < 1e-4f) side = vRight;
                    else side = XMVectorScale(side, 1.0f / slen);
                    const float halfW = 0.008f;
                    XMFLOAT3 beam[4];
                    XMStoreFloat3(&beam[0], XMVectorSubtract(a, XMVectorScale(side, halfW)));
                    XMStoreFloat3(&beam[1], XMVectorAdd(a, XMVectorScale(side, halfW)));
                    XMStoreFloat3(&beam[2], XMVectorAdd(b, XMVectorScale(side, halfW)));
                    XMStoreFloat3(&beam[3], XMVectorSubtract(b, XMVectorScale(side, halfW)));
                    const float bc[4] = {entityCol[0] * 0.72f, entityCol[1] * 0.72f, entityCol[2] * 0.72f, 1.0f};
                    g_renderer.DrawQuad(beam, nullptr, bc);
                }
            }

            const float pulseSpeed = (g_entity.moving || modelState.dragging) ? 10.0f : (modelState.hover >= 0 ? 6.0f : 4.0f);
            const float pulse = 0.5f + 0.5f * sinf(g_entity.animTime * pulseSpeed);
            const float core[4] = {entityCol[0], entityCol[1], entityCol[2], 1.0f};
            drawOrb(g_entity.pos, 0.155f + 0.010f * pulse, core, pulse, true);   // 呼吸深空光晕
            drawOrb(g_entity.pos, 0.092f, core, pulse, false);                   // 宇宙玻璃珠本体（移动时滚动）
        }

        // 主体（第三人称才画）：自动转动的 3 阶魔方，位置 = 主体位置
        if (!g_firstPerson) {
            g_rubik.Draw(g_renderer, pl.pos, cam.yaw, cam.pitch);
        }

        // 设置页：全屏 HUD 面板覆盖在 3D 场景之上（GDI 已画好全部文字/控件，系统箭头由 Windows 绘制）
        if (g_mode == InputMode::Settings) {
            if (g_settingsSrv) {
                const XMFLOAT3 full[4] = {{-1.0f, 1.0f, 0.1f}, {1.0f, 1.0f, 0.1f},
                                          {1.0f, -1.0f, 0.1f}, {-1.0f, -1.0f, 0.1f}};
                const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                g_renderer.DrawHudQuad(g_settingsSrv, full, white);
            }
        } else {
        {
            // 头顶气泡 + 对话输入框（2D HUD 贴图，压在最上层）：模型在自己头顶说话，不看角落仪表盘
            XMFLOAT3 hudFwd{};
            XMStoreFloat3(&hudFwd, LookDir(cam.yaw, cam.pitch));
            const FrameContext hudCtx = MakeFrameContext(pl, cam, hudFwd, viewTanHalfX, w, h);
            DrawAgentSpeech(hudCtx);
        }
        if (g_mode == InputMode::Scene && g_settings.showCrosshair)
            g_renderer.DrawCrosshair(12.0f, 2.0f);   // 指针模式用系统箭头光标，不画准星
        // 射线指针模式：光束终点 + 卡片内虚拟光标箭头，两者和真实输入落点共用同一个客户区坐标
        if (g_mode == InputMode::RayPointer && g_rayDrawValid && g_settings.showRayBeam) {
            const XMVECTOR a = XMLoadFloat3(&g_rayDrawA), b = XMLoadFloat3(&g_rayDrawB);
            XMVECTOR dir = XMVectorSubtract(b, a);
            const float len = XMVectorGetX(XMVector3Length(dir));
            if (len > 0.01f) {
                dir = XMVectorScale(dir, 1.0f / len);
                XMVECTOR toCam = XMVector3Normalize(XMVectorSubtract(XMLoadFloat3(&cam.pos), a));
                XMVECTOR side = XMVector3Cross(dir, toCam);
                const float slen = XMVectorGetX(XMVector3Length(side));
                if (slen < 1e-4f) side = XMVectorSet(cosf(cam.yaw), 0.0f, -sinf(cam.yaw), 0.0f);
                else side = XMVectorScale(side, 1.0f / slen);
                const float halfW = g_rayHasHit ? 0.0045f : 0.0030f;
                XMFLOAT3 beam[4];
                XMStoreFloat3(&beam[0], XMVectorSubtract(a, XMVectorScale(side, halfW)));
                XMStoreFloat3(&beam[1], XMVectorAdd(a, XMVectorScale(side, halfW)));
                XMStoreFloat3(&beam[2], XMVectorAdd(b, XMVectorScale(side, halfW)));
                XMStoreFloat3(&beam[3], XMVectorSubtract(b, XMVectorScale(side, halfW)));
                const float rc[4] = {0.35f, 0.82f, 1.00f, 1.0f};
                g_renderer.DrawQuad(beam, nullptr, rc);
            }
        }
        // 可见光标必须最后画（内部会切到 NDC identity 矩阵）
        if (g_mode == InputMode::RayPointer && g_rayCursorValid)
            g_renderer.DrawRayCursor(g_rayCursorNdcX, g_rayCursorNdcY, 40.0f, g_rayConfineOn);
        }
        if (wantSceneShot) {
            std::vector<uint8_t> bgra;
            UINT sw = 0, sh = 0;
            if (g_renderer.CaptureBackBuffer(bgra, sw, sh)) {
                SaveScreenshot(g_shell, L"scene", bgra, sw, sh);
            } else {
                Logf(L"[shot] scene capture failed");
            }
        }
        g_loopPhase.store(4);   // present
        // --wallpaper 探针：父窗（WorkerW）一旦被桌面重排销毁，壳会跟着被销毁 —— 必须喊出来，
        // 否则进程还在跑、屏幕上什么都没有（"僵尸实例"）。
        if (g_wallpaperMode || g_deskMode) {
            static ULONGLONG wpChk = 0, wpLog = 0, wpZLog = 0;
            const ULONGLONG t = GetTickCount64();
            if (t - wpChk > 700) {
                wpChk = t;
                const HWND wpParent = GetParent(g_shell);
                const bool shellAlive = IsWindow(g_shell) != FALSE;
                const bool parentAlive = wpParent && IsWindow(wpParent);
                if (!shellAlive || !parentAlive) {
                    if (t - wpLog > 5000) {
                        wpLog = t;
                        Logf(L"[wallpaper] LOST shell=%p shellAlive=%d parent=%p parentAlive=%d（窗口已被父窗销毁带走）",
                             g_shell, shellAlive ? 1 : 0, wpParent, parentAlive ? 1 : 0);
                    }
                    if (g_deskMode) {
                        // --desk：壳被父窗（Progman/WorkerW）销毁 = explorer 重启，此刻进程已是"僵尸"：
                        // 还在跑、屏幕上什么都没有。置退出码后正常退出，交给独立看门狗子进程
                        // 按状态文件把隐形贴片还原，再带限次拉起新实例（新实例重新挂 Progman → 重建墙）。
                        Logf(L"[desk] shell destroyed by parent -> exit code %d (watchdog rebuilds wall)", kDeskShellLostExit);
                        g_processExitCode = kDeskShellLostExit;
                        PostQuitMessage(0);
                    }
                } else if (g_wallpaperProgman || g_deskMode) {
                    // 换壁纸 / 个性化设置会让 explorer 重造"壁纸绘制层"，它插在 DefView 下方把我们挤下去，
                    // 于是墙被壁纸盖住。每次检查都断言"我们紧贴 DefView 下方"，挤下去就重新插回去。
                    const HWND defView = FindWindowExW(wpParent, nullptr, L"SHELLDLL_DefView", nullptr);
                    if (defView) {
                        const HWND prev = GetWindow(g_shell, GW_HWNDPREV);
                        if (prev != defView) {
                            SetWindowPos(g_shell, defView, 0, 0, 0, 0,
                                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                            if (t - wpZLog > 2000) {
                                wpZLog = t;
                                Logf(L"[wallpaper] z-order re-assert: prev=%p defView=%p", prev, defView);
                            }
                        }
                    }
                }
            }
        }
        g_renderer.EndFrame();
        DeskOverlayGuardTick();   // --desk：present 之后自检"屏幕黑但 backbuffer 有货"→ 试藏挡墙的置顶浮层
        if (wantFullShot) {
            std::vector<BYTE> bgra;
            UINT sw = 0, sh = 0;
            if (ps::CapturePrimaryMonitorBgra(g_shell, g_renderer.Device(), g_renderer.Context(), bgra, sw, sh)) {
                SaveScreenshot(g_shell, L"desktop", bgra, sw, sh);
            } else {
                Logf(L"[shot] full desktop capture failed");
            }
        }
    }

    g_watchdogStop.store(true);
    DeskRevealAll(L"shutdown");   // 退出前把隐形贴片全部还原，绝不留"看不见但点不到"的窗口
    if (watchdog.joinable()) watchdog.join();
    // 射线模式清理：还原系统光标/壳样式/键盘钩子/RawInput，避免异常退出留下空白光标
    if (g_rayKbHook) { UnhookWindowsHookEx(g_rayKbHook); g_rayKbHook = nullptr; }
    if (g_rayMouseHook) { UnhookWindowsHookEx(g_rayMouseHook); g_rayMouseHook = nullptr; }
    TouchReleaseHeldButtons();   // 退出程序：补发 /touch/button 尚按着的 up
    g_rayOnCard.store(false);
    RegisterRayRawInput(false);
    if (g_mode == InputMode::RayPointer || g_rayBlanked) {
        if (g_rayTarget && IsWindow(g_rayTarget)) {
            RayRestoreTargetTopmost(g_rayTarget);
        }
        g_rayOrigTopmost.clear();
        RayDetachFocus();
        ClipCursor(nullptr);
        SetShellHitThrough(false);
        if (g_rayBlanked) SetBlankSystemCursors(false);
    }
    RestoreAllTrackedTopmost(L"shutdown");
    RemoveTrayIcon();
    if (g_settingsSrv) { g_settingsSrv->Release(); g_settingsSrv = nullptr; }
    g_input.Release();
    g_entityBridge.SetEnumTraceProvider(nullptr);   // 先摘掉回调，再停线程，避免访问已销毁的 watcher
    g_touchWs.Stop();
    g_entityBridge.Stop();
    pool.Shutdown();
    g_renderer.Shutdown();
    winrt::uninit_apartment();
    // 非 0 = 要求"退出并重建"（kDeskShellLostExit）：独立看门狗子进程会据此拉起新实例重建墙
    return g_processExitCode;
}
