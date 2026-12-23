---
name: hash-chain-audit
description: "防篡改哈希链留痕与校验技能：对关键办案操作、证据流转、文书生成等日志以 append-only SHA-256 哈希链写入 JSONL，并通过重算哈希校验链完整性，定位篡改/断裂位置，导出可追溯的审计报告。"
version: 1.0.0
display_name: "防篡改哈希链审计"
tags: ["audit", "hash-chain", "integrity", "evidence", "取证留痕", "防篡改"]
author: "xizhao-team"
license: "Apache-2.0"
---

# 防篡改哈希链审计（hash-chain-audit）

本技能为关键操作日志与证据流转记录提供**只追加（append-only）的 SHA-256 哈希链留痕与完整性校验**，纯 Python 标准库实现，可离线运行。

## 何时使用

- 需要对案件办理过程中的关键操作（如证据入库、证据调取、文书生成、审批、导出等）写入不可悄悄改写的审计记录。
- 需要验证一段操作日志是否被篡改、删除、插入或重排，并精确定位到出问题的记录序号。
- 需要把校验结果导出为结构化审计报告，随案卷或交付物一并归档。

不适用：替代司法鉴定、替代电子数据原始介质固定（如可信时间戳、区块链存证）；高对抗场景建议将链尾哈希另行锚定到外部可信载体（可信时间戳服务、只读介质、上级系统等）。

## 记录格式

每次 `append` 向 JSONL 文件追加一行 JSON（UTF-8）：

| 字段 | 说明 |
| --- | --- |
| `seq` | 序号，从 1 开始连续递增 |
| `ts` | 记录时间（UTC ISO 8601，如 `2026-12-19T02:00:00Z`；可用 `--ts` 指定） |
| `actor` | 操作主体（如办案人员编号、系统模块名） |
| `action` | 操作类型（如 `evidence.intake`、`document.export`） |
| `payload` | 业务负载（任意 JSON 值；规范化为 canonical JSON 后参与哈希） |
| `payload_hash` | `sha256(canonical_json(payload))` |
| `prev_hash` | 上一条记录的 `hash`；创世记录为 64 个 `0` |
| `hash` | `sha256(prev_hash + canonical_json(除 hash 外的整条记录))` |

其中 `canonical_json` 为：键按字典序排序、分隔符无空格（`,` 与 `:`）、UTF-8 原文不转义（`ensure_ascii=False`）。

## 使用方式

```bash
# 追加记录（--payload 为 JSON 字符串；非 JSON 文本会被包装为 {"text": "..."}）
python scripts/hash_chain.py append --file chain.jsonl --actor "officer:zhang" \
    --action "evidence.intake" --payload '{"evidence_id":"E-001","sha256":"abc..."}'

# 指定时间追加（便于测试/回放）
python scripts/hash_chain.py append --file chain.jsonl --actor "system" \
    --action "document.export" --payload '{"doc":"起诉意见书"}' --ts 2026-12-19T10:00:00Z

# 校验链完整性（完整时退出码 0；发现断裂/篡改时退出码 1，并输出断裂位置与期望/实际哈希）
python scripts/hash_chain.py verify --file chain.jsonl

# 校验并导出审计报告 JSON
python scripts/hash_chain.py export --file chain.jsonl --out report.json

# 运行自测
python scripts/test_hash_chain.py
```

作为模块调用：

```python
from hash_chain import append_record, verify_chain, export_report
append_record("chain.jsonl", actor="officer:zhang", action="evidence.intake", payload={"evidence_id": "E-001"})
report = verify_chain("chain.jsonl")
print(report["ok"], report["total"], report["broken_at"])
```

## 校验输出约定

`verify` 输出 JSON：

```json
{
  "ok": true,
  "total": 2,
  "broken_at": null,
  "errors": [],
  "first_ts": "2026-12-19T02:00:00Z",
  "last_ts": "2026-12-19T02:01:00Z",
  "head_hash": "……64 位十六进制……",
  "genesis_hash": "0000…0000"
}
```

校验失败的 `errors` 元素示例：

```json
{
  "seq": 2,
  "type": "hash_mismatch",
  "detail": "记录内容重算哈希与记录中的 hash 不一致（疑似被篡改）",
  "expected_hash": "……",
  "actual_hash": "……",
  "expected_prev_hash": "……",
  "actual_prev_hash": "……"
}
```

`broken_at` 为第一条出错记录的 `seq`（若缺失/无法解析则给出定位信息）。常见错误类型：`invalid_json`、`seq_mismatch`、`prev_hash_mismatch`、`payload_hash_mismatch`、`hash_mismatch`、`missing_record`（序号跳号/删除）。

## 合规与安全提示

- 哈希链只能证明"链内记录自写入后未被改动"，不能证明写入内容本身真实；**链尾哈希应定期外部锚定**（可信时间戳、上级系统、只读归档）。
- 本工具仅作技术辅助，不构成法律意见或鉴定意见；记录内容应避免写入不必要的个人隐私信息，敏感字段宜先脱敏再入链。
- 若日志文件被整体重写（攻击者重算整条链），需依赖外部锚定的 `head_hash` 进行比对发现。
