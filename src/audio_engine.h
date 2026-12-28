#pragma once

#include <windows.h>
#include <mmsystem.h>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>
#include <DirectXMath.h>
#include "scene_graph.h"

namespace ps {

// 3D 空间环境声：只让离相机最近的那张窗口卡片发声（单一柔和低音，避免多个音高叠成噪声），
// 音量按“相机 ↔ 卡片中心”的 3D 距离衰减（越近越大、越远越小），并按左右位置做立体声声像。
// 使用 winmm waveOut 连续输出 PCM，独立线程混音，不阻塞渲染主循环。
class AudioEngine {
public:
    AudioEngine() = default;
    ~AudioEngine();

    // 打开默认输出设备并启动混音线程；没有音频设备时返回 false（程序正常运行，只是无声）。
    bool Start();
    void Stop();
    bool Ok() const { return ok_.load(); }

    // 每帧调用：根据当前卡片与相机位置更新各声源的目标音量/声像（内部拷贝快照给音频线程）。
    void Update(const std::vector<Card>& cards, const DirectX::XMFLOAT3& camPos, float camYaw, bool active);

private:
    static constexpr int kMaxVoices = 1;

    struct VoiceCmd {
        unsigned long long key = 0;   // 稳定标识（窗口 HWND），0 = 空槽
        float freq = 0.0f;            // 基频 Hz
        float gain = 0.0f;            // 已含距离衰减的线性振幅
        float pan = 0.0f;             // -1 左 .. +1 右
        float lfoHz = 0.2f;           // 轻微呼吸调制，避免死板长音
    };
    struct Snapshot {
        VoiceCmd voices[kMaxVoices]{};
    };

    void ThreadMain();

    std::mutex mutex_;
    Snapshot shared_{};
    std::atomic<bool> running_{false};
    std::atomic<bool> ok_{false};
    std::thread thread_;
    HWAVEOUT wave_ = nullptr;
};

}  // namespace ps