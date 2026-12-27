---
name: case-swarm-investigation
description: |
  案件蜂群深度研判团队技能：协调者先经 xizhao-case-api（MCP）读取办案系统中案件真实数据，再由现场物证、时间线、人员关系、资金流向、监控影像、反侦查/反驳六类专家并行研判，汇总为带置信度、证据出处与下一步侦查建议的《案件深度研判报告》（仅作办案辅助，须人工复核）。
  Use when 需要对案件做全方位深度研判（现场/物证/时间线/人员关系/资金/监控/反证），寻找突破点与核查方向，或用户点名使用案件蜂群研判技能。
  Do NOT use for 认定罪与非罪、出具处理决定、替代司法鉴定或法律意见，或没有可用案件数据时的单轮问答。
version: "1.0.0"
kind: swarm-skill
author: "xizhao-team"
roles:
  - id: coordinator
    kind: ai_agent
    purpose: "依赖预检、分派各方向研判任务、合并去重与置信度校准、输出最终研判报告与待核实清单"
    skills: []
    tools: [mcp_xizhao-case-api_list_cases, mcp_xizhao-case-api_add_todo]
  - id: case-data-reader
    kind: ai_agent
    purpose: "调用 xizhao-case-api MCP 工具读取案件全量真实数据并输出逐字段底稿（缺失标注“接口未返回”）"
    skills: []
    tools: [mcp_xizhao-case-api_list_cases, mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_usage, mcp_xizhao-case-api_health, mcp_xizhao-case-api_request]
  - id: scene-evidence-investigator
    kind: ai_agent
    purpose: "现场与物证方向：现场勘查、物证提取与保管链、3D/照片重建线索（可借助 photo3d-recon-kit 与 scene-semantic-kit 工具）"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
  - id: timeline-investigator
    kind: ai_agent
    purpose: "时间线方向：案发/发现/报警/勘查/嫌疑人活动时间线与矛盾点（可借助 surveil-video-analysis-kit 的 OSD 归一）"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
  - id: network-investigator
    kind: ai_agent
    purpose: "人员关系方向：涉案人员、关系网、联系人/住址/同伙与跨案串并线索（可借助 case-insight-kit 的跨案串并）"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
  - id: finance-investigator
    kind: ai_agent
    purpose: "资金流向方向：涉案资金、交易、财物去向与异常收支线索"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
  - id: surveillance-investigator
    kind: ai_agent
    purpose: "监控影像方向：视频线索、跨摄像头碰撞、抽帧与时间线对应（可借助 surveil-video-analysis-kit）"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
  - id: devils-advocate
    kind: ai_agent
    purpose: "反侦查与反驳专家：质疑各方向结论的替代解释、证据缺口与确认偏误，维护假设沙盘（可借助 case-insight-kit 的假设排序）"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
---

# 案件蜂群深度研判团队技能（case-swarm-investigation）

本团队技能采用 **B（并行分解）+ 线性汇总** 混合模式：协调者先完成依赖预检与任务分派，数据读取专员通过 `xizhao-case-api` MCP 工具读取办案系统中的**真实案件数据**并产出逐字段底稿，随后六个方向专家**并行**研判同一份底稿，最后汇总为一份可追溯的《案件深度研判报告》，帮助办案人员发现矛盾、线索缺口与下一步核查方向。

> **定位声明**：本技能仅作案件研判的**办案辅助**工具，不替代办案人员、法制部门、检察机关及司法机关的法定职责与专业判断；不构成鉴定意见、测谎结论、定罪或量刑意见；所有输出必须经人工复核后方可使用，不得作为采取强制措施的唯一依据。

## Workflow

0. **预检：检查依赖** — 读取 [dependencies.yaml](dependencies.yaml)，确认 `xizhao-case-api` MCP 工具可用（必要时调用 `mcp_xizhao-case-api_health`）。缺失 `required: true` 工具时向用户报告并等待决定是否改用脱敏卷宗文本继续。
1. **接收与范围确认** — coordinator 解析案件编号（如 `A2026-00001`）、研判目标（寻找突破点/梳理时间线/核查方向等）与输出语言（中文）。
2. **真实数据读取** — case-data-reader 调用 `mcp_xizhao-case-api_list_cases` / `case_overview` / `usage`（必要时 `request` 只读接口）读取案件全量数据，写出**逐字段底稿**（未返回字段显式标注“接口未返回”，不得脑补）。
3. **六方向并行研判** — coordinator 按 [workflow.md](workflow.md) 分派现场物证 / 时间线 / 人员关系 / 资金流向 / 监控影像 / 反侦查反驳六个方向，各角色**独立**基于底稿研判，只输出结构化 findings（含 severity / basis / suggestion / confidence），不得臆造底稿之外的材料。
4. **合并去重与校准** — coordinator 收集六方向 findings：去重、按高/中/低排序、标注跨方向关联与专家表述冲突（保留两说来源，不自行抹平），对 `basis` 无法回溯的条目标记 `unverifiable` 并降级置信度。
5. **输出报告** — 按 [workflow.md](workflow.md) 的 Acceptance Criteria 输出《案件深度研判报告》：案件概览、各方向研判分章、跨方向矛盾与突破点、假设排序、待核实清单与下一步建议、数据缺口与免责声明。

## Roles

| 角色 | 职责 | 产出 |
| --- | --- | --- |
| coordinator | 预检/分派/合并/报告 | 最终报告 |
| case-data-reader | 读取真实数据并转写底稿 | 逐字段底稿 |
| scene-evidence-investigator | 现场与物证方向 | findings[] |
| timeline-investigator | 时间线方向 | findings[] |
| network-investigator | 人员关系方向 | findings[] |
| finance-investigator | 资金流向方向 | findings[] |
| surveillance-investigator | 监控影像方向 | findings[] |
| devils-advocate | 反侦查与反驳（挑战结论、假设沙盘） | challenges[] |

## Files

- [workflow.md](workflow.md) — 详细步骤与验收标准
- [bind.md](bind.md) — 资源/行为/失败处理约束
- [dependencies.yaml](dependencies.yaml) — 依赖工具清单
- [skill_display.md](skill_display.md) — 展示用简介
