#pragma once

// 模型 I/O 边界（Q2 定稿形状）：业务层只认 schema 进、raw_json 出，provider 差异全关在适配器内部。
//
//   业务层  --Submit(ModelRequest)-->  适配器（HTTP/排队/超时/重试都在里面）
//   业务层  <--Poll(&opt)---------      适配器（取到就填，取不到保持 nullopt）
//   业务层  --AbandonInFlight()-->      适配器（用户打断，作废在途）
//
// 三条硬约束：
//   1. Submit / Poll / AbandonInFlight 都不阻塞，且可在一帧内连续调用。
//   2. 适配器不解释 schema、不校验 JSON、不认识意图语义；raw_json 原样交回业务层。
//   3. 空适配器（NullModelAdapter）就是 Submit 丢弃、Poll 恒空——状态机照样能跑，只换实现类。

#include <windows.h>

#include <cstdint>
#include <optional>
#include <string>

namespace ps {

// 回执五态：业务层据此决定丢弃/重试/报警，适配器不下判断。
enum class ModelReplyStatus : uint8_t {
    Ok = 0,
    Timeout,
    ParseFail,
    HttpError,
    Abandoned,
};

const wchar_t* ModelReplyStatusName(ModelReplyStatus s);

struct ModelRequest {
    std::string schemaJson;      // 必填：完整 JSON Schema 文本（业务层唯一真源）
    std::string prompt;          // 必填：已拼好的 user 消息（WorldState 摘要 + Attention 集）
    int64_t     deadlineMs = 0;  // 必填：绝对截止时刻（与 GetTickCount64 同基准）
    uint64_t    seq = 0;         // 可选：对账用，原样回声到 ModelReply
};

struct ModelReply {
    std::string      rawJson;       // 必填：模型吐出的 JSON 原文（不裁剪、不美化）
    int64_t          latencyMs = 0; // 必填：实测耗时（含排队）
    ModelReplyStatus status = ModelReplyStatus::Ok;  // 必填：五态之一
    uint64_t         seq = 0;       // 回声 ModelRequest.seq
};

// 计数口径（S2 验收要的三个数都在这里派生）：
//   infer/s = ΔwindowSubmits / Δt   —— 每秒真正投给模型的推理请求数
//   duty    = ΔbusyMs / Δt          —— 有请求在途的时间占比（空适配器恒 0）
//   wake    = 业务层判定"该想一次"的次数（由业务层计，见 ModelLoopStats.wakes）
struct ModelStats {
    uint64_t submitted = 0;         // Submit 调用次数
    uint64_t replies = 0;           // Poll 取到回执的次数
    uint64_t ok = 0;
    uint64_t timeout = 0;
    uint64_t parseFail = 0;
    uint64_t httpError = 0;
    uint64_t abandoned = 0;         // 回执状态 = Abandoned 的次数
    uint64_t discarded = 0;         // 空适配器：投进来就丢掉的请求
    uint64_t abandonedInFlight = 0; // AbandonInFlight 调用次数
    int64_t  busyMs = 0;            // 累计"有请求在途"毫秒
    uint64_t windowSubmits = 0;     // 供 infer/s 做窗口差分的累计量
};

struct ModelRates {
    double inferPerSec = 0.0;
    double duty = 0.0;              // 0..1
};

// 按两个快照之间的增量算速率；dtMs <= 0 时返回 0，不做除零。
ModelRates ComputeModelRates(const ModelStats& prev, const ModelStats& cur, int64_t dtMs);

class ModelAdapter {
public:
    virtual ~ModelAdapter() = default;

    virtual const wchar_t* Name() const = 0;

    // 投一个待推理请求。永不阻塞；同一时刻只保留一个在途（新请求覆盖旧的，旧的计 Abandoned）。
    virtual void Submit(const ModelRequest& req) = 0;

    // 取一个已完成结果。永不阻塞；没结果就把 *out 置空并返回。
    virtual void Poll(std::optional<ModelReply>* out) = 0;

    // 作废在途请求（用户打断 / 目标作废 / 断连）。不产生回执。
    virtual void AbandonInFlight() = 0;

    virtual const ModelStats& S() const = 0;
};

// 空适配器：把接口先冻住、让状态机链路能跑通的最小实现。
//   Submit → 直接丢弃（只记数）
//   Poll   → 恒返回 nullopt（业务层看到的就是"这一拍模型没话说"，合法状态）
class NullModelAdapter : public ModelAdapter {
public:
    const wchar_t* Name() const override { return L"null"; }

    void Submit(const ModelRequest&) override {
        ++st_.submitted;
        ++st_.windowSubmits;
        ++st_.discarded;
    }

    void Poll(std::optional<ModelReply>* out) override {
        if (out) out->reset();
        ++polls_;                 // 只记私有计数，不进公开口径（免得干扰 replies）
    }

    void AbandonInFlight() override { ++st_.abandonedInFlight; }

    const ModelStats& S() const override { return st_; }

    uint64_t Polls() const { return polls_; }

private:
    ModelStats st_{};
    uint64_t   polls_ = 0;
};

// 业务层唯一真源：意图 JSON 的 schema 文本（UTF-8）。换 provider 不改这里。
extern const char kIntentSchemaJson[];

}  // namespace ps
