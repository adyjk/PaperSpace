// 拖卡方向回归测试（无 D3D / 无窗口）：
// 直接链接 src/interactor.cpp + src/scene_graph.cpp，模拟“按住卡片拖动”，
// 用与渲染一致的相机矩阵把卡片中心投到屏幕，验证屏幕位移是否与鼠标位移一致（跟手）。
// 历史 bug：旧旋转式 Rx(-Δpitch)·Ry(Δyaw) 在 yaw≠0 时俯仰绕世界 X 轴而非相机右轴，
// 偏航越大越歪，|yaw|≳40° 时上下拖动会让卡片朝相反方向移动。
//
// 编译（VS Build Tools x64）：
//   cl /nologo /utf-8 /DNOMINMAX /EHsc /O2 /std:c++17 /I src tools\drag_selftest.cpp ^
//      src\interactor.cpp src\scene_graph.cpp user32.lib gdi32.lib /Fe:drag_selftest.exe
#include <windows.h>
#include <DirectXMath.h>
#include <cstdio>
#include <cmath>
#include <vector>
#include "interactor.h"
#include "scene_graph.h"
using namespace DirectX;
using namespace ps;

static XMVECTOR LookDir(float yaw, float pitch) {
    const XMMATRIX w = XMMatrixRotationX(-pitch) * XMMatrixRotationY(yaw);
    return XMVector3Normalize(XMVector3TransformNormal(XMVectorSet(0, 0, 1, 0), w));
}

struct P2 { double x, y; };

// 与 main.cpp CamViewProj 同一约定：view = T(-camPos) * Ry(-yaw) * Rx(pitch)，y 向下为正
static P2 ToScreen(const XMFLOAT3& P, const XMFLOAT3& camPos, float yaw, float pitch, float tanX, int vpW) {
    XMFLOAT3 f; XMStoreFloat3(&f, LookDir(yaw, pitch));
    const float sy = sinf(yaw), cy = cosf(yaw), sp = sinf(pitch), cp = cosf(pitch);
    const XMFLOAT3 right{cy, 0, -sy}, up{-sy * sp, cp, -cy * sp};
    const XMFLOAT3 r{P.x - camPos.x, P.y - camPos.y, P.z - camPos.z};
    const float d = r.x * f.x + r.y * f.y + r.z * f.z;
    const float focal = (vpW * 0.5f) / tanX;
    P2 o;
    o.x = (r.x * right.x + r.y * right.y + r.z * right.z) / d * focal;
    o.y = -(r.x * up.x + r.y * up.y + r.z * up.z) / d * focal;
    return o;
}

static int g_fail = 0;

static void Run(bool firstPerson, float yawDeg, float startPitchDeg, float dxTotal, float dyTotal,
                float sensDegPerPx, int steps) {
    SceneGraph scene;
    std::vector<WindowInfo> ws;
    for (int i = 0; i < 5; ++i) {
        WindowInfo w; w.hwnd = (HWND)(intptr_t)(100 + i); w.title = L"W";
        w.frame = RECT{0, 0, 1600, 900}; w.kind = WindowKind::Normal; w.capturable = true;
        ws.push_back(w);
    }
    scene.Sync(ws, nullptr); scene.Sync(ws, nullptr);
    const float tanX = 0.5f; const int vpW = 3840, vpH = 2160;
    const float kDeg = 3.14159265f / 180.0f;
    float yaw = yawDeg * kDeg, pitch = startPitchDeg * kDeg;
    const XMFLOAT3 target{0.0f, 0.52f, 2.40f};
    XMFLOAT3 f0; XMStoreFloat3(&f0, LookDir(yaw, pitch));
    const XMFLOAT3 pos{target.x - f0.x * 3.0f, target.y - f0.y * 3.0f, target.z - f0.z * 3.0f};
    auto MakeCam = [&](XMFLOAT3& camPos, XMFLOAT3& fwd) {
        XMStoreFloat3(&fwd, LookDir(yaw, pitch));
        if (firstPerson) camPos = pos;
        else camPos = XMFLOAT3{pos.x - fwd.x * 0.9f, pos.y - fwd.y * 0.9f + 0.10f, pos.z - fwd.z * 0.9f};
    };
    XMFLOAT3 camPos, fwd; MakeCam(camPos, fwd);
    FrameContext fc; fc.userPos = pos; fc.camPos = camPos; fc.camYaw = yaw; fc.camPitch = pitch; fc.camFwd = fwd;
    fc.modelPos = {0, -100, 0}; fc.tanHalfX = tanX; fc.vpW = vpW; fc.vpH = vpH;
    Interactor it; it.BeginFrame(fc);
    PointerSample s; s.source = InputSource::User; s.valid = true; s.origin = camPos; s.dir = fwd;
    it.Submit(s, scene);
    const int hover = it.State(InputSource::User).hover;
    char label[96];
    sprintf_s(label, "%s yaw=%3.0f pitch=%2.0f mouse=(%+.0f,%+.0f)",
              firstPerson ? "1st" : "3rd", yawDeg, startPitchDeg, dxTotal, dyTotal);
    if (hover < 0) { printf("%-42s SKIP(hover miss)\n", label); return; }
    const HWND hw = scene.Cards()[hover].hwnd;
    const XMFLOAT3 c0 = scene.Cards()[hover].center;
    const P2 p0 = ToScreen(c0, camPos, yaw, pitch, tanX, vpW);
    s.lmbPressed = true; s.lmbDown = true;
    it.Submit(s, scene); it.EndFrame(scene, 0.016f);
    s.lmbPressed = false;
    const float px = dxTotal / steps, py = dyTotal / steps;
    for (int k = 0; k < steps; ++k) {
        yaw += px * sensDegPerPx * kDeg;
        pitch -= py * sensDegPerPx * kDeg;
        const float lim = 75.0f * kDeg;
        if (pitch > lim) pitch = lim;
        if (pitch < -lim) pitch = -lim;
        MakeCam(camPos, fwd);
        fc.camPos = camPos; fc.camPitch = pitch; fc.camYaw = yaw; fc.camFwd = fwd;
        it.BeginFrame(fc);
        s.origin = camPos; s.dir = fwd; s.dxPixels = px; s.dyPixels = py;
        s.lmbDown = true; s.lmbReleased = false;
        it.Submit(s, scene); it.EndFrame(scene, 0.016f);
    }
    MakeCam(camPos, fwd);
    fc.camPos = camPos; fc.camPitch = pitch; fc.camYaw = yaw; fc.camFwd = fwd; it.BeginFrame(fc);
    s.origin = camPos; s.dir = fwd; s.dxPixels = 0; s.dyPixels = 0; s.lmbDown = false; s.lmbReleased = true;
    it.Submit(s, scene);
    const Card* c = scene.Find(hw);
    if (!c) { printf("%-42s FAIL(card gone)\n", label); ++g_fail; return; }
    const P2 p1 = ToScreen(c->center, camPos, yaw, pitch, tanX, vpW);
    const double ex = dxTotal, ey = dyTotal;
    const double ddx = p1.x - p0.x, ddy = p1.y - p0.y;
    const bool ok = fabs(ddx - ex) <= 2.0 && fabs(ddy - ey) <= 2.0;
    if (!ok) ++g_fail;
    printf("%-42s dScreen=(%+7.1f,%+7.1f) expect=(%+6.0f,%+6.0f) %s\n",
           label, ddx, ddy, ex, ey, ok ? "OK" : "FAIL");
}

int main() {
    for (float fp : {1.0f, 0.0f}) {
        const bool first = fp > 0.5f;
        for (float yd : {0.f, 15.f, 30.f, 45.f, 60.f, 75.f, 120.f, 150.f, 180.f, -30.f, -60.f, -120.f}) {
            Run(first, yd, 0, 0, -150, 0.06f, 30);
            Run(first, yd, 0, 0, +150, 0.06f, 30);
            Run(first, yd, 0, +150, 0, 0.06f, 30);
            Run(first, yd, 0, -150, 0, 0.06f, 30);
            Run(first, yd, 0, 0, -300, 0.06f, 1);          // 单帧大位移
        }
        for (float yd : {0.f, 30.f, 60.f, 120.f}) {
            Run(first, yd, 20, 0, -150, 0.06f, 30);        // 起始有俯仰
            Run(first, yd, 20, -90, -120, 0.06f, 30);      // 斜向
            Run(first, yd, 20, +90, +120, 0.06f, 30);
            Run(first, yd, -30, 0, +150, 0.06f, 30);
        }
    }
    printf("\n%s (%d failures)\n", g_fail == 0 ? "ALL PASS" : "FAILED", g_fail);
    return g_fail == 0 ? 0 : 1;
}
