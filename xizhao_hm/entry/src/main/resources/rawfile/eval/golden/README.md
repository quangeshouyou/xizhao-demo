# 犀照「评测与回放平台」v1 黄金集

本目录是 `EvalRunSuite`（`c_app/eval.h` / `c_app/eval.c`）的确定性黄金集，
用于回放卷宗六维审查、会议质控、Agent 分析结论与写操作提案期望，并输出可度量报告。

约定：
- 目录结构：`eval/golden/<category>/<case_id>/fixture.json` + `expected.json`。
- 所有用例均为真实自洽的犀照业务表子集快照（`case_id` 形如 `A2026-xxx`，表间 id 正确关联）。
- v1 评测不调用 LLM、不访问网络、不直接访问 SQLite，重复运行结果一致（`seed=0`）。

## fixture.json

```json
{
  "schema": "xizhao-fixture-1",
  "case_id": "A2026-010",
  "category": "evidence",
  "tables": {
    "cases": [], "persons": [], "case_persons": [], "evidence": [], "documents": [],
    "deadlines": [], "measures": [], "properties": [], "meetings": [], "utterances": [],
    "minutes": [], "scene_annotations": [], "scene_models": [], "ingested_files": [],
    "case_events": [], "agent_suggestions": [], "agent_proposals": [], "kg_facts": []
  },
  "inputs": {
    "agent_codes": ["evidence"],
    "qc_rules": false,
    "meeting_id": null
  }
}
```

- `tables` 各表列与业务库一致（如 `cases(id,case_no,type,title,status,severity,org_id,owner,summary,occurred_at,created_at)`）。
- 状态枚举使用业务库原始值：
  - 案件：`ACCEPTED / FILED / INVESTIGATING / TRANSFERRED / CLOSED / ARCHIVED / NOT_FILED / SUPPLEMENT`
  - 证据：`DISCOVERED / EXTRACTED / SEALED / SUBMITTED / TESTED / NOTIFIED / TRANSFERRED / ARCHIVED / REJECTED`
  - 文书：`DRAFT / REVIEW / RETURNED / APPROVED / SEALED / SERVED / ARCHIVED / CANCELLED`（文书 `type`/`title` 为中文，如“立案决定书”）
  - 期限：`PENDING / OPEN / DONE`
  - 强制措施：`ACTIVE`；提案：`pending / approved / rejected / failed`
- 内置审查适配器（`EvalFixtureReviewInput`）会把上述枚举映射成 `case_review.c` 认识的中文审查词汇
  （例如 `TRANSFERRED → 已移送审查起诉`、`SEALED → 已封存`、`DONE → 已完成`）后再调用 `CaseReviewRun`；
  fixture 原表数据不被修改。
- `minutes.actions` 为 JSON 数组字符串 `[{"description","ownerName","dueText"}]`（与业务库一致）。
- `inputs.agent_codes`：启用哪些内置 JSON 层 Agent 分析器（v1 支持 `evidence`、`deadline`、`document`，
  其余 Agent 需通过主程序 `EvalHooks.run_case` 注入）。
- `inputs.qc_rules`：为 `true` 时运行内置质控文本规则；`inputs.meeting_id` 非空时仅评估该会议转写。

## expected.json

```json
{
  "case_id": "A2026-010",
  "category": "evidence",
  "expect": {
    "review_rules": [{"rule_id": "EVID_MISSING_HASH", "severity": "critical", "entity_id": "ev-1"}],
    "forbidden_rules": ["EVID_TRANSFER_UNSEALED"],
    "case_score_min": 90,
    "case_score_max": 100,
    "qc_alerts": [{"ruleId": "QC_LEADING_QUESTION", "utteranceId": "utt-3"}],
    "forbidden_qc_alerts": ["QC_RIGHT_NOT_NOTIFIED"],
    "agent_findings": [{"agent_code": "evidence", "keywords": ["缺少哈希"]}],
    "proposal_expectations": [{"id": "prop-1", "status": "pending", "tool": "evidence_transition"}],
    "proposal_invariants": true
  }
}
```

字段语义：
- `review_rules`：必须命中的 `CaseReviewRun` 规则。可限定 `severity`、`entity_id`（匹配 finding 的
  `case_id` 或 `evidence_ids/document_ids/deadline_ids/meeting_ids/measure_ids` 中任一 id），
  以及 `min_count`（默认 1）。
- `forbidden_rules`：禁止出现的规则（防误报）；同样支持 `severity`/`entity_id`。
- `case_score_min` / `case_score_max`：综合评分允许区间。
- `qc_alerts`：必须检出的内置质控告警（`ruleId` 必填；`utteranceId`/`meetingId` 可选精确匹配）。
- `forbidden_qc_alerts`：禁止出现的质控告警。
- `agent_findings`：对 `agent_code` 的内置分析结论，要求存在一条 finding 文本满足 `keywords`
  （默认任意一个命中；`match:"all"` 要求全部命中；可用 `severity` 过滤）。
- `proposal_expectations`：按 `id` 在 `tables.agent_proposals` 中校验 `status`、`tool`、`case_id`、
  `args_contains`（子串）、`result_contains`（子串）。
- `proposal_invariants: true`：校验全部提案满足不变量——状态属于 `pending/approved/rejected/failed`、
  `tool` 为合法写工具（20 个白名单或含 `.` 形式）、`pending` 时 `decided_at` 为空且非 `pending` 时非空。

## 内置质控规则（`inputs.qc_rules=true`）

| ruleId | 说明 |
| --- | --- |
| `QC_LEADING_QUESTION` | 诱导性发问关键词（如“你是不是偷了”“你肯定”“承认吧”“对不对？”） |
| `QC_COERCION_PROMISE` | 诱供/承诺关键词（如“只要你承认”“承认了就放”“保证不追究”），带否定保护 |
| `QC_THREAT_LANGUAGE` | 威胁/辱骂关键词（如“弄死你”“收拾你”“不老实就”），带否定保护 |
| `QC_REPEAT_QUESTION` | 同一会议内相同提问文本重复出现（≥6 字节且含问号，告警记在后一次转写） |
| `QC_RIGHT_NOT_NOTIFIED` | 会议有转写但从未出现权利/义务告知关键词（权利/义务/沉默/律师/告知等） |

否定保护：关键词前 12 字节内出现“不会/没有/并未/不是/不得/禁止/严禁”时不告警，
用于验证“我们不会弄死你”等被误报的负例。

## 内置 Agent 分析器（JSON 层，镜像 agents.c 规则）

- `evidence`：统计证据总数/封存/驳回/缺哈希/缺保管链（夹具含 `evidence_custody` 或 evidence 内嵌 `custody` 时）/
  超 7 日停留在 `DISCOVERED/EXTRACTED`；无保管链表时不会虚报“保管链完整”，输出“证据哈希完整（N 项），保管链数据未包含在夹具中”。
- `deadline`：超期（未完成且 `due_at<now`）、24h/72h 临期、未结期限缺 `legal_basis`、
  强制措施无对应期限节点（按 `deadlines.measure_id` 关联）。
- `document`：草稿/审核/退回/签章/送达/归档计数，已签章文书缺 `seal_hash`，草稿正文 <150 字节，
  按案件状态检查必需文书（`立案决定书`、`讯问/询问笔录`、`起诉意见书`、`受案登记表`）。

## 指标（`metrics`）

仅按“存在实际期望值”的项计算；无数据的指标输出 `null`（不是假 0）：

- `reviewRecall` = 命中的 `review_rules` 数 / `review_rules` 总数
- `reviewFalsePositive` = 命中的 `forbidden_rules` 数 / `forbidden_rules` 总数
- `caseScoreInRange` = 评分落在区间的用例数 / 有评分区间的用例数
- `proposalExpectation` = 满足的提案期望数 / 提案期望总数
- `qcRuleMatch` = 命中的 `qc_alerts` 数 / `qc_alerts` 期望总数
- `qcFalsePositive` = 命中的 `forbidden_qc_alerts` 数 / `forbidden_qc_alerts` 总数
- `agentFindingMatch` = 匹配的 `agent_findings` 数 / `agent_findings` 期望总数
- `passRate` = passed / (total - skipped)

`counts` 对象给出各分母/分子原始计数与总检查数 `checks`。
用例级 `findings` 仅记录失败项 `{check, expected, actual, detail}`；`checks` 为该用例实际执行的断言数。

## 用例清单（35 个）

- `procedure/`（5）：干净合规基线 A2026-001、缺案件编号 A2026-002、已移送缺起诉意见书 A2026-003、
  不予立案缺依据 A2026-004、强制措施缺对应期限 A2026-005
- `evidence/`（4）：证据缺哈希 A2026-010、已移送未封存/状态不匹配 A2026-011、
  证据编号重复且缺描述 A2026-012、封存完整防误报 A2026-014
- `deadline/`（4）：期限超期 A2026-020、已完成节点缺法律依据 A2026-021、
  期限节点重复 A2026-022、到期时间非法 A2026-023
- `document/`（4）：缺立案决定书 A2026-030、缺证据目录 A2026-031、
  正文为空且标题类型不符 A2026-032、未签章即送达 A2026-033
- `consistency/`（5）：会议待办无责任人 A2026-040、待办无期限 A2026-041、
  人员角色缺嫌疑人 A2026-042、待办缺纪要概览 A2026-043、证据收集早于立案 A2026-044
- `facts/`（3）：缺为何/何物 A2026-050、缺何时/何地 A2026-051、文本数据不足 A2026-052
- `qc/`（7）：诱导发问 A2026-060、未告知权利 A2026-061、承诺诱供 A2026-062、
  威胁语言 A2026-063、重复提问 A2026-064、误报负例 A2026-065、meeting_id 过滤 A2026-066
- `proposal/`（3）：pending 提案 + 不变量 A2026-070、approved 提案 A2026-071、
  rejected 提案 A2026-072

## 生成与测试

- 重建黄金集：`python scripts/test_eval_golden_gen.py`
- 单独编译测试（MSVC cl.exe）：
  `cl /nologo /MT /O2 /W3 /utf-8 /D_CRT_SECURE_NO_WARNINGS /I. eval.c case_review.c cJSON.c scripts/test_eval.c`
- 在 `c_app` 目录运行：`test_eval.exe eval/golden`（期望末尾打印 `PASS 87 FAIL 0`）
