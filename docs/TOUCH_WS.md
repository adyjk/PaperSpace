# 手机手势 WebSocket 桥（S1 最小闭环）

默认入口：`ws://127.0.0.1:8078/ws`（`--ws-port=` 可改；只 bind 回环）。USB 场景：

```powershell
adb reverse tcp:8078 tcp:8078
```

手机端测试页（TouchOverlay 工程的 `WsProbeActivity`）用 `adb shell am start -n com.paperspace.touchoverlay/.WsProbeActivity` 打开。

## 协议 v1（仅单指 + mode）

连接后第一条业务消息必须是 `mode`；`seq` 每连接从 1 递增、重连归零；PC 只回 `mode_ack`，不给手势回包、不回传命中卡片。`mouse` 下 PC 丢弃 pointer；`auto` 在 v1 等同 `touch`（`effective` 固定为 `touch`）。

```json
{"v":1,"type":"mode","seq":1,"mode":"touch"}
{"v":1,"type":"mode_ack","seq":1,"ok":true,"mode":"touch","effective":"touch"}
{"v":1,"type":"pointer","seq":2,"action":"down","x":0.5123,"y":0.4381}
{"v":1,"type":"pointer","seq":3,"action":"move","x":0.5150,"y":0.4402}
{"v":1,"type":"pointer","seq":4,"action":"up","x":0.5150,"y":0.4402}
```

- `x,y`：相对 PaperSpace 壳客户区的 0..1 归一化坐标，`y` 向下。手机端必须把串流画面内容区（黑边剔除后）映射到这个参考面。
- 非法 mode：`{"v":1,"type":"mode_ack","seq":N,"ok":false,"mode":"...","effective":"...","err":"bad_mode"}`；指针/JSON 非法只记日志丢弃。
- 0-1 不携带手机时间戳。

## S1-00 决策记录

1. **卡内交互只承诺到墙层**：WS 语义层只做场景里的指针/点选（以及后续的卡片拖动、缩放），不承诺对卡片里真实窗口的点击/输入。
2. **断线 = 取消**：连接关闭、被新连接替换、`mode` 切换时 `epoch++` 并清空旧 WS 队列；渲染线程发现 epoch/conn 变化调用 `Interactor::ForceRelease(User)` 并丢弃待消费单击，不发“松开”从而不产生幽灵点击。Android 侧 `ACTION_CANCEL/onPause` 用 `up` 收尾。
3. **Overlay 三层窗口（阶段 3）**：全屏采集层只在 touch/auto 可触摸，mouse 必须放行；全屏视觉层永远 `NOT_TOUCHABLE`；小圆点/面板是独立的小型可触摸窗口。
4. **黑边坐标**：协议坐标以 PaperSpace 壳客户区为参考面，手机端负责串流内容区→壳客户区的映射；0-1 仅记录偏移，阶段 4 之前必须解决。

## S1-05：走 Interactor 唯一入口

WS 输入不新增 `InputSource`，也不在触摸层写 `g_scene.Pick` 或直接 `EnterRayPointer`。渲染线程每帧：

1. `TouchWsPollFrame()` 最多推进一次 down/up 沿（同一帧 down+up 的消息会分两帧处理，避免快速点按被合并掉；move 只保留最新值）；
2. 当 `TouchWsBridge::OwnsInput()`（有连接、已收到 mode、非 mouse）时，把归一化坐标换算成相机射线，填进 `PointerSample{source=User}` 的 `origin/dir/lmbDown/lmbPressed/lmbReleased`，按 WS 的 down 沿覆盖原来的物理鼠标 LMB；
3. 统一交给现有的 `g_interactor.Submit(userSample, g_scene)`：Pick、悬停、按下、拖动、松开判定、`TakeClick(User)` 全部复用；
4. `TakeClick(User)` 的结果仍在原来的 Scene 分支消费：`--desk` 走 `ActivateWindow`，否则 `EnterRayPointer` —— 与鼠标路径一致。

因此 TRAE 指出的第 1/2/3/4/8 条冲突被入口形态一次性消掉；第 5/6/7 条由现有 `TakeClick` 分支/显式互斥处理。副作用是 `hoverCard` 随触摸射线变化，Enter 键、日志、弹层锚点会看到这个悬停位置（这是“触摸拥有指针”语义的直接结果，阶段 2 再按需强化）。

## 与旧 `/touch/*` HTTP 的互斥

WS 会话处于 touch/auto 且 `OwnsInput()` 为真时，`TouchDrainCommands()` 只排空并丢弃 8077 `/touch/*` 队列、补发已按住的 HTTP 按钮的 up、清空限时移动，不再让两套语义同时驱动用户状态。`mouse` 模式下 WS 不拥有输入，旧接口不被门禁拦截；为避免双驱动，测试/使用时应只启用一个入口。

## 已知限制（S1）

- 不处理卡内真实窗口输入（见 S1-00 第 1 条）；点卡进入射线模式后，本阶段没有 WS 的返回/卡内操作，需用 PC 的 ESC 返回。
- 不做延迟补偿、时钟校准、多指 pinch、拖拽（`dxPixels/dyPixels` 目前为 0，仅点选）；`TouchWs` 的 state 字段 `mode/pos` 不提供给手机，手机只能靠 `mode_ack` 知道被请求模式与 effective。
- 坐标参考面未自动校准：需要 Moonlight 画面比例与 PaperSpace 客户区一致，或手机端先自行补偿黑边。
- WS 服务只 bind 回环；WiFi 直连需另行改绑定并加鉴权，不在 S1 范围。
- 自测：`PaperSpace.exe --touch-ws-selftest` 验证 SHA1/Base64/JSON 解析；协议级可用任意 WebSocket 客户端回放上面的 JSON。真机仍需验证点卡命中、断线清理、与 Moonlight 同时运行的稳定性。
