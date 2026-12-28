#include "audio_engine.h"
#include "common.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ps {

namespace {
constexpr int   kSampleRate = 44100;
constexpr int   kChannels   = 2;
constexpr int   kFrames     = 512;                 // 11.6 ms / 缓冲，3 缓冲 ≈ 35 ms 延迟
constexpr int   kBufCount   = 3;
constexpr float kTwoPi      = 6.28318530718f;
constexpr float kRefDist    = 2.2f;                // 衰减参考距离（米）：1/(1+(d/ref)^2)
constexpr float kVoiceAmp   = 0.16f;               // 单声源满音量线性幅度（再经软限幅）
constexpr float kMaxAudible = 11.0f;               // 超过该距离静音
inline float ClampA(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
}  // namespace

AudioEngine::~AudioEngine() { Stop(); }

bool AudioEngine::Start() {
    if (running_.load()) return ok_.load();
    running_.store(true);
    ok_.store(false);
    thread_ = std::thread([this] { ThreadMain(); });
    // 等线程完成 waveOutOpen（最多约 300 ms），方便调用方立即知道有没有设备
    for (int i = 0; i < 60 && running_.load() && !ok_.load(); ++i) Sleep(5);
    return ok_.load();
}

void AudioEngine::Stop() {
    running_.store(false);
    if (thread_.joinable()) thread_.join();
    ok_.store(false);
}

void AudioEngine::Update(const std::vector<Card>& cards, const DirectX::XMFLOAT3& camPos, float camYaw, bool active) {
    VoiceCmd picked[kMaxVoices]{};
    int count = 0;

    if (active) {
        // 相机水平右方向（yaw=0 看 +Z 时右 = +X）
        const float rx = cosf(camYaw), rz = -sinf(camYaw);
        struct Cand { float gain; int idx; };
        std::vector<Cand> cands;
        cands.reserve(cards.size());
        for (int i = 0; i < static_cast<int>(cards.size()); ++i) {
            const Card& c = cards[i];
            if (!c.capturable) continue;
            const float dx = c.center.x - camPos.x;
            const float dy = c.center.y - camPos.y;
            const float dz = c.center.z - camPos.z;
            const float d = sqrtf(dx * dx + dy * dy + dz * dz);
            if (d > kMaxAudible) continue;
            // 距离衰减：越近越大、越远越小；平方反比 + 近场平滑
            const float att = 1.0f / (1.0f + (d / kRefDist) * (d / kRefDist));
            const float edge = 1.0f - ClampA((d - 8.0f) / (kMaxAudible - 8.0f), 0.0f, 1.0f);   // 8..11m 渐隐
            const float gain = att * edge * kVoiceAmp;
            if (gain < 0.002f) continue;
            cands.push_back({gain, i});
        }
        std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.gain > b.gain; });
        count = std::min<int>(static_cast<int>(cands.size()), kMaxVoices);
        for (int k = 0; k < count; ++k) {
            const Card& c = cards[cands[k].idx];
            const float dx = c.center.x - camPos.x;
            const float dy = c.center.y - camPos.y;
            const float dz = c.center.z - camPos.z;
            const float d = std::max(0.35f, sqrtf(dx * dx + dy * dy + dz * dz));
            // 声像：窗口在视野右边 → 右声道更响
            const float pan = ClampA((dx * rx + dz * rz) / d, -0.85f, 0.85f);
            // 只取最近的一张窗口出声：低音区五声音阶 + 轻微失谐双振荡器，听感是柔和持续音而不是蜂鸣噪声。
            static const int kPent[] = {0, 2, 4, 7, 9, 12, 14, 16, 19};
            const uintptr_t h = reinterpret_cast<uintptr_t>(c.hwnd);
            const int hi = static_cast<int>((h >> 4) + static_cast<uintptr_t>(c.slot) * 5);
            const int n = kPent[hi % 9];
            const float freq = 130.81f * powf(2.0f, static_cast<float>(n) / 12.0f);   // C3 起，130..392 Hz
            VoiceCmd& v = picked[k];
            v.key = static_cast<unsigned long long>(h);
            v.freq = freq;
            v.gain = cands[k].gain;
            v.pan = pan;
            v.lfoHz = 0.08f + 0.01f * static_cast<float>(hi % 9);
        }
    }

    {
        std::lock_guard<std::mutex> lk(mutex_);
        shared_ = Snapshot{};
        for (int i = 0; i < kMaxVoices; ++i) shared_.voices[i] = picked[i];
    }
}

void AudioEngine::ThreadMain() {
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = kChannels;
    wf.nSamplesPerSec = kSampleRate;
    wf.wBitsPerSample = 16;
    wf.nBlockAlign = static_cast<WORD>(kChannels * sizeof(short));
    wf.nAvgBytesPerSec = kSampleRate * wf.nBlockAlign;
    wf.cbSize = 0;

    HWAVEOUT h = nullptr;
    const MMRESULT mr = waveOutOpen(&h, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL);
    if (mr != MMSYSERR_NOERROR) {
        Logf(L"[audio] waveOutOpen failed mr=%u (no output device? running silent)", static_cast<unsigned>(mr));
        running_.store(false);
        ok_.store(false);
        return;
    }
    wave_ = h;
    ok_.store(true);
    Logf(L"[audio] start ok sampleRate=%d voices=%d refDist=%.2fm", kSampleRate, kMaxVoices, kRefDist);

    static short bufs[kBufCount][kFrames * kChannels];
    WAVEHDR hdr[kBufCount]{};
    for (int i = 0; i < kBufCount; ++i) {
        hdr[i].lpData = reinterpret_cast<LPSTR>(bufs[i]);
        hdr[i].dwBufferLength = static_cast<DWORD>(kFrames * kChannels * sizeof(short));
        waveOutPrepareHeader(h, &hdr[i], sizeof(WAVEHDR));
        memset(bufs[i], 0, hdr[i].dwBufferLength);
        waveOutWrite(h, &hdr[i], sizeof(WAVEHDR));
    }

    // 每个槽位自己的平滑状态/相位，按 key 变化重置，避免切换/关闭窗口爆音
    unsigned long long slotKey[kMaxVoices]{};
    float slotPhase[kMaxVoices]{};
    float slotPhase2[kMaxVoices]{};
    float slotLfo[kMaxVoices]{};
    float slotGain[kMaxVoices]{};
    float slotFreq[kMaxVoices]{};
    float slotPan[kMaxVoices]{};
    float slotLfoHz[kMaxVoices]{};
    for (int i = 0; i < kMaxVoices; ++i) slotLfoHz[i] = 0.1f;

    ULONGLONG lastLog = 0;
    int lastVoices = -1;

    while (running_.load()) {
        bool didAny = false;
        for (int bi = 0; bi < kBufCount; ++bi) {
            if (!(hdr[bi].dwFlags & WHDR_DONE)) continue;
            didAny = true;

            Snapshot snap{};
            {
                std::lock_guard<std::mutex> lk(mutex_);
                snap = shared_;
            }
            float mix[kFrames * kChannels]{};
            int activeVoices = 0;
            for (int vi = 0; vi < kMaxVoices; ++vi) {
                const VoiceCmd& v = snap.voices[vi];
                if (v.key != slotKey[vi]) {
                    slotKey[vi] = v.key;
                    slotPhase[vi] = 0.0f;
                    slotPhase2[vi] = 0.0f;
                    slotLfo[vi] = 0.0f;
                    slotGain[vi] = 0.0f;
                    slotFreq[vi] = v.freq;
                    slotPan[vi] = v.pan;
                    slotLfoHz[vi] = v.lfoHz;
                }
                const float targetGain = (v.key != 0) ? v.gain : 0.0f;
                float g = slotGain[vi];
                if (targetGain > 0.0005f || g > 0.0005f) activeVoices++;
                const float freq = (v.key != 0) ? v.freq : slotFreq[vi];
                const float pan = (v.key != 0) ? v.pan : slotPan[vi];
                const float lfoHz = (v.key != 0) ? v.lfoHz : slotLfoHz[vi];
                const float gl = sqrtf((1.0f - pan) * 0.5f);
                const float gr = sqrtf((1.0f + pan) * 0.5f);
                float ph = slotPhase[vi];
                float ph2 = slotPhase2[vi];
                float lp = slotLfo[vi];
                const float dph = kTwoPi * freq / static_cast<float>(kSampleRate);
                const float dph2 = kTwoPi * (freq * 1.0035f) / static_cast<float>(kSampleRate);   // 轻微失谐，声音更柔
                const float dlp = kTwoPi * lfoHz / static_cast<float>(kSampleRate);
                for (int f = 0; f < kFrames; ++f) {
                    g += (targetGain - g) * 0.0005f;   // ≈45ms 平滑，远近变化连续、无爆音
                    const float env = 0.88f + 0.12f * sinf(lp);
                    // 纯净低音 + 很轻的二次谐波；左右声道用轻微失谐的两个振荡器形成柔和宽度
                    const float a = (sinf(ph) + 0.10f * sinf(2.0f * ph)) * g * env;
                    const float b = (sinf(ph2) + 0.10f * sinf(2.0f * ph2)) * g * env;
                    mix[f * 2 + 0] += a * gl;
                    mix[f * 2 + 1] += b * gr;
                    ph += dph;
                    if (ph > kTwoPi) ph -= kTwoPi;
                    ph2 += dph2;
                    if (ph2 > kTwoPi) ph2 -= kTwoPi;
                    lp += dlp;
                    if (lp > kTwoPi) lp -= kTwoPi;
                }
                slotGain[vi] = g;
                slotPhase[vi] = ph;
                slotPhase2[vi] = ph2;
                slotLfo[vi] = lp;
            }
            short* dst = bufs[bi];
            for (int i = 0; i < kFrames * kChannels; ++i) {
                const float x = tanhf(mix[i] * 1.35f);   // 软限幅，多个窗口重叠也不硬削波
                dst[i] = static_cast<short>(std::lround(x * 32760.0f));
            }
            hdr[bi].dwFlags &= ~WHDR_DONE;
            waveOutWrite(h, &hdr[bi], sizeof(WAVEHDR));

            const ULONGLONG now = GetTickCount64();
            if (now - lastLog > 1500 && (activeVoices != lastVoices || activeVoices > 0)) {
                lastLog = now;
                lastVoices = activeVoices;
                // 记录最近/最响的一个声源距离和音量，便于实测“越近越大”的变化
                float maxGain = 0.0f;
                int maxVi = -1;
                for (int vi = 0; vi < kMaxVoices; ++vi)
                    if (snap.voices[vi].gain > maxGain) { maxGain = snap.voices[vi].gain; maxVi = vi; }
                if (maxVi >= 0) {
                    Logf(L"[audio] voices=%d loudestGain=%.4f pan=%.2f freq=%.1f",
                         activeVoices, maxGain, snap.voices[maxVi].pan, snap.voices[maxVi].freq);
                }
            }
        }
        if (!didAny) Sleep(4);
    }

    waveOutReset(h);
    for (int i = 0; i < kBufCount; ++i) waveOutUnprepareHeader(h, &hdr[i], sizeof(WAVEHDR));
    waveOutClose(h);
    wave_ = nullptr;
    ok_.store(false);
    Logf(L"[audio] stopped");
}

}  // namespace ps