# PaperSpace

Windows 桌面窗口的「3D 游戏式窗口墙」：把本机所有真实顶层窗口用 WGC（Windows.Graphics.Capture）逐帧抓成扁平卡片，按平面网格贴在 3D 场景的一面平墙上（不弯曲、保持真实宽高比）；玩家主体是一个会自动逐层 90° 扭动的 3 阶魔方（不是整体自转）；用 FPS 式的第三人称视角在场景里走动、转头、拖卡、进卡做桌面式交互。

纯 C++20 + Win32 + Direct3D 11，无第三方框架。

## 构建

环境：Windows 11 + Visual Studio Build Tools（MSVC，C++20）+ Windows SDK 10.0.26100 + CMake ≥ 3.24。

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release
# 产物：build/Release/PaperSpace.exe，日志写在 exe 同目录 paperspace.log
```

- `CMakeLists.txt` 里 `PS_WINSDK_INC` 写死了本机 SDK 路径，别的机器按自己的 `Windows Kits\10\Include\<版本>` 改一下。
- 链接：`d3d11 dxgi d3dcompiler dwmapi user32 gdi32 shell32 imm32 windowsapp`。
- C++/WinRT 投影头直接用 Windows SDK 自带的 `cppwinrt/winrt/*.h`。

## 操作

| 输入 | 作用 |
|---|---|
| 鼠标移动 | 转头（0.06°/px，pitch ±75°） |
| W A S D / 方向键 | 移动主体；Shift ×3 |
| Ctrl / Alt | 上升 / 下降 |
| V | 第一/第三人称切换 |
| 左键单击可抓卡（或 Enter） | 进入**指针模式**（壳保持前台，显示系统光标，鼠标键盘转发给卡里那个真实窗口） |
| 左键长按 + 移动鼠标 | 拖动已选中的卡片：上下左右移动时仍同步转动主体/视角（可调自己实体前后俯仰、左右转头），卡片跟手在视平面移动并保持面向玩家 |
| Ctrl+滚轮（指针模式） | 缩放光标下的卡片（×1.1^steps，夹 [0.30, 6.0]） |
| 滚轮（3D 模式） | 缩放视野（×0.92^steps） |
| R | 重置位置/视角 |
| ESC | 四段式：指针模式 → 3D 准星 → 桌面逻辑（壳隐藏，进程常驻）→ 退出程序 |
| Ctrl+Alt+Space | 随时显隐 3D 壳（全局热键） |
| 再次双击 exe | 不会静默退出：通过 `WM_APP+1` 把已在跑（哪怕藏在桌面逻辑里）的实例叫回前台 |

## 结构

```
src/
  main.cpp             窗口/消息循环、相机与输入、指针模式转发、RubikCube、灰卡标签纹理
  renderer.h/.cpp      D3D11：swapchain、深度、Shader、DrawQuad/DrawCrosshair、CreateBgraSrv
  capture_pool.h/.cpp  WGC：每窗口一条会话，FreeThreaded 帧池 2 缓冲，零拷贝 SRV
  scene_graph.h/.cpp   窗口快照 → 卡片列表；新卡插前、灰卡列尾；对称自适应布局 layoutScale_
  window_watcher.h/.cpp 枚举顶层窗口 + 过滤 + 最小化窗口信息（rcNormalPosition）
  crosshair_input.h/.cpp 3D 模式下的鼠标捕获与相对位移
  common.h / app.manifest
docs/ARCHITECTURE.md   全部设计决定、参数、每个 Step 的根因/实测日志（含走过的弯路）
tools/*.ps1            自动化验证脚本（ESC 分层、指针模式、魔方、平面墙）
```

## 关键参数（main.cpp / scene_graph.h）

- 墙 `z = 2.40 m`；5 列；`kCardW 0.60 / kBaseCardH 0.3375 / kGap 0.04 / kColPitch 0.64 / kRowPitch 0.3775`
- 布局中心 `y = 0.52`，上下对称铺；超出 `kHalfViewW 1.551 × kHalfViewH 0.836` 则整体按 `layoutScale_` 缩（下限 0.30）
- 相机第三人称 `kCamDist 0.90 / kCamUp 0.10`；`LookDir = local(0,0,1) * Rx(-pitch) * Ry(yaw)`
- 魔方 `kCubeSide 0.065`：随机挑层拧 90°，0.26 s 动画 + 0.10 s 停顿；随相机旋转（`camRot = Rx(-camPitch) * Ry(camYaw)`）
- 壳窗口带 `WS_EX_TOOLWINDOW`：否则 Chromium 的 Native Window Occlusion 会把被壳盖住的 Edge/WebView2 窗口判 occluded → 视频停画、抓到的是冻帧

## 模型实体（第二实体，`src/entity_bridge.h/.cpp`）

PaperSpace 里除了用户自己的主体（鼠标/视角/相机/魔方）外，还有一个独立的「模型实体」，由本地模型或云端模型经本机回环 HTTP 驱动；它只移动自己，不碰用户的鼠标、视角和相机。

- 监听：`127.0.0.1:8077`（Winsock 后台线程 → 渲染线程每帧排空命令队列；状态由互斥量保护的快照发布，不把网络/推理塞进渲染线程）。
- `GET /entity/state`：返回 `owner`（local/cloud/none）、`phase`（idle/moving/aiming）、`pos/target`、`focused_card/focused_hwnd/focused_title` 和场景卡片列表 `cards[{index,hwnd,title,pos}]`。
- `POST /entity/move`：`{"x","y","z","duration"}` 或 `{"card":N,"u":0,"v":0,"standoff":0.42,"duration":0.55}`（`card` 为 0-based index；目标点会夹在默认视野内，避免最左/最右列跑出屏幕）。
- `POST /entity/aim`：`{"card":N}` 或 `{"hwnd":"0x..."}`；`card=-1` 清除焦点，焦点按 HWND 校验，卡片重排不漂移。
- `POST /entity/owner`：`local`（青蓝）/`cloud`（紫）/`none`（灰）；`POST /entity/stop`、`POST /entity/reset`。
- 视觉：面向相机的菱形主体 + 指向焦点卡的射线 + 焦点卡脉动描边（任意输入模式都亮，用户悬停/拖动描边仍保留）。
- 8081 网页的「本地模型操作」开关（`POST /mode`）会同步 `POST /entity/owner`，切换纯本地/云端时实体颜色一起变；`GET /status` 会节流重试。
- 调试：`PaperSpace.exe --entity-selftest` 固定初始相机、忽略真实键鼠，实体本地青色指向 0 号卡，用于无人干扰地截图验收。
- 8081 调度器的对话工具：`entity_state / entity_move / entity_aim / entity_stop`；云端模式下由云端大脑（function calling）接管，纯本地模式由本地意图模型解析并调用。

## 已知问题 / 待办（欢迎直接提 PR）

1. **输入转发兼容性**：
   - 现在靠 `PostMessageW` 下钻到 `RealChildWindowFromPoint` 找到的最深子窗口；对 Chromium（Edge）基本无效——Chromium 对合成鼠标/键盘做真实输入校验（窗口激活态、GetKeyState 等）。计划改为按窗口类型分流：Chromium 走 CDP（`Input.dispatchMouseEvent` / `Input.dispatchKeyEvent`，需 `--remote-debugging-port` + 独立 `--user-data-dir`），其它窗口继续 PostMessage；或者统一 `SendInput` + 真光标 + 壳临时让位。
   - 提权窗口（管理员运行）对非提权 PaperSpace 的 `PostMessage` 被 UIPI 丢弃（err=5），当前回退 `SetForegroundWindow`。
   - 键盘转发只用顶层 `g_ptrKeyHwnd`，没有 `WM_IME_*` 转发 → 中文输入法不可用。
2. **性能**（Trae 读代码评审指出，未修）：
   - 每个 quad 一次动态 VB `Map/Discard`（魔方 27×6×2 + 卡片/描边 ≈ 342 次/帧）→ 应合批或实例化。
   - 帧池只有 2 缓冲，`CreateShaderResourceView` 在 WGC 回调线程里对着渲染线程共用的 device 建/换 SRV（有竞态风险）→ 应 3 缓冲 + 预建 SRV 或 CopyResource 到自有纹理。
   - 不处理 `Present` 返回值 / `ResizeBuffers` / `DEVICE_REMOVED`；抓帧失败 Entry 不重试；Shutdown 释放顺序存在 UAF 风险。
3. **交互细节**：
   - 灰卡（最小化窗口）点击仍走 `ActivateWindow`（恢复窗口）而不是进指针模式。
   - 测试脚本跑合成输入时，用户真鼠标同时动会干扰（cam yaw 跳变 / 首击 miss），不代表回归。

## 文档

设计史和每个 Step 的根因、实测日志（含被否决的方案：Parsec VDD、WinUI3、弯曲网页、整体自转魔方、左键点卡直接回桌面等）见 [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md)。