# openJiuwen 社区 Issue / PR 草稿（犀照_刑侦全流程AI办案中枢）

> 说明：以下为提交给 openJiuwen 社区的 4 条 Issue 草稿 + 2 条 PR/文档/模板改进建议草稿，均用中文撰写。
> **已提交（2026-12-20）**：4 条 Issue + 2 条文档 PR 已提交至 `openJiuwen-ai/skillhub`（Issue #366–#369、PR #370–#371），链接见文末“回填记录”，并已同步到 `ecosystem_report.md` 2.2 节与答辩 PPT 第 17 页。
>
> **补充（2026-12-20）**：另向 JiuwenSwarm 官方仓库 `openJiuwen-ai/jiuwenswarm` 提交 Issue #16396 与 PR #16397（Windows stdio MCP UTF-8 编码说明 + 纯标准库 MCP 示例），见回填记录 7–8。

---

## Issue 1：skillhub CLI 文档补充 Windows 路径与版本号约束说明

**标题**：`[文档] skillhub CLI 在 Windows 下的路径写法与版本号格式约束建议补充说明`

**背景**

我们团队在 Windows 11 + git-bash 环境下使用 `skillhub` CLI 发布 Skill 时遇到几处文档未明确说明的细节：

1. Windows 路径含中文、空格或反斜杠时，命令行容易因未加引号或路径转义被截断/解析失败（例如 `E:\yixiang\犀照_完整交付\...` 在 bash 中需要写成正斜杠并加引号）。
2. 资产版本号必须为 `x.y.z` 三段式（如 `1.0.0`），文档未显式说明 `1.0`、`v1.0.0` 等写法是否被接受，以及 `SKILL.md` 的 `version` 与发布参数不一致时的行为。
3. 发布前缺少对 frontmatter 的本地预检提示，常见错误（如 YAML 中 `version: 1.0` 被解析为浮点数、`description` 含冒号未加引号）要到上传阶段才暴露。

**复现步骤**

1. 在 Windows + git-bash 中进入含中文目录的 Skill 文件夹。
2. 执行 `skillhub` 发布命令（参考当前文档示例，文档示例均为 Linux/macOS 路径）。
3. 使用含中文/反斜杠的未加引号路径，或使用 `1.0` / `v1.0.0` 作为版本号，观察报错信息与文档说明是否一致。

**建议**

- 在 CLI 文档的“快速开始”章节增加 Windows（PowerShell 与 git-bash）路径示例，明确建议：
  - 使用正斜杠或对含中文/空格路径加双引号；
  - 在 git-bash 下设置 `PYTHONIOENCODING=utf-8` 或将终端切换为 UTF-8（`chcp 65001`）。
- 明确版本号规则：必须为 `x.y.z` 三段式；`SKILL.md` 与发布参数的版本号不一致时的取用规则。
- 在错误信息中给出修复提示（例如“请将 version 写为 \"1.0.0\" 这样的 x.y.z 字符串并加引号”）。

**期望行为**

- 文档覆盖 Windows 两种 Shell 的可直接复制示例；
- CLI 对非法版本号在参数解析阶段即报错并提示合法格式；
- 路径解析失败时错误信息包含实际收到的路径字符串，便于排查。

**标签建议**：文档 / Windows / CLI / good first issue

**提交后回填**：将 Issue 链接填入下方“回填记录”第 1 行，并同步至 `README.md` 的“发布记录”备注列（如在“发布记录”表下新增“社区反馈”小表）。

---

## Issue 2：SKILL.md 模板与 Hub 预检增加 YAML 字段类型（author / 版本 / 描述）加引号提醒与校验

**标题**：`[增强] SKILL.md 模板与发布预检增加 YAML 字符串加引号的提醒与校验（避免 author/version 被解析为数字等非字符串类型）`

**背景**

编写 openJiuwen 生态资产（Skill / SwarmSkill / Plugin）时，frontmatter 与 `plugin.yaml` 是 YAML 1.1 解析。实践中容易踩坑：

- `author: 12345` 会被解析成整数，`author: 1.0` 会被解析成浮点数；
- `description: 说明: 包含冒号` 未加引号会解析失败；
- `compatibility: { python: >=3.9 }` 中的 `>` 在 YAML 中有特殊含义；
- `version: 1.0` 不是三段式且可能被解析为数值。

犀照团队在准备「刑侦卷宗六维审查」SwarmSkill（`roles` 含 6 个中文 `description`）与「数字取证基础工具包」Plugin（`plugin.yaml` 中 `metadata.author`、`compatibility.python`）时，不得不手工核对 `author: "xizhao-team"`、`version: "1.0.0"` 是否需要引号，容易遗漏。

**复现/验证**

1. 复制官方 SKILL.md 模板，将 `author` 填为纯数字或把 `version` 写为 `1.0`，或写一个含 `: ` 的中文 `description`。
2. 发布到 Hub 或在本地以 YAML 解析器加载，观察字段类型变成 int/float 或解析失败。

**建议**

1. 在 SKILL.md / plugin.yaml 模板中对所有字符串字段统一加双引号（中文说明、版本号、作者、兼容性约束），并在模板注释中写明原因。
2. 在 Hub 发布页与 CLI（如有 `validate`）增加前置校验：检测 frontmatter 字段的 YAML 类型，发现 `version` 非 `x.y.z` 字符串、`author` 非字符串、`tags` 非数组时给出明确修复提示（含正确示例）。
3. 在文档的“撰写规范”中增加“YAML 字段类型速查表”（字段 / 期望类型 / 正确示例 / 错误示例）。

**期望行为**

- 使用官方模板新建资产时不会因引号问题踩坑；
- 发布前即可获得字段类型校验反馈，减少审核退回；
- 文档可检索到中文内容与 YAML 引号规范的一站式说明。

**标签建议**：增强 / 文档 / Skill 模板 / 开发者体验

**提交后回填**：将 Issue 链接填入下方“回填记录”第 2 行，并同步到团队复赛材料的“社区贡献”清单。

---

## PR / 文档改进建议草稿

**标题**：`docs: 补充 SKILL.md 模板 YAML 字符串引号规范、Windows 示例与资产自检清单`

**类型**：文档类 PR（如社区接受模板改动，可附带对 `templates/SKILL.md` 与 `docs/publishing.md` 的最小修改）

**变更背景**

结合 Issue 1 / Issue 2 的反馈，整理一份可直接合入的文档与模板改进：

1. `SKILL.md` 模板 frontmatter 统一为带引号写法，并补充注释：
   ```yaml
   ---
   name: my-skill-name            # 小写字母、数字、连字符
   description: "技能用途与使用时机说明（含中文时务必加引号）"
   version: "1.0.0"               # 必须为 x.y.z 三段式字符串
   display_name: "技能中文名"
   tags: ["tag1", "tag2", "中文标签"]
   author: "your-team"            # 加引号，避免被解析为数字/布尔等类型
   license: "Apache-2.0"
   ---
   ```
2. 在“发布到 Agentic Hub”文档中新增“Windows 环境说明”小节：
   - git-bash 使用正斜杠路径并对中文/空格路径加引号，示例：`python scripts/deadline.py --input "E:/.../file.pcap"`；
   - 设置 `PYTHONIOENCODING=utf-8` 或 `chcp 65001` 避免中文输出乱码；
   - 网页端发布 Skill 时选择**整个资产文件夹**而非单个 `SKILL.md`。
3. 新增“发布前自检清单”：
   - [ ] `name` 为小写连字符，且与目录名一致（Plugin 内层目录名等于 `plugin.yaml` 的 `name`）；
   - [ ] `version` 为 `x.y.z` 字符串，`SKILL.md` / `plugin.yaml` / `manifest.json` 三处一致；
   - [ ] 所有字符串字段已加引号（`author`、`version`、`description`、`compatibility.python` 等）；
   - [ ] SwarmSkill 的 `roles` 每项含 `name` 与 `description`；
   - [ ] Plugin 内层 `manifest.json` 含 `package_type: "plugin"`、`id`、`skills`、`tools`、`rails`、`mcps`，且 `tools[].entry` 指向的文件存在；
   - [ ] 本地测试脚本全部通过，示例数据已脱敏，附许可证与免责声明。

**示例 diff（文档片段）**

```diff
-version: 1.0.0
-author: your-team
-description: 这里写描述
+version: "1.0.0"          # 必须 x.y.z 三段式字符串
+author: "your-team"       # 加引号，避免 YAML 解析为非字符串类型
+description: "这里写描述；含中文、冒号或特殊符号时务必加双引号"
```

**验证方式**

- 按修改后的模板分别创建一个 Skill 与一个 Plugin 目录，在 Windows（git-bash 与 PowerShell）和 Linux 下执行阅读验证与本地自测；
- 用 YAML 解析器确认 frontmatter 所有字段类型为预期类型（`version`/`author` 为 str，`tags` 为 list）。

**提交后回填**：将 PR 链接填入下方“回填记录”第 3 行，并在 `README.md`“发布记录”下方补充“社区 PR”一行。

---

## Issue 3：Connector 资产建议提供 manifest `actions` 标准清单与离线自测约定

**标题**：`[Feature] Connector 资产建议标准化 actions 表（connector.yaml + manifest.json）与 --self-test 本地自测约定`

**背景**

Connector 需要连接内网/本机 REST 业务系统，各项目的动作命名、鉴权头、错误格式差异大，Agent 侧难以统一发现与调度；同时评审与社区用户期望“开箱可验证”。

**建议**

1. 在 Hub 连接器规范中增加 `manifest.json` 的 `actions` 表字段（name/method/path/params/body/description），供 Agent 自动生成 Function-Calling 工具定义；
2. 约定连接器入口支持 `invoke(action, **kwargs)` 统一分发与 `--self-test` 离线 mock 自测（不依赖真实业务服务）；
3. 文档给出“任意本地 REST 系统 → Connector”的最小模板（yaml 配置 + 单文件标准库实现 + 测试）。

**参考实现**：犀照团队贡献的 `xizhao-case-api`（`connectors/xizhao-case-api/`，14 项 mock 自测通过）。

---

## PR 2（文档/模板建议）：Expert 与 Expert Team 资产模板及统一交接 Schema 说明

**标题**：`docs: 补充 Expert / Expert Team 资产模板与多专家统一交接 Schema（含 human_review_required 护栏示例）`

**背景**

专家团（Expert Team）在并行分派、交接数据格式、冲突复核与置信度校准上缺少统一约定，不同团队各自定义，WorkSwarm 难以直接复用。

**建议**

1. 在 Hub 文档增加 `expert.yaml`（`kind: expert`：能力范围、硬约束、输入输出 Schema、依赖 Skill/Connector）与 `team.yaml`（`kind: expert-team`：leader/members/role_file/protocol/handoff_schema）字段说明；
2. 推荐统一的 handoff JSON：`{role, dimension, findings[{dimension,severity,issue,basis,suggestion,confidence}], notes, confidence}`；
3. 对审核/法律/医疗等高风险领域建议强制 `human_review_required: true` 护栏并在输出 Schema 中声明。

**参考实现**：犀照团队贡献的 `legal-case-reviewer`（Expert）与 `case-six-dim-team`（Expert Team，1 Lead + 6 专家，含交接与合并报告示例）。

---

## 回填记录（提交后填写）

| 序号 | 类型 | 标题摘要 | 链接 | 提交日期 | 状态 |
| --- | --- | --- | --- | --- | --- |
| 1 | Issue | skillhub/agentichub CLI Windows 路径、版本号约束与发布前预检说明 | [#366](https://github.com/openJiuwen-ai/skillhub/issues/366) | 2026-12-20 | 已提交（open） |
| 2 | Issue | SKILL.md / plugin.yaml 模板与预检增加 YAML 字符串加引号提醒与校验 | [#367](https://github.com/openJiuwen-ai/skillhub/issues/367) | 2026-12-20 | 已提交（open） |
| 3 | PR | docs(zh): 补充 YAML 引号规范、Windows 发布示例与发布前自检清单 | [#370](https://github.com/openJiuwen-ai/skillhub/pull/370) | 2026-12-20 | 已提交（open） |
| 4 | Issue | Connector 资产标准化 manifest actions 表与 --self-test 离线自测约定 | [#368](https://github.com/openJiuwen-ai/skillhub/issues/368) | 2026-12-20 | 已提交（open） |
| 5 | PR | docs(zh): 补充 Expert / Expert Team 资产模板与统一交接 Schema 约定 | [#371](https://github.com/openJiuwen-ai/skillhub/pull/371) | 2026-12-20 | 已提交（open） |
| 6 | Issue | 资产发布校验与文档提示：SwarmSkill roles[].id 必填、外层/内层版本一致、网页端选整个目录 | [#369](https://github.com/openJiuwen-ai/skillhub/issues/369) | 2026-12-20 | 已提交（open） |
| 7 | Issue | （openJiuwen-ai/jiuwenswarm）[Windows] stdio MCP 子进程默认 GBK 输出导致连接失败，建议文档补充 UTF-8 环境变量与示例 | [#16396](https://github.com/openJiuwen-ai/jiuwenswarm/issues/16396) | 2026-12-20 | 已提交（open） |
| 8 | PR | （openJiuwen-ai/jiuwenswarm）docs(mcp): 补充 Windows stdio UTF-8 编码说明并新增纯标准库 MCP 示例 examples/mcp_xizhao_case_api | [#16397](https://github.com/openJiuwen-ai/jiuwenswarm/pull/16397) | 2026-12-20 | 已提交（open，CLA 已通过） |

> **GitCode（AtomGit 主仓）镜像（2026-12-20，账号 xiangdanglan）**：skillhub Issue #336–#339（对应 1/2/4/6）、PR !383（对应 3）、PR !384（对应 5）；jiuwenswarm Issue #8672（对应 7）、PR !12900（对应 8）。均 open、mergeable。

> 已回填位置：① 本表；② `ecosystem_report.md` 2.2 节；③ `contributions/README.md` / `生态资产贡献/README.md` 发布记录；④ 答辩 PPT 第 17 页。PR 对应分支：`quangeshouyou:docs/yaml-windows-selfcheck`（#370）、`quangeshouyou:docs/expert-team-handoff-schema`（#371）；如评审期间被合入或收到回复，可按需补充。
