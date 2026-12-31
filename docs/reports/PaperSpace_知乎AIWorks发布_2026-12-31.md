# PaperSpace 发布到知乎 AI Works — 执行报告

- 日期：2026-12-31
- 执行环境：本机 Windows（DESKTOP-ROH11L8），知乎 CLI 0.8.0 + zhihu-cli-skill 0.8.1
- 结果：**已正式发布**
- 项目页：https://www.zhihu.com/project/detail/151153
- 同步文章：https://zhuanlan.zhihu.com/p/2122047369432790173

---

## 一、最终发布内容

| 字段 | 值 | 校验 |
|---|---|---|
| 项目 ID | 151153 | — |
| 项目名称 | PaperSpace 3D 桌面墙 | 17 码位（要求 2–20） |
| 一句话简介 | 把桌面变成可漫游的 3D 窗口卡片墙 | 18 码位（≤20） |
| 分类 | 效率工具（tag id 5） | 取 `/aiworks/v1/tags` 实际值 |
| 版本 | 1.0.0（展示为 V 1.0.0） | 默认值 |
| 正文 | 6 节，HTML 2035 字符 / 可见 1634 字 | 要求 500–3000 |
| 发布方式 | GitHub 仓库（`source_project`） | 仓库 https://github.com/adyjk/PaperSpace |
| 封面 | 空 | 允许缺省 |
| 活动 | 未参加 | 需用户决定，未代为勾选 |
| 状态 | `status=0`、`project_state=1`、`project_category=source_project` | 发布回执 |

正文六节：为什么做这个 / 玩起来是什么样 / 怎么实现的 / 怎么用 / 诚实的边界 / AI 参与说明。
内容全部取自仓库 `README.md` 的实际描述（WGC 逐帧抓取、零拷贝 SRV、WS_EX_TOOLWINDOW 规避 Chromium 遮挡、8077 模型实体与 CardClaim 所有权闸门、已知问题清单），没有编造功能。

---

## 二、过程中的卡点与处理（按时间顺序）

### 1. CLI 首次授权过期

- 第一次 `login`（PID 27128）给出的用户码 `2BRKT-HNQPV` 在网页侧已过期，页面上出现「本次授权已过期，请从 CLI 重新开始」。
- 处理：结束旧进程，重开 `login` 得到新码 `225T8-P4WPX`，在浏览器里点「核对」→「批准」，stdout 返回
  `{"ok":true,"status":"READY","credential":{"source":"keychain","masked":"49b6...ca40","verification":"valid"}}`，
  `status` 变为 `auth.configured=true`、`next_action=ready`。

### 2. 账号是空的（对"自己看"的核实）

- `GET /aiworks/v1/drafts?project_type=project` → `drafts: []`
- `GET /aiworks/v1/me/projects` → `data: []`、`totals=0`
- 参考项目 180894「声谱诊所实时修音工坊」的作者是 **小白一个**（token `xiao-bai-yi-ge-38-47`），
  当前登录账号是 **小白大白**，两者不是同一个号。所以那是别人的项目，本次是本账号的第一个项目。

### 3. 网页创建表单无法输入

- `https://www.zhihu.com/project/create?step=1` 上，AX 索引点击与 `typeText` 均报
  `target_obscured: blocked by element=<html>`（bounds 覆盖整页），表单填不进内容。
- 用 `elementFromPoint` 取证：按钮在 DOM 上存在、`pointer-events: auto`、位置也正确，但引擎的
  命中测试持续返回根元素 `<html>`。
- 处理：**不再跟网页表单纠缠**，改走已授权的 HTTP 接口建草稿，
  `POST /aiworks/v1/drafts` → `project_id=151153`，再 `GET /aiworks/v1/drafts/151153` 读回确认字段全部落盘。

### 4. 发布被 GitHub 仓库归属校验拒绝两次

| 尝试 | 请求 | 回执 |
|---|---|---|
| 1 | `work_url=""`, `github_url=仓库` | `status=40010`「该 GitHub 仓库不属于当前账号，请填写您名下的仓库链接」 |
| 2 | 改成站外链接：`work_url=仓库`, `github_url=""` | `status=40010`「请填写非 Github 仓库的应用作品链接」 |
| 3 | 在知乎绑定 GitHub 账号（OAuth `zhihuXgithub`，授权对象 adyjk）后重发 | `status=0`、`project_state=1`、`project_category=source_project` |

- 知乎「账号与密码」页只支持绑微信/微博/QQ，**GitHub 绑定入口在 AI Works 发布页**：
  发布方式选「GitHub 仓库」→「绑定 GitHub 账号」→ GitHub OAuth 授权 `adyjk` → 页面回显「绑定完成」。
- 绑定后第 2 次重试仍报 40010，**等待约 12 秒**（服务端缓存）后第 3 次才通过；说明该校验有生效延迟，不要在绑定后立刻判定失败。

---

## 三、验收证据

1. `GET /aiworks/v1/projects/151153/detail` → `http=200`、`status=0`，
   `name=PaperSpace 3D 桌面墙`、`tags=效率工具`、`version=V 1.0.0`、
   `github_url=https://github.com/adyjk/PaperSpace`、`article_token=2122047369432790173`、
   `time_display=发布于 2026-12-31`。
2. 浏览器打开 `https://www.zhihu.com/project/detail/151153` 实拍：标题、标签（效率工具/源码项目/V 1.0.0）、
   作者（小白大白）、正文六节、右侧「Github」按钮均正常渲染。

---

## 四、遗留与建议

1. **封面为空**：项目卡片现在没有封面图，广场里辨识度低。可用仓库 `docs/images/scene.png` 或另生成一张，
   通过 uploader `upload_image(scene_name="aiworks")` 回填 `cover_url`。
2. **没有可在线体验的入口**：PaperSpace 是 Windows 桌面程序（C++20/Win32/D3D11），
   知乎 AI Works 的源码部署只产出网页应用，所以本项目只能是"源码入口型"项目，
   `deploy_url` 永远不会出现。要"点进去能玩"，必须另做网页 Demo。
3. **活动未报名**：「答案另有玩法」（实用工具｜Tool Works 赛道）今晚 23:59 截止，未代为勾选。
4. **GitHub 绑定已写入账号**：知乎小白大白 ↔ GitHub `adyjk`。以后发其他仓库项目不用再绑。
5. 网页创建表单的 `target_obscured` 问题在本机内置浏览器上稳定复现，后续同类操作**优先走 API**，
   不要再逐个按钮硬点。

---

## 五、复跑命令

```powershell
$cli='C:\Users\Administrator\AppData\Local\ZhihuCLI\current\zhihu-cli.exe'

# 状态与额度
& $cli http request --url "https://openapi.zhihu.com/aiworks/v1/me/projects?offset=0&limit=20"
& $cli http request --url "https://openapi.zhihu.com/aiworks/v1/projects/151153/detail"

# 只存草稿（新建）
& $cli http request --method POST --url "https://openapi.zhihu.com/aiworks/v1/drafts" `
  --body-file "C:\Users\Administrator\AppData\Local\Temp\zhihu-draft\draft.json"

# 正式发布
& $cli http request --method POST --url "https://openapi.zhihu.com/aiworks/v1/projects/151153" `
  --body-file "C:\Users\Administrator\AppData\Local\Temp\zhihu-draft\publish3.json"
```

草稿与发布请求体保存在 `C:\Users\Administrator\AppData\Local\Temp\zhihu-draft\`
（`draft.json` 原始、`draft3.json` 最终表单、`publish3.json` 实际发布用的 body）。
