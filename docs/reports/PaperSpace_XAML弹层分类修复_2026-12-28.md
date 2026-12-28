# PaperSpace 弹窗渲染层：Win11 XAML 弹层分类修复

记录时间：2026-12-28  
仓库：`adyjk/PaperSpace`（本地 `C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace`）  
基线提交：`67cd724`（`docs: add popup rendering layer diagnostic baseline and fix plan`）  
改动文件：**`src/window_watcher.cpp`**（仅此一个文件，+65 / −12）  
构建：`cmake --build build --config Release` → `build/Release/PaperSpace.exe`（351744 字节，19:47）  
前序文档：`PaperSpace_弹窗渲染层诊断基线与改造计划_2026-12-28.md`

---

## 一、问题

诊断基线记录的第一个阻塞点：**Win11 XAML 弹层没有走弹层路径，而是被当成普通主卡插进了卡片墙。**

修复前日志（`build/Release/paperspace.log`）：

```
[scene] new card hwnd=00000000001513AE slot=0 live "主机弹出窗口" (total 15)
[scene] defer new card hwnd=0000000000280CFA seen=1/2 "主机弹出窗口"
```

`slot=0 ... (total 15)` 说明弹层占据了卡片墙槽位。统计：整份日志里 `"主机弹出窗口"` 走主卡路径 **107 次**。

---

## 二、根因（实测确定，非推测）

### 2.1 类名漏匹配

`IsXamlPopupHostClass()` 原来只做三个全等匹配：

```cpp
XamlExplorerHostIslandWindow
Xaml_WindowedPopupClass
Windows.UI.Composition.DesktopWindowContentBridge
```

2026-12-28 在本机枚举桌面 + 触发真实右键菜单后抓到的真实类名是：

| 类名 | 进程 | 尺寸 | 说明 |
|---|---|---|---|
| `Microsoft.UI.Content.PopupWindowSiteBridge` | `explorer.exe` | 171×320 / 171×68 | **右键菜单的真实可见宿主**，标题"主机弹出窗口" |
| `XamlExplorerHostIslandWindow_WASDK` | `explorer.exe` | 0×0 | 上述弹层的 owner（root owner），`exstyle=0x200088` |

两个都不在原来的白名单里，全部漏掉 → 落进普通主卡判定分支。

### 2.2 owner 链校验把弹层整条拒掉

`PopupWindowSiteBridge` 的 `GW_OWNER` 与 `GA_ROOTOWNER` 都是那个 `XamlExplorerHostIslandWindow_WASDK` 宿主。而旧规则要求 root owner 必须是"可见、非 `WS_EX_TOOLWINDOW`、有标题、不在排除类"的正常应用主窗——

实测该宿主：`exstyle=0x200088`（含 `WS_EX_TOOLWINDOW`）、标题为空、`0×0` 尺寸。

**三个条件全不满足**，所以即使类名识别对了，弹层也会被 `return TRUE` 拒掉。

---

## 三、改动

### 3.1 类名改为包含匹配（`IsXamlPopupHostClass`）

新增 `ClassNameContains()`（大小写不敏感子串匹配），把白名单改为：

```cpp
ClassNameContains(cls, L"XamlExplorerHostIslandWindow") ||
ClassNameContains(cls, L"Xaml_WindowedPopupClass") ||
ClassNameContains(cls, L"Windows.UI.Composition.DesktopWindowContentBridge") ||
ClassNameContains(cls, L"PopupWindowSiteBridge") ||   // Win11 右键菜单真实宿主
ClassNameContains(cls, L"PopupWindowBridge")
```

理由：厂商后缀会随版本变（`_WASDK` 等），全等匹配天然脆弱。

### 3.2 owner 链上溯（`EnumProc`）

root owner 若是 XAML 弹层宿主，则沿 `GW_OWNER` 链继续上溯（最多 8 跳）：

- 找到"可见、非工具窗、有标题、不在排除类"的应用主窗 → 用它当 `parent`（弹层挂到那张卡）；
- 一路找不到 → 按**无 owner 弹层**处理（`parent = nullptr`，挂焦点卡 + 屏幕相对定位），**不能拒掉**——右键菜单本身挂在桌面/explorer 上，本就没有应用主窗可依。

其余 root（非 XAML 宿主）保持原有校验逻辑不变。

---

## 四、验证

### 4.1 编译

```
window_watcher.cpp
PaperSpace.vcxproj -> build\Release\PaperSpace.exe
```

无警告无错误，仅 `window_watcher.cpp` 重编。

### 4.2 端到端实测

流程：启动 `PaperSpace.exe --no-front` → `Ctrl+Alt+Space` 隐藏壳（壳默认不穿透，普通模式下右键会被壳吃掉）→ 桌面 (120,760) 右键 → 抓日志。

**修复后：**

```
[scene] new popup hwnd=0000000000480C6E parent=0000000000000000 system=0 "主机弹出窗口"
```

同一时刻的窗口枚举：

```
cls=Microsoft.UI.Content.PopupWindowSiteBridge  proc=explorer.exe  171x320  owner=0x3405d0  title='主机弹出窗口'
cls=Microsoft.UI.Content.PopupWindowSiteBridge  proc=explorer.exe  171x68   owner=0x3405d0  title='主机弹出窗口'
```

判据对照：

| 判据 | 修复前 | 修复后 |
|---|---|---|
| `"主机弹出窗口"` 分类 | `new card`（进卡片墙） | `new popup`（浮层小卡） |
| 卡片墙主卡数 | 被撑到 12–15 | 稳定 11 张真实应用卡 |
| 弹层是否被拒掉 | 部分路径 `return TRUE` | 正常进入弹层路径 |

修复前后各跑两轮，行为一致。

---

## 五、尚未解决（本次未动，按依赖顺序排在后面）

以下四项来自诊断基线文档，**本次只修了第 1 项（分类）**，其余待改：

1. **系统浮层判定从未成立**：`systemOverlay` 要求类名是 `CoreWindow`/`xamlHost` **且**进程是 `textinputhost.exe`/`shellexperiencehost.exe`，而 `explorer.exe` 承载的 XAML 弹层不满足，实测 `system=1` 计数为 0。`UpdatePopups()` 里"按主屏右下角相对位置贴焦点卡"的分支目前是死代码。需按实测进程名单重新划定。

2. **弹层抓帧第一帧冻结**：`capture_pool.cpp` 中所有 `isPopup` 拿到第一帧就停 WGC 会话（实测 6 次 `popup static frame kept`）。菜单 hover 不更新、子菜单展开后画面仍是旧的。注意 `WS_EX_NOREDIRECTIONBITMAP` 的 XAML 宿主没有 GDI 重定向表面，`PrintWindow`/`BitBlt` 抓不到，不能用 GDI 兜底。

3. **z-order**：真实弹窗（`WS_EX_TOPMOST`）会盖在 3D 场景上面。`RayRaiseShell()` 把壳插到目标上方那个窗口之下，压不住目标自己的弹层。**这需要先做产品决策**：弹窗显示在场景小卡里，还是允许真实弹窗露在场景上。

4. **UIA 语义层与输入路由**：UIA 读菜单项文本、Win11 XAML 弹层的 UIA 树质量本机未验证、键盘/焦点/Esc 优先级、IME 候选（不是菜单项，UIA Invoke 不适用）。

---

## 六、改动清单

| 文件 | 改动 |
|---|---|
| `src/window_watcher.cpp` | 新增 `ClassNameContains()`；`IsXamlPopupHostClass()` 改包含匹配并加入 `PopupWindowSiteBridge`；`EnumProc()` 的 owner 链增加 XAML 宿主上溯分支 |

无其它文件改动。未新增依赖，未改公共接口。
