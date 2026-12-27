# openJiuwen agent-core 真实接入运行证据（2026-12-20）

## 运行环境

- **openjiuwen 0.1.23**（PyPI 官方包，openJiuwen agent-core SDK）
- Python 3.12.8
- Model：`deepseek-chat`（openjiuwen `provider=OpenAI`，`api_base=https://api.deepseek.com`）
- 被调系统：犀照桌面端 7.0.2 本机 `http://127.0.0.1:8766` 主 API（演示案件库）
- 鉴权：`X-Sync-Token`（犀照预置同步令牌）+ `admin` 登录

## 真实运行命令（API Key 由环境变量 `DEEPSEEK_API_KEY` 传入，不写入代码/文件）

```bash
# ① 案件总览任务：openJiuwen ReActAgent 自动规划 → 调用犀照工具 → 输出
python openjiuwen_xizhao_demo.py --base http://127.0.0.1:8766 --sync-token <X-Sync-Token> \
    --user admin --password Admin@123456 --case-id A2026-00001 --mode overview

# ② 卷宗六维审查任务：ReActAgent 调用 xizhao_six_dim_review（Leader + 6 角色）→ 复核 → 汇总
python openjiuwen_xizhao_demo.py --base http://127.0.0.1:8766 --sync-token <X-Sync-Token> \
    --user admin --password Admin@123456 --case-id A2026-00001 --mode sixdim
```

## 真实运行结果

### ① 案件总览任务 — 2.3 秒（ReAct 2 轮）

- ReAct iteration 1：自动并发调用 `xizhao_list_cases {"limit":50}`、`xizhao_case_overview {"case_id":"A2026-00001"}`
- ReAct iteration 2：输出结构化汇报（案件库 4 起；A2026-00001 已移送/高危；证据 4、文书 3、期限 1、人员 0；监控 EV-0001 已封存 + 3 件 3DGS 重建文件；现场标注 15 条；并提示须人工复核）
- 文件：`overview_result.txt`、`run_overview.log`、`openjiuwen_react_overview.png`

### ② 卷宗六维审查任务 — 100.5 秒（ReAct 3 轮）

- ReAct iteration 1：调用 `xizhao_six_dim_review {"case_id":"A2026-00001"}`（内部：Leader + 6 角色各真实调用犀照 `/agent/chat` 一次，约 100s）
- ReAct iteration 2：自动再调 `xizhao_case_overview` 核对案件总览
- ReAct iteration 3：汇总 6 条最高风险发现并按角色维度标注：证据保管链缺失、立案决定书 DRAFT 而案件已 TRANSFERRED、拘留期限早于立案 2 天、现场模型尺寸 122m 与 0m 冲突、七何要素缺支撑、组卷“存在缺件”
- 文件：`sixdim_result.txt`、`run_sixdim.log`、`openjiuwen_sixdim_review.png`

### ③ 适配桥直接 CLI：Leader + 6 角色报告

```
python xizhao_bridge.py --base http://127.0.0.1:8766 --sync-token <X-Sync-Token> \
    --user admin --password Admin@123456 --swarm-review A2026-00001 --out swarm_review_A2026-00001.md
```
生成 6568 字符《卷宗六维审查报告》（`swarm_review_A2026-00001.md`，6 个角色真实审查内容）。

## 说明

- `openjiuwen_react_overview.png` / `openjiuwen_sixdim_review.png` 为依据真实运行日志与结果文件（`run_*.log`、`*_result.txt`）逐行渲染的终端输出图，内容与日志一致；原始日志见同目录 `.log` 文件。
- 实测过程中发现并修复 `xizhao_bridge.py` 与真实后端的协议差异：`/auth/login` 需携带 `X-Sync-Token`；`/agent/chat` 主字段为 `text`、`/agent/run` 接收 `agents[]` + `reason` + `trigger`。修复后 `python xizhao_bridge.py --self-test` 仍为 `SELF-TEST PASS 11 checks`。
- 全部 AI 输出仅作办案辅助，须由办案人员人工复核；不构成鉴定意见、测谎结论或定罪结论。


---

# 附：JiuwenSwarm（WorkSwarm 0.2.10）集群模式真实运行证据（2026-12-20）

> 与上面的 `openjiuwen` agent-core SDK 单 Agent（ReActAgent）实测并列：本节记录 **JiuwenSwarm / WorkSwarm 官方运行时** 的 Leader + Teammates 集群模式真实运行一次「卷宗六维审查」的完整证据。

## 运行环境

- **workswarm 0.2.10**（PyPI 官方包，JiuwenSwarm 后端；`pip install workswarm`，装在独立 Python 3.12.8 环境）
- 初始化：`jiuwenswarm-init` → 工作区 `~/.jiuwenswarm`（`config.yaml` + `.env`，API Key 仅存在本机 `.env`，不入库）
- 启动：`jiuwenswarm-start all` → AgentServer 18092 / WebChannel 19000 / Gateway HTTP 19001 / Web UI http://localhost:5173
- Model：`deepseek-chat`（`.env`：`MODEL_PROVIDER=OpenAI`、`ENDPOINT_PROFILE=deepseek`、`API_BASE=https://api.deepseek.com`）
- 被调系统：犀照桌面端 7.0.2 本机 `http://127.0.0.1:8766`（真实后端 + 演示案件库）

## 接入方式（MCP stdio 服务）

`~/.jiuwenswarm/config/config.yaml` 的 `mcp.servers` 注册 stdio MCP 服务 `xizhao-case-api`，指向本仓库 `connector_mcp.py`（纯标准库 JSON-RPC，10 个工具）：

```yaml
mcp:
  servers:
    - name: xizhao-case-api
      enabled: true
      transport: stdio
      command: "C:/Users/Administrator/AppData/Local/Programs/Python/Python310/python.exe"
      args: ["<repo>/ecosystem/contributions/hub-packs/xizhao-case-api/connector_mcp.py"]
      env:
        XIZHAO_BASE: "http://127.0.0.1:8766"
        XIZHAO_SYNC_TOKEN: "<X-Sync-Token>"
        XIZHAO_USER: "admin"
        XIZHAO_PASSWORD: "<password>"
        PYTHONIOENCODING: "utf-8"
        PYTHONUTF8: "1"
```

> 实测踩坑与修复：Windows 子进程管道 stdout 默认 GBK，JiuwenSwarm MCP 客户端按 UTF-8 严格解码会抛 `UnicodeDecodeError` 导致 `mcp server add failed`。已在 `connector_mcp.py` 的 `main()` 中 `sys.stdout.reconfigure(encoding='utf-8')` 并在配置里加 `PYTHONIOENCODING=utf-8` / `PYTHONUTF8=1`，修复后连接成功。

## 运行方式：Web UI 集群模式

1. 打开 http://localhost:5173 → 新建任务 → 模式切换为 **集群模式**（模型 `deepseek-chat`，权限：完全访问权限）
2. 输入指令：

   > 请调用 xizhao-case-api 工具读取犀照办案系统中案件 A2026-00001（威海港口仓库盗窃案）的真实数据，然后按卷宗六维审查（程序、证据、期限、文书、一致性、七何要素）分维度给出主要问题、风险清单与补正建议，并注明仅作办案辅助、须人工复核。

3. TeamLeader 自主规划并组建 **7 名成员**、拆分 **7 个任务**（看板依赖 DAG：`case-fetch → 五维并行审查 → final-report`），全部由 JiuwenSwarm 运行时调度至 7/7 完成、执行进度 100%。

## 真实运行结果（2026-12-20 20:58 ~ 21:06，约 8 分钟）

| 项目 | 实测值 |
|---|---|
| 团队 | 犀照卷宗六维审查小队：team-leader + 7 名 Teammate（case-data-reader、procedure-reviewer、evidence-reviewer、deadline-doc-reviewer、consistency-reviewer、seven-w-reviewer、report-integrator） |
| 任务看板 | 7 / 7 完成，执行进度 100% |
| 工具执行总次数（日志 `Executing tool` 行） | 234 次（read_file 36、powershell 32、bash 29、view_task 28、write_file 27、tool_call 19、claim_task 14、list_files 14、send_message 8、spawn_teammate 7…） |
| 真实 MCP `xizhao-case-api` 调用 | 19 次：`case_overview` 1、`list_cases` 1、`usage` 1、`health` 1、`request` 15（GET /cases 等；成员猜测的若干 REST 路径返回 404，已如实记录在底稿） |
| 成员间消息 | team-leader ↔ case-data-reader 补充要求与完成通知、广播口径、成员回传定稿等 8 次 `send_message` |
| 产出物 | 7 份 Markdown：底稿 `case-A2026-00001-raw-data.md`（16.6 KB）、五份维度审查（20.6 / 23.9 / 31.6 / 29.0 / 19.9 KB）、最终报告 **卷宗六维审查报告-A2026-00001.md（67.4 KB，534 行）** |

最终报告结论摘录（由 report-integrator 汇总，未引入维度文件之外的新事实）：
- 统一三档数据可得性标注（①有明细可核 / ②仅有计数无明细 / ③完全无数据），并声明「接口未返回明细」≠「卷宗缺件」，禁止由数据缺失推出实体结论；
- 指出 `case.created_at` 与 `EV-0001.collected_at` 秒级同值；三条 3DGS 重建均 DISCOVERED 描述雷同；事件 `seq 133→39` 断档 94 条（seq 133 detail 原文“存在缺件”）；文书 3 份仅计数无明细；
- 按高/中/低给出跨维度风险清单与优先补正建议，全篇标注「**仅作办案辅助，须人工复核**」。

## 本节证据文件清单

| 文件 | 说明 |
|---|---|
| `jiuwenswarm_report_A2026-00001.md` | 最终交付件：卷宗六维审查报告（67,357 字节，534 行），原样复制 |
| `jiuwenswarm_raw_case_data.md` | case-data-reader 产出的全量数据底稿（含 19 次 MCP 调用逐条记录） |
| `jiuwenswarm_dim1_procedure.md` ~ `jiuwenswarm_dim6_sevenw.md` | 五个维度审查专家各自写出的维度审查文件 |
| `jiuwenswarm_ui_running.png` | WorkSwarm Web UI 运行中截图（集群模式，进度 75%，右侧 7 名成员 + 任务列表） |
| `jiuwenswarm_ui_done.png` | WorkSwarm Web UI 完成态截图（任务完成 7/7，执行进度 100%，素材区列出最终报告） |
| `jiuwenswarm_ui_text.txt` | 完成态页面文本（含 leader 汇总发言与产物列表） |
| `jiuwenswarm_run.log` | 运行日志摘录（服务启动 + 全部 234 次 `Executing tool` 行；已脱敏、超长行截断） |
| `jiuwenswarm_summary.txt` | 运行汇总：环境、成员、任务、调用统计、产出清单 |

> 说明：`jiuwenswarm_run.log` / `jiuwenswarm_summary.txt` 中不含任何 API Key / 同步令牌 / 密码（已校验 0 命中）；截图仅截取 Web UI 内容区，不涉及本机 `.env`。


---

# 附 2：JiuwenSwarm 原生 SwarmSkill（dossier-six-dim-review-swarm）真实运行（2026-12-21）

> 与上面「附：JiuwenSwarm 集群模式真实运行」并列：那一次是直接下达自然语言指令（Leader 自行编排）；本次是按 **JiuwenSwarm 官方 SwarmSkill（团队技能）规范** 把同一流程沉淀为可复用技能包 `dossier-six-dim-review-swarm`，由 Web UI 识别为「团队技能 · 本地」后真实运行。

- **技能包**（源码：`ecosystem/contributions/swarm-skills/dossier-six-dim-review-swarm/`）：`SKILL.md`（`kind: swarm-skill`、7 角色：coordinator + case-data-reader + procedure/evidence/deadline-document/consistency/seven-w reviewer）、`roles/*.md`（5 段式，含 Identity 格言与 Inline Persona）、`workflow.md`（mermaid + 步骤 + 验收标准）、`bind.md`（资源/行为约束/失败处理）、`dependencies.yaml`（`mcp_xizhao-case-api_*` 6 个工具）、`skill_display.md`。
- **官方校验**：`validate_swarmskill.py` → `[PASS] 0 warning(s), 0 error(s)`。
- **安装识别**：复制到 `~/.jiuwenswarm/agent/workspace/skills/` 后，UI「我的技能」显示「团队技能 · 本地：卷宗六维审查团队技能（犀照·刑侦办案）」。
- **真实运行**（2026-12-21 21:34~21:42，约 7.5 分钟，集群模式，deepseek-chat）：TeamLeader 组建 7 名成员（case-data-reader、procedure-reviewer、evidence-reviewer、deadline-document-reviewer、consistency-reviewer、seven-w-reviewer、report-integrator），**7/7 完成、进度 100%**；`Executing tool` 191 次（`skill_tool` 16 次；`tool_call` 39 次 MCP：`case_overview` 8、`request` 26、`list_cases` 2、`usage` 2、`health` 1）；产出底稿 + 五维 findings JSON + **《卷宗六维审查报告》55,526 字节 / 349 行**。

| 文件 | 说明 |
|---|---|
| `jiuwenswarm_swarmskill_report_A2026-00001.md` | 最终交付件：卷宗六维审查报告（55,526 字节 / 349 行），原样复制 |
| `jiuwenswarm_swarmskill_raw_data.md` | case-data-reader 产出的《A2026-00001 数据底稿》 |
| `jiuwenswarm_swarmskill_findings_*.json` | 五维专家 findings JSON（procedure / evidence / deadline_document / consistency / seven_w） |
| `jiuwenswarm_swarmskill_ui_done.png` | Web UI 完成态截图（任务完成 7/7、执行进度 100%） |
| `jiuwenswarm_swarmskill_page_text.txt` | 完成态页面文本 |
| `jiuwenswarm_swarmskill_run.log` | 运行日志摘录（服务启动 + Executing tool 行；已脱敏、超长行截断） |
- **Hub 提交（2026-12-21）**：已作为独立 SwarmSkill 资产 **`dossier-six-dim-review-swarm` v1.0.0** 提交至 openJiuwen Agentic Hub（asset_id `876cd8e59f14451fbe3bd94088e4172d`，当前「审核中」，通过后生态资产由 8 项增至 9 项；资产页 https://agentichub.openjiuwen.com/skills/876cd8e59f14451fbe3bd94088e4172d ）。
| `jiuwenswarm_swarmskill_summary.txt` | 运行汇总（校验/安装/成员/任务/调用统计/产出） |
