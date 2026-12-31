# PaperSpace 虚拟桌面多开 + 抖音 在场景里"保活"实测

日期：2026-12-31 04:18–04:40　机器：DESKTOP-ROH11L8（Win11，3840×2160@2x，Session 1）
仓库：`C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace`（HEAD `c43a617`，本次未改代码）

---

## 0. 一句话结论

**默认配置下不能保活。** 墙上的浏览器卡片是"最后一帧的定格照片"：

- 桌面 2/3 上那两扇 Edge（抖音）被收进了墙（cards=18，含它们），但卡面一次都没再变过；
- 桌面 1 上那扇测试页窗，进墙后时钟卡死在 `04:18:14.443 / frames 10366`，**8 秒后一样、7 分钟后还是一样**；
- 抓帧本身没失败：`[cap] gdi_tries=27 ok=27 fails=0 stuck=0`，每 2 秒把每扇窗都抓了一遍、次次成功。

**根因不在 PaperSpace 的抓帧代码，在浏览器侧**：Chromium（Edge/Chrome/所有 Electron 应用）一旦判定窗口不在可见桌面上（被虚拟桌面 cloaked、或被挪出屏幕），就停止合成新帧；`PrintWindow` 只能拿到它最后合成的那一帧。

**想保活是可行的**：给 Edge 加三个开关后实测有效，别的虚拟桌面上的窗口也能持续出新帧，墙上那张卡约 **6 fps** 在动。

```
--disable-features=CalculateNativeWinOcclusion
--disable-backgrounding-occluded-windows
--disable-renderer-backgrounding
```

---

## 1. 怎么测的（口径先说清）

- **探针** `%TEMP%\vdesk_frame_probe.ps1`：对指定进程的每个顶层窗口，读 `DwmGetWindowAttribute(DWMWA_CLOAKED)`，再间隔 1.2–1.5 s 做两次 `PrintWindow(hwnd, hdc, PW_RENDERFULLCONTENT=2)`，输出：
  - `cloaked`：0=正常　1=被应用 cloaked　2=被 DWM/桌面 cloaked（**在别的虚拟桌面上就是 2**）
  - `pw_ok`：两次抓帧是否都返回成功
  - `nonblk`：非黑像素占比（区分"黑卡"与"有画面"）
  - `diff2x`：两次抓帧的差异像素占比（阈值 16/255）——**>1% 记为"活帧"，0.0% 记为"定格"**，这是本次唯一的活/死判据。
- **标志物**：本地动画页 `%TEMP%\vd_test.html`（毫秒时钟 + 每帧整屏换色 + 24 个随机彩色方块 + frames 计数）。比抖音好判：不依赖网络和登录，且**每一帧都必然改变屏幕像素**，只要有动静 diff2x 必 >0。
- **流程**：桌面 1 先做基线 → `Win+Ctrl+D` 新建桌面 2、3，各起一个 Edge（各自独立 `--user-data-dir`，避免并到同一进程）开抖音/抖音精选 → 切回桌面 1 测 cloaked 窗口 → 再启动 `PaperSpace.exe --profile=dev --desk` 收进墙，**连拍三张整屏图（间隔 12 s）**做逐像素差异，并单独裁出时钟卡对照。

---

## 2. 实测数据

### 2.1 单窗级（探针直接测窗口，不经 PaperSpace）

| # | 场景 | cloaked | pw_ok | diff2x | 判定 |
|---|---|---|---|---|---|
| A | 桌面 1 屏内，Edge 测试页 | 0 | ok/ok | **21.8%** | 活 |
| B | 桌面 2 上的 Edge（默认开关） | **2** | ok/ok | **0.0%** | 定格 |
| C | PaperSpace 未运行，只把 A 那扇窗挪到 (-32000,-32000) | 0 | ok/ok | **0.0%** | 定格 |
| D | 同上，挪回屏内 | 0 | ok/ok | **21.4%** | 立刻复活 |
| E | GDI 窗口（WinForms 时钟，每 100 ms 整窗换色）在屏内 | 0 | ok/ok | **89.9%** | 活 |
| F | 同一个 GDI 时钟挪到 (-32000,-32000) | 0 | ok/ok | **22.5%** | **仍活** |
| G | 墙运行中：默认 Edge 抖音窗（被挪走） | 0@-32000 | ok/ok | **0%** | 定格 |
| H | 墙运行中：**带三开关** 的 Edge（在桌面 2 上，cloaked=2） | 2 | ok/ok | **31.9%** | **活** |
| I | 墙运行中：**带三开关** 的 Edge（当前桌面，被挪走） | 0@-32000 | ok/ok | 0.4% | 慢速活（约 6 fps） |

**C↔D 是本次关键的判别实验**：只挪动一扇窗，PaperSpace 根本没跑，`21.4% → 0.0% → 21.4%`。所以定格跟 PaperSpace 的代码无关。

**E/F 是反证**：同样是"挪出屏幕"，GDI 窗口照样出新帧（22.5%）。说明 GDI `PrintWindow` 这条通道本身没问题——**是浏览器自己不再画了**。

### 2.2 墙级（PaperSpace `--desk` 实际画面）

`cards=18`，日志每 3 秒一行 `[cap] gdi_tries=27 ok=27 fails=0 stuck=0`，`[stats]` 里两扇 VD 窗口 `srv=2 frames=92→95 / 210→213` 都在正常抓。

整屏连拍 A/B/C（各隔 12 s）逐像素差异：

| 对比 | 变化像素占比 | 变化落在哪 |
|---|---|---|
| A→B | 1.57% | **只有 1 张卡**（带开关那扇）+ 蓝球 + 魔方 + 任务栏时钟 |
| B→C | 1.39% | 同上 |

也就是说：18 张卡里，**17 张一动不动，只有开了三开关的那 1 张在动**。

### 2.3 那张"活卡"的铁证（同一张卡，12 秒一跳）

裁自墙截图（原生像素，未缩放）：

| 截帧 | 卡面时钟 | frames 计数 | 画面 |
|---|---|---|---|
| A | `04:33:37.676` | 487 | 深绿底、右侧橙/紫/绿方块 |
| B（+12 s） | `04:33:49.675` | 559 | 深蓝底、位置全换 |
| C（+24 s） | `04:34:01.675` | 631 | 深紫底、位置又换 |

**12 秒正好跳 12 秒、frames 每 12 秒 +72 → 约 6 fps 的持续刷新。** 而默认窗口那张卡：`04:18:14.443 / 10366` 在 8 秒后、7 分钟后两次截图里**完全一致**。

---

## 3. 结论拆成三条

1. **能不能"进墙"？能。** 桌面 2/3 上的浏览器窗口（cloaked=2）都被正常枚举、收进了墙，卡面也不是黑卡（nonblk 62.5–100%）。所以"多开虚拟桌面 + 每桌面一个抖音"这个形态，PaperSpace 是认得、也摆得上去的。
2. **能不能"保活"？默认不能。** 卡面 = 进墙瞬间的定格照片，永不更新；连续 7 分钟静止可复现。
3. **怎么才能保活？给浏览器关掉"不可见就停绘"。** 加三个开关后，别的桌面上的窗口仍持续出帧（31.9%），进墙后卡面约 6 fps 在动（实测三连截图）。

顺带修正一个口径：以前报告里说的"活卡"，严格讲只是"**有真画面、不是黑卡**"；它是否持续更新，本次才第一次被量化——默认定格。

---

## 4. 想落地的话，代价和注意

- **每个桌面一个带开关的 Edge**：必须带 `--user-data-dir=<独立目录>`，否则新窗会并到已有进程里，开关不生效。
- **开销**：这些窗口会一直解码+绘制（本来冻结时几乎不耗），多个桌面同时挂抖音视频，CPU/GPU/显存占用会明显上去（本次 3 个桌面 + 2 个测试页，未做压力长跑，建议实际用 2–3 个桌面先试）。
- **进墙后帧率会掉**：被 `--desk` 挪到 -32000 之后，实测只有约 6 fps（不是 60）。能看见画面在动，但不是流畅播放。
- **抖音页面本身**：未登录会停在登录墙/推荐图，画面天然是静态的；判"活"要用会动的视频（本次用自建动画页做判据）。
- **不改代码的临时用法**：把这三个开关加到桌面 Edge 快捷方式的"目标"后面，或由 PaperSpace 代起浏览器时带上。

---

## 5. 本次操作的坑与善后（都已处理，桌面干净）

| 坑 | 现象 | 处理 |
|---|---|---|
| `PaperSpace` 的 `WM_CLOSE` 退出 | 日志有 `[desk] reveal-all (shutdown) n=18`，但 watchdog 随后 `state file consumed: restored 0/0`，**还有 4 扇窗（设置/豆包/画图/Windows Terminal）留在 -32000**，且状态文件已被删除 | 按标题人工摆回可视区；顶层 >300×300 的窗口扫描确认**已无窗口留在屏幕外** |
| 状态文件列格式 | `hwnd styleHex ? 3 l t r b` 是 **8 列**；按 7 列解析会把窗口挤成错误尺寸（我踩了一次） | 修正 `%TEMP%\ps_restore.ps1`（含 DPI 感知），复跑 **19/19 ok** |
| 新建的虚拟桌面 | 桌面 2、3 是本次为测试新建的 | 已用 `Win+Ctrl+F4` 删除，实验用的 4 个 Edge 窗口已关闭 |

**当前状态**：PaperSpace 已退出；桌面上 7 扇 Edge（抖音×3、贴吧×3、贴吧合集×1）全部 `cloaked=0`，抖音窗活帧 1–8.2%；无窗口留在屏幕外；虚拟桌面只剩 1 个。

---

## 6. 复核命令

```powershell
# 探针（会打印 cloaked / pw_ok / nonblk / diff2x 四列）
& "$env:TEMP\vdesk_frame_probe.ps1" -Proc msedge -IntervalMs 1200

# 虚拟桌面快捷键（new/left/right/close/view）
& "$env:TEMP\vd_keys.ps1" -Action new

# 带三开关的一扇 Edge（独立配置目录，避免并进程）
& "C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe" `
  --user-data-dir="$env:TEMP\vd_e4" --new-window `
  --disable-features=CalculateNativeWinOcclusion `
  --disable-backgrounding-occluded-windows `
  --disable-renderer-backgrounding `
  file:///C:/Users/Administrator/AppData/Local/Temp/vd_test.html

# 墙的抓帧统计（看 ok 与 tries 是否相等、stuck 是否为 0）
Select-String -Path "<repo>\build_dev\Release\paperspace.log" -Pattern '\[cap\]|\[stats\]' | Select-Object -Last 6
```

---

## 7. 附件

- `VD1_wall.png` / `VD1_wall_s.png`：墙全貌（19 卡，默认窗口那张钟卡已在 04:18:14.443 定格）
- `VD2_wall_later.png`：8 秒后同一面墙——那张卡仍是 04:18:14.443（差异仅 0.976%，来自任务栏与球/魔方）
- `VDF_A.png / VDF_B.png / VDF_C.png`（各隔 12 s）+ `VDF_diff_AB.png`：带开关的墙，差异图里**只有一张卡在动**
- `VDF_clock_stack.png`：那张活卡的三连裁切（04:33:37.676 → 49.675 → 01.675，frames 487→559→631）
- `VDF_card_live.png`：活卡放大裁切
- `VDF_final.png`：收尾后的桌面
