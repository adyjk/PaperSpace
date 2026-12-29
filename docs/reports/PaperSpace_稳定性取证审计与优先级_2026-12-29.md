# PaperSpace 稳定性取证审计（只读阶段）— 2026-12-29

> 仓库：`C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace`（main，HEAD `555b5d4`）
> 审计范围：只读代码审计 + 本机日志/事件/WER 取证 + 一个最小复现实验（不改仓库代码）
> 本文只回答一件事：**"运行不稳定"在本机到底以什么形式在发生，哪些是真实在发生的、哪些只是"看着危险"**。
> 修复按优先级逐条另出报告（见 §6 清单）。

---

## 0. 结论摘要（先看这段）

本机 7 天内的硬证据只有两类，两类都不是"显卡崩了"：

| # | 真实现象 | 硬证据 | 影响 |
|---|---|---|---|
| **S1** | **主线程被跨进程窗口调用无限期阻塞 → 程序"未响应"并被 Windows 关掉** | 事件查看器 `AppHangXProcB1 PaperSpace.exe`（2026-12-29 15:14:33），`Waiting on Application Name = javaw.exe`；WER `IsFatal=1` | **最致命**：直接死程序、丢状态 |
| **S2** | **运行期间持续性卡顿：整帧被卡 2 秒以上，且能连续几十秒到几分钟（≈0.3–0.5 fps）** | `paperspace.log` 里 146 条 `[selfcheck] LOOP_STALL`；`build/Release/logs/` 下 148 个 `watchdog_*.log`；其中 **~90 条 phase=present**、~50 条 phase=snapshot | **最影响"用不了"**：启动后几十秒动不了、操作中突然顿住 |

同时被证伪的（README "已知问题"里被当成不稳定主因的项）：

- **没有任何 TDR / 显卡驱动重置**：`System` 日志 14 天内无 4101/4102/4103，也没有 nvlddmkm/amdkmdag 重置记录。
- **没有任何 PaperSpace 崩溃（APPCRASH）**：`Application` 日志 7 天内 PaperSpace 只有 1 条 `Application Hang`（不是 crash），没有 `Application Error`。
- **Present 返回值确实没被处理，但没在失败**：3,329,720 行日志里 `Present failed` / `hr=` 失败行 **0 条**（`Present` 失败只打 8 次，一次都没触发）。
- **WGC 帧池 2 缓冲的 SRV 竞态没有产生任何故障现象**：0 条 `CreateShaderResourceView(frame)` 失败、0 次设备丢失。
- **"抓帧失败 Entry 不重试"是真的，但只有 4 条**：`failed=1` 的条目全是 0×0 的系统小窗（`S`、`T`、`菜单`、`git.exe`），影响面很小。
- **Shutdown UAF 没有发生过**：0 次 `Application Error`，退出路径日志正常（181 条 `[exit]`）。

> 一句话：**"不稳定"= 一次跨进程窗口调用的死锁（S1）+ 长期的整帧阻塞型卡顿（S2）**，不是渲染管线崩溃、不是 WGC 竞态、不是驱动重置。README B 组是从"代码看起来危险"列出来的，日志证明它们当前**不是**主因。

---

## 1. 取证方法与原始数据

### 1.1 运行的可执行文件 = 当前源码构建

| 文件 | 大小 | 时间戳 |
|---|---|---|
| `build\Release\PaperSpace.exe` | 361,472 | 2026-12-28 22:37:05 |
| `release\PaperSpace.exe` | 361,472 | 2026-12-28 22:37:05 |
| `src\main.cpp`（最后一次改代码） | — | 2026-12-28 22:36:31 |
| `src\renderer.cpp` | — | 2026-12-28 21:48:47 |

- WER 报告 `LoadedModule[0] = ...\build\Release\PaperSpace.exe` → **崩/挂的就是 build 目录这一个**，与 `release/` 下的副本字节数、时间戳完全一致（同一份产物）。
- exe 时间戳晚于所有源码时间戳 → **运行的就是当前 HEAD 源码**，不存在"release 包是旧的"这种干扰项。
- `git status`：工作区干净，只有未跟踪的 `cosmic_orb_v3_crop.miora`（素材，按交接单要求不动）。

### 1.2 硬件/驱动（为什么"显卡崩"可以先排除）

- GPU：NVIDIA RTX 5070 Ti（驱动 32.0.16.2147，2026-11-28）+ Intel UHD 770 + 两个虚拟显示器驱动（`USB Mobile Monitor Virtual Display`、`MuMu Virtual Display Adapter`）。
- 桌面：3840×2160 @ 60 Hz。
- `System` 日志 14 天内 **无 TDR（4101/4102/4103）**、无驱动重置、无 `nvlddmkm` 事件。

### 1.3 `paperspace.log`（当前 207,028,542 字节 / 3,329,720 行）

标签分布（全文件精确统计）：

| 标签 | 行数 | 说明 |
|---|---|---|
| `[probe]` | **2,467,901** | 环境探针烘焙日志，**每帧一条**（见 §2.3） |
| `[stats]` | 717,630 | 抓帧统计，每 3 秒一次 × 每个窗口一行 |
| `[cam]` | 73,312 | |
| `[pick]` / `[ray]` | 17,206 / 14,995 | |
| `[capture]` | 6,671 | |
| `[selfcheck]` | 3,591 | 含 146 条 `LOOP_STALL` |

关键结论：**`[probe]` 占了日志 74%**，每帧一次（`renderer.cpp:634`），且 `common.h:63` 每行都 `fflush` 落盘。日志里 **没有时间戳**，这是这次取证最大的障碍（S1 的 15:14 时刻无法和日志行对齐）。→ 列为修复项 P3。

### 1.4 失败类日志（全文件精确统计）

| 模式 | 次数 | 结论 |
|---|---|---|
| `CreateSwapChainForHwnd failed: hr=0x887A0001` | 1 | 启动时偶发失败，程序弹错误框退出；换个进程实例重来就好了（见 §2.4） |
| `failed=1`（抓帧条目永久失败） | 4 | 全是 104×82 级别的系统小窗/popup，且之后永不重试 |
| `failed: hr=`（任何 D3D/抓帧失败） | 1（就是上面那条 swapchain） | Present / SRV / Map 全都没失败过 |
| `Present failed` | 0 | 返回值没处理，但也没触发过 |
| `LOOP_STALL` | 146 | §2.2 |

### 1.5 Windows 事件 / WER（S1 的硬证据）

`Application` 日志 7 天内与 PaperSpace 相关的只有 1 条：

```
TimeCreated : 2026/12/29 15:14:33
Id          : 1002   ProviderName : Application Hang
消息        : 程序 PaperSpace.exe 版本 0.0.0.0 停止与 Windows 交互并已关闭。
```

对应 WER 归档 `AppHang_PaperSpace.exe_..._4ab7d22d-c612-402a-b42a-46bc76e5a24c\Report.wer`：

```
EventType   = AppHangXProcB1          （跨进程挂起）
Hang Type   = 134217760
Sig[3] Hang Signature              = ca3e
Sig[5] Waiting on Application Name = javaw.exe      ← 卡在等 Minecraft 的 Java 进程
Sig[6] Waiting on Application Version = 21.0.12.0
IsFatal     = 1
TargetAppVer= 2026//12//28:14:37:05!0!PaperSpace.exe
UI[3]       = PaperSpace.exe 未响应
```

同一天 15:15:51 另有一条 `javaw.exe` 自己的 `AppHangB1`（WER 存储段 1507163615429627405）。**顺序是：Minecraft(javaw) 先卡 → PaperSpace 卡在等它 → 被 Windows 关掉。**
同一时刻 `paperspace.log` 里 Minecraft 卡片是活的（`hwnd=0000000000310BC4 "Minecraft* 1.21.1" frames=489`）。

---

## 2. 四类实际问题的证据链

### 2.1 S1：跨进程窗口调用把主线程无限期挂住（AppHang 根因）

**代码侧**：PaperSpace 大量对"别的进程的窗口"做**同步** z 序操作（`SetWindowPos` / `BringWindowToTop` / `ShowWindow`），这些 API 会给目标窗口所在线程发 `WM_WINDOWPOSCHANGING` 等消息并**等它处理完**：

| 位置 | 调用 | 目标窗口 |
|---|---|---|
| `main.cpp:1066` | `BringWindowToTop(hwnd)` | **别的进程**（`ForceWindowForeground`） |
| `main.cpp:1284` | `SetWindowPos(hwnd, HWND_TOPMOST, …)` | **别的进程**（`RayActivateTarget`，指针模式下射线扫到另一张卡就调） |
| `main.cpp:1113` / `973` / `955` | `SetWindowPos(hwnd, …)` | **别的进程**（恢复/切换目标置顶） |
| `main.cpp:664` / `689` / `717` | `SetWindowPos(h, …)` | **别的进程**（`RestoreAllTrackedTopmost` / 崩溃恢复 / `FixStrayTopmost`） |
| `main.cpp:892` / `1374` | `ShowWindow(hwnd, SW_RESTORE)` | **别的进程**（最小化窗口恢复） |

**实验（本机实测，最小复现）**：写了一个"假死窗口"进程（建窗口后不泵消息，等价于 Minecraft 加载/GC 卡住的 UI 线程），再用探测程序逐个调用 PaperSpace 用到的 API，每次调用跑在独立线程、3 秒超时：

| API（对一个"不泵消息"的目标窗口） | 最坏耗时 |
|---|---|
| `GetWindowTextLengthW` / `GetWindowTextW` | 0.0 ms（安全） |
| `DwmGetWindowAttribute(FRAME_BOUNDS / CLOAKED)` | 0.0 ms（安全） |
| `IsWindowVisible` + `GetWindowLongPtr` | 0.0 ms（安全） |
| `SendMessageTimeout(WM_NULL, SMTO_ABORTIFHUNG, 50ms)` | 56–65 ms（**可作为"目标是否卡住"的探测器**：健康窗口 <1 ms，卡住窗口≈超时值） |
| **`SetWindowPos(…, 同步)`** | **BLOCKED >3000 ms（永不返回）** |
| **`BringWindowToTop`** | **BLOCKED >3000 ms（永不返回）** |
| `SetWindowPos(…, 加 SWP_ASYNCWINDOWPOS)` | **0.1–1.8 ms** |
| `AttachThreadInput` / `SetFocus` / `SetForegroundWindow` | 0.1–1.0 ms（**安全**） |

> 注：实验里"对照组"窗口的 owner 线程当时正忙（没泵消息），所以它同样被阻塞——这反过来正好证明机制：**只要目标线程不泵消息，同步 `SetWindowPos` 就是无限期等待**，与"对方是否被判 hung"无关。

**这解释了 15:14 的 AppHang 全部门签名**：`AppHangXProcB1` + `Waiting on javaw.exe` + `IsFatal`。也纠正了我最初的猜测：不是 `AttachThreadInput`（实测 1 ms 返回），凶手是同步 z 序 API。

**触发场景**（都能对上用户操作）：指针模式下射线移到 Minecraft 卡片 → `RayActivateTarget` → 同步置顶 + `BringWindowToTop`；或按 ESC 退出指针模式 → `RestoreAllTrackedTopmost` 逐个恢复；或启动时 `FixStrayTopmost` 扫全部置顶窗口。

### 2.2 S2：整帧级卡顿（146 次 LOOP_STALL，~90 次在 Present 阶段）

`paperspace.log` 里 146 条 `[selfcheck] LOOP_STALL`，`build\Release\logs\` 下 148 个 `watchdog_*.log` 落盘（看门狗 2 秒阈值）。按阶段分类：

| phase | 条数（约） | 典型形态 |
|---|---|---|
| `present` | ~90 | **启动后连续帧**：`frame=10,11,12,…,53` 每帧一条，连续 30–90 秒 |
| `snapshot` | ~50 | 使用中的零散卡顿（12-29 白天 12:04 / 12:41 / 15:04 / 16:23 / 17:27…） |
| `input` | 2 | `enter/exit 指针模式`附近 |
| `render` | 1 | |

`watchdog_*.log` 的分组统计（文件名即发生时刻）：

- `20261228_114548 → 114847`：frame 11→31，**连续 30 秒 0.3–0.5 fps**
- `20261228_132357 → 132603`：frame 11→53，**连续 88 秒 0.3–0.5 fps**
- `20261228_135947 → 140050`：frame 11→32，连续 60 秒
- `20261228_205747 → 205806`：frame 101780→101786（**非启动阶段**也会出现）
- `20261229_162303 → 162700`：frame 241605→252601，使用中反复卡

`elapsed_ms` 只有 2015–2250，是因为看门狗 250 ms 轮询、一检测到就落盘，**这个数字是检测延迟，不是卡顿时长**；真实时长由"3 秒一个 dump 连续出现几十次"推出（每个 dump 对应一次 >2 s 的整帧）。

`recent_logs` 显示卡顿瞬间最近 12 行**几乎全是 `[probe]`**（因为每帧一条），说明卡在渲染/呈现阶段，而不是网络或输入。

**目前能确定的程度**：卡顿发生在 `EndFrame()` 的 `Present(1,0)`（vsync 阻塞）里，启动阶段最重、之后间歇性复发；**具体是 DWM 合成被别家 4K 全屏窗口拖住、还是 19 路 WGC + 每帧 342 次 Map/Discard + 每帧环境探针烘焙把 GPU/CPU 喂满**，需要用分级计时器实测（§5 的第一步），不能凭代码猜。已确认的**放大器**：

- `main.cpp:3516` 每帧 `SetProbeCards()` → `renderer.cpp:566` 把 `lastProbeBake_=0` → `SetSceneLight()` 里**每帧重新烘焙 64×64×6 环境探针**（`renderer.cpp:569-636`）：每帧 24,576 像素 × ~19 张卡的 CPU 循环 + `powf` + 6 次 `UpdateSubresource` + 1 行日志落盘。日志里 **2,467,901 条 `[probe]` 就是它的计数**，注释却写着"~1 Hz 烘焙"（`renderer.cpp:526`）——**实现和设计意图已经不一致**。

### 2.3 S2 的放大器：日志本身

- 207 MB / 333 万行 / 74% 是每帧的 `[probe]`；
- `common.h:33-65`：**每行** `fputws` + `fflush`（真正的落盘），主线程每帧至少一次同步磁盘 I/O；
- **日志无时间戳** → 出事（15:14）时无法和日志对齐，取证成本极高。

### 2.4 启动偶发失败：`CreateSwapChainForHwnd hr=0x887A0001`（DXGI_ERROR_INVALID_CALL）

- 日志上下文：上一进程停止 → `CreateSwapChainForHwnd failed` → **没有后续日志**（`main.cpp:2625` 直接 `MessageBox` + `return 2`）→ 下一次 `Renderer ready` 是新进程。
- 代码里**没有重试**（`renderer.cpp:461-465`）。3,329,720 行里 1 次，属于低频但"直接起不来"的失败。修复成本极低（重试 + 短延迟），列为 P4。

### 2.5 README B 组逐条核对（"危险"≠"正在崩"）

| README B 组条目 | 日志/事件证据 | 结论 |
|---|---|---|
| 每 quad 一次 Map/Discard ≈342 次/帧 | 无直接计数日志；无失败 | **性能隐患，暂不认定为不稳定主因**（P5，需先有帧耗时数据） |
| WGC 帧池 2 缓冲 + 回调线程建 SRV 竞态 | `CreateShaderResourceView(frame)` 失败 **0 次**；无设备丢失 | 未发生；理论后果是画面撕裂，不是崩溃（P6 观察项） |
| 不处理 Present 返回值 / DEVICE_REMOVED | `Present failed` **0 次** | 未发生；但"真出问题时程序不会自己恢复"，属防御性修复（P4） |
| 抓帧失败 Entry 不重试 | `failed=1` **4 条**（全是 0×0 系统小窗） | 真存在、影响小（P7） |
| Shutdown 释放顺序 UAF | `Application Error` **0 次** | 未发生（P8 观察项） |

---

## 3. 优先级清单（按"最影响稳定 + 最影响用不了"排序）

| 优先级 | 问题 | 证据强度 | 改动文件 | 现在能不能动 |
|---|---|---|---|---|
| **P0** | S1 跨进程同步 z 序调用 → AppHang（死程序） | 事件查看器 + WER + 复现实验 | `src/main.cpp` | **等授权**（与截屏 bug 并行改动同文件） |
| **P1** | S2 每帧环境探针烘焙 + 每帧日志落盘（卡顿放大器） | 日志计数 2.47M 条、代码路径明确 | `src/renderer.cpp`、`src/common.h`（`main.cpp:3516` 不动也能修） | 可以动 |
| **P2** | 分级计时器：把"present 2 s"拆成 snapshot/渲染/呈现三段并落日志 | 现在只能定位到阶段，定位不到具体调用 | `src/renderer.cpp`(+`main.cpp` 一处打点) | 先做 renderer 侧，打点等授权 |
| **P3** | 日志无时间戳 + 无上限（207 MB） | 直接观察 | `src/common.h` | 可以动 |
| **P4** | 启动 swapchain 偶发失败不重试；Present 返回失败/设备丢失不处理 | 1 次启动失败 + 代码缺失 | `src/renderer.cpp` | 可以动 |
| **P5** | 每 quad 一次 Map/Discard（342 次/帧） | 代码 + 需实测 | `src/renderer.cpp` | 可以动（但先要 P2 数据） |
| **P6** | WGC 2 缓冲 SRV 竞态 | 无故障证据 | `src/capture_pool.cpp` | 观察项，最后做 |
| **P7** | 抓帧失败 Entry 不重试 | 4 条 | `src/capture_pool.cpp` | 可以动 |
| **P8** | Shutdown 顺序 UAF | 无故障证据 | `src/main.cpp` | 等授权 |

**并行约束**：P0/P2 的打点、P8 都要改 `src/main.cpp`（和"场景里截屏截到桌面"那条改动同文件），按交接要求**先不动**；其余 `renderer.cpp` / `common.h` / `capture_pool.cpp` 可以先落。

---

## 4. 真机验证计划（每条修复前后都要落数据）

1. **P1 验证**：同一台机器、同一个 exe 目录，改动前后各跑一次 ~60 秒；对比
   - `paperspace.log` 每秒行数（目标：从 ~140 行/秒降到 <5 行/秒的常态）；
   - `[probe]` 行数（目标：从"每帧 1 条"降到 ≤1 条/秒）；
   - 新增的 `[perf]` 行里的 `frame_avg/max ms`、`present_avg/max ms`。
2. **P0 验证**（拿到授权后）：
   - 用 `hangwin.exe`（假死窗口，窗口标题 `PS_HANG_TARGET`）当目标，在指针模式下把射线移到它的卡片上 → 改前：PaperSpace 变成"未响应"（事件查看器可复现 `AppHangXProcB1`）；改后：PaperSpace 继续跑，日志出现 `[topmost] skip hung target=...`。
   - 再对 Minecraft 卡片做一次同样操作（真实场景）。
3. **S2 验证**：修复 P1/P2 后连续运行 30 分钟，`logs/` 下新增 `watchdog_*.log` 数量应为 0；如果仍有，`[perf]` 行会直接指出卡在哪一段。

---

## 5. 本次新增的测试资产（不在仓库里）

- `C:\Users\Administrator\Documents\Trae-CN\temp_20261229_05\hangprobe\hangwin.cpp`：假死窗口（建窗口后不泵消息）。
- `...\hangprobe\hangprobe.cpp`：逐 API 计时探测（每次调用独立线程 + 3 s 超时，避免自己被挂住）。
- 实测输出：`...\hangprobe\probe_out2.txt`（§2.1 的表就来自它）。

---

## 6. 待办（下一步）

1. 落地 P1 / P3 / P4 / P7（不碰 `main.cpp`、`user_settings.*`），每条一份 md 报告 + 真机前后数据。
2. 向授权方确认后，落地 P0（跨进程 z 序调用改 `SWP_ASYNCWINDOWPOS` + 假死探测跳过）与 P2 的 `main.cpp` 打点。
3. P5/P6/P8 只有在前两项做完、`[perf]` 有数据后才决定是否动。
