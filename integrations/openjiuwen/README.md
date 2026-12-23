# 犀照 × openJiuwen 生态适配桥（integrations/openjiuwen）

本目录是「犀照 · 刑侦全流程 AI 办案中枢」接入 openJiuwen 生态的适配层，把犀照本机 8766 主 API 与闻简/双后端能力封装为 openJiuwen agent-core / JiuwenSwarm（WorkSwarm）可调用的工具与多角色协作流程。

## 1. 文件

| 文件 | 说明 |
|---|---|
| `xizhao_bridge.py` | 标准库实现的适配桥：`XizhaoClient`（HTTP 客户端）+ `XizhaoToolkit`（7 个 Function-Calling 工具）+ `run_six_dim_review`（Leader + 6 角色卷宗六维审查）+ 内置 mock 自测 |
| `tools_schema.json` | 工具 JSON Schema（由 `--dump-schema` 生成），可直接注册到支持 Function Calling 的 LLM Agent |
| `openjiuwen_xizhao_demo.py` | openJiuwen agent-core（`openjiuwen==0.1.23`）真实接入脚本：`ReActAgent` + `LocalFunction/ToolCard` 注册 7 个工具 + `xizhao_six_dim_review` |
| `connector_mcp.py`（与 `connector.py` 同目录：`ecosystem/contributions/hub-packs/xizhao-case-api/`） | 纯标准库 MCP stdio 服务（10 个工具），供 JiuwenSwarm/WorkSwarm 等 MCP 客户端直接挂载 `xizhao-case-api` |
| `evidence/` | 真实运行证据：openjiuwen ReActAgent 日志/结果/输出图，及 JiuwenSwarm 集群模式报告/日志/截图 |
| `README.md` | 本说明 |

## 2. 暴露给 openJiuwen Agent 的工具（7 个）

| 工具名 | 对应犀照接口 | 作用 |
|---|---|---|
| `xizhao_list_cases` | `GET /cases` | 列出本机案件 |
| `xizhao_case_overview` | `GET /case/overview` | 案件总览（人员/证据/文书/期限计数） |
| `xizhao_agent_chat` | `POST /agent/chat` | 与犀照智能助手对话（可带 `case_id` 上下文） |
| `xizhao_agent_run` | `POST /agent/run` | 运行 18 个业务 Agent 之一（证据/期限/文书/组卷…） |
| `xizhao_reflect` | `POST /agent/reflect` | AI 深度复核（生成复核记录与反思记忆） |
| `xizhao_add_todo` | `POST /agent/todos` | 新增办案待办（同步到闻简端） |
| `xizhao_usage` | `GET /agent/usage` | 案件 Agent 用量 |

## 3. 接入方式与调用链路

```
WorkSwarm / JiuwenSwarm Leader
   ├─ 读取 tools_schema.json（Function-Calling 定义）
   ├─ 规划任务后调用 XizhaoToolkit.call(name, arguments)
   │      └─ XizhaoClient → http://127.0.0.1:8766（X-Sync-Token / X-Auth-Token）
   │             └─ 犀照（Windows 版或鸿蒙电脑版，同端口同 API 同令牌）→ 18 业务 Agent / KG / 审查 / 证据
   ├─ Teammates = 六维审查 6 个角色（与 SwarmSkill dossier-six-dim-review 一致）
   │      procedure / evidence / deadline / document / consistency / seven-w
   │      每个角色调用 xizhao_agent_chat(prompt, case_id)
   └─ Leader 汇总 findings → Markdown 报告 → 可写入 /agent/todos 供人工复核，闻简端同步待办
```

- 若运行环境已安装 openJiuwen agent-core / JiuwenSwarm（提供 `register_tool` / `add_tool` 的 Agent 对象），调用 `register_to_openjiuwen(agent, toolkit)` 即可批量注册（未安装 SDK 时安全返回 `False`，不报错）。
- 也可直接用 `tools_schema.json` 以 OpenAI 风格 Function Calling 方式接入任意受支持的模型编排器。
- 六维审查的提示词与角色定义和 Agentic Hub 上的 SwarmSkill `dossier-six-dim-review` 保持一致，可直接配合使用。

## 4. 快速开始

```bash
# 1) 本地自测（内置 mock 服务，不需要启动犀照）
python xizhao_bridge.py --self-test

# 2) 导出工具 Schema
python xizhao_bridge.py --dump-schema tools_schema.json

# 3) 连通性检查（犀照已启动，令牌为「设置 → 安全 · 同步令牌」中的 32 位 X-Sync-Token）
python xizhao_bridge.py --base http://127.0.0.1:8766 --sync-token <X-Sync-Token> --demo-ping

# 4) 对话
python xizhao_bridge.py --base http://127.0.0.1:8766 --sync-token <X-Sync-Token> \
    --user admin --password Admin@123456 --chat "梳理威海港口仓库盗窃案的证据缺口" --case-id A2026-00001

# 5) Leader + 6 角色卷宗六维审查（报告输出 Markdown；--write-todos 写入办案待办）
python xizhao_bridge.py --base http://127.0.0.1:8766 --sync-token <X-Sync-Token> \
    --user admin --password Admin@123456 --swarm-review A2026-00001 --write-todos --out six_dim_report.md
```

> 说明：`--swarm-review` 会按 6 个角色依次调用犀照 `/agent/chat`（每次一个会话），由 Leader 汇总为《卷宗六维审查报告》；所有输出仅为 AI 辅助结论，须经办案人员人工复核。

## 5. openJiuwen agent-core 真实接入（2026-12-20 已实测）

`openjiuwen_xizhao_demo.py` 使用 openJiuwen 官方 SDK（PyPI `openjiuwen==0.1.23`）的真实 `ReActAgent` + `LocalFunction/ToolCard` + `Runner.run_agent`，把 7 个犀照工具与 `xizhao_six_dim_review` 注册进 Agent 运行时，由 openJiuwen 负责「规划 → 工具调用 → 观察 → 答复」：

```bash
pip install openjiuwen            # 需 Python 3.11+（本次实测 Python 3.12.8）
export DEEPSEEK_API_KEY=sk-...    # 仅环境变量传入，不写入代码
python openjiuwen_xizhao_demo.py --base http://127.0.0.1:8766 --sync-token <X-Sync-Token> \
    --user admin --password Admin@123456 --case-id A2026-00001 --mode overview   # 2.3s
python openjiuwen_xizhao_demo.py --base http://127.0.0.1:8766 --sync-token <X-Sync-Token> \
    --user admin --password Admin@123456 --case-id A2026-00001 --mode sixdim     # ~100.5s, ReAct 3 轮
```

实测结果（详见 `evidence/`：日志 `run_*.log`、结果 `*_result.txt`、输出图 `openjiuwen_*.png`、六维报告 `swarm_review_A2026-00001.md`）：
- **案件总览任务 2.3s**：ReAct iteration 1 自动并发调用 `xizhao_list_cases` 与 `xizhao_case_overview`，iteration 2 输出结构化汇报；
- **卷宗六维审查 100.5s（ReAct 3 轮）**：`xizhao_six_dim_review`（Leader + 6 角色真实调用犀照 `/agent/chat`）→ 自动再调 `xizhao_case_overview` 复核 → iteration 3 汇总 6 条最高风险发现；
- 实测中发现并修复 `xizhao_bridge.py` 与真实后端的协议差异（`/auth/login` 需 `X-Sync-Token`；`/agent/chat` 主字段 `text`、`/agent/run` 为 `agents[]`+`reason`），修复后 `--self-test` 仍为 `SELF-TEST PASS 11 checks`。


## 6. JiuwenSwarm（WorkSwarm 0.2.10）集群模式真实接入（2026-12-20 已实测）

除上面的 agent-core 单 Agent 实测外，还用 **JiuwenSwarm 官方运行时 `workswarm==0.2.10`**（PyPI，需 Python 3.11+，官方代码仓 <https://github.com/openJiuwen-ai/jiuwenswarm>，本次为独立 Python 3.12.8 环境）跑通了 Web UI **集群模式**（TeamLeader + Teammates 多角色协作）：

```bash
# 1) 安装与初始化（交互输入 yes 确认；官方代码仓 https://github.com/openJiuwen-ai/jiuwenswarm ）
pip install workswarm
jiuwenswarm-init
# 2) 配置模型（~/.jiuwenswarm/config/.env，Key 只在本机，不入库）
#    API_BASE=https://api.deepseek.com  API_KEY=sk-...  MODEL_NAME=deepseek-chat
#    MODEL_PROVIDER=OpenAI  ENDPOINT_PROFILE=deepseek
# 3) 在 ~/.jiuwenswarm/config/config.yaml 注册 MCP stdio 服务（真实犀照 8766 后端）
#    mcp.servers:
#      - name: xizhao-case-api
#        enabled: true
#        transport: stdio
#        command: "C:/Users/Administrator/AppData/Local/Programs/Python/Python310/python.exe"
#        args: ["<repo>/ecosystem/contributions/hub-packs/xizhao-case-api/connector_mcp.py"]   # 该目录同时含 connector.py
#        env: {XIZHAO_BASE: "http://127.0.0.1:8766", XIZHAO_SYNC_TOKEN: "<X-Sync-Token>",
#              XIZHAO_USER: "admin", XIZHAO_PASSWORD: "<password>",
#              PYTHONIOENCODING: "utf-8", PYTHONUTF8: "1"}
# 4) 启动全部服务：AgentServer 18092 / WebChannel 19000 / Gateway HTTP 19001 / Web UI 5173
jiuwenswarm-start all
```

- 打开 http://localhost:5173 → 新建任务 → 模式切换为 **集群模式**，模型 `deepseek-chat`，权限「完全访问权限」，输入：
  「请调用 xizhao-case-api 工具读取犀照办案系统中案件 A2026-00001（威海港口仓库盗窃案）的真实数据，然后按卷宗六维审查（程序、证据、期限、文书、一致性、七何要素）分维度给出主要问题、风险清单与补正建议，并注明仅作办案辅助、须人工复核。」
- **实测结果**：TeamLeader 自动组建 7 名成员（案件数据读取专员、程序 / 证据 / 期限与文书 / 一致性 / 七何要素审查专家、审查报告汇总专家）、拆 7 个任务（底稿 → 五维并行 → 汇总）；**7/7 完成、进度 100%，约 8 分钟**；日志 `Executing tool` 共 234 次，其中**真实 MCP `xizhao-case-api` 调用 19 次**；产出 7 份 Markdown，最终《卷宗六维审查报告-A2026-00001.md》**67.4 KB / 534 行**（三档数据可得性标注、高风险清单、补正建议、仅作办案辅助须人工复核）。
- **踩坑与修复**：Windows 子进程管道 stdout 默认 GBK，JiuwenSwarm MCP 客户端按 UTF-8 严格解码失败（`mcp server add failed … Cancelled via cancel scope` / `UnicodeDecodeError`）；已在 `connector_mcp.py::main()` 强制 `sys.stdout.reconfigure(encoding='utf-8')` 并在 MCP 配置中加入 `PYTHONIOENCODING=utf-8`、`PYTHONUTF8=1`。同时修正了 `connector.py/connector_mcp.py` 与真实后端的协议差异（登录带 `X-Sync-Token`、`/agent/chat` 用 `text`、`/agent/run` 用 `agents[]`+`reason`+`trigger`、`/agent/todos` priority 为整数 1/2/3）。
- **证据**：`evidence/jiuwenswarm_report_A2026-00001.md`、`jiuwenswarm_dim1_procedure.md` ~ `jiuwenswarm_dim6_sevenw.md`、`jiuwenswarm_raw_case_data.md`、`jiuwenswarm_ui_running.png`、`jiuwenswarm_ui_done.png`、`jiuwenswarm_run.log`（已脱敏）、`jiuwenswarm_summary.txt`，详见 `evidence/README.md` 末尾「附：JiuwenSwarm 集群模式真实运行证据」。


## 7. JiuwenSwarm 原生 SwarmSkill（团队技能）真实运行（2026-12-21 已实测）

按 JiuwenSwarm `docs/zh/SwarmSkills.md` 规范，把「卷宗六维审查」做成可被 JiuwenSwarm 直接加载的团队技能包 **`dossier-six-dim-review-swarm/`**（源码在 `ecosystem/contributions/swarm-skills/dossier-six-dim-review-swarm/`）：

- **结构**：`SKILL.md`（frontmatter `kind: swarm-skill` + 7 roles）+ `roles/*.md`（Identity 格言 / Success Criteria / Boundary / Output Schema / Inline Persona for Teammate）+ `workflow.md`（mermaid 流程图 + 详细步骤 + 验收标准）+ `bind.md`（资源约束 / 行为约束 / 失败处理）+ `dependencies.yaml`（`mcp_xizhao-case-api_*` 6 个工具）+ `skill_display.md`；
- **官方校验**：`validate_swarmskill.py` → `[PASS] 0 warning(s), 0 error(s)`；复制到 `~/.jiuwenswarm/agent/workspace/skills/` 后，Web UI「技能 → 我的技能」显示为「团队技能 · 本地：卷宗六维审查团队技能（犀照·刑侦办案）」；
- **实测**：Web UI 集群模式输入「请使用团队技能 dossier-six-dim-review-swarm 对案件 A2026-00001 进行卷宗六维审查…」，TeamLeader 按技能角色组建 7 名成员（case-data-reader / 5 名审查专家 / report-integrator），**7/7 任务完成、进度 100%（约 7.5 分钟）**；`skill_tool` 16 次、`Executing tool` 191 次、`mcp_xizhao-case-api_*` 真实 MCP 调用 39 次；产出《卷宗六维审查报告》**55.5 KB / 349 行**；
- **证据**：`evidence/jiuwenswarm_swarmskill_*`（报告、底稿、五份 findings JSON、UI 完成态截图、页面文本、运行日志、汇总）。
