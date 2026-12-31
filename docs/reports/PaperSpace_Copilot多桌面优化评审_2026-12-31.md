# PaperSpace · GitHub Copilot 桌面客户端评审：多虚拟桌面怎么优化

- 时间：2026-12-31 20:4x（本机时间）
- 通道：**GitHub Copilot 桌面客户端**（`C:\Users\Administrator\AppData\Local\Programs\GitHub Copilot\github.exe`），非网页版
- 会话：Repository `PaperSpace` / Environment `Cloud` / Model `Copilot Fusion · High`，session id `1a1b5853-f915-4ed5-a93d-6f837af04f6c`
- 模型署名：`Copilot Fusion · gpt-6-luna`
- 附：同一会话已把「文档漂移 / 输入转发 / 性能 / 多桌面」四类问题一并发过去（消息全文约 1300 字，含行号），所以下面回答是**基于仓库真实代码**给的，不是凭描述。

---

## 一、Copilot 的结论（原文要点）

### 1. 只用公开 API 能做到什么
> 在只用公开 IVirtualDesktopManager 的前提下，**不能可靠地把别的进程窗口搬过来，也没有公开的「切到某个桌面」接口**。

推荐结论：
> **壳留在出生桌面，切到其他桌面时隐藏，不跟着用户搬；跨桌面卡片只作为明确标注的静态预览，不能假装可实时交互。**

### 2. 逐条回答

| # | 问题 | Copilot 回答 |
|---|---|---|
| 1 | 切桌面时壳跟随/隐藏/重抓？ | **固定归属、不追随。** 壳留在创建时所在桌面；优先让 Windows 按桌面归属自然隐藏/显示，归属失败再由程序隐藏、回来时恢复。跟随会把墙带到每张桌面、妨碍用户离开；每次重抓也解决不了 cloaked + 浏览器停绘。 |
| 2 | 轮询还是事件？间隔多少？ | **轮询，不依赖事件。** 公开 API 没有可靠的桌面切换通知；主循环每 **250–300 ms** 调一次 `IsWindowOnCurrentVirtualDesktop`，复用现有计时节流，不另起忙等线程。直接查询已钉住的壳比枚举窗口反推当前桌面更可靠（避开空桌面/全零 GUID）。**API 失败保留上次状态，不要把失败当「当前桌面」。** 这是状态轮询，只会有一个轮询间隔的延迟，不会漏终态。 |
| 3 | 跨桌面卡片显示什么、点了做什么？ | **诚实显示静态状态，点击不激活。** 保留最后一张成功画面（无画面则占位）；卡片标注「其他虚拟桌面 · 静态预览」+ 抓帧时间，不装成实时；点击**不**调激活/搬移，改为提示用系统快捷键切到那个桌面；窗口回到当前桌面后再恢复实时抓帧与正常点击。公开 API 下**不能**按卡片直接切到那张桌面。 |
| 4 | 「自动切回出生桌面」方向错了吗？ | **收起墙没错，自动把用户切回去才是错。** 代码里主循环守卫是收起/恢复壳（可以），但 `ReturnToBirthDesktop` 会模拟 Win+Ctrl+方向键，并在 `ToggleShell`、返回场景等路径被调用 → 建议取消这类自动跳桌面，改为提示用户手动切回。壳归属正确时，切回出生桌面应由 Windows 自然显示。 |
| 5 | 性价比排序 + 第一刀改哪 | 见下节。 |

### 3. 性价比排序（Copilot 原序）

1. **先修桌面状态判断和「不抢切换」**：`src/desktop_tiler.cpp` 增加
   `TryIsWindowOnCurrentDesktop(HWND, bool* out)`，明确区分「查询失败」与「不是当前桌面」；`src/main.cpp` 主循环桌面守卫每 250–300 ms 查询 `g_shell`，失败不改变状态；把自动调 `ReturnToBirthDesktop` 改成提示用户手动切回。
2. 完善跨桌面卡片的静态/过期标识、保留最后画面，并**阻止跨桌面点击激活**。
3. 加「回到目标桌面后及时恢复实时抓帧」的路径，避免卡片留在旧快照。
4. 最后再做 quad 动态 VB Map/Discard 的合批或实例化——能改善整体渲染，**但不解决** cloaking 与 Chromium 停绘。

另需说明（Copilot 主动指出）：
> 现有 `IsWindowOnCurrentDesktop` 在 API 不可用或调用失败时**返回 `true`**，因此直接拿它做守卫会把「未知」误当「当前桌面」；新增可表达失败的查询函数是第一步的关键。

---

## 二、我对 Copilot 这几条的逐条核对（按文件:行号）

| Copilot 说法 | 代码事实 | 是否成立 |
|---|---|---|
| 失败时返回 true，守卫会把未知当当前桌面 | `src/desktop_tiler.cpp:181` `if (!mgr || !hwnd) return true;`；声明注释 `src/desktop_tiler.h:15-16`「非 Windows 虚拟桌面环境一律返回 true」 | **成立** |
| `ReturnToBirthDesktop` 模拟 Win+Ctrl+方向键，在 ToggleShell/回场景路径被调用 | `src/main.cpp:2325` 定义；`2303-2320` `TapWinCtrlArrow()`（keybd_event 发 VK_LWIN+VK_CONTROL+方向键，含 30ms 延时）；调用点 `main.cpp:2370`（ToggleShell 亮墙前）、`2531`（从真窗口 ESC 回场景）、`2563`（enterScene） | **成立**，且比 Copilot 说的还多一处（2531） |
| 壳应「固定归属、不追随」 | 代码注释已经是这个方向：`desktop_tiler.cpp:236-241` 说明壳是 WS_EX_TOOLWINDOW、不属于任何桌面，`PinWindowToDesktop()` 归属一次后系统才按虚拟桌面语义隐藏；`:249-251`「曾经的 FollowCurrentDesktop 已删除……壳不需要也不应该自己搬家」 | **成立且已部分落地** |
| 跨桌面卡片应诚实标静态 | `src/window_watcher.cpp:281-284`：cloaked 窗口「PrintWindow 仍能拿到画面」，标 `otherDesktop` 走 GDI 静态分支（约 2 s 一次） | **成立，机制已有**，缺的是 UI 标识与点击拦截 |

结论：**Copilot 这轮没有幻觉**，四条关键论断全部能在仓库里对上行号。

---

## 三、按它的排序，具体要动的地方（可直接开工）

### 第 1 刀（改 2 个文件）

**A. `src/desktop_tiler.h/.cpp` 新增可表达失败的查询**
```cpp
// desktop_tiler.h
// 返回 HRESULT 语义：S_OK=查询成功（*out 有效）；S_FALSE=平台不支持；其它=调用失败
HRESULT TryIsWindowOnCurrentDesktop(HWND hwnd, bool* out);
```
实现要点（照 `IsWindowOnCurrentDesktop` 改，`desktop_tiler.cpp:179-186` 一带）：
- `mgr == nullptr` → 返回 `S_FALSE`（不支持），**不要**返回 true 当「在桌面」；
- `IsWindowOnCurrentVirtualDesktop` 的 HRESULT 非 `S_OK` → 返回该 HRESULT，`*out` 不动；
- 只有 `S_OK` 才写 `*out = (onCurrent != FALSE)`。
- 旧的 `IsWindowOnCurrentDesktop` 保留（抓帧路径 `desktop_tiler.cpp:133`、`window_watcher.cpp:284`、激活路径 `main.cpp:2469` 还在用），但**守卫改走新函数**。

**B. `src/main.cpp` 桌面守卫**
- 守卫处（现 `g_offBirthDesktop` / `g_shellShown` 判定，见 `2367-2374`、`2528-2535`、`2560-2567`）改成：每 250–300 ms、用现有帧计时累加器节流，调 `TryIsWindowOnCurrentDesktop(g_shell, &onCur)`；
  - `S_OK` → 才允许改 `g_offBirthDesktop`；
  - 失败/不支持 → **保持上次状态**，打一条 `[vdesk] probe failed hr=0x%08X keep=%d`。
- 把 `ReturnToBirthDesktop(...)` 的三处调用从「静默切桌面」改成「说一句话就返回」：
  - `2370` ToggleShell：`SayBubble(L"墙在桌面 1：按 Win+Ctrl+← 切回去就有了")` 后 return；
  - `2531` ESC 回场景：同上，措辞带 ESC；
  - `2563` enterScene：同上。
  - `ReturnToBirthDesktop` 本体（`main.cpp:2325-2360`）**先留着不删**，加一个 `g_allowAutoJumpDesktop` 开关（默认 false）便于回退对比。

> 这一步做完，用户切走时墙会自己藏、切回来自己现，程序不再抢键盘发 Win+Ctrl，体感上「不打断」的问题就没了。

### 第 2 刀（卡片诚实化）
- 卡片数据里加 `bool staleStatic` + `uint64_t frameTimeMs`（`CapturePool` 的 otherDesktop 分支已有 2 s 静态帧，直接带上来）。
- 渲染时卡片右上角画一个小角标「静态 · 其他桌面 · 12:04:31」；`staleStatic` 时卡片描边降饱和。
- 点击处理：`main.cpp:2466-2472` 的 `g_deskMode` 揭窗口分支前加判断——若目标窗口 `TryIsWindowOnCurrentDesktop` 明确为「不在当前桌面」，**不走 `MoveWindowToThisDesktop`**（避免 E_ACCESSDENIED 噪音），只弹气泡「它在桌面 N，按 Win+Ctrl+→ 过去」。

### 第 3 刀
- 壳回到出生桌面（守卫状态从 off→on）时，给 `CapturePool` 发一次「全量立刻重抓」信号，不等 2 s 周期，消除「回来还是旧快照」。

### 第 4 刀（可选，性能）
- quad 动态 VB `Map/Discard` → 改成实例化（instance buffer + `DrawIndexedInstanced`），或至少每帧一次大 VB 子分配。**不影响多桌面结论**。

---

## 四、待你拍板

1. 是否按上面第 1 刀开工（改 `desktop_tiler.*` + `main.cpp` 守卫 + 三处调用）？改完我可以编译 + 真机验：切桌面看墙是否自然藏/现、日志有没有 `probe failed`、按 ToggleShell 是否还会自己跳桌面。
2. `g_allowAutoJumpDesktop` 默认关（推荐）还是保留旧行为做 A/B？
3. 会话仍在，可继续追问「跨桌面卡片角标具体文案/交互」或「实例化合批的最小改法」。

---

## 五、原样备份：本次发给 Copilot 的问题清单（节选）

> 多桌面（实测数据）：`--desk` 用 SetWindowPos 挪到 (-32000,-32000) 再 PrintWindow 贴卡；屏内 Edge 动帧 21.8%，挪走后 0.0%（Chromium 判 occluded 停绘），GDI 窗口不受影响（22.5%）。别的虚拟桌面窗口被 DWM cloaked：WGC 无活帧、PrintWindow 只能定格（desktop_tiler.cpp:246-248）。跨进程 MoveWindowToDesktop 返回 E_ACCESSDENIED（desktop_tiler.cpp:283-287）。最新 9f73b93 / 2c2a317 / c6d94ee 加了守卫：检测到当前桌面≠出生桌面就自动切回、或收起墙。用户仍反馈「不流畅」。
> 请只按公开 API（IVirtualDesktopManager 的 IsWindowOnCurrentDesktop / GetWindowDesktopId / MoveWindowToDesktop；明确不要 IVirtualDesktopManagerInternal、ImmersiveShell，也不要动 explorer）回答……
