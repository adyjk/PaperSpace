#pragma once

// 手机手势语义 WebSocket 桥（默认 ws://127.0.0.1:8078/ws）。
// 只做“手机触摸 → 语义事件”的入口；渲染线程消费事件后走 Interactor 的统一入口，
// 本模块不直接 Pick、不直接 EnterRayPointer，也不调用任何 Windows 输入注入 API。

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>

namespace ps {

enum class TouchWsMode : int { Auto = 0, Touch = 1, Mouse = 2 };
enum class TouchWsAction : int { Down = 0, Move = 1, Up = 2 };

struct TouchWsEvent {
    uint64_t connId = 0;
    uint64_t seq = 0;
    uint32_t epoch = 0;
    TouchWsAction action = TouchWsAction::Move;
    float x = 0.0f;
    float y = 0.0f;
};

class TouchWsBridge {
public:
    TouchWsBridge() = default;
    ~TouchWsBridge();
    TouchWsBridge(const TouchWsBridge&) = delete;
    TouchWsBridge& operator=(const TouchWsBridge&) = delete;

    bool Start(uint16_t port);
    void Stop();
    bool Running() const { return running_.load(); }
    uint16_t Port() const { return port_; }

    // 渲染线程每帧调用；只取事件，不持锁回调任何场景代码。
    bool PopEvent(TouchWsEvent& out);

    uint64_t ActiveConn() const { return activeConn_.load(); }
    uint32_t Epoch() const { return epoch_.load(); }
    TouchWsMode RequestedMode() const { return static_cast<TouchWsMode>(requestedMode_.load()); }
    TouchWsMode EffectiveMode() const { return static_cast<TouchWsMode>(effectiveMode_.load()); }
    bool ModeReceived() const { return modeReceived_.load(); }

    // 当前连接已发 mode 且不是 mouse：WS 语义输入拥有本次用户指针会话。
    bool OwnsInput() const {
        return activeConn_.load() != 0 && modeReceived_.load() &&
               requestedMode_.load() != static_cast<int>(TouchWsMode::Mouse);
    }

private:
    void ThreadMain();

    std::atomic<bool> stop_{false};
    std::atomic<bool> running_{false};
    uint16_t port_ = 8078;
    uintptr_t listenSock_ = ~uintptr_t{0};
    std::thread thread_;

    std::atomic<uint64_t> activeConn_{0};
    std::atomic<uint32_t> epoch_{0};
    std::atomic<int> requestedMode_{static_cast<int>(TouchWsMode::Touch)};
    std::atomic<int> effectiveMode_{static_cast<int>(TouchWsMode::Touch)};
    std::atomic<bool> modeReceived_{false};

    mutable std::mutex qMutex_;
    std::deque<TouchWsEvent> queue_;
};

bool RunTouchWsSelfTest();

}  // namespace ps
