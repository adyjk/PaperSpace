# PaperSpace 弹窗渲染层：诊断基线与改造计划

记录时间：2026-12-28  
仓库：`adyjk/PaperSpace`（本地 `C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace`）  
基线提交：**`6a0120c`**（`feat: make screenshot key rebindable with modifier combos`）  
性质：只读诊断基线，**本文件不含代码改动**

---

## 一、要解决的问题

PaperSpace 场景里，真实桌面上的弹层（Win11 右键菜单、Win+V 剪贴板、输入法候选、下拉、悬浮工具面板）应该作为"场景内小卡"显示并可交互。

现状：弹层识别层（`window_watcher.cpp`）与位置映射层（`scene_graph.cpp` 的 `UpdatePopups()`）已实现，但**分类第一步就漏了 Win11 XAML 弹层**，导致它们走了普通主卡路径，被插进卡片墙并触发整墙重排。

本文件先固化实测基线，作为后续改动的判据来源。

---

## 二、实测基线（数据来自 `build/Release/paperspace.log`，104 MB，2026-12-28 18:56）

### 2.1 两条路径同时在跑，但弹层多走了错的那条

| 路径 | 日志标记 | 计数 |
|---|---|---|
| popup 路径（正确） | `[scene] new popup hwnd=... parent=... system=N "标题"` | **22** |
| 主卡路径（错误） | `[scene] new card ... "主机弹出窗口"` | **107** |

其中 popup 路径的 22 条里：`"菜单"` 2 条、`"悬浮窗"` 20 条、**`system=1` 0 条**。

### 2.2 被误分类的弹层尺寸特征

`"主机弹出窗口"`（Win11 XAML 弹层宿主窗口的标题）的实际抓帧尺寸：

```
started hwnd=000000000009058E 696x986
started hwnd=0000000000AF0AFE 696x986
started hwnd=0000000000280562 696x160
started hwnd=0000000000060DAE 758x800
started hwnd=00000000000805A6 515x136
started hwnd=00000000001513AE 104x82
```

`696x986`、`696x160`、`758x800` 是 Win11 右键菜单与 XAML 弹层的典型尺寸，绝不是"应用主窗口"。

日志里对应地出现：

```
[scene] new card hwnd=00000000001513AE slot=0 live "主机弹出窗口" (total 15)
[scene] defer new card hwnd=0000000000280CFA seen=1/2 "主机弹出窗口"
```

`slot=0 ... (total 15)` 说明它**占据了卡片墙槽位**，把 15 张卡的主卡墙撑大了。

### 2.3 分类漏配的确切原因

`src/window_watcher.cpp` 的 `IsXamlPopupHostClass()` 只做三个精确匹配：

```cpp
XamlExplorerHostIslandWindow
Xaml_WindowedPopupClass
Windows.UI.Composition.DesktopWindowContentBridge
```

本机实际枚举到的 Win11 弹层宿主类名带 `_WASDK` 后缀（`XamlExplorerHostIslandWindow_WASDK`，进程 `explorer.exe`），精确匹配失败 → 落入普通主卡判定分支。

### 2.4 系统浮层判定从未生效

`systemOverlay` 的成立条件是「类名是 `CoreWindow` 或 `xamlHost`」**且**「进程是 `textinputhost.exe` 或 `shellexperiencehost.exe`」。

实测 `system=1` 计数为 **0**，说明这个条件在本机从未同时满足。而 `UpdatePopups()` 里"按主屏右下角相对位置贴到焦点卡"的分支**只在 `popupSystemOverlay=true` 时才走**——也就是说这条精心写的定位逻辑目前是死代码。

### 2.5 弹层抓帧是第一帧冻结

`src/capture_pool.cpp` 中所有 `isPopup` 都走 `staticPopup` 分支：拿到第一帧就 `CopyResource` 成冻结纹理，随后由 Tick 停掉 WGC 会话。

日志佐证：

```
[capture] hwnd=... popup static frame kept 414x308 (will stop WGC session)
[capture] hwnd=... popup static capture session stopped
```

计数：`popup static frame kept` 6 次，`popup static capture session stopped` 6 次。

后果：菜单 hover 高亮不更新、子菜单展开后画面仍是旧的、Win+V 滚动/搜索状态看不到、第一帧未画完就是灰卡。

### 2.6 z-order：壳压在目标弹层之下

`src/main.cpp` 的 `RayRaiseShell()`：

```cpp
const HWND aboveTarget = GetWindow(g_rayTarget, GW_HWNDPREV);
SetWindowPos(g_shell, aboveTarget ? aboveTarget : HWND_TOPMOST, ...);
```

壳被插到「目标窗口正上方那个窗口」的**下面**。当目标窗口上方出现 topmost 弹层时，实际顺序变成：

```
真实弹层（WS_EX_TOPMOST）
3D 壳
目标窗口
```

即真实弹窗盖在 3D 场景上面，而不是显示在场景里的小卡上。

### 2.7 调用频率（更正此前判断）

`main.cpp` 中 `RayRaiseShell()` 在帧循环里有两处调用：

- 前台变化分支内（约 3144 行）
- **分支外每帧调用**（约 3150–3152 行）

函数内部有 `GetWindow(g_rayTarget, GW_HWNDPREV) == g_shell` 的提前返回，所以通常不会重复 `SetWindowPos`，但**"每帧调用"本身是事实**。

---

## 三、结论：五个阻塞点

按依赖顺序排列，后面的改动依赖前面的判定：

| # | 阻塞点 | 证据 | 影响 |
|---|---|---|---|
| 1 | `_WASDK` 类名漏匹配 | §2.3 | 弹层走主卡路径，撑大卡片墙 |
| 2 | 系统浮层判定从未成立 | §2.4 | 右下角定位逻辑是死代码 |
| 3 | 弹层第一帧冻结 | §2.5 | 菜单/剪贴板画面不更新或空卡 |
| 4 | 壳压在目标弹层之下 | §2.6 | 真实弹窗盖住 3D 场景 |
| 5 | 弹出瞬间缺少上下文采样 | 见 §四 | 光标位置、命中窗口、卡片 UV 全靠事后轮询猜 |

---

## 四、改造顺序

沿用"先分类、后定位、再显示、最后交互"的次序，每步可独立验证：

### 第 0 步：只读诊断采样（动手前的准备）

在弹层**刚出现的那一帧**记录以下事实，而不是事后轮询推测：

- 弹层的 class / 进程名 / owner / rect / z-order 位置
- 弹出瞬间的 `GetCursorPos()` 屏幕坐标
- 该坐标处 `WindowFromPoint()` 命中的窗口（判定是菜单还是剪贴板）
- 光标落在哪张卡、卡片 UV 值

没有这组数据，"右键菜单"和"Win+V"在 `activeAnchor` 轮询里混在一起时无法稳定区分——这是当前锚定不准的根因。

### 第 1 步：修分类（对应阻塞点 1、2）

- `IsXamlPopupHostClass()` 改为**前缀匹配**（`_WASDK` 等变体一并覆盖），并保留原三个精确名。
- 依据第 0 步采到的真实进程名，修正 `IsSystemOverlayProcess()` 的进程白名单——`explorer.exe` 承载的 XAML 弹层需要单独判定，而不是简单并入主卡或系统浮层二选一。
- 验收：日志中 `new card ... "主机弹出窗口"` 归零；`[scene] new popup` 计数上升；卡片墙 `total` 不再被弹层撑大。

### 第 2 步：定 z-order 与显示策略（对应阻塞点 4）

**这是产品决策，不是纯技术改动**，需先定：弹窗要显示在场景小卡里，还是允许真实弹窗露在场景上面？

若选前者，壳必须压到弹层之上，同时保持 `WS_EX_LAYERED | WS_EX_TRANSPARENT` 让点击继续穿透。

### 第 3 步：去掉第一帧冻结（对应阻塞点 3）

- 弹层的 WGC 会话改为持续抓取，而不是第一帧就停。
- 注意 `WS_EX_NOREDIRECTIONBITMAP` 的 XAML 宿主没有 GDI 重定向表面，`PrintWindow`/`BitBlt` 很可能抓不到，**不能用 GDI 截图兜底**，必须保住 WGC 会话或改用 DWM 方案。
- 验收：菜单 hover、子菜单展开、剪贴板滚动在卡上可见更新。

### 第 4 步：补 UIA 语义层与输入路由

- UIA 读菜单项文本 → 解决"只能看见一张糊图"的问题，AI 侧也能拿到文本做判断。
- 前置未知项：Win11 XAML 弹层的 UIA 树质量**在本机未验证**——有可能整个弹层只暴露成一个无名元素。动手前需先实测。
- 键盘/焦点/Esc 优先级需要设计：Win+V 剪贴板的搜索框靠什么接收键盘；右键菜单的方向键与回车焦点怎么走；弹窗开着时按 Esc 是关菜单还是退出指针模式。
- IME 候选不是菜单项，UIA Invoke 不适用；"显示当前输入码"需要读 TSF 组合串，不是窗口截图能解决的。

---

## 五、判据陷阱（两条，已确认）

1. **`WindowFromPoint` 不能当跨进程穿透判据。** 它按窗口区域和可见性判定，不遵循 `WM_NCHITTEST` 返回的 `HTTRANSPARENT`，两者在 Win32 里解耦。跨进程穿透用的是 `WS_EX_LAYERED | WS_EX_TRANSPARENT`；`HTTRANSPARENT` 只对同线程窗口生效，不能用于 Chrome/Explorer 跨进程目标。

2. **正确判据只有一个**：在那个点真注入一次，看准响应——用目标窗口的文本/UIA 变化判定，同时 `GetCursorPos()` 前后必须一致。这既验证了命中，又验了"不抢光标"。

---

## 六、待确认

- 第 2 步的 z-order 产品决策：弹窗显示在场景小卡里，还是允许真实弹窗露在场景上？
- 第 4 步之前是否先做 UIA 树实测（Win11 右键菜单 / `#32768` 菜单 / Win+V / IME 候选各自的 UIA 暴露程度）？
- 键盘与 IME 的输入路由由谁承接：壳（需处理 Esc 优先级）还是直接交给弹层自身？

---

## 附：本文数据来源

| 来源 | 说明 |
|---|---|
| `build/Release/paperspace.log` | 104 MB，2026-12-28 18:56，运行时日志 |
| `src/window_watcher.cpp` | 弹层分类与枚举 |
| `src/scene_graph.cpp` | `Sync()` / `UpdatePopups()` 锚点与定位 |
| `src/capture_pool.cpp` | 弹层第一帧冻结逻辑 |
| `src/main.cpp` | `RayRaiseShell()` / `EnterRayPointer()` / 弹层点击路径 |
