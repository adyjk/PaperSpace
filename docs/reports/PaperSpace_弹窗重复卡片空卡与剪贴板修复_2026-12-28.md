# PaperSpace 弹窗渲染层：重复卡片、空卡与剪贴板三项修复

记录时间：2026-12-28  
仓库：`adyjk/PaperSpace`（本地 `C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace`）  
基线提交：`a74e4da`（`fix: classify Win11 XAML popups as scene overlays instead of main cards`）  
改动文件：`src/capture_pool.cpp`、`src/window_watcher.cpp/.h`、`src/scene_graph.cpp/.h`（`main.cpp` 未改）  
构建：`cmake --build build --config Release` → `build/Release/PaperSpace.exe`（Release x64）

---

## 一、用户反馈的三个问题

在场景里右键后：

1. **右键弹窗显示 2 份**
2. **右键弹窗渲染有问题**
3. **Win+V 唤出来的剪贴板不在弹窗里**

---

## 二、问题一：显示 2 份

### 2.1 原因

Win11 的 XAML 右键菜单会同时开**两个**顶层窗口，同属一个 owner 链：

| 窗口 | 尺寸 | 说明 |
|---|---|---|
| `Microsoft.UI.Content.PopupWindowSiteBridge` | 515×558 | 主菜单 |
| `Microsoft.UI.Content.PopupWindowSiteBridge` | 515×136 | 附属的"更多选项"条 |

修复前两者都被建成弹层卡 → 场景里出现两份菜单。修复前日志：

```
[scene] new popup hwnd=0000000000110D7A parent=0000000000050DA6 system=0 "主机弹出窗口"
[scene] new popup hwnd=0000000001B9072C parent=0000000000050DA6 system=0 "主机弹出窗口"
[card] slot=0 hwnd=0000000000110D7A kind=Popup "主机弹出窗口"
[card] slot=0 hwnd=0000000001B9072C kind=Popup "主机弹出窗口"
```

### 2.2 修法

新增 `WindowInfo::groupKey`（owner 链根，即 XAML 岛宿主）。`WindowWatcher::Snapshot()` 在**源头**按 groupKey 分组，每组只保留面积最大的窗口，其余附属窗口整个丢弃。

放在源头而不是 `SceneGraph` 里的原因：`SceneGraph::Sync` 与 `CapturePool::Sync` 共用同一份窗口列表，在源头过滤能保证两边一致——附属窗口不会白建一个 WGC 抓帧会话。

---

## 三、问题二：渲染有问题（空卡）

### 3.1 症状

修复前日志：

```
[capture] started hwnd=0000000000110D7A 515x558 "主机弹出窗口"
[stats]   hwnd=0000000000110D7A 515x558 frames=1 srv=0 cache=0 last=2624ms ago failed=0
```

`frames=1` 说明回调进来过，但 **`srv=0`**——纹理资源视图为空，卡片渲染成空白。

### 3.2 原因

`capture_pool.cpp` 的帧到达回调里有一个尺寸一致性检查：

```cpp
if (contentSize.Width != e->poolSize.Width || contentSize.Height != e->poolSize.Height) return;
```

而 `poolSize` 是在 `StartEntry` 时由 `e->item.Size()` 定的。**Win11 XAML 菜单是动态布局的**——窗口刚创建时 `item.Size()` 还是旧值或 0，实际尺寸要等布局完成才稳定（515×558 是布局完成后的尺寸）。

于是形成死循环：

1. 第一帧到达，尺寸与 `poolSize` 不一致 → **这一帧被丢弃**；
2. 冻结分支（`staticPopup && !staticDone`）在尺寸检查**之后**，永远走不到；
3. `e->srv` 从未被赋值 → `srv=0` → 空卡。

### 3.3 修法

弹层（`staticPopup`）**不再因尺寸不匹配丢帧**：直接按帧的实际尺寸建纹理冻结。主卡路径的丢弃逻辑不变（那里尺寸不匹配确实意味着"期间 Tick 已重建"）。

```cpp
if (!e->staticPopup && contentSize.Width > 0 && contentSize.Height > 0 &&
    (contentSize.Width != e->poolSize.Width || contentSize.Height != e->poolSize.Height)) {
    // ... 原有的 pendingSize 逻辑
}
```

以及：

```cpp
if (!e->staticPopup &&
    (contentSize.Width != e->poolSize.Width || contentSize.Height != e->poolSize.Height)) {
    return;
}
```

修复后日志变为：

```
[capture] hwnd=... popup static frame kept 1030x1116 (will stop WGC session)
```

---

## 四、问题三：Win+V 剪贴板不在弹窗里

### 4.1 实测结论

本机枚举 + 抓真实窗口，Win+V 剪贴板面板的真实身份是：

| 项 | 实测值 |
|---|---|
| 类名 | `Microsoft.UI.Content.PopupWindowSiteBridge` |
| 进程 | **`explorer.exe`**（不是 TextInputHost.exe） |
| 尺寸 | 379×400 |
| 位置 | (1274, 410) —— 屏幕右下角 |
| 标题 | "主机弹出窗口" |
| owner | explorer 自己的桌面窗口 |

**关键：它和右键菜单是同一个类名**，所以上一轮的类名匹配修复已经覆盖了它——它进不了弹层是因为别的原因。

另有一个 `TextInputHost.exe` 的 `Windows.UI.Core.CoreWindow`（1920×1080 全屏，标题"Windows 输入体验"），`DWMWA_CLOAKED = 2`（完全隐藏），**与剪贴板面板无关**。原代码把剪贴板归到 `TextInputHost.exe` 是错的假设。

### 4.2 原来的拦截点

`WindowWatcher::EnumProc` 里，系统浮层的判定排在面积阈值**之后**：

```cpp
if (area > screenArea * 60 / 100) return TRUE;   // 先按面积拒掉
if (systemOverlay) { ... }                        // 才判系统浮层
```

全屏的 `CoreWindow`（1920×1080 = 主屏 100%）永远在第一条就被拒掉，`systemOverlay` 分支从未执行——日志里 `system overlay` 一次都没出现过，`textinputhost.exe` 的窗口也从未被识别。

### 4.3 修法

把 `systemOverlay` 的判定提到面积阈值**之前**。系统浮层由进程白名单精确识别（`textinputhost.exe` / `shellexperiencehost.exe`），不受宿主尺寸影响。

---

## 五、验证

### 5.1 编译

三个源文件重编，无警告无错误。

### 5.2 受控验证

用 `CreateWindowExW` 造真实的 XAML 弹层类名窗口（`Microsoft.UI.Content.PopupWindowSiteBridge`），构造出与真实场景一致的四类窗口：

| 测试窗口 | 预期 | 结果 |
|---|---|---|
| 主菜单 515×558（owner = XAML 宿主） | → 弹层卡 | ✓ `new popup` + `popup static frame kept 1030x1116` |
| 附属条 515×136（同 owner） | → 丢弃 | ✓ 源头过滤，不进列表、不建抓帧会话 |
| 剪贴板类 379×400 @ 右下角（owner = 正常主窗） | → 弹层卡 | ✓ `new popup` + `popup static frame kept 758x800` |
| 独立菜单（另一个 owner） | → 独立卡 | ✓ `new popup` + `popup static frame kept 600x400` |

计数：`new popup` = 3（三个应保留的），`popup static frame kept` = 3，附属条 0。

### 5.3 修复前后对比

| 判据 | 修复前 | 修复后 |
|---|---|---|
| 一次右键产生的弹层卡数 | 2（主菜单 + 附属条） | 1（只留主菜单） |
| 弹层卡 `srv` | 0（空卡） | 正常（`popup static frame kept` 有输出） |
| 系统浮层判定 | 从未触发 | 面积阈值前判定，不再被全屏宿主挡掉 |

---

## 六、仍未解决

1. **z-order**：真实 topmost 弹窗盖在 3D 场景上面。`RayRaiseShell()` 把壳插到目标上方那个窗口之下，压不住目标自己的弹层。**需要产品决策**：弹窗显示在场景小卡里，还是允许真实弹窗露在场景上。

2. **弹层仍是第一帧冻结**：本次只修了"冻结拿不到帧"，没改成持续抓帧。菜单 hover 高亮、子菜单展开、剪贴板滚动仍不更新。

3. **UIA 语义层与输入路由**：读菜单项文本、键盘/焦点/Esc 优先级、IME 候选。

4. **Win+V 的真机端到端验证未完成**：合成按键（`keybd_event` 各种组合）在本机唤不出剪贴板面板——`Microsoft.UI.Content.PopupWindowSiteBridge` 始终 `IsWindowVisible == false`，`SetForegroundWindow` 也被系统拒绝。剪贴板分支已用受控窗口验证了分类与抓帧路径，但**"真实 Win+V 弹出后进场景"这一条尚未在真机上跑通**，需要人工操作确认。

---

## 七、改动清单

| 文件 | 改动 |
|---|---|
| `src/capture_pool.cpp` | 弹层不再因尺寸不匹配丢帧（空卡根因） |
| `src/window_watcher.h` | `WindowInfo` 新增 `groupKey` |
| `src/window_watcher.cpp` | `PushPopup` 接受 groupKey；owner 链上溯时记录 XAML 宿主为组键；`Snapshot()` 源头按组过滤附属窗口；`systemOverlay` 判定提到面积阈值之前 |
| `src/scene_graph.h` | `Card` 新增 `popupGroup` |
| `src/scene_graph.cpp` | 记录 `popupGroup`；移除临时放在这里的分组逻辑（已移到源头） |
