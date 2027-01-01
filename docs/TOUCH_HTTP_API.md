# PaperSpace 触控 HTTP API（`/touch/*`，v1）

面向「手机透明手势层 App → PaperSpace」的本机回环 HTTP 接口。手机用 **原版 Moonlight + Sunshine**
看 PC 画面，手势力由叠在 Moonlight 上的透明悬浮层 App 读取，再通过 `127.0.0.1:8077` 发给 PaperSpace。
Moonlight 自己的「触控→鼠标」翻译在 v1 中不使用。

本文只描述 PC 端。第一步（Moonlight 注入鼠标位移到射线模式）见
[`TOUCH_MODE.md`](TOUCH_MODE.md)。

## 与 `/entity/*` 的分工

| 通道 | 操作对象 | 队列/快照 | 备注 |
| --- | --- | --- | --- |
| `/entity/*` | 模型实体（`ModelEntity` + `Interactor(InputSource::Model)`） | `EntityBridge::cmds_` / `snap_` | 保持原样，本次不改字段/语义/状态机 |
| `/touch/*` | **用户自己的** `Player pl`（yaw/pitch/pos）、射线虚拟光标 `g_rayTarget*`、`InputMode` | `EntityBridge::touchCmds_` / `touchSnap_` | 新队列、新快照，与 `/entity/*` 互不读写 |

两条通道在同一个 `EntityBridge` 后台线程/同一个 `127.0.0.1:8077` 上，但命令队列、状态快照、端点完全分离。
`/touch/*` 不移动模型实体、不改 `g_entity`/`g_modelIntent`/`Interactor` 的模型状态，也不影响
`GET /entity/state` 的字段和 `/entity/*` 的模型状态机。

## 线程模型

- HTTP 线程（`EntityBridge::ServerLoop` → `HandleClient`）：只做 JSON 解析、校验、入队；
  `GET /touch/state` 只读互斥量保护的快照。**不等待渲染线程，不碰 D3D/窗口/Player/SceneGraph**。
- 渲染线程（`src/main.cpp` 主循环）：每帧 `TouchDrainCommands` 排空命令队列并执行；
  每帧 `PublishTouchState` 发布 `mode/yaw/pitch/pos/w/h/ray_on_card` 快照。
- 所有命令 POST **入队即返回**：`{"ok":true,"queued":true}`（HTTP 200）。因此 POST 响应里
  **没有** `hit/card`；手机端用 4–5Hz 的 `GET /touch/state`（`mode` / `ray_on_card`）感知执行结果。
- 同一帧/相邻帧的多个命令按到达顺序执行；射线模式一次按键会等本帧
  `Pick → 钉光标 → g_rayOnCard` 完成后再发，后续命令顺延到下一帧，保证 `down → pointer* → up`
  的顺序和 `up` 不丢。
- 壳隐藏时（桌面逻辑 / `--desk` / 自检）没有可操作的卡片墙：渲染线程会排空并丢弃队列，
  避免恢复显示后执行陈旧手势；`/touch/state` 仍发布当前快照。

## 接口

所有坐标 `x,y` 是 **PaperSpace 壳客户区归一化坐标**：`x=0` 最左、`x=1` 最右；`y=0` 最上、
`y=1` 最下。请求体是扁平 JSON 对象，UTF-8；未知字段、未知 `button/action`、缺必填字段返回
HTTP 400 + `{"ok":false,"error":"..."}`，不会崩溃。`/touch/*` 只绑 `127.0.0.1`，v1 不加 token。

### GET `/touch/state`

```json
{"ok":true,"mode":"scene","yaw":0.0,"pitch":0.0,"pos":[0.0,1.2,0.0],"w":3840,"h":2160,"ray_on_card":false}
```

- `mode`: `"scene"` | `"ray"` | `"settings"`。`InputMode::CardPointer`（旧指针模式）归到最接近的 `"ray"`。
- `yaw/pitch`: 度，来自 `pl.yaw/kDeg`、`pl.pitch/kDeg`。
- `pos`: 米，`pl.pos`（`[x,y,z]`）。
- `w/h`: 壳客户区像素尺寸，至少 1。
- `ray_on_card`: 仅射线模式且当前虚拟光标命中可抓卡片时为 `true`，否则 `false`。

### POST `/touch/look`

```json
{"dx":12.5,"dy":-3.0}
```

相对鼠标位移（正右/正下）。`scene`/`ray` 模式下按现有鼠标转头公式：
`pl.yaw += dx*mouseSensDeg*kDeg`、`pl.pitch -= dy*mouseSensDeg*kDeg`，pitch 仍 clamp 到
`±75°`，yaw 仍 ±2π 回绕。`settings` 模式忽略。不碰系统光标，也不经过 `CrosshairInput`。
返回 `{"ok":true,"queued":true}`。

### POST `/touch/move`

```json
{"forward":0.0,"right":1.0,"up":0.0,"ms":120}
```

- 三个分量服务端 clamp 到 `-1..1`；`ms` clamp 到 `50..2000`（`0` 或全零向量 = 立即停止，允许）。
- 从渲染线程取走命令起，在接下来 `ms` 毫秒内按 `g_settings.moveSpeed * dt` 持续移动；
  方向与键盘 WASD 同一套 `sin/cos(pl.yaw)` 公式、同一水平归一化规则，但**不受 Shift 加速**。
- 只在 `scene` 模式生效；`ray`/`settings` 期间忽略（计时仍会走到期后清掉）。新命令覆盖旧向量与到期时间。
- 返回 `{"ok":true,"queued":true}`。

### POST `/touch/pointer`

```json
{"x":0.5,"y":0.42}
```

仅 `ray` 模式有效：把射线虚拟光标目标设为 `(x*(w-1), y*(h-1))`（写 `g_rayTargetX/Y`，
现有平滑/限窗逻辑照旧）。其他模式忽略但仍是 `queued:true`。不改变任何按键状态。
返回 `{"ok":true,"queued":true}`。

### POST `/touch/button`

```json
{"x":0.5,"y":0.42,"button":"left","action":"click"}
{"x":0.5,"y":0.42,"button":"left","action":"down"}
{"x":0.5,"y":0.42,"button":"left","action":"up"}
{"x":0.5,"y":0.42,"button":"right","action":"click"}
{"x":0.5,"y":0.42,"button":"wheel","action":"wheel","notches":1}
```

- `button`: `left` | `right` | `middle` | `wheel`；`action`: `down` | `up` | `click` | `wheel`；
  `notches` 可选（默认 1，clamp ±100；一格 = `WHEEL_DELTA` = 120，向上为正）。
- **scene**：只处理 `left` 的 `click`/`down`（`up` 忽略）。按该点从相机做一次与射线模式相同的
  `相机投影 → SceneGraph::Pick`；命中可抓卡片才 `EnterRayPointer`，并把 `g_rayTargetX/Y`、
  `g_rayPosX/Y` 设为手指点；没命中无操作。**绝不 SetCursorPos/SendInput**，避免污染
  `CrosshairInput` 的转头。其他按键/组合忽略。
- **ray**：先设虚拟光标目标；等本帧 Pick/钉光标（或下一帧）后，在当前已钉住的系统光标位置
  用 `SendInput` 合成原生鼠标按键（不移动坐标）。`click` = down+up（同一次 `SendInput`），
  `down` 保持到 `up`（供拖拽），右键/中键同理，`wheel` 发滚轮。若未命中卡片：
  `left` 的 down/up/click 一律不转发，并置 `g_rayEsc` 退出射线（等价 ESC）；
  right/middle/wheel 忽略。
- **settings**：全部忽略（不点设置页）。
- 合成的 `INPUT` / `MSLLHOOKSTRUCT` 固定 `dwExtraInfo = 0x50530054`。`TouchHandleHookEvent`
  遇到这个标记直接 `return false`：不计入 Moonlight 注入位移/按键计数，不写
  `g_touchInjectedLmbDowns`，不走「注入左键点空白退出」分支；随后仍经过
  `RayMouseProc` 的 `!g_rayOnCard` 吞点击逻辑，所以空白事件不会漏给旧窗口。
  退出射线/退出程序时，若还有 `/touch/button` 按着的左/右/中键，会先在摘掉鼠标钩子后补发 up，
  避免系统按键卡在按下态。
- 返回 `{"ok":true,"queued":true}`；命中卡片与否则由 `/touch/state` 的 `mode=ray` 和
  `ray_on_card` 反映（执行结果不阻塞 HTTP 线程）。

### POST `/touch/back`

```json
{}
```

`ray`：退出射线回 scene（等价 `g_rayEsc`）；`settings`：不处理；`scene`：no-op。
返回 `{"ok":true,"queued":true}`；处理后的模式看下一次 `GET /touch/state`。

## curl / PowerShell 示例

```powershell
$base = 'http://127.0.0.1:8077'
curl.exe -s "$base/touch/state"
curl.exe -s -X POST "$base/touch/look"    -H 'Content-Type: application/json' -d '{"dx":12.5,"dy":-3.0}'
curl.exe -s -X POST "$base/touch/move"    -H 'Content-Type: application/json' -d '{"forward":0.0,"right":1.0,"up":0.0,"ms":120}'
curl.exe -s -X POST "$base/touch/pointer" -H 'Content-Type: application/json' -d '{"x":0.5,"y":0.42}'
curl.exe -s -X POST "$base/touch/button"  -H 'Content-Type: application/json' -d '{"x":0.5,"y":0.42,"button":"left","action":"click"}'
curl.exe -s -X POST "$base/touch/back"    -H 'Content-Type: application/json' -d '{}'
```

## 手机端配合方式

1. PC 启动 PaperSpace，确认日志 `[entity] bridge listening on 127.0.0.1:8077`。
2. PC 启动 Sunshine；手机用**原版 Moonlight** 连接并显示 PaperSpace 画面。
3. 手机安装透明手势层 App（独立工程，v1 约定包名 `com.paperspace.touchoverlay`），授予
   `SYSTEM_ALERT_WINDOW` 悬浮窗权限并启动前台服务。
4. USB 连接后执行 `adb reverse tcp:8077 tcp:8077`；App 默认地址填 `http://127.0.0.1:8077`。
   Moonlight 媒体流仍走 USB 组网，两者互不冲突。
5. App 以 4–5Hz 轮询 `/touch/state` 切手势语义；`scene` 发 look/button(left click)/move，
   `ray` 发 pointer/button/back，`settings` 只提示用户去电脑操作。

`/touch/*` 与 `touch_mode` 设置相互独立：`touch_mode=1` 是让 Moonlight 注入的相对鼠标位移
进入射线模式（第一步能力）；`/touch/*` 直接操作 Player/射线字段，不依赖 `touch_mode`。
两者同时使用时，本 API 的合成按键通过 `dwExtraInfo` 与 Moonlight 注入区分开。

## 日志（exe 同目录 `paperspace.log`）

全部以 `[touch]` 开头并按需限频：

- `[touch] look dx=.. dy=.. mode=.. yaw=.. pitch=..`（最多约 4 条/秒）
- `[touch] move forward=.. right=.. up=.. ms=.. mode=.. pos=..`（最多约 2 条/秒）、
  `[touch] move stop ...`、`[touch] move expire -> stop ...`
- `[touch] pointer xy=.. -> target=..`（最多约 4 条/秒）
- `[touch] scene button hit card=N hwnd=.. -> EnterRayPointer` / `scene button miss ... ignored`
- `[touch] button hit=1 card=N button=.. action=.. sent=.. ok=.. cursor=(x,y) extra=0x50530054`
- `[touch] button blank button=left action=.. -> exit ray (g_rayEsc, nothing forwarded)`
- `[touch] release held button=left on ray exit`
- 第一步 Moonlight 注入日志（`injected move` / `injected button` / `ray move src=...`）不变；
  本 API 自己的合成事件不会出现在 `injected move` 计数里。

## 自测

无壳、无设置、无单实例，起临时回环端口（系统分配），跑完即退：

```powershell
cd D:\deepseek\PaperSpace_touch_pc_build\Release
.\PaperSpace.exe --touch-api-selftest
$LASTEXITCODE
```

覆盖 12 项：`/touch/state` 默认字段、发布后快照值、look/move/pointer/button/back 的 JSON 解析与
入队出队、move 的 clamp/停止、未知字段/未知 action/缺字段/未知路由的 400 JSON、同帧多条命令顺序、
以及 `/entity/state` 与 `/entity/stop → PopCommand` 未被改动。结果写入 exe 同目录
`paperspace.log`（`[touch] api-selftest PASS ... checks=12 failures=0`）。

原有的 `--touch-selftest` 也扩展了确定性逻辑测试：带 `0x50530054` 的合成左键在空白处被吞、
不退出、不计入 Moonlight 注入计数；在卡片上原样放行。注入阶段依赖交互桌面，受限会话下
可能 `inject FAIL`（与第一步文档相同），`logic` 阶段仍应 PASS。

## 已测 / 未测

**本机已验证**

- CMake + MSVC Release（VS 18 Build Tools / MSVC 19.52 / Windows SDK 10.0.26100）编译通过，
  仅保留基线已有的 C4996 警告。
- `--touch-api-selftest`：12/12 PASS，退出码 0。
- `--touch-selftest` 的 `logic` 阶段 PASS（含新的 `dwExtraInfo` 标记用例）；`inject` 阶段在
  本构建会话因无法向交互桌面注入而 FAIL（与第一步相同，非逻辑失败）。
- 用 `--profile=pshttptest --bridge-port=18077 --selfcheck-standalone` 起隐藏壳实例实测
  `GET /touch/state`、五个 POST 路由、未知字段 400、`GET /entity/state`、`GET /entity/health`，
  返回均为约定 JSON。

**仍需真机/交互桌面验证**

- 真实 Pick + `EnterRayPointer` 进卡、射线 `Pick → SetCursorPos → SendInput` 点击落点、
  拖拽（down → pointer* → up）、右键菜单、滚轮方向/幅度。
- 在卡片上点击/拖动时目标窗口（Chromium/WebView2、资源管理器等）是否接受合成输入；
  高完整性级别窗口的 UIPI 拦截；多显示器/DPI/屏幕边缘。
- `/touch/back`、空白左键退出射线后旧目标窗口没有被误点；退出时补发的 up 是否释放干净。
- `/touch/look`、`/touch/move` 的手机手感（灵敏度、yaw/pitch 方向、移动速度、到期停止）。
- `touch_mode=1` 与 `/touch/*` 同时存在时 Moonlight 注入和本 API 合成事件互不干扰。
- 手机端 App 的完整手势 → HTTP → PaperSpace 链路。

## 手工验证步骤

1. 正常登录桌面启动 PaperSpace（`touch_mode` 可 0 或 1），确认日志有
   `[entity] bridge listening on 127.0.0.1:8077`。
2. 浏览器/终端执行上面的 curl 示例，`GET /touch/state` 应返回
   `mode=scene`、真实 `yaw/pitch/pos`、`w/h`。
3. 发 `/touch/look`，再查 state：`yaw/pitch` 按灵敏度变化；发 `/touch/move`（如 forward=1, ms=1000），
   观察 `pos` 变化且约 1 秒后停止；切到 ray/settings 后再发 move 应不移动。
4. scene 模式下对画面里一张卡片发 `button left click`（x,y 为该卡片屏幕归一化位置）：
   日志应出现 `[touch] scene button hit ... -> EnterRayPointer`，state 变 `mode=ray`；
   对空白点发同样请求应 miss、不改 mode。
5. ray 模式下发 `pointer` 到卡片上，确认虚拟光标移动；发 `button left click`，确认目标窗口
   收到点击，日志 `[touch] button hit=1 ... extra=0x50530054`；同一帧无 `[ray] physical LMB` 误报。
6. 发 `button left down` → 连续 `pointer` → `button left up`：目标窗口应正常拖拽，up 不丢。
7. 发右键 click、wheel notches=1/-1：确认右键菜单/滚动方向正确。
8. 射线模式下对空白发 left click：日志 `[touch] button blank ... -> exit ray`，下一帧 state 回
   `mode=scene`，且旧目标窗口未被点击。
9. 射线模式下按着左键时发 `/touch/back` 或 ESC：确认补发 up、退出后系统按键不粘连。
10. 设 `--profile` 隔离实例，用 `--ray-test=<标题>` 或手机端进卡，再重复第 5–9 步，
    验证 `touch_mode=1` 与 `/touch/*` 共存。

## 构建

```powershell
$cmake = 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
& $cmake -S D:\deepseek\PaperSpace_touch_pc -B D:\deepseek\PaperSpace_touch_pc_build -A x64
& $cmake --build D:\deepseek\PaperSpace_touch_pc_build --config Release
```

产物：`D:\deepseek\PaperSpace_touch_pc_build\Release\PaperSpace.exe`。
