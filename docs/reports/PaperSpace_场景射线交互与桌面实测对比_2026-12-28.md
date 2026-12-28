# PaperSpace 场景射线交互 vs 真实桌面交互实测对比

日期：2026-12-28  
测试窗口：PSIT READY 3（`hwnd=0x9E09A8`，专用 Edge 测试页 `http://127.0.0.1:8765/page`）  
数据来源：

- 页面事件：`D:\ps_spike\interaction_events.jsonl`（由 `D:\ps_spike\psit_server.py` 接收）
- PaperSpace 日志：`C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace\build\Release\paperspace.log`
- 测试页：`D:\ps_spike\ps_interaction_test.html`

---

## 1. 一句话结论

**本轮最终场景测试里，坐标映射本身是准的：悬停、单击、拖动、滑块、文本选择、屏外按钮、Ctrl+R 刷新都命中了正确元素；最大的坑是“点击后真实窗口顶到场景上”，已定位并修复。**  
但还有 4 个问题要分开看：

1. **双击**：页面收到 2 次 `click`（间隔 199ms、同坐标），但没收到 `dblclick`；桌面第二轮也同样出现过一次，暂不能直接归因于场景映射，需要补测 `event.detail` / 系统双击判定。
2. **右键**：场景里右键按了 3 次 `mousedown` 才出现 1 次 `contextmenu`；桌面第二轮是 1 次成功，需要查 `RayMouseProc` 是否吞了右键抬起或窗口焦点状态。
3. **滚轮**：最终场景测试的指针**没有进入过 `#scroll` 区域**，事件数 `wheel=0/scroll=0`，所以这一项是“未覆盖”，不能判定为失败；需要单独补测。
4. **键盘输入**：最终场景测试里 `keys=0`，输入框内容是“拖选文字拖进输入框”导致的 `input=1`，不是键盘打字；键盘直送需单独补测。

---

## 2. 测试过程与对比口径

用户手动操作了两轮：

- **桌面第一轮（loads=1）**：桌面普通光标完整试过，包含多次重试。
- **桌面第二轮（loads=2，13:01:49–13:02:58）**：刷新后的桌面标准轮，下面作为主要桌面基线。
- **场景轮（loads=3，13:11:23–13:12:28）**：PaperSpace 射线模式，按同样测试页操作，13:12:28 按 `Ctrl+R` 后刷新为 loads=4。

> 说明：场景轮里 `click` 的累计值包含 13:03、13:09 之前两次旧的点击，所以下表的“场景轮事件数”按 13:11:20 之后的增量统计。

### 2.1 逐项对比表

| 操作 | 桌面第二轮（loads=2） | 场景射线轮（13:11:20 后） | 判定 |
|---|---|---|---|
| 悬停 HOVER | `hover-enter=4 / hover-leave=4` | `5 / 5` | ✅ 通过 |
| 单击 CLICK 按钮 | `btn-click=1` | `btn-click=1` | ✅ 通过 |
| 双击 DOUBLE CLICK | `dbl-click=2`，`dbl-dblclick=0`（间隔 220ms） | `dbl-click=2`，`dbl-dblclick=0`（间隔 199ms，同坐标） | ⚠️ 本轮两边都未触发 `dblclick`，待定位 |
| 右键 RIGHT CLICK | `rclick-down=1`，`rclick=1` | `rclick-down=3`，`rclick=1` | ⚠️ 场景里前两次右键未出菜单，第三次才成功 |
| 滚轮滚动 | `wheel=8`，`scroll=44`，`scrollX=21` | `wheel=0`，`scroll=0`；指针未进入 `#scroll` | ⬜ 场景轮未覆盖 |
| 拖拽 DRAG HERE | `drag-down/up=4` 对，末次 `dx=30, dy=11` | `drag-down/up=1` 对，`dx=67, dy=-1`，`drag-move=160` | ✅ 通过 |
| 滑块 range | `range=23`，终值 18 | `range=26`，终值 40 | ✅ 通过 |
| 文本选择 | `selection=4`，`sel=97` | `selection=1`，`sel=97` | ✅ 通过 |
| 输入框 | `input=1`，`keys=0`，内容长度 97（拖选文字带入） | `input=1`，`keys=0`，内容长度 97（同样为拖选带入） | ⬜ 两边本轮都没真正测到键盘打字 |
| 屏外按钮 | `off-click=1` | `off-click=1` | ✅ 通过 |
| Ctrl+R 刷新 | 13:02:59 `loads=3` | 13:12:28 `loads=4` | ✅ 通过 |
| 窗口遮挡场景 | 不适用 | 修复前：点一下蓝色按钮就盖上来；修复后：整轮连续完成，未再被盖住 | ✅ 已修复并验证 |

---

## 3. 本轮已修复的问题：点击后真实窗口顶到场景上

### 现象

射线模式里点蓝色“点击”按钮后，真实 PSIT 窗口跑到 PaperSpace 场景上面（截图里左边是带标题栏的真实窗口，右边/底部还能看到 PaperSpace 场景与提示条）。

### 根因（两层）

1. **进入射线模式时，焦点交给目标窗口后，系统会把它放到置顶窗口带顶部**；代码原来只在“前台 HWND 变化”时把壳重新置顶。
2. **点击本身也会把目标窗口提到置顶带顶部**，但此时前台 HWND 没变（本来就在目标窗口），所以“前台变化”分支不会触发。  
   第一次进入时还有一次前台变化可兜底；重复进入或点击后，这个兜底就失效了。

### 已落地的修改（`src/main.cpp`）

1. 把原来的函数内 `static HWND s_lastFgRay` 改为全局 `g_rayLastFg`，并在 `EnterRayPointer` / `ExitRayPointer` 时置空，避免跨会话残留。
2. `RayActivateTarget` 调用 `RayFocusTarget(hwnd)` 后，立刻重新 `SetWindowPos(g_shell, HWND_TOPMOST, ..., SWP_NOACTIVATE)`。
3. **射线模式主循环每帧都执行一次**：目标窗口有效时，把 `g_shell` 压回置顶带顶部（`SWP_NOACTIVATE`，不抢键盘焦点）。

### 验证

- 修改前日志：`[ray] foreground -> 0x9E09A8 (shell=0 target=1) shell re-asserted topmost` 之后仍会弹出。
- 修改后 13:11:23–13:12:28 整轮射线会话连续走完悬停→单击→双击→右键→拖拽→滑块→屏外按钮→选字→输入→刷新，PaperSpace 没有被真实窗口盖住，页面事件也都送达。

---

## 4. 仍需处理 / 待补测的问题

### 4.1 双击：场景只收到两次 click，没有 dblclick

- 场景轮：`13:11:43.764`、`13:11:43.963` 两次 `dbl-click`，间隔 199ms，坐标同为 `475,108`，但 `dbl-dblclick=0`。
- 系统参数：`GetDoubleClickTime=550ms`，`SM_CXDOUBLECLK=4`，`SM_CYDOUBLECLK=4`，按理应判定为双击。
- 桌面第二轮也出现过同样情况：`13:02:05.020`、`13:02:05.240`，间隔 220ms，同坐标，也没有 `dblclick`；桌面第一轮是成功的（`dbl-dblclick=3`）。
- **不要直接改映射坐标**；先补两类日志：
  1. 页面记录 `mousedown/mouseup/click` 的 `event.detail`，以及 `event.timeStamp`，看浏览器是不是没把第二次 click 算成双击；
  2. PaperSpace 在射线模式记录每次物理左键 down/up 的时间和屏幕坐标（或目标窗口实际 `WM_LBUTTONDBLCLK`）。
- **重点怀疑点**：射线主循环每帧都 `SetCursorPos(sp.x, sp.y)`（即使坐标没变也调用），是否不断重置了系统双击判定；如果证实，改成“坐标变化超过阈值才 `SetCursorPos`”或“目标坐标未变化时不调用”。
- 另一个方向：双击间隔只有 200ms 左右，需确认物理鼠标是“快双击”还是两次单点；先把事件时间戳打全，再决定是否要在射线模式里额外合成 `WM_LBUTTONDBLCLK`。

### 4.2 右键：3 次 mousedown 才出 1 次 contextmenu

- 场景轮：`13:11:48.680`、`13:11:48.880` 两次右键 down 后没有 `contextmenu`，`13:11:51.514` 第三次右键 down 后，`13:11:51.646` 才收到 `rclick`。
- 页面已经收到 `mousedown`，说明 down 送达了；`contextmenu` 通常在右键抬起时触发，怀疑第一次/第二次的 **右键 up 被吞**，或窗口激活状态导致 Chromium 忽略。
- 需要检查 `RayMouseProc`：
  - 目前用每帧 `g_rayOnCard` 判断是否放行 `WM_RBUTTONDOWN/UP`；如果 down 在卡片上、up 瞬间 `g_rayOnCard` 变 false，就会吞掉 up。
  - 建议改为**按下时锁定本次按键归属**：`WM_RBUTTONDOWN` 放行且记录 `g_rayBtnDownOnCard=true`，对应的 `WM_RBUTTONUP` 无条件放行，直到抬起结束；左键/中键同理。
  - 同时在 `RayMouseProc` 记录右键/中键/滚轮被吞或放行的日志，方便判断。
- 桌面第一轮同样出现过 `rclick-down=8 → rclick=3`，说明人工右键可能本来就会有重试；但场景里“down 已到、menu 没出”仍值得查清楚。

### 4.3 滚轮：场景轮未覆盖

- 场景轮最终指针 target 统计里没有 `scroll`，也没有 `wheel/scroll` 事件；所以不能判定滚轮在射线模式失效。
- 需要单独补测：进入 PSIT 射线模式后，把虚拟指针移到左侧滚动框（CSS 约 `40..340 × 330..580`），上下滚 2～3 格，再 `Shift+滚轮` 横向滚。
- 补测时建议日志记录：
  - 物理滚轮事件（RawInput / `WM_MOUSEWHEEL`）有没有到 PaperSpace；
  - `RayMouseProc` 是否吞掉 `WM_MOUSEWHEEL/WM_MOUSEHWHEEL`；
  - 目标窗口是否收到滚轮（页面 `wheel` 事件坐标、`deltaX/deltaY`）。
- 注意 `WM_MOUSEWHEEL` 按前台/焦点窗口路由：射线模式壳要保持置顶且不抢前台，前台必须是目标窗口，否则滚轮会进壳的 `WndProc` 被 `g_wheelAccum` 吃掉。

### 4.4 键盘输入：最终场景轮未覆盖

- 页面最终 `keys=0`，输入框的 97 个字符是拖选文字拖进输入框造成的；不是键盘打字测试。
- 桌面第一轮曾验证过 `keydown=7`、输入正常；射线模式此前也验证过“不点击直接发 ABC 进输入框”，但本轮没有重新覆盖。
- 建议补测：场景里点输入框→键盘输入 `abc`→看 `keydown` 是否递增、`input` 值是否为 `abc`。

### 4.5 虚拟光标滑出卡片会切换到其它窗口

- 日志出现：射线测试过程中 `active target -> 0x40612 "开机内存占用情况 - 豆包" (old=0x9E09A8)`，随后一次物理左键直接送到了豆包窗口。
- 这是“自由虚拟光标可跨卡片滑动”的设计结果；但用户测试时会以为是当前卡片点击没反应/乱点。
- 建议：
  - 双击、按住拖动等连续操作期间**锁定活动目标窗口**（至少一个双击时间窗口内不切目标）；
  - 场景中给当前活动目标卡片明显高亮/边框，切换目标时提示；
  - 或提供“当前卡片内锁定指针”模式，避免细调控件时滑出卡片。

### 4.6 超屏窗口与纹理尺寸误差（本轮未复现）

- 本轮 PSIT 窗口位置 `(40,346)-(2240,2046)`，完全在 3840×2160 屏幕内，所以之前抖音窗口“大半在屏幕外 → `SetCursorPos` 被系统夹到屏幕底边 → 点击偏高约 316px”的问题**本轮没有覆盖**。
- 细控件（评论按钮、图标等）仍建议按原报告处理：WGC 纹理尺寸与 `DWMWA_EXTENDED_FRAME_BOUNDS` 统一、超屏窗口临时移入工作区再恢复、`SetCursorPos` 后校验实际 `GetCursorPos`（只做检测）。

---

## 5. 本轮映射坐标证据

场景轮页面收到的点击/拖动坐标（CSS 像素）：

- CLICK：`250,103`（按钮范围 `40..340 × 40..150`）→ 正确
- DOUBLE CLICK：`475,108`、`475,108`（范围 `380..680 × 40..150`）→ 位置正确，未触发 dblclick
- RIGHT CLICK：`839,97`（范围 `720..1020 × 40..150`）→ 位置正确
- DRAG：`521.1,245.6 → 588.3,244.4`（范围 `380..680 × 180..300`）→ 正确
- range：最后到 40（桌面轮 18，拖动幅度不同，非映射错误）
- OFFSCREEN：`582,702`（范围 `380..680 × 660..760`）→ 正确
- 文本选择：`sel=97` → 正确
- 屏外按钮/滚动/输入区都在正确卡片内；`Ctrl+R` 刷新成功到 loads=4

结论：**本轮最终版不存在整体偏移/错位；剩余问题集中在“事件识别（双击/右键抬起/滚轮路由）”和“目标切换/未覆盖项”。**

---

## 6. 建议修改优先级

1. **P0｜补双击/右键/滚轮日志后再改代码**：页面记录 `mousedown/mouseup/click` 的 `detail` + 时间戳；PaperSpace 记录物理按键 down/up 时间、屏幕坐标、`RayMouseProc` 放行/吞事件日志。
2. **P0｜修右键抬起被吞风险**：`RayMouseProc` 改为按下时的归属锁定，down 放行则配对 up 必放行；滚轮在 `g_rayOnCard` 时明确放行。
3. **P0｜减少无效 `SetCursorPos`**：射线循环仅在目标屏幕坐标变化时才调用 `SetCursorPos`，排除其干扰系统双击判定的可能。
4. **P1｜补测清单**：滚轮（纵向/横向）、键盘打字、超屏抖音窗口点评论、双击评论按钮。
5. **P1｜操作期间锁目标**：双击/拖拽期间冻结活动目标，防止滑到豆包等其它窗口误点。
6. **P2｜精度收尾**：WGC 纹理尺寸做 UV 基准、超屏窗口移入工作区并恢复 `WINDOWPLACEMENT`、`GetCursorPos` 夹取检测。

---

## 7. 附：关键原始日志摘录

```text
# 射线进入（目标焦点交接后，目标窗口临时置顶）
[ray] focus target=00000000009E09A8 method=attach_setfocus ok=1 fg=00000000009E09A8
[ray] active target -> 00000000009E09A8 "PSIT READY 3" ...
[selfcheck] MODE_SWITCH{from=3D, to=ray_pointer, reason=enter_ray_pointer, ...}

# 修复前：点击后仍会弹真实窗口
[ray] foreground -> 00000000009E09A8 (shell=0 target=1) shell re-asserted topmost
# -> 随后真实 PSIT 窗口盖到场景上（用户截图）

# 修复后：每帧压壳，整轮事件继续送入 PSIT
[ray] physical LMB down (native -> 00000000009E09A8)
[ray] physical LMB up
...

# 测试中虚拟光标滑出 PSIT 卡片，目标切到豆包
[ray] active target -> 0000000000040612 "开机内存占用情况 - 豆包" (old=00000000009E09A8)
[ray] physical LMB down (native -> 0000000000040612)

# 页面事件摘要
# 场景轮（13:11:20 后）:
# hover-enter=5 hover-leave=5 btn-click=1 dbl-click=2 (无 dbl-dblclick)
# rclick-down=3 rclick=1 drag=1 range=26 off-click=1 selection=1 input=1
# wheel=0 scroll=0 keys=0
```