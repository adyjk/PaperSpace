#include "interactor.h"

#include <cmath>

#include "common.h"

using namespace DirectX;

namespace ps {

const wchar_t* InputSourceName(InputSource s) {
    return s == InputSource::Model ? L"model" : L"user";
}

namespace {

constexpr float kDragThreshold = 0.01f;   // 10 mm 以内算单击（与旧用户路径一致）

XMFLOAT3 Sub3(const XMFLOAT3& a, const XMFLOAT3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
XMFLOAT3 Add3(const XMFLOAT3& a, const XMFLOAT3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
float Dot3(const XMFLOAT3& a, const XMFLOAT3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// 相机从 (yaw0,pitch0) 转到 (yaw1,pitch1) 时，保持“屏幕坐标不变”的世界向量旋转变换。
// 视图矩阵是 Ry(-yaw)*Rx(pitch)（先偏航后左右轴俯仰），把旧视图系向量变换回新世界系：
//   V0 * V1^-1 = Ry(-yaw0) * Rx(pitch0 - pitch1) * Ry(yaw1)
// 旧写法 Rx(-Δpitch)*Ry(Δyaw) 只有 yaw=0（或纯水平转）才成立：yaw≠0 时俯仰绕的是世界 X 轴而
// 不是相机右轴，偏航越大误差越大，|yaw|≳40° 时上下拖动会让卡片反向移动。
XMMATRIX ViewPreservingRot(float yaw0, float pitch0, float yaw1, float pitch1) {
    return XMMatrixRotationY(-yaw0) * XMMatrixRotationX(pitch0 - pitch1) * XMMatrixRotationY(yaw1);
}

// 卡片朝向：法线指向锚点（用户 = 主体位置，模型 = 实体位置），right 保持水平、不滚转。
// 与原用户拖卡代码逐行等价。
bool FaceAnchor(const XMFLOAT3& center, const XMFLOAT3& anchor, XMFLOAT3& right, XMFLOAT3& up, XMFLOAT3& normal) {
    const XMFLOAT3 dir = Sub3(center, anchor);
    const float hlen2 = dir.x * dir.x + dir.z * dir.z;
    const float dlen = sqrtf(hlen2 + dir.y * dir.y);
    if (!(hlen2 > 1e-8f && dlen > 1e-4f)) return false;
    const XMFLOAT3 n{-dir.x / dlen, -dir.y / dlen, -dir.z / dlen};
    const float rlen = sqrtf(n.x * n.x + n.z * n.z);
    if (rlen < 1e-6f) return false;
    const XMFLOAT3 r{-n.z / rlen, 0.0f, n.x / rlen};
    const XMFLOAT3 u{r.y * n.z - r.z * n.y, r.z * n.x - r.x * n.z, r.x * n.y - r.y * n.x};
    right = r;
    up = u;
    normal = n;
    return true;
}

}  // namespace

void Interactor::BeginFrame(const FrameContext& fc) {
    fc_ = fc;
}

void Interactor::CancelGrab(int si, SceneGraph& scene, bool releaseClaim) {
    Grab& gr = grab_[si];
    InteractorState& st = state_[si];
    if (!gr.active) {
        st.dragging = false;
        return;
    }
    const int idx = scene.IndexOf(gr.hwnd);
    if (idx >= 0) {
        Card* c = scene.At(idx);
        if (releaseClaim && c && c->claim == gr.owner) {
            scene.TrySetDragging(idx, false, gr.owner);
            scene.ReleaseClaim(idx, gr.owner);
        }
    }
    gr = Grab{};
    st.dragging = false;
}

void Interactor::Submit(const PointerSample& s, SceneGraph& scene) {
    const int si = static_cast<int>(s.source);
    InteractorState& st = state_[si];
    Grab& gr = grab_[si];
    const CardClaim who = (s.source == InputSource::User) ? CardClaim::User : CardClaim::Model;
    const wchar_t* name = InputSourceName(s.source);

    if (!s.valid) {
        if (gr.active) CancelGrab(si, scene, true);
        if (st.hover >= 0) {
            Logf(L"[pick] src=%s card=-1", name);
        }
        st.valid = false;
        st.hover = -1;
        st.pick = PickResult{};
        st.rayOrigin = {};
        st.rayDir = {1.0f, 0.0f, 0.0f};
        st.down = false;
        st.dragging = false;
        st.blocked = false;
        return;
    }

    st.valid = true;
    st.rayOrigin = s.origin;
    const XMVECTOR d = XMLoadFloat3(&s.dir);
    const float dlen = XMVectorGetX(XMVector3Length(d));
    XMFLOAT3 dir = s.dir;
    if (dlen > 1e-6f) {
        const XMVECTOR dn = XMVectorScale(d, 1.0f / dlen);
        XMStoreFloat3(&dir, dn);
    }
    st.rayDir = dir;
    st.pick = scene.Pick(s.origin, dir);
    ++st.pickCount;
    st.down = s.lmbDown;

    const int newHover = st.pick.index;
    if (newHover != st.hover) {
        st.hover = newHover;
        if (newHover >= 0) {
            const Card* c = scene.At(newHover);
            Logf(L"[pick] src=%s card=%d hwnd=%p t=%.3f \"%s\"", name, newHover,
                 c ? c->hwnd : nullptr, st.pick.t,
                 c ? c->title.substr(0, 24).c_str() : L"");
        } else {
            Logf(L"[pick] src=%s card=-1", name);
        }
    }

    // 已经在拖动：若卡片消失或所有权被用户抢走，立即停止模型写入（不覆盖用户）。
    if (gr.active) {
        const int idx = scene.IndexOf(gr.hwnd);
        Card* c = idx >= 0 ? scene.At(idx) : nullptr;
        if (!c) {
            Logf(L"[claim] cancel card gone by=%s", name);
            gr = Grab{};
            st.dragging = false;
            if (s.source == InputSource::Model) st.blocked = true;
        } else if (c->claim != who) {
            Logf(L"[claim] lost card=%d by=%s (held by %s)", idx, name,
                 c->claim == CardClaim::User ? L"user" : L"other");
            gr = Grab{};
            st.dragging = false;
            if (s.source == InputSource::Model) st.blocked = true;
        }
    }

    // 按下沿：经卡片所有权闸门；用户永远可拿，模型遇到用户持有被拒并标 blocked。
    if (s.lmbPressed) {
        st.blocked = false;
        if (st.pick.index >= 0) {
            if (scene.TryClaim(st.pick.index, who)) {
                const Card& c = scene.Cards()[static_cast<size_t>(st.pick.index)];
                const XMFLOAT3 anchor = (s.source == InputSource::User) ? fc_.userPos : fc_.modelPos;
                gr = Grab{};
                gr.active = true;
                gr.owner = who;
                gr.hwnd = c.hwnd;
                gr.startCenter = c.center;
                gr.anchorStart = anchor;
                gr.offset = Sub3(c.center, anchor);
                gr.startCamPos = fc_.camPos;
                gr.startYaw = gr.lastYaw = fc_.camYaw;
                gr.startPitch = gr.lastPitch = fc_.camPitch;
                gr.dragPlanePoint = st.pick.point;
                gr.dragPlaneNormal = dir;
                gr.modelLastHit = st.pick.point;
                scene.TrySetDragging(st.pick.index, true, who);
                st.dragging = true;
                Logf(L"[claim] hold card=%d hwnd=%p by=%s", st.pick.index, c.hwnd, name);
                Logf(L"[press] src=%s card=%d t=%.3f", name, st.pick.index, st.pick.t);
            } else if (s.source == InputSource::Model) {
                st.blocked = true;
                Logf(L"[claim] deny card=%d by=model reason=user-held", st.pick.index);
            }
        } else {
            Logf(L"[press] src=%s card=-1 (miss)", name);
        }
    }

    // 拖动中（按住）：两个来源共用同一份 Grab 状态和写闸门，只是位移来源不同。
    if (gr.active && s.lmbDown) {
        const int idx = scene.IndexOf(gr.hwnd);
        if (idx >= 0) {
            Card* c = scene.At(idx);
            if (c && c->claim == who) {
                XMFLOAT3 base = gr.startCenter;
                XMFLOAT3 pan = gr.pan;
                XMFLOAT3 step{0.0f, 0.0f, 0.0f};
                const XMFLOAT3 anchor = (s.source == InputSource::User) ? fc_.userPos : fc_.modelPos;

                if (s.source == InputSource::User) {
                    // 旧用户拖卡逻辑：主体转头/俯仰带动卡片随视野旋转 + 鼠标位移在视平面跟手。
                    // 旋转改为精确相机系（Ry(-y0)·Rx(p0-p1)·Ry(y1)，绕相机右轴俯仰）：
                    // 以按下瞬间的相机为基准，保持卡片在屏幕上的位置不随相机转动而漂移/反向。
                    const XMMATRIX rot =
                        ViewPreservingRot(gr.startYaw, gr.startPitch, fc_.camYaw, fc_.camPitch);
                    const XMFLOAT3 rel = Sub3(gr.startCenter, gr.startCamPos);
                    XMFLOAT3 relRot{};
                    XMStoreFloat3(&relRot, XMVector3TransformNormal(XMLoadFloat3(&rel), rot));
                    base = Add3(fc_.camPos, relRot);

                    const XMMATRIX drot =
                        ViewPreservingRot(gr.lastYaw, gr.lastPitch, fc_.camYaw, fc_.camPitch);
                    XMStoreFloat3(&pan, XMVector3TransformNormal(XMLoadFloat3(&gr.pan), drot));

                    if (s.dxPixels != 0.0f || s.dyPixels != 0.0f) {
                        const float depth = (base.x - fc_.camPos.x) * fc_.camFwd.x +
                                            (base.y - fc_.camPos.y) * fc_.camFwd.y +
                                            (base.z - fc_.camPos.z) * fc_.camFwd.z;
                        const float wpp = 2.0f * fabsf(depth) * fc_.tanHalfX / static_cast<float>(fc_.vpW);
                        if (wpp > 0.0f) {
                            const float sy = sinf(fc_.camYaw), cy = cosf(fc_.camYaw);
                            const float sp = sinf(fc_.camPitch), cp = cosf(fc_.camPitch);
                            const XMFLOAT3 right{cy, 0.0f, -sy};
                            const XMFLOAT3 up{-sy * sp, cp, -cy * sp};
                            const float moveX = s.dxPixels * wpp;
                            const float moveY = -s.dyPixels * wpp;
                            step = {right.x * moveX + up.x * moveY,
                                    right.y * moveX + up.y * moveY,
                                    right.z * moveX + up.z * moveY};
                        }
                    }
                    gr.lastYaw = fc_.camYaw;
                    gr.lastPitch = fc_.camPitch;
                } else {
                    // 模型：射线与拖动平面求交，交点本帧位移就是卡片面内位移。
                    const float denom = Dot3(dir, gr.dragPlaneNormal);
                    if (fabsf(denom) > 1e-5f) {
                        const XMFLOAT3 toPlane = Sub3(gr.dragPlanePoint, s.origin);
                        const float t = Dot3(toPlane, gr.dragPlaneNormal) / denom;
                        if (t > 0.0f) {
                            const XMFLOAT3 hit{s.origin.x + dir.x * t, s.origin.y + dir.y * t,
                                               s.origin.z + dir.z * t};
                            step = Sub3(hit, gr.modelLastHit);
                            gr.modelLastHit = hit;
                        }
                    }
                }

                const XMFLOAT3 cand = Add3(Add3(base, pan), step);
                if (!gr.moved) {
                    const XMFLOAT3 dd = Sub3(cand, gr.startCenter);
                    if (Dot3(dd, dd) > kDragThreshold * kDragThreshold) gr.moved = true;
                }
                if (gr.moved) {
                    pan = Add3(pan, step);
                    gr.pan = pan;
                    const XMFLOAT3 nc = Add3(base, pan);
                    SetCardCenter(idx, nc, s.source, scene);   // 唯一写路径，模型直设也走它
                }
            }
        }
    }

    // 松开沿（未按住且 Grab 还在）：结算拖动或标记单击。
    if (gr.active && !s.lmbDown) {
        const int idx = scene.IndexOf(gr.hwnd);
        Card* c = idx >= 0 ? scene.At(idx) : nullptr;
        const bool wasMoved = gr.moved;
        const HWND hwnd = gr.hwnd;
        if (c && c->claim == who) {
            scene.TrySetDragging(idx, false, who);
            scene.ReleaseClaim(idx, who);
        }
        if (wasMoved) {
            if (c) {
                Logf(L"[drag] dropped hwnd=%p center=(%.3f, %.3f, %.3f) by=%s", hwnd, c->center.x,
                     c->center.y, c->center.z, name);
            }
        } else if (idx >= 0) {
            pendingClick_[si] = idx;
            Logf(L"[click] src=%s card=%d (release without drag)", name, idx);
        }
        gr = Grab{};
        st.dragging = false;
        st.blocked = false;
    } else if (!gr.active && s.lmbReleased) {
        st.blocked = false;   // 被拒后松开按键：blocked 只持续到本次按下结束
    }
}

void Interactor::EndFrame(SceneGraph& scene, float dt) {
    // 全工程唯一调用 SceneGraph::Update 的地方：两个来源的 hover 同时生效、互不覆盖。
    scene.Update(dt, state_[static_cast<int>(InputSource::User)].hover,
                 state_[static_cast<int>(InputSource::Model)].hover);
}

int Interactor::TakeClick(InputSource s) {
    const int si = static_cast<int>(s);
    const int idx = pendingClick_[si];
    pendingClick_[si] = -1;
    return idx;
}

bool Interactor::AnyDragging() const {
    return grab_[0].active || grab_[1].active;
}

// 唯一写路径：claim 校验 → 写中心 → 朝“手/眼”锚点重算基向量 → 标 pinned。
// 用户射线拖动和模型直接设定目标中心都调它，避免两条写路径各加一套约束后分叉。
bool Interactor::SetCardCenter(int index, const XMFLOAT3& center, InputSource src, SceneGraph& scene) {
    const CardClaim who = (src == InputSource::User) ? CardClaim::User : CardClaim::Model;
    if (index < 0 || index >= static_cast<int>(scene.Cards().size())) return false;
    if (!scene.TrySetCenter(index, center, who)) return false;
    const XMFLOAT3 anchor = (src == InputSource::User) ? fc_.userPos : fc_.modelPos;
    XMFLOAT3 r{}, u{}, n{};
    if (FaceAnchor(center, anchor, r, u, n)) scene.TrySetBasis(index, r, u, n, who);
    scene.TrySetPinned(index, true, who);
    return true;
}

}  // namespace ps