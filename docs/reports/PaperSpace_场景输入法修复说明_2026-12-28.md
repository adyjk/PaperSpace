# PaperSpace 场景射线模式输入法（中英文切换）修复说明

日期：2026-12-28

## 现象

在 3D 场景的射线指针模式里，目标窗口的键盘输入能用，但切换中英文输入法（Shift、Ctrl+Space、Win+Space）异常：状态切不过去、候选窗不跟随，或者切到另一张卡片后输入法状态仍停留在旧窗口。

## 根因

1. 旧版 `RayFocusTarget` 先尝试“不抢前台的 `AttachThreadInput` + `SetFocus`”，只要目标线程焦点等于目标窗口就提前返回，**此时系统前台窗口仍然是 PaperSpace 壳（或上一张卡片的窗口）**。
2. Windows 的输入法上下文、输入语言切换热键、候选窗都依附**前台窗口/前台线程**。仅仅让目标窗口拿到键盘焦点，但前台仍是禁用了输入法上下文的 PaperSpace 壳（`ImmAssociateContext(g_shell, nullptr)`），中英文切换和候选就会异常。
3. 原来射线模式每帧都把壳 `SetWindowPos(HWND_TOPMOST)` 顶到**整条置顶带的最顶**，会压在目标窗口的 IME 候选窗、下拉框等弹出窗口上面，导致候选窗被盖住或闪烁。

## 修改

文件：`src/main.cpp`

1. `RayFocusTarget` 改为让目标窗口成为**真正的前台窗口**：调用 `ForceWindowForeground(hwnd)`（内部先 `SetForegroundWindow`，失败时附着到当前前台线程再抢），然后立刻把壳压回目标窗口上方，壳用 `SWP_NOACTIVATE` 不抢前台。  
   - 切换卡片时 `RayActivateTarget` 也会对新目标执行同样的前台交接。
   - 这样 Shift / Ctrl+Space / Win+Space 等输入法切换由目标窗口原生处理，IME 组合与候选窗跟随目标窗口。
2. 新增 `RayRaiseShell()`：把壳插到**当前射线目标窗口的正上方**（`hWndInsertAfter = g_rayTarget`），而不是 `HWND_TOPMOST` 顶到所有置顶窗口之上。
   - 仍然保证点击后目标窗口盖不住 3D 场景；
   - 不再压住目标程序的输入法候选窗、下拉框等置顶弹窗；
   - 射线循环每帧由 `RayRaiseShell()` 维持相对层级。
3. 射线循环里前台变化的处理也改为先置顶目标、再 `RayRaiseShell()` 放到目标上方。

## 构建

- Release 构建成功：`PaperSpace.exe`（2026-12-28 13:23 重建）
- 已同步复制到仓库 `release/PaperSpace.exe`
- 启动验证：新进程正常启动，主窗口标题 `PaperSpace Shell`

## 备注

- 目标窗口被设为前台后，键盘输入依然由目标窗口原生接收；ESC 仍由全局低级键盘钩子捕获并退出射线模式。
- 输入法候选窗是否可见取决于各输入法实现，如仍有特定输入法候选被遮挡，可进一步检查其窗口类与 `WS_EX_TOPMOST`/owner 关系。
## 补充修正（13:36）

`38c44c0` 里 `RayRaiseShell()` 把 `SetWindowPos` 的 `hWndInsertAfter` 传成了 `g_rayTarget`；Win32 语义是“把窗口放到 after 的下面”，结果把 PaperSpace 壳放到了目标真实窗口下面，导致选中/点击后真实窗口盖到场景上挡视野。

已修正为：查 `GetWindow(g_rayTarget, GW_HWNDPREV)` 得到当前紧挨目标上方的窗口 `aboveTarget`，把壳插到 `aboveTarget` 下面（即目标正上方）；目标已在最顶时用 `HWND_TOPMOST`。同时若壳已经紧挨目标上方则直接跳过 `SetWindowPos`，避免每帧无谓重排。
