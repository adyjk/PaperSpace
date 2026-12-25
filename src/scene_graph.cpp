#include "scene_graph.h"

#include <algorithm>
#include <cmath>

#include "common.h"

using namespace DirectX;

namespace ps {

namespace {

// 平面墙布局：卡片是平的矩形 quad，全部平行贴在 z = kWallZ 的竖直平面上，不做任何弯曲。
constexpr int   kCols    = 5;
const float kCardW   = 0.60f;                  // 世界尺寸 0.60 m 宽
const float kCardH   = kCardW * 9.0f / 16.0f;  // 0.3375 m 高（16:9）
constexpr float kGap     = 0.04f;              // 卡片间距
constexpr float kColPitch = kCardW + kGap;     // 0.64 m
const float kRowPitch = kCardH + kGap;         // 0.3775 m
constexpr float kBaseY   = 0.52f;              // 第 0 行中心高度 = 初始相机高度（准星正对）
constexpr float kWallZ   = 2.40f;              // 墙所在平面

constexpr float kBaseCardH = 0.3375f;           // 16:9 基准高（0.60 m 宽时）
constexpr float kMaxPortraitH = 0.80f;          // 竖屏窗口最高 0.80 m
constexpr float kMinAspect = 0.30f, kMaxAspect = 4.0f;

float ClampAspect(float a) {
    if (!(a > 0.0f)) return 16.0f / 9.0f;
    return a < kMinAspect ? kMinAspect : (a > kMaxAspect ? kMaxAspect : a);
}

// 未缩放的卡片尺寸（layoutScale_ = 1 时）
void CardDims(float aspect, float& w, float& h) {
    const float a = ClampAspect(aspect);
    if (a >= 16.0f / 9.0f) {
        w = kCardW;
        h = w / a;
    } else if (a >= 1.0f) {
        h = kBaseCardH;
        w = h * a;
    } else {
        w = kBaseCardH;
        h = w / a;
        if (h > kMaxPortraitH) {
            h = kMaxPortraitH;
            w = h * a;
        }
    }
}

// 初始相机的可见范围：相机在 z=-0.90、y=0.52，到墙(z=2.40)距离 3.30 m；
// tanHalfX=0.50，16:9 屏幕 tanHalfY=0.28125。留 6%/10% 边距。
constexpr float kViewDist   = 3.30f;
constexpr float kViewTanX   = 0.50f;
constexpr float kHalfViewW  = kViewDist * kViewTanX * 0.94f;                    // 1.551 m
constexpr float kHalfViewH  = kViewDist * kViewTanX * (9.0f / 16.0f) * 0.90f;   // 0.836 m
constexpr float kBaseCenterY = 0.52f;

}  // namespace

// 卡片尺寸按真实窗口宽高比 aspect 算，纹理铺到卡片上是 1:1 比例，不拉伸变形：
//   a >= 16:9  ：宽 0.60 m，高 = 0.60 / a（超宽窗更矮）
//   1 <= a < 16:9：高 0.3375 m，宽 = 0.3375 * a
//   a < 1（竖屏）：宽 0.3375 m，高 = 0.3375 / a，最高 0.80 m（再瘦就按高 0.80 缩窄）
// 最后再乘整墙自适应缩放 layoutScale_。
void SceneGraph::ApplySize(Card& c) {
    float w, h;
    CardDims(c.aspect, w, h);
    c.halfW = w * 0.5f * layoutScale_;
    c.halfH = h * 0.5f * layoutScale_;
}

float SceneGraph::SlotPitchY()  { return kRowPitch; }
float SceneGraph::CardWidthM()  { return kCardW; }
float SceneGraph::CardHeightM() { return kCardH; }

SceneGraph::SceneGraph() = default;

void SceneGraph::PlaceAtSlot(Card& c, int slot) {
    const int col = slot % kCols;
    const int row = slot / kCols;
    // 列以 x = 0 对称；行中心由 RelayoutSlots 计算（此处先按单行基准，RelayoutSlots 会立刻重排）
    c.center = {(static_cast<float>(col) - 2.0f) * kColPitch * layoutScale_, kBaseCenterY - row * kRowPitch * layoutScale_, kWallZ};
    c.right  = {1.0f, 0.0f, 0.0f};
    c.up     = {0.0f, 1.0f, 0.0f};
    c.normal = {0.0f, 0.0f, -1.0f};   // 朝 -Z，即朝向玩家来的方向
    ApplySize(c);
    c.slot   = slot;
}

// 平墙布局：按每行最高卡片算行高；整块墙以初始视点高度 kBaseCenterY 为垂直中心上下对称铺开，
// 行数/列数在初始视野里放不下时按比例缩小（layoutScale_），保证所有卡片一进来就在画面里。
void SceneGraph::RelayoutSlots() {
    if (cards_.empty()) return;
    int maxSlot = 0;
    for (const auto& c : cards_) maxSlot = std::max(maxSlot, c.slot);
    const int cols = std::min(static_cast<int>(kCols), static_cast<int>(cards_.size()));
    const int rows = maxSlot / kCols + 1;

    std::vector<float> rowH(static_cast<size_t>(rows), kBaseCardH);
    for (const auto& c : cards_) {
        const int r = c.slot / kCols;
        float w, h;
        CardDims(c.aspect, w, h);
        rowH[r] = std::max(rowH[r], h);
    }
    float totalH = -kGap;
    for (float h : rowH) totalH += h + kGap;
    const float totalW = cols * kColPitch - kGap;

    float s = 1.0f;
    if (totalW > 2.0f * kHalfViewW) s = std::min(s, 2.0f * kHalfViewW / totalW);
    if (totalH > 2.0f * kHalfViewH) s = std::min(s, 2.0f * kHalfViewH / totalH);
    if (s < 0.30f) s = 0.30f;
    layoutScale_ = s;

    float y = kBaseCenterY + totalH * s * 0.5f;
    std::vector<float> yOf(static_cast<size_t>(rows), kBaseCenterY);
    for (int r = 0; r < rows; ++r) {
        yOf[r] = y - rowH[r] * s * 0.5f;
        y -= (rowH[r] + kGap) * s;
    }

    for (auto& c : cards_) {
        ApplySize(c);
        if (c.pinned || c.dragging) continue;
        const int col = c.slot % kCols;
        const int row = c.slot / kCols;
        c.center = {(static_cast<float>(col) - 2.0f) * kColPitch * s, yOf[row], kWallZ};
        c.right  = {1.0f, 0.0f, 0.0f};
        c.up     = {0.0f, 1.0f, 0.0f};
        c.normal = {0.0f, 0.0f, -1.0f};
    }
    Logf(L"[scene] layout cards=%zu rows=%d cols=%d layoutScale=%.2f totalH=%.2fm (view H=%.2fm)",
         cards_.size(), rows, cols, s, totalH * s, 2.0f * kHalfViewH);
}

void SceneGraph::Sync(const std::vector<WindowInfo>& windows) {
    // 移除已消失/不再列出的卡
    cards_.erase(std::remove_if(cards_.begin(), cards_.end(),
                                [&](const Card& c) {
                                    for (const auto& w : windows)
                                        if (w.hwnd == c.hwnd) return false;
                                    return true;
                                }),
                 cards_.end());

    // 更新已有卡 + 新卡入槽。新窗口一律插到最前（slot 0 = 左上角、初始准星正对的格子），
    // 现有卡片顺延一格：槽位排在队尾时新卡会落到当前视野下面（第 2/3 行，屏幕外）看不见。
    bool needLayout = false;
    std::vector<size_t> newIdx;
    for (size_t wi = 0; wi < windows.size(); ++wi) {
        const auto& w = windows[wi];
        const int fw = w.frame.right - w.frame.left;
        const int fh = w.frame.bottom - w.frame.top;
        const float aspect = (fw > 0 && fh > 0) ? (static_cast<float>(fw) / static_cast<float>(fh)) : (16.0f / 9.0f);
        Card* existing = Find(w.hwnd);
        if (existing) {
            existing->title = w.title;
            existing->kind = w.kind;
            existing->capturable = w.capturable;
            existing->frame = w.frame;
            if (fabsf(aspect - existing->aspect) > 0.01f) {   // 窗口被改大小时卡片跟着换比例
                existing->aspect = aspect;
                ApplySize(*existing);
                needLayout = true;
            }
            continue;
        }
        newIdx.push_back(wi);
    }
    if (!newIdx.empty()) {
        // 能抓帧的新窗口插最前；最小化灰卡（没有画面）排到队尾，不抢视线
        std::vector<size_t> ordered;
        for (size_t k : newIdx) if (windows[k].capturable) ordered.push_back(k);
        const int nLive = static_cast<int>(ordered.size());
        for (size_t k : newIdx) if (!windows[k].capturable) ordered.push_back(k);
        int nextSlot = static_cast<int>(cards_.size()) + nLive;   // 顺延后旧卡占 nLive..nLive+size-1
        for (auto& c : cards_) c.slot += nLive;
        for (int i = 0; i < static_cast<int>(ordered.size()); ++i) {
            const auto& w = windows[ordered[static_cast<size_t>(i)]];
            const int fw = w.frame.right - w.frame.left;
            const int fh = w.frame.bottom - w.frame.top;
            const float aspect = (fw > 0 && fh > 0) ? (static_cast<float>(fw) / static_cast<float>(fh)) : (16.0f / 9.0f);
            Card c;
            c.hwnd = w.hwnd;
            c.title = w.title;
            c.kind = w.kind;
            c.capturable = w.capturable;
            c.aspect = aspect;
            c.frame = w.frame;
            c.scale = 1.0f;
            c.hover = 0.0f;
            c.pinned = false;
            c.dragging = false;
            const int slot = (i < nLive) ? i : nextSlot++;
            PlaceAtSlot(c, slot);
            Logf(L"[scene] new card hwnd=%p slot=%d %s \"%s\" (total %zu)", c.hwnd, c.slot,
                 c.capturable ? L"live" : L"grey", c.title.substr(0, 24).c_str(), cards_.size() + 1);
            cards_.push_back(std::move(c));
        }
        needLayout = true;
    }
    if (needLayout) RelayoutSlots();
}

void SceneGraph::ResetLayout() {
    for (auto& c : cards_) {
        PlaceAtSlot(c, c.slot);
        c.scale = 1.0f;
        c.dragging = false;
        c.pinned = false;
        c.claim = CardClaim::Free;
        c.hover = 0.0f;
        c.hoverBy[0] = c.hoverBy[1] = 0.0f;
    }
    RelayoutSlots();
    Logf(L"[scene] layout reset (%zu cards)", cards_.size());
}

void SceneGraph::Update(float dt, int hoveredUser, int hoveredModel) {
    const float k = dt * 12.0f > 1.0f ? 1.0f : dt * 12.0f;
    const int hovered[2] = {hoveredUser, hoveredModel};
    for (int i = 0; i < static_cast<int>(cards_.size()); ++i) {
        Card& c = cards_[i];
        for (int s = 0; s < 2; ++s) {
            const float target = (i == hovered[s]) ? 1.0f : 0.0f;
            float& h = c.hoverBy[s];
            h += (target - h) * k;
            if (h > 0.995f) h = 1.0f;
            if (h < 0.005f) h = 0.0f;
        }
        c.hover = c.hoverBy[0] > c.hoverBy[1] ? c.hoverBy[0] : c.hoverBy[1];
    }
}

bool SceneGraph::TryClaim(int index, CardClaim who) {
    Card* c = At(index);
    if (!c || who == CardClaim::Free) return false;
    // 用户永远可抢（含从模型手里）；模型在用户持有时被拒。
    if (c->claim == CardClaim::User && who == CardClaim::Model) return false;
    c->claim = who;
    return true;
}

void SceneGraph::ReleaseClaim(int index, CardClaim who) {
    Card* c = At(index);
    if (c && c->claim == who) c->claim = CardClaim::Free;
}

bool SceneGraph::TrySetCenter(int index, const XMFLOAT3& center, CardClaim who) {
    Card* c = At(index);
    if (!c || who == CardClaim::Free || c->claim != who) return false;
    c->center = center;
    return true;
}

bool SceneGraph::TrySetBasis(int index, const XMFLOAT3& right, const XMFLOAT3& up,
                             const XMFLOAT3& normal, CardClaim who) {
    Card* c = At(index);
    if (!c || who == CardClaim::Free || c->claim != who) return false;
    c->right = right;
    c->up = up;
    c->normal = normal;
    return true;
}

bool SceneGraph::TrySetPinned(int index, bool pinned, CardClaim who) {
    Card* c = At(index);
    if (!c || who == CardClaim::Free || c->claim != who) return false;
    c->pinned = pinned;
    return true;
}

bool SceneGraph::TrySetDragging(int index, bool dragging, CardClaim who) {
    Card* c = At(index);
    if (!c || who == CardClaim::Free || c->claim != who) return false;
    c->dragging = dragging;
    return true;
}

int SceneGraph::IndexOf(HWND hwnd) const {
    for (int i = 0; i < static_cast<int>(cards_.size()); ++i) {
        if (cards_[static_cast<size_t>(i)].hwnd == hwnd) return i;
    }
    return -1;
}

PickResult SceneGraph::Pick(const XMFLOAT3& origin, const XMFLOAT3& dir) const {
    PickResult best;
    float bestT = 1e30f;
    for (int i = 0; i < static_cast<int>(cards_.size()); ++i) {
        const Card& c = cards_[i];
        const XMVECTOR n = XMLoadFloat3(&c.normal);
        const float denom = XMVectorGetX(XMVector3Dot(XMLoadFloat3(&dir), n));
        if (fabsf(denom) < 1e-6f) continue;
        const XMVECTOR toC = XMVectorSubtract(XMLoadFloat3(&c.center), XMLoadFloat3(&origin));
        const float t = XMVectorGetX(XMVector3Dot(toC, n)) / denom;
        if (t <= 0.0f || t >= bestT) continue;

        const XMVECTOR p = XMVectorAdd(XMLoadFloat3(&origin),
                                       XMVectorScale(XMLoadFloat3(&dir), t));
        const XMVECTOR d = XMVectorSubtract(p, XMLoadFloat3(&c.center));
        const float u = XMVectorGetX(XMVector3Dot(d, XMLoadFloat3(&c.right))) / (c.halfW * c.scale);
        const float v = XMVectorGetX(XMVector3Dot(d, XMLoadFloat3(&c.up))) / (c.halfH * c.scale);
        if (fabsf(u) <= 1.0f && fabsf(v) <= 1.0f) {
            bestT = t;
            best.index = i;
            best.t = t;
            XMStoreFloat3(&best.point, p);
        }
    }
    return best;
}

void SceneGraph::Corners(const Card& c, float extraScale, XMFLOAT3 out[4]) {
    const float s = c.scale * extraScale;
    const XMVECTOR center = XMLoadFloat3(&c.center);
    const XMVECTOR right = XMVectorScale(XMLoadFloat3(&c.right), c.halfW * s);
    const XMVECTOR up    = XMVectorScale(XMLoadFloat3(&c.up),    c.halfH * s);
    const XMVECTOR tl = XMVectorAdd(XMVectorSubtract(center, right), up);
    const XMVECTOR tr = XMVectorAdd(XMVectorAdd(center, right), up);
    const XMVECTOR br = XMVectorSubtract(XMVectorAdd(center, right), up);
    const XMVECTOR bl = XMVectorSubtract(XMVectorSubtract(center, right), up);
    XMStoreFloat3(&out[0], tl);
    XMStoreFloat3(&out[1], tr);
    XMStoreFloat3(&out[2], br);
    XMStoreFloat3(&out[3], bl);
}

Card* SceneGraph::Find(HWND hwnd) {
    for (auto& c : cards_) {
        if (c.hwnd == hwnd) return &c;
    }
    return nullptr;
}

}  // namespace ps