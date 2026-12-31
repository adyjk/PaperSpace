# PaperSpace：现在是不是"快速切桌面"实现的？——源码事实 + 元宝评审

日期：2026-12-31　仓库：`C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace`（分支 main，HEAD `c43a617`）

---

## 一、结论（一句话）

**不是。** 程序里没有任何"切换虚拟桌面"的代码，一次都没有调用过切桌面。当前的 `--desk` 走的是**"隐形贴片"**：把真窗口用 `SetWindowPos` 挪到屏幕外 `(-32000,-32000)`，场景里再用 `PrintWindow` 抓帧贴成卡片。另有**一条独立的"平铺/收拢"旁路**（把浏览器摆到当前桌面网格里），那条才是靠"窗口留在屏上"来保活。

## 二、源码证据

### 1. 全仓没有任何切桌面的代码

对 `src\*.cpp` / `src\*.h` 搜 `SwitchDesktop | VK_LWIN | keybd_event | ImmersiveShell | DesktopSwitcher | switch.*desktop`：

- **零命中**。唯一相关的一行是 `main.cpp:4864`：`if (vk == VK_LWIN || vk == VK_RWIN || vk == VK_APPS) return false; // 系统键` —— 那是**过滤**系统键不转发，不是模拟 Win+Ctrl+方向。

### 2. `--desk` 的真实手法：挪出屏幕

`main.cpp`：

- `110`：`g_deskMode = false; // --desk：墙纸层 + 真窗口隐形贴片`
- `1352-1357`：`struct DeskConcealRec { ... bool offscreen = false; // 首选手法：SetWindowPos 挪到屏幕外`
- `1363-1365`：`constexpr int kDeskOffscreenX = -32000; constexpr int kDeskOffscreenY = -32000;`（注释：Windows 自己给最小化窗口用的就是 -32000）
- `1366` `g_concealed`（窗口→原始样式/矩形表）、`1367` `g_deskActive`（当前被"揭开"的那一扇）
- `1394 DeskPersistState` / `1421 DeskRestoreFromState` / `1472 RunDeskWatchdog`：隐形状态落盘 + 独立看门狗子进程兜底还原

即：**抓帧靠 PrintWindow 贴图，不靠"切过去看一眼"。**

### 3. 另一条路：平铺/收拢（`desktop_tiler.cpp`，359 行）

- `27` 注释：用**公开的** `IVirtualDesktopManager`（Win10/11 都有，不依赖未公开的 ImmersiveShell 接口）
- 只做三件事：`IsWindowOnCurrentDesktop`(179)、`GetWindowDesktopId`(187)、`MoveWindowToThisDesktop`(217)、`FollowCurrentDesktop`(228)
- `240 TileBrowserWindows(shellHwnd, collectAcrossDesktops=true)`：只挑浏览器进程（msedge/chrome/quark/360/firefox/brave/vivaldi/opera…）平铺成网格
- **246-248 行注释（关键）**："别的虚拟桌面上的窗口是 cloaked 的：WGC 抓不到活帧、Chromium 也会停渲染，卡片只能定格。所以默认把浏览器收拢到本桌面（壳所在桌面）再平铺。"
- `283-287`：收拢失败时提示"Windows 不允许跨进程搬窗口（`MoveWindowToDesktop` 返回 `E_ACCESSDENIED`）……请切到那个桌面"
- 触发点：`main.cpp:2143 AutoTileBrowsersIfEnabled`（设置项 `[desktop] tile_browsers`，`user_settings.cpp:112/169`）、`2169`（回到场景时）、`5065`（设置面板"立刻平铺浏览器"，`4767-4773`）、`5468`（启动时）；另有 `kSetOnlyCurrentDesk`(46) 控制"只在当前桌面收"。

### 4. 与今天实测数据对得上

| 场景 | 卡面动帧比例 | 说明 |
|---|---|---|
| 屏内默认 Edge 测试页 | 21.8% | 正常出帧 |
| 别的虚拟桌面（cloaked=2） | **0.0%** | 定格 |
| 没跑 PaperSpace、仅把窗挪到 -32000 | **0.0%** | 定格 |
| 挪回屏内 | 21.4% | 立刻恢复 |
| GDI（WinForms 时钟）挪到 -32000 | 22.5% | GDI 不受影响 |
| Edge 加三开关后再挪走 | 31.9%，墙上约 6fps | 可保活 |

→ 定格的原因不在"抓帧通道"，在 **Chromium 判定窗口不可见就停绘**。而"挪出屏幕"正是最彻底的不可见。

## 三、元宝评审（2026-12-31，带源码正文提问，会话 conversation=0THzyMJza1g）

### 问 1：不改用户浏览器启动方式，PaperSpace 侧还有办法让挪走的 Chromium 继续出帧吗？

**答：没有稳定办法。** 这是 Chromium 自身行为，不是 PaperSpace 侧的坑：

- Windows 上被判定为 occluded 的窗口按后台标签页处理——**渲染停止、JS 节流**；
- 判定方式：枚举全屏窗口、按 z 序扣除可见区域，扣没了就判遮挡；被 `-32000` 挪走的窗口**必然**被判 occluded，跨虚拟桌面的窗口也直接标记 occluded；
- 关键：`CalculateNativeWinOcclusion` 是**编译期 feature**、默认开启，只能靠命令行 `--disable-features=...` 或 Finch 远端开关关闭，**没有运行时 API 让外部进程改**。所以那三个启动参数就是唯一正路，PaperSpace 侧再怎么折腾 `SetWindowPos` / `ShowWindow` / 假 `WS_VISIBLE` 都绕不过。

**元宝给的兜底建议**：识别 Chromium 类窗口（类名 `Chrome_WidgetWin_1`）且连续 N 秒 `PrintWindow` 抓到帧完全一致 → 在 UI 上提示用户"这个窗口需要重启浏览器并加参数才能活帧"，引导改快捷方式。不提示 = 用户以为 PaperSpace 卡了。

### 问 2：如果改成"不挪窗口、墙画在窗口下层"，Windows 上稳的做法是什么？

**答：没有稳定做法**，Wallpaper Engine 那种效果做不到"墙+交互"。三条路逐条评：

- **A. WorkerW/Progman 挂载**（动态壁纸经典路）：向 `Progman` 发 `0x052C` 逼 Explorer 派生 WorkerW 再 `SetParent` 进去。Win10~Win11 23H2 可用；**Win11 24H2 起图标层可能仍留在 Progman，子窗口会被 `SHELLDLL_DefView` 盖住**；26H2 上 `0x052C` 直接返回 0、WorkerW 都不生成。→ 只能当"壁纸模式"降级，不能当 `--desk` 主路径（26H2 会黑屏）。
- **B. 顶层窗口 `HWND_BOTTOM` + `WS_EX_TRANSPARENT` 穿透**：墙仍是独立顶层窗，每次 Tick 强制压底。问题：**z 序会漂移**，用户点窗口/弹通知就可能被顶到前台，看门狗每秒压一次会闪。
- **C. 反向接管 `SHELLDLL_DefView`**（把图标层挂成自己子窗口）：26H2 上唯一能同时做到"墙可见 + 图标在上 + 输入正常"，实测 99% 铺满、图标右键/双击正常。代价：要接管桌面图标层，Explorer 重启/桌面刷新可能被踢掉，需重挂逻辑；属于 hacky 的桌面接管，DWM 更新或显卡驱动变化都可能失效。

## 四、下一步可做的两件事（按性价比）

1. **兜底提示**（低成本、马上能做）：抓帧连续 N 秒完全一致 + 窗口是 `Chrome_WidgetWin_1` → 卡片角上标"需加参数才能活帧"，并给一条可复制的启动参数。这一步不涉及任何未公开接口，风险零。
2. **保留平铺/收拢作为"抖音多开保活"的正式形态**：窗口留在当前桌面网格 = 真活帧（今天已实测约 6fps，不加任何开关）。跟"墙"是两种形态，别混成一个。

> 不建议动 `IVirtualDesktopManagerInternal` / 主动切桌面：非公开接口，写错会崩 explorer；且元宝与实测都指向"切桌面本身也不解决问题（cloaked 同样判 occluded）"。
