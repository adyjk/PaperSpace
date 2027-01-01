# 触控串流适配（touch_mode，第一阶段）

面向「PC 用 Sunshine + Moonlight 串到 Android 手机，用手指操作 PaperSpace 3D 卡片墙」的第一阶段输入适配。
本阶段只改射线指针模式（RayPointer）的输入来源与退出方式，不改渲染、抓帧、相机手感、卡片布局，也不做 HUD/设置页/虚拟摇杆。

## 原理与前提

Moonlight 官方 Android 端把触摸翻译成**单个鼠标指针**：

- 触控板式相对移动 → Windows `SendInput` 相对鼠标移动；
- 点击 → 左键/右键（按住即拖拽）；
- 滚动 → 滚轮。

这些注入事件在 Windows 上走用户态注入路径，**不保证进入 `WM_INPUT`（RawInput）**。原实现里射线虚拟光标只吃 `WM_INPUT` 累加的 `g_rawDx/g_rawDy`，所以串流时射线不会动。本阶段改成：

```
每帧射线位移 = RawInput 物理鼠标位移 + WH_MOUSE_LL 里捕获的注入相对位移
```

注入位移由射线模式本来就已安装的低层鼠标钩子 `RayMouseProc` 读取：对带 `LLMHF_INJECTED`（或 `LLMHF_LOWER_IL_INJECTED`）的 `WM_MOUSEMOVE`，用 `MSLLHOOKSTRUCT.pt` 相对「上次已知光标位置」求差，累加进独立的 `g_touchDx/g_touchDy`，帧循环再与 RawInput 合并。

### 为什么不会形成反馈环

射线模式每帧都会用 `SetCursorPos` 把系统光标钉到卡片上的目标坐标，这本身会让 `pt` 跳变。去重规则：

- 非注入事件（真实鼠标、本程序 `SetCursorPos`、系统产生的移动）**只更新基线 `pt`，绝不产生位移**；真实鼠标位移仍只走 RawInput。
- 每次 `SetCursorPos` 钉住光标后调用 `TouchNotePinnedCursor()`，以实际落点重置基线。
- 每个注入事件处理完后也把基线更新到该事件的 `pt`。

所以「钉光标造成的位置跳变」不会进入注入增量，注入增量只等于串流端发来的相对移动。

## 开启方式

当前**没有设置页入口**，只能手改配置后重启：

1. 打开 `%LOCALAPPDATA%\PaperSpace\settings.ini`（`--profile=dev` 时是 `settings_dev.ini`）。
2. 在 `[control]` 节加一行（或改为）：

   ```ini
   [control]
   touch_mode=1
   ```

3. 重启 PaperSpace。启动日志里会出现 `[settings] loaded ... touchMode=1 ...`。
4. 关闭：把 `touch_mode` 改为 `0`（或删掉该行，默认即 0）后重启。`0` 时本阶段所有新逻辑都不生效，行为与改动前一致。

该值也由 `SaveUserSettings` 写回；在设置页点「恢复默认设置」会把它重置为 0。

## touch_mode=1 时的行为

只在 **RayPointer 模式**内生效（进入射线前场景模式仍用原来的 `CrosshairInput`，不改）：

| 项目 | 行为 |
| --- | --- |
| 注入鼠标移动 | 钩子增量累加，帧循环与 RawInput 相加后移动 `g_rayTargetX/Y`，后续仍走原来的 Pick / UV→客户区坐标链路 |
| 注入按键/滚轮（虚拟光标在卡片上） | 原样放行，落在每帧钉住的坐标上，由目标窗口原生处理 |
| 注入左键（虚拟光标不在卡片上） | 置 `g_rayEsc` 退出射线，等价 ESC；这次 down 与配对的 up 都被吞掉，避免漏给上一次钉住的目标窗口造成误点 |
| 真实鼠标左键在空白处 | 保持原行为：只被吞掉，不退出射线 |
| `ClipCursor(&wr)` | 触控模式下不再调用，避免相对移动被窗口矩形夹住导致射线到边就停；`ClipCursor(nullptr)` 的清理路径（退出/切目标/弹层）全部保留 |
| 每帧钉光标 | 保留。触控模式钉完后额外以实际落点重置注入增量基线 |
| 退出射线 | 仍恢复目标窗口层级、系统光标、钩子、RawInput，并 `ClipCursor(nullptr)` |

注意：本阶段只去掉了**窗口级**裁剪，系统光标仍受屏幕边界约束；屏幕边缘的注入相对位移仍可能被系统夹住。射线虚拟光标用 3D 场景空间坐标，不直接等于屏幕坐标，但增量来自真实光标 `pt`，所以贴屏幕边时的手感需真机确认。

## 日志（方便真机排查）

全部写入 exe 同目录的 `paperspace.log`，以 `[touch]` 开头，均限频或按事件记录：

- `[touch] injected move flags=0x.. pt=(x,y) mouseData=0x.. d=(dx,dy) accum=(..) n=.. baseValid=..`
  注入移动采样，最多约 5 条/秒；`accum`/`n` 是上次日志以来的累计与事件数。
- `[touch] injected button wp=0x.... flags=.. pt=(x,y) mouseData=0x.. onCard=..`
  每次注入按键/滚轮一条。
- `[touch] ray move src=injected-hook|rawin|rawin+injected raw=(..) injected=(..) dx=(..) skipped=.. target=(..)`
  每帧位移来源汇总，最多约 4 条/秒；`skipped` 是两次日志之间被折叠的帧数。
- `[touch] injected LMB on blank -> exit ray (pt=(x,y), onCard=0, down+up swallowed)`：空白注入左键退出。
- `[touch] injected LMB down (native -> hwnd popup=.. onCard=..)` / `[touch] injected LMB up`：卡片上的注入左键。
- 真实鼠标仍是原来的 `[ray] physical LMB down ...` 日志，不会与注入点击混淆。

## 命令行自测

```powershell
# 在构建产物目录执行；测试会短暂移动系统光标，结束后尽量恢复原位置
.\PaperSpace.exe --touch-selftest
$LASTEXITCODE   # 0 = 全部通过；1 = 至少一项失败
```

`--touch-selftest` 在 `wWinMain` 最前面分流：**不创建壳、不读设置、不占单实例互斥体、不注册热键**，跑完即退出；结果写入 exe 同目录 `paperspace.log`。它分两段：

1. `selftest inject`：安装真实使用的 `RayMouseProc` 低层钩子，用 `SendInput` 注入若干相对移动；中途用 `SetCursorPos` 模拟一帧钉光标并调用 `TouchNotePinnedCursor()`。期望钩子看到 `LLMHF_INJECTED` 事件、`g_touchDx/g_touchDy` 恰好等于注入总量（不含钉光标跳变）。
2. `selftest logic`：直接以合成的 `MSLLHOOKSTRUCT` 调用 `RayMouseProc`，确定性验证：注入 pt 增量累加、钉光标基线跳变不计入、非注入大跳变不计入、空白注入左键置退出且吞掉 down/up、真实鼠标空白左键仍只吞不退出。

### 本机实际结果（2027-01-01，受限构建会话）

- Release 构建通过，无新增警告。
- `--touch-selftest` 退出码 1：`inject FAIL`，`logic PASS`。
- `inject FAIL` 的原因经独立 PowerShell 复核：该构建 shell 所在会话中 `SetCursorPos` 直接返回 `False`，`SendInput` 返回 1 但系统光标完全不动（`hookCalls=0 injectedEvents=0`，A/B 两次光标坐标相同），即**该会话无法向交互桌面注入输入**，不是增量逻辑失败。正常登录桌面上的真实注入测试**尚未由作者验证**。

在正常交互桌面（未锁屏、无安全软件拦截）上运行自测，期望看到 `inject PASS` 与 `logic PASS`、退出码 0。若 `centerOk=0` 或 `hookCalls=0` 且光标未动，先换到真实控制台会话再试。

## 真机（Moonlight/Sunshine）手工验证步骤

1. PC 登录桌面并启动 PaperSpace；确认 `settings.ini` 里 `[control] touch_mode=1`，日志 loaded 行显示 `touchMode=1`。
2. PC 启动 Sunshine，手机 Moonlight 连接；在手机上应能看到 PaperSpace 3D 卡片墙。
3. 场景模式：手指滑动，确认能转头（原 `CrosshairInput` 的 `ClipCursor` + 中心钉光标路径应照常工作）。
4. 轻点一张卡片进入射线模式；查看日志是否有 `[ray] enter target=...` 和后续 `[touch] injected move ...`。
5. 手指滑动：确认射线虚拟光标跟随移动，能扫过不同卡片；日志 `[touch] ray move src=injected-hook ...` 的 `target` 在变化。若 `src` 只有 `rawin` 或完全没有 `[touch] injected move`，则 Sunshine 的注入没有到达 `WH_MOUSE_LL`（或触摸模式未生效），需回传日志。
6. 在卡片上轻点：确认点击落在卡片对应位置（目标窗口收到点击）；日志出现 `[touch] injected LMB down (native -> ...)`。验证右键/滚轮（如果 Moonlight 映射可用）。
7. 滑到空白墙面轻点：确认退出射线回 3D 场景；日志出现 `[touch] injected LMB on blank -> exit ray ...`，且旧目标窗口没有被这次点击误触发。
8. 用真实鼠标重复一遍：空白处点击应仍只被吞掉、不退出；射线移动和点击正常。
9. 检查退出后真实系统光标已恢复、剪贴板/输入法/弹层（菜单）等没有残留异常。

## 已验证 / 未验证

**已验证（本机）**

- CMake + MSVC Release 编译通过（VS 18 Build Tools / MSVC 19.52 / Windows SDK 10.0.26100）。
- `--touch-selftest` 的 `logic` 阶段 PASS：注入增量累加、钉光标/非注入基线去重、空白注入左键退出、真实鼠标空白左键不退出。
- `touch_mode=0` 时钩子不进入新分支，代码路径与原来一致（静态核对）；配置默认值 0 并随设置读写。

**未验证（需真机或正常桌面）**

- Sunshine/Moonlight 注入的相对移动是否到达 `WH_MOUSE_LL` 并带 `LLMHF_INJECTED`（这是整个方案的关键前提）。
- 注入的左键/右键/滚轮是否准确落在每帧 `SetCursorPos` 钉住的目标窗口客户区坐标上，以及拖拽是否连贯。
- 空白返回是否会在真实卡片上误触发（尤其移动后同帧内点击时 `g_rayOnCard` 还是上一帧结果）。
- 屏幕边缘、多显示器、不同 DPI 下 `pt` 增量与射线手感的对应关系；Windows 指针速度/加速度对注入增量的影响。
- 目标窗口为管理员权限/更高完整性级别时，低层钩子与注入点击是否被 UIPI 拦截。
- 目标程序若额外使用 RawInput 或游戏式鼠标捕获，注入点击/Drag 是否仍被接受。
- 打开右键菜单/弹层（popup）时的注入移动与点击行为。
- 设置页保存/恢复默认会把 `touch_mode` 写回 0 的交互体验（本阶段没有 UI 入口）。

## 回退

- 运行期回退：`touch_mode=0` 后重启。
- 代码回退：本阶段改动集中在 `src/main.cpp`（射线输入相关函数与帧循环）、`src/user_settings.h/.cpp`（`touchMode` 字段与读写）和本文件，可直接 revert 对应提交/补丁，不影响其他模块。
