#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
防篡改哈希链审计工具（hash-chain-audit）
==========================================

仅使用 Python 标准库实现 append-only SHA-256 哈希链的写入、校验与报告导出。

记录格式（JSONL，每行一条）：
    {
      "seq": 1,                     # 序号，从 1 开始连续递增
      "ts": "2026-12-19T02:00:00Z", # 记录时间（UTC ISO 8601）
      "actor": "officer:zhang",     # 操作主体
      "action": "evidence.intake",  # 操作类型
      "payload": {...},             # 业务负载（任意 JSON 值）
      "payload_hash": "<sha256>",   # sha256(canonical_json(payload))
      "prev_hash": "<64 个 0>",     # 上一条记录的 hash；创世记录为 64 个 0
      "hash": "<sha256>"            # sha256(prev_hash + canonical_json(record_without_hash))
    }

canonical_json：键按字典序排序、分隔符为 (",", ":")、UTF-8 原文不转义（ensure_ascii=False）。

命令行示例：
    python scripts/hash_chain.py append --file chain.jsonl --actor xx --action yy --payload '{"k":"v"}'
    python scripts/hash_chain.py verify --file chain.jsonl
    python scripts/hash_chain.py export --file chain.jsonl --out report.json
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import sys
from datetime import datetime, timezone

GENESIS_HASH = "0" * 64

# 参与「记录内容哈希」的字段顺序无关（canonical_json 会排序）
HASH_COVERED_FIELDS = ("seq", "ts", "actor", "action", "payload", "payload_hash", "prev_hash")


# ---------------------------------------------------------------------------
# 基础函数
# ---------------------------------------------------------------------------

def sha256_hex(data):
    """计算 bytes/str 的 SHA-256 十六进制摘要。"""
    if isinstance(data, str):
        data = data.encode("utf-8")
    return hashlib.sha256(data).hexdigest()


def canonical_json(obj):
    """规范化 JSON：键排序、紧凑分隔符、保留中文原文。"""
    return json.dumps(obj, sort_keys=True, separators=(",", ":"), ensure_ascii=False)


def payload_hash_of(payload):
    """计算 payload 的 SHA-256。"""
    return sha256_hex(canonical_json(payload))


def compute_record_hash(prev_hash, record_without_hash):
    """计算记录哈希：sha256(prev_hash + canonical_json(record_without_hash))。"""
    body = {k: record_without_hash[k] for k in HASH_COVERED_FIELDS if k in record_without_hash}
    # 保留记录中可能存在的额外字段，使任何改动都可被发现
    for k, v in record_without_hash.items():
        if k not in body and k != "hash":
            body[k] = v
    return sha256_hex(prev_hash + canonical_json(body))


def normalize_ts(ts=None):
    """规范化时间戳为 UTC ISO 8601（以 Z 结尾）。未提供时取当前 UTC 时间。"""
    if ts is None:
        return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    if isinstance(ts, datetime):
        dt = ts
    elif isinstance(ts, str):
        text = ts.strip()
        try:
            dt = datetime.fromisoformat(text.replace("Z", "+00:00").replace("z", "+00:00"))
        except ValueError:
            raise ValueError("无法解析时间 ts=%r，请使用 ISO 格式，如 2026-12-19T10:00:00Z" % (ts,))
    else:
        raise ValueError("ts 类型不支持: %r" % (type(ts).__name__,))
    if dt.tzinfo is None:
        dt = dt.replace(tzinfo=timezone.utc)
    dt = dt.astimezone(timezone.utc)
    return dt.strftime("%Y-%m-%dT%H:%M:%SZ")


def parse_payload(value):
    """解析 payload：字符串按 JSON 解析；解析失败则包装为 {"text": 原文}；dict/list 等直接使用。"""
    if isinstance(value, str):
        text = value.strip()
        if text == "":
            return {}
        try:
            return json.loads(text)
        except ValueError:
            return {"text": value}
    return value


def _read_lines(path):
    """读取链文件，返回 [(行号, 原始行)]，跳过空行。"""
    if not os.path.exists(path):
        raise FileNotFoundError("链文件不存在: %s" % path)
    items = []
    with open(path, "r", encoding="utf-8") as fh:
        for lineno, line in enumerate(fh, start=1):
            if line.strip() == "":
                continue
            items.append((lineno, line.rstrip("\r\n")))
    return items


def _read_last_record(path):
    """读取链文件最后一条有效记录，返回 (record 或 None)。"""
    if not os.path.exists(path):
        return None
    lines = _read_lines(path)
    if not lines:
        return None
    lineno, text = lines[-1]
    try:
        rec = json.loads(text)
    except ValueError as exc:
        raise ValueError("链文件最后一行不是合法 JSON（第 %d 行）: %s" % (lineno, exc))
    if not isinstance(rec, dict) or "hash" not in rec or "seq" not in rec:
        raise ValueError("链文件最后一行不是合法的链记录（第 %d 行）" % lineno)
    return rec


# ---------------------------------------------------------------------------
# 对外接口
# ---------------------------------------------------------------------------

def append_record(file_path, actor, action, payload, ts=None):
    """向哈希链文件追加一条记录，返回新记录 dict。

    参数：
        file_path: JSONL 链文件路径（不存在则创建）。
        actor: 操作主体。
        action: 操作类型。
        payload: dict/list/标量，或 JSON 字符串（非 JSON 文本包装为 {"text": ...}）。
        ts: 可选时间戳（ISO 8601，缺省为当前 UTC 时间）。
    """
    if not actor or not str(actor).strip():
        raise ValueError("actor 不能为空")
    if not action or not str(action).strip():
        raise ValueError("action 不能为空")

    payload_obj = parse_payload(payload)
    last = _read_last_record(file_path)
    if last is None:
        seq = 1
        prev_hash = GENESIS_HASH
    else:
        seq = int(last["seq"]) + 1
        prev_hash = str(last["hash"])

    record = {
        "seq": seq,
        "ts": normalize_ts(ts),
        "actor": str(actor),
        "action": str(action),
        "payload": payload_obj,
        "payload_hash": payload_hash_of(payload_obj),
        "prev_hash": prev_hash,
    }
    record["hash"] = compute_record_hash(prev_hash, record)

    parent = os.path.dirname(os.path.abspath(file_path))
    if parent and not os.path.isdir(parent):
        os.makedirs(parent, exist_ok=True)
    with open(file_path, "a", encoding="utf-8", newline="\n") as fh:
        fh.write(json.dumps(record, ensure_ascii=False, separators=(",", ":")) + "\n")
        fh.flush()
        try:
            os.fsync(fh.fileno())
        except (AttributeError, OSError):
            pass
    return record


def verify_chain(file_path):
    """校验整个哈希链，返回校验结果 dict。

    返回字段：
        ok: bool 是否完整
        total: 合法解析的记录数
        broken_at: 第一条出错记录在文件中的 seq（无法取得时为序号位置，或行号信息）
        errors: [ {seq, line, type, detail, expected_hash, actual_hash,
                   expected_prev_hash, actual_prev_hash} ]
        first_ts / last_ts / head_hash / genesis_hash / file_sha256
    """
    result = {
        "ok": True,
        "file": os.path.abspath(file_path),
        "total": 0,
        "broken_at": None,
        "errors": [],
        "first_ts": None,
        "last_ts": None,
        "head_hash": None,
        "genesis_hash": GENESIS_HASH,
    }
    if not os.path.exists(file_path):
        result["ok"] = False
        result["broken_at"] = 0
        result["errors"].append({
            "seq": 0, "line": 0, "type": "file_not_found",
            "detail": "链文件不存在: %s" % file_path,
            "expected_hash": None, "actual_hash": None,
            "expected_prev_hash": None, "actual_prev_hash": None,
        })
        return result

    with open(file_path, "rb") as fh:
        result["file_sha256"] = hashlib.sha256(fh.read()).hexdigest()

    prev_hash = GENESIS_HASH
    expected_seq = 1
    total = 0
    lines = _read_lines(file_path)

    def add_error(seq, lineno, etype, detail, exp_h=None, act_h=None, exp_p=None, act_p=None):
        if result["ok"]:
            result["ok"] = False
            result["broken_at"] = seq
        result["errors"].append({
            "seq": seq, "line": lineno, "type": etype, "detail": detail,
            "expected_hash": exp_h, "actual_hash": act_h,
            "expected_prev_hash": exp_p, "actual_prev_hash": act_p,
        })

    for lineno, text in lines:
        try:
            rec = json.loads(text)
            if not isinstance(rec, dict):
                raise ValueError("记录不是 JSON 对象")
        except ValueError as exc:
            add_error(expected_seq, lineno, "invalid_json",
                      "第 %d 行无法解析为 JSON 对象: %s" % (lineno, exc))
            expected_seq += 1
            continue

        total += 1
        seq = rec.get("seq")
        actual_hash = rec.get("hash")
        actual_prev = rec.get("prev_hash")

        # 1) 序号连续性
        if seq != expected_seq:
            add_error(seq if isinstance(seq, int) else expected_seq, lineno, "seq_mismatch",
                      "序号不连续：期望 seq=%s，实际 seq=%r（可能被删除、插入或重排）" % (expected_seq, seq),
                      exp_p=prev_hash, act_p=actual_prev)
        # 2) 前哈希链接
        if actual_prev != prev_hash:
            add_error(seq, lineno, "prev_hash_mismatch",
                      "prev_hash 与上一条记录 hash 不一致（链在此处断裂）",
                      exp_p=prev_hash, act_p=actual_prev)
        # 3) payload_hash 自洽（payload 是否被改动）
        payload = rec.get("payload")
        exp_payload_hash = payload_hash_of(payload)
        if rec.get("payload_hash") != exp_payload_hash:
            add_error(seq, lineno, "payload_hash_mismatch",
                      "payload 重算哈希与记录中的 payload_hash 不一致（payload 疑似被篡改）",
                      exp_h=exp_payload_hash, act_h=rec.get("payload_hash"))
        # 4) 记录哈希
        exp_hash = compute_record_hash(prev_hash if actual_prev == prev_hash else (actual_prev or prev_hash), rec)
        if actual_hash != exp_hash:
            add_error(seq, lineno, "hash_mismatch",
                      "记录内容重算哈希与记录中的 hash 不一致（疑似被篡改）",
                      exp_h=exp_hash, act_h=actual_hash,
                      exp_p=prev_hash, act_p=actual_prev)

        if result["first_ts"] is None:
            result["first_ts"] = rec.get("ts")
        result["last_ts"] = rec.get("ts")
        # 后续期望值沿实际链推进，便于同时发现多处问题；若 hash 缺失则无法链继续
        prev_hash = actual_hash if isinstance(actual_hash, str) else ""
        expected_seq = (seq + 1) if isinstance(seq, int) else (expected_seq + 1)

    result["total"] = total
    result["head_hash"] = prev_hash if total else GENESIS_HASH
    if not result["ok"]:
        result["head_hash"] = result["head_hash"]
    return result


def export_report(file_path, out_path):
    """校验哈希链并导出审计报告 JSON 到 out_path，返回报告 dict。"""
    verification = verify_chain(file_path)
    records = []
    if os.path.exists(file_path):
        for lineno, text in _read_lines(file_path):
            try:
                rec = json.loads(text)
            except ValueError:
                records.append({"line": lineno, "raw_error": "invalid_json"})
                continue
            if isinstance(rec, dict):
                records.append({
                    "seq": rec.get("seq"),
                    "ts": rec.get("ts"),
                    "actor": rec.get("actor"),
                    "action": rec.get("action"),
                    "payload_hash": rec.get("payload_hash"),
                    "prev_hash": rec.get("prev_hash"),
                    "hash": rec.get("hash"),
                })
    report = {
        "report_type": "hash-chain-audit-report",
        "report_version": "1.0.0",
        "generated_at": normalize_ts(),
        "chain_file": os.path.abspath(file_path),
        "algorithm": "SHA-256",
        "hash_formula": "sha256(prev_hash + canonical_json(record_without_hash))",
        "record_count": verification["total"],
        "ok": verification["ok"],
        "broken_at": verification["broken_at"],
        "head_hash": verification["head_hash"],
        "genesis_hash": GENESIS_HASH,
        "first_ts": verification["first_ts"],
        "last_ts": verification["last_ts"],
        "file_sha256": verification.get("file_sha256"),
        "errors": verification["errors"],
        "records": records,
        "verification": verification,
        "note": "本报告由 hash-chain-audit 工具自动生成；链尾哈希建议另行外部锚定（可信时间戳/只读归档）。",
    }
    parent = os.path.dirname(os.path.abspath(out_path))
    if parent and not os.path.isdir(parent):
        os.makedirs(parent, exist_ok=True)
    with open(out_path, "w", encoding="utf-8", newline="\n") as fh:
        json.dump(report, fh, ensure_ascii=False, indent=2)
    return report


# ---------------------------------------------------------------------------
# 命令行入口
# ---------------------------------------------------------------------------

def build_parser():
    parser = argparse.ArgumentParser(
        prog="hash_chain.py",
        description="防篡改 SHA-256 哈希链审计工具（append / verify / export）",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_append = sub.add_parser("append", help="追加一条记录到哈希链（JSONL）")
    p_append.add_argument("--file", required=True, help="链文件路径（JSONL）")
    p_append.add_argument("--actor", required=True, help="操作主体")
    p_append.add_argument("--action", required=True, help="操作类型")
    p_append.add_argument("--payload", default="{}", help="业务负载 JSON 字符串")
    p_append.add_argument("--ts", default=None, help="记录时间（ISO 8601，缺省当前 UTC 时间）")

    p_verify = sub.add_parser("verify", help="校验哈希链完整性")
    p_verify.add_argument("--file", required=True, help="链文件路径（JSONL）")

    p_export = sub.add_parser("export", help="校验哈希链并导出审计报告 JSON")
    p_export.add_argument("--file", required=True, help="链文件路径（JSONL）")
    p_export.add_argument("--out", required=True, help="报告输出路径（JSON）")

    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)

    try:
        if args.command == "append":
            rec = append_record(args.file, args.actor, args.action, args.payload, ts=args.ts)
            print(json.dumps({"appended": True, "record": rec}, ensure_ascii=False, indent=2))
            return 0
        if args.command == "verify":
            report = verify_chain(args.file)
            print(json.dumps(report, ensure_ascii=False, indent=2))
            return 0 if report["ok"] else 1
        if args.command == "export":
            report = export_report(args.file, args.out)
            print(json.dumps({
                "exported": True, "out": os.path.abspath(args.out),
                "ok": report["ok"], "record_count": report["record_count"],
                "broken_at": report["broken_at"],
            }, ensure_ascii=False, indent=2))
            return 0
    except (ValueError, FileNotFoundError) as exc:
        print(json.dumps({"error": str(exc)}, ensure_ascii=False), file=sys.stderr)
        return 2
    return 1


if __name__ == "__main__":
    sys.exit(main())
