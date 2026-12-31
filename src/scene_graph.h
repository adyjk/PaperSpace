#pragma once

#include <windows.h>
#include <DirectXMath.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "window_watcher.h"

namespace ps {

// 卡片所有权：用户永远可抢占；模型只能在 Free 时拿卡，用户持有期间模型写入被拒。
enum class CardClaim : unsigned char { Free = 0, User = 1, Model = 2 };

struct Card {
    HWND               hwnd{};
    std::wstring       title;
    WindowKind         kind = WindowKind::Normal;
    bool               capturable = false;
    int                slot = 0;

    // 世界坐标（1 unit = 1 m），中心 + 卡片朝向基 × 半宽/半高（scale=1 时的米数）
    DirectX::XMFLOAT3  center{};
    DirectX::XMFLOAT3  right{};
    DirectX::XMFLOAT3  up{};
    DirectX::XMFLOAT3  normal{};      // 指向相机一侧：-(right × up)
    float              halfW = 0.0f;
    float              halfH = 0.0f;
    float              aspect = 16.0f / 9.0f;   // 真实窗口 宽/高，卡片尺寸按它算，不强制拉伸成 16:9
    RECT               frame{};                // 最近一次快照的窗口 frame 矩形（物理像素），把卡片 uv 映射回窗口客户区用

    float              scale = 1.0f;  // 用户缩放（滚轮）
    float              hover = 0.0f;  // 0..1 任一来源悬停（= max(hoverBy)，渲染排序用）
    float              hoverBy[2] = {0.0f, 0.0f};   // [User, Model] 各自独立的悬停动画，互不覆盖
    bool               dragging = false;
    bool               pinned = false; // 被拖离槽位（重排时不回槽位；R 重置清除）
    CardClaim          claim = CardClaim::Free;    // 当前持有者（按下到松开的整个拖动期间）

    // 悬浮弹层小卡（右键菜单 / 下拉 / 剪贴板等）：不占卡片墙槽位，贴在父卡或焦点卡前
    bool               isPopup = false;
    HWND               popupParent{};  // 快照里的 owner root；空 = 无 owner 弹层，挂到当前焦点卡
    HWND               popupGroup{};   // 同组标识（owner 链根）；同组只保留面积最大的那个
    HWND               popupAnchor{};  // 实际跟随的父卡 hwnd
    bool               popupSystemOverlay = false; // true=系统浮层(剪贴板等，贴右下角)；false=菜单/owned(按父窗相对位置)

    // 新窗口落位（评审口径：绝不触发整墙重排）：新卡先"自由落位"在来源卡右下方 / 墙面前方，
    // 老卡一个都不动；按 R 重置或它自己进墙前不会占槽位。
    bool               arrivalFree = false;
    bool               arriveAnim = false;   // 200ms 入场：从来源卡中心飞到目标位（ease-out）
    float              arriveT = 0.0f;
    DirectX::XMFLOAT3  arriveFrom{};
    DirectX::XMFLOAT3  arriveTo{};

    // 右键菜单归属高亮：菜单弹出时把"菜单属于的那张卡"亮一圈（不复制假菜单进场景）
    int64_t            menuGlowUntil = 0;
};

struct PickResult {
    int                index = -1;
    float              t = 0.0f;
    DirectX::XMFLOAT3  point{};
};

// 卡片集合 + 初始槽位布局 + 射线求交。拖动改 center，缩放改 scale，槽位号保持不变。
// 初始槽位：平墙布局。卡片是平的 16:9 quad，全部平行贴在 z=2.40 m 的竖直平面上：
// 5 列（列距 0.64 m，x 对称），第 0 行中心 y=0.52 m，往下行距 0.3775 m。无弯曲。
class SceneGraph {
public:
    SceneGraph();
    // 增删卡（新卡占最小空槽位）；弹层作为浮层小卡。返回本次新建的卡数。
    // admitNewNow=true：「重新加载场景窗口」用，不等"连续 2 个快照才入槽"的防抖，当拍就把
    // 场景里还没有的窗口补成卡；已有卡（含用户自己摆好位置的）一律不动、不重排。
    size_t Sync(const std::vector<WindowInfo>& windows, HWND activeHwnd = nullptr, bool admitNewNow = false);
    void ResetLayout();                                 // R 键：全部回到槽位、scale=1
    void RelayoutSlots();                               // 按每行最高卡片重排行中心（未拖动过的卡）
    void Update(float dt, int hoveredUser, int hoveredModel);   // 双来源悬停动画
    PickResult Pick(const DirectX::XMFLOAT3& origin, const DirectX::XMFLOAT3& dir) const;

    // 卡片写入闸门：只有持有者能写；用户可无条件抢占模型，模型不能抢用户
    bool TryClaim(int index, CardClaim who);
    void ReleaseClaim(int index, CardClaim who);
    bool TrySetCenter(int index, const DirectX::XMFLOAT3& center, CardClaim who);
    bool TrySetBasis(int index, const DirectX::XMFLOAT3& right, const DirectX::XMFLOAT3& up,
                     const DirectX::XMFLOAT3& normal, CardClaim who);
    bool TrySetPinned(int index, bool pinned, CardClaim who);
    bool TrySetDragging(int index, bool dragging, CardClaim who);
    int  IndexOf(HWND hwnd) const;

    // 卡片四角：左上、右上、右下、左下。extraScale 叠加在 card.scale 上（悬停放大/描边）
    static void Corners(const Card& c, float extraScale, DirectX::XMFLOAT3 out[4]);

    std::vector<Card>&       Cards()       { return cards_; }
    const std::vector<Card>& Cards() const { return cards_; }
    Card* Find(HWND hwnd);
    Card* At(int i) { return (i >= 0 && i < static_cast<int>(cards_.size())) ? &cards_[i] : nullptr; }

    static float SlotPitchY();    // 行距（米），日志用
    static float CardWidthM();
    static float CardHeightM();

private:
    void PlaceAtSlot(Card& c, int slot);
    void ApplySize(Card& c);
    void PlaceArrival(Card& c);   // 新卡自由落位：来源卡右下 / 墙面前方 + 环形避让
    Card* FindSourceCard(HWND hwnd);   // 沿 GW_OWNER 链找墙上已有的"来源卡"（找不到=顶层新窗口）
    void UpdatePopups();   // 每帧按父卡当前位姿重算浮层小卡（跟着父卡拖动/缩放）
    std::vector<Card> cards_;
    std::unordered_map<HWND, int> pendingNew_;   // 新主窗口连续出现计数：>=2 快照才入墙，避免瞬态弹层引重排
    float layoutScale_ = 1.0f;   // 整墙自适应缩放：初始视野内放不下所有行时按比例缩小卡片与间距
};

}  // namespace ps