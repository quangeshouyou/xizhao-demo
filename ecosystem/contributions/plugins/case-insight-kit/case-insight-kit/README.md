# case-insight-kit —— 案件健康度与串并研判工具包

面向案件研判的离线分析工具包，来源为犀照自研健康度、跨案串并与假设沙盘模块。

## 工具

| 工具 | 作用 |
| --- | --- |
| `evidence_health` | 案卷健康度百分制评分（证据完整性 40 / 证据链连续性 20 / 文书规范 20 / 期限合规 20）+ 问题清单与中文摘要 |
| `cross_case_link` | 跨案串并相似度：手机号/车牌/人员/地址/物品/时间加权共享实体，输出候选对与依据 |
| `hypothesis_rank` | 假设推演：先验 + 支持/反驳证据（权重×可靠性）对数几率更新，输出后验、归一化相对置信度、排序与下一步核查建议 |

纯 Python 标准库、可离线运行。

## 示例

```bash
python tools/evidence_health.py --case-json case.json --as-of 2026-12-23
python tools/cross_case_link.py --cases cases.json --min-score 0.5
python tools/hypothesis_rank.py --hypotheses hyps.json
```

### 案卷 JSON 示例

```json
{
  "case_id": "A2026-00001",
  "evidence": [
    {"id": "E-001", "hash": "sha256…", "source": "现场东门", "collected_at": "2026-12-20 10:00:00",
     "custody": [{"time": "2026-12-20 10:00:00"}, {"time": "2026-12-20 11:00:00"}]}
  ],
  "documents": [{"id": "D-001", "number": "受案登记-001", "date": "2026-12-20", "signed": true}],
  "deadlines": [{"id": "L-001", "due": "2026-12-25", "done": false}]
}
```

### 案件实体 JSON 示例

```json
[{"case_id": "A", "title": "仓库被盗案",
  "entities": {"person": ["张三"], "phone": ["13800138000"], "plate": ["京A12345"], "address": ["东门仓库"]}}]
```

## 口径说明

- 健康度：证据完整性按每项证据四项检查（hash/source/collected_at/custody）平均；证据链要求 custody 非空且时间非递减；文书检查编号/日期/签章；期限检查已办结或未过 `as_of`。无对应数据时该项按满分并给出低优先级提示，不静默忽略。
- 串并权重：手机号 0.95、车牌 0.90、人员 0.70、地址 0.55、物品 0.45、时间 0.35；相似度 `1 - Π(1-w)`；实体归一化去空格/`·`/`-` 并转大写。
- 假设推演：`logit = ln(prior/(1-prior)) + 1.2·Σ(w·r)_support − 1.2·Σ(w·r)_contradict`；结果仅用于证据补强与侦查思路排序。

## 边界与护栏

- 输出仅作办案辅助与自查提示，不构成法律意见、证据效力认定或事实认定；健康度评分不替代法制审核。
- 跨案相似度与假设排序均为线索候选，必须保留依据并人工复核，不得据此直接采取强制措施。
- 缺字段/无数据如实列出，不脑补缺失项。

## 自测

```bash
python tests/test_kit.py
```

7 项用例通过：完整案卷满分、缺项与逾期告警、空案卷风险等级、跨案手机号+人员串并、无实体告警、假设排序与归一化、缺先验告警。
