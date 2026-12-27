---
name: case-role-debate
description: |
  蜂群专案组（多角色协同研判裁决）：侦察员/法医/痕检技术员/法制审核/检察官视角/辩护律师视角六个角色基于同一份真实案件候选材料（带稳定 ref_id）各自独立给出立场、观点（逐条引用 ref）、质疑与置信度，再由主持裁决层输出争议点（各方立场）、共识、待核实事项与下一步建议（仅作办案辅助，须人工复核）。
  Use when 需要从多专业视角对案件现有证据、程序、证据链与下一步侦查方向做协同研判，定位争议与待核实事项，或用户点名使用蜂群专案组/多角色研判技能。
  Do NOT use for 认定罪与非罪、出具处理/量刑决定、替代鉴定意见或法律意见，或拒绝引用真实材料凭空生成观点。
version: "1.0.0"
kind: swarm-skill
author: "xizhao-team"
roles:
  - id: adjudicator
    kind: ai_agent
    purpose: "主持裁决层：汇总各角色观点与质疑，输出争议点/共识/待核实/下一步建议，禁止编造引用"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
  - id: investigator
    kind: ai_agent
    purpose: "侦查员视角：案件事实、侦查进展、证据充分性、下一步侦查方向"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
  - id: forensic
    kind: ai_agent
    purpose: "法医视角：尸体/伤情/毒物/生物物证等检验鉴定链条与缺口"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
  - id: trace-examiner
    kind: ai_agent
    purpose: "痕检技术员视角：足迹/指纹/工具痕迹/现场勘查与物证保管链"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
  - id: legal-reviewer
    kind: ai_agent
    purpose: "法制审核视角：受立案、强制措施、期限、文书与程序合法性风险"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
  - id: prosecutor-view
    kind: ai_agent
    purpose: "检察官视角：审查起诉标准下证据能否相互印证、是否存在合理怀疑"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
  - id: defense-view
    kind: ai_agent
    purpose: "辩护律师视角：质疑证据合法性/真实性/关联性、程序瑕疵与替代解释"
    skills: []
    tools: [mcp_xizhao-case-api_case_overview, mcp_xizhao-case-api_request]
---

# 蜂群专案组（case-role-debate）

多角色协同研判：各角色基于**同一份真实案件候选材料**独立研判，再由主持裁决层汇总争议与共识。来源：犀照 `xz_swarmpanel.c`（`/swarm/debate`）与前端 `innov_swarmpanel.js`。

## 输入

- `case_id`（案件编号或 id）与可选 `question`（本次争议主题）；
- 候选池（由 `xizhao-case-api` 读取真实案件数据或接口返回）：`ref_id`（如 `case:<id>`、`evidence:<id>`、`document:<id>`、`deadline:<id>`、`clue:<id>`、`event:<seq>`）+ `type` + `title` + `snippet`，总量控制在预算内。

## 工作流

1. **候选池准备**：只读汇总真实案件数据（案件、证据、文书、期限、线索、时间线事件、询问/转写、重建、审查问题），每条带稳定 ref_id，不虚构任何材料。
2. **角色层（独立研判）**：默认 6 个角色（可由请求覆盖，2~6 个），每个输出：
   `{"role","stance","points":[{"text","refs":["..."]}],"concerns":["..."],"confidence":"high|medium|low"}`
3. **裁决层（主持）**：输出
   `{"disputes":[{"topic","positions":[{"role","view"}],"refs":["..."]}],"consensus":["..."],"to_verify":["..."],"next_steps":["..."],"summary":"..."}`
4. **反幻觉校验（强约束）**：模型返回的所有 `refs` 必须逐字命中候选池中的 `ref_id`；未命中的引用一律剔除；`citations` 由执行器回填真实 `type/title/snippet` 并去重；无有效引用的观点保留文本但 `refs: []`。

## 输出 Schema

```json
{
  "ok": true, "tool": "swarm_debate", "case_id": "…", "question": "…",
  "roles": [{"role": "…", "stance": "…", "points": [{"text": "…", "refs": ["evidence:…"]}], "concerns": ["…"], "confidence": "medium"}],
  "disputes": [{"topic": "…", "positions": [{"role": "…", "view": "…"}], "refs": ["…"]}],
  "consensus": ["…"], "to_verify": ["…"], "next_steps": ["…"],
  "citations": [{"ref_id": "…", "type": "…", "title": "…", "snippet": "…"}],
  "candidate_count": 40, "summary": "…", "requires_human_review": true
}
```

## 接口（犀照后端）

`POST /swarm/debate`，请求 `{"case_id":"必填","question":"可选","roles":["可选角色名"],"options":{"max_tokens":8192}}`；错误码 `BAD_REQUEST|NO_INPUT|CASE_NOT_FOUND|DB_UNAVAILABLE|DB_ERROR|LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR`。两阶段真实大模型调用：角色层失败整体 `ok:false`；裁决层失败时保留真实角色输出、`adjudication_ok:false`、`ai_enhanced:false`、`ai_error` 如实说明，不编造裁决。

## 护栏

- 多视角研判仅为辅助，**不作出定罪/量刑结论**，不替代鉴定/法律意见；
- 引用必须可回溯到候选池；空候选或案件不存在必须报错而非硬凑；
- 每角色"未见相关证据"应与"证据不存在"区分（以 `to_verify` 标明）。

## 2026-12-27 更新
- 已接入犀照统一语义层：intent 命令 `swarm.debate` 与同名数据动作，可由一句自然语言（如“给当前案件做一次蜂群研判”）直接触发并返回六角色研判与裁决结果；支持多能力顺序组合与多 Agent 协同编排（`agent.orchestrate`）。
- 后端模块 2026-12-27 全量审查修复（并发缓冲/越界/中文标点提取/知识与冲突判定等）。
