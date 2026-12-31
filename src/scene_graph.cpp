#include <unordered_map>
#include <unordered_set>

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

// ---- A 方案：固定 25 槽（kCols × kRowCount）+ 恒定缩放 ----
// 0.89 是实测口径：5 行 5 列满格时，最外一张卡的外缘仍在 kHalfViewW/H 视野内
// （横向最外缘 1.139+0.267=1.406 < kHalfViewW 1.551；纵向最外缘 0.672+0.150=0.822 < kHalfViewH 0.836）。
// 缩放恒定后，卡片大小只跟它自己的窗口宽高比有关，不再随墙上卡片数量变化。
constexpr int   kRowCount    = 5;
constexpr int   kSlotCount   = kCols * kRowCount;   // 25
constexpr float kLayoutScale = 0.89f;

// 槽位中心（世界坐标）。RelayoutSlots 与 PlaceAtSlot 共用，保证同一个槽号永远同一个点。
inline float SlotX(int col) { return (static_cast<float>(col) - 2.0f) * kColPitch * kLayoutScale; }
inline float SlotY(int row) {
    // 5 行以 kBaseCenterY 为垂直中心上下对称：row 0 在最上（+2 行距），row 4 在最下（-2 行距）
    return kBaseCenterY + (static_cast<float>(kRowCount - 1) * 0.5f - static_cast<float>(row)) * kRowPitch * kLayoutScale;
}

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

// 新窗口落位（按外部评审收敛的三层口径，落地成两条能用信号 + 一个兜底）：
//   ① 有来源卡（owner 链能对到墙上一张卡，如从文件夹卡打开的新窗）→ 来源卡右下偏移一个卡宽；
//   ② 没有来源 → 墙面前方（比墙近 0.45 m）中心偏右下，别正好压住用户正在看的那张卡；
// 目标点被占就按"半个卡宽"步长向外搜，最多三圈；三圈都占满就原地错开一点叠放，
// 绝不把新卡甩到视野外，也绝不为了腾位置去挪老卡（整墙重排是评审明令禁止的）。
// 沿 GW_OWNER 链往上找墙上的主卡（不认弹层）。找得到说明新窗口是"从某张卡里长出来的"，
// 落位跟着父卡走一定看得见；找不到就是用户自己双击开出来的顶层窗口。
Card* SceneGraph::FindSourceCard(HWND hwnd) {
    if (!hwnd) return nullptr;
    HWND up = GetWindow(hwnd, GW_OWNER);
    for (int hops = 0; up && hops < 4; ++hops) {
        for (auto& m : cards_) {
            if (!m.isPopup && m.hwnd == up) return &m;
        }
        const HWND top = GetAncestor(up, GA_ROOT);
        if (!top || top == hwnd) break;
        for (auto& m : cards_) {
            if (!m.isPopup && m.hwnd == top) return &m;
        }
        up = GetWindow(top, GW_OWNER);
    }
    return nullptr;
}

void SceneGraph::PlaceArrival(Card& c) {
    c.arriveFrom = {0.0f, kBaseY, kWallZ};
    // 默认落点要跟墙同比例缩放：墙上卡位（PlaceAtSlot）都乘 layoutScale_，这里不乘的话，
    // 墙一缩落点就相对墙越偏越右外——20 张时已贴在画面右下缘，21 张起整张出画。
    const float s = layoutScale_;
    XMFLOAT3 target{0.85f * kCardW * s, kBaseY - 0.55f * kCardH * s, kWallZ - 0.45f};

    // 无论从哪来，最终落点都夹进相机可见矩形（按卡片自身尺寸留边），保证"落位即看得见"。
    // kHalfViewW/H 是按 --desk 第三人称基准相机（z=-0.90、距墙 3.30 m）推的常量；
    // 以后若加轨道旋转/滚轮缩放，这里应改成由渲染器每帧传入的可见矩形（评审 Q2 的结论）。
    auto clampToView = [&](XMFLOAT3& p) {
        const float mx = std::max(0.02f, kHalfViewW - c.halfW - 0.04f);
        const float my = std::max(0.02f, kHalfViewH - c.halfH - 0.04f);
        p.x = std::clamp(p.x, -mx, mx);
        p.y = std::clamp(p.y, kBaseCenterY - my, kBaseCenterY + my);
    };

    // 来源卡：新窗口从哪张卡里弹出来的，就从那张卡右下长出来
    if (Card* src = FindSourceCard(c.hwnd)) {
        c.arriveFrom = src->center;
        // 右下偏移：向右 1.15 个卡宽、向下 1.10 个卡高，再朝相机前移 10 cm，保证不糊在来源卡身上
        const float stepX = (src->halfW + c.halfW + 0.06f) * 1.15f;
        const float stepY = (src->halfH + c.halfH + 0.06f) * 1.10f;
        target = src->center;
        target.x += src->right.x * stepX - src->up.x * stepY + src->normal.x * 0.10f;
        target.y += src->right.y * stepX - src->up.y * stepY + src->normal.y * 0.10f;
        target.z += src->right.z * stepX - src->up.z * stepY + src->normal.z * 0.10f;
    }
    clampToView(target);

    auto blocked = [&](const XMFLOAT3& p) {
        for (const auto& o : cards_) {
            if (o.isPopup || &o == &c) continue;
            const float dx = fabsf(o.center.x - p.x);
            const float dy = fabsf(o.center.y - p.y);
            if (dx < o.halfW + c.halfW + 0.05f && dy < o.halfH + c.halfH + 0.05f) return true;
        }
        return false;
    };

    if (blocked(target)) {
        // 搜索顺序：优先"右下/右/下"（新卡从来源卡右边长出来的直觉），再往左/上兜底
        static const float kDirs[8][2] = {{1, -1}, {1, 0}, {0, -1}, {1, 1},
                                          {-1, -1}, {-1, 0}, {0, 1}, {-1, 1}};
        const float stepX = std::max(0.10f, c.halfW * 2.0f * 0.5f) + 0.05f;
        const float stepY = std::max(0.08f, c.halfH * 2.0f * 0.5f) + 0.05f;
        bool found = false;
        for (int ring = 1; ring <= 3 && !found; ++ring) {
            for (int d = 0; d < 8 && !found; ++d) {
                XMFLOAT3 p = target;
                p.x += kDirs[d][0] * stepX * static_cast<float>(ring);
                p.y += kDirs[d][1] * stepY * static_cast<float>(ring);
                clampToView(p);
                if (!blocked(p)) { target = p; found = true; }
            }
        }
        if (!found) {   // 三圈都满：轻错开叠放，仍然不挪老卡
            target.x += stepX * 0.20f;
            target.y -= stepY * 0.20f;
        }
    }

    c.center = c.arriveFrom;   // 入场动画从来源卡（或墙面中心）飞过来
    c.arriveTo = target;
}

SceneGraph::SceneGraph() = default;

void SceneGraph::PlaceAtSlot(Card& c, int slot) {
    const int col = slot % kCols;
    const int row = slot / kCols;
    // A 方案：槽位坐标由 SlotX/SlotY 统一给出（和 RelayoutSlots 同一套公式），
    // 不再依赖"RelayoutSlots 随后会立刻重排"——固定槽位后填洞的新卡必须自己就落对位置。
    c.center = {SlotX(col), SlotY(row), kWallZ};
    c.right  = {1.0f, 0.0f, 0.0f};
    c.up     = {0.0f, 1.0f, 0.0f};
    c.normal = {0.0f, 0.0f, -1.0f};   // 朝 -Z，即朝向玩家来的方向
    ApplySize(c);
    c.slot   = slot;
}

// 平墙布局（A 方案）：5×5 = 25 个固定槽位，缩放恒为 kLayoutScale，行中心只由行号决定。
// 不再"按每行最高卡算行高、整面墙再按视野等比缩小"：那会让用户每开/关一扇窗就看到整面墙
// 重算一次大小（跳一下），并带出"删卡不降行数 → 缩放只缩不回弹"的棘轮。
// 槽位坐标由 SlotX/SlotY 统一给出，和 PlaceAtSlot 用的是同一套公式，
// 这样新卡填洞时落在该行已有卡的同一条水平线上，不会出现半格错位。
void SceneGraph::RelayoutSlots() {
    int mainCount = 0;
    for (const auto& c : cards_) {
        if (c.isPopup || c.arrivalFree) continue;   // 自由落位中的新卡不占槽位
        ++mainCount;
    }
    if (mainCount == 0) return;

    layoutScale_ = kLayoutScale;

    for (auto& c : cards_) {
        if (c.isPopup) continue;
        ApplySize(c);
        if (c.pinned || c.dragging) continue;
        if (c.slot < 0) continue;                   // 还没拿到槽位（自由落位）的卡不贴格
        c.center = {SlotX(c.slot % kCols), SlotY(c.slot / kCols), kWallZ};
        c.right  = {1.0f, 0.0f, 0.0f};
        c.up     = {0.0f, 1.0f, 0.0f};
        c.normal = {0.0f, 0.0f, -1.0f};
    }
    Logf(L"[scene] layout cards=%d grid=%dx%d layoutScale=%.2f span=%.2fm (view H=%.2fm)",
         mainCount, kCols, kRowCount, kLayoutScale,
         static_cast<float>(kRowCount - 1) * kRowPitch * kLayoutScale, 2.0f * kHalfViewH);
}

size_t SceneGraph::Sync(const std::vector<WindowInfo>& windows, HWND activeHwnd, bool admitNewNow) {
    size_t added = 0;
    // 移除已消失/不再列出的卡（含弹层：IsWindowVisible 变假后下一帧快照即销毁）
    // A 方案：删卡不重排、不再置 needLayout。槽位是固定的 5×5 网格，删掉一张就留一个洞，
    // 后面的新卡先填这些洞（见下面"填最小空闲槽"），所以不需要整体让位；
    // 缩放恒为 0.89 之后，"rows 不降 → layoutScale 只缩不回弹"的棘轮也从根上没了。
    bool needLayout = false;
    // admitNewNow（= 用户按「重新加载场景窗口」）：这一拍只做加法，不删卡。
    // 理由：那一刻用户摆好的卡一张都不该消失——哪怕某扇窗口刚好有一拍枚举不到（cloak/正在最小化），
    // 删了再补回来会变成"新卡"，自由摆过位置的卡就回不去了。真消失的窗口由下一拍常规快照清掉。
    if (!admitNewNow) {
        cards_.erase(std::remove_if(cards_.begin(), cards_.end(),
                                    [&](const Card& c) {
                                        for (const auto& w : windows)
                                            if (w.hwnd == c.hwnd) return false;
                                        return true;
                                    }),
                     cards_.end());
    }

    // ---------------- 普通主卡：更新已有卡 + 新卡连续出现 ≥2 快照才入槽 ----------------
    // 新窗口一律插到最前（slot 0 = 左上角、初始准星正对的格子），现有卡片顺延一格。
    // 防抖：瞬态菜单/剪贴板/浮层即使误入主窗口列表，也不会在 1 个 125ms 快照内把整墙撞得重排。
    {
        std::unordered_map<HWND, int> alive;
        for (const auto& w : windows) if (!w.isPopup) alive[w.hwnd] = 0;
        for (auto it = pendingNew_.begin(); it != pendingNew_.end();) {
            if (alive.find(it->first) == alive.end()) it = pendingNew_.erase(it);
            else ++it;
        }
    }
    std::vector<size_t> newIdx;
    for (size_t wi = 0; wi < windows.size(); ++wi) {
        const auto& w = windows[wi];
        if (w.isPopup) continue;
        const int fw = w.frame.right - w.frame.left;
        const int fh = w.frame.bottom - w.frame.top;
        const float aspect = (fw > 0 && fh > 0) ? (static_cast<float>(fw) / static_cast<float>(fh)) : (16.0f / 9.0f);
        Card* existing = Find(w.hwnd);
        if (existing) {
            existing->title = w.title;
            existing->kind = w.kind;
            existing->capturable = w.capturable;
            existing->frame = w.frame;
            existing->isPopup = false;
            pendingNew_.erase(w.hwnd);
            if (fabsf(aspect - existing->aspect) > 0.01f) {   // 窗口被改大小时卡片跟着换比例
                existing->aspect = aspect;
                ApplySize(*existing);
                // A 方案：这里不再置 needLayout。缩放恒定后卡片尺寸只跟自身 window 比例有关，
                // 不会因为"某张卡变高一点"而让整面墙重新算缩放/重新排位（那样用户会看到全墙跳一下）。
            }
            continue;
        }
        const int seen = ++pendingNew_[w.hwnd];
        if (seen < 2 && !admitNewNow) {
            Logf(L"[scene] defer new card hwnd=%p seen=%d/2 \"%s\"", w.hwnd, seen,
                 w.title.substr(0, 24).c_str());
            continue;
        }
        pendingNew_.erase(w.hwnd);
        newIdx.push_back(wi);
    }
    if (!newIdx.empty()) {
        // 能抓帧的新窗口先落位；最小化灰卡（没有画面）排在后面，不抢视线
        std::vector<size_t> ordered;
        for (size_t k : newIdx) if (windows[k].capturable) ordered.push_back(k);
        for (size_t k : newIdx) if (!windows[k].capturable) ordered.push_back(k);
        // 冷启动（墙上还一张卡都没有、一上来就枚举出十几扇窗）必须直接按槽位上墙；
        // 只有"墙已经铺好、后来又开了一扇窗"才走自由落位，否则整面墙会塌成一堆。
        int existingMain = 0;
        for (const auto& c : cards_) if (!c.isPopup) ++existingMain;
        const bool coldStart = existingMain == 0;
        // 本拍已占用的槽位：cards_ 现有的 + 本拍刚补进去的。
        // 必须单独记一份，否则同一拍补多张卡时（「重新加载」一次补好几扇窗口）每张都按"cards_ 里没有这个槽"
        // 各自选中同一个洞，几张卡会叠在一格上（2026-12-31 实测：一次补 3 个记本，两张落在 slot 24）。
        std::vector<char> slotTaken(kSlotCount, 0);
        for (const auto& c : cards_) if (!c.isPopup && c.slot >= 0 && c.slot < kSlotCount) slotTaken[c.slot] = 1;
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
            // 不再"全体顺延一格插到最前"：那会让墙上每张老卡都跳一下（评审明令禁止的整墙重排）。
            // 也不再让"用户自己开出来的顶层新窗口"永久自由落位——那个落点是墙面前方的固定坐标，
            // 且**不乘 layoutScale_**（墙上卡位都乘），墙一缩它相对墙就偏到右外侧，越大越出界；
            // 2026-12-30 实测：记事本卡落在屏幕右下角、半张出界，用户等于"新窗口看不见"，
            // 只有重启（冷启动按槽位重铺）才出现。
            // 现在分两种：
            //   ① 冷启动，或"从某张卡里弹出来的子窗"（能找到来源卡）→ 仍走自由落位，位置跟着父卡/墙面；
            //   ② 无来源的顶层新窗口 → 填**最小空闲槽**并入墙（A 方案：槽位固定 5×5，不再让大家让位）。
            //      为什么不是 maxSlot+1：那会让槽号单调上涨（关掉 slot=5 的卡，下次新窗拿 22，
            //      洞永远留在 5），测速时表现为"洞一直空着、墙越用越稀"。
            //      填洞不改变任何现有卡的相对顺序，也不是"整墙重排"。
            Card* srcCard = coldStart ? nullptr : FindSourceCard(w.hwnd);
            if (coldStart || !srcCard) {
                int slot = 0;
                for (;; ++slot) {
                    if (slot >= kSlotCount) break;
                    if (!slotTaken[slot]) break;
                }
                if (slot >= kSlotCount) {   // 25 格已满：超过一页的窗口暂时叠在最末格上，不另起第二页
                    Logf(L"[scene] wall full (%d slots), card hwnd=%p stacked on slot=%d \"%s\"",
                         kSlotCount, w.hwnd, kSlotCount - 1, w.title.substr(0, 24).c_str());
                    slot = kSlotCount - 1;
                }
                c.pinned = false;
                c.arrivalFree = false;
                c.dragging = false;
                PlaceAtSlot(c, slot);
                Logf(L"[scene] new card hwnd=%p slot=%d %s \"%s\"", c.hwnd, c.slot,
                     c.capturable ? L"live" : L"grey", c.title.substr(0, 24).c_str());
                cards_.push_back(std::move(c));
                if (slot < kSlotCount) slotTaken[slot] = 1;   // 本拍后续的新卡别抢这一格
                ++added;
                // A 方案：不再置 needLayout。卡片已经按固定槽位落好，缩放恒定、别人不用让位。
                continue;
            }
            c.pinned = true;
            c.arrivalFree = true;
            c.slot = -1;
            c.dragging = false;
            ApplySize(c);
            PlaceArrival(c);
            c.arriveT = 0.0f;
            c.arriveAnim = true;
            Logf(L"[scene] new card hwnd=%p free-arrival from=(%.2f,%.2f,%.2f) to=(%.2f,%.2f,%.2f) %s \"%s\"",
                 c.hwnd, c.arriveFrom.x, c.arriveFrom.y, c.arriveFrom.z, c.arriveTo.x,
                 c.arriveTo.y, c.arriveTo.z, c.capturable ? L"live" : L"grey",
                 c.title.substr(0, 24).c_str());
            cards_.push_back(std::move(c));
            ++added;
        }
        // 有老卡时一律不动墙：新卡不在墙格内，不需要 RelayoutSlots；冷启动才铺一次墙
        if (coldStart) needLayout = true;
    }

    // ---------------- 弹层浮卡（右键菜单 / 下拉 / 剪贴板等）----------------
    //
    // Win11 的 XAML 右键菜单会同时开**两个**顶层窗口：主菜单（约 515x558）和一条
    // 附属的"更多选项"条（约 515x136），同属一个 owner 链（explorer.exe 的 XAML 岛）。
    // 两个都建成卡就会在场景里出现两份菜单。
    // 这里按 owner 链分组，每组只保留面积最大的那个作为弹层卡，其余附属窗口丢弃。
    // 同组附属窗口（Win11 菜单的"更多选项"条等）已在 WindowWatcher::Snapshot 源头过滤掉，
    // 这里收到的都是各组的主窗口。
    for (const auto& w : windows) {
        if (!w.isPopup) continue;
        const int fw = w.frame.right - w.frame.left;
        const int fh = w.frame.bottom - w.frame.top;
        const float aspect = (fw > 0 && fh > 0) ? (static_cast<float>(fw) / static_cast<float>(fh)) : (16.0f / 9.0f);
        Card* existing = Find(w.hwnd);
        if (existing) {
            existing->isPopup = true;
            existing->title = w.title;
            existing->kind = w.kind;
            existing->capturable = w.capturable;
            existing->frame = w.frame;
            existing->aspect = aspect;
            existing->popupParent = w.parentHwnd;
            existing->popupGroup = w.groupKey;
            existing->popupSystemOverlay = w.systemOverlay;
            existing->pinned = true;
            continue;
        }
        Card c;
        c.hwnd = w.hwnd;
        c.title = w.title;
        c.kind = w.kind;
        c.capturable = w.capturable;
        c.aspect = aspect;
        c.frame = w.frame;
        c.scale = 1.0f;
        c.pinned = true;
        c.dragging = false;
        c.isPopup = true;
        c.popupParent = w.parentHwnd;
        c.popupGroup = w.groupKey;
        c.popupSystemOverlay = w.systemOverlay;
        c.halfW = 0.10f;
        c.halfH = 0.10f;
        Logf(L"[scene] new popup hwnd=%p parent=%p system=%d \"%s\"", c.hwnd, c.popupParent,
             w.systemOverlay ? 1 : 0, c.title.substr(0, 24).c_str());
        cards_.push_back(std::move(c));
        ++added;
    }

    // 解析每个弹层挂到哪张主卡：有 owner → 父卡；无 owner 系统浮层 → 当前焦点/射线目标卡，兜底第一张可抓主卡
    auto findMain = [&](HWND h) -> Card* {
        if (!h) return nullptr;
        for (auto& c : cards_) if (!c.isPopup && c.hwnd == h) return &c;
        return nullptr;
    };
    HWND activeMain = activeHwnd;
    for (auto& c : cards_) {
        if (c.isPopup && c.hwnd == activeMain) {
            activeMain = c.popupParent ? c.popupParent : c.popupAnchor;
            break;
        }
    }
    Card* activeCard = findMain(activeMain);
    Card* firstMain = nullptr;
    for (auto& c : cards_) if (!c.isPopup && c.capturable) { firstMain = &c; break; }
    if (!firstMain) for (auto& c : cards_) if (!c.isPopup) { firstMain = &c; break; }
    for (auto& p : cards_) {
        if (!p.isPopup) continue;
        Card* anchor = p.popupParent ? findMain(p.popupParent) : nullptr;
        if (!anchor && activeCard) anchor = activeCard;
        if (!anchor) anchor = firstMain;
        p.popupAnchor = anchor ? anchor->hwnd : nullptr;
    }

    if (needLayout) RelayoutSlots();
    UpdatePopups();
    return added;
}

void SceneGraph::UpdatePopups() {
    for (auto& p : cards_) {
        if (!p.isPopup) continue;
        Card* a = nullptr;
        for (auto& c : cards_) if (!c.isPopup && c.hwnd == p.popupAnchor) { a = &c; break; }
        if (!a) {
            for (auto& c : cards_) if (!c.isPopup && c.capturable) { a = &c; break; }
            if (!a) for (auto& c : cards_) if (!c.isPopup) { a = &c; break; }
            if (a) p.popupAnchor = a->hwnd;
        }
        if (!a) continue;
        // 位置/尺寸换算统一用父窗口 client rect（与射线拾取同一坐标系），避免 22px 边框再加一次偏移。
        RECT cl{};
        POINT clOrg{};
        float acw = 0.0f, ach = 0.0f, acx = 0.0f, acy = 0.0f;
        if (GetClientRect(a->hwnd, &cl) && ClientToScreen(a->hwnd, &clOrg) &&
            cl.right > 1 && cl.bottom > 1) {
            acw = static_cast<float>(cl.right);
            ach = static_cast<float>(cl.bottom);
            acx = static_cast<float>(clOrg.x) + acw * 0.5f;
            acy = static_cast<float>(clOrg.y) + ach * 0.5f;
        } else {
            // 窗口刚好在建/销毁导致 client 拿不到时退回 frame；否则本帧先不摆，下一帧会恢复。
            const float afw = static_cast<float>(a->frame.right - a->frame.left);
            const float afh = static_cast<float>(a->frame.bottom - a->frame.top);
            if (afw <= 1.0f || afh <= 1.0f) continue;
            acw = afw; ach = afh;
            acx = static_cast<float>(a->frame.left + a->frame.right) * 0.5f;
            acy = static_cast<float>(a->frame.top + a->frame.bottom) * 0.5f;
        }
        const float pfw = static_cast<float>(p.frame.right - p.frame.left);
        const float pfh = static_cast<float>(p.frame.bottom - p.frame.top);
        if (pfw <= 1.0f || pfh <= 1.0f) continue;

        // 卡片上 1 像素对应的世界尺寸（父卡被滚轮缩放后，浮层按同比例缩放，不拉伸）
        const float worldPerPxX = (2.0f * a->halfW * a->scale) / acw;
        const float worldPerPxY = (2.0f * a->halfH * a->scale) / ach;
        p.halfW = pfw * worldPerPxX * 0.5f;
        p.halfH = pfh * worldPerPxY * 0.5f;
        p.scale = 1.0f;
        p.right = a->right;
        p.up = a->up;
        p.normal = a->normal;

        // 前移量按父卡高度比例（8.3% ≈ 基础卡高的 2.8cm），父卡放大三倍时前移也同步放大。
        const float parentCardH = 2.0f * a->halfH * a->scale;
        const float zOff = std::max(0.012f, parentCardH * 0.083f);
        XMFLOAT3 center = a->center;
        if (!p.popupSystemOverlay) {
            // 有 owner 的弹层 / 无 owner 的菜单（XAML 宿主）：按屏幕 rect 相对锚点窗口 client rect 的偏移换算
            const float pcx = static_cast<float>(p.frame.left + p.frame.right) * 0.5f;
            const float pcy = static_cast<float>(p.frame.top + p.frame.bottom) * 0.5f;
            const float dx = (pcx - acx) * worldPerPxX;
            const float dy = -(pcy - acy) * worldPerPxY;   // 屏幕 y 向下，世界 up 向上
            center.x += a->right.x * dx + a->up.x * dy + a->normal.x * zOff;
            center.y += a->right.y * dx + a->up.y * dy + a->normal.y * zOff;
            center.z += a->right.z * dx + a->up.z * dy + a->normal.z * zOff;
        } else {
            // 无 owner 系统浮层（Win+V 剪贴板等）：保留它相对主屏右下角的偏移，
            // 映射到焦点卡上的右下角同一相对位置（不再居中贴卡，保留“从右下角弹出来”的直觉）。
            RECT screenRc{};
            if (HMONITOR hm = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY)) {
                MONITORINFO mi{};
                mi.cbSize = sizeof(mi);
                if (GetMonitorInfoW(hm, &mi)) screenRc = mi.rcMonitor;
            }
            if (screenRc.right <= screenRc.left || screenRc.bottom <= screenRc.top) {
                screenRc.left = 0; screenRc.top = 0;
                screenRc.right = GetSystemMetrics(SM_CXSCREEN);
                screenRc.bottom = GetSystemMetrics(SM_CYSCREEN);
            }
            const float rightGapPx = std::max(0.0f, static_cast<float>(screenRc.right - p.frame.right));
            const float bottomGapPx = std::max(0.0f, static_cast<float>(screenRc.bottom - p.frame.bottom));
            // 父卡右/下边缘对应屏幕/窗口的右/下边缘；弹层右边缘向左缩进 rightGap，底边向上缩进 bottomGap
            const float dx = a->halfW * a->scale - rightGapPx * worldPerPxX - p.halfW;
            const float dy = -a->halfH * a->scale + bottomGapPx * worldPerPxY + p.halfH;
            center.x += a->right.x * dx + a->up.x * dy + a->normal.x * zOff;
            center.y += a->right.y * dx + a->up.y * dy + a->normal.y * zOff;
            center.z += a->right.z * dx + a->up.z * dy + a->normal.z * zOff;
        }
        p.center = center;
    }
}

void SceneGraph::ResetLayout() {
    int maxSlot = -1;
    for (const auto& c : cards_) {
        if (c.isPopup || c.arrivalFree) continue;
        maxSlot = std::max(maxSlot, c.slot);
    }
    for (auto& c : cards_) {
        if (c.isPopup) continue;   // 弹层浮卡位置由父卡/焦点卡实时推导，不参与重置
        if (c.arrivalFree) {       // 自由落位的新卡：R 重置时才正式入墙（排到墙尾）
            c.arrivalFree = false;
            c.arriveAnim = false;
            // A 方案：墙只有 25 格，排到墙尾也不能越过 kSlotCount-1，否则 SlotY 会把卡送到视野下方。
            int next = maxSlot + 1;
            if (next >= kSlotCount) {
                Logf(L"[scene] wall full (%d slots) on reset, card hwnd=%p stacked on slot=%d",
                     kSlotCount, c.hwnd, kSlotCount - 1);
                next = kSlotCount - 1;
            }
            c.slot = next;
            maxSlot = next;
        }
        PlaceAtSlot(c, c.slot);
        c.scale = 1.0f;
        c.dragging = false;
        c.pinned = false;
        c.claim = CardClaim::Free;
        c.hover = 0.0f;
        c.hoverBy[0] = c.hoverBy[1] = 0.0f;
    }
    RelayoutSlots();
    UpdatePopups();
    Logf(L"[scene] layout reset");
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

        // 200ms 入场：从来源卡中心飞到目标位（ease-out）。这一下就把"它从哪来"讲清楚了。
        if (c.arriveAnim) {
            c.arriveT += dt;
            float k = c.arriveT / 0.20f;
            if (k >= 1.0f) { k = 1.0f; c.arriveAnim = false; }
            const float inv = 1.0f - k;
            const float ease = 1.0f - inv * inv * inv;
            c.center.x = c.arriveFrom.x + (c.arriveTo.x - c.arriveFrom.x) * ease;
            c.center.y = c.arriveFrom.y + (c.arriveTo.y - c.arriveFrom.y) * ease;
            c.center.z = c.arriveFrom.z + (c.arriveTo.z - c.arriveFrom.z) * ease;
            if (!c.arriveAnim) c.center = c.arriveTo;
        }
    }
    UpdatePopups();   // 父卡被拖动/缩放时，弹层小卡每帧跟随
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
    // 弹层小卡永远画在最上层（渲染关闭深度测试），拾取也统一优先弹层：
    // 射线上只要命中任意弹层，就在弹层里取最近的一张；否则再走普通卡，保证“看得见 = 点得中”。
    PickResult bestNormal, bestPopup;
    float bestNormalT = 1e30f, bestPopupT = 1e30f;
    for (int i = 0; i < static_cast<int>(cards_.size()); ++i) {
        const Card& c = cards_[i];
        const XMVECTOR n = XMLoadFloat3(&c.normal);
        const float denom = XMVectorGetX(XMVector3Dot(XMLoadFloat3(&dir), n));
        if (fabsf(denom) < 1e-6f) continue;
        const XMVECTOR toC = XMVectorSubtract(XMLoadFloat3(&c.center), XMLoadFloat3(&origin));
        const float t = XMVectorGetX(XMVector3Dot(toC, n)) / denom;
        if (t <= 0.0f) continue;
        if (c.isPopup ? t >= bestPopupT : t >= bestNormalT) continue;

        const XMVECTOR p = XMVectorAdd(XMLoadFloat3(&origin),
                                       XMVectorScale(XMLoadFloat3(&dir), t));
        const XMVECTOR d = XMVectorSubtract(p, XMLoadFloat3(&c.center));
        const float u = XMVectorGetX(XMVector3Dot(d, XMLoadFloat3(&c.right))) / (c.halfW * c.scale);
        const float v = XMVectorGetX(XMVector3Dot(d, XMLoadFloat3(&c.up))) / (c.halfH * c.scale);
        if (fabsf(u) <= 1.0f && fabsf(v) <= 1.0f) {
            PickResult& dst = c.isPopup ? bestPopup : bestNormal;
            if (c.isPopup) bestPopupT = t; else bestNormalT = t;
            dst.index = i;
            dst.t = t;
            XMStoreFloat3(&dst.point, p);
        }
    }
    return bestPopup.index >= 0 ? bestPopup : bestNormal;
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