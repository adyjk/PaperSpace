#include "crosshair_input.h"

#include "common.h"

namespace ps {

void CrosshairInput::Capture(HWND hwnd) {
    if (captured_) return;
    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) return;
    POINT tl{rc.left, rc.top};
    POINT br{rc.right, rc.bottom};
    ClientToScreen(hwnd, &tl);
    ClientToScreen(hwnd, &br);
    clip_ = RECT{tl.x, tl.y, br.x, br.y};
    center_.x = (clip_.left + clip_.right) / 2;
    center_.y = (clip_.top + clip_.bottom) / 2;

    ClipCursor(&clip_);
    SetCursorPos(center_.x, center_.y);
    while (ShowCursor(FALSE) >= 0) {}
    cursorHidden_ = true;
    captured_ = true;
    Logf(L"[input] captured: center=(%ld,%ld) clip=(%ld,%ld)-(%ld,%ld)", center_.x, center_.y,
         clip_.left, clip_.top, clip_.right, clip_.bottom);
}

void CrosshairInput::Release() {
    if (!captured_) return;
    if (cursorHidden_) {
        while (ShowCursor(TRUE) < 0) {}
        cursorHidden_ = false;
    }
    ClipCursor(nullptr);
    captured_ = false;
    Logf(L"[input] released");
}

void CrosshairInput::Poll(float& outDx, float& outDy) {
    outDx = 0.0f;
    outDy = 0.0f;
    if (!captured_) return;
    POINT p{};
    if (!GetCursorPos(&p)) return;
    const LONG dx = p.x - center_.x;
    const LONG dy = p.y - center_.y;
    if (dx != 0 || dy != 0) {
        SetCursorPos(center_.x, center_.y);
        outDx = static_cast<float>(dx);
        outDy = static_cast<float>(dy);
    }
}

}  // namespace ps