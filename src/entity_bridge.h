#pragma once

// 模型实体（第二实体）桥：PaperSpace 渲染线程 ↔ 本机回环 HTTP 控制端。
// 渲染线程每帧排空命令队列并发布实体状态；HTTP 线程只碰互斥量保护的队列/快照，不碰 D3D/窗口。
// 协议（127.0.0.1:8077）：
//   GET  /entity/state    -> 当前实体 owner/phase/pos/focused_card/cards
//   POST /entity/move     -> {"x","y","z"} 或 {"card":N,"u":0,"v":0,"standoff":0.42,"duration":0.55}
//   POST /entity/aim      -> {"card":N}（N=-1 清除）
//   POST /entity/owner    -> {"owner":"local"|"cloud"|"none"}
//   POST /entity/press    -> 在模型当前指向的卡片上按下（可带 card/hwnd/u/v 先改指向）；进入同一套 Pick/拖动路径
//   POST /entity/release  -> 松开模型按键；未移动则算单击
//   POST /entity/activate -> {"card":N} 或 {"hwnd":N}（只激活场景内已有卡片对应真实窗口；内部走 ActivateWindow）
//   POST /entity/stop     -> 停住移动
//   POST /entity/reset    -> 回到初始位置并清焦点
//
// 触控串流（手机透明手势层，v1，与 /entity/* 完全独立）：
//   GET  /touch/state     -> mode/yaw/pitch/pos/w/h/ray_on_card 快照
//   POST /touch/look      -> {"dx","dy"} 相对位移转头（场景/射线模式）
//   POST /touch/move      -> {"forward","right","up","ms"} 限时摇杆移动（仅场景模式）
//   POST /touch/pointer   -> {"x","y"} 射线虚拟光标目标（仅射线模式）
//   POST /touch/button    -> {"x","y","button","action","notches"} 场景进入射线 / 射线合成原生按键
//   POST /touch/back      -> {} 射线退回场景
// 所有 POST 只做解析+入队并立即返回 {"ok":true,"queued":true}，不等待渲染线程；
// 渲染线程在主循环排空这些命令。hit/card 等执行结果由 /touch/state 间接反映。

#include <DirectXMath.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

namespace ps {

enum class EntityOwner : int { None = 0, Local = 1, Cloud = 2 };
enum class EntityPhase : int { Idle = 0, Moving = 1, Aiming = 2, Acting = 3, Blocked = 4, Paused = 5 };

enum class TouchButton : int { Left = 0, Right = 1, Middle = 2, Wheel = 3 };
enum class TouchAction : int { Down = 0, Up = 1, Click = 2, Wheel = 3 };

struct TouchCommand {
    enum class Type { Look, Move, Pointer, Button, Back };
    Type        type = Type::Back;
    // Look: dx/dy；Pointer/Button: x/y（归一化客户区 0..1）；Move: forward/right/up + ms
    float       dx = 0.0f, dy = 0.0f;
    float       x = 0.0f, y = 0.0f;
    float       forward = 0.0f, right = 0.0f, up = 0.0f;
    int         ms = 0;
    TouchButton button = TouchButton::Left;
    TouchAction action = TouchAction::Click;
    int         notches = 0;
};

struct TouchState {
    int   mode = 0;                 // 0 scene / 1 ray / 2 settings
    float yawDeg = 0.0f, pitchDeg = 0.0f;
    float pos[3] = {0.0f, 0.0f, 0.0f};
    int   w = 1, h = 1;
    bool  rayOnCard = false;
};

struct EntityCardRef {
    int           index = -1;
    uintptr_t     hwnd = 0;
    std::wstring  title;
    float         x = 0.0f, y = 0.0f, z = 0.0f;
    bool          popup = false;   // 浮层（对话框/菜单）不占墙格，只挂在父卡上
};

struct EntityCommand {
    enum class Type { MoveTo, MoveToCard, AimCard, AimHwnd, SetOwner, Stop, Reset, Press, Release, Activate };
    Type          type = Type::Stop;
    float         x = 0.0f, y = 0.0f, z = 0.0f;
    float         u = 0.0f, v = 0.0f;       // 相对卡片中心的归一化偏移（-0.5..0.5）
    float         standoff = 0.42f;         // 实体停在卡片前方多少米
    float         duration = 0.55f;
    int           card = -1;
    uintptr_t     hwnd = 0;
    EntityOwner   owner = EntityOwner::Local;
};

class EntityBridge {
public:
    bool Start(uint16_t port = 8077);
    void Stop();
    uint16_t Port() const { return port_; }
    bool Running() const { return running_.load(); }

    // 渲染线程调用：取出所有已入队的控制命令
    bool PopCommand(EntityCommand& out);

    // 渲染线程调用：发布当前实体快照供 GET /entity/state 读取
    void Publish(uint64_t seq, EntityOwner owner, EntityPhase phase,
                 const DirectX::XMFLOAT3& pos, const DirectX::XMFLOAT3& target, bool moving,
                 uintptr_t focusedHwnd, int focusedIndex, const std::wstring& focusedTitle,
                 const std::vector<EntityCardRef>& cards);

    // ---- 触控通道（与 /entity/* 的队列/快照完全独立）----
    // 渲染线程调用：取出所有已入队的触控命令
    bool PopTouchCommand(TouchCommand& out);
    // 渲染线程调用：发布触摸状态快照供 GET /touch/state 读取
    void PublishTouch(const TouchState& state);

    enum class TouchParse { NotTouch, Ok, Bad };
    // 纯解析（不碰渲染状态），供 HTTP 路由和 --touch-api-selftest 共用。
    // NotTouch=不是 /touch/* POST 路由；Ok=out 已填好；Bad=err 给出原因。
    static TouchParse ParseTouchRequest(const std::string& path, const std::string& body,
                                        TouchCommand& out, std::string& err);

    // GET /debug/enum-trace 的取数回调（窗口枚举决策最近 200 条），由 main 在启动时挂上。
    void SetEnumTraceProvider(std::function<std::string()> fn) { enumTrace_ = std::move(fn); }

private:
    struct Snapshot {
        uint64_t          seq = 0;
        EntityOwner       owner = EntityOwner::Local;
        EntityPhase       phase = EntityPhase::Idle;
        DirectX::XMFLOAT3 pos{};
        DirectX::XMFLOAT3 target{};
        bool              moving = false;
        uintptr_t         focusedHwnd = 0;
        int               focusedIndex = -1;
        std::wstring      focusedTitle;
        std::vector<EntityCardRef> cards;
    };

    void ServerLoop();
    void HandleClient(uintptr_t sock);
    std::string SnapshotJson() const;
    std::string TouchStateJson() const;
    void Push(EntityCommand cmd);
    void PushTouch(TouchCommand cmd);

    uint16_t             port_ = 8077;
    uintptr_t            listenSock_ = ~uintptr_t{0};
    std::atomic<bool>    stop_{false};
    std::atomic<bool>    running_{false};
    std::thread          thread_;

    std::mutex           cmdMtx_;
    std::queue<EntityCommand> cmds_;

    mutable std::mutex   stateMtx_;
    Snapshot             snap_;

    std::mutex           touchCmdMtx_;
    std::queue<TouchCommand> touchCmds_;

    mutable std::mutex   touchStateMtx_;
    TouchState           touchSnap_;

    std::function<std::string()> enumTrace_;
};

const wchar_t* EntityOwnerName(EntityOwner o);
const wchar_t* EntityPhaseName(EntityPhase p);

// --touch-api-selftest：不建壳、不读设置，起一个临时回环端口验证 JSON 解析/命令队列/
// 状态快照/HTTP 路由，并顺带确认 /entity/* 路由与队列未被改动。通过返回 0，失败返回 1。
int RunTouchApiSelfTest();

}  // namespace ps
