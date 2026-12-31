#include "model_adapter.h"

#include <algorithm>

namespace ps {

const wchar_t* ModelReplyStatusName(ModelReplyStatus s) {
    switch (s) {
        case ModelReplyStatus::Ok:        return L"ok";
        case ModelReplyStatus::Timeout:   return L"timeout";
        case ModelReplyStatus::ParseFail: return L"parse_fail";
        case ModelReplyStatus::HttpError: return L"http_error";
        case ModelReplyStatus::Abandoned: return L"abandoned";
    }
    return L"unknown";
}

ModelRates ComputeModelRates(const ModelStats& prev, const ModelStats& cur, int64_t dtMs) {
    ModelRates r{};
    if (dtMs <= 0) return r;
    const double dtSec = static_cast<double>(dtMs) / 1000.0;
    const uint64_t ds = (cur.windowSubmits >= prev.windowSubmits)
                            ? (cur.windowSubmits - prev.windowSubmits) : 0;
    r.inferPerSec = static_cast<double>(ds) / dtSec;

    const int64_t db = cur.busyMs - prev.busyMs;
    if (db > 0) {
        r.duty = std::min(1.0, static_cast<double>(db) / static_cast<double>(dtMs));
    }
    return r;
}

// 意图 schema：业务层唯一真源。适配器只把它原样塞进 provider 的对应字段
// （Ollama: /api/chat 的 format；DeepSeek: response_format=json_object + prompt 里出现 "json"）。
const char kIntentSchemaJson[] = R"JSON({
  "type": "object",
  "additionalProperties": false,
  "required": ["kind"],
  "properties": {
    "kind": {
      "type": "string",
      "enum": ["drag_to", "press", "release", "look", "stop", "none"],
      "description": "drag_to: 把 title 指向的卡片拖到卡面 uv; press/release: 按住或放开; look: 只转头看; stop: 收手; none: 无动作"
    },
    "title": {
      "type": "string",
      "maxLength": 64,
      "description": "目标卡片标题（取自 WorldState 的 attention 列表，逐字复制前缀）"
    },
    "u": { "type": "number", "minimum": -0.5, "maximum": 0.5, "description": "卡面归一化横坐标，0 为卡中心" },
    "v": { "type": "number", "minimum": -0.5, "maximum": 0.5, "description": "卡面归一化纵坐标，0 为卡中心" },
    "ttlMs": { "type": "integer", "minimum": 100, "maximum": 5000, "description": "该意图的有效期" },
    "confidence": { "type": "number", "minimum": 0, "maximum": 1 },
    "reason": { "type": "string", "maxLength": 120, "description": "一句话说明为什么（中文）" }
  }
})JSON";

}  // namespace ps
