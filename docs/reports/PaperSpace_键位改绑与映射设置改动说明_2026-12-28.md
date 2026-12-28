# PaperSpace 操作键位改绑 + 射线指针映射设置 改动说明

记录时间：2026-12-28  
对应提交：**`6848d37`**（`feat: rebindable six-direction movement keys (modifier combos) and ray pointer mapping speed/smoothing settings`，已推送到 GitHub `adyjk/PaperSpace` `main`）  
工程路径：`C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace`  
可执行文件：`release\PaperSpace.exe`（Release x64，321536 字节，2026-12-28 14:13:00 构建）

---

## 一、本次改了什么（总览）

在原有场景内设置页基础上新增两块能力：

1. **操作键位改绑**：覆盖「前进 / 后退 / 左移 / 右移 / 上升 / 下降」六个方向，每个动作可单独改绑；支持 **Ctrl / Alt / Shift 修饰键组合**（如 `Ctrl+W`、`Alt+Space`、`Shift+A`、`Ctrl+Alt+Space`），也支持把动作绑定为**纯修饰键本身**（默认的 `Ctrl` 上升、`Alt` 下降就是这种）。
2. **射线指针映射设置**：在「操控手感」里新增
   - **指针映射速度** `ray_pointer_speed`：`0.2× ~ 3.0×`，默认 `1.0×`，控制射线指针模式下物理鼠标位移 → 虚拟光标位移的倍率；
   - **指针映射平滑** `ray_pointer_smooth_ms`：`0 ~ 200 ms`，默认 `0`（关闭），控制虚拟光标缓动时间常数，采用与帧率无关的指数缓动。

设置页分类由 4 类变为 **5 类**：

| 序号 | 分类 | 内容 |
|---|---|---|
| 0 | 场景显示 | 提示条 / 准星 / 射线光束 / 悬停描边 |
| 1 | 操控手感 | 鼠标灵敏度 / 移动速度 / 第一人称 / **指针映射速度 / 指针映射平滑** |
| 2 | 操作键位（新增） | 前进 / 后退 / 左移 / 右移 / 上升 / 下降 六行改绑 |
| 3 | 窗口与桌面 | 托盘保留 / 回桌面清理异常置顶 / 立即修复窗口层级 |
| 4 | 布局与重置 | 重置卡片布局 / 恢复默认设置 / 设置保存位置 |

所有改动仍即时生效并写入 `%LOCALAPPDATA%\PaperSpace\settings.ini`。

---

## 二、操作键位改绑：数据与行为

### 1. 数据结构（`src/user_settings.h` / `src/user_settings.cpp`）

```cpp
struct KeyBinding {
    uint8_t  mods = 0;   // 1=Ctrl, 2=Alt, 4=Shift
    uint32_t vk   = 0;   // 主键虚拟键码；0 表示“只按修饰键本身”
};
```

`UserSettings` 中新增：

```cpp
KeyBinding moveForward {0, 'W'};
KeyBinding moveBack    {0, 'S'};
KeyBinding moveLeft    {0, 'A'};
KeyBinding moveRight   {0, 'D'};
KeyBinding moveUp      {1, 0};   // 默认 Ctrl
KeyBinding moveDown    {2, 0};   // 默认 Alt
```

默认值保持原习惯：**W/S/A/D 水平移动，按住 Ctrl 上升，按住 Alt 下降**。原来的方向键（↑↓←→）不再作为隐藏的备用移动键；如需方向键，直接在「操作键位」里改绑即可（例如把前进改为 `↑`）。

### 2. 设置文件格式（`settings.ini` 新增 `[keys]` 段）

```ini
[keys]
move_forward=0:87      ; 0 修饰键 + VK 87('W')
move_back=0:83
move_left=0:65
move_right=0:68
move_up=1:0            ; 1(Ctrl) + 无主键 = 纯 Ctrl
move_down=2:0          ; 2(Alt) + 无主键 = 纯 Alt
```

`[control]` 段新增：

```ini
ray_pointer_speed=1.0000
ray_pointer_smooth_ms=0.0000
```

旧版本留下的 `settings.ini` 没有 `[keys]` / 新字段时，自动按默认值加载，不会报错。

### 3. 匹配规则（`BindingModsMatch` + 主循环移动逻辑）

设当前按住的修饰键集合为 `cur`（Ctrl/Alt/Shift）：

| 绑定类型 | 触发条件 |
|---|---|
| 纯修饰键（`vk==0`） | `cur == mods` 且没有同修饰键的组合键正在触发 |
| 普通单键（`mods==0`） | 主键按下，且 `cur` 只允许为 `0` 或 `Shift`（保留 **Shift ×3 加速**） |
| 修饰键组合（`mods!=0, vk!=0`） | 主键按下，且 `cur == mods`（精确匹配） |

**纯修饰键让位规则**：因为默认上升是纯 `Ctrl`，为了让 `Ctrl+W` 这类组合键可用且不同时触发上升，主循环每帧先检查所有「带修饰键的组合键」；只要有组合键（如 `Ctrl+W` 前进）正在按住，占用同一修饰键的纯修饰键动作（`Ctrl` 上升）本帧不触发。这样：

- 只按住 `Ctrl` → 上升（兼容旧习惯）；
- 按住 `Ctrl+W` → 只前进，不会顺带上升；
- `W` 在 `Ctrl+W` 按下时也不会误触发（普通单键不允许额外 Ctrl/Alt）。

### 4. 改绑交互（设置页「操作键位」）

- 六行：前进 / 后退 / 左移 / 右移 / 上升 / 下降；每行右侧显示当前组合（`W`、`Ctrl`、`Ctrl + W`）和「改绑」按钮。
- 点击「改绑」进入录制：屏幕中央显示模态提示框「正在改绑：XX / 请按下新的按键或组合键…」；录制期间忽略鼠标点击，**ESC 取消**（WndProc 与主循环轮询两处都拦截，只取消改绑、不退出设置页）。
- 捕获实现：主循环每帧 `GetAsyncKeyState` 轮询 1..254 虚拟键边沿；过滤鼠标键、左右修饰键、Win/Apps、CapsLock/NumLock/ScrollLock、Pause/PrintScreen、IME/Packet 等不可靠或系统键。
- 组合键：按下非修饰键的瞬间取 `mods = 当前按住的 Ctrl/Alt/Shift` + `vk` 生效。
- 纯修饰键：只按 Ctrl/Alt/Shift 并松开时生效（内部记录按住期间见过的修饰键集合，松开瞬间绑定）。
- 冲突检查：同一 `vk` 且同一 `mods` 不允许重复；普通单键与同键 `Shift+键` 视为冲突（因为普通键允许 Shift 额外按住）；纯修饰键与同修饰键组合键**允许共存**（靠运行时让位规则避免同时触发）。冲突时 Toast 提示「冲突：键位已用于「XX」」，保持在录制状态可重按或 ESC 取消。
- 改绑成功 Toast「XX 已改绑为 Ctrl + W」，立即写 ini；切换 Tab / 进入或离开设置页都会清掉录制状态。
- UI 日志标签：`[settings] key capture start/cancel/conflict/rebound ...`。

### 5. 涉及代码位置

- `src/user_settings.h`：`KeyBinding`、`UserSettings` 新字段、`KeyName` / `FormatBinding` / `BindingModsMatch` 声明。
- `src/user_settings.cpp`：`[keys]` 读写、`ray_pointer_speed` / `ray_pointer_smooth_ms` 读写与范围钳制、键名与组合格式化、匹配规则。
- `src/main.cpp`：
  - 设置页 5 类 Tab 与左侧布局（`kSetTabs[5]`，侧栏 5 项，底部说明文字上移到 y=648/682）；
  - 控件 ID：`kSetRaySpeedMinus=34 / kSetRaySpeedPlus=35 / kSetRaySmoothMinus=36 / kSetRaySmoothPlus=37`；`kSetKeyBase=60..65`；
  - 每个 Tab 行距由 `rowY = 282 + idx * 98` 改为 `282 + idx * 94`（容纳「操控手感」第 5 行，最后一行 y=658..744，面板底 770）；
  - 新增函数：`KeyActionName`、`GetKeyBindingRef`、`IsBindableCaptureKey`、`FindBindingConflict`、`StartKeyCapture`、`CancelKeyCapture`、`PollKeyCapture`；
  - WndProc：录制中 `ESC` 先 `CancelKeyCapture("esc_keydown")`；
  - 设置页输入：录制中走 `PollKeyCapture()`，不走悬停/点击/ESC 返回；
  - 主循环移动段：去掉硬编码 `WASD/方向键/Ctrl/Alt`，改为六方向绑定 + 纯修饰键让位 + `Shift ×3` 加速。

---

## 三、射线指针映射设置：行为与实现

### 1. 设置项

| 设置项 | 范围 | 步进 | 默认 | ini 键 |
|---|---|---|---|---|
| 指针映射速度 | 0.2× ~ 3.0× | 0.1 | 1.0× | `[control] ray_pointer_speed` |
| 指针映射平滑 | 0 ~ 200 ms | 10 ms | 0（关闭） | `[control] ray_pointer_smooth_ms` |

### 2. 运行时公式（`main.cpp` RayPointer 分支）

进入射线模式 `EnterRayPointer` 时，把初始虚拟光标像素同时写入浮点位置：

```cpp
g_rayPosX = g_rayTargetX = (float)g_rayPx;
g_rayPosY = g_rayTargetY = (float)g_rayPy;
```

每帧：

```cpp
const float mapSpeed = clamp(g_settings.rayPointerSpeed, 0.2f, 3.0f);
g_rayTargetX += rawDx * mapSpeed;
g_rayTargetY += rawDy * mapSpeed;
// 目标位置夹在 [0, w-1] / [0, h-1]

const float smoothMs = clamp(g_settings.rayPointerSmoothMs, 0.0f, 200.0f);
if (smoothMs < 0.5f) {
    g_rayPosX = g_rayTargetX;
    g_rayPosY = g_rayTargetY;
} else {
    const float alpha = 1.0f - expf(-dt / (smoothMs * 0.001f));  // 与帧率无关
    g_rayPosX += (g_rayTargetX - g_rayPosX) * alpha;
    g_rayPosY += (g_rayTargetY - g_rayPosY) * alpha;
}
g_rayPx = clamp((int)lroundf(g_rayPosX), 0, w - 1);
g_rayPy = clamp((int)lroundf(g_rayPosY), 0, h - 1);
```

说明：

- 映射速度只影响射线指针模式的虚拟光标位移，不改变 3D 转头灵敏度（`mouse_sens_deg` 独立）；
- 平滑值为 0 时与旧版完全等价（虚拟光标 = 物理位移 1:1 即时映射）；
- 平滑开启时，目标位置仍按速度累加并夹边，显示/命中用的 `g_rayPx/g_rayPy` 是指数缓动后的位置；射线命中、虚拟箭头绘制、`SetCursorPos` 映射都继续基于 `g_rayPx/g_rayPy`，因此“箭头位置 = 实际点中像素”的关系不变；
- 平滑带来的跟手延迟与稳定性/双击容差之间的取舍由用户调 `ms` 决定；0 为最跟手。

---

## 四、验证情况与未验证项（请重点看这里）

### 已完成

- Release 编译成功（MSBuild / CMake，无报错）：
  - `build\Release\PaperSpace.exe` → `release\PaperSpace.exe`，321536 字节，2026-12-28 14:13:00；
- 代码已提交并推送到 GitHub `main`：`6848d37`（`296f8e1..6848d37`）；
- `release\README.md` 已同步更新说明。

### 本轮没有完成端到端实测

由于本轮自动化环境启动 PaperSpace 壳窗口后未能稳定截到其全屏场景画面（进程在运行但截图落在用户桌面），**以下行为未经过人工点按验收，仅做了代码级检查与编译验证**：

1. 设置页「操作键位」五类 Tab 的实际视觉布局、六行改绑按钮点击命中；
2. 点击「改绑」→ 按 `Ctrl+W` → ini 是否写为 `move_forward=1:87`、Toast 是否显示；
3. 纯修饰键绑定（按 Ctrl 松开）与冲突 Toast；
4. 场景里改绑后实际移动（`Ctrl+W` 只前进不上升、只按 Ctrl 仍上升、`Shift+W` 仍 3× 加速）；
5. 射线模式下映射速度 / 平滑的体感与双击稳定性。

### 建议的验收步骤

1. 启动 `release\PaperSpace.exe`，进 3D 场景按 `ESC` 打开设置页；
2. 看左侧是否为 5 类：场景显示 / 操控手感 / 操作键位 / 窗口与桌面 / 布局与重置；
3. 点「操作键位」，应看到六行（前进 `W`、后退 `S`、左移 `A`、右移 `D`、上升 `Ctrl`、下降 `Alt`）；
4. 点「前进」右侧「改绑」，按 `Ctrl+W`：弹窗应关闭，行内显示 `Ctrl + W`，Toast「前进 已改绑为 Ctrl + W」；检查 `%LOCALAPPDATA%\PaperSpace\settings.ini` 出现 `[keys]` 且 `move_forward=1:87`；
5. 返回 3D 场景：按住 `Ctrl+W` 只前进不上升；松开后只按 `Ctrl` 仍上升；按住 `W` 后退仍可用；按住 `Shift+W` 仍 3× 加速；再进设置点「恢复默认设置」可还原；
6. 点「操控手感」，调整「指针映射速度」到 `1.5×`、「指针映射平滑」到 `30 ms`，检查 ini 的 `ray_pointer_speed=1.5000`、`ray_pointer_smooth_ms=30.0000`，进射线模式感受虚拟光标速度与缓动。

### 已知边界 / 给评审 AI 的问题

- 修饰键只支持 **Ctrl / Alt / Shift**，不支持 Win 键组合（系统保留且会触发开始菜单）；
- 组合键采用**精确修饰键匹配**：`Ctrl+W` 不会响应 `Ctrl+Shift+W`；若希望“Ctrl 基础上可叠加 Shift 加速”，需要再调整规则；
- 纯修饰键绑定（默认 `Ctrl` 上升 / `Alt` 下降）与同修饰键组合键靠运行时“组合键优先、纯修饰键让位”共存，请评审该语义是否符合直觉；
- 方向键不再是默认移动备用键，用户如需方向键要自己改绑；
- 平滑只作用于射线指针模式虚拟光标映射，未作用于 3D 转头灵敏度或卡片指针模式（卡片指针使用真实系统光标）；
- 旧 bug「场景里右键点击链接后右键菜单/新窗口不渲染、不实时悬浮」本次未触碰，仍未定位；
- 当前本地 `settings.ini` 还是旧文件，未手工写入 `[keys]` 段（等用户实际改绑后自动写入）。

---

## 五、源码改动清单（提交 `6848d37`）

```text
src/user_settings.h     + KeyBinding / 六方向绑定 / 映射速度 / 映射平滑 / 键名与匹配函数声明
src/user_settings.cpp   + [keys] 读写、映射设置读写、KeyName/FormatBinding/BindingModsMatch
src/main.cpp            + 5 类设置页、操作键位 Tab、键位录制状态机、冲突检测、纯修饰键让位、射线映射速度/平滑
release/PaperSpace.exe  更新为 6848d37 构建（321536 字节）
release/README.md       更新设置页与键位/映射说明
```