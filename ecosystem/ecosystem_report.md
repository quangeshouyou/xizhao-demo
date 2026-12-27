> 截至 2026-12-29 审核状态：Agentic Hub 生态资产共 **28 项全部处于上线状态**（Skill 9 / SwarmSkill 4 / Plugin 12 / Connector 1 / Expert 1 / Expert Team 1，覆盖官方全部六类）；2026-12-27/28 滚动提交的新版本中 **19 项已通过审核生效**（case-autopilot-orchestration、case-role-debate、case-swarm-investigation、dossier-six-dim-review、dossier-six-dim-review-swarm、emergency-signal-localization 1.1.4、equipment-swarm-kit、hash-chain-audit、legal-case-reviewer、legal-deadline-cn、meeting-audio-transcribe-kit、photo3d-recon-kit、photo3d-scene-reconstruction、police-equipment-orchestration、scene-semantic-kit、sign-language-3d-avatar、sign-language-3d-kit、surveillance-video-investigation、testimony-scene-examination），**9 项审核中**（case-insight-kit、case-memory-kit、case-six-dim-team、digital-forensics-kit、signal-localization-kit 1.1.1、spacetime-reachability-kit、surveil-video-analysis-kit、testimony-scene-verifier、xizhao-case-api），0 项被拒，旧版本保持可用。社区 Issue/PR 共 **29 条**（skillhub 11 Issue + 10 PR；jiuwenswarm 2 Issue + 2 PR；agent-core 2 Issue + 2 PR，其中 2026-12-24 新增 8 条真实代码 Issue + 9 个真实代码 PR）。

# 生态使用与贡献说明

> 适用版本：犀照 v7.0.2 / 闻简 v1.0.2（包含现场 3D 户型图与区域匹配、统一语义智能层、节点级主动建议、动态现场还原与记录级全量语义工具）。
> 团队：犀照_刑侦全流程AI办案中枢　作品：犀照 · 刑侦全流程 AI 办案中枢　赛道：设备互联

## 一、生态使用情况

### 1.1 使用的 openJiuwen 框架能力

| openJiuwen 能力 | 在犀照中的用途 | 对应文件 |
|---|---|---|
| agent-core（工具 / Function Calling 注册与调度） | 把犀照本机 8766 主 API 的案件、Agent 对话、业务 Agent 运行、反思复核、办案待办、用量能力封装为 7 个标准 Function-Calling 工具，供 Agent 在多步任务中调用本机真实业务能力 | `ecosystem/integration/openjiuwen/xizhao_bridge.py`、`openjiuwen_xizhao_demo.py`、`tools_schema.json`（2026-12-20 以 openjiuwen 0.1.23 真实运行，见 1.4） |
| JiuwenSwarm / WorkSwarm（Leader + Teammates 多角色协作） | 卷宗六维审查：Leader 读取案件总览并分派任务，6 个 Teammates（程序/证据/期限/文书/一致性/七何要素）并行调用犀照 `/agent/chat` 输出结构化审查发现，Leader 汇总为《卷宗六维审查报告》并写入办案待办；并已用 **workswarm 0.2.10（JiuwenSwarm 运行时）集群模式**真实跑通 Leader + 7 Teammates 自动拆任务/并行审查/汇总（见 1.4） | `xizhao_bridge.py::run_six_dim_review`、`SIX_DIM_ROLES`、`ecosystem/contributions/hub-packs/xizhao-case-api/connector_mcp.py`（MCP stdio 服务）；与 Agentic Hub SwarmSkill `dossier-six-dim-review` 角色定义一致、`ecosystem/contributions/swarm-skills/dossier-six-dim-review-swarm/`（JiuwenSwarm 原生 SwarmSkill，见 1.4.2） |
| Agentic Hub 生态资产复用 | 六维审查、法定期限计算、哈希链审计、数字取证工具包以标准 Skill / SwarmSkill / Plugin 形态沉淀，可供 WorkSwarm 或其他项目复用 | `ecosystem/contributions/` |

**集成深度说明**：生态适配桥不是文档或架构图上的装饰，而是 DEMO 中「卷宗六维审查」这一核心业务场景的实际执行链路：每个角色的审查任务都真实调用犀照 8766 的 `/case/overview`、`/agent/chat`，结果汇总后再通过 `/agent/todos` 写入犀照办案待办并同步到闻简手机端；AI 输出受犀照护栏与人工复核约束（见 `docs/architecture.md` 第 8 节、`docs/technical_solution.md` 第 6 章）。

### 1.2 接入方式及调用链路

```
WorkSwarm / JiuwenSwarm Leader
  │  读取 tools_schema.json（7 个 Function-Calling 工具）
  │  按六维审查 SwarmSkill 角色分派任务
  ├─► XizhaoToolkit.call("xizhao_case_overview", {"case_id": "A2026-00001"})
  ├─► 6 × XizhaoToolkit.call("xizhao_agent_chat", {"message": 角色提示词, "case_id": ...})
  │        └─ XizhaoClient（注入 X-Sync-Token / X-Auth-Token）
  │              └─ HTTP → 犀照 8766 主 API（Windows 版或鸿蒙电脑版，同端口同 API 同令牌）
  │                    └─ 18 业务 Agent / 知识图谱 / 卷宗审查 / 案件记忆
  ├─► Leader 汇总 findings → Markdown 报告（xizhao_bridge.render_six_dim_report）
  └─► XizhaoToolkit.call("xizhao_add_todo", ...) → 犀照 /agent/todos → 同步闻简端办案待办
```

**接入代码**（与 Agent 对象集成时）：

```python
from xizhao_bridge import XizhaoClient, XizhaoToolkit, register_to_openjiuwen, run_six_dim_review

client = XizhaoClient("http://127.0.0.1:8766", sync_token="<X-Sync-Token>")
client.login("admin", "<password>")
toolkit = XizhaoToolkit(client)

# 方式 A：注册到 openJiuwen agent-core / JiuwenSwarm 风格 Agent（提供 register_tool/add_tool 时生效）
register_to_openjiuwen(agent, toolkit)

# 方式 B：直接把 toolkit.TOOLS（=tools_schema.json）作为 Function-Calling 工具定义传给模型，执行器用 toolkit.call
# 方式 C：直接运行 Leader + 6 角色卷宗六维审查
result = run_six_dim_review(client, "A2026-00001", write_todos=True)
print(result["report_markdown"])
```

### 1.3 使用生态能力前后的效果或效率变化

| 维度 | 未使用 openJiuwen 生态 | 使用 openJiuwen 生态后 |
|---|---|---|
| 多角色审查编排 | 需在单一对话中串行要求模型“依次扮演 6 个角色”，角色视角互相污染、难以结构化汇总 | Leader + 6 独立角色会话并行调用犀照 `/agent/chat`，按维度隔离输出并汇总为结构化报告，产物可直接转办案待办 |
| 工具接入 | 模型编排器无法直接调用犀照业务能力，需要人工复制粘贴案件材料 | `tools_schema.json` + `XizhaoToolkit` 一次接入 7 个真实业务工具（案件总览/对话/业务 Agent/反思/待办/用量），模型可在多步任务中自动调用本机系统 |
| 能力复用 | 通用能力（期限计算、哈希链审计、取证解析）只服务本项目 | 沉淀为 Agentic Hub 全部 6 类标准资产（2 Skill + 1 SwarmSkill + 2 Plugin + 1 Connector + 1 Expert + 1 Expert Team），可在 WorkSwarm/其他项目直接复用 |
| 结果闭环 | 审查结果停留在对话文本 | 审查发现经 `/agent/todos` 写入犀照待办并同步闻简端，办案人员人工复核处置，全链路可追溯 |

> 说明：以上为定性对比（当前 DEMO 阶段未做大规模 A/B 定量评测）；适配桥自测 11 项通过，openJiuwen agent-core 与 JiuwenSwarm 集群模式均已在本机真实运行（见 1.4）。

### 1.4 真实运行验证（openJiuwen agent-core 0.1.23 实测，2026-12-20）

我们不仅提供适配桥，还用 openJiuwen 官方 PyPI 包 **`openjiuwen==0.1.23`（agent-core）** 在本机真实跑通：`ecosystem/integration/openjiuwen/openjiuwen_xizhao_demo.py` 通过 `openjiuwen.core.foundation.tool.LocalFunction / ToolCard` 将 7 个犀照工具 + `xizhao_six_dim_review` 注册进 `openjiuwen.core.single_agent.ReActAgent`，由 `Runner.run_agent` 驱动（Python 3.12.8，provider=OpenAI 兼容 DeepSeek `deepseek-chat`，犀照 7.0.2 本机 8766 真实后端）：

| 实测任务 | ReAct 过程（openJiuwen 自动规划/调用） | 耗时 | 证据文件（`ecosystem/integration/openjiuwen/evidence/`） |
|---|---|---|---|
| 案件总览 | iteration 1 并发调用 `xizhao_list_cases`、`xizhao_case_overview` → iteration 2 结构化汇报（证据 4/文书 3/期限 1/人员 0、现场标注 15、监控 EV-0001 已封存等） | **2.3s** | `run_overview.log`、`overview_result.txt`、`openjiuwen_react_overview.png` |
| 卷宗六维审查 | iteration 1 调用 `xizhao_six_dim_review`（Leader+6 角色真实调用 `/agent/chat`）→ iteration 2 自动再调 `xizhao_case_overview` 复核 → iteration 3 汇总 6 条最高风险发现（证据保管链缺失、立案决定书草稿却已移送、拘留期限早于立案 2 天、现场模型尺寸冲突、七何要素缺支撑、组卷缺件） | **100.5s**（3 轮） | `run_sixdim.log`、`sixdim_result.txt`、`openjiuwen_sixdim_review.png` |
| 适配桥直接 CLI 复核 | `xizhao_bridge.py --swarm-review A2026-00001` → 6 角色 Markdown 报告 6568 字符 | — | `swarm_review_A2026-00001.md` |

- 复现：`pip install openjiuwen`（Python 3.11+）；`export DEEPSEEK_API_KEY=...`（环境变量，不写入代码）；`python openjiuwen_xizhao_demo.py --base http://127.0.0.1:8766 --sync-token <X-Sync-Token> --user admin --password Admin@123456 --case-id A2026-00001 --mode all`。
- 实测同时发现并修复 `xizhao_bridge.py` 与真实后端的协议差异（`/auth/login` 需 `X-Sync-Token`；`/agent/chat` 主字段 `text`、`/agent/run` 接收 `agents[]`+`reason`），`--self-test` 11 项仍通过。
- 说明：`openjiuwen_*.png` 为依据真实运行日志与结果文件逐行渲染的终端输出图，原始日志见同目录 `.log`。


#### 1.4.1 JiuwenSwarm（WorkSwarm 0.2.10）集群模式真实运行（2026-12-20）

除 agent-core 单 Agent 外，我们还用 JiuwenSwarm 官方运行时 **`workswarm==0.2.10`**（PyPI，JiuwenSwarm 后端，官方代码仓 <https://github.com/openJiuwen-ai/jiuwenswarm>）在本机真实跑通了完整「TeamLeader + 7 名 Teammates → 7 任务看板」集群模式：

- **接入**：`~/.jiuwenswarm/config/config.yaml` 的 `mcp.servers` 注册 stdio MCP 服务 `xizhao-case-api`（指向 `ecosystem/contributions/hub-packs/xizhao-case-api/connector_mcp.py`，10 个工具，纯标准库）→ 真实犀照 7.0.2 本机 8766 后端；实测中修复了 Windows 子进程管道默认 GBK 导致 MCP 客户端 UTF-8 解码失败的问题（`connector_mcp.py` 强制 `sys.stdout.reconfigure(encoding='utf-8')` + 配置 `PYTHONIOENCODING/PYTHONUTF8`）。
- **运行**：`jiuwenswarm-start all`（AgentServer 18092 / WebChannel 19000 / Gateway 19001 / Web UI 5173）→ Web UI **集群模式**（模型 `deepseek-chat`、权限完全访问权限）输入指令「请调用 xizhao-case-api 工具读取犀照办案系统中案件 A2026-00001 的真实数据，然后按卷宗六维审查分维度给出主要问题、风险清单与补正建议，并注明仅作办案辅助、须人工复核」。
- **实测（20:58 ~ 21:06，约 8 分钟）**：TeamLeader 自主组建 **7 名成员**（案件数据读取专员 → 程序 / 证据 / 期限与文书 / 一致性 / 七何要素审查专家 → 审查报告汇总专家），拆分为 **7 个任务**（底稿 → 五维并行 → 汇总，带依赖 DAG），**任务 7/7 完成、执行进度 100%**；日志 `Executing tool` 共 **234 次**（read_file 36、powershell 32、bash 29、view_task 28、write_file 27、tool_call 19、send_message 8、spawn_teammate 7…），其中**真实 MCP `xizhao-case-api` 调用 19 次**（`case_overview` / `list_cases` / `usage` / `health` / `request`）；成员经 MCP 读取真实案件数据后产出 **7 份 Markdown**（底稿 16.6 KB + 五份维度审查 + 最终报告）。
- **最终交付件**：`evidence/jiuwenswarm_report_A2026-00001.md`（《卷宗六维审查报告》**67.4 KB / 534 行**）——全篇三档数据可得性标注（有明细可核 / 仅有计数无明细 / 完全无数据）、明确「接口未返回明细 ≠ 卷宗缺件」、跨维度高/中/低风险清单与优先补正建议，并声明仅作办案辅助、须人工复核；发现 `case.created_at` 与 `EV-0001.collected_at` 秒级同值、三条 3DGS 重建描述雷同、事件 `seq 133→39` 断档 94 条、“存在缺件”等问题。
- **证据文件**：`evidence/jiuwenswarm_report_A2026-00001.md`、`jiuwenswarm_dim1_procedure.md` ~ `jiuwenswarm_dim6_sevenw.md`、`jiuwenswarm_raw_case_data.md`、`jiuwenswarm_ui_running.png`（集群模式运行中，进度 75%）、`jiuwenswarm_ui_done.png`（完成态 7/7 100%）、`jiuwenswarm_run.log`（脱敏日志摘录）、`jiuwenswarm_summary.txt`（汇总）。API Key 仅存在本机 `~/.jiuwenswarm/config/.env`，未写入任何证据文件（已校验）。

#### 1.4.2 JiuwenSwarm 原生 SwarmSkill（团队技能）真实运行（2026-12-21）

在 1.4.1 的基础上，把「卷宗六维审查」进一步按 **JiuwenSwarm 官方 SwarmSkill 规范**（`docs/zh/SwarmSkills.md`：`SKILL.md` + `roles/*.md` + `workflow.md` + `bind.md` + `dependencies.yaml`）沉淀为团队技能包 **`dossier-six-dim-review-swarm`**（`kind: swarm-skill`；7 个角色：coordinator + case-data-reader + 程序 / 证据 / 期限与文书 / 一致性 / 七何要素五名审查专家；依赖 `xizhao-case-api` 的 6 个 MCP 工具；含“不得脑补”“不得把接口未返回写成缺件”“仅作办案辅助、须人工复核”等护栏）：

- **官方校验**：`validate_swarmskill.py` → `[PASS] 0 warning(s), 0 error(s)`；
- **安装与识别**：放入 `~/.jiuwenswarm/agent/workspace/skills/` 后，Web UI「技能 → 我的技能」显示为「团队技能 · 本地：卷宗六维审查团队技能（犀照·刑侦办案）」；
- **真实运行**（2026-12-21 21:34~21:42，约 7.5 分钟，Web UI 集群模式，`deepseek-chat`）：TeamLeader 按技能角色组建 7 名成员（case-data-reader、procedure-reviewer、evidence-reviewer、deadline-document-reviewer、consistency-reviewer、seven-w-reviewer、report-integrator），**7/7 任务完成、进度 100%**；日志 `Executing tool` 共 191 次（其中 `skill_tool` 16 次确认技能包被实际加载；`tool_call` 39 次经 MCP 调用 `xizhao-case-api`：`case_overview` 8、`request` 26、`list_cases` 2、`usage` 2、`health` 1）；产出《A2026-00001 数据底稿》+ 五维 findings JSON + **《卷宗六维审查报告》55,526 字节 / 349 行**（含首尾免责声明、三档数据可得性标注、专家表述冲突保留两说清单、跨维度风险清单、优先补正建议、数据限制与审查局限）；
- **Hub 提交（2026-12-21）**：已作为独立 SwarmSkill 资产 **`dossier-six-dim-review-swarm`** 提交至 openJiuwen Agentic Hub（2026-12-27 新版本 1.0.1 已通过）（asset_id `876cd8e59f14451fbe3bd94088e4172d`，已通过审核并上线（生态资产总数现为 28 项）；资产页 https://agentichub.openjiuwen.com/skills/876cd8e59f14451fbe3bd94088e4172d ）。
- **证据文件**：`evidence/jiuwenswarm_swarmskill_*`（报告、底稿、五份 findings JSON、UI 完成态截图、页面文本、脱敏日志、汇总）；技能包源码：`ecosystem/contributions/swarm-skills/dossier-six-dim-review-swarm/`。

## 二、生态贡献情况

### 2.1 贡献的生态资产

源码与测试副本位于 `ecosystem/contributions/`，覆盖官方鼓励的全部贡献方向（Skill / SwarmSkill / Plugin / Connector / Expert / Expert Team 六类资产 + issue/PR），符合 openJiuwen Agentic Hub 资产格式规范（Skill：根目录 `SKILL.md`；SwarmSkill：`kind: swarm-skill` + `roles`；Plugin：外层 `plugin.yaml` + 内层 `manifest.json` + 工具代码；Connector：`connector.yaml` + `manifest.json` + `connector.py`；Expert：`expert.yaml` + `manifest.json` + `EXPERT.md`；Expert Team：`team.yaml` + `manifest.json` + `TEAM.md` + `members/`）。

| 资产名 | 类型 | 功能与适用场景 | 复用价值 | 本地验证 | 发布链接 |
|---|---|---|---|---|---|
| `legal-deadline-cn`（中国刑事办案期限计算） | Skill | 传唤/拘传、继续盘问、刑事拘留（3+1~4 日 / 30 日）、审查批捕 7 日、逮捕后侦查羁押 2+1+2+2 个月、取保 12 个月、监视居住 6 个月等期限计算；输出节点、剩余时间、是否超期与 T-72h/24h/12h/4h 预警；附 `references/legal_rules.md` 法条依据 | 法律/公安/合规/案件管理类 Agent 可直接复用；纯 Python 标准库，离线可用 | `test_deadline.py` 23 PASS | [已发布](https://agentichub.openjiuwen.com/skills/822e827f573349c19a216465acc08d25) |
| `hash-chain-audit`（哈希链审计） | Skill | 追加写 SHA-256 哈希链记录、校验完整性、导出报告；实现 `append` / `verify` / `export` CLI 与模块接口 | 任何需要防篡改操作留痕的 Agent / 合规审核场景 | `test_hash_chain.py` 17 PASS（含 payload/action/删行/插行篡改定位） | [已发布](https://agentichub.openjiuwen.com/skills/3c4ae8a51ec74f209108ca4a5dc420f4) |
| `dossier-six-dim-review`（卷宗六维审查） | SwarmSkill | 6 角色协作审查卷宗：程序、证据、期限、文书、一致性、七何要素；含角色定义、审查清单、输出 Schema、合并去重与置信度规则、报告模板与护栏 | 多专家协作审查模式可复用于任何文档/合规审查任务（替换角色与清单即可） | 与 `run_six_dim_review` 流程对应，mock 端到端验证 6 角色 + 报告 | [已发布](https://agentichub.openjiuwen.com/skills/dfaa97958fe248efb76cdd0bc0356368) |
| `digital-forensics-kit`（数字取证基础工具包） | Plugin（tools） | 4 个纯 Python 标准库工具：`file_hash`（SHA-256/MD5）、`pcap_summary`（经典 PCAP 解析：协议分布/Top 会话/Top 端口，支持生成示例）、`archive_inventory`（ZIP/APK 清单与关键文件识别）、`timestamp_convert`（Unix 秒/毫秒、Windows FILETIME、Chrome 时间、OLE 日期互转） | 数字取证/安全分析/证据固定等 Agent 的通用基础工具；输出统一 JSON | `test_kit.py` 24 PASS | [已发布](https://agentichub.openjiuwen.com/assets/4fc1bd245107453587b57c5e2d4f08bc) |
| `meeting-audio-transcribe-kit`（会议音轨提取与转写工具包） | Plugin | 会议录音/现场视频音轨提取为 16kHz 单声道 WAV 并调用语音识别转写（extract_audio_wav / transcribe_wav / meeting_audio_transcribe），源自犀照桌面端与闻简鸿蒙端已落地的音轨提取转写能力 | 会议/审讯/现场视频一键转写通用底座；WAV 纯标准库、视频经 ffmpeg | `test_kit.py` 19 PASS（含 mock /voice/asr） | [已发布](https://agentichub.openjiuwen.com/assets/1f6d15a648c649a99080174d7d756453) |
| `xizhao-case-api`（刑侦办案 API 连接器） | Connector | 标准 REST 连接器：封装犀照 8766 主 API 的 9 个标准动作（health/login/cases/overview/chat/run/reflect/todos/usage）+ 通用 request，双令牌鉴权、错误归一、`invoke` 分发；可作为任意本地 REST 系统接入 openJiuwen 的连接层模板 | 案件管理/工单/CRM/OA 等本地 REST 系统接入 Agent 的通用连接范式；配置即用、可离线自测 | `test_connector.py` 14 PASS（内置 mock HTTP 服务） | [已发布](https://agentichub.openjiuwen.com/assets/9667120640f14d18b1a7b4d569c67af1) |
| `legal-case-reviewer`（刑侦卷宗法制审核专家） | Expert | 单专家六维法制审核：程序/证据/期限/文书/一致性/七何要素，输入输出 JSON Schema + 硬约束护栏（不定罪/不测谎/不编造法条/人工复核），声明依赖 Skill 与 Connector | 法治审核/合规审查/文档质检类专家可直接加载或作为角色模板更换领域 | 输入输出示例与 JSON Schema 校验通过（`examples/`） | [已发布](https://agentichub.openjiuwen.com/assets/b537c1a80edf497187b7a13917921b29) |
| `case-six-dim-team`（刑侦卷宗六维审查专家团） | Expert Team | 法制科长 Lead + 6 名领域专家并行审查、统一交接 Schema、合并去重与置信度校准、输出报告与待办建议；与 SwarmSkill `dossier-six-dim-review` 角色一致 | 多专家协作审查团队模板（合规/风控/质量评审可替换成员迁移） | 交接示例 + 合并报告示例；与适配桥 `run_six_dim_review` 端到端对应 | [已发布](https://agentichub.openjiuwen.com/assets/fc6c1c28f6ba4fdb83479f28c792bb38) |
| `sign-language-3d-avatar`（手语 3D 数字人） | Skill | 中文句子按通用手语语序转写为 gloss（时间/地点前置、虚词省略、疑问/否定表情、人名地名拼音指语），驱动 3D 二次元数字人逐词连续手语演示（36 词 3D 动作扩展 + 指语回退），支持手语识别/语音/文字双向沟通与词典导入校验；/sign/lang 双端真实大模型实测 | 无障碍沟通、手语教学/翻译、AI 数字人演示类 Agent 通用流程模板 | `/sign/lang` 双端实测；sign_sentence 2641 断言；test_kit 18 PASS | 已上线：https://agentichub.openjiuwen.com/skills/00d6c79dfc5b42d99d1d0bba34fbeb86 |
| `sign-language-3d-kit`（手语 3D 数字人工具包） | Plugin（tools） | 3 个纯标准库工具：`validate_gloss`、`fingerspell`、`dict_validate` | 手语/无障碍/词表管理类 Agent 的离线校验底座 | `test_kit.py` 18 PASS | 已上线：https://agentichub.openjiuwen.com/assets/b701ac5b9555400198c0cfddd978d52b |
| `case-role-debate`（蜂群专案组） | SwarmSkill | 六角色（侦查/法医/痕检/法制/检察/辩护）基于真实候选材料独立研判 + 主持裁决（争议/共识/待核实/下一步），强反幻觉 | 多角色辩论/研判/审查类多智能体模板 | `/swarm/debate` 双端实测 | 已上线：https://agentichub.openjiuwen.com/skills/fda6be33880d4074818be4a15aacb789 |
| `case-autopilot-orchestration`（Auto-Pilot 跨模块编排） | Skill | 一句话→规划 1~4 步只读能力→真实执行→汇总报告+审计；禁止写操作 | 多只读分析能力系统的“一句话编排”通用技能 | `/autopilot/plan` 1.2s、`/autopilot/run` 5.3s 双端实测 | 已上线：https://agentichub.openjiuwen.com/skills/50c27261cbed47d7bfe852791d89cb80 |
| `spacetime-reachability-kit`（时空可达性核验工具包） | Plugin（tools） | 时空可达性推理（时间/位置解析、速度阈值判定、多主体同现） | 轨迹核验/监控串联/时间线分析通用算法工具 | `test_kit.py` 8 PASS | 已上线：https://agentichub.openjiuwen.com/assets/1db000b7d0964e1b8dace79ab345b578 |
| `emergency-signal-localization`（应急无线信号定位） | Skill | 闻简扫描星闪/蓝牙 BLE/Wi-Fi/GNSS → 上报犀照后端做 RSSI→距离、锚点自校准、双机圆交会/多站加权最小二乘、指纹 kNN、GNSS 投影、生命探测融合，输出位置/置信半径/方位/水平距离/垂直高差/速度矢量/轨迹预测/CPA-TCPA 风险与雷达；支持 `/sigloc/nl` 自然语言语义指令与大模型诊断修整（仅调参数、坐标由确定性求解器给出） | 应急搜救、消防、室内外人员/设备搜寻类 Agent 的全流程技能模板；纯 Python 算法 + REST 契约可离线复用 | `/sigloc/solve`、`/sigloc/nl`、墙体/稳健/网格融合/测距等 v2 后端 26 项实测；双端构建安装并安装至手机与鸿蒙电脑 | 已上线（v1.0.0、v1.1.0 均 APPROVED，latest 1.1.0）：https://agentichub.openjiuwen.com/skills/19532d875b404935af52cae785b82de9 |
| `signal-localization-kit`（应急无线信号定位工具包） | Plugin（tools） | 3 个纯标准库工具：`rssi_localize`（RSSI→距离/锚点最小二乘自校准/双站圆交会/多站 Gauss-Newton 加权最小二乘）、`fingerprint_match`（指纹 top-k 加权 kNN，证据不足拒绝猜测）、`arpa_cpa`（速度/航向/预测 + CPA/TCPA 风险） | 搜救/消防/室内定位/轨迹预测类 Agent 的通用离线算法底座（含 `fusion_tracker` 稳健融合跟踪） | `test_kit.py` 23 PASS | 已上线（v1.0.0、v1.1.0 均 APPROVED，latest 1.1.0）：https://agentichub.openjiuwen.com/assets/2eacbf0010134b808b4e5182a7298d7a |
| `police-equipment-orchestration`（警用装备智能调度） | Skill | 21 类警用装备（PDA/记录仪/布控球/无人机/机器狗/无人船/生命探测/热成像/AR/脚环/肩灯/PDT/警车/检测/取证/UWB/网关）统一接入；语义调度（白名单校验）、蜂群任务（含刑侦全流程 13 步）、HTTP/TCP/RTSP 探测/队列驱动、健康巡检、生命探测→信号定位与证据/保管链/线索/待办联动 | 警用/应急多设备智能体通用流程技能 | 后端 v2/v3 回归与 29+ 项实测通过 | 已上线（v1.0.0 APPROVED）：https://agentichub.openjiuwen.com/skills/a2ae33725bad4bea9cb354ae088ad2d4 |
| `equipment-swarm-kit`（警用装备智能中枢工具包） | Plugin（tools） | 5 个纯标准库工具：`equip_catalog`/`equip_plan`/`equip_sim`/`equip_linkage`/`equip_health` | 多设备智能体规划、白名单校验、虚拟预演、健康巡检与全流程联动草稿通用底座 | `test_kit.py` 19 PASS | 已上线（v1.0.0 APPROVED）：https://agentichub.openjiuwen.com/assets/8eb6e6c1303b42a5a7962db4fee838ac |

#### 2.1.1 28 项资产最新版本与审核状态（截至 2026-12-29）

| 资产名 | 类型 | 最新提交版本 | 审核状态 | 资产链接 |
| --- | --- | --- | --- | --- |
| `legal-deadline-cn`（中国刑事办案期限计算） | Skill | 1.0.1 | 已通过（新版 1.0.1 生效） | https://agentichub.openjiuwen.com/skills/822e827f573349c19a216465acc08d25 |
| `hash-chain-audit`（哈希链审计） | Skill | 1.0.1 | 已通过（新版 1.0.1 生效） | https://agentichub.openjiuwen.com/skills/3c4ae8a51ec74f209108ca4a5dc420f4 |
| `dossier-six-dim-review`（卷宗六维审查） | SwarmSkill | 1.0.1 | 已通过（新版 1.0.1 生效） | https://agentichub.openjiuwen.com/skills/dfaa97958fe248efb76cdd0bc0356368 |
| `digital-forensics-kit`（数字取证基础工具包） | Plugin（tools） | 1.0.1 | 审核中（新版 1.0.1，旧版保持在线） | https://agentichub.openjiuwen.com/assets/4fc1bd245107453587b57c5e2d4f08bc |
| `meeting-audio-transcribe-kit`（会议音轨提取与转写工具包） | Plugin（tools） | 1.0.1 | 已通过（新版 1.0.1 生效） | https://agentichub.openjiuwen.com/assets/1f6d15a648c649a99080174d7d756453 |
| `xizhao-case-api`（刑侦办案 API 连接器） | Connector | 1.0.1 | 审核中（新版 1.0.1，旧版保持在线） | https://agentichub.openjiuwen.com/assets/9667120640f14d18b1a7b4d569c67af1 |
| `legal-case-reviewer`（刑侦卷宗法制审核专家） | Expert | 1.0.1 | 已通过（新版 1.0.1 生效） | https://agentichub.openjiuwen.com/assets/b537c1a80edf497187b7a13917921b29 |
| `case-six-dim-team`（刑侦卷宗六维审查专家团） | Expert Team | 1.0.1 | 审核中（新版 1.0.1，旧版保持在线） | https://agentichub.openjiuwen.com/assets/fc6c1c28f6ba4fdb83479f28c792bb38 |
| `sign-language-3d-avatar`（手语 3D 数字人） | Skill | 1.0.0 | 已通过（新版 1.0.0 生效） | https://agentichub.openjiuwen.com/skills/00d6c79dfc5b42d99d1d0bba34fbeb86 |
| `sign-language-3d-kit`（手语 3D 数字人工具包） | Plugin（tools） | 1.1.0 | 已通过（新版 1.1.0 生效） | https://agentichub.openjiuwen.com/assets/b701ac5b9555400198c0cfddd978d52b |
| `case-role-debate`（蜂群专案组） | SwarmSkill | 1.0.1 | 已通过（新版 1.0.1 生效） | https://agentichub.openjiuwen.com/skills/fda6be33880d4074818be4a15aacb789 |
| `case-autopilot-orchestration`（Auto-Pilot 跨模块编排） | Skill | 1.0.1 | 已通过（新版 1.0.1 生效） | https://agentichub.openjiuwen.com/skills/50c27261cbed47d7bfe852791d89cb80 |
| `spacetime-reachability-kit`（时空可达性核验工具包） | Plugin（tools） | 1.0.1 | 审核中（新版 1.0.1，旧版保持在线） | https://agentichub.openjiuwen.com/assets/1db000b7d0964e1b8dace79ab345b578 |
| `emergency-signal-localization`（应急无线信号定位） | Skill | 1.1.4 | 已通过（新版 1.1.4 生效） | https://agentichub.openjiuwen.com/skills/19532d875b404935af52cae785b82de9 |
| `signal-localization-kit`（应急无线信号定位工具包） | Plugin（tools） | 1.1.1 | 审核中（新版 1.1.1，旧版保持在线） | https://agentichub.openjiuwen.com/assets/2eacbf0010134b808b4e5182a7298d7a |
| `police-equipment-orchestration`（警用装备智能调度） | Skill | 1.0.0 | 已通过（新版 1.0.0 生效） | https://agentichub.openjiuwen.com/skills/a2ae33725bad4bea9cb354ae088ad2d4 |
| `equipment-swarm-kit`（警用装备智能中枢工具包） | Plugin（tools） | 1.0.1 | 已通过（新版 1.0.1 生效） | https://agentichub.openjiuwen.com/assets/8eb6e6c1303b42a5a7962db4fee838ac |
| `case-insight-kit`（案件健康度与串并研判工具包） | Plugin（tools） | 1.0.1 | 审核中（新版 1.0.1，旧版保持在线） | https://agentichub.openjiuwen.com/assets/8cdd28a318e641a1b9bc50d7bd3e5cf4 |
| `case-memory-kit`（案件长期记忆与检索工具包） | Plugin（tools） | 1.0.1 | 审核中（新版 1.0.1，旧版保持在线） | https://agentichub.openjiuwen.com/assets/7d55bbc8527340c09ad6bc9d7ec3970e |
| `dossier-six-dim-review-swarm`（卷宗六维审查蜂群版） | SwarmSkill | 1.0.1 | 已通过（新版 1.0.1 生效） | https://agentichub.openjiuwen.com/skills/876cd8e59f14451fbe3bd94088e4172d |
| `photo3d-recon-kit`（照片/视频 3DGS 重建工具包） | Plugin（tools） | 1.0.1 | 已通过（新版 1.0.1 生效） | https://agentichub.openjiuwen.com/assets/a6877d011d56494f8c7a996b869d58bb |
| `photo3d-scene-reconstruction`（多角度照片/视频 3D 场景重建） | Skill | 1.0.1 | 已通过（新版 1.0.1 生效） | https://agentichub.openjiuwen.com/skills/8faf1c0c29a94cc98f1553ad8178db77 |
| `scene-semantic-kit`（3D 场景语义操控工具包） | Plugin（tools） | 1.0.1 | 已通过（新版 1.0.1 生效） | https://agentichub.openjiuwen.com/assets/35d2a89e78a34551a13f69b1a3d6c574 |
| `surveillance-video-investigation`（监控视频线索研判） | Skill | 1.0.1 | 已通过（新版 1.0.1 生效） | https://agentichub.openjiuwen.com/skills/cd4770d43e904870979436c04901e5bf |
| `surveil-video-analysis-kit`（监控视频线索分析工具包） | Plugin（tools） | 1.0.1 | 审核中（新版 1.0.1，旧版保持在线） | https://agentichub.openjiuwen.com/assets/2faaa3296b034196a92e44b55fd59b4e |
| `testimony-scene-examination`（言景核验（证言×3D 现场）） | Skill | 1.0.1 | 已通过（新版 1.0.1 生效） | https://agentichub.openjiuwen.com/skills/bb032e21116a4a98a8c658aea8509140 |
| `testimony-scene-verifier`（言景核验工具包） | Plugin（tools） | 1.0.1 | 审核中（新版 1.0.1，旧版保持在线） | https://agentichub.openjiuwen.com/assets/30dfbfee4d734e6796ef900062963724 |
| `case-swarm-investigation`（案件蜂群深度研判） | SwarmSkill | 1.0.1 | 已通过（新版 1.0.1 生效） | https://agentichub.openjiuwen.com/skills/8b4c3f01d9d141bfa6e4e8e2462e7cb5 |

**发布状态（2026-12-29 更新）**：全部 **28 项**资产均处于上线状态（openJiuwen Agentic Hub，账号 quangeshouyou；Skill 9 / SwarmSkill 4 / Plugin 12 / Connector 1 / Expert 1 / Expert Team 1，覆盖官方全部六类）。2026-12-27/28 提交的新版本中 **19 项已通过审核生效**、**9 项审核中**（0 项被拒），旧版本持续在线可用；各资产最新版本与审核状态见 2.1.1 总表。链接格式：Skill / SwarmSkill 为 `skills/<id>`，其余为 `assets/<id>`。

**2026-12-29 审核复核**：账号 quangeshouyou（publisher 109675478）名下 28 项资产均为 `moderation_status=APPROVED`、`publish_result=publish_success`（全部在线）；新一轮版本：19 项新版已通过（含 `emergency-signal-localization` 1.1.4、`sign-language-3d-kit` 1.1.0、`police-equipment-orchestration` 1.0.0、`sign-language-3d-avatar` 1.0.0 等），9 项新版审核中（`case-insight-kit`、`case-memory-kit`、`case-six-dim-team`、`digital-forensics-kit`、`signal-localization-kit` 1.1.1、`spacetime-reachability-kit`、`surveil-video-analysis-kit`、`testimony-scene-verifier`、`xizhao-case-api`），0 项被拒。

**第四批精炼原创（2026-12-24 提交，已通过审核并上线）**：5 项高质量资产（`sign-language-3d-avatar`、`sign-language-3d-kit`、`case-role-debate`、`case-autopilot-orchestration`、`spacetime-reachability-kit`）与项目真实使用强相关、通用可复用；均于 2026-12-24 通过审核并上线（APPROVED / publish_success）。

**第五批原创（2026-12-24 提交，2026-12-25 审核通过上线）**：2 项高质量资产（`emergency-signal-localization` v1.1.0、`signal-localization-kit` v1.1.0）围绕应急无线信号定位（星闪/蓝牙/Wi-Fi/GNSS 多机交叉、指纹 kNN、生命探测融合、ARPA CPA/TCPA 预测、语义交互）自研落地，已通过审核并上线（APPROVED / publish_success）。

**第六批原创（2026-12-24 提交，2026-12-25 审核通过上线）**：`police-equipment-orchestration`（Skill）与 `equipment-swarm-kit`（Plugin，19 PASS）沉淀警用装备智能中枢：21 类装备目录与动作白名单、语义调度（模型只规划、C 侧白名单校验）、蜂群任务（含刑侦全流程 13 步）、HTTP/TCP/RTSP 探测/离线队列驱动、健康巡检，以及生命探测/热成像→信号定位融合、抓拍/检测/取证→证据保管链、证件/发现点→线索时间线、复核待办与告警事件；已通过审核并上线（APPROVED / publish_success）。

**资产统计（2026-12-29 复核）**：**28 项全部已上线**——Skill × 9、SwarmSkill × 4、Plugin × 12、Connector × 1、Expert × 1、Expert Team × 1，覆盖官方 6 类生态资产方向；第四批本地自测 `sign-language-3d-kit` 18 PASS、`spacetime-reachability-kit` 8 PASS，第五批本地自测 `signal-localization-kit` 23 PASS（v1.1.0 新增融合跟踪测试），第六批本地自测 `equipment-swarm-kit` 19 PASS；此前 97 项断言通过（期限 23 + 哈希链 17 + 取证 24 + 会议音轨 19 + 连接器 14），另有生态适配桥自测 11 项通过。

此外，另按 **JiuwenSwarm 原生 SwarmSkill 规范**沉淀了团队技能包 `dossier-six-dim-review-swarm`（7 角色 + workflow/bind/dependencies；官方校验 PASS；集群模式真实运行见 1.4.2），源码在 `ecosystem/contributions/swarm-skills/dossier-six-dim-review-swarm/`（尚未单独发布为 Hub 资产，可随时发布）。

**发布方式**（详见 `ecosystem/contributions/README.md`）：
- 网页端：登录 openJiuwen Agentic Hub（GitCode/GitHub）→「+ 发布」选择 Skill / SwarmSkill / 插件，选择对应文件夹（含根级 `SKILL.md` 或 `plugin.yaml` + 同名内层 `manifest.json`）→ 版本号 `1.0.0` → 提交审核；
- CLI：`openjiuwen-plugin publish <资产目录> --plugin-version 1.0.0`（市场地址 `https://agentichub.openjiuwen.com`）。

### 2.2 issue / PR

**已提交（2026-12-20）**：4 条 Issue + 2 条文档 PR 已提交至 `openJiuwen-ai/skillhub`（账号 quangeshouyou），原文见 `ecosystem/contributions/issue_pr草稿.md`：

| 类型 | 标题 | 状态 / 链接 |
|---|---|---|
| Issue | skillhub/agentichub CLI 在 Windows 下的路径写法、版本号约束与发布前预检说明建议补充 | [已提交 #366](https://github.com/openJiuwen-ai/skillhub/issues/366) |
| Issue | SKILL.md / plugin.yaml 模板与发布预检增加 YAML 字符串加引号的提醒与校验 | [已提交 #367](https://github.com/openJiuwen-ai/skillhub/issues/367) |
| PR / 文档改进 | docs(zh): 补充 YAML 字符串引号规范、Windows 发布示例与发布前自检清单 | [已提交 PR #370](https://github.com/openJiuwen-ai/skillhub/pull/370) |
| Issue | Connector 资产建议标准化 manifest actions 表与 --self-test 离线自测约定 | [已提交 #368](https://github.com/openJiuwen-ai/skillhub/issues/368) |
| PR / 模板 | docs(zh): 补充 Expert / Expert Team 资产模板与统一交接 Schema 约定（含 human_review_required 护栏示例） | [已提交 PR #371](https://github.com/openJiuwen-ai/skillhub/pull/371) |
| Issue | 资产发布校验与文档提示：SwarmSkill `roles[].id` 必填、外层/内层版本一致、网页端选择整个资产目录 | [已提交 #369](https://github.com/openJiuwen-ai/skillhub/issues/369) |
| Issue | 插件（agent-plugin）tools[] 两种声明方式说明与发布前校验：多工具脚本插件 file/entry 缺失应至少提示 | [已提交 #388](https://github.com/openJiuwen-ai/skillhub/issues/388) |
| PR / 文档 | docs(zh): Agent 资产文档补充插件 tools[] 两种声明方式与多工具插件发布前自检清单 | [已提交 PR #389](https://github.com/openJiuwen-ai/skillhub/pull/389) |
| Issue | POST /api/v1/plugins 提交 Skill / SwarmSkill 时 display_name 回显为 asset_name（未采用表单/frontmatter 中文名） | [已提交 #393](https://github.com/openJiuwen-ai/skillhub/issues/393) |
| PR / 文档 | docs(zh): 新增「资产发布自检清单」（Skill/SwarmSkill/插件打包布局、自测与提交校验） | [已提交 PR #394](https://github.com/openJiuwen-ai/skillhub/pull/394) |

> PR #370 分支：`quangeshouyou:docs/yaml-windows-selfcheck`；PR #371 分支：`quangeshouyou:docs/expert-team-handoff-schema`；均为仅文档改动，供社区评审合入。

**已提交至 `openJiuwen-ai/jiuwenswarm`（JiuwenSwarm 官方运行时仓库，2026-12-20）**：1 条 Issue + 1 个示例/文档 PR（账号 quangeshouyou）：

| 类型 | 标题 | 状态 / 链接 |
|---|---|---|
| Issue | [Bug/Docs][Windows] stdio MCP 子进程默认 GBK 输出导致连接失败（UnicodeDecodeError → mcp server add failed），建议文档补充 UTF-8 环境变量与示例 | [已提交 #16396](https://github.com/openJiuwen-ai/jiuwenswarm/issues/16396) |
| PR / 示例 + 文档 | docs(mcp): 补充 Windows stdio UTF-8 编码说明并新增纯标准库 MCP 示例 `examples/mcp_xizhao_case_api`（中英文文档 + 连接器 / MCP 服务 / 配置示例 / README 共 4 个新文件） | [已提交 PR #16397](https://github.com/openJiuwen-ai/jiuwenswarm/pull/16397)（license/cla 已通过，等待评审） |

> PR #16397 分支：`quangeshouyou:docs/mcp-windows-utf8-example`；来源为我们在 Windows 上真实挂载 MCP 服务时踩到的编码问题（见 1.4.1 实测）。社区 Issue / PR 合计（2026-12-20 批次）：**5 Issue + 3 PR**；含 2026-12-24 代码 PR 后合计 **15 Issue + 14 PR = 29 条**。

**2026-12-24 新增：8 条真实代码 Issue + 9 个真实代码 PR（非文档，均含修复/功能代码与单元测试）**

| 仓库 | 类型 | 标题 | 链接 |
|---|---|---|---|
| skillhub | PR | fix(publish): keep display_name for simple skill publishes（Fixes #393；表单 > frontmatter > name，含 3 项测试） | [PR #397](https://github.com/openJiuwen-ai/skillhub/pull/397) |
| skillhub | Issue | plugin.yaml / SKILL.md frontmatter duplicate YAML keys are silently overwritten | [#398](https://github.com/openJiuwen-ai/skillhub/issues/398) |
| skillhub | PR | fix(cli): reject duplicate keys in plugin.yaml and SKILL.md frontmatter（严格 SafeLoader + 行号 + `<<` 合并兼容 + 4 项测试） | [PR #399](https://github.com/openJiuwen-ai/skillhub/pull/399) |
| skillhub | Issue | manifest.json / mcp.json validate fails when saved with UTF-8 BOM (Windows) | [#400](https://github.com/openJiuwen-ai/skillhub/issues/400) |
| skillhub | PR | fix(cli): accept UTF-8 BOM in manifest.json, mcp.json and plugin.yaml（3 项测试） | [PR #401](https://github.com/openJiuwen-ai/skillhub/pull/401) |
| skillhub | Issue | validate() should explain YAML scalar type mismatches with copyable quoting examples | [#402](https://github.com/openJiuwen-ai/skillhub/issues/402) |
| skillhub | PR | feat(cli): explain YAML scalar type mismatches with quoting examples（4 项测试） | [PR #403](https://github.com/openJiuwen-ai/skillhub/pull/403) |
| skillhub | Issue | load_json_object_file rejects manifest.json / mcp.json saved with UTF-8 BOM | [#404](https://github.com/openJiuwen-ai/skillhub/issues/404) |
| skillhub | PR | fix(import): accept UTF-8 BOM in imported JSON declarations（2 项测试） | [PR #405](https://github.com/openJiuwen-ai/skillhub/pull/405) |
| skillhub | Issue | SKILL.md frontmatter parser accepts malformed fences and diverges from server validator | [#406](https://github.com/openJiuwen-ai/skillhub/issues/406) |
| skillhub | PR | fix(cli): require exact SKILL.md frontmatter fences like the server parser（6 项测试） | [PR #407](https://github.com/openJiuwen-ai/skillhub/pull/407) |
| agent-core | Issue | StdioClient fails on non-UTF-8 child output: no encoding config, strict decode on Windows | [#4392](https://github.com/openJiuwen-ai/agent-core/issues/4392) |
| agent-core | PR | fix(mcp): support stdio encoding and UTF-8 defaults for Windows children（透传 encoding、Windows 默认 replace + PYTHONIOENCODING/PYTHONUTF8、5 项测试；关联 jiuwenswarm #16396） | [PR #4393](https://github.com/openJiuwen-ai/agent-core/pull/4393) |
| agent-core | Issue | load_manifest / load_mcp_config reject JSON declarations saved with UTF-8 BOM (Windows) | [#4394](https://github.com/openJiuwen-ai/agent-core/issues/4394) |
| agent-core | PR | fix(extension): accept UTF-8 BOM in manifest.json and package mcp.json（2 项测试） | [PR #4395](https://github.com/openJiuwen-ai/agent-core/pull/4395) |
| jiuwenswarm | Issue | ACP subprocess env does not enable Python UTF-8 mode; Chinese output becomes mojibake | [#17053](https://github.com/openJiuwen-ai/jiuwenswarm/issues/17053) |
| jiuwenswarm | PR | fix(acp): default Python subprocesses to UTF-8 on Windows（profile env 可覆盖，3 项测试） | [PR #17054](https://github.com/openJiuwen-ai/jiuwenswarm/pull/17054) |

> 上述 Issue/PR 与犀照实际使用强相关：Windows 中文环境下发布 Skill/插件、YAML 引号与重复键、UTF-8 BOM、stdio MCP / ACP 子进程中文字符编码；所有修复均包含可运行单元测试（skillhub CLI 完整测试 103+6 项通过）。
> 旧 Issue 同步补充了修复 PR 说明：#393 → PR #397、#367 → PR #403/#399/#401/#405、#369 → PR #403/#399/#407、#366 → PR #403/#401、jiuwenswarm #16396 → agent-core #4392/#4393 与 #17053/#17054。

**GitCode / AtomGit 主仓镜像（2026-12-20 已同步，账号 xiangdanglan）**：官方《贡献指南》以 GitCode 为主仓，同一批贡献已同步至 `gitcode.com/openJiuwen/...`（均 open、mergeable）：

| 仓库 | 类型 | GitCode 编号 / 链接 | 对应 GitHub |
|---|---|---|---|
| openJiuwen/skillhub | Issue ×4 | [#336](https://atomgit.com/openJiuwen/skillhub/issues/336) · [#337](https://atomgit.com/openJiuwen/skillhub/issues/337) · [#338](https://atomgit.com/openJiuwen/skillhub/issues/338) · [#339](https://atomgit.com/openJiuwen/skillhub/issues/339) | #366–#369 |
| openJiuwen/skillhub | PR ×2 | [!383](https://atomgit.com/openJiuwen/skillhub/merge_requests/383) · [!384](https://atomgit.com/openJiuwen/skillhub/merge_requests/384) | #370 / #371 |
| openJiuwen/jiuwenswarm | Issue ×1 | [#8672](https://atomgit.com/openJiuwen/jiuwenswarm/issues/8672) | #16396 |
| openJiuwen/jiuwenswarm | PR ×1 | [!12900](https://atomgit.com/openJiuwen/jiuwenswarm/merge_requests/12900) | #16397 |

> 说明：社区同步机器人会把 GitHub PR 自动镜像成 GitCode MR（`openjiuwen-sync`，含 `github-mirror` 标签）——skillhub #370 / #371 ↔ **!383 / !384**，jiuwenswarm #16397 ↔ **!12900**；我们在 GitCode 直提的 !385 / !386 因与先创建的镜像内容一致，已按“以先提交者为准”去重关闭（!12902 与 !12900 同源），实际在评审队列中的是 !383 / !384 / !12900（均 CLA 通过、CI 通过或运行中）。
>
> Fork：`xiangdanglan/skillhub`、`xiangdanglan/jiuwenswarm`；分支与 GitHub 完全一致（`docs/yaml-windows-selfcheck`、`docs/expert-team-handoff-schema`、`docs/mcp-windows-utf8-example`）。GitCode 主仓 + GitHub 镜像双平台合计：**6 Issue + 4 PR 已提交**（同一内容各平台 1 份）。

### 2.3 使用说明与调用示例

```bash
# 法定期限计算 Skill
python ecosystem/contributions/skills/legal-deadline-cn/scripts/deadline.py \
  --measure criminal_detention --start 2026-12-10T09:00:00 --extend 4 --now 2026-12-19T10:00:00

# 哈希链审计 Skill
python ecosystem/contributions/skills/hash-chain-audit/scripts/hash_chain.py append --file chain.jsonl \
  --actor admin --action evidence.register --payload '{"evidence":"E-001","sha256":"..."}'
python ecosystem/contributions/skills/hash-chain-audit/scripts/hash_chain.py verify --file chain.jsonl

# 数字取证工具包（Plugin tools）
python ecosystem/contributions/plugins/digital-forensics-kit/digital-forensics-kit/tools/file_hash.py --input <file>
python .../tools/pcap_summary.py --make-sample sample.pcap && python .../tools/pcap_summary.py --input sample.pcap
python .../tools/archive_inventory.py --input app.apk
python .../tools/timestamp_convert.py --input 1700000000

# 刑侦办案 API 连接器（Connector，离线 mock 自测 14 项；真实环境填 X-Sync-Token）
python ecosystem/contributions/connectors/xizhao-case-api/test_connector.py
# 真实服务：python ecosystem/contributions/connectors/xizhao-case-api/connector.py --base http://127.0.0.1:8766 --token <X-Sync-Token> --user admin --password <pwd> --action cases --limit 5

# 专家 / 专家团：角色定义与交接 Schema 见 experts/legal-case-reviewer/EXPERT.md 与 expert-teams/case-six-dim-team/TEAM.md（示例见各自 examples/）

# 卷宗六维审查 SwarmSkill：角色与流程见 SKILL.md；运行时由 openJiuwen 适配桥执行
python ecosystem/integration/openjiuwen/xizhao_bridge.py --self-test
```

**生态资产开源合规**：全部资产为团队原创，无第三方代码；建议以 Apache-2.0 许可发布。数据示例均为脱敏/模拟数据，不含真实公民个人信息与密钥。

**声明**：本作品中的 AI 输出仅作办案辅助，须经办案人员人工复核后方可使用，不构成鉴定意见、测谎结论或情绪识别结论。
