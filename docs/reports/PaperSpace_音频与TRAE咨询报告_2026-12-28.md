# PaperSpace 音频与 TRAE 咨询报告

- 日期：2026-12-28
- 机器：DESKTOP-ROH11L8（Windows 真桌面）
- 工程：`C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace`
- 当前进程：PaperSpace.exe，PID 29796，启动时间 2026-12-28 11:47:41

## 一、刚刚做了什么

### 1. 声音从“多声源”改成“单声源”
针对用户反馈“声音完全成噪声了”，把音频引擎从“8 个窗口声源同时响”改成只让离相机最近的 1 张窗口卡片发声：

- 修改 `src/audio_engine.h`：`kMaxVoices` 从 8 改为 1，并更新注释。
- 修改 `src/audio_engine.cpp`：音高改为低音区五声音阶（C3 起，约 130–392 Hz）；两个轻微失谐振荡器加很轻的二次谐波；降低单声源幅度到 0.16；增益平滑约 45 ms。
- 重新编译 Release 构建，重启 PaperSpace。
- 启动日志确认：`[audio] start ok sampleRate=44100 voices=1 refDist=2.20m`、`[audio] init ok=1`；运行日志示例：`[audio] voices=1 loudestGain=0.0494 pan=-0.10 freq=146.8`。

### 2. 通过桌面操作向 TRAE 宝提问
- 时间：约 11:50。
- 操作方式：在桌面上的 TRAE 宝窗口输入框粘贴带身份标识的问题，点击发送；消息进入对话并显示“已送达”。没有用命令行或 HTTP 模拟点击。
- 发送内容大意：说明 PaperSpace 是 C++ Win32 + D3D11 的 3D 全屏窗口卡片壳，当前环境声是 winmm waveOut 程序合成（最近一张卡片单低音 + 3D 距离衰减），用户反馈“声音完全成噪声了”；需求是声音随距离衰减、近大远小且自然不刺耳；给出 `audio_engine.cpp` 路径，询问该用 WASAPI 还是 waveOut、真实采样还是合成、衰减曲线/滤波/同时发声数怎么定。

### 3. TRAE 宝的回复要点
- 认为“完全成噪声”通常不是音量问题，而是多路同频叠加、无包络；先确认是否只有一个 waveOut 输出流，若不是则必须改成单设备 + 单混音缓冲。
- API 方面：waveOut 单流够用，不必换 WASAPI；如果嫌 click 可将缓冲从 256 提高到 1024–2048 帧。
- 合成方式：不要拿裸正弦当环境声；建议布朗噪声/粉噪 → 带通（中心 120–300 Hz，Q≈1.2）→ 0.05–0.15 Hz LFO 缓慢调制带宽和增益，必要时加少量房间感。
- 距离衰减：`gain = 1/(1 + 0.35·d)`；1.5 m 内近场钳制，10–12 m 外平滑归零，增益用约 200 ms 一阶平滑。
- 同时发声数：不要每窗口一个声源；按距离只保留最近 3 个，切换交叉淡化 300 ms，并错开频段（如 110 / 170 / 250 Hz）。
- 保险措施：40 Hz 以下高通滤波，出口用 `tanh` 或 `x/(1+|x|)` 软限幅，声源保持连续相位，避免每块 buffer 从 `sin(0)` 开始产生咔哒声。
- TRAE 说明它没有读过本机 `audio_engine.cpp`，如果需要可按行指出具体改动位置。

> 对照说明：当前 PaperSpace 代码其实已经是“单 waveOut 设备、单混音流、单声源”，TRAE 猜测的“每个窗口各开设备/各写 buffer”与现状不符；可采纳的部分主要是噪声材质、滤波、衰减曲线、近场钳制与增益平滑。

## 二、硬件参数

| 项目 | 参数 |
|---|---|
| 操作系统 | Microsoft Windows 11 专业版，10.0.26200，64 位 |
| CPU | 12th Gen Intel(R) Core(TM) i7-12700，12 核 20 线程，标称最高 2100 MHz |
| 内存 | 68,443,660,288 字节（约 64 GB） |
| 显卡/显示 | NVIDIA GeForce RTX 5070 Ti，驱动 32.0.16.2147，当前 3840×2160 |
| 集成显卡 | Intel(R) UHD Graphics 770，驱动 32.0.101.7095 |
| 其他虚拟显示 | USB Mobile Monitor Virtual Display；MuMu Virtual Display Adapter |
| 音频硬件 | Realtek High Definition Audio（HDAUDIO VEN_10EC DEV_0897） |
| 音频硬件 | NVIDIA High Definition Audio（HDAUDIO VEN_10DE DEV_00AB） |
| 音频硬件 | NVIDIA Virtual Audio Device (Wave Extensible) (WDM) |

### 音频端口/输出端点

- 操作系统音频渲染端点（PnpDevice，状态 OK）：
  - `VG2481-4K (NVIDIA High Definition Audio)`
  - `扬声器 (Realtek(R) Audio)`
  - `Realtek Digital Output (Realtek(R) Audio)`
  - 另有蓝牙/手机等端点（真我 Neo7 SE、CHUSIRUO）当前状态为 Unknown，未作为当前输出。
- WinMM `waveOutGetNumDevs()` 返回 **3 个输出设备**，均为 2 声道，格式掩码 `0x000FFFFF`，支持标志 `0x2E`：
  - id=0：`扬声器 (Realtek(R) Audio)`
  - id=1：`VG2481-4K (NVIDIA High Definition Audio)`
  - id=2：`Realtek Digital Output (Realtek(R) Audio)`
- PaperSpace 打开设备时使用 `WAVE_MAPPER`，即由 Windows 选择当前默认输出设备；实际输出到哪一个物理端口取决于系统当前默认播放设备。

### 程序使用的音频格式

| 参数 | 值 |
|---|---|
| API | WinMM `waveOutOpen` / `waveOutWrite`（waveOut 共享模式） |
| 打开设备 | `WAVE_MAPPER` |
| 采样率 | 44,100 Hz |
| 声道数 | 2（立体声） |
| 位深/编码 | 16-bit PCM，小端有符号 |
| 块对齐 | 4 字节（2 声道 × 2 字节） |
| 平均字节率 | 176,400 字节/秒 |
| 缓冲区 | 3 个缓冲，每个 512 帧 = 2,048 字节 |
| 单缓冲时长 | 约 11.6 ms |
| 总缓冲时长 | 约 34.8 ms |
| 单声源幅度 | 0.16（线性幅度，经距离衰减后再乘） |
| 软限幅 | `tanh(mix * 1.35)` 后转 16-bit（32760 满刻度） |

### 网络端口

| 端口 | 协议/地址 | 归属 | 用途 |
|---|---|---|---|
| 8077 | TCP，`127.0.0.1:8077`，LISTENING | PaperSpace PID 29796 | 本地实体控制 HTTP 桥：`GET /entity/state`、`POST /entity/move|aim|owner` |

- 音频不走网络端口，完全通过本机 WinMM waveOut 输出。
- `Get-NetTCPConnection` 核对 PaperSpace 进程只监听 `127.0.0.1:8077`，未发现其他监听端口。

## 三、窗口输出音频的逻辑

### 1. 主程序集成点（`src/main.cpp`）

- 全局对象：`AudioEngine g_audio;`（第 86 行附近）
- 启动：`const bool audioOk = g_audio.Start();`（第 1490 行附近），随后记录 `[audio] init ok=...`
- 每帧更新：`g_audio.Update(g_scene.Cards(), cam.pos, cam.yaw, g_shellShown);`（第 1788 行附近）
- 退出清理：`g_audio.Stop();`（第 2403 行附近）
- `g_shellShown` 为假（壳隐藏/不在 3D 场景可见状态）时，`active=false`，所有声源目标增益为 0。

### 2. 每帧如何决定“哪个窗口发声、响多大”（`AudioEngine::Update`）

1. 仅在 `active == true` 时遍历所有卡片，只考虑 `capturable` 的窗口卡片。
2. 计算相机位置 `camPos` 到卡片中心 `c.center` 的三维欧氏距离：
   `d = sqrt(dx² + dy² + dz²)`。
3. 超过 `kMaxAudible = 11.0 m` 的卡片直接跳过。
4. 距离衰减：
   - `att = 1 / (1 + (d / 2.2)²)`（参考距离 2.2 m 的平方反比平滑衰减）
   - `edge = 1 - clamp((d - 8.0) / (11.0 - 8.0), 0, 1)`（8–11 m 渐隐）
   - `gain = att × edge × 0.16`；小于 0.002 则丢弃。
5. 按 gain 从大到小排序，取前 `kMaxVoices = 1` 张卡片。
6. 立体声声像：
   - 相机右方向 `right = (cos(yaw), 0, -sin(yaw))`
   - `pan = clamp((dx * right.x + dz * right.z) / d, -0.85, 0.85)`
   - 卡片在视野右侧则右声道更响。
7. 音高：
   - 用窗口 `HWND` 与卡片槽位 `slot` 做哈希，映射到低音区五声音阶 `{0,2,4,7,9,12,14,16,19}` 半音；
   - 基准 C3 = 130.81 Hz，范围约 130–392 Hz；
   - 例如当前日志出现 `146.8 Hz`。
8. 结果写入受互斥锁保护的 `Snapshot`，供音频线程读取。

### 3. 音频线程如何生成和输出 PCM（`AudioEngine::ThreadMain`）

1. 填充 `WAVEFORMATEX`：44.1 kHz、双声道、16-bit PCM，然后 `waveOutOpen(&h, WAVE_MAPPER, ...)`。
2. 准备 3 个 `WAVEHDR` 缓冲，每块 512 帧×2 声道；先写入全零静音并 `waveOutWrite`。
3. 循环检查 `WHDR_DONE`；缓冲播放完后重新填充。
4. 每个缓冲开始时复制一份 `Snapshot`。
5. 对每个声源槽位：
   - `key` 变化时重置相位、LFO、增益为 0，并记录新的频率/声像/LFO；
   - `key == 0` 时目标增益为 0（无活跃窗口则淡出静音）。
6. 逐采样合成（44,100 Hz）：
   - 主振荡器频率 `freq`，副振荡器频率 `freq × 1.0035`（轻微失谐）；
   - 波形 = `sin(phase) + 0.10 × sin(2×phase)`（低音 + 少量二次谐波）；
   - LFO 频率 0.08–0.16 Hz，`env = 0.88 + 0.12 × sin(lfo)`；
   - 增益一阶平滑：`g += (targetGain - g) × 0.0005`（约 45 ms，避免远近变化爆音）；
   - 左右声像等功率：`gl = sqrt((1-pan)/2)`，`gr = sqrt((1+pan)/2)`；左声道用主振荡器，右声道用失谐振荡器；
   - 相位在每个 512 帧缓冲之间保留，保证同一目标持续音不因换 buffer 产生断点。
7. 混音结果经 `tanh(mix × 1.35)` 软限幅后转成 16-bit PCM 写入缓冲，再 `waveOutWrite`。
8. 每 1.5 秒左右写一条日志：`[audio] voices=… loudestGain=… pan=… freq=…`，用于观察距离变化时的增益。

### 4. 当前实现的实际效果与待改进点

- 已做到：单 waveOut 流、单声源（最近窗口）、距离越近增益越大/越远越小、8–11 m 渐隐到零、立体声声像、壳隐藏时静音、增益平滑。
- 仍可能造成“噪声感”的原因：
  - 声音仍是纯正弦 + 二次谐波，不是噪声材质，容易听成“嗡嗡/蜂鸣”；
  - 最近窗口切换时 `slotKey` 变化会把相位重置为 0（虽有约 45 ms 淡入，仍可能产生音色突变）；
  - 没有 40 Hz 以下高通滤波；
  - 距离曲线为 `1/(1+(d/2.2)²)`，近场没有 1.5 m 钳制，远场在 8 m 才开始渐隐。
- 可参考 TRAE 建议继续调整为：噪声材质 + 带通滤波（120–300 Hz，Q≈1.2）+ 0.05–0.15 Hz 慢 LFO；距离改为 `1/(1+0.35·d)` 并加 1.5 m 近场钳制和 10–12 m 远场归零；增益平滑改为约 200 ms；必要时保留最近 3 个声源并错开频段、交叉淡化。

## 四、当前运行状态与文件位置

- 可执行文件：`C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace\build\Release\PaperSpace.exe`
- 运行日志：`C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace\build\Release\paperspace.log`
- 音频引擎源码：
  - `C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace\src\audio_engine.h`
  - `C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace\src\audio_engine.cpp`
- 主程序集成：
  - `C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace\src\main.cpp`
- 当前进程仍在运行，PID 29796；HTTP 桥监听 `127.0.0.1:8077`。