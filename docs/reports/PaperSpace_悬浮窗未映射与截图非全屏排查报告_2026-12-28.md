# PaperSpace 悬浮窗未映射 & 截图非全屏 问题排查报告

- 日期：2026-12-28
- 目的：把已确认的事实、代码路径、日志证据和还没搞懂的问题写清楚，交给 TRAE 复核定位。前四节是“排查阶段（未改代码）”的记录；第五节是收到 TRAE/TapTap 复核后实际落地的改动、构建测试结果与仍需现场确认的点。
- 测试版本：`C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace\build\Release\PaperSpace.exe`（14:38 构建，含上一轮未提交的弹层改动）
- 现场操作：在资源管理器卡片里右键出菜单，并按 Win+V 出剪贴板；在操作过程中按 F12 截图。
- 相关日志：`C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace\build\Release\paperspace.log`

---

## 一、先说结论

### 1. 截图为什么不是全屏

当前 F12 截图不是“全桌面截屏”，而是按模式分成了两条路径，且没有设置项：

| 当前模式 | F12 实际截取内容 | 结果尺寸（本机日志） |
|---|---|---|
| 3D 场景模式（Scene） | PaperSpace 自己的 D3D backbuffer（3D 卡片墙当前画面） | 3840×2160，例如 `scene_20261228_143446_205.png` |
| 射线/真实窗口操作模式（RayPointer） | 当前活动目标窗口的 WGC 原始帧（只截那一个窗口） | 例如资源管理器 `1438×1303`、豆包 `1254×2053`、Edge `3840×2064` |

现场按 F12 时正处在资源管理器操作模式，所以只落了资源管理器窗口图，不是全屏：

```text
[shot] ...\window_Release 和 1 个其他选项卡 - 文件资源管理器_20261228_144405_706.png 1438x1303 saved=1 clipboard=1
[shot] ...\window_Release 和 1 个其他选项卡 - 文件资源管理器_20261228_144444_623.png 1438x1303 saved=1 clipboard=1
```

代码位置（`src/main.cpp`）：

- F12 逻辑约在 2677–2701 行：
  - `g_mode == InputMode::RayPointer`：截 `g_rayTarget`，走 `pool.CaptureLatestBgra(g_rayTarget, ...)`，命名 `window_<窗口标题>_...png`；
  - `g_mode == InputMode::Scene`：置 `wantSceneShot = true`，随后在约 3454–3460 行用 `g_renderer.CaptureBackBuffer(...)` 截 PaperSpace 3D 画面，命名 `scene_...png`。
- `screenshot.h/.cpp` 只负责把 BGRA 写 PNG + 写剪贴板，没有“全屏桌面截图”函数。
- `UserSettings`（`src/user_settings.h`）目前没有截图模式字段，设置页也没有截图分类项。
- 当前也没有接入 Windows 自带截屏（Win+Shift+S / 截图工具）；射线模式的 `WH_KEYBOARD_LL` 只吞 ESC 和 F12，不处理 Win+Shift+S。

**需要新增的设置（尚未实现，等 TRAE 给方案后再改）**

建议在设置页加“截图”分类，例如 `[screenshot] mode`：

1. `scene`：截 PaperSpace 当前 3D 场景画面（等价原 Scene 模式 F12）；
2. `active_window`：截当前聚焦/射线目标窗口原始分辨率（等价原 RayPointer 模式 F12）；
3. `fullscreen`：截整个主屏桌面合成画面（用户说的“全屏”）；
4. 可选：是否同时写入剪贴板 / 保存目录（现在固定写 `图片\PaperSpace\` 并写剪贴板，日志 `clipboard=1`）。

**还不确定、要问 TRAE 的点：**

- `fullscreen` 的“全屏”到底要哪种画面：
  - A. 整个桌面的实际合成画面（包含资源管理器、右键菜单、Win+V 剪贴板、任务栏）；
  - B. PaperSpace 3D 场景的整屏画面（当前 `scene_*` 已经是 3840×2160 整屏，但只有卡片墙，没有桌面弹层）；
  - C. 截 PaperSpace 壳在屏幕上的最终合成结果（含透明壳叠层）。
- 全屏桌面截图用哪条技术路线更稳：WGC 的 `GraphicsCaptureItem` 用主显示器（`CreateForMonitor`）抓整个屏幕，还是 GDI `BitBlt` 屏幕 DC？在 PaperSpace 的 `WS_EX_LAYERED | WS_EX_TRANSPARENT` 置顶壳存在时，二者分别会截到桌面真实窗口还是壳里的 3D 画面？
- 如果要在射线模式吞掉 F12 的同时支持 Win+Shift+S / 系统截屏，是否应直接放行 Win 键组合并唤起 `ms-screenclip:`？还是继续用内置 F12 + 模式设置即可？

---

### 2. 悬浮窗（右键菜单 / Win+V 剪贴板）为什么没有映射

**先说已确认的核心现象：这两个窗口被当成了“普通主窗口卡片”，不是弹层。**

现场日志里，在资源管理器射线会话期间，连续出现两个标题为 `主机弹出窗口` 的新主卡：

```text
[scene] new card hwnd=0000000000280C64 slot=0 live "主机弹出窗口" (total 12)
[scene] new card hwnd=0000000000240C32 slot=1 live "主机弹出窗口" (total 13)
[scene] layout cards=13 rows=4 cols=5 layoutScale=0.91 totalH=1.67m (view H=1.67m)
[capture] started hwnd=0000000000280C64 515x558 "主机弹出窗口"
[capture] started hwnd=0000000000240C32 515x136 "主机弹出窗口"
```

后面几轮也重复出现同样模式：

```text
[scene] new card hwnd=0000000000290C64 slot=0 live "主机弹出窗口" (total 12)
[scene] new card hwnd=00000000001200DA slot=1 live "主机弹出窗口" (total 13)
[capture] started hwnd=0000000000290C64 515x558 "主机弹出窗口"
[capture] started hwnd=00000000001200DA 515x136 "主机弹出窗口"
...
[scene] new card hwnd=00000000007F0C94 slot=0 live "主机弹出窗口" (total 12)
[scene] new card hwnd=00000000000C0CA0 slot=1 live "主机弹出窗口" (total 13)
[scene] layout cards=13 rows=5 cols=5 layoutScale=0.80 totalH=1.67m (view H=1.67m)
[capture] started hwnd=00000000007F0C94 515x558 "主机弹出窗口"
[capture] started hwnd=00000000000C0CA0 515x136 "主机弹出窗口"
[capture] stopped hwnd=00000000000C0CA0 "主机弹出窗口" (frames=1)
[capture] stopped hwnd=00000000007F0C94 "主机弹出窗口" (frames=19)
```

这说明：

1. `515×558` 和 `515×136` 两个 Win11 XAML 弹层宿主窗口（推测一个是 Win+V 剪贴板、一个是资源管理器右键菜单，具体对应关系待确认）都进了 `WindowKind::Normal` 主窗口路径；
2. 它们被分到 slot 0、slot 1，使主卡片总数从 12 变 13，触发整个卡片墙重新布局（`layoutScale` 从 0.91 / 0.94 / 0.80 反复变化）；
3. 它们没有进入 `WindowKind::Popup` 分支，所以不会挂到资源管理器父卡、不会按弹层尺寸/位置映射，也不会走弹层的“单帧静图 + 永远最上层 + 优先拾取”逻辑；
4. 它们被当作普通卡捕获（`capture started` 正常，WGC 也有帧：frames=1~19），所以不是“抓不到帧”，而是**分类阶段就分错了**。

照片里看到的现象与日志一致：资源管理器窗口和聊天窗口在屏幕上，右键菜单/剪贴板出现在右下区域，同时底部 PaperSpace 提示条还在；日志则显示这两个 `主机弹出窗口` 已被插入卡片墙 slot 0/1 并引发重排。

#### 代码上的直接原因

看 `src/window_watcher.cpp` 的 `EnumProc`（按当前源码行号）：

- 194–195 行：取 `tool = exstyle & WS_EX_TOOLWINDOW`；
- 209–213 行，**普通主窗口路径在最前面**：

```cpp
// 普通主窗口路径：非工具窗 + 有标题（保持原有行为）
if (!tool && !systemOverlay && titleLen > 0) {
    ClassifyAndPushMain(ctx, hwnd, std::move(title));
    return TRUE;
}
```

而 `主机弹出窗口` 有非空标题，只要它没有 `WS_EX_TOOLWINDOW`，就会在 210 行直接进入主窗口路径并 `return`，**根本走不到后面的弹层判断**。

- 215 行以后才是弹层路径；
- 217 行才检查 `IsJunkPopupClass(cls)`，而 `kJunkPopupClasses`（40–49 行）里已经列了：

```cpp
L"XamlExplorerHostIslandWindow",
L"Xaml_WindowedPopupClass",
L"Windows.UI.Composition.DesktopWindowContentBridge",
```

但因为 210 行主路径先返回，这些类如果带标题（比如 `主机弹出窗口`）仍然会被当成普通主卡。
- 系统浮层判断（85–88、189–191、229–237 行）只认 `Windows.UI.Core.CoreWindow` 且进程为 `TextInputHost.exe` / `ShellExperienceHost.exe`，不认这种 Win11 XAML 宿主窗口；
- 带 owner 的弹层路径（239–259 行）只接受 `GW_OWNER` 或 `#32768`，也不一定覆盖这两个宿主窗口。

所以**上一轮按 TRAE 复核改的“弹层不抢前台 / 静图 / 右下角锚点 / 永远最上层 / 优先拾取”都只作用于已经是 `WindowKind::Popup` 的卡片**；这次现场的两个窗口压根没被判定为 Popup，那些逻辑一次都没执行到。

#### 目前还不懂、需要 TRAE 确认的问题

1. **这两个“主机弹出窗口”的真实身份是什么？**
   - 实际窗口类名（`GetClassNameW`）是什么？是不是 `XamlExplorerHostIslandWindow` / `Xaml_WindowedPopupClass` / `Windows.UI.Composition.DesktopWindowContentBridge` 中的一个，还是其他类？
   - 所属进程是 `explorer.exe`、`TextInputHost.exe`、`ShellExperienceHost.exe` 还是别的？
   - `WS_EX_TOOLWINDOW`、`WS_EX_LAYERED`、`WS_EX_NOACTIVATE` 分别有没有？
   - `GetWindow(hwnd, GW_OWNER)` / `GA_ROOTOWNER` 是什么？能否关联到资源管理器窗口？还是无 owner 的顶层宿主？
   - `515×558` 与 `515×136` 分别对应剪贴板还是右键菜单？
   - 当前主窗口路径没有打印 class/process/owner/exstyle 日志；我尝试用脚本枚举本机 Win11 右键菜单/Win+V 窗口时，自动化没能成功弹出这两个窗口，所以**尚无确凿类名/进程证据，需要 TRAE 指点怎么抓，或加一行临时诊断日志后再让用户复现**。

2. **正确的分类顺序和过滤规则怎么定？**
   - 是否应把 class/进程级过滤（含 junk classes、XAML 宿主）提到主窗口路径之前，避免它们先被当主卡？
   - 如果它们确实是 Win11 系统 XAML 弹层，应该归为 `WindowKind::Popup`（有 owner 时贴父卡）还是新的 `WindowKind::SystemFlyout`（无 owner 时贴焦点卡）？
   - 能否按 `主机弹出窗口` 标题判断？标题明显是本地化文案，换语言系统就变，应该有更稳的 class/process 判定；具体用哪些类/进程？
   - 如果它们被主路径排除且暂时又无法安全映射，是否至少先避免它们插入卡片墙导致整个布局重排？

3. **无 owner / 无明确父窗时怎么锚定位置？**
   - 用户右键是在资源管理器文件夹里点的：如果窗口没有 `GW_OWNER`，能否用前台窗口 / 鼠标屏幕坐标 / `WindowFromPoint` 找到对应资源管理器卡，并把弹窗按其屏幕 rect 相对该窗口 client rect 映射到父卡上？
   - Win+V 剪贴板按 TRAE 上次意见应保留相对主屏右下角的偏移，贴到焦点卡右下角；但如果 `515×558` 和 `515×136` 都是同类 `主机弹出窗口`，怎么区分“右键菜单要跟着资源管理器位置”和“剪贴板要贴右下角”？靠尺寸？进程？窗口类？还是 `GetGUIThreadInfo` / owner / 光标位置？
   - 右键菜单弹出瞬间若鼠标在卡片上，能否记录当时的 anchor card 和 cursor 在卡上的 UV，把弹窗相对光标的偏移映射过去？

4. **WGC 对这两个窗口的捕获是否真的可用？**
   - 日志显示 `capture started ... 515x558 / 515x136` 且 frames=1~19，但两个窗口的 `[selfcheck] CARD_OK` 里 `got_mean=85.00, got_var=14450.00` 是否说明内容正常？还是 XAML 宿主被采集成了纯灰/空画面？
   - 如果 WGC 抓 XAML popup 内容不可靠，是否应该改用 `DwmGetWindowAttribute` + PrintWindow / Windows.Graphics.Capture 的其他配置，或者接受灰卡占位只做交互层？

5. **与上一轮未提交改动的关系**
   - 当前工作区（未提交）已有上一轮按 TRAE 复核做的改动：
     - `renderer.h/.cpp`：新增 `SetDepthTest(bool)`，弹层最后画且关深度；
     - `scene_graph.cpp`：Pick 优先弹层；`UpdatePopups` 用父窗口 client rect 换算、前移量按卡高 8.3%、无 owner 贴主屏右下角相对位置；
     - `main.cpp`：射线模式下弹层不调用 `RayActivateTarget`、不置顶/不抢前台/不 ClipCursor，只钉光标；弹层进入射线时若有 owner 则激活 owner 主窗；渲染循环弹层最后画；
     - `capture_pool.cpp`：弹层 WGC 抓第一帧后复制为冻结纹理并停掉 WGC 会话；
     - `release/PaperSpace.exe` 已从 git 索引移除并改 `.gitignore`（未提交）。
   - 这些改动没有处理 `WindowWatcher` 的分类问题；本次现场测试用的 `build\Release\PaperSpace.exe`（14:38）包含这些改动，但两个 `主机弹出窗口` 仍然走普通卡路径。
   - 遵照用户要求，本轮先不改程序，等 TRAE 定位后再动。

---

## 二、现场测试时间线（日志摘录）

1. 用户从资源管理器卡片进入射线操作（日志显示 `[ray] enter target=... "Release 和 1 个其他选项卡 - 文件资源管理器"`，约 14:44 前后）。
2. 用户在文件夹空白处右键 / 按 Win+V：
   - 出现 `[scene] new card ... "主机弹出窗口" (total 12)`；
   - 紧接着 `[scene] new card ... "主机弹出窗口" (total 13)`；
   - `[scene] layout cards=13 ... layoutScale=0.91/0.94/0.80`；
   - `[capture] started ... 515x558` 与 `515x136`；
   - 弹层关闭后 `[capture] stopped ... (frames=1)` / `(frames=19)`。
3. 用户按 F12：
   - 因处于 RayPointer 模式，日志落盘的是资源管理器窗口图而不是全屏：
   - `window_Release 和 1 个其他选项卡 - 文件资源管理器_20261228_144405_706.png 1438x1303`；
   - 再按一次仍是 1438×1303 的窗口图。
4. 之前还有一条：`window_开机内存占用情况 - 豆包_20261228_143924_935.png 1254x2053`，同样是射线模式截单窗口，不是全屏。

---

## 三、建议 TRAE 优先回答的清单（可直接复制提问）

1. Win11 下资源管理器右键菜单 / Win+V 剪贴板这两个标题为“主机弹出窗口”的顶层窗口，通常是什么 class、什么进程、有没有 owner、exstyle 特征？如何可靠识别它们，而不是靠本地化标题？
2. 现在 `window_watcher.cpp` 的主窗口路径在 210 行先于所有弹层判断返回，导致带标题的 XAML 宿主窗口被当成主窗口分到 slot 0/1 并触发卡片墙重排。应该把哪些过滤/弹层识别提前？这两个窗口应归入现有 `WindowKind::Popup` 还是单独一类？
3. 如果这两个窗口没有 owner，怎么区分两者：资源管理器右键菜单应贴在文件夹/资源管理器卡对应位置，Win+V 剪贴板应贴焦点卡右下角？分别应拿什么做锚点和坐标换算？
4. WGC 对 `主机弹出窗口` 抓到的帧是否就是实际菜单/剪贴板画面（日志 frames=1~19，但 selfcheck 均值 85）？如果抓不到内容，正确抓法是什么？
5. F12 截图“全屏”的设置应该怎么定义和实现：场景画面、当前窗口、整屏桌面三者怎么选？整屏桌面上 PaperSpace 的透明置顶壳会影响 WGC 显示器捕获 / GDI BitBlt 吗？是否需要接入 Windows 截屏（`ms-screenclip:` / Win+Shift+S）？

---

## 四、排查阶段状态声明（历史，已由第五节更新）

- 排查阶段没有修改任何源码、没有重新构建、没有提交 git；只新增了这份报告。
- 后续已按 TRAE 复核落地修复并重新构建、提交、推送，具体见第五节。

---

## 五、按 TRAE/TapTap 复核落地的修复记录（2026-12-28 15:10 左右）

本节记录“已经改了什么、怎么验证的、还有什么没验证”，可直接拿去问 TRAE。

### 5.1 改动一：`主机弹出窗口` 不再被当普通主卡（`src/window_watcher.cpp`）

按 TRAE 复核意见，改的是**判定顺序和分类规则**，不是继续靠标题：

1. **先判弹层/系统浮层，再判普通主窗**：
   - `EnumProc` 现在先算 `xamlHost`（类名是 `XamlExplorerHostIslandWindow` / `Xaml_WindowedPopupClass` / `Windows.UI.Composition.DesktopWindowContentBridge` 之一）和 `systemOverlay`（进程是 `TextInputHost.exe` / `ShellExperienceHost.exe`，且类名是 `CoreWindow` 或 XAML 宿主）；
   - junk 类检查提前到普通主窗口路径之前；
   - 普通主窗口条件改成 `!tool && !systemOverlay && !xamlHost && titleLen > 0`，这样带标题的 Win11 弹层宿主不会再在分类阶段直接 `return` 成主卡。
2. **XAML 弹层宿主从 junk 白名单移出，作为弹层接收**：
   - `kJunkPopupClasses` 现在只留 `tooltips_class32`、`SysShadow`、`IME`、`MSCTFIME UI`、`Default IME`；
   - `XamlExplorerHostIslandWindow` 等三类改由 `IsXamlPopupHostClass()` 识别，先于主窗路径拦截；
   - `systemOverlay`（剪贴板/输入体验等）或 `xamlHost` 走 `PushPopup`，统一归为现有 `WindowKind::Popup`，不新建 `WindowKind`，也不占卡片墙 slot。
3. **弹层归属**：
   - 有 owner 的弹层仍挂父卡；
   - 无 owner 的 XAML 宿主（Win11 右键菜单常见）允许进入弹层路径，`popupParent = nullptr`，改由 `activeHwnd`（射线目标 > 悬停主卡 > 前台窗口）在 `SceneGraph::Sync()` 里解析 `popupAnchor`；
   - 系统浮层（`popupSystemOverlay = true`）保留“相对主屏右下角位置映射到焦点卡右下角”的逻辑；普通菜单/有 owner 弹层仍按屏幕 rect 相对锚点窗口 client rect 的偏移映射。

### 5.2 改动二：新主卡入墙 250ms 防抖（`src/scene_graph.h` / `scene_graph.cpp`）

- `SceneGraph` 新增 `pendingNew_`（`HWND -> 连续出现次数`）；
- 普通主卡新窗口在第一个快照先写 `[scene] defer new card ... seen=1/2`，**连续出现 ≥2 个快照（约 125ms×2 = 250ms）才真正 `new card` 插入 slot 并触发 `RelayoutSlots()`**；
- 中途消失的 pending 窗口在下一轮清掉，避免瞬态菜单/剪贴板/浮层把整墙撞得重排；
- 已有主卡不会重复进入防抖；弹层完全绕过这条路径。

### 5.3 改动三：F12 截图模式设置 + 全屏桌面截图

**设置项（`src/user_settings.h/.cpp`）**：
- `UserSettings` 新增 `screenshotMode`（默认 `0`）：
  - `0 = 全屏桌面`（`[display] screenshot_mode=0`，默认，用户要的“全屏”）；
  - `1 = 场景画面`（PaperSpace 3D backbuffer，原 Scene F12）；
  - `2 = 目标窗口`（射线目标窗口原始分辨率，原 RayPointer F12）。
- `LoadUserSettings` 读 `[display] screenshot_mode` 并 clamp 到 0..2；`SaveUserSettings` 写回；
- 启动日志 `[settings] loaded ...` 增加 `shotMode=%d`，方便确认当前模式。

**设置页 UI（`src/main.cpp`）**：
- 在“场景显示”Tab 底部新增第 5 行 **「F12 截图范围」**，右侧三选一分段按钮：`全屏桌面` / `场景画面` / `目标窗口`；
- 新增 hit id `kSetShotFull=27`、`kSetShotScene=28`、`kSetShotWindow=29`；
- 点击写入 `g_settings.screenshotMode`、调用 `SaveUserSettings()` 并弹 toast；
- 默认是“全屏桌面”，所以不打开设置直接 F12 也会走全屏桌面截图。

**F12 分发（`src/main.cpp`）**：
- 统一为 `shotTriggered`（Scene 模式轮询 F12 边沿；RayPointer 模式兼容 `g_rayShot` 钩子 + F12 边沿）；
- `screenshotMode==0` → `wantFullShot`；
- `screenshotMode==1` → `wantSceneShot`（原 backbuffer 截图）；
- `screenshotMode==2` → 射线模式截 `g_rayTarget` 的 WGC 帧（`window_<标题>...png`）；非射线模式没有目标窗口，日志提示后回退 `wantSceneShot`；
- 截图文件命名：全屏桌面为 `desktop_<时间>.png`，场景为 `scene_<时间>.png`，目标窗口为 `window_<标题>_<时间>.png`；都仍写 `图片\PaperSpace\` 并写剪贴板；日志 `[shot] ... WxH saved=1 clipboard=1`。

**全屏桌面采集实现（`src/capture_pool.h/.cpp`）**：
- 新增 `ps::CapturePrimaryMonitorBgra(HWND shell, ID3D11Device*, ID3D11DeviceContext*, std::vector<BYTE>&, UINT& w, UINT& h)`；
- 流程：
  1. 取主显示器 `MonitorFromPoint({0,0}, MONITOR_DEFAULTTOPRIMARY)`；
  2. 临时对 `g_shell` 调 `SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE)`（值 `0x11`，Win10 2004+），`Sleep(120)` 给 DWM 一帧把 3D 壳排除出捕获；
  3. 用 `IGraphicsCaptureItemInterop::CreateForMonitor(mon, GraphicsCaptureItem)` 创建显示器捕获项；
  4. `Direct3D11CaptureFramePool::CreateFreeThreaded(..., 2, size)`，开 `GraphicsCaptureSession`，`IsCursorCaptureEnabled(true)`，`IsBorderRequired(false)`（支持时），等第一帧（超时 1500ms）；
  5. 把帧复制到默认纹理，再用 staging texture `Map` 读 top-down BGRA，写回调用方；最后关闭 session/pool，并恢复 shell 原来的 `GetWindowDisplayAffinity` 值；
- 这一步在渲染循环 `g_renderer.EndFrame()` 之后执行，保证拍到当前桌面合成结果；截图期间主线程会阻塞约 120ms+ 一帧抓取时间，F12 手按触发可接受。

### 5.4 本轮实际跑过的验证

1. **编译**：`cmake --build build --config Release` 通过，产物：
   - `C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace\build\Release\PaperSpace.exe`
   - 编译输出无错误（仅正常 MSBuild 摘要）。
2. **启动 + F12 全屏桌面冒烟测试（实际运行构建版）**：
   - 启动后日志：`[settings] loaded ... shotMode=0`（默认全屏桌面）；
   - 自动发送 F12 后落盘：`C:\Users\Administrator\Pictures\PaperSpace\desktop_20261228_150959_158.png`；
   - 日志：`[shot] ...\desktop_20261228_150959_158.png 3840x2160 saved=1 clipboard=1`；
   - 人工查看该 PNG：是完整的 Windows 桌面（各应用窗口、任务栏、右下角时钟都可见），**没有 PaperSpace 3D 壳/卡片墙盖在上面**，说明 `WDA_EXCLUDEFROMCAPTURE + CreateForMonitor` 路线在本机 4K 主屏有效；
   - 随后 ESC 打开设置页，日志 `[settings] enter (ESC in 3D) tab=0 shellShown=1`，自动点击设置页“退出程序”按钮，日志 `[settings] click id=52 virtual=(715,829)` → `exited code=0`，说明新增第 5 行没有破坏设置页布局/点击映射。
3. **Win+V 浮层分类自动测试（限制）**：
   - 用 PowerShell `keybd_event` / `SendInput` 模拟 Win+V 时，系统没有真正弹出剪贴板窗口（枚举可见顶层窗无新增窗口，日志无 `主机弹出窗口`/`new popup`），因此**没有拿到“真实 Win+V/右键菜单已经按 Popup 映射”的运行时日志证据**；
   - 本轮运行日志中主卡片墙保持 `cards=11 rows=3 cols=5 layoutScale=0.98` 稳定，没有出现旧的 `主机弹出窗口` 变成 slot 0/1 或 `layout cards=12/13` 的现象，但这只能说明自动操作没触发弹层，不能替代人工现场复测。
4. **防抖日志验证**：启动时 11 个初始主卡均先写 `[scene] defer new card ... seen=1/2`，下一快照才 `new card` 入槽，证明 250ms 防抖路径实际生效，且首次启动不会因瞬态窗口误入立刻重排整墙。

### 5.5 还没完全确认 / 交给 TRAE 复核的点

1. **真实弹层窗口的 class / 进程**：仍需在用户实际右键/Win+V 时抓一次 `GetClassNameW`、进程名、`GW_OWNER`、`WS_EX_TOOLWINDOW`。我目前按 TRAE 的“进程 + 类名”规则实现（explorer/XAML 宿主 → 弹层；TextInputHost/ShellExperienceHost → 系统浮层），但本机自动模拟 Win+V 没弹出窗口，未在真实弹层上验证日志是否出现 `[window] system overlay ...` 或 `[scene] new popup ... system=0/1`。
2. **右键菜单的精确锚点**：目前无 owner 菜单用“弹出快照时的 `activeAnchor`（射线目标/悬停卡/前台）+ 菜单屏幕 rect 相对锚点 client rect 的偏移”来定位；TRAE 原话还建议在弹出瞬间记录 `WindowFromPoint(光标)` 命中卡和光标在卡上的 UV。当前实现没有单独记录 cursor hit-test/uv，如果现场右键菜单在卡片上的位置和鼠标点击点不一致，需要按 TRAE 的方法补 `WindowFromPoint + uv` 锚定。
3. **剪贴板与菜单的区分只靠进程/系统标志**：如果实际 Win+V 的 `主机弹出窗口` 也是 explorer 的 XAML 宿主而不是 TextInputHost/ShellExperienceHost，它会被当“无 owner 菜单”按窗口偏移映射，而不是按“系统浮层贴焦点卡右下角”映射；需要现场日志确认后再决定是否补充“按弹出位置/尺寸/进程”区分。
4. **P2 遗留：输入法候选窗**：`kJunkPopupClasses` 里还保留 `IME` / `MSCTFIME UI` / `Default IME`，中文输入时的 IME 候选窗仍会被过滤，场景/射线模式下看不到中文候选。本轮没有改这块，按 TRAE 之前建议可作为系统浮层放行或角标兜底，待确认。
5. **全屏截图模式语义**：默认模式已设为 `全屏桌面（排除 3D 壳）`，拍到的是真实桌面窗口+任务栏；如果 TRAE/用户说的“全屏”是“PaperSpace 3D 场景整屏”，请切到设置里的 `场景画面`（或改默认值为 1）。目前 `WDA_EXCLUDEFROMCAPTURE` 只在截图那一下临时设置并在 `finally` 路径恢复原 affinity，但若进程在截图期间被强杀，shell 的 affinity 可能需重启 PaperSpace 才恢复；后续可考虑更稳妥的恢复/异常处理。
6. **`release\PaperSpace.exe` 与 `build\Release\PaperSpace.exe`**：目前重建的是 `build\Release\PaperSpace.exe`；推送后需要确认是否同步复制到 `release\PaperSpace.exe`（该文件已从 git 跟踪移除，不在提交里）。测试时请确认运行的是哪一份，日志在各自工作目录的 `paperspace.log`。

---

## 六、给 TRAE 的最短提问版（可直接复制）

> 已按你的复核意见落地并构建：  
> 1）`window_watcher.cpp` 把 XAML 宿主（`XamlExplorerHostIslandWindow` 等）和 `TextInputHost/ShellExperienceHost` 系统浮层判定提前到普通主窗之前，弹层统一归 `WindowKind::Popup`，不再占 slot；2）`scene_graph` 加新主卡连续 2 快照（约 250ms）防抖；3）设置页“场景显示”新增 F12 截图范围三选一（默认全屏桌面/场景画面/目标窗口），全屏用 `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)` + `CreateForMonitor` 抓主显示器，实测 `desktop_*.png` 为 3840×2160 干净桌面且 3D 壳被排除。  
> 但本机脚本模拟 Win+V 没真正弹出剪贴板，尚未拿到真实右键/剪贴板弹层的 class/进程日志；另外无 owner 菜单当前只按 activeAnchor + 屏幕 rect 偏移映射，还没做弹出瞬间 `WindowFromPoint(光标)+uv`。请帮确认：①真实右键菜单/Win+V 的 class/进程/owner 是否如你判断；②无 owner 菜单锚点是否必须补 cursor+uv；③IME 候选窗放行方式。完整记录见 `docs/reports/PaperSpace_悬浮窗未映射与截图非全屏排查报告_2026-12-28.md` 第五节。

---

## 七、追加改动：退出当前模式改为可改绑组合键（2026-12-28 17:35 左右）

本轮按用户确认的方案落地：**只新增一个可改绑的“退出当前模式”键（默认 Esc）**，射线模式和卡片指针模式共用；设置页的 Esc 仍固定用于返回/取消，不改退出程序逻辑。

### 7.1 代码改动清单

1. **`src/user_settings.h`**
   - `UserSettings` 新增 `KeyBinding exitKey{0, 0x1B};`（`mods=0`，`vk=0x1B`，默认 Esc；mods 位仍为 1=Ctrl、2=Alt、4=Shift）。
2. **`src/user_settings.cpp`**
   - `LoadUserSettings` 读取 `[keys] exit_mode`；若 `vk==0`（纯修饰键或无效）自动回退默认 Esc，避免退出键只有修饰键。
   - `SaveUserSettings` 写回 `[keys] exit_mode`。
   - `KeyName` 新增 `VK_ESCAPE -> L"Esc"`，界面/日志不再显示 `VK 0x1B`。
3. **`src/main.cpp`**
   - 新增辅助：
     - `ExitModsExactMatch(binding, ctrl, alt, shift)`：要求修饰键与绑定**精确匹配**（与移动键允许额外 Shift 的宽松规则不同，这是有意设计）；
     - `ExitKeyHeldAsync()`：用 `GetAsyncKeyState` 检测当前是否精确按住退出键；
     - 全局 `g_rayExitDownVk`：记录射线键盘钩子已吞下的退出主键，保证对应 keyup 也被吞掉。
   - `RayKeyboardProc`：去掉硬编码 `VK_ESCAPE`；改为匹配 `g_settings.exitKey` + 精确修饰键，命中时设置 `g_rayEsc=true` 并吞掉 keydown/keyup；F12 逻辑保留。
   - 卡片指针模式（CardPointer）：退出检测从 `KeyDown(VK_ESCAPE)` 改为 `ExitKeyHeldAsync()` 的边沿检测；`EnterPointerMode` / `ExitPointerMode` 重置边沿状态。
   - `WndProc`：
     - 设置页录制中：无修饰键按 Esc 仍取消改绑；带 Ctrl/Alt/Shift 的 Esc 留给录制，可绑成组合键；
     - 非录制：设置页 Esc 永远返回 3D 场景；3D 场景 Esc 永远进设置页；
     - 射线/卡片指针模式不再在 WndProc 里硬编码 Esc 退出，统一走 `exitKey`。
   - 设置页“操作键位”：
     - 枚举新增 `kSetResetKeys = 43`，`kKeyActionCount = 7`（原 6 个方向键 + 第 7 项“退出当前模式”）；
     - `KeyActionName` / `GetKeyBindingRef(6)` 加入退出键；
     - 7 行行高/间距调整为 `kRowY0=274, kRowStep=68, kRowH=60`；
     - 第 7 行说明：射线/卡片指针模式下退出回 3D 场景，默认 Esc，可绑组合键，设置页 ESC 固定返回；
     - 录制时禁止把退出键绑成纯修饰键（`action==6 && nb.vk==0` 拒绝并 toast“退出键必须包含主键，不能只绑修饰键”）；冲突检查范围扩到 7 项。
   - 设置页“布局与重置”：
     - 第 2 行新增 `kSetResetKeys`「恢复默认键位」按钮，把六方向 + 退出键恢复为 W/S/A/D/Ctrl/Alt/Esc 并保存，toast“已恢复默认键位（退出键 = Esc）”；
     - 原“设置保存位置”顺延第 3 行；Tab 副标题/描述同步更新。
   - 启动日志 `[settings] loaded ...` 追加 `exitKey=...`（如 `exitKey=Esc`、`exitKey=Ctrl + Q`）。

### 7.2 本轮实测结果（实际运行构建版）

1. **编译**：`cmake --build build --config Release` 成功；`build\Release\PaperSpace.exe` 与 `release\PaperSpace.exe` 均已更新。
2. **设置页改绑**：打开设置 → 操作键位 → 点击“退出当前模式”改绑 → 按 `Ctrl+Q`：
   - 日志：`[settings] key capture start action=6 (退出当前模式)` → `[settings] key rebound action=6 (退出当前模式) -> Ctrl + Q (mods=1 vk=81)`；
   - `settings.ini` 写入 `[keys] exit_mode=1:81`。
3. **射线模式用组合键退出**：临时写 `exit_mode=1:81`，启动 `PaperSpace.exe --ray-test=Minecraft`：
   - 日志先出现 `[settings] loaded ... exitKey=Ctrl + Q`；
   - `--ray-test` 自动进入 Minecraft 卡片射线：`[selfcheck] MODE_SWITCH{from=3D, to=ray_pointer, reason=enter_ray_pointer}`；
   - 自动发送 `Ctrl+Q` 后：`[ray] exitKey -> back to 3D crosshair (foreground -> shell ok=1)`，紧接着 `[selfcheck] MODE_SWITCH{from=ray_pointer, to=3D, reason=esc_from_ray_pointer}`，确认组合键可退出回 3D。
4. **默认 Esc 射线退出回归**：恢复默认配置（无 `exit_mode` 或恢复默认键位）后再次 `--ray-test=Minecraft`：
   - 启动日志 `exitKey=Esc`；
   - 进入射线后按单独 Esc，日志同样出现 `[ray] exitKey -> back to 3D crosshair` 与 `ray_pointer -> 3D`。
5. **恢复默认键位按钮**：临时写 `exit_mode=1:81` 启动 → 设置页切到“布局与重置”→ 点击“恢复默认键位”：
   - 日志：`[settings] click id=43 virtual=(1361,513)` → `[settings] restored default key bindings (exitKey=Esc)`；
   - 点击后读取 `settings.ini`：`exit_mode=0:27`，六方向键恢复默认（`move_forward=0:87`、`move_up=1:0` 等）。
6. **设置页 Esc 固定返回**：实测设置页 Esc 可返回 3D 场景，不会触发退出程序；本轮测试结束后已用备份恢复用户原来的 `settings.ini`（保留原自定义 `move_up=0:32`、`move_down=4:0` 等，不改用户配置）。

### 7.3 边界与未自动测试点

1. **卡片指针模式（CardPointer）退出**未做自动化运行时回归；代码路径已统一改为 `ExitKeyHeldAsync()` 边沿检测 + `ExitPointerMode()`，但本轮只实测了射线模式。现场可在卡片指针模式下用改绑后的组合键/默认 Esc 各试一次。
2. **精确修饰键匹配**：退出键要求修饰键完全一致（例如绑定 `Ctrl+Q` 时，按 `Ctrl+Shift+Q` 不会触发退出）；如果希望额外修饰键也放行，需要另改 `ExitModsExactMatch` 规则。
3. **设置页录制规则**：录制“退出当前模式”时，单独按 Esc 仍是取消录制；要绑 `Esc` 组合键（如 `Ctrl+Esc`）需按住修饰键再按 Esc。纯修饰键不允许作为退出键主键。
4. **退出程序键**没有并入可改绑范围（仍按原逻辑），避免误把设置页/桌面退出口令一起改掉。