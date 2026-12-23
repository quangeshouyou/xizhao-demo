---
name: legal-deadline-cn
description: "中国刑事办案期限计算技能：依据《刑事诉讼法》《人民警察法》《治安管理处罚法》等规定，对传唤/拘传、继续盘问、刑事拘留、审查批捕、逮捕后侦查羁押、取保候审、监视居住、行政拘留等环节计算各节点截止时间、剩余小时、是否超期，并给出 T-72h/T-24h/T-12h/T-4h 分级预警。"
version: 1.0.0
display_name: "中国刑事办案期限计算"
tags: ["legal", "criminal-procedure", "deadline", "china", "刑诉期限", "办案期限"]
author: "xizhao-team"
license: "Apache-2.0"
---

# 中国刑事办案期限计算（legal-deadline-cn）

本技能用于刑侦、法制、检察辅助等场景的**办案期限快速核算与到期预警**。所有计算由本地 Python 脚本完成，纯标准库、可离线运行。

## 何时使用

- 录入或核对拘留、逮捕、传唤、取保候审等措施的起算时间后，需要立即得到各节点截止时间。
- 需要在案件管理看板、督办提醒中输出统一的期限 JSON 与预警等级。
- 需要批量核验"是否已超期""剩余多少小时""距离 T-72h / T-24h / T-12h / T-4h 哪一级预警"。

不适用：审批流程、个案法律意见、涉及节假日顺延或特殊审批（如第 157 条报请全国人大常委会延期审理）的判断——这些需由办案人员结合现行法与个案情况确认。

## 输入与输出约定

输入：强制措施类型 `measure`、起算时间 `start`（ISO 8601，如 `2026-12-10T09:00:00`），以及可选参数：

| 参数 | 说明 |
| --- | --- |
| `--now` | 当前时间（默认本机当前时间），便于测试与回放 |
| `--extend` | 刑事拘留延长日数（0–4） |
| `--case-type` | 刑事拘留重大嫌疑分子类型：`liucuan`（流窜作案）/`duoci`（多次作案）/`jiehuo`（结伙作案） |
| `--severe` | 传唤/拘传：案情特别重大、复杂，需要采取拘留、逮捕措施（24 小时） |
| `--approved` | 继续盘问：经县级以上公安机关批准延长（48 小时） |
| `--stage` | 逮捕后侦查羁押阶次 1–4（默认 1，`max` 表示全阶次） |
| `--days` / `--combined-days` | 行政拘留单次天数 / 合并执行天数 |

`measure` 取值：`summons`（传唤/拘传）、`continued_interrogation`（继续盘问）、`criminal_detention`（刑事拘留）、`arrest_review`（审查批捕）、`investigation_custody`（逮捕后侦查羁押）、`bail_pending_trial`（取保候审）、`residential_surveillance`（监视居住）、`administrative_detention`（行政拘留）。

输出：
- **JSON**：`measure`、`start`、`now`、`nodes`（每个节点含 `node`/`basis`/`deadline`/`remaining_hours`/`overdue`/`alert`/`alert_label`）、`final_deadline`、`remaining_hours`、`overdue`、`alert`、`notes`、`disclaimer`。
- **人类可读表格**：节点、法条依据、截止时间、剩余小时、状态/预警。
- 预警等级：`OVERDUE`（已超期）→ `T-4H` → `T-12H` → `T-24H` → `T-72H` → `NORMAL`（正常）。

## 使用方式

```bash
# 示例：刑事拘留 2026-12-10 09:00 起算，延长 4 日，当前时间 2026-12-19 10:00（已超期）
python scripts/deadline.py --measure criminal_detention --start 2026-12-10T09:00:00 --extend 4 --now 2026-12-19T10:00:00

# 仅输出 JSON
python scripts/deadline.py --measure arrest_review --start 2026-12-10T09:00:00 --now 2026-12-14T10:00:00 --format json

# 流窜作案：拘留后提请批捕可延长至 30 日
python scripts/deadline.py --measure criminal_detention --start 2026-12-10T09:00:00 --case-type liucuan

# 逮捕后侦查羁押全阶次（2 个月 +1 +2 +2）
python scripts/deadline.py --measure investigation_custody --start 2026-12-10T09:00:00 --stage max --format table

# 运行自测
python scripts/test_deadline.py
```

作为模块调用：

```python
from deadline import compute
result = compute("criminal_detention", "2026-12-10T09:00:00", extend=4, now="2026-12-19T10:00:00")
print(result["overdue"], result["alert"], result["final_deadline"])
```

## 计算规则要点

- **起算**：期间以时、日、月计算，期间开始的时和日不算在期间以内（《刑事诉讼法》第 105 条）。按日、按月计算的期限自次日起算，届满日为当日 24:00（脚本记为 `23:59:59`）。
- **按月**：自起算日对应日至下月同日为一个月；下月无同日的以该月最后一日为届满日。
- **自然日**：本版本按自然日计算，不因节假日顺延；`holidays` 参数为扩展预留。
- 逐条规则与法条出处见 `references/legal_rules.md`。

## 合规声明

> 本技能输出仅为**期限核算的辅助参考**，不构成法律意见，不能替代办案人员、法制部门或司法机关的专业判断。法律条文序号与内容可能因法律修正而变化，一切以**现行有效法律法规**及有权机关的解释、认定为准。使用前请人工复核起算时点、审批延长依据与送达日期等关键事实。
