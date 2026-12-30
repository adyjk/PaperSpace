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
    void Push(EntityCommand cmd);

    uint16_t             port_ = 8077;
    uintptr_t            listenSock_ = ~uintptr_t{0};
    std::atomic<bool>    stop_{false};
    std::atomic<bool>    running_{false};
    std::thread          thread_;

    std::mutex           cmdMtx_;
    std::queue<EntityCommand> cmds_;

    mutable std::mutex   stateMtx_;
    Snapshot             snap_;

    std::function<std::string()> enumTrace_;
};

const wchar_t* EntityOwnerName(EntityOwner o);
const wchar_t* EntityPhaseName(EntityPhase p);

}  // namespace ps