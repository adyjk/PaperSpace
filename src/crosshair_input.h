#pragma once

#include <windows.h>

namespace ps {

// 第一人称视角的鼠标输入：隐藏光标并裁剪到壳窗口，光标每帧拉回屏幕中心，
// Poll() 返回相对中心的位移（物理像素）。不修改系统鼠标设置（无加速表、无注册表）。
class CrosshairInput {
public:
    void Capture(HWND hwnd);
    void Release();
    bool Captured() const { return captured_; }
    void Poll(float& outDx, float& outDy);

private:
    bool  captured_ = false;
    bool  cursorHidden_ = false;
    RECT  clip_{};
    POINT center_{};
};

}  // namespace ps