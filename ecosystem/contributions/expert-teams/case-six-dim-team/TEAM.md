---
name: case-six-dim-team
description: "刑侦卷宗六维审查专家团：法制科长 Lead + 程序/证据/期限/文书/一致性/七何要素 6 名专家并行审查、统一交接、合并校准。与 SwarmSkill dossier-six-dim-review 角色定义一致；仅作辅助参考，结论须人工复核。"
version: 1.0.0
kind: expert-team
display_name: "刑侦卷宗六维审查专家团"
author: "xizhao-team"
team: "犀照_刑侦全流程AI办案中枢"
license: "Apache-2.0"
tags: ["expert-team", "multi-agent", "dossier-review", "法制审核", "卷宗审查", "刑侦"]
leader: members/lead-legal-chief.md
members:
  - members/procedure-reviewer.md
  - members/evidence-reviewer.md
  - members/deadline-reviewer.md
  - members/document-reviewer.md
  - members/consistency-reviewer.md
  - members/seven-w-reviewer.md
human_review_required: true
---

# 刑侦卷宗六维审查专家团（case-six-dim-team）

## 1. 定位

面向基层刑侦案卷移送审查前的**多专家协作辅助审查**。本专家团是 SwarmSkill `dossier-six-dim-review`
的“专家化”形态：角色、维度、交接 Schema 与输出护栏完全一致，既可在 openJiuwen 专家团运行时中
按角色文件分别加载，也可由 WorkSwarm/JiuwenSwarm 直接编排（参考犀照适配桥 `run_six_dim_review`）。

## 2. 成员与分工

| 角色 | 文件 | 审查维度 | 核心关注 | 推荐工具/Skill |
|---|---|---|---|---|
| 法制科长（Lead） | `members/lead-legal-chief.md` | 汇总 | 分派、合并去重、置信度校准、报告与待办 | `xizhao-case-api`（只读案件总览、写待办） |
| 程序审查专家 | `members/procedure-reviewer.md` | procedure | 立案、管辖、强制措施、讯问、勘验检查、搜查扣押、鉴定、权利义务告知 | — |
| 证据审查专家 | `members/evidence-reviewer.md` | evidence | 证据来源、提取扣押、保管链、相互印证、非法证据排除线索、证明标准 | `digital-forensics-kit`（哈希/归档/时间戳） |
| 期限审查专家 | `members/deadline-reviewer.md` | deadline | 拘留、批捕、侦查羁押、取保候审、监视居住、传唤拘传及延长审批 | `legal-deadline-cn`（必须脚本核算） |
| 文书审查专家 | `members/document-reviewer.md` | document | 文书种类、格式、要素、签名捺印、日期编号、送达归档 | — |
| 一致性审查专家 | `members/consistency-reviewer.md` | consistency | 跨文书人名/身份/时间线/地点/金额/数量/罪名表述一致 | — |
| 七何要素审查专家 | `members/seven-w-reviewer.md` | seven_w | 何时、何地、何人、何事、何物、何果、何证 | — |

## 3. 协作协议

```
Leader 接收 {case_id, case_summary, focus_dimensions?, now?}
   │ 1. 生成任务包（共享同一 case_summary 与统一的输出 Schema）
   ├──► 并行分派 6 名专家（每人只负责自己的 dimension）
   │      每人返回 handoff JSON：{role, dimension, findings[], notes, confidence}
   │ 2. 合并阶段：按 (dimension, 规范化 issue 文本) 去重；相似问题保留更具体者；
   │    冲突判断（如同一期限两角色结论不一致）→ 交回相关专家复核一次（max_rounds=2）
   │ 3. 置信度校准：脚本计算结果（期限）≥0.9；有明确材料支撑 0.75–0.9；推断性 0.5–0.75；缺材料 ≤0.5
   └──► 输出：final_report.json + 摘要 Markdown（+ 可选写待办到 xizhao-case-api）
```

## 4. 统一交接 Schema（handoff）

每个专家返回形如（完整示例见 `examples/handoff_example.json`）：

```json
{
  "role": "deadline-reviewer",
  "dimension": "deadline",
  "findings": [
    {
      "dimension": "deadline",
      "severity": "critical",
      "issue": "……",
      "basis": "……",
      "suggestion": "……",
      "confidence": 0.93
    }
  ],
  "notes": "可选补充说明 / 缺少的材料",
  "confidence": 0.9
}
```

字段约定：

- `severity`：`low | medium | high | critical`；
- `basis`：法条/规范依据；不确定时写“需核对现行法条”，**禁止编造条号**；
- `confidence`：0–1，按上文校准规则填写；
- 无问题的维度返回 `findings: []` 并在 `notes` 中说明“未发现明显问题（基于所给摘要）”。

## 5. 合并与输出护栏

1. 报告必须包含 `"human_review_required": true`，并注明“基于所提供摘要的辅助审查，不构成定性结论”；
2. 不输出定罪、量刑、测谎、情绪真伪等结论；
3. `summary` 用 3–6 句中文概述最紧迫风险与建议动作；
4. findings 按 severity（critical→low）再按 confidence 降序；
5. 写入外部系统（如办案待办）前需经人工确认（提案/确认机制）。

## 6. 运行示例（示意）

1. 由 Connector `xizhao-case-api` 获取 `case_overview("A2026-00001")` 作为 `case_summary`；
2. 并行分派 6 名专家（见 `examples/handoff_example.json` 中 2 条交接示例）；
3. Lead 汇总输出最终报告（见 `examples/final_report_example.md`）。

## 7. 与其他生态资产的关系

| 资产 | 关系 |
|---|---|
| SwarmSkill `dossier-six-dim-review` | 同一审查流程的多智能体协作规范（角色定义一致） |
| Skill `legal-deadline-cn` | 期限专家必须调用的期限核算脚本 |
| Skill `hash-chain-audit` | Lead 可将审查报告/待办写入哈希链留痕 |
| Plugin `digital-forensics-kit` | 证据专家核验电子数据哈希、归档、时间戳 |
| Connector `xizhao-case-api` | 读取案件总览、写入待办（真实业务链路） |
| Expert `legal-case-reviewer` | 单专家形态（六维全审一人完成），本专家团为其并行分工版 |
