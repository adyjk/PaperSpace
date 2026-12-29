# PaperSpace — 架构设计（Step 0 定稿）

把 Windows 桌面上的所有顶层窗口变成 3D 弧形空间里的"纸片"：壳全屏盖住桌面，每张纸是
一个窗口的实时 WGC 画面；屏幕中心十字准星射线选卡，Enter/左键把该真实窗口归位到前台。

技术栈：C++20 + Win32 + D3D11 + Windows.Graphics.Capture（C++/WinRT，SDK 10.0.26100）。

---

## 1. 范围

**做**：单显示器（主屏）、4K@200%、静态截图墙 → 实时抓帧 → 准星选卡归位。
**暂不做**：多显示器、输入回灌（常驻注入）、VR、曲面着色器、重排拖拽。

## 2. 进程与线程

| 线程 | 职责 |
|---|---|
| UI 线程 | Win32 消息循环、D3D11 immediate context、全部绘制/Present、抓帧结果轮询 |
| WGC 线程池回调 | `Direct3D11CaptureFramePool::CreateFreeThreaded` 的 `FrameArrived`：`TryGetNextFrame` → 取 `ID3D11Texture2D` → 加锁换 `latest` 指针 |
| 无其它线程 | 不做独立捕获线程，不做读回（readback） |

## 3. 数据流

```
WindowWatcher::Snapshot()  →  App::SyncCaptures()  →  CapturePool::Sync()  (每窗 1 个 WGC 会话)
                                                            │  FrameArrived（线程池）
                                                            ▼
                                          每 HWND: ID3D11Texture2D(AddRef) + SRV（与 Renderer 共用同一 Device）
SceneGraph::SetWindows()   →  按弧面槽位分配卡片 + 相机 + 悬停动画
Renderer::BeginFrame()     →  每张卡一个 quad，PS 采样 SRV，Present(1,0)
CrosshairInput::Poll()     →  yaw/pitch 增量（鼠标 delta，光标注回中心）
SceneGraph::Raycast()      →  准星命中卡 → App::Activate(hwnd) → SetForegroundWindow + 隐藏壳
```

## 4. 模块边界与接口（Step 1 落地时按此实现）

### 4.1 common.h（已落地）
`ComPtr<T>`、`Logf()`（OutputDebugString + `paperspace.log`）。

### 4.2 renderer.h（已落地，Step 0 版本）
```cpp
class Renderer {
public:
    bool Init(HWND hwnd, UINT width, UINT height);
    void Shutdown();
    void BeginFrame(const float clearRgba[4]);
    void EndFrame();
    ID3D11Device*        Device()  const;
    ID3D11DeviceContext* Context() const;
    UINT Width() const;  UINT Height() const;
};
```
Step 1 追加：`DrawCard(const Card&, ID3D11ShaderResourceView*, float scale, bool hovered, const XMMATRIX& viewProj)`、
`DrawPlaceholder(const Card&, XMVECTOR color)`（最小化/DRM/FSE 的灰卡）。

### 4.3 window_watcher.h（Step 1）
```cpp
enum class WindowKind { Normal, Minimized, ExclusiveFullscreen, Protected, Unsupported };

struct WindowInfo {
    HWND         hwnd{};
    std::wstring title;
    RECT         frame{};           // 物理像素，DWMWA_EXTENDED_FRAME_BOUNDS（失败时退回 GetWindowRect）
    WindowKind   kind = WindowKind::Normal;
    bool         capturable = false;
};

class WindowWatcher {
public:
    explicit WindowWatcher(HWND shellHwnd);
    std::vector<WindowInfo> Snapshot();   // EnumWindows + 分类，按 Z 序返回
};
```
过滤规则：`IsWindowVisible`、非 cloaked（`DWMWA_CLOAKED`）、非 0 尺寸、有标题、
排除本进程窗口 / `Progman` / `Shell_TrayWnd` / `WorkerW` / `Windows.UI.Core.CoreWindow`（输入法）。
分类：`IsIconic` → Minimized；`SHQueryUserNotificationState == QUNS_RUNNING_D3D_FULL_SCREEN` 的窗口 → ExclusiveFullscreen；
`GetWindowDisplayAffinity` 为 `WDA_MONITOR|WDA_EXCLUDEFROMCAPTURE` → Protected；其余 Normal 且 capturable。

### 4.4 capture_pool.h（Step 1）
```cpp
class IFrameSource {                      // 统一抽象：WGC / 占位帧
public:
    virtual ~IFrameSource() = default;
    virtual HRESULT Start(HWND hwnd, ID3D11Device* dev, ID3D11DeviceContext* ctx) = 0;
    virtual void    Stop() = 0;
    virtual bool    Alive() const = 0;
    // 返回当前帧 SRV（AddRef 过，调用方 Release），没有帧时返回 nullptr
    virtual ID3D11ShaderResourceView* Latest(UINT* w, UINT* h) = 0;
};

class CapturePool {
public:
    void Init(ID3D11Device* dev, ID3D11DeviceContext* ctx);
    void Sync(const std::vector<WindowInfo>& windows);   // 新窗建会话、窗没了关会话
    ID3D11ShaderResourceView* Latest(HWND hwnd, UINT* w, UINT* h);
    void Shutdown();
};
```
实现要点：
- `IGraphicsCaptureItemInterop::CreateForWindow(hwnd, IID_PPV_ARGS(&item))`，跳过 picker；
- `Direct3D11CaptureFramePool::CreateFreeThreaded(device, B8G8R8A8_UNorm, 2, item.Size())`，
  同一个 `ID3D11Device*` → 帧纹理可直接 `CreateShaderResourceView`，**零拷贝**；
- `IsCursorCaptureEnabled(false)`；Win11 22H2+ 设 `IsBorderRequired(false)`（用 `IsPropertyPresent` 判）；
- `FrameArrived` 回调里取 `ID3D11Texture2D`（`IDirect3DDxgiInterfaceAccess::GetInterface`），加锁换 `latest`；
- 抓取尺寸上限：非焦点卡 720p（`CopySubresourceRegion` 降采样到自有纹理），焦点卡原尺寸 —— Step 1 先做原尺寸。

### 4.5 scene_graph.h（Step 2）
```cpp
struct Card {
    HWND           hwnd{};
    DirectX::XMFLOAT3 center, right, up, normal;  // 世界坐标，1 unit = 1 m，相机在原点
    float          halfW{}, halfH{};
    float          hover{};                        // 0..1 悬停放大动画
    bool           placeholder{};                  // 灰卡（不可抓）
};

struct Hit { HWND hwnd{}; float u{}, v{}; };

class SceneGraph {
public:
    void SetWindows(const std::vector<WindowInfo>& windows); // 槽位分配：0°→1920, ±14.2°→960, ±24°→640, ±33°→480
    void Update(float dt, float yawDeg, float pitchDeg);     // 相机 + 悬停动画
    bool Raycast(const DirectX::XMFLOAT3& origin, const DirectX::XMFLOAT3& dir, Hit* out) const;
    DirectX::XMMATRIX ViewProj() const;
    const std::vector<Card>& Cards() const;
};
```
槽位角宽：主卡 28°、侧卡 14.2°、640 档 9.5°、480 档 7.1°；卡片法线指向相机（`rotateY(θ)`）。
相机：yaw ∈ [-25°, 25°]，pitch ∈ [-12°, 12°]。

### 4.6 crosshair_input.h（Step 2）
```cpp
class CrosshairInput {
public:
    void Capture(HWND hwnd);   // ClipCursor 到中心 1px + 光标回中心 + ShowCursor(false)
    void Release();            // 恢复光标/裁剪
    bool Captured() const;
    void Poll(float& dx, float& dy);  // 取相对中心位移并把光标拉回中心
};
```

### 4.7 App 状态机（main.cpp 演进）
```
Desktop ──(Ctrl+Alt+Space / 热键)──▶ Shell（前端：全屏可见 + 前台 + 准星）
Shell   ──(Enter / 左键命中卡)────▶ Desktop（ShowWindow(SW_HIDE) + SetForegroundWindow(target)）
Shell   ──(ESC)──────────────────▶ Desktop（仅隐藏壳，不激活任何窗）
```
激活顺序不能反：先 `Release()` 光标 → 再 `ShowWindow(SW_HIDE)` → 再 `SetForegroundWindow(target)`。

## 5. 关键决定与不变量

1. **不用虚拟显示器**（Parsec VDD 作废）。WGC 抓的是窗口自己的 DWM 表面，被遮挡照样出帧（Step 1 实测确认）；只有最小化断帧。
2. 壳窗口是 `WS_POPUP | WS_VISIBLE`，**不加 `WS_EX_TOPMOST`**：靠"壳是前台进程"盖住桌面，切卡时 `SetForegroundWindow` 才不会被前台锁拒绝。
3. **同一 D3D11 设备**贯穿 CapturePool 与 Renderer，不跨设备、不做 readback。
4. Per-Monitor V2（manifest + `SetProcessDpiAwarenessContext`）；窗口矩形一律物理像素。
5. 抓不到的类型（Minimized / Protected / ExclusiveFullscreen / Unsupported）**不建 WGC 会话**，走灰卡；静态窗口保留上一帧。
6. 多显示器：v1 只覆盖主屏；射线/坐标一律用 `SM_XVIRTUALSCREEN` 体系，后续扩展不改接口。
7. HDR：帧池请求 `B8G8R8A8_UNorm`（SDR），让系统 tone map，不自己转。

## 6. 里程碑与验收

| Step | 内容 | 验收 |
|---|---|---|
| **0（已做）** | CMake 工程 + manifest + 全屏壳 + D3D11 flip-model Present | 编译通过；全屏深色窗口；ESC 退出；Ctrl+Alt+Space 显隐 |
| **1（已做）** | WindowWatcher + CapturePool(WGC) + 卡片 quad（无输入） | 已验收：5 窗实测被壳完全遮挡时仍 60fps 出帧（间隔 16–33 ms）；Step 1 用 5×3 均匀网格（单卡 9.5°≈640px @0.60m）验证链路，分档尺寸/悬停留给 Step 2 |
| **2（已做）** | CrosshairInput + SceneGraph 相机/射线/悬停 + 拖动/缩放 + 归位 | 已验证：鼠标转头 0.06°/px（15×25px→22.5°）；方向键前进 0.35s→z=0.367 m；Ctrl 升 / Alt 降；悬停放大 1.1× + 蓝描边；滚轮 3 格卡片 scale 1.10→1.21→1.33；左键拖动卡片 center=(0.000,0.060,0.600)→(-0.025,0.117,0.594)；Enter 归位 SetForegroundWindow=1 且 fg==目标；热键再拉起且相机零漂移 |
| 3 | 边界：最小化/DRM/FSE 灰卡、静态窗口保帧、焦点鲁棒性 | 6 类 fallback 各有一张卡可辨识；连续归位 20 次不丢前台 |

## 7. 已知风险（按杀伤力）

1. **前台失守**：实测从后台进程（终端）启动时，新窗口会被系统压到 z 序底部且 `SetForegroundWindow` 被拒；已加 `BringShellFront()`（`SetWindowPos(HWND_TOPMOST)` 后立刻 `HWND_NOTOPMOST`，不改窗口风格）把壳推到 z 序顶并拿到前台，后台启动已验证有效。Step 2 的归位→再拉起仍需实测。
2. WGC 遮挡出帧的假设 → Step 1 第一件事实测。
3. 4K@200% 下 DPI/坐标错误 → manifest PerMonitorV2 + 物理像素 rect。
4. `DWMWA_EXTENDED_FRAME_BOUNDS` 对 UWP/无边框窗口不可靠 → fallback `GetWindowRect`。
5. SendInput 绝对坐标需 `MOUSEEVENTF_VIRTUALDESK`（v1 不做常驻注入，不涉及）。
---

## 8. Step 2 操作表（VR 式自由移动）

| 输入 | 行为 | 参数 / 实现 |
|---|---|---|
| 鼠标移动（无按键） | 转头：yaw 无限环绕 / pitch ±75° | `CrosshairInput::Poll` 光标拉回屏幕中心取 delta；0.06°/物理像素（横穿 3840px ≈ 230°） |
| ↑ / W、↓ / S | 沿视线水平投影前进 / 后退 | 1.00 m/s，忽略 pitch（VR 舒适约定） |
| → / D、← / A | 右 / 左平移 | 1.00 m/s；斜向归一化不加速 |
| Ctrl | 垂直上升 | +1.00 m/s（世界 Y） |
| Alt | 垂直下降 | −1.00 m/s |
| Shift（按住） | 平移 ×3 | 3.00 m/s |
| 准星悬停卡片 | 放大 1.10× + 蓝描边（0.035 比例外扩） | `hover` 0→1 指数平滑 k=12/s；拖动中描边转橙 |
| 滚轮（悬停卡片上） | 缩放该卡片 0.30×–6.00× | 每格 ×1.1；`Card::scale` |
| 滚轮（未悬停） | 缩放视野 | 每格 tanHalfX ×0.92，范围 0.28–0.90（基准 0.50） |
| 左键按住 + 转头 | 拖动卡片：在过抓取点、法线=按下瞬间视线的平面上移动 | `center = ray∩plane − grabOffset`；移动 >10 mm 才算拖动 |
| 左键单击（未拖动） | 归位：Release 光标 → SetForegroundWindow(目标) → 隐藏壳 | 目标最小化先 `SW_RESTORE` |
| Enter | 归位准星悬停的卡片 | 同上 |
| R | 全部卡片回槽位、scale=1 | `SceneGraph::ResetLayout` |
| Ctrl+Alt+Space | 隐藏 / 拉起壳 | 隐藏时释放光标；拉起时重捕获光标 |
| ESC | 退出 | |

### Step 2 实测踩到的两个系统行为

1. **后台启动抢不到前台**：仅靠 TOPMOST→NOTOPMOST 只能把壳推到 z 序顶，`GetForegroundWindow()` 仍是别的窗口。键鼠移动之所以“看起来能用”，是因为移动/转头走 `GetAsyncKeyState` 与 `GetCursorPos` 全局轮询；但 **`WM_MOUSEWHEEL` 按前台/光标下窗口路由**，滚轮因此丢失。修复：`BringShellFront()` 里 `SendInput` 轻敲一次 Alt 让系统认定本进程刚收到输入，再 `SetForegroundWindow`（失败再 `AttachThreadInput` 附着前台线程）；实测 `[front] ok=1`，滚轮立即可用。
2. **热键副作用**：Ctrl+Alt+Space 的修饰键和 BringShellFront 的 Alt 轻敲会被帧循环当成“上升/下降”。已用 `g_suppressAltUntil`（拉起后 250 ms 屏蔽 Ctrl/Alt）消除；实测隐藏→拉起两轮后相机位置/角度不变。
---

## 9. Step 2.5：平面墙 + 可操作主体（3D 游戏式）

**改动**
1. **卡片布局**：从“半径 0.60 m 圆柱弧面”改为**平墙**。卡片本来就是平的 16:9 quad，现在全部平行贴在 `z = 2.40 m` 竖直平面上：
   世界尺寸 0.60 × 0.3375 m，列距 0.64 m（x = -1.28 / -0.64 / 0 / +0.64 / +1.28），第 0 行中心 y = 0.52 m，行距 0.3775 m 向下排。**无任何弯曲**。
2. **主体（一个点）**：`Player{pos, yaw, pitch}`。所有移动/转头都是移动这个点；初始 `(0, 0.42, 0)`，yaw 0、pitch 0。
   - 第三人称（默认）：相机 = `player.pos − fwd×0.90 + (0, 0.10, 0)`，朝向与主体一致；主体位置画一个面向相机的橙色方块标记（核心 2.4 cm 见方 + 4.8 cm 外晕），屏幕位置约在中心下方 23%。
   - 第一人称（V 切换，同 MC 的 F5）：相机 = `player.pos`，不画标记。
   - 初始相机 `(0, 0.52, -0.90)`，正对墙上第 0 行中心卡片（角宽 ≈ 20.6°，4K 下 698 px 宽）。
3. **交互射线**：从相机位置沿 `LookDir(yaw, pitch)`；悬停/拖动/滚轮/Enter/单击逻辑不变。
4. **输入法**：`ImmAssociateContext(shell, nullptr)` 解绑输入法；Enter / R / V 改为帧循环 `GetAsyncKeyState` 边沿检测（中文输入法会吞 WM_KEYDOWN —— 实测按 V 弹出微软拼音“V 模式输入”候选框，视角没切）。

**实测（`tools/test_flat.ps1`）**

| 项 | 结果 |
|---|---|
| 初始 | `player=(0,0.420,0) cam=(0,0.520,-0.900) hover=1 "微信" view=3rd` |
| 前进 0.6 s | player z 0→0.617，cam z −0.900→−0.283，相机跟随后方 0.90 m |
| V 切视角 | `[view] -> first-person` / `-> third-person`，第一人称无标记、相机=主体 |
| 滚轮 ×2 | `scale 1.10 → 1.21` |
| 左键拖动 | `center=(-0.056, 0.389, 2.400)`（仍贴在墙面 z=2.4 上） |
| Ctrl / Alt | player y 0.420→0.653→0.520 |
| Enter 归位 | `[activate] SetForegroundWindow=1 fg==target ok=1`（微信到前台） |
| 热键再拉起 | `shown`，player/cam 坐标与之前完全一致（零漂移） |

**操作总表（最终版）**

| 输入 | 行为 |
|---|---|
| 鼠标 | 转主体朝向（0.06°/px，pitch ±75°） |
| ↑/W、↓/S、→/D、←/A | 主体前后左右（1.0 m/s，Shift ×3） |
| Ctrl / Alt | 主体上升 / 下降（±1.0 m/s） |
| V | 第一 / 第三人称切换 |
| 左键按住 + 转头 | 拖动准星下的卡片 |
| 左键单击 / Enter | 归位卡片对应真实窗口，壳隐藏 |
| 滚轮 | 悬停卡片上：缩放卡片 0.3×–6×；无悬停：缩放视野 0.28–0.90 |
| R | 卡片回槽位、scale=1 |
| Ctrl+Alt+Space | 隐藏 / 拉起壳；ESC 退出 |
---

## 10. Step 2.6：魔方主体 / 绕主体拖动 / ESC 退出真实窗口

**改动**
1. **主体魔方（自动扭，不是整体自转）**：去掉橙块+外晕标记，第三人称在主体位置画一个 3×3×3 魔方（27 个小立方体，总边长 6.5 cm）：
   黑色塑料块体 + 局部面彩色贴纸（+X 红 / -X 橙 / +Y 白 / -Y 黄 / +Z 绿 / -Z 蓝），按世界法线做 0.55–1.0 的漫反射明暗；整体只做固定展示倾斜（Rx −0.40、Rz 0.16、Ry 0.62），不自转。
   扭动逻辑 `RubikCube`：每个小方块存逻辑坐标 `pos[-1..1]`、朝向整数 3×3 `rot`、6 个局部面贴纸颜色；每轮随机挑一层（轴 0/1/2 × 层 ±1 × 方向 ±1，不连续拧同一层），0.26 s smoothstep 转 90°（转动中该层 9 块绕轴矩阵 `XMMatrixRotationAxis`），拧完按同一矩阵取整落位（`pos = pos·R`、`rot = rot·R`），停 0.10 s 拧下一层。第一人称不画。
2. **深度缓冲**：Renderer 新增 D32_FLOAT 深度 + `dsDepth`(LESS_EQUAL 写深度) / `dsNone`(准星用)；卡片先画非悬停再画悬停/拖动卡，确保同墙面上悬停描边盖住邻卡；描边沿法线后退 2 mm，卡片本体永远压在描边上（之前同平面深度精度会把描边切出三角块）。魔方与卡片、魔方内部块之间按真实深度遮挡。
3. **长按拖动 = 随视野转动 + 视平面跟手**：按下瞬间记录 `rel = 卡片中心 − 相机位置`、`startYaw/startPitch`；拖动中相机转到 `(yaw1,pitch1)` 时 `rel' = rel · Ry(−yaw0) · Rx(pitch0 − pitch1) · Ry(yaw1)`，`base = 相机位置 + rel'`，再把鼠标像素位移换算成视平面位移加到 `base` 上 —— 指针往哪移卡片就往哪移（距离不变，跟着视野一起转），卡片法线始终指向主体（面向玩家），绕到侧面也看得清。旋转式必须绕相机右轴俯仰（`ViewPreservingRot`），旧式 `Rx(−Δpitch)·Ry(Δyaw)` 绕世界 X 轴，yaw≠0 时拖卡会歪、`|yaw|≳40°` 时上下拖动反向；回归测试见 `tools/drag_selftest.cpp`。超过 10 mm 才算拖动，未移动松开算单击。
4. **单击/Enter 激活真实窗口**：壳隐藏、光标释放（`ClipCursor(nullptr)` + `ShowCursor` 恢复）→ `SetForegroundWindow(目标)`，之后全部用系统原版鼠标键盘操作原窗口。激活期间帧循环轮询 ESC（边沿）：按下即 `BringShellFront` + 重新锁准星回到 3D；`g_escIgnoreUntil=+400 ms` 防止回到壳时残留 ESC 触发 `WM_KEYDOWN ESC → 退出程序`。热键 Ctrl+Alt+Space 仍可随时拉起壳。

**实测（`tools/test_step26.ps1`）**
- 初始：`player=(0,0.420,0) cam=(0,0.520,-0.900)`，第三人称魔方在画面中下，固定视角红/绿/橙三面。
- 扭动：`tools/test_rubik.ps1` 启动 2.6 s 后每 140 ms 截一帧魔方区域共 6 帧：帧 0→1→2 可见中间层绕横轴拧出（角块沿圆弧位移约 1/3 块宽），帧 4 可见上层绕竖轴拧出、贴纸随块换面 —— 整体朝向不变，是层在扭；拧完后颜色分布改变，符合真魔方。
- 拖动：左键长按 + 指针 210 px 右/下（yaw 12.6°、pitch 1.8°）→ `[drag] dropped center=(0.523, 0.595, 2.338)`：卡片绕主体转出 +0.52 m，距主体仍 2.4 m，橙框描边完整、卡片面向玩家。
- 单击激活：`[input] released` → `[activate] target=0x10874 ok=1 (ESC=exit to shell)`，截图显示抖音窗口回前台、壳消失、原版桌面+鼠标。
- ESC 返回：`[front] ok=1`、`[input] captured`、`[activate] ESC -> back to shell`，截图回到 3D 墙（相机朝向保持不变，无漂移）。

**操作总表（当前最终版）**

| 输入 | 行为 |
|---|---|
| 鼠标 | 转主体朝向（0.06°/px，pitch ±75°） |
| ↑/W、↓/S、→/D、←/A | 主体前后左右（1.0 m/s，Shift ×3） |
| Ctrl / Alt | 主体上升 / 下降 |
| V | 第一 / 第三人称 |
| 左键单击（准星悬停卡片上）/ Enter | 进真实窗口：壳隐藏、原版鼠标；按 ESC 回到 3D |
| 左键长按 + 转头 | 以主体为原点拖着卡片绕自己转（卡片平面、始终面向你） |
| 滚轮 | 悬停卡：缩放卡片 0.3×–6×；无悬停：缩放视野 |
| R | 卡片回槽位、scale=1 |
| Ctrl+Alt+Space | 隐藏 / 拉起壳（隐藏即普通桌面） |
| ESC | 3D 中：退出程序；真实窗口中：回到 3D |
---

## 11. Step 2.7：最小化窗口也计入卡片

**问题**：`window_watcher` 先做 `Intersects(frame, primary)` 再分类，而最小化窗口 `GetWindowRect` 返回图标位置 (-32000,-32000)，直接被“不在主屏”过滤掉——桌面上最小化的 QQ×2 / Trae×2 / 元宝 / 文件夹 / Edge 全都不算卡，只剩 4–5 张。
**修复**（`window_watcher.cpp` `ClassifyAndPush`）：先判 `IsIconic`；最小化时位置取 `GetWindowPlacement().rcNormalPosition`（还原后的正常矩形），照常过主屏相交与标题过滤，归类 `WindowKind::Minimized` → `capturable=false` → 灰卡占位（色 0.30/0.30/0.34）；悬停/点击/Enter 时 `ActivateWindow` 已带 `SW_RESTORE`，可还原。最小化窗口没有 DWM 表面，WGC 无法采帧，所以只能是灰卡。
**实测**：本机当前 6 个正常窗口（Edge×2、微信、终端 scrcpy、豆包、scrcpy RMX5080）+ 8 个最小化窗口 = 14 张卡，3 行平墙排布，日志 `[scene] ... 14 cards`。

**仍被过滤的**：cloaked（其他虚拟桌面 / 挂起的 UWP）、`WS_EX_TOOLWINDOW`（托盘面板、输入法、NVIDIA Overlay、PowerToys 快速面板等）、无标题窗口、完全在非主显示器上的窗口。
**关于 scrcpy 串流**：scrcpy 是把整块手机画面渲染进**一个** SDL 窗口（`SDL_app`，标题=设备型号），手机里的应用不是 Windows 窗口；N 个 scrcpy 实例就是 N 个顶层窗口 = N 张卡。
---

## 12. Step 2.8：卡片按真实窗口宽高比（不再强制 16:9）

**改动**
- `Card` 新增 `aspect = 帧宽/帧高`（取 `WindowInfo.frame`，最小化取 `rcNormalPosition` 的宽高），`pinned`（被拖离槽位后不参与自动重排）。
- `SceneGraph::ApplySize`：a≥16:9 → 宽 0.60 m、高 0.60/a；1≤a<16:9 → 高 0.3375 m、宽 0.3375·a；a<1（竖屏，如手机 scrcpy 1280×2780）→ 宽 0.3375 m、高 0.3375/a，上限 0.80 m。a 夹在 [0.30, 4.0]。
- `SceneGraph::RelayoutSlots`：行高 = 该行最高卡片；第 0 行中心仍在 y=0.52，下一行 = 上一行中心 − 上行半高 − 0.04 − 本行半高；未 pinned/未拖动的卡重新落位，列 x 不变 `(col−2)×0.64`。
- `Sync`：窗口改大小时若 aspect 变化 >0.01 更新尺寸并重排（pinned 卡只改大小不回槽位）；`ResetLayout`（R）清 pinned 全部归位。拖动中 `c->pinned = true`。
- 纹理到卡片的 uv 仍是 0..1 铺满 → 与窗口原始比例一致，不拉伸。

**实测**：本机 14 张卡截图：豆包（1.08 近方）、Edge×2（≈1.46）、终端 scrcpy（超宽）、scrcpy RMX5080（0.45 竖屏，窄高）、8 张最小化灰卡按各自还原矩形比例，行高自动错开，无变形。
**任务栏口径**：任务栏图标含“固定快捷方式（未运行，无 HWND，如 Firefox）”和“运行中的窗口”；PaperSpace 只算后者。当前任务栏运行窗口 = 资源管理器(Windows 工具)、QQ×2、终端(scrcpy 页)、Edge×2 + 小布、豆包、微信、scrcpy RMX5080、Trae×2、元宝，共 14 个，卡片一一对应。
---

## 13. Step 2.9：ESC 两段式退出（不再一点就退程序）

**状态机**
- `3D 十字键`（壳在前台、准星锁鼠标）：ESC → `EnterDesktopLogic("ESC in 3D")`：光标 Release、壳 `SW_HIDE`，进入**桌面逻辑**（程序仍在后台，`g_prevEscDesktop=true`，本次按键不算第二次）。
- `激活的真实窗口`（左键点卡片 / Enter）：仍是桌面逻辑（原版鼠标操作真实窗口，程序常驻）。此时 ESC → `ExitAppToDesktop()`：退出十字键/操作态，壳保持隐藏、程序不退出；`g_prevEscDesktop=true`，必须松开再按。
- `桌面逻辑`（壳隐藏、`g_appActive=false`）：再按一次 ESC → `g_running=false` 退出程序；`Ctrl+Alt+Space` 随时回 3D（ToggleShell 显示时清 `g_appActive`/`g_prevEscInApp`，隐藏时同步 `g_prevEscDesktop`）。
- 删除了旧的“壳前台 ESC 直接 PostQuitMessage”和“激活窗口里 ESC 回 3D（ExitAppToShell）”；并从 WndProc WM_KEYDOWN ESC 改为调用 `EnterDesktopLogic`。

**实测（`tools/test_esc.ps1`）**
- A（3D 中）：第 1 次 ESC 后 `alive=True`，日志 `[exit] ESC in 3D -> desktop logic`；第 2 次 ESC 后 `alive=False`，日志 `[exit] ESC in desktop logic -> quit program`。
- B（左键点卡片）：`[activate] target=0x1614EE SetForegroundWindow=1 fg==target ok=1 (desktop logic; ESC=leave crosshair)`，`alive=True`；第 1 次 ESC `alive=True`，`[exit] ESC in activated window -> desktop logic`；第 2 次 ESC `alive=False`，`[exit] ESC in desktop logic -> quit program`。
---

## 14. Step 2.10：场景内“卡片鼠标”模式（左键点卡不再退回真实桌面）

**问题**：Step 2.9 左键单击卡片会调 `ActivateWindow`（壳 `SW_HIDE`、真实窗口到前台），用户感知就是“一左键就回到桌面了”。需求：壳不隐藏、3D 场景不动，直接在卡片上做和桌面一样的鼠标操作。

**做法（`InputMode { Scene, CardPointer }`）**
- `EnterPointerMode(card)`（左键单击可抓卡 / Enter 触发）：`g_mode=CardPointer`、`g_input.Release()`（解除 ClipCursor、显示系统箭头光标，光标停在屏幕中心=刚才准星点中的卡片上）、`g_ptrKeyHwnd=card->hwnd`、`g_prevLButton=true`（等这次点击松开）。壳保持前台+显示，**不调 ActivateWindow**。
- 每帧：`GetCursorPos` → `ScreenToClient(shell)` → NDC → 相机反投影射线 `normalize((ndcx*tanX, ndcy*tanY, 1) * Ry(cam.yaw) * Rx(-cam.pitch))` → `SceneGraph::Pick` 命中卡片。
- 坐标换算：`Card.frame`（`WindowWatcher` 快照的窗口 frame 矩形，物理像素，`SceneGraph::Sync` 时写入）→ 命中点在 `right/up` 上的投影得 UV（用 `scale*(1+0.1*hover)` 的有效缩放）→ `tex = uv*frameSize`，减去 `ClientToScreen(hwnd,0,0)-frame.left/top` 得客户区坐标，夹到 `GetClientRect` 范围。
- 事件转发（`PostMessage` 给卡片对应真实窗口）：`WM_MOUSEMOVE`、`WM_LBUTTONDOWN/UP`（左键按下锁定 `g_ptrDragHwnd`，按住移动时继续发 `WM_MOUSEMOVE(MK_LBUTTON)`，拖出卡片也跟随=拖拽）、`WM_RBUTTONDOWN/UP`、`WM_MOUSEWHEEL`（wParam 高字 = 累计 delta，lParam 用屏幕坐标）。键盘：WndProc 在指针模式下把 `WM_KEYDOWN/WM_KEYUP/WM_CHAR` 原样 `PostMessage` 给 `g_ptrKeyHwnd`，ESC 本地处理不转发。
- 指针模式下：3D 操控轮询（转头/移动/V/R/滚轮缩放/准星拖卡/Enter）整段跳过；不画准星（用系统箭头光标）；相机冻结，卡片悬停放大/描边仍按光标拾取结果更新。
- 最小化灰卡（`capturable=false`）点击仍走 `ActivateWindow` 还原真实窗口（不能抓帧也无法在场景内操作）。
- ESC 层次（四段）：`指针模式` →（ESC）→ `3D 准星` →（ESC）→ `桌面逻辑（壳隐藏）` →（ESC）→ 退出程序。`ExitPointerMode` 若拖拽中先补发 `WM_LBUTTONUP`，再 `Capture` 重新锁鼠标。
- `ToggleShell` / `EnterDesktopLogic` / `ActivateWindow` 都把 `g_mode` 复位为 `Scene`、清 `g_ptrDragHwnd`。
- 渲染：`if (g_mode==Scene) DrawCrosshair()`；`g_scene.Update(dt, pick.index)` 仍每帧更新。

**实测（`tools/test_pointer.ps1`，日志）**
- 第 1 次左键单击：`[pointer] enter card hwnd=... "adb串流声音连接方法 - 豆包" (shell stays...)`，进程存活、无 `[activate]` 日志；截图 `pointer_mode.png` 壳仍显示，无准星，被点卡片蓝色描边悬停。
- 指针模式内移动+按下拖拽+抬起到 `(597,527)→(807,632)`：`[pointer] LMB down ... client=(597,527)`、`[pointer] LMB up ... client=(807,632)`；滚轮：`[pointer] wheel delta=120`。
- ESC#1：`[pointer] ESC -> back to 3D crosshair` 存活；ESC#2：`[exit] ESC in 3D -> desktop logic` 存活；ESC#3：`[exit] ESC in desktop logic -> quit program` 退出（`alive=False`）。

---

## 15. Step 2.11：单实例 / 魔方随视野对齐 / 指针模式下钻子窗口 + UIPI 探测

**对 Trae 源码评审的核对（Item-by-item）**
- 属实且已修：①无单实例保护 → 同时跑两个实例时另一个 4K 全屏壳被当成窗口抓成卡片（递归镜像 + 双份 WGC 会话白烧 GPU）；②`PostMessage` 未检查返回值，提权窗口（`TRAE CN [管理员]`）被 UIPI 静默丢弃 `ERROR_ACCESS_DENIED`；③只投递顶层窗口，子窗口（微信 webview 等）收不到鼠标；④无 `SetCapture/SetFocus/WM_IME_*` 转发（中文输入法不可用，部分拖拽手势不成立）。
- 属实待修（性能项，不影响正确性）：每个 quad 一次 `Map/Discard` 同一动态 VB（魔方 27×6×2=324 次/帧）；`CreateShaderResourceView` 在帧回调里和渲染线程竞争同一 device；`Present` 返回值 / `ResizeBuffers` 未处理；抓帧失败 `Entry` 永不重试；`Shutdown` 与回调的释放时序。
- 本轮已改：
  - **单实例**：`wWinMain` 开头 `CreateMutexW(Local\\PaperSpace.SingleInstance)`，`ERROR_ALREADY_EXISTS` 直接退出并写 `[init] another PaperSpace instance is running -> exit`。实测：同时启动两个，第二个 `alive=False`。
  - **魔方与视野平行**：`RubikCube::Draw(r, center, camYaw, camPitch)` 把固定展示倾角再乘相机世界旋转 `Ry(camYaw)*Rx(-camPitch)`（`tilt = Rx(-0.40)*Rz(0.16)*Ry(0.62)*camRot`），法线 `N` 同步含 `camRot`，光源方向也用 `camRot` 变换（转视角明暗不变）。截图 `cube_view0/1.png`：向右转视角后魔方在屏幕上的朝向、明暗不变，不再固定在世界里侧着看。
  - **鼠标事件下钻子窗口**：`ResolvePointerTarget(top, x, y)` 用 `RealChildWindowFromPoint` 逐层下钻（≤8 层）并把坐标换算到子窗口客户区；`LMB down` 把拖拽锁定在最深子窗口（记录 `g_ptrDragOffX/Y` = 顶层客户区原点 − 子窗口客户区原点，拖拽/抬起都换算到该子窗口）；`WM_MOUSEMOVE/RBUTTON*/MOUSEWHEEL` 均按光标处最深子窗口投递。实测日志：`[pointer] LMB down top=0000000002810DF0 target=00000000002A06B6 client=(216,542)`（Edge 的渲染子窗口）。
  - **PostTo + UIPI 探测**：所有投递走 `PostTo()` 检查返回值，失败按 hwnd 记一次 `err=5 (UIPI: 目标窗口提权，需以管理员身份运行 PaperSpace)`；`EnterPointerMode` 先用 `WM_NULL` 探测目标，被 UIPI 拒绝就回退 `ActivateWindow` 并在日志写明原因（此时以管理员身份运行 PaperSpace 即可留在场景内操作提权窗口）。
  - 另：`键鼠/悬停/拖拽` 每帧仍只对最深子窗口发一条 `WM_MOUSEMOVE`；`ESC` 仍按 指针→3D→桌面逻辑→退出 四段。

---

## 16. Step 2.12：新窗口插入最前（不再掉到视野外）

**现象**：在 PaperSpace 里打开的新窗口不出现在屏幕上。抓帧管线本身正常（实测启动 Notepad 后 `entries 5→6`，`[capture] started ... "WiFi-cast.bat - Notepad" 2430x1766`），问题在落位：`SceneGraph::Sync` 把新卡放进“最小空槽位”，当时已有 14 张卡占满第 0/1 行和第 2 行前 4 格，新卡落 slot 14 = 第 2 行第 5 列，行中心 y≈-0.235 m，在初始视野（墙上可见 y 下界≈-0.155 m）之外，看不见。

**改法（scene_graph.cpp `Sync`）**：
- 新窗口分两类：`capturable` 的 live 卡插到最前（slot 0..n-1，slot 0 就是初始准星正对、画面正中偏左上的格子），现有卡片 slot += n 顺延；最小化灰卡（没有画面）排到队尾，不抢视线、不造成频繁整墙重排。
- 每条新卡写日志 `[scene] new card hwnd=%p slot=%d live|grey "标题" (total N)`。
- 固定/拖动中的卡（`pinned`）在 `RelayoutSlots` 里仍跳过位移，只改 slot。
- 实测：启动 Notepad 后日志 `[scene] new card hwnd=000000000005136A slot=0 live "WiFi-cast.bat - Notepad" (total 15)`，截图 `new_win_test2.png` 左上角第 1 格即 Notepad 卡，其余 14 张顺延一格。

---

## 17. Step 2.13：指针模式下取消悬停放大/蓝圈；Ctrl+滚轮场景内缩放

**反馈**：鼠标一碰卡片边框就出现一圈蓝边并放大，边框被顶开够不着，且指针模式里没法在场景中放大卡片。

**改动（main.cpp）**
- `kHoverGrow` 1.10× → `0.0`：`drawCard` 的 `grow` 恒为 1.0，卡片边界不再随悬停膨胀（顺带修掉准星拾取用 `c.scale`、渲染却用 `scale*1.10` 的 10% 偏差），边框/边缘区域的像素可稳定点中、拖拽、映射到真实窗口。
- 悬停描边只在 3D 准星模式绘制（`g_mode == Scene && c.hover > 0.02`）；场景内指针模式不画蓝圈，只剩系统箭头光标。
- 指针模式滚轮分流：`Ctrl + 滚轮` = 缩放光标下的卡片（`scale *= 1.1^steps`，1.10×，夹在 `[0.30, 6.0]`）；普通滚轮仍转发给卡片对应窗口滚动页面；光标不在卡上时滚轮缩放视野 `viewTanHalfX`（0.92^steps）。
- 实测（日志）：普通滚轮 `[pointer] wheel delta=120 -> hwnd=0xC06D4`；按住 Ctrl 滚轮 `[zoom] card hwnd=0x5136A scale=1.10 (pointer mode Ctrl+wheel)`；`test_pointer.ps1` 点击/拖拽/ESC 四段全通过。

---

## 18. Step 2.14：修正俯仰/偏航旋转顺序（鼠标上下不再斜着飘）

**现象**：鼠标纯上下滑，场景看起来沿右上/左下斜着移动。

**根因**：相机欧拉角顺序写反。
- 旧 `LookDir = local(0,0,1) * Ry(yaw) * Rx(-pitch)`（行向量，先绕世界 Y 偏航、再绕**世界 X** 俯仰）→ `forward = (sin yaw, cos yaw·sin p, cos yaw·cos p)`，pitch 不绕相机自身右轴；旧 `view = T·Rx(pitch)·Ry(-yaw)`，`right = (cos yaw, -sin yaw·sin p, -sin yaw·cos p)` 带 y 分量 = 相机滚转。yaw=−30° 时 `∂forward/∂p` 与相机 right 的点积 = `sin yaw·cos yaw·sin p ≠ 0` → 每像素上下移动都带水平分量，画面斜着走；yaw=±90° 时 pitch 完全失效（万向节死锁）。
- 正确 FPS 顺序：先俯仰（绕相机右轴）再偏航（绕世界 Y）。`LookDir = local(0,0,1) * Rx(-pitch) * Ry(yaw)` → `forward = (sin yaw·cos p, sin p, cos yaw·cos p)`，`right = (cos yaw, 0, −sin yaw)` 恒水平；`view = T · Ry(−yaw) · Rx(pitch)`；`dot(∂forward/∂p, right) = 0`，纯上下 = 纯垂直。
- 同步改的三处必须与 view 的逆一致：指针模式反投影 `invRot = Rx(−cam.pitch) * Ry(cam.yaw)`；魔方随视野对齐 `camRot = Rx(−camPitch) * Ry(camYaw)`。左键拖卡的旋转也必须是同一相机系变换 `Ry(−yaw0)·Rx(pitch0−pitch1)·Ry(yaw1)`（`interactor.cpp` 的 `ViewPreservingRot`，旧近似式 `Rx(−Δpitch)·Ry(Δyaw)` 已废弃——yaw≠0 时俯仰绕世界 X 轴，`|yaw|≳40°` 拖卡上下反向，详见 `docs/reports/2026-12-29_拖卡上下反向修复.md`）。
- 实测：`test_pointer.ps1` 全通过（进指针 → LMB down/up → 滚轮 → 四段 ESC），`[cam]` 初始 `yaw=0.0 pitch=0.0` 稳定、hover 正常。

---

## 19. Step 2.15：整墙自适应铺进初始视野 + 灰卡标题文字

**问题**：任务栏/桌面开了 18 个窗口，场景里明显没那么多。
**原因**：①旧布局从 kBaseY=0.52 只往下排（rowPitch 0.3775 m），初始相机在 z=-0.90、到墙 3.30 m、tanHalfY=0.28125 → 墙上可见 y∈[0.52±0.928]。18 张卡=4 行，第 3 行中心 y=0.52−3×0.3775=−0.6125、整行都在视野下方看不到（第 2 行底边也贴着下沿）；②7 张最小化灰卡全是一模一样的纯灰色块、无标题，即使可见也数不出是哪些窗口。

**改动**
- `scene_graph.cpp RelayoutSlots`：整块墙以初始视点高度 0.52 m 为垂直中心上下对称铺；`CardDims()` 算未缩放尺寸，`rowH` 按每行最高卡；若 `totalW > 2*1.551 m` 或 `totalH > 2*0.836 m` 按比例缩小 `layoutScale_`（下限 0.30），`ApplySize` 统一乘 `layoutScale_`；`PlaceAtSlot` 同步用 layoutScale_。每次重排写 `[scene] layout cards=N rows=R cols=C layoutScale=S totalH=…m (view H=1.67m)`。
- 实测：17 张卡 → `rows=4 cols=5 layoutScale=0.80 totalH=1.67m`，4 行全部落在初始视野内（[all_fit.png] 因截图时真鼠标在动、相机被转了一点，但能看到 4 行卡片 + 灰卡标题）。
- `Renderer::CreateBgraSrv(bgra,w,h,pitch)`：CPU BGRA → immutable 纹理 + SRV。
- `main.cpp GreyLabelSrv(Card)`：对 `!capturable` 的卡用 GDI `CreateDIBSection` 画 512×H 底图（底色 + 顶部 1/7 浅色标题栏条 + `Microsoft YaHei UI` 白字自动换行标题），`CreateBgraSrv` 上传；按 HWND 缓存（标题/kind 变了才重画），卡片消失时在快照同步里 `erase` 释放。灰卡 DrawQuad 改画该纹理；失败回退纯色。
- 截图确认灰卡标题正常显示：小布助手-DeepSeek满血AI - … / Windows 工具 / QQ / QQ(窗口) / scrcpy - RMX508… / 元宝 / Check Douyin Video About Mechanism。

---

## 20. Step 2.16：二次启动不再静默退出——叫回已在跑的 3D 壳

**“启动不了”原因**：0:26 启动的 PaperSpace（pid 41764）还在后台：用户在 3D 里按了 ESC → `EnterDesktopLogic`（壳 `SW_HIDE`、进程常驻等 Ctrl+Alt+Space / 再按 ESC 退出）；单实例互斥量被它持有，之后每次双击 exe 都走 `ERROR_ALREADY_EXISTS` 分支写一条 `[init] another PaperSpace instance is running -> exit` 就退出了（日志里连续 7 条），看不到任何窗口。

**改法**：
- `kMsgShowShell = WM_APP + 1`；WndProc 收到后：`!g_shellShown` → `ToggleShell()`（重新 BringShellFront + Capture，回 3D）；已显示 → 仅 `BringShellFront()` + 重新 Capture、复位 `g_mode=Scene`、清拖拽。写 `[init] re-show request from 2nd launch -> shell shown=…`。
- `wWinMain` 的 `ERROR_ALREADY_EXISTS` 分支：`FindWindowW(L"PaperSpaceShell")` → `PostMessageW(existing, kMsgShowShell)`，日志 `[init] another PaperSpace instance is running (hwnd=… posted=1) -> ask it to re-show shell, exit this one`，新进程退出。
- 实测：实例 A 3D 中 ESC 隐藏（alive=True）→ 启动实例 B（B 立即退出）→ A 日志出现 `shell toggled -> shown` / `[init] re-show request from 2nd launch -> shell shown=1`，A 存活并回到 3D 壳。

---

## 21. Step 2.17：网页视频不刷新——壳被判成遮挡物，Chromium 自己停画

**现象**：场景里抖音/Edge 卡片停在某一帧，不随视频刷新。
**数据**（`[stats]`）：抓帧回调没坏——QQ/微信/RMX5080/scrcpy 持续 16–33 ms 一帧；Edge 5 个窗口里被用户点到前台的那 1 个 28–30 fps（6221 帧），其余 `frames=1/2` 停住；资源管理器/终端等静态窗口本来就只出 1 帧（正常）。所以不是 PaperSpace 抓帧线程卡住，是**源窗口不再出帧**。
**根因**：Chromium 的 Native Window Occlusion。壳是全屏不透明 popup，盖在所有窗口上面 → Chromium 枚举 z 序窗口算遮挡，Edge 全被判 occluded → 合成器停产、`visibilityState=hidden`、抖音播放器暂停 → WGC 只能反复拿到最后一帧。
**验证**：运行时给壳 `SetWindowLongPtr(GWL_EXSTYLE, ex|WS_EX_TOOLWINDOW)` 后，3 个抖音窗口**同时**恢复输出：10 s 内 +283 / +274 / +276 帧（≈28 fps 各）；同一时刻两张没在播视频的 Edge 页仍 `frames=2`（正常）。注意撤掉 flag 的那轮 Edge 未立即重算遮挡（Chromium 靠窗口事件触发重算，SetWindowLongPtr 不发 WM_WINDOWPOSCHANGED），所以这是“加 flag 前 vs 加 flag 后”的对照，不是对称 A/B。
**修法**：`CreateWindowExW(WS_EX_TOOLWINDOW, …)`——Chromium 的遮挡计算过滤名单里有 “floating windows (WS_EX_TOOLBAR/TOOLWINDOW)”，直接跳过壳。副作用：壳不出现在任务栏 / Alt-Tab（对 3D 壳无影响）。已编入 exe；当前正在跑的旧实例是通过运行时打补丁的方式先顶着。

---

## 22. Step 2.18：捕获池两处真 bug（SRV 每帧重建 / resize 每帧 Recreate）

**① SRV 每帧新建**（`capture_pool.cpp` OnFrameArrived）：帧池 `kPoolBuffers=2` 在两张纹理间轮转，旧代码 `if (srvTex.Get() != tex.Get()) CreateShaderResourceView(...)` 每帧都成立 → 每张活跃卡每帧 Create+Release 一个 SRV。改为 `unordered_map<ID3D11Texture2D*, ComPtr<ID3D11ShaderResourceView>> srvCache` 按纹理指针缓存（兜底 size>=8 清空）；`Tick()` 里 `pool.Recreate` 后清空（换了新纹理）。`LogStats` 加 `srv=<CreateSRV 累计> cache=<缓存数>`。
实测：`frames=214 srv=2 cache=2`（214 帧只建了 2 个 SRV，旧逻辑是 214 个）。

**② resize 无去抖**：旧代码内容尺寸一变就 `pool.Recreate` 并丢帧，拖动窗口期间每帧重建一次 → 画面定格。改为：
- 回调里只记 `pendingSize / pendingSinceQpc`（尺寸再变就重新计时），尺寸不匹配的帧丢弃不换 SRV（继续显示最后一帧好帧）；
- 主循环每帧 `pool.Tick()`（新增）：`now - pendingSinceQpc >= 300 ms` 才在 mtx 内 `pool.Recreate` + 更新 `poolSize` + 清 `srv/srvTex/srvCache`，日志 `[capture] hwnd=%p resize settled (%dx%d -> %dx%d), recreate pool`。
实测：cmd 窗口 30 次 SetWindowPos（间隔 16 ms、总 480 ms 连续改变尺寸）→ 日志只有 **1 条** `resize settled (2350x1225 -> 1290x861)`（旧逻辑会是 30 次 Recreate + 30 帧丢弃）。

---

## 23. Step 2.19：指针模式键盘无效——改为“真窗口当前台，键盘原生直送”

**现象**：进卡片后（指针模式）打字/快捷键无效，只有鼠标点击/滚轮有反应。
**原因**：键盘走的是 `PostMessageW(g_ptrKeyHwnd, WM_KEYDOWN/WM_KEYUP/WM_CHAR)`。Chromium/Electron（Edge、QQ、元宝、抖音页）不信任合成键消息（校验窗口激活态与真实按键状态），消息进去等于石沉大海；`WM_CHAR` 也绕不开 IME。
**改法**（鼠标不动，只换键盘通路）：
- `EnterPointerMode`：`SetForegroundWindow(c->hwnd)` —— 把卡片对应的真实顶层窗口设为前台。真实键盘（含输入法、组合键、退格、方向键、Ctrl+C 等）由系统直接送给它，不经过 PaperSpace 伪造。日志 `keyboard -> foreground target SetForegroundWindow=1 fg=… ok=1`。
- 鼠标仍全归壳：壳是全屏顶层窗口，光标下永远是壳，帧循环照旧把鼠标转发给卡片；壳 WndProc 新增 `WM_MOUSEACTIVATE → MA_NOACTIVATE`（仅指针模式），点鼠标不会把前台从目标窗口抢回壳。
- 壳不再收到 `WM_KEYDOWN` 后 ESC 退出靠帧循环轮询边沿：`KeyDown(VK_ESCAPE) && !g_prevEscPtr → ExitPointerMode()`。
- `ExitPointerMode`：`BringShellFront()` 把前台和焦点抢回壳，再 `g_input.Capture(g_shell)`，3D 模式键盘（WASD 轮询 + ESC 消息）恢复。日志 `ESC -> back to 3D crosshair (foreground -> shell ok=1)`。
- 旧的 `WM_KEYDOWN/WM_CHAR` PostMessage 分支保留，作为 `SetForegroundWindow` 失败时的兜底。
**实测**：3D 中心单击 RMX5080 卡 → 日志 `SetForegroundWindow=1 fg=1614EE ok=1`，`GetForegroundWindow()` 确为该窗口；发 ESC → 帧循环轮询捕获 → 日志 `ESC -> back to 3D crosshair (foreground -> shell ok=1)`，前台回到壳。
**已知限制**：指针模式下“滚动非活动窗口”系统设置若关闭，滚轮会被系统发给前台目标窗口原生滚动（Ctrl+滚轮缩放卡片在该设置下就不灵），默认（Win11 开）不受影响。
