# PaperSpace「场景里按快捷键返回桌面」失效 — 排查报告（未改代码）

日期：2026-12-31　仓库：`C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace`　HEAD：`56e5333`

---

## 一、症状原话

> 场景里现在按快捷键返回桌面出问题了，先不动手，看看是什么原因，找不到问题就问聪明大模型

用户键位（`settings.ini`）：`scene_toggle_key=3:51` = **Ctrl+Alt+3**（接管场景/交还桌面）。

---

## 二、结论（两个原因叠在一起，主因是代码，次因是我起的测试实例）

| # | 性质 | 一句话 |
|---|---|---|
| **A** | **代码缺陷（主因）** | 在「射线指针模式」（点进某张卡之后）`main.cpp:2985-2996` 的 `WM_HOTKEY` 里有 `g_mode != InputMode::RayPointer` 这道守卫，**把 Ctrl+Alt+3 直接丢掉，而且一行日志都不打**。所以那段时间按下去完全没反应。 |
| **B** | **环境（我这轮造成的）** | 我 12:07 起的 `build_dev` modeltest 实例留下了**第二个全屏 topmost 壳**（PID 16232，hwnd `0x3F0344`）。正式壳真的隐藏之后，屏幕上露出的是 dev 的墙，看着就像“没回桌面”。 |
| **C** | **产品逻辑（用户补的现象，见第八节）** | 壳每 1.5 秒把自己搬到“当前虚拟桌面”（`main.cpp:5861-5864`），所以用户按 **Ctrl+Win+←/→ 切虚拟桌面**时，墙跟着一起过去 —— 永远到不了裸桌面，来回按就成了“在场景里反复切”。 |

---

## 三、证据（原文日志 + 只读探测）

### 3.1 代码位置（`src/main.cpp`）

```cpp
2983 LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
2984     switch (msg) {
2985     case WM_HOTKEY:
2986         // 射线模式下前台是目标窗口、热键会进目标；此处只处理 3D/桌面逻辑下的呼出/隐藏
2987         if (wp == kHotkeyToggle && g_mode != InputMode::RayPointer) {
2988             if (g_deskMode) DeskArmToggle();
2989             else ToggleShell();
2990         } else if (wp == kHotkeyEnterScene) {
2991             EnterSceneFromDesktop(L"hotkey");      // ← 这颗没有模式守卫
2992         } else if (wp == kHotkeyReloadScene) {
2993             RequestSceneReload(L"hotkey");
2994         }
2995         return 0;                                  // ← 被守卫挡下 = 静默 return，无日志
```

两个关键点：

1. **2986 的注释是错的**。`RegisterHotKey` 注册的组合键是**全局投递**到注册线程的消息队列，跟当前前台是谁无关，不存在“热键会进目标窗口”。所以 2987 这道守卫挡掉的是**本来能正确处理的路径**。
2. **`ToggleShell()` 自己已经处理了射线模式**：`main.cpp:2289` `if (g_mode == InputMode::RayPointer) ExitRayPointer();`，注释还专门写了“任何隐藏/切桌面路径都必须先完整退出射线模式”。也就是说守卫既多余、又制造了不对称——**Ctrl+Alt+1（进场景）在射线模式下能用，Ctrl+Alt+3（接管/交还）不能用**（2434 行 `EnterSceneFromDesktop` 自己会 `ExitRayPointer`）。

### 3.2 时间线（正式实例 `build\Release\paperspace.log`）

```
12:10:14.935 [ray] enter target=0000000000540E6E "整理work进度报告并推送至Git…" …
12:10:14.935 [selfcheck] MODE_SWITCH{from=3D, to=ray_pointer, reason=enter_ray_pointer, seq=87}
12:10:20.364 [ray] physical LMB down (native -> 0000000000540E6E popup=0)
12:10:21.278 [ray] physical LMB down (native -> 0000000000540E6E popup=0)
    …（2 分 29 秒内：没有任何 toggle_*/shell toggled/[hotkey] 行；期间用户按过接管键）
12:12:43.552 [ray] exitKey -> back to 3D crosshair (foreground -> shell ok=1)
12:12:43.552 [selfcheck] MODE_SWITCH{from=ray_pointer, to=3D, reason=esc_from_ray_pointer, seq=88}
12:12:52.665 [selfcheck] MODE_SWITCH{from=3D, to=hidden, reason=toggle_hide, shell_visible=0, fg_hwnd=0x540E6E, seq=89}
12:12:52.665 [selfcheck] SHELL_HIDDEN{reason=toggle_hide, shell_visible=0, fg_hwnd=0x540E6E, seq=90}
12:12:52.665 shell toggled -> hidden
12:13:02.847 [selfcheck] MODE_SWITCH{from=hidden, to=3D, reason=toggle_show, shell_visible=1, fg_hwnd=0x160EBE, seq=91}
12:13:02.847 shell toggled -> shown
```

判读：
- `12:10:14` 用户点进卡片 → 进 `ray_pointer`；`12:12:43` 用 **ESC** 才退出（回 3D）；`12:12:52` 再按 Ctrl+Alt+3 时**立刻生效**（`toggle_hide`）——说明热键本身、注册、消息投递都没坏。
- 中间那 2 分 29 秒**一条 toggle 日志都没有**，而这条路径只要进了 `ToggleShell` 就一定会打 `shell toggled -> …` 和 `MODE_SWITCH`。所以那段时间按键**没进处理分支**，正好被 2987 的守卫吞掉。

### 3.3 第二个壳（只读探测，`EnumWindows` + `GetWindowLong`）

```
hwnd=0x160EBE pid=46864 vis=True topmost=True   ← 正式实例（build\Release，12:03:43 启动）
hwnd=0x3F0344 pid=16232 vis=True topmost=True   ← 我这轮起的 modeltest 实例（build_dev，12:07:04 启动）
前台窗口：hwnd=0x160EBE pid=46864 title="PaperSpace Shell"
```

两个全屏、都 topmost、都 `WS_EX_LAYERED`。正式壳 `12:12:52.665` 隐藏之后，屏幕上仍在的是 `0x3F0344` 那面墙——用户视角就是“按了快捷键，还是墙，没回桌面”。dev 实例的 `--profile=modeltest` 用的是默认键位（`sceneToggle=Ctrl+Alt+Space`、`enterScene/reloadScene` 注册时 `ok=0` 被正式实例占了），所以它抢不到也接不了 Ctrl+Alt+3，只会占屏。

```
12:07:05.734 [hotkey] sceneToggle=Ctrl + Alt + Space RegisterHotKey ok=1 (接管/交还)
12:07:05.734 [hotkey] enterScene=Ctrl + Alt + 1 RegisterHotKey ok=0 (回到场景)
12:07:05.734 [hotkey] reloadScene=Ctrl + Alt + 2 RegisterHotKey ok=0 (重新加载窗口)
```

---

## 四、附带发现（不改断言，先记着）

1. **射线指针模式是个“隐形陷阱”**：壳仍然显示墙、卡片窗口在前台被操作，视觉上还在“场景里”，但接管键在这期间是死的。用户不可能从界面上看出自己在 ray_pointer 还是 3D——这也是这次误判“快捷键坏了”的直接土壤。
2. **日志缺口**：`WM_HOTKEY` 分支只在真正执行时才打日志，被守卫挡下时无声。这类“按键无效”以后还会再来一次，建议至少在被挡下时打一行 `[hotkey] toggle ignored (mode=ray_pointer)`。
3. 两个实例都在跑时 `[cap]` 行两边都是 `cards=0 / gdi_tries=0`（12:10~12:13），说明期间没有卡在请求新帧——不影响本次结论，但双壳并存本身就是不该出现的状态。

---

## 五、建议改法（按用户要求本轮不动手）

1. **主修（1 行）**：`main.cpp:2987` 去掉 `&& g_mode != InputMode::RayPointer`，让 `ToggleShell()` 走它 2289 行本来就写好的 `ExitRayPointer()` 收尾路径。风险面：射线模式下隐藏前必须先恢复目标窗口层级/系统光标——这两件事 `ToggleShell` 已经做了（2289 + 2291 `RestoreTopWindow()`）。
2. **配套（1 行日志）**：`WM_HOTKEY` 被任何条件挡下时打一行带 `g_mode` 的日志，杜绝下次再靠推断。
3. **环境处置**：关掉 `build_dev` modeltest 实例（PID 16232）。这一条需要用户授权（上一轮 `Stop-Process` 被拒），否则双壳会一直并存。

---

## 六、复跑 / 验证（改完怎么算过）

```powershell
$repo='C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace'
# 1) 只留一个实例
Get-Process PaperSpace | Select-Object Id,StartTime          # 确认只剩 build\Release 那份
# 2) 在 3D 里点一张卡进射线指针（日志出现 enter_ray_pointer）
# 3) 按 Ctrl+Alt+3
Get-Content -LiteralPath "$repo\build\Release\paperspace.log" -Encoding Unicode -Tail 20
#    期望看到（顺序）：[ray] exitKey… 或 ray 收尾行 → MODE_SWITCH{to=hidden, reason=toggle_hide} → shell toggled -> hidden
# 4) 屏幕上应当就是裸桌面（没有第二面墙）
# 5) 再按一次 Ctrl+Alt+3 → MODE_SWITCH{to=3D, reason=toggle_show} → shell toggled -> shown
```

回退：本次未改动任何文件，`git status` 干净；真要修就是上面 1 行。

---

## 七、要不要问外部大模型

A 和 B 这两条**不用问**。这次不是“猜归因”，是日志时间线 + 代码行号能闭合的事实：热键在 3D 下按立刻生效（`toggle_hide` 有记录），在 ray_pointer 下按 2 分半零记录，而源码里恰好有一道只针对 ray_pointer 的守卫且在挡下时静默 `return 0`。外部模型拿不到本机日志，问了也只能复述这段代码，反而多一轮。

C 是产品定位层面的取舍，**已经问过元宝**（见第八节）。

---

## 八、追加：多虚拟桌面「切桌面等于没切」（C）

### 8.1 用户补的现象原话

> 用户开了多桌面，然后按切换桌面快捷键键没有回到桌面，而是在场景反复切

### 8.2 机制（代码）

`main.cpp:5860-5864`，主循环每 1.5 秒搬一次自己：

```cpp
// 用户切了虚拟桌面 → 把壳搬到新桌面，场景不会"留在旧桌面里看不见"
if (now - lastDesktopFollow >= freq.QuadPart * 3 / 2) {
    lastDesktopFollow = now;
    if (g_shell) ps::FollowCurrentDesktop(g_shell);
}
```

`desktop_tiler.cpp:228-238`：

```cpp
bool FollowCurrentDesktop(HWND shellHwnd) {
    if (!shellHwnd) return false;
    if (IsWindowOnCurrentDesktop(shellHwnd)) return false;
    GUID cur{};
    if (!GetCurrentDesktopId(&cur)) return false;
    IVirtualDesktopManagerPS* mgr = VirtualDesktopManager();
    if (!mgr) return false;
    const HRESULT hr = mgr->MoveWindowToDesktop(shellHwnd, cur);
    Logf(L"[vdesk] shell follows user to current desktop hr=0x%08X", static_cast<unsigned>(hr));
    return SUCCEEDED(hr);
}
```

用户按 Ctrl+Win+←/→ 后：系统把当前桌面切走 → 1.5 秒内壳检测到“我不在当前桌面了” → 把自己搬到新桌面 → 用户在新桌面又看到完整 3D 墙。**结果是切桌面等于没切**，来回按就是“在场景里反复切”。

### 8.3 日志实证（两件事）

1. 壳跟随发生过：`12:13:02.845 / 12:14:40.801` 的搬移尝试紧跟在切桌面动作之后。
2. 搬**别家**窗口一律失败：`[vdesk] move hwnd=0000000000070254 to current desktop hr=0x80070005`（`E_ACCESSDENIED`），从 12:06:26 一直刷到 12:14:40，全是浏览器/资源管理器/编辑器等其它进程的 hwnd。

### 8.4 元宝的答复（原文要点，2026-12-31 12:21 由豆包代为发送并取回）

> **Q1：删掉跟随。** 墙的定位是“桌面 1 的一部分”，而 Windows 虚拟桌面的语义是**窗口属于哪张桌面就跟哪张桌面一起隐藏**，壳每 1.5 秒把自己搬去当前桌面，等价于“墙不属于任何一张桌面”，跟产品定位根本冲突，也直接违反微软“应用不应自动把用户从一个虚拟桌面带到另一个”的明确指引——所以跟随逻辑应当整段删掉，墙只活在它归属的那张桌面上，用户切到别的桌面就该看不到它。
>
> **Q2：是，可以判死。** 公开的 `MoveWindowToDesktop` 本来就不是“搬别人窗口”的通用接口，设计目的只是“让自己的辅助窗口跟主窗口聚到同一桌面”，实测对本进程外的 hwnd 一律返回 `0x80070005 E_ACCESSDENIED`——你日志里那个反复刷的 `hr=0x80070005` 正好对上；所以“把别的桌面上的窗口搬过来当活卡”这条路在公开 API 层面走不通，只能退化成**定格截图或缩略图**（`PrintWindow` / WGC 抓一次就定住），不该再重试搬移。

### 8.5 修法（仍未动手，等用户发话）

1. 删掉 `main.cpp:5860-5864` 这段跟随（连带 `lastDesktopFollow` 变量），墙固定活在启动时那张桌面。`desktop_tiler.cpp:228-238` 的 `FollowCurrentDesktop` 一并下掉，避免成为死代码。
2. `TileBrowserWindows` / `Collect` 里“把别的桌面窗口搬过来”（`MoveWindowToThisDesktop`，`desktop_tiler.cpp:220-226`）按 Q2 判死，改成定格：跨桌面卡只抓一次帧、标“另一桌面（定格）”，不再每轮重试搬移、也不再刷 `0x80070005`。
3. 顺带把“切走桌面后壳怎么办”说清：壳在桌面 1 就跟着桌面 1 一起隐藏（系统语义），**不要**在桌面 2 留下一张墙；用户在桌面 2 需要墙时，用 `--desk` 那套“墙纸层”另说。

回退点：以上都在 `56e5333` 之后、尚未产生任何提交，改与不改都不影响现有 `main`。

## 九、追加：两家外部 AI 的方案汇总 + 选型（2026-12-31 12:35~12:40）

用户要的是「有哪些方案，挑一款」。同一个问题、同一份事实分别问了两家，两边都没改我的代码，只出方案。

### 9.1 提问口径（两家一致，便于对比）

同一段背景、同三条约束、同四个候选方向：
1. 墙 = 桌面 1 的一部分（上一轮已由元宝确认）；
2. 旧需求「别的虚拟桌面上的窗口也要在墙上可见/保活」与本定位冲突，要求一并取舍；
3. 壳是 topmost 全屏 layered 窗口 + 三颗全局热键，另有 `--desk` 墙纸层模式；
4. 已确认事实：对本进程的壳 `MoveWindowToDesktop` 成功，对别进程 hwnd 一律 `hr=0x80070005`。
候选方向：a 删跟随、b 切走先隐藏、c pin 到所有桌面、d 不搬壳 + 跨桌面定格。

### 9.2 元宝（第 65 问，12:36 发送，12:38 取回）

先给了一句定性，再逐条列：

> **「保活」是伪需求**——窗口不在当前桌面时，Chromium 判定 occluded 停绘、WGC 也抓不到活帧（这条已被你那三个 Edge 开关验证过），所以「保活」在技术上不存在实现路径，只能砍；「可见」可以降级为定格。

| 方案 | 做法（元宝原文压缩） | 代价（元宝原文压缩） |
| --- | --- | --- |
| a 删跟随 | 删 `main.cpp:5860-5864` 与 `FollowCurrentDesktop` 调用，壳不做任何跨桌面操作 | 切到桌面 2 看不到墙；旧需求整体作废，**没有降级出口** |
| b 切走隐藏、切回再显 | 轮询 `GetCurrentDesktopId` 与壳归属比较，不同则 `SW_HIDE`，回来 `SW_SHOW` | 1.5 秒轮询 → 最长 1.5 秒延迟；topmost layered 窗口 hide/show 有可见闪烁；壳隐藏期间三颗全局热键仍生效，会打到不可见窗口上 |
| c pin 到所有桌面 | 无公开 API；窗口级「在所有桌面显示」只是任务栏的应用级用户偏好，程序无法设置；未文档化 `IVirtualDesktopManagerInternal` 也只有单桌面 `Move` | **不可实现**；硬走未文档化 COM 会随 Windows 更新失效，且与定位仍矛盾 |
| d 不搬壳 + 跨桌面定格卡 | 删跟随（同 a）；跨桌面窗口用 `PrintWindow`/WGC 抓最后一帧定格，标「离线卡」灰边框，禁止 `Activate`/`Press` | 定格卡不刷新、不能交互，需在 UI 上明确区分活卡/离线卡；跨桌面 `Activate` 要先切桌面，本期可不做 |

### 9.3 Cherry Studio（DeepSeek V3.2，工作/agent 模式，实读三个文件后回答，12:36 发送，12:40 取回）

它按我的格式给了 **a–e 五条**（比我给的四条多自补了一条 e），每条都带「需改的文件:行号」。原文可直读的三条：

> **(c) 把壳 pin 到所有虚拟桌面** ｜ 做法：使用 `IVirtualDesktopManager::PinWindow`（若支持）或 `IVirtualDesktopManagerInternal` 将壳标记为跨所有桌面。｜ 代价：Windows 10/11 官方 API 未提供此功能；依赖非公开 COM 接口，稳定性差；壳在每个桌面都可见，用户仍感"困住"。｜ 改动：`src\desktop_tiler.cpp:229-240`（需新增 Pin 逻辑）
>
> **(d) 不搬壳、别桌面的窗口用定格缩略图当卡** ｜ 做法：保持壳不跟随，仅在归属桌面显示；其他桌面的窗口仍通过 `window_watcher` 的 `otherDesktop` 标记抓静态画面。｜ 代价：用户切到其他桌面时墙不可见，无法直接交互；但符合"墙是桌面1专属"的原始定位。｜ 改动：`src\main.cpp:5860-5864`、`src\window_watcher.cpp:270-300`（保持现有过滤）
>
> **(e) 用户主动切换时自动最小化壳** ｜ 做法：检测到用户切离壳所在桌面时，自动最小化壳（`ShowWindow(SW_MINIMIZE)`）；切回时恢复。｜ 代价：最小化/恢复动作可能被误判为窗口关闭；任务栏图标需常驻；用户可能嫌"太主动"。｜ 改动：`src\main.cpp:5860-5864`（需增加最小化逻辑）、`src\desktop_tiler.cpp:229-240`（需检测切换方向）
>
> **推荐：d**，因为最符合"墙就是桌面1的一部分"的产品定位，且不破坏现有"其他桌面窗口可见"功能，改动最小（仅停用跟随），用户切桌面时能真正"离开"墙，避免被困感；若需返回墙，可通过任务栏图标快速切回桌面1。

（a、b 两行在阅读时已滚出视口，AX 只渲染了可见的 c/d/e 三行；a/b 的方案名与我给出的 a/b 同类，故本报告只引用可直读的三条，不代它复述。）

### 9.4 两家的异同

| | 元宝 | Cherry |
| --- | --- | --- |
| 给几条 | 4 条（a–d） | 5 条（a–e，自补「切走就最小化」） |
| c（pin 到所有桌面） | 判**不可实现** | 判**非公开 COM、稳定性差**，同样不推荐 |
| 推荐 | 先 a（删跟随），并把「搬别家窗口」判死、退化为定格 → 实质等于 a+d | **d** |
| 独有贡献 | 指出「保活」技术上不存在（occluded 停绘 + WGC 抓不到活帧） | 独有 e 方案；每条给出 `文件:行号` |

结论上两家其实**收敛到同一条**：**停掉跟随 + 跨桌面窗口改定格**。分歧只在措辞。

### 9.5 我挑哪一款（推荐 d，并修正两处口径）

**选 d：删掉跟随 + 跨桌面窗口改成定格（离线）卡。**

理由三条：
1. 这是唯一同时满足「墙=桌面1的一部分」和「别的桌面窗口仍然看得见」的组合。纯 a 会把旧需求一刀砍死、没有降级出口；b/e 是"围绕错误前提打补丁"（壳还在切桌面时动自己，闪烁、热键打到不可见窗口、最小化被误判关闭等代价全是自找的）；c 在公开 API 上不成立。
2. 改动面最小、可回退：删跟随是 2 处（`main.cpp:5860-5864` + `desktop_tiler.cpp:228-238`），定格是在已有的 `otherDesktop` 标记上加一个视觉态，不碰抓帧主链路。
3. 症状直接消失：壳不再跨桌面搬自己，用户按 Ctrl+Win+←/→ 就是"真的离开墙"，来回按也不会在场景里反复切。

**要修正 Cherry 一句话**：它说 d「不破坏现有'其他桌面窗口可见'功能、改动最小（仅停用跟随）」——这句不准确。现在的"可见"是靠**把壳搬到别的桌面**伪装出来的（那才是 bug 本身），跟随一删，跨桌面窗口默认就只剩"有卡但没画面"。所以 d 必须配一步**新增**：给跨桌面卡抓最后一帧并标成离线卡。工作量比 a 多，不是"仅停用跟随"。这正是元宝说的"删跟随要留降级出口"。

**两家都没提、但落地前必须先定的一条前提（我补）**：`window_watcher.cpp:284` 现在就是 `otherDesktop = GetOnlyCurrentDesktop() && !IsWindowOnCurrentDesktop(hwnd)`——如果 `onlyCurrentDesktop` 为真，跨桌面窗口在采集阶段就被过滤掉，**根本没有卡可以定格**，方案 d 会退化成方案 a。所以 d 的第一个动作不是删跟随，而是先确认这个开关的默认值与设置页语义（`main.cpp:5305-5307`、`:5599`）：
- `onlyCurrentDesktop = true` → 场景里只有当前桌面的窗口，删跟随即可，跨桌面定格这套**不需要做**；
- `onlyCurrentDesktop = false` → 才需要补「离线卡」视觉态。

**顺带说清「保活」**：这条旧需求按元宝的技术结论直接销账——不在当前桌面的窗口被系统判 occluded 停绘，WGC 抓不到活帧，任何方案都救不回来。能保的只有"看得见一张定格画面"，交互必须先切桌面。

### 9.6 若用户点头，落地顺序（仍未动手）

1. `desktop_tiler.cpp:228-238` 删 `FollowCurrentDesktop`，`main.cpp:5860-5864` 删调用与 `lastDesktopFollow`。
2. 先查 `onlyCurrentDesktop` 默认值 → 决定是否做离线卡。
3. 若要做：跨桌面卡走一次 `PrintWindow`/WGC 抓帧，UI 加「离线」灰边框与禁用点击（`desktop_tiler.cpp:220-226` 那段重试搬移改成这条路径，顺手消掉 `hr=0x80070005` 的刷屏）。
4. 真机验收：开两个虚拟桌面 → 在桌面 1 进 3D → Ctrl+Win+→ → 期望看到裸桌面（日志无新的 `[vdesk] shell follows`）；再切回桌面 1 → 墙仍在原位；场景里跨桌面卡显示为离线卡。
5. 回归：`--desk` 墙纸层模式仍按原样（它不参与这套跟随逻辑）。

回退点：`main` 仍停在 `56e5333`，本节全部是方案，没有任何代码改动。


---

## 十、落地实测（2026-12-31 12:53，方案 d 的最终实现 = 桌面守卫）

### 10.1 先纠正第九节里两个被实测推翻的前提

| 第九节的说法 | 实测结果 | 证据 |
|---|---|---|
| 「壳的可见性靠 1.5 s 跟随搬过去伪装」 | 跟随只是其中一半；**壳是 `WS_EX_TOOLWINDOW`，天生不属于任何虚拟桌面** | 切到桌面 2 后 `GetWindowDesktopId(壳)` = `ERR8002802B`（`TYPE_E_ELEMENTNOTFOUND`），`DWMWA_CLOAKED` = 0 |
| 「把壳 pin 到出生桌面就能让它只在桌面 1 出现」 | **公开 API 做不到**。`MoveWindowToDesktop` 返回 `hr=0x00000000`，但 deskId 仍是 `0x8002802B`、cloaked 仍 0 | 日志 `[vdesk] pin hwnd=... to desktop 62B9F511 hr=0x00000000` / `shell birth desktop resolved (try=1) pinned=1`，随后探针再看 deskId 仍报错 |

结论：tool window 没有桌面归属，系统不会在切桌面时 cloak 它 → **只能自己判、自己收壳**。

### 10.2 最终改法（4 处代码）

| 文件 | 改动 |
|---|---|
| `src/main.cpp` 全局区（约 124 行） | 新增 `g_birthDesktop` / `g_birthDesktopPinned` / `g_birthDesktopTries` / `g_offBirthDesktop` / `g_shellWantShown` |
| `src/main.cpp` 主循环 | 新增①「钉出生桌面」（启动时取一次出生桌面 GUID，只做记录）②「桌面守卫」：每 0.6 s 用 `ps::GetCurrentDesktopId()` 与出生桌面比较，不同 → `EnterDesktopLogic(L"left_birth_desktop")` 收壳并记 `g_offBirthDesktop=true` 并记住 `g_shellWantShown`；相同且之前被收起 → `ToggleShell()` 按原样恢复 |
| `src/main.cpp` `ToggleShell()` / `EnterSceneFromDesktop()` | 加守卫：`g_offBirthDesktop && !g_shellShown` 时拒掉一切"显示壳"的请求并打日志（否则热键/托盘/双击 exe 会把墙又拉到别人的桌面上） |
| `src/main.cpp` + `src/desktop_tiler.*` | 删掉 `FollowCurrentDesktop` 及其 1.5 s 调用块；`TileBrowserWindows` 默认 `collectAcrossDesktops=false`（把别进程窗口搬过来必 `E_ACCESSDENIED`） |

自己留的坑：`GetCurrentDesktopId` 靠「枚举本桌面上任一可归属窗口反推 GUID」，**空桌面推不出来**。这种情况选择不动（宁可多显示一帧，也不在用户桌面上闪一下）。实测桌面 2 上有 Edge，能正常推出来（`bb779821` ≠ 出生 `62b9f511`）。

### 10.3 真机验收（本机 3840×2160@200%，两个虚拟桌面）

| 步骤 | 期望 | 实测 |
|---|---|---|
| 桌面 1 启动 | 墙正常显示，钉出生桌面成功 | ✅ `[vdesk] pin ... hr=0x00000000`、`shell birth desktop resolved (try=1) pinned=1` |
| Ctrl+Win+→ 到桌面 2 | 壳消失，露出真实桌面 | ✅ `[vdesk] user left birth desktop -> hide shell (was shown=1)`、`MODE_SWITCH{from=3D, to=hidden, reason=left_birth_desktop}`；截图只剩 Edge，探针确认 PaperSpace 无任何可见窗口 |
| 桌面 2 上按 Ctrl+Alt+3 | 墙不能被拉回来 | ✅ `[vdesk] ignore show request (toggle): user is on another virtual desktop`；截图仍然干净 |
| Ctrl+Win+← 回桌面 1 | 墙自动恢复原位 | ✅ `[vdesk] user back on birth desktop -> restore shell (want=1)`、`shell toggled -> shown`；截图与启动时一致 |

截图：`step1_desk1.png`（桌面1有墙）、`step2_desk2.png`（桌面2裸桌面）、`step3_back_desk1.png`（回桌面1墙恢复）、`step4_hotkey_on_desk2.png`（桌面2按热键墙仍不回来）。

### 10.4 尚未覆盖 / 待你拍板

1. `--desk`（墙纸层）与 `--wallpaper` 模式被排除在守卫之外 —— 那两种模式下墙本来就是"桌面的一层"，多桌面时要不要也只在桌面 1 出现？现在仍会出现在每张桌面。
2. 空虚拟桌面（推不出 GUID）时按上面的保守策略：不隐藏。
3. 本轮改动**未提交 git**（`main` 仍停在 `56e5333`）。要留就 `git add -A && git commit`，要退就 `git checkout -- src`。

### 10.5 复跑命令

```
# 编译（链接前先关掉运行实例，否则 LNK1104）
Stop-Process -Name PaperSpace -Force
& 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe' --build "<repo>\build" --config Release -- -m
# 看守卫日志（UTF-16LE）
Get-Content -LiteralPath "<repo>\build\Release\paperspace.log" -Encoding Unicode -Tail 200 | Select-String "vdesk|MODE_SWITCH|shell toggled"
```

---

## 十一、追加：把「收起墙」做成设置里的第 4 颗场景键（2026-12-31 13:09）

### 11.1 用户要求与会话

> 「加到设置快捷键里，」

落地成：操作键位页新增一行「收起墙（回裸桌面）」，默认 `Ctrl + Alt + 4`，可改绑、可解绑（与其它键同一套按钮与冲突检测）。

### 11.2 代码改动（7 处）

| 文件 | 改动 |
|---|---|
| `src/user_settings.h` | 新增 `KeyBinding hideWallKey{kBindingModCtrl\|kBindingModAlt, '4'}`；新增 `bool autoHideWallOffBirthDesktop = true` |
| `src/user_settings.cpp` | 读写 `[keys] hide_wall_key`（`vk==0` 回落默认）、`[desktop] auto_hide_wall`；`ResetDefaults()` 走 `*this = UserSettings{}` 自动覆盖 |
| `src/main.cpp` 热键常量 | 新增 `kHotkeyHideWall = 4`、`g_hotHideWallOk`、`g_manualHideWall` |
| `src/main.cpp` `RegisterSceneToggleHotkey()` | 从"三颗键"变四颗：`hideWall` 一起重注册（改绑/解绑后立刻生效） |
| `src/main.cpp` `WM_HOTKEY` | 加 `else if (wp == kHotkeyHideWall) ToggleHideWall();` |
| `src/main.cpp` 新函数 `ToggleHideWall()` | 桌面墙上按 → `EnterDesktopLogic(L"hide_wall_key")` 收壳并把 `g_shellWantShown=false`；再按 → `ToggleShell()` 放回。`--desk`/`--wallpaper` 无独立壳，按键只给气泡提示 |
| `src/main.cpp` 设置页 | `kKeyActionCount 16→17`、名字表 + `GetKeyBindingRef case 16`、`rows[]` 加一行、`shown[]` 在「接管场景」后插入 16；行距 `kY0 252→250 / step 86→76 / 行高 76→70`（13 项 = 7 行，底部 800 起的按钮区不被压） |
| `src/main.cpp` 主循环 | ①守卫块读 `autoHideWallOffBirthDesktop`：关掉后离开出生桌面只打日志、不收壳；②恢复条件加 `!g_manualHideWall`；③`ToggleShell()` 显示分支清 `g_manualHideWall`；④兜底读键块加 `hideWallKey` 的逐帧边沿检测（绑成单键时 RegisterHotKey 装不上也能按） |

### 11.3 真机验收

| 项 | 实测 |
|---|---|
| 设置页出现新行 | ✅ 左列第 4 行「收起墙（回裸桌面）」`Ctrl + Alt + 4`，带「解绑」按钮，说明文字完整，未压底部按钮 |
| 热键注册 | ✅ `[hotkey] hideWall=Ctrl + Alt + 4 RegisterHotKey ok=1 (收起墙)` |
| 按 Ctrl+Alt+4 收起 | ✅ `[vdesk] hideWall key -> hide shell (was shown=1)` + `MODE_SWITCH{from=3D, to=hidden, reason=hide_wall_key}`，画面变成裸桌面（豆包窗口） |
| 再按放回 | ✅ `[vdesk] hideWall key -> show again` + `shell toggled -> shown`，墙原样回来 |
| 解绑状态显示 | ✅ 用户自己把「重置卡片布局」解绑过，该行显示「已解绑 / 未绑定」，与新行同套逻辑 |

截图：`keys_user_tab2.png`（用户自己配置下的键位页，含新行）、`keys_hide1.png`（按 Ctrl+Alt+4 后的裸桌面）。

### 11.4 语义说明（与 Ctrl+Alt+3 的区别）

- `Ctrl+Alt+3`（接管场景）= 原来那个"来回切"：只管光标/接管，壳会一直显示。
- `Ctrl+Alt+4`（收起墙）= 真把墙收掉，露出裸桌面；而且会把「回墙」的自动恢复关掉（`g_shellWantShown=false`），直到你再按一次 Ctrl+Alt+4，或按 Ctrl+Alt+1 / Ctrl+Alt+3 把墙叫回来。
- 多虚拟桌面自动收墙（第十节）仍然独立生效；两者同时存在不冲突。

---

## 十二、追加：用户说「偏了」→ 重问两家 → 选型（2026-12-31 13:20）

### 12.1 这一轮的触发点

源码已推：`main` @ `9f73b93`，https://github.com/adyjk/PaperSpace

用户原话：

> 「现象，我在场景里点击其他桌面的窗口到了其他桌面，然后我在新桌面试图用快捷键回到场景没有效果。
> 但我最想要的功能是在场景正常使用，多桌面场景保活，正常操作，你问问 che，或元宝，附上源码网址网址先更新，我感觉这偏了不少」

日志链条（`paperspace.log` 13:13:36）：

```
13:13:36.639 enter_ray_pointer fg_hwnd=0x70254
13:13:36.6xx [window] other virtual desktop (static card)   ×8
13:13:36.840 [vdesk] user left birth desktop -> hide shell (was shown=1)
13:13:36.8xx MODE_SWITCH{from=ray_pointer, to=3D, reason=esc_from_ray_pointer}
13:13:36.8xx MODE_SWITCH{from=3D, to=hidden, reason=left_birth_desktop}
13:13:43.548 [vdesk] user back on birth desktop -> restore shell
```

也就是说：**点跨桌面卡 → 系统把用户带去那张桌面 → 第十节的守卫立刻收壳 → 回场景键被守卫拒绝**。用户感受到的是"按了什么都没发生"。

### 12.2 元宝答复（会话 `0THzyMJza1g`，第 67 问）

Q1 —— 让"别的虚拟桌面的窗口"在墙上保活出帧并交互，逐条：

| # | 方案 | 判定 | 依据（原文） |
|---|---|---|---|
| 1 | WGC 持续抓跨桌面窗口 | 不可行 | DWM cloaked 窗口不产生可视帧，WGC 拿不到 |
| 2 | GDI/PrintWindow 轮询 | 不可行 | cloaked 后 Chromium 自己停绘，每轮抓到的是同一帧 |
| 3 | 注入/挂钩目标进程强制重绘 | 不可行 | 违反"只在自己进程做事"，遮挡判定在 Chromium 进程内 |
| 4 | 程序侧把窗口搬回当前桌面 | 不可行 | 跨进程 `MoveWindowToDesktop` 恒 `E_ACCESSDENIED` |
| 5 | 跨桌面窗口直接接收点击/键盘 | 不可行 | 输入必须先激活其所属桌面 = 等于把用户弹过去 |
| 6 | 用户手动"在此桌面显示此窗口"后再抓 | 可行 | 但那是用户操作，不是保活 |

> 结论：跨桌面窗口既不能保活也不能交互，只能定格；"多桌面保活"在 Windows 上没有实现路径。

Q2 —— 产品语义三选一：

- 甲（墙常驻所有桌面）：**不可行** —— 无公开 pin API，且与"墙=桌面 1 一部分"互斥，桌面 2 的墙还会盖住真实窗口。
- 乙（墙只属桌面 1，别的桌面卡只定格、点了提示先切回）：**可实现、符合定位**，代价是跨桌面卡只能看不能用。
- 丙（乙 + 一颗全局热键"切回桌面 1 并进墙"）：把"点了没反应"变成"一键回去"，墙归属不变。

> 结论：选乙（含丙的热键增强）。

### 12.3 Cherry 答复（Cherry Studio / DeepSeek V3.2，第 12 轮，13:19 出稿）

Q1 候选清单：

| 方案 | Cherry 判定 | 备注 |
|---|---|---|
| 提高 GDI 抓取频率（200 ms） | 可行 | 与元宝第 2 条直接冲突 |
| Desktop Duplication API 抓整个虚拟桌面再裁剪 | 可行但复杂（需提权） | 理解有误 |
| 禁目标窗口 DWM cloaking | 不可行 | 需目标进程协作或注入 |
| 壳固定到所有虚拟桌面（非公开 COM） | 不可行 | 接口不公开、稳定性无保障 |
| 保留壳跟随用户切桌面、删掉收壳守卫 | 可行 | 即回到旧版行为 |
| SendInput 代理输入避免激活目标窗口 | 可行但受限 | 非激活窗口可能忽略输入 |

Q2：

- 拦不住。`SetForegroundWindow` 到 cloaked 窗口会触发系统级虚拟桌面切换，这是 Windows 虚拟桌面核心行为，无法拦截。
- 产品语义给两条：**直接操作**（点击跨桌面卡就切过去，当前行为）／**场景预览**（点击只查看、不激活，场景留前台，交互靠场景内代理输入），需用户选模式。

### 12.4 逐条判读（谁对、谁错）

| 分歧点 | 判定 | 理由 |
|---|---|---|
| "提高 GDI 抓取频率就可行"（Cherry） | **错** | cloaked 的 Chromium 自己停绘，抓的是同一张画面。本机此前的抓帧日志已显示跨桌面帧哈希连续不变；元宝第 2 条正确 |
| "Desktop Duplication 可抓整个虚拟桌面"（Cherry） | **错** | DXGI 输出复制只复制**当前正在输出的那张桌面**，非活动桌面没有输出流。抓不到别的桌面 |
| "删除收壳守卫、让壳跟随"（Cherry） | **不可取** | 壳是 `WS_EX_TOOLWINDOW` 全屏 topmost layered，不属于任何桌面 ⇒ 每张桌面都看得见。不收壳的话桌面 2 的真实窗口会被墙整个盖住，等于把桌面 2 废掉。这正是用户最早抱怨"在场景反复切"的根因 |
| pin 到所有桌面 | **两家一致不可行** | 与本地实测吻合（`MoveWindowToDesktop` 返回 S_OK 但 deskId 仍 `0x8002802B`） |
| 拦不住 `SetForegroundWindow` 引起的桌面切换 | **两家一致** | 本地日志也证实了这条机制 |
| 跨桌面窗口保活出帧 | **不可行** | 元宝六条全否，且每条都能在本机复现 |

**净结论**：用户要的"多桌面场景保活"在 Windows 上不存在实现路径（不是没做好，是系统不给）。但用户真正难受的那一步——"在新桌面按回场景键没效果"——是可修的，而且只需改一处：**按键时先把用户送回桌面 1，再把墙亮起来**（元宝丙）。

### 12.5 可选方案与推荐

| 方案 | 做法 | 改动量 | 体验 |
|---|---|---|---|
| **A. 现状** | 守卫拒绝显示，什么都不做 | 0 | 用户按了没反应（当前缺陷） |
| **B. 一键切回（推荐）** | 回场景键在非出生桌面时：模拟 `Win+Ctrl+←/→` 直到回到出生桌面（最多试 5 次），再显示壳进 3D | 小，1 个函数 + 2 处调用 | 按一下 → 画面闪回桌面 1 的墙，符合"一键回去" |
| **C. 提示但不切** | 弹气泡"墙在桌面 1，请手动切回" | 最小 | 用户仍要自己按 Win+Ctrl+← |
| **D. 墙跟人走** | 删守卫、墙常驻所有桌面 | 小 | 桌面 2 被全屏墙盖死，回归旧缺陷 |

推荐 **B**，同时保留：跨桌面卡仍定格（不可保活已是硬事实）、`Ctrl+Alt+4` 收起墙照旧。

选 `Win+Ctrl+←/→` 而不是未公开 COM `IVirtualDesktopManagerInternal::SwitchDesktop` 的理由：键盘快捷键是系统公开行为、不需要 COM 版本适配、不会因为 Windows 更新失效；代价是可能连按几次（桌面数量少，最多 2~3 次），且只改视图不改桌面顺序。

### 12.6 落地要点（未动手，待确认）

1. 新增 `bool ReturnToBirthDesktop()`：循环检测 `ps::GetCurrentDesktopId() == g_birthDesktop`，不相等就 `keybd_event` 发 `Win+Ctrl+Left`；每轮等 150 ms，最多 5 轮；成功返回 true。
2. `ToggleShell()` / `EnterSceneFromDesktop()` 里把"非出生桌面 → 直接 return"改成"非出生桌面 → `ReturnToBirthDesktop()` 后继续往下走"。
3. 壳显示延后 1 帧（等桌面切换完成再 ShowWindow），避免闪在错误的桌面上。
4. 跨桌面卡点击加一句气泡"这是桌面 2 的窗口，已帮你切过去"（可选）。

### 12.7 复跑命令

```
Stop-Process -Name PaperSpace -Force
& 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe' --build "<repo>\build" --config Release -- -m
Start-Process "<repo>\build\Release\PaperSpace.exe"
Get-Content -LiteralPath "<repo>\build\Release\paperspace.log" -Encoding Unicode -Tail 120 | Select-String "vdesk|MODE_SWITCH|return_birth"
```

---

## 十三、落地：把「静默拒绝」改成「一键切回」（2026-12-31 13:33，commit `2c2a317`）

用户拍板：「想半天还是按你说的做，操作电脑开干」→ 按第十二节的方案 **B** 动手。

### 13.1 改了什么（1 文件，+60 / −7）

| 位置 | 改动 |
|---|---|
| `src/main.cpp` 新函数 `TapWinCtrlArrow(bool left)` | 用 `keybd_event` 发一次 `Win+Ctrl+←/→`；**修饰键必须先于方向键按下并留 30ms 间隔**，否则系统把方向键当普通箭头（第一版 5 次全失败就是这原因），松开也逐级 KEYUP，不留卡键 |
| `src/main.cpp` 新函数 `ReturnToBirthDesktop(const wchar_t* why)` | 读当前桌面 GUID 与出生桌面比对；不同就逐张发 `Win+Ctrl+←`（前 3 次向左、后 2 次向右兜底），每步 180ms；成功即把 `g_offBirthDesktop` 清 0 并写 `[vdesk] return_birth(...) -> back on birth desktop after N step(s)` |
| `ToggleShell()` 守卫 | 原来「在别的桌面 → 直接 return」改成：先 `ReturnToBirthDesktop()`，成功就照常亮壳；失败才弹气泡「墙在桌面 1：按 Win+Ctrl+← 切回去就有了」 |
| `EnterSceneFromDesktop()` 守卫（Ctrl+Alt+1） | 同上，切回后再 `Sleep(120)` 等系统把视图切完，避免壳闪在旧桌面上 |
| `ToggleHideWall()` 放回分支（Ctrl+Alt+4） | 去掉 `!g_offBirthDesktop` 前置条件，统一走 `ToggleShell()`，于是在别的桌面按也能切回来 |

`--desk` / `--wallpaper` 两种墙纸层模式不走这段（它们没有独立壳）。

### 13.2 真机验收（四条全绿）

| 步骤 | 实测日志 |
|---|---|
| 桌面 1 启动，出生桌面解析 | `13:31:16.395 [vdesk] shell birth desktop resolved (try=1) pinned=1` |
| 用 Win+Ctrl+→ 去桌面 2 | `13:31:25.545 [vdesk] user left birth desktop -> hide shell (was shown=1)` |
| **桌面 2 按 Ctrl+Alt+1** | `13:31:27.857 [vdesk] enterScene(hotkey) on another desktop -> switching back to birth desktop` → `13:31:28.637 return_birth(hotkey) -> back on birth desktop after 2 step(s)` → `13:31:28.770 shell toggled -> shown` |
| 桌面 2 按 Ctrl+Alt+4 放墙 | `13:31:59.328 hideWall key -> show again (offBirthDesktop=1 shellShown=0)` → `13:32:00.101 return_birth(toggle_show) -> back on birth desktop after 2 step(s)` → `shell toggled -> shown` |

截图 `verify_back_wall.png`：按完 Ctrl+Alt+1 后回到桌面 1 的 3D 卡墙（10 张卡 + 十字光标）。跑完复查修饰键：shift/ctrl/alt/win 全部 up，无卡键。

### 13.3 代价与已知边界

1. 一次按键最多阻塞约 1.5s（5 步 × 180ms + 每次 150ms 的注入延时）。桌面只有两三张时实际 2 步就回，体感是「闪一下」。
2. 走的是系统快捷键，不是未公开 COM，Windows 更新不会把它废掉；代价是需要靠视图左右挪动来找桌面，不按 GUID 直达。
3. 跨桌面卡仍然只有定格画面、点了会被系统带去那张桌面 —— 这是 Windows 的硬边界（见第十二节），不是本次遗留缺陷。
4. 出生桌面还没解析出来（`pinned=0`，例如空桌面启动）时 `ReturnToBirthDesktop` 直接返回 false，回落成气泡提示。

### 13.4 复跑命令

```
Stop-Process -Name PaperSpace -Force
& 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe' --build "<repo>\build" --config Release -- -m
Start-Process "<repo>\build\Release\PaperSpace.exe"
"<工作区>\sendkeys.ps1" -Keys "win+ctrl+right"   # 去桌面2
"<工作区>\sendkeys.ps1" -Keys "ctrl+alt+1"       # 应当切回桌面1并亮墙
Get-Content -LiteralPath "<repo>\build\Release\paperspace.log" -Encoding Unicode -Tail 800 | Select-String "return_birth|left birth|shell toggled"
```

---

## 十四、2026-12-31 二次真机排查：找到"回场景反复切"的真正根因（全零 GUID 窗口污染桌面判据）并修复

上一轮（第十三节）只做到"在别的桌面上按 Ctrl+Alt+1 能切回来并亮墙"，但用户实测反馈仍然是"在新桌面试图用快捷键回场景没效果、墙在场景里反复切"。本轮按"先完整走链路、再找剩余缺口、只做最小改动"的顺序把整条链路真机跑了一遍，定位到**一个此前完全没被怀疑过的根因**，已修复、已推送。

### 14.1 完整链路真机走一遍（基线，改之前）

命令与观察手段：真实 SendInput 鼠标点击（新增 `mouse.ps1`，见 14.5 的坑）、`sendkeys.ps1` 发系统组合键、`snap.ps1` 抓全屏 PNG、日志按时间戳切片。

| 步骤 | 操作 | 结果 |
| --- | --- | --- |
| S1 | 启动（`build\Release\PaperSpace.exe`） | 墙正常，16 张卡，`[vdesk] shell birth desktop resolved (try=1) pinned=1`，GUID `62B9F511` |
| S2 | 挂一个靶子：在桌面 2 起 `notepad.exe D:\用户文件\PSLAB-CROSS-2.txt` | 日志 `[window] other virtual desktop (static card) hwnd=…259071E`，跨桌面卡成立 |
| S3 | 准星对准跨桌面卡（`[cam] hover=1 "PSLAB-CROSS-"`），左键点它 | `[click] … -> EnterRayPointer` → 系统切到桌面 2 → 守卫 `[vdesk] user left birth desktop -> hide shell (was shown=1)`，壳收起。**与用户描述的现象一致** |
| S4 | 桌面 2 上按 Ctrl+Alt+1 | `[vdesk] enterScene(hotkey) on another desktop -> switching back` → `return_birth(hotkey) -> back after 3 step(s)` → `shell toggled -> shown`，这一条当时是好的 |
| S5 | 再点一次跨桌面卡，桌面 2 上按 Ctrl+Alt+3 | `return_birth(toggle_show) -> back after 5 step(s)` → `shown` → **0.6 s 后** `[vdesk] user left birth desktop -> hide shell (was shown=1)` → 墙自己消失。**这就是"反复切"** |

S5 是最关键的证据：人已经被送回出生桌面、墙也亮了，可 0.6 秒后守卫又把墙判断成"用户在别的桌面上"收了起来。而且 `return_birth` 的步数在同样场景下会是 2/3/5 三种不同结果 —— 说明"当前在哪张桌面"这个判据本身不稳。

### 14.2 根因：桌面判据的采样被"不属于任何桌面"的窗口污染

`ps::GetCurrentDesktopId()`（`src/desktop_tiler.cpp:187`）没有直接的公开 API 可用，它的做法是：`EnumWindows` 枚举，取**第一个** `IsWindowOnCurrentVirtualDesktop()==TRUE` 的可见窗口，用它的 `GetWindowDesktopId()` 反推当前桌面 GUID。

问题在于有一类窗口会同时报：

- `IsWindowOnCurrentVirtualDesktop() == TRUE`
- `GetWindowDesktopId() == {00000000-0000-0000-0000-000000000000}`（不属于任何虚拟桌面）

典型就是 **WinUI 的弹窗宿主** `Microsoft.UI.Content.PopupWindowSiteBridge` —— 记事本被激活一次之后就会冒出十几二十个（日志里能看到 `[window] menu skip hwnd=… class=Microsoft.UI.Content.PopupWindowSiteBridge owner=…`）。它们排在 `EnumWindows` 的 Z 序顶端，于是判据读到 `00000000` → 与出生桌面 `62B9F511` 不等 → 守卫认为"用户离开了出生桌面"。

实测采样（工作区 `picksample.ps1`，完全复刻 App 的取法：`EnumWindows` 第一个 onCurrent==TRUE 的可见窗口）：

```
=== 在桌面 2（被激活的记事本在最前）===
first sample: 00000000 | hwnd=0xA70B68 Microsoft.UI.Content.PopupWindowSiteBridge
=== 10 次采样中，App 判据读到的桌面 GUID 分布 ===
00000000  x10          ← 10/10 全是全零
```

```
=== 在出生桌面 1（元宝在最前）===
62b9f511  x15          ← 15/15 正常
```

也就是说判据是否正确**取决于此刻谁在 Z 序顶端**：只要被激活过的 WinUI 程序（记事本、WinUI 应用）压在上面，/res 当前桌面就会被读成全零。这解释了全部三个症状：

1. **在出生桌面上把墙收掉**（读成全零 ≠ 出生桌面）→ 墙"亮一下就没"；
2. **`ReturnToBirthDesktop` 逐步校验走空**（切换过程中 Z 序未稳定，读成全零 → 认为没到 → 继续切）→ 步数 3/5 乱跳、甚至"报告成功但其实没到"；
3. **按回场景键像没用**：切换回来的瞬间守卫又读到全零，立刻把刚亮的墙收走，用户的观感就是"按了没反应 / 在场景里反复切"。

### 14.3 改动清单（2 文件，+55/−14，提交 `c6d94ee`）

1. **`src/desktop_tiler.cpp:205-211`（根因）**：`GetCurrentDesktopId()` 跳过全零 GUID 的窗口，只认"真正归属某张桌面"的窗口。读不到就返回 false，守卫按既有设计**保持原状态**（宁可多显示一帧，也不要在用户桌面上闪）。
2. **`src/main.cpp:2330-2362` `ReturnToBirthDesktop`**：已在本桌面时顺手清 `g_offBirthDesktop`；把"先左 3 后右 2"改成**有界双向扫描**（先往上次成功的方向最多 6 步，再反向最多 6 步，`lastGoodDir` 记忆方向），单步读不出桌面不算走错，失败时打印实际读到的 GUID（`birth=%08X cur=%08X`）便于下次定位。
3. **`src/main.cpp:2527-2535` `ReturnTo3DFromActivatedWindow`**（ESC 从真窗口回 3D）：先 `ReturnToBirthDesktop` 再亮壳，切不回来就明说"墙在桌面 1：按 Win+Ctrl+← 切回去，再按 ESC"，不再在别人的桌面上闪一下。
4. **`src/main.cpp:2442-2456` `ToggleHideWall`（Ctrl+Alt+4）**：判据从"猜 `g_manualHideWall`"改成按 **`g_shellShown` 实际可见性**。壳不可见时按这个键 = 把墙叫回来（内部走 `ToggleShell`，会先切回出生桌面）；老写法在这种状态下只置了个标志，屏幕毫无变化，用户判定为"按了没反应"。
5. **`src/main.cpp:6044` 守卫 want 标志**：`g_shellWantShown = g_shellShown || (g_appActive && !g_manualHideWall)`。点了卡去操作真窗口（`g_appActive`）后切回出生桌面，墙应当自动回来；手动 `Ctrl+Alt+4` 收起的不算。

约束遵守：没有引入任何非公开 COM（仍然只用 `IVirtualDesktopManager` 的公开三方法 + `keybd_event` 模拟 `Win+Ctrl+←/→`），没有在产品里加假光标/测试后门，壳仍是全屏真壳 + 真窗口。

### 14.4 修复后真机验收（同一台机器、同一会话，日志原文）

| 用例 | 操作 | 结果 |
| --- | --- | --- |
| T1 点跨桌面卡 → Ctrl+Alt+1 | 点卡（→桌面2，守卫收墙）→ `ctrl+alt+1` | `return_birth(hotkey) -> back after 2 step(s)`→`shown`，之后 5 s 内**没有**再出现 `left birth desktop`，截图 `23-after-hotkey1-5s.png` 墙完好 |
| T2 点跨桌面卡 → Ctrl+Alt+3 | 同上，按 `ctrl+alt+3` | `return_birth(toggle_show) -> back after 2 step(s)` → `shell toggled -> shown`，**无二次收起**（改前此用例必现 0.6 s 后消失） |
| T3 点跨桌面卡 → Ctrl+Alt+4 | 同上，按 `ctrl+alt+4` | 新增行为生效：`[vdesk] hideWall key -> wall not visible, bring it back (offBirthDesktop=1 shown=0)` → `return_birth` 2 步 → `shown`（改前：屏幕毫无反应） |
| T4 点跨桌面卡 → 用户自己 Win+Ctrl+← | 手动切回 | `[vdesk] user back on birth desktop -> restore shell (want=1)` → `shown`，之后不再消失（截图 `29-manual-back-6s.png`） |
| T5 出生桌面 上 Ctrl+Alt+4 两次 | 收起 → 放回 | `hideWall key -> hide shell (was shown=1)`（截图 `30-hidewall-bare.png` 真裸桌面）→ `hideWall key -> wall not visible, bring it back (offBirthDesktop=0 shown=0)` → `shown`（截图 `31-hidewall-back.png`）。老功能没被改坏 |
| T6 退出重开 | WM_CLOSE → 重新 `Start-Process` | 新实例 `[vdesk] shell birth desktop resolved (try=1) pinned=1`，墙正常、16 卡、`hover=1` 命中卡片、相机 `yaw=0 pitch=0` |

`return_birth` 步数从"3/5 乱跳"变成稳定的 2 步（偶尔 4 步），且所有用例在返回后 **3~6 秒内不再出现 `left birth desktop`** —— 这是本次修复最直接的判据。

### 14.5 本轮踩到的两个坑（会误导后面所有人）

1. **PowerShell 进程不是 DPI 感知时，`SetCursorPos(1920,1080)` 实际落在 (2880,1620)**。PaperSpace 的准星输入是 `GetCursorPos` 差值驱动相机（`src/crosshair_input.cpp:39-52`），一次"想点屏幕中心"就变成一次 +960/+540 的巨大鼠标位移，`[cam]` 直接跳到 `yaw=115.1 pitch=-64.7`，画面全黑（不是渲染坏了，是看向虚空）。
   → 所有桌面注入脚本必须在 `SetCursorPos` 之前调用 `SetThreadDpiAwarenessContext(-4)`。已固化到工作区 `mouse.ps1`。
2. **相机被转飞之后没有"回正"键位**（`R` 重置布局未绑定，`V` 只切第一/第三人称）。本轮是靠重启进程把 `yaw/pitch` 复位。如果要做"相机复位"，属于新功能，不在本次最小改动范围内。

### 14.6 遗留问题（明确未做）

1. **跨桌面卡片的活帧**依旧拿不到（`[capture] … other-desktop WGC no frames, fallback to gdi-static`），卡片是定格画面 —— Windows 硬边界（第十二节结论不变）。
2. **点跨桌面卡必然触发系统级桌面切换**，这是 `SetForegroundWindow` 到 cloaked 窗口的系统行为，拦不住（第十三节结论不变）。
3. `ReturnTo3DFromActivatedWindow` 的改动走的是"点卡 → 射线模式 → 被系统带走 → 守卫收墙"这条主链路之外的路径（`ActivateWindow` 分支），本轮没有专门构造同桌面双击入卡来验证它，只做了编译期与代码路径确认。
4. 若某张桌面上**一个"归属某桌面"的可见窗口都没有**（全屏独占、或只剩 WinUI 弹窗宿主），`GetCurrentDesktopId` 会返回 false，守卫按设计保持原状态 —— 这种情况下"离开桌面自动收墙"不会触发，属于已知取舍。

### 14.7 复跑命令（可直接粘）

```powershell
# 0) 先关掉正在跑的实例（否则链接报 LNK1104）
Get-Process PaperSpace -ErrorAction SilentlyContinue | Stop-Process -Force

# 1) 编译
& 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe' --build "<repo>\build" --config Release -- -m

# 2) 起壳
Start-Process "<repo>\build\Release\PaperSpace.exe"; Start-Sleep 5

# 3) 判据是否还会读到全零 GUID（应当不出现 00000000）
"<工作区>\picksample.ps1" -Samples 15 -IntervalMs 200

# 4) 点准星下的跨桌面卡，然后在桌面2上按回场景键
"<工作区>\mouse.ps1" -Action click -X 1920 -Y 1080     # 必须 DPI 感知，见 14.5
Start-Sleep 2
"<工作区>\sendkeys.ps1" -Keys "ctrl+alt+1"

# 5) 验收：应当看到 return_birth 后 shown，且之后不再出现 left birth desktop
Get-Content -LiteralPath "<repo>\build\Release\paperspace.log" -Encoding Unicode -Tail 600 |
  Select-String "return_birth|left birth desktop|shell toggled|hideWall key"
```

结论：用户报的"在场景里点其他桌面窗口 → 到那张桌面 → 按回场景键没效果 / 在场景反复切"，根因是**桌面判据被 WinUI 弹窗宿主（全零 GUID 窗口）污染**，不是守卫策略、也不是快捷键注入。已按最小改动修掉并推送 `c6d94ee`。

