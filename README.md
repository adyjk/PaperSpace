# PaperSpace

![PaperSpace 场景截图：3D 空间里的窗口卡片墙与魔方主体](docs/images/scene.png)

Windows 桌面窗口的「3D 游戏式窗口墙」：把本机所有真实顶层窗口用 WGC（Windows.Graphics.Capture）逐帧抓成扁平卡片，按平面网格贴在 3D 场景的一面平墙上（不弯曲、保持真实宽高比）；玩家主体是一个会自动逐层 90° 扭动的 3 阶魔方（不是整体自转）；用 FPS 式的第三人称视角在场景里走动、转头、拖卡、进卡做桌面式交互。

纯 C++20 + Win32 + Direct3D 11，无第三方框架。MIT 协议开源。

## 构建

环境：Windows 11 + Visual Studio（Build Tools 即可，MSVC，C++20）+ Windows 10/11 SDK + CMake ≥ 3.24。CMake 不在 PATH 时，可用 Visual Studio 安装目录下的 `cmake.exe`（在 Visual Studio Installer 里勾选 CMake 组件）。本机用 VS 18 Build Tools（18.12.12412.261）+ Windows SDK 10.0.26100.0 验证。

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
# 产物：build/Release/PaperSpace.exe，日志写在 exe 同目录 paperspace.log
```

- `cmake -S . -B build -A x64` 会自动选用本机已装的 Visual Studio 生成器，不用写死版本；装了多个版本时可加 `-G "Visual Studio 17 2022"` 或 `-G "Visual Studio 18 2026"`（生成器名以 `cmake --help` 为准）。
- Windows SDK 自动探测（读 `WindowsSdkDir` 环境变量，或扫描 `Windows Kits\10\Include` 下版本最高的那个）。需要指定时：`cmake -S . -B build -A x64 -DPS_WINSDK_INC="C:/Program Files (x86)/Windows Kits/10/Include/10.0.26100.0"`。
- 链接：`d3d11 dxgi d3dcompiler dwmapi user32 gdi32 shell32 imm32 windowsapp ws2_32 ole32 windowscodecs`。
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
| Alt+R | 截图：**默认截 PaperSpace 场景画面**（`scene_*.png`，3D 场景与指针模式都一样），同时进剪贴板 |
| ESC | 四段式：指针模式 → 3D 准星 → 桌面逻辑（壳隐藏，进程常驻）→ 退出程序 |
| Ctrl+Alt+Space | 随时显隐 3D 壳（全局热键） |
| 再次双击 exe | 不会静默退出：通过 `WM_APP+1` 把已在跑（哪怕藏在桌面逻辑里）的实例叫回前台 |

截图落在 `C:\Users\Administrator\Pictures\PaperSpace\`，文件名前缀就是截图范围：`scene_*`（PaperSpace 场景画面，默认）、`desktop_*`（全屏真实桌面，排除 3D 壳）、`window_<窗口标题>_*`（射线指针目标窗口的原始分辨率）。后两种必须在设置页「截图键截什么」里显式选择；目标窗口模式在 3D 场景内（还没有射线目标）会自动退回场景画面。设置项为 `%LOCALAPPDATA%\PaperSpace\settings.ini` 的 `screenshot_mode`：`0`/`1`=场景画面、`2`=目标窗口、`3`=全屏桌面。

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

## 模型实体（第二实体，`src/entity_bridge.h/.cpp` + `src/interactor.h/.cpp`）

PaperSpace 里除了用户自己的主体（鼠标/视角/相机/魔方）外，还有一个独立的「模型实体」，由本地模型或云端模型经本机回环 HTTP 驱动；它只移动自己，不碰用户的鼠标、视角和相机。**模型和用户走同一套交互状态机**：同一个 `Interactor`、同一条 `SceneGraph::Pick` 射线拾取、同一套悬停/按下/拖动/松开与落位逻辑，只是各自有独立的状态槽（`InputSource::User / Model`）。

- 监听：`127.0.0.1:8077`（Winsock 后台线程 → 渲染线程每帧排空命令队列；状态由互斥量保护的快照发布，不把网络/推理塞进渲染线程）。
- `GET /entity/state`：返回 `owner`（local/cloud/none）、`phase`（idle/moving/aiming/acting/blocked）、`pos/target`、`focused_card/focused_hwnd/focused_title` 和场景卡片列表 `cards[{index,hwnd,title,pos}]`。`focused_*` 现在是模型射线真实 Pick 的命中结果，不再是按索引直接赋值。
- `POST /entity/move`：`{"x","y","z","duration"}` 或 `{"card":N,"u":0,"v":0,"standoff":0.42,"duration":0.55}`（`card` 为 0-based index；目标点会夹在默认视野内，避免最左/最右列跑出屏幕）。
- `POST /entity/aim`：`{"card":N}` 或 `{"hwnd":"0x..."}`；`card=-1` 清除目标，目标按 HWND 校验，卡片重排不漂移。
- `POST /entity/press`：模型在目标卡上按下左键（可选 `card/hwnd/u/v` 先改指向）。按下瞬间冻结指针方向；之后 `POST /entity/move` 平移实体本身，射线随之平移，命中点 1:1 跟手，走和用户完全相同的 `Grab`/平面拖动/落位路径。`POST /entity/release`：松开；移动过就放下卡片，未移动只记一次单击（卡内动作分流尚未做）。
- 所有权闸门 `CardClaim`：每张卡同一时刻只有一个持有者。用户可无条件抢占（模型正在拖的卡用户一拿就走）；模型只能在卡片 Free 时拿到，用户持有期间模型按下会被拒绝（日志 `[claim] deny card=N by=model reason=user-held`，`phase=blocked`），不会改用户的卡。
- `POST /entity/owner`：`local`（青蓝）/`cloud`（紫）/`none`（灰）；`POST /entity/stop`、`POST /entity/reset`。
- 视觉：实体由真实交互状态驱动。每个来源各自画一张同形状/同宽度的悬停描边（用户蓝/拖动橙，只在 3D 准星模式；模型青蓝/紫/灰，任何模式都亮，两源同时悬停就两张都亮）；指向射线起点是实体位置、终点是 `Pick` 的真实命中点；模型拖动时卡片与用户拖动一样跟手，没有独立的弧线表演。
- 8081 网页的「本地模型操作」开关（`POST /mode`）会同步 `POST /entity/owner`，切换纯本地/云端时实体颜色一起变；`GET /status` 会节流重试。
- 调试：`PaperSpace.exe --entity-selftest` 固定初始相机、忽略真实键鼠，模型源指向 0 号卡、用户源固定悬停 7 号卡，用于无人干扰地验证双源独立 hover 并截图。
- 8081 调度器的对话工具：`entity_state / entity_move / entity_aim / entity_press / entity_release / entity_stop`；云端模式下由云端大脑（function calling）接管，纯本地模式由本地意图模型解析并调用。

## 触控串流（手机手势层，`/touch/*`）

给「PC 用 Sunshine + 原版 Moonlight 串流到 Android，手机端用透明悬浮层 App 读手势」场景新增的本机回环 HTTP 接口。手机端不依赖 Moonlight 的触控→鼠标翻译，而是通过 `adb reverse tcp:8077 tcp:8077` 访问 `http://127.0.0.1:8077`：

- `GET /touch/state`：轮询 `mode`（scene/ray/settings）、`yaw/pitch/pos`、壳客户区 `w/h`、`ray_on_card`。
- `POST /touch/look|move|pointer|button|back`：HTTP 线程只解析+入队并立即返回 `{"ok":true,"queued":true}`；渲染线程每帧排空执行，操作的是**用户自己的** Player/相机/射线虚拟光标，不碰 `/entity/*` 的模型实体状态机。
- scene 点击在渲染线程内做 Pick + `EnterRayPointer`（不用 SetCursorPos/SendInput）；ray 内点击用 `SendInput` 合成原生按键，`dwExtraInfo=0x50530054` 供 `WH_MOUSE_LL` 钩子识别并排除计数。
- 自测：`PaperSpace.exe --touch-api-selftest`（无壳，起临时回环端口验证解析/队列/快照/路由）。

完整接口字段、curl 示例、线程模型、与 `/entity/*` 的分工、已测/未测和真机手工清单见 [`docs/TOUCH_HTTP_API.md`](docs/TOUCH_HTTP_API.md)。第一步（Moonlight 注入位移进射线模式）见 [`docs/TOUCH_MODE.md`](docs/TOUCH_MODE.md)。

### 手机手势 WebSocket 桥（S1，`/ws`）

在 8077 之外新增独立回环 WebSocket：`ws://127.0.0.1:8078/ws`（`--ws-port=` 可改）。手机端裸 Activity 采集单指 down/move/up 和 `mode` 后经 WS 发来；PC 端 WebSocket 线程只做解析/入队，渲染线程把事件翻译成 `PointerSample{source=User}` 喂给现有 `Interactor::Submit`（复用唯一 Pick、单击判定和 `TakeClick` 的 `--desk`/鼠标分支），不在触摸层自建 Pick、不直接调 `EnterRayPointer`、不碰 Windows 触摸注入 API。断线/切换 mode 会 `epoch++` 清队列并 `ForceRelease(User)`；WS 拥有输入时旧 8077 `/touch/*` 队列被显式丢弃并补发 hold 的 up。

协议样例、S1-00 决策和已知限制见 [`docs/TOUCH_WS.md`](docs/TOUCH_WS.md)；USB 联调用 `adb reverse tcp:8078 tcp:8078`。自测：`PaperSpace.exe --touch-ws-selftest`。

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

最新交接单（2026-12-29，给接手 AI：当前状态、待修 bug 与证据、验证方式）见 [`docs/HANDOVER_2026-12-29.md`](docs/HANDOVER_2026-12-29.md)。

## 反馈

- 发现问题、有建议、想加功能：直接开 [Issue](https://github.com/adyjk/PaperSpace/issues)（模板不限，写清现象/期望/系统版本即可）。
- 想直接改：欢迎提 PR，构建方法见上，改完请说明验证方式。
- 跨虚拟桌面抓窗口、浏览器「不遮挡停渲染」的实测结论（含踩过的坑）见 [`docs/reports/2026-12-29_多桌面同时保活_第四轮.md`](docs/reports/2026-12-29_多桌面同时保活_第四轮.md) 与 [`docs/reports/2026-12-29_给TRAE宝_WGC与跨桌面抓帧.md`](docs/reports/2026-12-29_给TRAE宝_WGC与跨桌面抓帧.md)。
