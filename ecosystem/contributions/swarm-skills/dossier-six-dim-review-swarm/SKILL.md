---
name: dossier-six-dim-review-swarm
description: |
  刑侦卷宗六维审查团队技能：协调者先经 xizhao-case-api（MCP）读取办案系统中案件真实数据，再由程序、证据、期限与文书、一致性、七何要素五类专家并行审查，汇总为带置信度、证据出处与补正建议的《卷宗六维审查报告》（仅作办案辅助，须人工复核）。
  Use when 需要对办案系统中的案件做卷宗质量六维体检（程序/证据/期限/文书/一致性/七何要素），或用户点名使用卷宗六维审查团队技能。
  Do NOT use for 认定罪与非罪、出具处理决定、替代司法鉴定或法律意见，或没有任何可用案件数据来源时的单轮问答。
version: "1.0.0"
kind: swarm-skill
author: "xizhao-team"
roles:
  - id: coordinator
    kind: ai_agent
    purpose: "依赖预检、分派五维审查任务、合并去重与最终报告整合；不代替专家下实体结论"
    skills: []
    tools: [mcp_xizhao-case-api_list_cases, mcp_xizhao-case-api_add_todo]
  - id: case-data-reader
    kind: ai_agent
    purpose: "调用 xizhao-case-api MCP 工具读取案件全量真实数据并输出逐字段底稿（缺失标注“接口未返回”）"
    skills: []
    tools: [mcp_xizhao-case-api_list_cases, mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_usage, mcp_xizhao-case-api_health, mcp_xizhao-case-api_request]
  - id: procedure-reviewer
    kind: ai_agent
    purpose: "程序合规审查专家：立案、管辖、强制措施、讯问、勘验检查、搜查扣押、鉴定、告知等程序合法性与手续完备性"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
  - id: evidence-reviewer
    kind: ai_agent
    purpose: "证据审查专家：证据来源、提取扣押、保管链、相互印证、非法证据排除线索与证明标准"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
  - id: deadline-document-reviewer
    kind: ai_agent
    purpose: "期限与文书专家：办案期限是否超期与延长审批，法律文书种类、要素、签名、日期、编号、送达与归档是否规范"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
  - id: consistency-reviewer
    kind: ai_agent
    purpose: "一致性审查专家：跨记录、跨文书、跨摘要的人名、时间线、数量、状态、地点、金额是否矛盾"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
  - id: seven-w-reviewer
    kind: ai_agent
    purpose: "七何要素审查专家：何时、何地、何人、何事、何物、何果、何证（何以证明）七何链条完整性"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
---

# 卷宗六维审查团队技能（dossier-six-dim-review-swarm）

本团队技能采用 **B（并行分解）+ 线性汇总** 混合模式：协调者先完成依赖预检与任务分派，数据读取专员通过 `xizhao-case-api` MCP 工具读取办案系统中的**真实案件数据**并产出底稿，随后五维审查专家**并行**审查同一份底稿、最后汇总为一份可追溯的《卷宗六维审查报告》。它解决单 Agent “一人分饰六角”时的视角相互污染、结论不可回溯与数据缺失被误判为“卷宗缺件”的问题。

> **定位声明**：本技能仅作案件质量评查的**办案辅助**工具，不替代办案人员、法制部门、检察机关及司法机关的法定职责与专业判断；不构成鉴定意见、测谎结论、定罪或量刑意见；所有输出必须经人工复核后方可使用。

## Workflow

0. **预检：检查依赖** — 读取 [dependencies.yaml](dependencies.yaml)，确认 `xizhao-case-api` MCP 工具是否可用（必要时调用 `mcp_xizhao-case-api_health`）。缺失工具时向用户报告：`required: true` 缺位可能导致无法读取案件数据；**用户决定**是否继续（例如改为由用户提供脱敏卷宗文本）。
1. **接收与范围确认** — coordinator 解析案件编号（如 `A2026-00001`）与审查范围（默认六维全开），确认输出语言为中文。
2. **真实数据读取** — case-data-reader 调用 `mcp_xizhao-case-api_list_cases` / `case_overview` / `usage`（必要时 `request` 读取只读接口）读取案件全量数据，写出**逐字段底稿**（未返回字段显式标注“接口未返回”，不得脑补）。
3. **五维并行审查** — coordinator 按 [roles/](roles/) 中的 `Inline Persona for Teammate` 分派五个专家组（procedure / evidence / deadline-document / consistency / seven-w），各角色**独立**基于底稿审查，只输出结构化 findings（含 severity / basis / suggestion / confidence），不得臆造底稿之外的材料。
4. **合并去重与校准** — coordinator（可联合 report-integrator 类角色）收集五维 findings：去重、按高/中/低排序、标注跨维度关联与专家表述冲突（保留两说来源，不自行抹平），对 basis 无法回溯的条目标记 `unverifiable` 并降级置信度。
5. **Final：输出《卷宗六维审查报告》** — 报告须包含：声明（仅作办案辅助、须人工复核）、三档数据可得性标注、案件基本信息、六维分章、跨维度风险清单、优先补正建议、数据限制与审查局限。可选：用户明确批准后，经 `mcp_xizhao-case-api_add_todo` 将优先补正事项写入办案待办。

## Roles

| id | Purpose | When dispatched | Input | Key dependencies | Role file |
|---|---|---|---|---|---|
| coordinator | 依赖预检、分派与报告整合 | 每次运行（入口 + 汇总） | 用户请求、五维 findings | `mcp_xizhao-case-api_list_cases`、`mcp_xizhao-case-api_add_todo` | [roles/coordinator.md](roles/coordinator.md) |
| case-data-reader | 读取真实案件数据并产出底稿 | 每次运行（第 2 步） | 案件编号 | `mcp_xizhao-case-api_case_overview` 等 | [roles/case-data-reader.md](roles/case-data-reader.md) |
| procedure-reviewer | 程序合规审查 | 并行（第 3 步） | 数据底稿 | `mcp_xizhao-case-api_case_overview`、`request` | [roles/procedure-reviewer.md](roles/procedure-reviewer.md) |
| evidence-reviewer | 证据审查 | 并行（第 3 步） | 数据底稿 | `mcp_xizhao-case-api_case_overview`、`request` | [roles/evidence-reviewer.md](roles/evidence-reviewer.md) |
| deadline-document-reviewer | 期限与文书审查 | 并行（第 3 步） | 数据底稿 | `mcp_xizhao-case-api_case_overview`、`request` | [roles/deadline-document-reviewer.md](roles/deadline-document-reviewer.md) |
| consistency-reviewer | 一致性审查 | 并行（第 3 步） | 数据底稿 | `mcp_xizhao-case-api_case_overview`、`request` | [roles/consistency-reviewer.md](roles/consistency-reviewer.md) |
| seven-w-reviewer | 七何要素审查 | 并行（第 3 步） | 数据底稿 | `mcp_xizhao-case-api_case_overview`、`request` | [roles/seven-w-reviewer.md](roles/seven-w-reviewer.md) |

> 在分派每个队友之前，读取对应的角色文件并提取 `## Inline Persona for Teammate` 部分，直接粘贴到分派提示词中。队友之间不共享彼此的原始输出（隔离审查），只由 coordinator 在汇总阶段统一可见。

## Files

| File | What it contains | When to read |
|---|---|---|
| [workflow.md](workflow.md) | Mermaid 流程图、详细步骤协议、质量门控、最终报告格式 | 首次分派前 — 完整执行手册 |
| [bind.md](bind.md) | 资源约束、行为约束（数据不得脑补、不越界结论）、失败与降级处理 | 遇到限制、处理失败或需要降级规则时 |
| [roles/*.md](roles/) | 每个角色的 Identity（格言）、Success Criteria、Boundary、Output Schema、Inline Persona | 分派每个队友前 — 提取 Inline Persona |
| [dependencies.yaml](dependencies.yaml) | 外部工具依赖（`xizhao-case-api` 的 MCP 工具） | **启动时** — 验证依赖，报告缺失项，用户决定是否继续 |
| [skill_display.md](skill_display.md) | 技能在 UI 中的中英文展示信息 | 仅 UI 展示用 |
