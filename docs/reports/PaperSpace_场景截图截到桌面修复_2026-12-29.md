# PaperSpace「场景里截屏又截到桌面」修复报告（2026-12-29）

> 仓库：`C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace`（`main`，基线 `555b5d4`）
> 交接单依据：`docs/HANDOVER_2026-12-29.md` §3（截图 bug）
> 结论：bug 已复现并定位 = **射线指针模式下按截图键会走 `screenshot_mode=0`（旧语义「全屏桌面」）**；已改为「场景里按截图键默认截 PaperSpace 场景画面，全屏桌面/目标窗口必须显式选」，并真机跑完三种模式 × 场景/指针两态。

---

## 1. 现象与用户反馈

用户原话：*"场景里截屏又截到桌面了"*。

截图目录 `C:\Users\Administrator\Pictures\PaperSpace\` 里同时有桌面图与场景图：

| 文件 | 时间 | 内容 |
|---|---|---|
| `desktop_20261229_143654_384.png` | 12-29 14:36:54 | 真实桌面（豆包窗口墙 + 任务栏），非 3D 场景 |
| `desktop_20261229_171838_650.png` | 12-29 17:18:38 | 真实桌面（浏览器/豆包/资源管理器），非 3D 场景 |
| `scene_20261229_143725_372.png` / `scene_20261229_171907_787.png` 等 | 相邻 30 秒内 | 正常 PaperSpace 场景画面 |

两张 `desktop_*` 的 30 秒内都紧跟着一张 `scene_*`，说明是用户先截到桌面、再切回 3D 重截了一次。

## 2. 先复现（没有把交接单的推断当定论）

### 2.1 历史日志回溯（`build/Release/paperspace.log`，206 MB，行号为该文件行号）

`[shot]` 落盘行没有时间戳以外的上下文，改为对齐同文件里的 `MODE_SWITCH` / `[ray]` 行：

- 行 2685315 `[shot] ...desktop_20261229_143654_384.png`
  - 行 2682510 `MODE_SWITCH{from=3D, to=ray_pointer, reason=enter_ray_pointer, seq=14}`（目标 TapTapAi）
  - 中间只有 `[ray] hit/physical LMB`，直到 2685475 才换目标 → **截图时处于射线指针模式**
- 行 3288170 `[shot] ...desktop_20261229_171838_650.png`
  - 行 3287303 `MODE_SWITCH{from=3D, to=ray_pointer, ...}`（目标 Minecraft）
  - 行 3288292 才 `to=3D, reason=esc_from_ray_pointer` → **截图时处于射线指针模式**

`[settings] loaded ... shotMode=0`（当日每次启动都是 0），即旧语义的「全屏桌面」。

### 2.2 真机复现（用改动前的 `build/Release/PaperSpace.exe`，HEAD `555b5d4`）

脚本化真实输入：启动 exe → 在 3D 场景按 `Alt+R` → 单击卡片进射线指针模式 → 再按 `Alt+R`。

| 步骤 | 期望 | 实测文件 | 日志 |
|---|---|---|---|
| 3D 场景 + Alt+R | 场景图 | `scene_20261229_175451_881.png` | `[shot] ...scene_...` |
| 射线指针模式（目标 Steam）+ Alt+R | 场景图 | **`desktop_20261229_175455_123.png`** | `MODE_SWITCH{from=3D, to=ray_pointer, ...}` 之后紧跟 `[shot] ...desktop_...` |

打开两张样本确认内容：`scene_*` 是 3D 卡片墙；`desktop_*` 是真实的 Steam + 桌面（不含 3D 壳）。

**触发条件确认**：`InputMode::RayPointer` + 截图键 `Alt+R` + `settings.ini` 的 `screenshot_mode=0`。与交接单推断一致，且不是 `Alt+R`/`R` 键位共用的误判。

## 3. 根因

`src/main.cpp`（旧代码 L2882–2908）：

```cpp
if (g_mode == InputMode::Scene) {
    wantSceneShot = true;              // 3D 场景固定截场景
} else {                               // ← 射线指针模式落到这里
    const int mode = g_settings.screenshotMode;
    if (mode == 2) { ...目标窗口... }
    else if (mode == 1) wantSceneShot = true;
    else wantFullShot = true;          // mode==0 → 全屏桌面（默认值！）
}
```

旧语义 `screenshot_mode=0 = 全屏桌面` 且是默认值 → 用户在「场景里（指针模式/进卡操作）」按截图键，拿到的是一张纯桌面图（`CapturePrimaryMonitorBgra` → `desktop_*.png`），而不是他们看到的 PaperSpace 画面。

## 4. 改动

方向按交接单 3.3 方案 2：**场景里按截图键总是得到 PaperSpace 场景画面；全屏桌面/目标窗口只在设置里显式选**。

1. `src/user_settings.h` —— 重写 `screenshotMode` 语义与注释：
   - `0` = 场景画面（**默认**）
   - `1` = 场景画面（旧版取值，读取时归一化为 `0`）
   - `2` = 目标窗口（仅射线指针模式且有聚焦目标，否则退回场景画面）
   - `3` = 全屏桌面（旧版的 `0`，必须显式选择）
2. `src/user_settings.cpp`
   - 读取：`1 → 0`（旧值兼容），范围夹到 `0..3`。
   - 保存：写 `0` / `2` / `3`。老 ini 里的 `0` 保持 `0`，但语义变成「场景画面」——这正是本次要修的默认行为。
3. `src/main.cpp`
   - 删掉「3D 场景固定截场景、其它模式才看设置」的分叉，场景与指针模式统一按设置走；默认 `0` 就是场景画面，`3` 才截全屏桌面，`2` 无射线目标时打日志并退回场景。
   - 设置页「操作模式截图」行改为「截图键截什么」，按钮顺序改为 `场景画面 / 全屏桌面 / 目标窗口`（值 `0/3/2`），高亮判断改用实际值，toast 文案同步。
4. `README.md` —— 操作表补截图键行，并加一段说明三种前缀、输出目录与 `screenshot_mode` 数值含义。

`Alt+R` 与 `reset_layout_key=R` 共用主键的检查：整个真机测试过程中（12-29 全部运行）日志里没有任何 `[scene] layout reset`，`Alt+R` 只产生截图；现有边沿判定要求 `R` 按下瞬间修饰键精确为 0，正常「先放 R 再放 Alt」不会误触发重置，因此本次不动键位逻辑。

## 5. 改动后真机验证（新构建 `build/Release/PaperSpace.exe`）

矩阵：三种截图模式 × （3D 场景 / 射线指针模式），每格按一次 `Alt+R`，核对文件名、分辨率和图像内容。

| `screenshot_mode` | 3D 场景内 | 射线指针模式内 | 判定 |
|---|---|---|---|
| `0` 场景画面 | `scene_20261229_182242_666.png`（卡片墙） | `scene_20261229_182249_766.png`（卡片墙 + 场景画面） | ✅ |
| `3` 全屏桌面 | `desktop_20261229_182918_473.png`（真实桌面） | `desktop_20261229_182914_558.png`（真实桌面，含 QQ/浏览器，无 3D 壳） | ✅ |
| `2` 目标窗口 | `scene_20261229_183211_621.png`（日志 `screenshot mode=target_window without ray target -> fallback scene`） | `window_整理work进度报告并推送至Git我的世界项目 - 豆包_20261229_183215_279.png`（3138×1905，目标窗口原始分辨率） | ✅ |

另外验证旧值兼容：把 ini 写成 `screenshot_mode=1` 启动，日志 `[settings] loaded ... shotMode=0` → 归一化为场景画面 ✅。

样本目录：`C:\Users\Administrator\Pictures\PaperSpace\`（上表全部文件均在其中）。
测试结束后 `settings.ini` 已恢复为 `screenshot_mode=0`。

## 6. 行为差异（升级提示）

- 以前：`screenshot_mode=0`（默认）= 全屏桌面，场景里按截图键会截到桌面（本次 bug）。
- 现在：默认截 PaperSpace 场景画面；要真实桌面请在设置页选「全屏桌面」（ini 值 `3`）。
- 以前 3D 场景内忽略该设置、固定截场景；现在设置对两种模式一致生效——显式选了「全屏桌面」时，3D 场景里按截图键也会得到桌面图（这是用户显式选择的结果）。
- 旧 ini 里的 `1` 自动归一化为 `0`（都是场景画面），无需手动改。

## 7. 过程中发现的旁支问题（本次未改）

- `[click] ... -> EnterRayPointer` 日志在卡片不可抓帧（`!capturable`，如提权 PowerShell 窗口）时也会打印，随后实际走 `ActivateWindow`（日志 `MODE_SWITCH{from=3D, to=desktop_active, reason=activate_real_window}`）。即日志与真实分支不一致，排查时容易误判；这也是自动化点击进指针模式时不稳定的原因。
- 自动化脚本合成按键偶尔会额外触发一次 `[view] -> third-person`（`toggle_view_key=B`），属测试干扰，不是本次改动引入；已把 `settings.ini` 的 `first_person` 恢复为交接单记录的 `1`。

## 8. 复现/验证用脚本（草稿，未入库）

`%TEMP%\ps_repro_shot.ps1`（改动前复现）、`%TEMP%\ps_verify_shot6.ps1`（改动后三模式验证）。

## 9. 关于工作区里其它未提交改动

验证用的构建（`cmake --build build --config Release`）是在当前工作区状态上编译的，工作区里还存在**另一条并行会话**留下的未提交改动（`src/common.h` 日志行首时间戳 + 日志超 64 MB 滚动、`src/capture_pool.cpp` 抓帧失败 5 s 冷却重试、`src/renderer.cpp/.h` Present 计时/DEVICE_LOST/探针去重、`src/renderer.cpp` 交换链创建重试）。这些改动与截图范围选择无关（不改 `screenshot_mode` 分支、不改 `CaptureBackBuffer` / `CapturePrimaryMonitorBgra` 的语义），但确实包含在本次验证的 exe 里。

本次提交只包含截图修复相关的 5 个文件（`src/main.cpp`、`src/user_settings.cpp`、`src/user_settings.h`、`README.md`、本报告），上述并行改动和未跟踪的 `cosmic_orb_v3_crop.miora` 未纳入提交。

