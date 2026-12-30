#pragma once

// 实体决策槽（DecisionAdapter）：把“谁在决策”搬进壳内。
//
//    DecisionAdapter.Submit/Poll      —— 上游：只表达“想干什么”（语义意图）
//        ↓
//    IntentQueue（seq + t0 + ttl）    —— 时效与安全：过期即丢，不排队积压
//        ↓
//    闸门（CardClaim / 用户介入 / TTL / 断连）
//        ↓
//    Interactor（同一套 Pick/按下/拖动/松开）
//        ↓
//    ApplyEntityCommand               —— 唯一执行出口，不另开路径
//
// 硬约束（写代码前就钉死的五条）：
//   1. Submit/Poll 两段式，两段都永不阻塞；网络/推理只能在后台线程，结果写进原子槽。
//   2. 意图带 seq / t0 / ttl，Publish 里能看出“这一刻是谁在动”。
//   3. 规则里不出现具体卡片索引，只按 title 语义定位。
//   4. 空闲（Poll 返回空）是合法状态。
//   5. 抢占与强制松手挂在状态机侧（main 的 GuardTick），不在 Adapter 里。

#include <windows.h>
#include <DirectXMath.h>

#include <cstdint>
#include <cwctype>
#include <deque>
#include <optional>
#include <string>
#include <vector>

namespace ps {

enum class IntentKind { DragTo, AimOnly, Release, Stop };

enum class IntentSource { Rule = 0, Local = 1, Remote = 2 };

// 目标是谁给的：外部（8081/人）还是 Adapter 自己。
// “自主执行”与“自主决策”的差别全在这个标记上，验收口径靠它才不歪。
enum class TargetSource { External = 0, Adapter = 1 };

const wchar_t* IntentSourceName(IntentSource s);
const wchar_t* TargetSourceName(TargetSource s);

inline const wchar_t* IntentSourceName(IntentSource s) {
    switch (s) {
    case IntentSource::Rule:   return L"rule";
    case IntentSource::Local:  return L"local";
    case IntentSource::Remote: return L"remote";
    }
    return L"?";
}
inline const wchar_t* TargetSourceName(TargetSource s) {
    return s == TargetSource::Adapter ? L"adapter" : L"external";
}

struct Intent {
    IntentKind      kind = IntentKind::DragTo;
    std::wstring    titleMatch;              // 语义定位：标题子串（不写死索引）
    int             preferIndex = -1;        // 仅当标题不唯一时用来消歧
    float           pressU = 0.0f, pressV = 0.0f;   // 在卡片上按下哪一点
    float           uTarget = 0.0f, vTarget = 0.0f; // 按下点最后要落到哪一点
    float           standoff = 0.42f;
    float           duration = 0.55f;
    uint64_t        seq = 0;
    int64_t         t0ms = 0;
    int             ttlMs = 600;             // 从产出到开始执行的时限
    IntentSource    source = IntentSource::Rule;
    TargetSource    targetSource = TargetSource::External;
};

// 一帧的观测快照：先只装几何（卡片位置/尺寸/归属 + 实体与手的状态）。
// 视觉以后往这里加字段，不改下游。
struct CardView {
    int                index = -1;
    HWND               hwnd = nullptr;
    std::wstring       title;
    DirectX::XMFLOAT3  center{};
    DirectX::XMFLOAT3  right{1.0f, 0.0f, 0.0f};
    DirectX::XMFLOAT3  up{0.0f, 1.0f, 0.0f};
    float              halfW = 0.0f, halfH = 0.0f, scale = 1.0f;
    int                claim = 0;            // 0=Free 1=User 2=Model（CardClaim 投影）
    float              distToEntity = 0.0f;
};

struct EntityObservation {
    std::vector<CardView> cards;
    DirectX::XMFLOAT3     entityPos{};
    int                   focusIndex = -1;
    HWND                  focusHwnd = nullptr;
    bool                  grabActive = false;
    HWND                  grabHwnd = nullptr;
    bool                  entityBusy = false;
    bool                  userInputActive = false;   // 用户这一帧在按键/移动/持卡
    int64_t               nowMs = 0;
};

class DecisionAdapter {
public:
    virtual ~DecisionAdapter() = default;
    virtual const wchar_t* Name() const = 0;

    // 投递：永不阻塞。Rule 当场算完塞槽；Remote 只把观测丢给后台线程。
    virtual void Submit(const EntityObservation& obs) = 0;

    // 取缓存：永不阻塞。返回空 = 本帧不想动（合法状态）。
    virtual std::optional<Intent> Poll() = 0;
};

// 规则实现：给定“把标题匹配到的卡、按下点 (pressU,pressV)、拖到 (uTarget,vTarget)”，
// 产出一条 drag_to 复合意图。规则里没有卡片编号，换场景不改代码。
class RuleAdapter : public DecisionAdapter {
public:
    void SetGoal(const std::wstring& title, float uT, float vT,
                 float pressU = 0.0f, float pressV = 0.0f,
                 float standoff = 0.42f) {
        goalTitle_ = title;
        uT_ = uT; vT_ = vT;
        pressU_ = pressU; pressV_ = pressV;
        standoff_ = standoff;
        goalPending_ = true;
        done_ = false;
        lastMatchAmbiguous_ = false;
    }

    bool Done() const { return done_; }
    bool HasGoal() const { return goalPending_ && !done_; }
    const std::wstring& GoalTitle() const { return goalTitle_; }

    // 已经放弃（目标卡消失 / 被用户抢走 / 断连）时由 main 调用，避免死循环重试。
    void Abandon() { goalPending_ = false; done_ = true; }

    const wchar_t* Name() const override { return L"rule"; }

    void Submit(const EntityObservation& o) override {
        if (!goalPending_ || done_) return;
        if (o.entityBusy || o.grabActive || o.userInputActive) return;  // 忙/被抢：不产出
        if (pending_) return;                                          // 上一次还没被 Poll 走

        int best = -1;
        float bestD = 0.0f;
        bool ambiguous = false;
        size_t exactMatches = 0;
        for (const auto& c : o.cards) {
            if (!TitleMatch(c.title, goalTitle_)) continue;
            ++exactMatches;
            if (best < 0) { best = c.index; bestD = c.distToEntity; }
            else {
                ambiguous = true;
                if (c.distToEntity < bestD) { best = c.index; bestD = c.distToEntity; }
            }
        }
        if (best < 0) return;                 // 目标卡还没出现：等
        lastMatchAmbiguous_ = ambiguous;

        Intent it;
        it.kind = IntentKind::DragTo;
        it.titleMatch = goalTitle_;
        it.preferIndex = ambiguous ? best : -1;
        it.pressU = pressU_; it.pressV = pressV_;
        it.uTarget = uT_; it.vTarget = vT_;
        it.standoff = standoff_;
        it.ttlMs = 600;
        it.source = IntentSource::Rule;
        it.targetSource = TargetSource::External;   // 目标由命令行/外部指定：这叫自主执行
        pending_ = it;
        matchCount_ = exactMatches;
    }

    std::optional<Intent> Poll() override {
        if (!pending_) return std::nullopt;
        Intent it = *pending_;
        pending_.reset();
        return it;
    }

    bool LastMatchAmbiguous() const { return lastMatchAmbiguous_; }
    size_t LastMatchCount() const { return matchCount_; }

private:
    static bool TitleMatch(const std::wstring& title, const std::wstring& needle) {
        if (needle.empty()) return false;
        // 大小写无关的子串匹配：标题可能带动态后缀，子串比全等稳。
        std::wstring t = title, n = needle;
        for (auto& ch : t) ch = (wchar_t)towlower(ch);
        for (auto& ch : n) ch = (wchar_t)towlower(ch);
        return t.find(n) != std::wstring::npos;
    }

    std::wstring          goalTitle_;
    float                 uT_ = 0.0f, vT_ = 0.0f;
    float                 pressU_ = 0.0f, pressV_ = 0.0f;
    float                 standoff_ = 0.42f;
    bool                  goalPending_ = false;
    bool                  done_ = false;
    bool                  lastMatchAmbiguous_ = false;
    size_t                matchCount_ = 0;
    std::optional<Intent> pending_;
};

// 意图队列：只管时效（seq/TTL）和“一次只放一条”，不管“能不能干”（闸门在 main）。
class IntentQueue {
public:
    void Push(Intent it, uint64_t seq) {
        it.seq = seq;
        it.t0ms = it.t0ms ? it.t0ms : GetTickCount64();
        q_.push_back(it);
        ++st_.generated;
        if (q_.size() > 4) {                    // 积压说明决策频率高于执行能力：丢旧留新
            q_.pop_front();
            ++st_.droppedSuperseded;
        }
    }

    void Clear() { q_.clear(); }

    size_t Size() const { return q_.size(); }

    // 取一条可执行意图。nowMs 用来判 TTL；busy 时不动（等上一步完成）。
    bool PopReady(int64_t nowMs, bool busy, Intent& out) {
        while (!q_.empty()) {
            if (nowMs - q_.front().t0ms > q_.front().ttlMs) {
                ++st_.droppedTtl;
                q_.pop_front();
                continue;
            }
            break;
        }
        if (busy || q_.empty()) return false;
        out = q_.front();
        q_.pop_front();
        ++st_.executed;
        return true;
    }

    void NoteGateDrop() { ++st_.droppedGate; }

    struct Stats {
        uint64_t generated = 0;
        uint64_t executed = 0;
        uint64_t droppedTtl = 0;
        uint64_t droppedGate = 0;
        uint64_t droppedSuperseded = 0;
    };
    const Stats& S() const { return st_; }

private:
    std::deque<Intent> q_;
    Stats              st_{};
};

}  // namespace ps
