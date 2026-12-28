# PaperSpace 场景内悬浮窗（右键菜单 / 剪贴板等）改动说明

记录时间：2026-12-28  
对应提交：**`2a12606`**（`feat: render owned popups and system overlays as floating cards anchored to parent/focus cards`，已推送到 `adyjk/PaperSpace` `main`）  
可执行文件：`release\PaperSpace.exe`（Release x64，326656 字节，2026-12-28 14:27:38 构建）

## 一、要解决的问题

PaperSpace 壳窗口是全屏置顶的，真实桌面上的弹层（右键菜单「更多设置」、下拉菜单、浮动面板、Win+V 剪贴板等）要么被壳挡住、要么不在卡片墙里；之前 WindowWatcher 还直接过滤了 `WS_EX_TOOLWINDOW`、无标题窗口以及 `Windows.UI.Core.CoreWindow`。  
现在这类弹层会作为**浮层小卡**直接出现在场景里：贴在对应窗口卡片前，可被射线/点击选中并交互；关闭后自动消失。

## 二、窗口发现（`src/window_watcher.h/.cpp`）

- `WindowKind` 新增 `Popup`；`WindowInfo` 新增 `isPopup`、`parentHwnd`、`systemOverlay`。
- 枚举规则由“只收普通主窗口”扩展为两条路径：
  1. **普通主卡**：保持原逻辑（非工具窗、有标题、可见、非 cloaked、主屏内等），仍进卡片墙槽位。
  2. **弹层 / 悬浮窗**（`isPopup=true, capturable=true`）：
     - 有 owner 的窗口（`GA_ROOTOWNER` 不是自己且 root 是一扇可见、非工具窗、有标题的正常主窗口）：如浏览器右键菜单（Chromium `Chrome_WidgetWin_1`）、Win32 菜单 `#32768`、下拉/浮动工具面板；`parentHwnd = root owner`。
     - 传统菜单 `#32768` 若无 owner，或系统壳浮层（`CoreWindow` 且进程为 `TextInputHost.exe` / `ShellExperienceHost.exe`，即 Win+V 剪贴板、输入体验、音量/通知等小面板）：`parentHwnd = nullptr`，视为无 owner 系统浮层。
     - 过滤掉：开始菜单/搜索等其他 `CoreWindow`、`Progman/WorkerW/任务栏/Alt+Tab` 等原有排除类、`tooltips_class32/SysShadow/IME/MSCTFIME UI/XamlExplorerHostIslandWindow` 等噪声弹层、面积超过主屏 60% 的大面板、小于 16×12 的窗口。
     - 弹层标题为空时给占位名：剪贴板→`剪贴板`，`#32768`→`菜单`，其他→`悬浮窗`。
- 快照频率从 500 ms 提高到 **125 ms**（`freq / 8`），弹层出现/关闭通常在 1~2 个快照内反映；`SceneGraph::Sync` 与 `CapturePool::Sync` 仍用同一份窗口列表，所以弹层关闭后 WGC 会话也被销毁，不会留孤儿捕获。

## 三、场景摆放与生命周期（`src/scene_graph.h/.cpp`）

- `Card` 新增 `isPopup`、`popupParent`（快照 owner root）、`popupAnchor`（实际跟随的父卡 hwnd）。
- `SceneGraph::Sync(windows, activeHwnd)`：
  - 弹层不占卡片墙槽位，不参与 `RelayoutSlots` / `ResetLayout`，不会把原有卡片挤走；
  - 已有弹层每 125 ms 更新 title/frame/parent；不在窗口列表里就立即移除（硬绑 `IsWindowVisible` 生命周期）；
  - 锚点解析：有 owner → 找父窗口主卡；无 owner 系统浮层 → 当前焦点卡（传入 `activeHwnd`：射线目标 > 3D 悬停卡 > 前台窗口），找不到再兜底第一张可抓主卡；若 activeHwnd 本身是弹层，则回溯它的父卡。
- `SceneGraph::UpdatePopups()`（每次 `SceneGraph::Update` 都会调用，因此父卡被拖动/缩放时弹层每帧跟随）：
  - 尺寸：`halfW = 弹层屏幕宽 × 父卡每像素世界尺寸 / 2`，`halfH` 同理；随父卡 `scale` 等比缩放，不拉伸；
  - 有 owner：按弹层屏幕 rect 中心相对父窗口 `frame` 中心的偏移换算到父卡 `right/up` 平面，再沿 `normal` 朝相机方向前移 **2.8 cm**；
  - 无 owner 系统浮层：水平居中贴到焦点卡，底边抬到父卡下缘上方 2.5 cm，同样前移 2.8 cm；
  - 朝向复制父卡的 `right/up/normal`。
- 拾取：`Pick` 本身遍历所有卡片；弹层沿法线更靠近相机，`t` 更小，自动优先于父卡命中，无需特殊分支。
- 渲染：`main.cpp` 中弹层 WGC 没帧时（尤其系统浮层可能因权限抓不到）回退到 `GreyLabelSrv` 占位卡（标题显示「剪贴板」/「系统面板」/「悬浮窗」等），不会显示成空白黑块。

## 四、交互与输入注意点

- 3D 场景悬停/点击弹层：与普通卡一致，进入射线模式后目标就是弹层 hwnd；
- 射线模式：移到弹层上时 `RayActivateTarget` 会把弹层临时置顶、设为前台、`ClipCursor` 到弹层 rect、把系统光标钉到弹层对应客户区像素，因此原生点击/滚轮直接送达弹层（右键菜单项可点）；
- 弹层关闭后卡片从场景移除，射线落到父卡或空白区会自动切回/抑制点击；
- 有 owner 的菜单关闭后恢复焦点、临时置顶状态仍沿用原有 `g_rayOrigTopmost` 恢复机制。

## 五、验证情况（诚实说明）

### 已验证
- Release 编译成功；`release\PaperSpace.exe` 更新为 `2a12606` 构建。
- 用 WinForms 测试窗口 `PSPopTest` + `ContextMenuStrip` 实测（日志见下）：
  - `[scene] new popup hwnd=... parent=<PSPopTest> system=0 "悬浮窗"`
  - `[capture] started hwnd=... 274x96 "悬浮窗"` → 菜单关闭后 `[capture] stopped ... (frames=1)`；
  - 测试窗口关闭后主卡与捕获会话也正常销毁。说明“有 owner 弹层识别、挂父卡、WGC 会话创建、关闭即销毁”链路已跑通。

### 未验证 / 需要实测
1. **视觉摆位**：本轮环境无法稳定截取 PaperSpace 全屏画面，未人工确认小卡相对父卡的位置、大小、遮挡顺序是否美观；
2. **Win+V 剪贴板**：本机自动化按 Win+V 没有弹出剪贴板（可能被策略禁用或热键被壳抢占），`TextInputHost / ShellExperienceHost` 系统浮层分支只做了代码路径，未实测；其 WGC 可能抓不到帧，届时显示「剪贴板」占位卡；
3. **射线模式点右键菜单**：未实测「浮在卡前 → 移动射线到菜单 → 点击菜单项 → 菜单关闭消失」完整链路；弹层被激活为前台时浏览器菜单可能因失焦关闭，这是下一个可能需要处理的风险点；
4. Edge 真实右键菜单（`Chrome_WidgetWin_1`）未现场触发验证，仅用 WinForms 菜单验证了 owner 路径；
5. IME 候选窗目前仍被过滤，未做悬浮/角标兜底。

## 六、改动文件（提交 `2a12606`）

```text
src/window_watcher.h/.cpp  + WindowKind::Popup、弹层枚举/过滤/owner 与系统浮层识别
src/scene_graph.h/.cpp     + Card.isPopup/popupParent/popupAnchor、Sync 弹层处理、UpdatePopups 每帧摆位、布局跳过弹层
src/main.cpp               + 125ms 快照、activeHwnd 传递、弹层占位卡渲染与颜色
release/PaperSpace.exe     更新为 2a12606 构建（326656 字节）
release/README.md          补充场景内悬浮窗说明
```