---
name: case-autopilot-orchestration
description: "Auto-Pilot 跨模块办案编排：把用户一句话经大模型规划为 1~4 步只读能力（法定期限督办、重建质检、案件终检、卷宗组卷、待补证据、陈述矛盾、案件简报、行动建议、主动提醒扫描、记忆检索、线索列表）→ 真实顺序执行 → 汇总客观报告并写入审计（不执行任何写库操作）。Use when 用户希望用一句自然语言触发多项办案体检/分析组合、需要自动编排只读分析能力、或需要把语音指令转成多步执行。Do NOT use for 自动修改/删除案件数据、绕过人工确认执行写操作、或在没有可用后端能力时编造执行结果。"
version: 1.0.0
display_name: "Auto-Pilot 跨模块编排（只读能力规划与执行）"
tags: ["autopilot", "orchestration", "function-calling", "case-analysis", "audit", "自动编排", "办案编排", "犀照"]
author: "xizhao-team"
license: "Apache-2.0"
---

# Auto-Pilot 跨模块编排

把用户的**一句话**交给大模型规划为 1~4 个**只读**能力步骤，按顺序真实调用对应后端能力，汇总为中文报告（可选大模型汇总，失败回退客观拼接）并写审计。来源：犀照 `xz_autopilot.c` / `innov_autopilot.js` / `voice_autopilot.js`（桌面）与闻简 `VoiceAutoPage`。

## 能力白名单（全部只读，C 侧强制校验）

| capability | 后端入口 | 说明 | 可用 args |
|---|---|---|---|
| `deadline_watch` | `XzDeadlineWatch` | 法定期限督办（逾期/4h/12h/24h/72h 分级） | horizon_hours, include_done, use_ai |
| `recon_qa` | `XzReconQa` | 现场重建质检/补拍建议 | options{use_ai, include_fragments} |
| `proactive_scan` | `XzProactiveScan` | 案件主动提醒扫描 | limit, options{horizon_hours, todo_timeout_hours, include_acked} |
| `mem_search` | `XzMemSearch` | 长期记忆/知识库检索 | q, kind, source, limit |
| `clues_list` | `XzCluesList` | 询问线索时间线列表 | limit, offset, modality, kind, q, order, since, until, session_id |
| `case_audit` | `XzCaseAudit` | 案件终检（证据/保管链/期限/冲突/文书/时间线等） | options{use_ai} |
| `case_file` | `XzCaseFile` | 卷宗一键组卷/归档体检 | options{use_ai, include_pages} |
| `evidence_gaps` | `XzEvidGaps` | 待补证据清单 | focus |
| `case_brief` | `XzCaseBrief` | 一页纸简报（反幻觉引用） | focus |
| `actions_suggest` | `XzActionSuggest` | 今日行动建议 | limit |

**禁止**编排任何写操作（如 `/memory/ingest`、`/proactive/ack`、`/sync/resolve`、`/events/ingest`、`/recon/register`）；不在白名单的 capability 丢弃并记录 warning；args 做白名单字段过滤；`case_id` 强制使用本次案件；steps 截断 `max_steps`（1..4，默认 3）。

## 接口契约

### `POST /autopilot/plan`（只读，可对 viewer 放行）
请求：`{"text":"用户一句话","case_id":"可选","options":{"max_steps":3}}`
响应：`{"ok":true,"tool":"autopilot_plan","text","case_id","steps":[{"step":1,"capability","label","args","reason"}],"summary","allowed_capabilities":[...],"warnings":[],"requires_human_review":true}`
空 text → `NO_INPUT`；非法 JSON → `BAD_REQUEST`；模型失败 → `LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR`（透明，不编造步骤）。

### `POST /autopilot/run`（写审计，不放行 viewer）
请求：`{"text":"可选","case_id":"可选","steps":[可选：plan 返回的 steps],"actor":"可选","options":{"max_steps":3,"use_llm_summary":true}}`
行为：
1. 未传 steps 时内部先走真实规划；steps 为空 → 错误；
2. 按白名单真实调用对应 C 入口，记录每步 `status: ok|error`、`elapsed_ms`、`result_excerpt`（≤300B）、`result_keys`、`error_code`、`citations`（真实引用前 5 条）；**失败步骤如实标 error 并继续后续步骤**；
3. 大模型汇总（可选）：严格 JSON `{report, highlights[], next_actions[]}`；失败/截断重试 1 次；仍失败 C 侧拼装客观报告并 `ai_summary_used:false, ai_error`（不编造）；
4. `Audit(actor, "AUTOPILOT_RUN", "autopilot", case_id, detail)` 写入审计；审计失败 `audited:false` + warning，不假装成功。

响应：`{"ok":true,"tool":"autopilot_run","text","case_id","steps":[{...,"status","elapsed_ms","result_excerpt","error_code","citations"}],"overall":"ok|partial|error","report","highlights","next_actions","ai_summary_used":true|false,"ai_error","audited":true,"warnings":[],"requires_human_review":true}`

## 推荐调用方式

- **桌面**：`window.XzAutopilot.plan(payload)` → 展示步骤 → `run(payload)`；全局语音助手 `window.XZVoiceAuto` 用全双工语音接收一句话并自动 plan+run，完成后用全双工语音播报报告（无 TTS）。
- **闻简**：`VoiceAutoPage` — 全双工语音/文字 → `/autopilot/plan` → `/autopilot/run` → 报告展示与全双工语音播报。
- 规划失败（如 404）时如实显示，并可显式“直接执行（后端自行规划）”（无 steps 调 `/autopilot/run`）。

## 护栏

- 仅编排只读分析；任何写库/删除操作必须由人工在对应面板确认后执行；
- 所有报告为 AI 辅助，`requires_human_review:true`，不输出定罪量刑结论；
- 每步结果来自真实模块返回；步骤失败必须如实展示 `error_code`；不得用模板冒充成功。

## 2026-12-27 更新
- 已接入犀照统一语义层：intent 命令 `autopilot.plan` / `autopilot.run`、数据动作同名直调，可被一句自然语言直接触发；支持在“多能力顺序组合（sequence）”中与其他能力连续执行。
- 新增多 Agent 协同编排数据动作 `agent.orchestrate`（按 agents[] 或 刑侦/经侦/全流程画像依次真实运行并汇总）；Auto-Pilot 可作为其长程编排组成部分。
