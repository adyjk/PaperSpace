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
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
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
#include "interactor.h"
#include "renderer.h"
#include "scene_graph.h"
#include "screenshot.h"
#include "user_settings.h"
#include "window_watcher.h"

using namespace ps;
using namespace DirectX;
using DirectX::XMFLOAT3;
using DirectX::XMMATRIX;
using DirectX::XMVECTOR;

namespace {

constexpr wchar_t kClassName[]  = L"PaperSpaceShell";
constexpr UINT    kHotkeyToggle = 1;   // Ctrl+Alt+Space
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
bool           g_toggleView = false;
bool           g_firstPerson = false;   // false = 第三人称（默认）
bool           g_selfTest = false;      // --entity-selftest：固定初始相机/忽略输入，用于自动截图验收实体
int            g_wheelAccum = 0;
bool           g_appActive = false;      // 已把某个真实窗口叫到前台，正在用原版鼠标操作它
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

inline bool KeyDown(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
inline float Clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// 退出键/截图键使用“精确修饰键匹配”：默认单键不会被额外修饰键误触发，
// 组合键也只有在修饰键完全一致时才算按下。
bool ExactModsMatch(const ps::KeyBinding& b, bool ctrlHeld, bool altHeld, bool shiftHeld) {
    const unsigned cur = (ctrlHeld ? ps::kBindingModCtrl : 0u) |
                         (altHeld ? ps::kBindingModAlt : 0u) |
                         (shiftHeld ? ps::kBindingModShift : 0u);
    return b.vk != 0 && cur == b.mods;
}

bool KeyHeldExactAsync(const ps::KeyBinding& b) {
    if (b.vk == 0) return false;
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
        r.x = c.center.x; r.y = c.center.y; r.z = c.center.z;
        cards.push_back(std::move(r));
    }
    g_entityBridge.Publish(g_entity.seq, g_entity.owner, g_entity.phase, g_entity.pos, g_entity.targetPos,
                           g_entity.moving, reinterpret_cast<uintptr_t>(g_entity.focusHwnd),
                           g_entity.focusIndex, g_entity.focusTitle, cards);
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
void BringShellFront() {
    ShowWindow(g_shell, SW_SHOW);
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

void ToggleShell() {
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

// 激活真实窗口：Release 光标（剪切解除、系统鼠标恢复显示）→ SetForegroundWindow(目标)
// （此刻本进程仍在前台，不会被前台锁拒）→ 隐藏壳。之后用户在真实窗口里用原版鼠标/键盘操作
// （桌面逻辑）；按 ESC 退出十字键/操作状态，回到普通桌面逻辑，再按一次 ESC 才退出程序。
void ActivateWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return;
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    g_mode = InputMode::Scene;
    g_ptrDragHwnd = nullptr;
    g_input.Release();
    const BOOL ok = SetForegroundWindow(hwnd);
    ShowWindow(g_shell, SW_HIDE);
    g_shellShown = false;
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
    g_appActive = false;
    g_mode = InputMode::Scene;
    g_ptrDragHwnd = nullptr;
    g_shellShown = true;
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

LRESULT CALLBACK RayMouseProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && !g_rayOnCard.load()) {
        switch (wp) {
        case WM_LBUTTONDOWN: case WM_LBUTTONUP:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP:
        case WM_MOUSEWHEEL:  case WM_MOUSEHWHEEL:
            return 1;   // 虚拟光标没落在卡片上：不把按键/滚轮漏给真实桌面上的旧目标窗口
        default: break;
        }
    }
    return CallNextHookEx(g_rayMouseHook, code, wp, lp);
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

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_HOTKEY:
        // 射线模式下前台是目标窗口、热键会进目标；此处只处理 3D/桌面逻辑下的呼出/隐藏
        if (wp == kHotkeyToggle && g_mode != InputMode::RayPointer) ToggleShell();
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
                    EnterSettings(L"ESC in 3D");   // 3D 第一下：先进入设置页（固定保留）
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
        return 0;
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
    kSetKeyBase = 60,   // 60..71 = 前/后/左/右/上/下/退出/截图/限窗/进入窗口/重置布局/切换视角 改绑
};
constexpr int kKeyActionCount = 12;   // 0..5 六方向 + 6 退出当前模式 + 7 截图 + 8 光标限窗 + 9 进入窗口 + 10 重置布局 + 11 切换视角

struct SetTabInfo { const wchar_t* title; const wchar_t* sub; const wchar_t* desc; };
constexpr SetTabInfo kSetTabs[5] = {
    {L"场景显示", L"提示 / 准星 / 光束", L"控制场景内叠加的辅助显示，改动立即生效。"},
    {L"操控手感", L"灵敏度 / 映射 / 速度", L"调整转头与移动手感，以及射线指针的映射速度与平滑（0 = 最跟手）。"},
    {L"操作键位", L"方向 / 场景键 / 截图 / 限窗", L"点击「改绑」后按下新按键或组合键（Ctrl / Alt / Shift）；纯 ESC 取消，带修饰键的 ESC 可绑定为组合键。"},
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
        L"进入窗口操作", L"重置卡片布局", L"切换第一/第三人称"};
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
        };
        // 12 项键位：两列 × 6 行紧凑卡片，避免超出设置面板
        const int kColGap = 16, kColW = (rowW - kColGap) / 2;
        const int kY0 = 264, kRowStep = 80, kRowH = 70;
        for (int i = 0; i < kKeyActionCount; ++i) {
            const int col = i / 6, rowIdx = i % 6;
            const int x = rowX + col * (kColW + kColGap);
            const int y = kY0 + rowIdx * kRowStep;
            const int id = kSetKeyBase + i;
            const bool rec = g_keyCaptureActive && g_keyCaptureAction == i;
            const bool hov = hovered(id);
            roundRect(x, y, kColW, kRowH, 14, rec ? RGB(46, 36, 24) : (hov ? cRowHover : cRow),
                      rec ? RGB(245, 158, 11) : RGB(36, 50, 72));
            drawText(rows[i].t, x + 16, y + 6, 262, 24, 17, FW_SEMIBOLD, cText);
            drawText(rows[i].d, x + 16, y + 34, 266, 22, 12, FW_NORMAL, cMuted);
            const int bw = 74, bh = 34, by = y + (kRowH - bh) / 2;
            const int bx = x + kColW - 14 - bw;
            const int cw = 144, cx = bx - 6 - cw;
            roundRect(cx, by, cw, bh, 10, rec ? RGB(70, 42, 12) : RGB(13, 21, 34),
                      rec ? RGB(245, 158, 11) : RGB(52, 72, 102));
            const std::wstring combo = rec ? L"按下新按键…" : ps::FormatBinding(*GetKeyBindingRef(i));
            drawText(combo, cx + 6, by, cw - 12, bh, rec ? 13 : 14, FW_SEMIBOLD,
                     rec ? RGB(253, 186, 116) : cAccent, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            roundRect(bx, by, bw, bh, 10,
                      rec ? RGB(146, 64, 14) : (hov ? RGB(37, 99, 135) : RGB(29, 72, 100)),
                      rec ? RGB(245, 158, 11) : (hov ? cAccent : RGB(48, 110, 145)));
            drawText(rec ? L"录制中" : L"改绑", bx, by, bw, bh, 14, FW_SEMIBOLD, cText,
                     DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            addHit(cx, by, cw + 6 + bw, bh, id);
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
        drawText(L"按 ESC 取消改绑", mx + 36, my + 194, mw - 72, 28, 18, FW_SEMIBOLD, RGB(251, 146, 60));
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
    for (int i = 0; i < kKeyActionCount; ++i) {
        if (i == action) continue;
        const ps::KeyBinding* bp = GetKeyBindingRef(i);
        if (!bp) continue;
        const ps::KeyBinding& b = *bp;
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
        SaveUserSettings(g_settings);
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
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    g_selfTest = wcsstr(GetCommandLineW(), L"--entity-selftest") != nullptr;
    g_furnaceMode = wcsstr(GetCommandLineW(), L"--furnace") != nullptr;
    g_startTick = GetTickCount64();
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
    Logf(L"[settings] loaded hints=%d crosshair=%d beam=%d hoverBorder=%d firstPerson=%d sens=%.2f speed=%.1f fixTopmost=%d keepTray=%d shotMode=%d exitKey=%ls shotKey=%ls confineKey=%ls enterKey=%ls resetKey=%ls viewKey=%ls",
         g_settings.showHint ? 1 : 0, g_settings.showCrosshair ? 1 : 0, g_settings.showRayBeam ? 1 : 0,
         g_settings.showHoverBorder ? 1 : 0, g_settings.firstPerson ? 1 : 0, g_settings.mouseSensDeg,
         g_settings.moveSpeed, g_settings.fixStrayTopmostOnDesktop ? 1 : 0, g_settings.keepInTray ? 1 : 0,
         g_settings.screenshotMode, ps::FormatBinding(g_settings.exitKey).c_str(),
         ps::FormatBinding(g_settings.screenshotKey).c_str(), ps::FormatBinding(g_settings.confineKey).c_str(),
         ps::FormatBinding(g_settings.enterCardKey).c_str(), ps::FormatBinding(g_settings.resetLayoutKey).c_str(),
         ps::FormatBinding(g_settings.toggleViewKey).c_str());
    g_forceRedCard = wcsstr(GetCommandLineW(), L"--selfcheck-red-card") != nullptr;
    g_standalone = wcsstr(GetCommandLineW(), L"--selfcheck-standalone") != nullptr;
    if (const wchar_t* sp = wcsstr(GetCommandLineW(), L"--selfcheck-stall-ms=")) {
        g_testStallMs = _wtoi(sp + wcslen(L"--selfcheck-stall-ms="));
    }
    if (wcsstr(GetCommandLineW(), L"--console")) InitConsole();

    // 单实例：两个实例互抓对方 4K 全屏壳会形成递归镜像 + 双份 WGC 会话白烧 GPU
    HANDLE instMutex = nullptr;
    if (!g_standalone) {
        instMutex = CreateMutexW(nullptr, TRUE, L"Local\\PaperSpace.SingleInstance");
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
    g_scene.Sync(windows);
    pool.Sync(windows);
    for (const auto& c : g_scene.Cards()) {
        Logf(L"[card] slot=%d hwnd=%p kind=%s \"%s\"", c.slot, c.hwnd, WindowKindName(c.kind), c.title.c_str());
    }
    Logf(L"[scene] flat wall at z=2.40 m, 5 cols, card %.1f x %.1f cm, colPitch 64.0 cm, rowPitch %.2f cm, %zu cards",
         SceneGraph::CardWidthM() * 100.0f, SceneGraph::CardHeightM() * 100.0f,
         SceneGraph::SlotPitchY() * 100.0f, g_scene.Cards().size());

    RegisterHotKey(g_shell, kHotkeyToggle, MOD_CONTROL | MOD_ALT, VK_SPACE);
    if (wcsstr(GetCommandLineW(), L"--no-front") == nullptr) BringShellFront();
    if (!g_selfTest) g_input.Capture(g_shell);

    if (!g_entityBridge.Start(8077)) {
        Logf(L"[entity] bridge start failed on 127.0.0.1:8077 (continuing without HTTP control)");
    } else {
        Logf(L"[entity] bridge listening on 127.0.0.1:8077; POST /entity/move|aim|owner, GET /entity/state");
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
    int64_t lastDesktopFollow = lastFrame;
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

        // 用户切了虚拟桌面 → 把壳搬到新桌面，场景不会"留在旧桌面里看不见"
        if (now - lastDesktopFollow >= freq.QuadPart * 3 / 2) {
            lastDesktopFollow = now;
            if (g_shell) ps::FollowCurrentDesktop(g_shell);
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
            g_scene.Sync(windows, activeAnchor);
            // 自检 A：新卡首帧走同一渲染管线读回（启动时已测过初始卡）
            for (size_t ci = 0; ci < g_scene.Cards().size(); ++ci) {
                const Card& c = g_scene.Cards()[ci];
                if (selfCheckSeen.insert(c.hwnd).second) {
                    g_renderer.SelfCheckCardPipeline(L"newcard", static_cast<int>(ci), c.hwnd, g_forceRedCard);
                }
            }
            pool.Sync(windows);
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

        if (!g_shellShown) {
            // 壳隐藏也运行模型交互：用户输入源 invalid（取消用户拖动），模型仍走同一 Pick/闸门。
            FrameContext fch = currentFrameContext();
            g_interactor.BeginFrame(fch);
            PointerSample uoff;
            uoff.source = InputSource::User;
            uoff.valid = false;
            g_interactor.Submit(uoff, g_scene);
            g_interactor.Submit(MakeModelSample(), g_scene);
            g_interactor.EndFrame(g_scene, dt);
            SyncEntityFromInteractor();
            PublishEntityState();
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

        // 指针模式不跑 3D 操控轮询（鼠标/键盘都转发给卡片对应窗口）
        float mdx = 0.0f, mdy = 0.0f;
        if (g_mode == InputMode::Scene && !g_selfTest) {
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

        PointerSample userSample;
        userSample.source = InputSource::User;
        userSample.valid = (g_mode == InputMode::Scene);
        userSample.origin = cam.pos;
        userSample.dir = fwd3;
        const bool userLmb = (g_mode == InputMode::Scene) && !g_selfTest && KeyDown(VK_LBUTTON);
        userSample.lmbDown = userLmb;
        userSample.lmbPressed = userLmb && !g_prevLButton;
        userSample.lmbReleased = !userLmb && g_prevLButton;
        userSample.dxPixels = mdx;
        userSample.dyPixels = mdy;
        // 顺序即仲裁：用户先写，模型后写且被 CardClaim 闸门拒绝；两套状态互不覆盖。
        g_interactor.Submit(userSample, g_scene);
        g_interactor.Submit(MakeModelSample(), g_scene);
        g_interactor.EndFrame(g_scene, dt);
        SyncEntityFromInteractor();
        PublishEntityState();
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
            const long rawDx = g_rawDx.exchange(0);
            const long rawDy = g_rawDy.exchange(0);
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
            g_rayTargetX += static_cast<float>(rawDx) * mapSpeed;
            g_rayTargetY += static_cast<float>(rawDy) * mapSpeed;
            if (g_rayTargetX < 0.0f) g_rayTargetX = 0.0f;
            if (g_rayTargetX > static_cast<float>(w - 1)) g_rayTargetX = static_cast<float>(w - 1);
            if (g_rayTargetY < 0.0f) g_rayTargetY = 0.0f;
            if (g_rayTargetY > static_cast<float>(h - 1)) g_rayTargetY = static_cast<float>(h - 1);
            if (confineOn) ClampPointToScreenQuad(g_rayTargetX, g_rayTargetY, confineQuad);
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
                        } else {
                            RECT wr{};
                            if (GetWindowRect(hitCard->hwnd, &wr)) ClipCursor(&wr);
                        }
                        SetCursorPos(sp.x, sp.y);   // 空白系统光标钉进当前卡片对应真实窗口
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
            // 真实按键：虚拟光标落在卡片上时，空白光标正钉在该窗口的原生位置上，点击/滚轮原生送达；
            // 没落在任何卡片上时由 RayMouseProc 吞掉，避免漏给桌面上的旧窗口。
            const bool lb = KeyDown(VK_LBUTTON);
            if (lb && !g_prevLButton) {
                if (onCard) Logf(L"[ray] physical LMB down (native -> %p popup=%d)",
                                 hitCard ? hitCard->hwnd : g_rayTarget, (hitCard && hitCard->isPopup) ? 1 : 0);
                else Logf(L"[ray] physical LMB down (suppressed: virtual cursor not on card)");
            }
            if (!lb && g_prevLButton) Logf(L"[ray] physical LMB up");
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
        }

        // ---------------- 6. 单击（松开且未拖动）→ 进入真实窗口（选4：不搬/不缩窗口，原生操作，ESC 回 3D）----------------
        // 按下/拖动/松开已在 Submit(userSample) 中与模型共用同一状态机；这里只消费单击结果。
        const int userClick = g_interactor.TakeClick(InputSource::User);
        if (userClick >= 0) {
            Card* c = g_scene.At(userClick);
            if (c) {
                Logf(L"[click] src=user card=%d hwnd=%p -> EnterRayPointer (射线指针模式，ESC 回 3D)", userClick, c->hwnd);
                EnterRayPointer(c, cam, viewTanHalfX, w, h);
            }
        }
        g_prevLButton = userLmb;

        // ---------------- 7. Enter：对悬停卡片进入射线指针模式（ESC 回 3D）----------------
        if (g_enterKey) {
            g_enterKey = false;
            if (hoverCard) {
                Logf(L"[click] src=user-enter card hwnd=%p -> EnterRayPointer", hoverCard->hwnd);
                EnterRayPointer(hoverCard, cam, viewTanHalfX, w, h);
            }
        }
        }   // end else (g_mode == InputMode::Scene)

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
            if (g_mode == InputMode::Scene && g_settings.showHoverBorder) {
                drawBorder(c.hoverBy[0], (c.claim == CardClaim::User && c.dragging) ? hl : nb);
            }
            drawBorder(c.hoverBy[1], entityCol);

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
        g_renderer.EndFrame();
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
    if (watchdog.joinable()) watchdog.join();
    // 射线模式清理：还原系统光标/壳样式/键盘钩子/RawInput，避免异常退出留下空白光标
    if (g_rayKbHook) { UnhookWindowsHookEx(g_rayKbHook); g_rayKbHook = nullptr; }
    if (g_rayMouseHook) { UnhookWindowsHookEx(g_rayMouseHook); g_rayMouseHook = nullptr; }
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
    g_entityBridge.Stop();
    pool.Shutdown();
    g_renderer.Shutdown();
    winrt::uninit_apartment();
    return 0;
}
