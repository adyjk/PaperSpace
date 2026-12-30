#pragma once

// 输入源无关的交互层：用户（准星/鼠标）与模型实体（第二实体）走同一套
// Pick → 悬停 → 按下 → 拖动 → 松开 → 点击 状态机，只是各自持有独立的
// 射线、hover/pressed 状态和拖拽 Grab；卡片写入统一经过 CardClaim 闸门。

#include <windows.h>
#include <DirectXMath.h>

#include <cstdint>

#include "scene_graph.h"

namespace ps {

enum class InputSource : int { User = 0, Model = 1, Count = 2 };

const wchar_t* InputSourceName(InputSource s);

// 每帧提交给交互层的一个输入采样。origin/dir 已是世界空间射线。
struct PointerSample {
    InputSource        source = InputSource::User;
    bool               valid = false;          // false = 本帧该输入源不参与（壳隐藏 / 指针模式 / 无目标）
    DirectX::XMFLOAT3  origin{};
    DirectX::XMFLOAT3  dir{1.0f, 0.0f, 0.0f};
    bool               lmbDown = false;
    bool               lmbPressed = false;     // 按下沿（由输入源维护）
    bool               lmbReleased = false;    // 抬起沿
    float              dxPixels = 0.0f;        // 仅用户：本帧鼠标相对位移（拖卡 wpp 换算）
    float              dyPixels = 0.0f;
};

// 一帧的共享上下文：用户相机/主体、模型实体位置、视口参数。
struct FrameContext {
    DirectX::XMFLOAT3 userPos{};
    DirectX::XMFLOAT3 camPos{};
    float             camYaw = 0.0f;
    float             camPitch = 0.0f;
    DirectX::XMFLOAT3 camFwd{0.0f, 0.0f, 1.0f};
    DirectX::XMFLOAT3 modelPos{};
    float             tanHalfX = 0.5f;
    int               vpW = 1;
    int               vpH = 1;
};

struct InteractorState {
    bool              valid = false;
    DirectX::XMFLOAT3 rayOrigin{};
    DirectX::XMFLOAT3 rayDir{};
    PickResult        pick{};
    int               hover = -1;
    bool              down = false;
    bool              dragging = false;
    bool              blocked = false;          // 模型按下时卡片被用户持有
    unsigned long long pickCount = 0;           // 验收：该来源走了多少次 SceneGraph::Pick
};

struct Grab {
    bool              active = false;
    CardClaim         owner = CardClaim::Free;
    HWND              hwnd = nullptr;
    DirectX::XMFLOAT3 startCenter{};
    DirectX::XMFLOAT3 anchorStart{};
    DirectX::XMFLOAT3 offset{};                 // startCenter − anchor
    DirectX::XMFLOAT3 startCamPos{};            // 按下瞬间相机位置（拖卡基准：startCenter − startCamPos）
    DirectX::XMFLOAT3 pan{};
    float             startYaw = 0.0f;
    float             startPitch = 0.0f;
    float             lastYaw = 0.0f;
    float             lastPitch = 0.0f;
    bool              moved = false;
    // 模型拖卡：射线与过按下命中点、垂直按下射线的拖动平面求交，交点位移即卡片位移
    DirectX::XMFLOAT3 dragPlanePoint{};
    DirectX::XMFLOAT3 dragPlaneNormal{};
    DirectX::XMFLOAT3 modelLastHit{};
};

class Interactor {
public:
    void BeginFrame(const FrameContext& fc);
    // 唯一的交互入口；每帧固定先 Submit(User) 再 Submit(Model)。
    void Submit(const PointerSample& s, SceneGraph& scene);
    // 结算双来源悬停动画；全工程唯一调用 SceneGraph::Update 的地方。
    void EndFrame(SceneGraph& scene, float dt);

    // 松开且未拖动 = 单击；由 main 取走并执行原有激活逻辑（用户/模型共用同一判定）。
    int TakeClick(InputSource s);
    const InteractorState& State(InputSource s) const { return state_[static_cast<int>(s)]; }
    bool AnyDragging() const;

    // 强制让位（GuardTick 用）：用户抢卡 / 目标卡消失 / TTL 到期 / 驱动端断开时，
    // 必须真的把 Grab 拆掉，不能只清意图——CardClaim 管“卡归谁”，管不到“手还按着”，
    // 只清意图会留下拖拽残影。
    void ForceRelease(InputSource s, SceneGraph& scene) {
        CancelGrab(static_cast<int>(s), scene, true);
        state_[static_cast<int>(s)].down = false;
        state_[static_cast<int>(s)].dragging = false;
    }
    const Grab& GrabOf(InputSource s) const { return grab_[static_cast<int>(s)]; }

    // 单一写路径：任何“把卡片搬到某个中心”的写入都必须走这里（用户拖拽 / 模型直设共用同一套
    // claim 校验 + 朝相机基向量重算 + pinned 标记）。谁再绕过它直接 TrySetCenter，就等于开了后门。
    // 返回 false = 被闸门拒绝（claim 不归你 / 索引越界）。
    bool SetCardCenter(int index, const DirectX::XMFLOAT3& center, InputSource src, SceneGraph& scene);

private:
    void CancelGrab(int si, SceneGraph& scene, bool releaseClaim);
    FrameContext      fc_{};
    InteractorState   state_[2]{};
    Grab              grab_[2]{};
    int               pendingClick_[2] = {-1, -1};
};

}  // namespace ps