#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""dict_validate - 校验手语词典 JSON/CSV 导入数据（重复/缺拼音/非法字符，离线、纯标准库）。

CLI:
    python tools/dict_validate.py --dict words.json --format json
    python tools/dict_validate.py --dict words.csv --format csv [--existing known.json]
"""
from __future__ import annotations
import argparse
import csv
import io
import json
import re
import sys

PINYIN_RE = re.compile(r"^[a-züv0-9'\- ]*$", re.IGNORECASE)
MAX_WORD_BYTES = 32 * 3

ALIASES = {
    "word": ("word", "词", "词目", "词条", "name", "手语词"),
    "pinyin": ("pinyin", "拼音", "拼写"),
    "category": ("category", "分类", "类别"),
    "desc": ("desc", "description", "说明", "描述", "释义"),
}


def _pick(row, key):
    for k in ALIASES[key]:
        if k in row and str(row[k]).strip() != "":
            return str(row[k]).strip()
    return ""


def parse_dict(text, fmt="auto"):
    text = (text or "").lstrip("﻿").strip()
    if not text:
        return [], "空输入"
    fmt = (fmt or "auto").lower()
    if fmt == "auto":
        fmt = "json" if text[0] in "[{" else "csv"
    if fmt == "json":
        data = json.loads(text)
        if isinstance(data, dict):
            data = data.get("words") or data.get("data") or data.get("entries") or []
        if not isinstance(data, list):
            raise ValueError("JSON 词典需为数组或 {words:[...]}")
        out = []
        for row in data:
            if isinstance(row, dict):
                out.append({"word": _pick(row, "word"), "pinyin": _pick(row, "pinyin"),
                            "category": _pick(row, "category"), "desc": _pick(row, "desc")})
            elif isinstance(row, str):
                out.append({"word": row.strip(), "pinyin": "", "category": "", "desc": ""})
        return out, None
    # csv / tsv
    delim = "\t" if (fmt == "tsv" or ("\t" in text.splitlines()[0] and "," not in text.splitlines()[0])) else ","
    rows = list(csv.reader(io.StringIO(text), delimiter=delim))
    if not rows:
        return [], "CSV 为空"
    header = [c.strip().lower() for c in rows[0]]
    start = 1
    if not any(h in [a.lower() for k in ALIASES.values() for a in k] for h in header):
        header = ["word", "pinyin", "category", "desc"]
        start = 0
    out = []
    for r in rows[start:]:
        if not any(c.strip() for c in r):
            continue
        row = {header[i]: (r[i] if i < len(r) else "") for i in range(len(header))}
        out.append({"word": _pick(row, "word"), "pinyin": _pick(row, "pinyin"),
                    "category": _pick(row, "category"), "desc": _pick(row, "desc")})
    return out, None


def norm_word(w):
    return "".join(str(w or "").split()).lower()


def validate_entries(entries, existing=None):
    existing_keys = set()
    if isinstance(existing, str):
        existing = [x for x in re.split(r"[\n,，]+", existing) if x.strip()]
    for x in (existing or []):
        if isinstance(x, dict):
            x = x.get("word", "")
        k = norm_word(x)
        if k:
            existing_keys.add(k)
    seen = set()
    issues = []
    valid = 0
    dup = 0
    missing_py = 0
    invalid = 0
    for i, e in enumerate(entries):
        word = str(e.get("word") or "").strip()
        py = str(e.get("pinyin") or "").strip()
        if not word:
            issues.append({"row": i + 1, "word": "", "type": "empty_word", "message": "word 为空"})
            invalid += 1
            continue
        if len(word.encode("utf-8")) > MAX_WORD_BYTES:
            issues.append({"row": i + 1, "word": word[:16], "type": "word_too_long",
                           "message": "word 超过 32 个汉字/96 字节"})
            invalid += 1
            continue
        k = norm_word(word)
        if k in seen:
            issues.append({"row": i + 1, "word": word, "type": "duplicate_in_batch",
                           "message": "批内重复"})
            dup += 1
            continue
        if k in existing_keys:
            issues.append({"row": i + 1, "word": word, "type": "duplicate_existing",
                           "message": "与现有词典重复"})
            dup += 1
            continue
        seen.add(k)
        if not py:
            issues.append({"row": i + 1, "word": word, "type": "missing_pinyin",
                           "message": "缺拼音（无法字母指语回退）"})
            missing_py += 1
        elif not PINYIN_RE.match(py):
            issues.append({"row": i + 1, "word": word, "type": "invalid_pinyin",
                           "message": "拼音含非法字符: %r" % py})
            invalid += 1
            continue
        valid += 1
    ok = invalid == 0 and dup == 0 and len(entries) > 0
    return {"ok": ok, "tool": "sign_dict_validate", "total": len(entries), "valid": valid,
            "invalid": invalid, "duplicates": dup, "missing_pinyin": missing_py,
            "issues": issues[:200], "issue_total": len(issues),
            "requires_human_review": missing_py > 0}


def main(argv=None):
    ap = argparse.ArgumentParser(description="校验手语词典 JSON/CSV 导入数据")
    ap.add_argument("--dict", required=True, help="词典数据（文件路径或 JSON/CSV 字符串）")
    ap.add_argument("--format", default="auto", help="auto|json|csv")
    ap.add_argument("--existing", default="", help="已有词 JSON 数组或逗号分隔词表")
    ap.add_argument("--output-json", default="", help="将结果 JSON 写入该文件路径")
    args = ap.parse_args(argv)
    try:
        raw = args.dict.strip()
        if not raw.startswith(("[", "{", "word", "词", "pinyin")):
            with open(raw, encoding="utf-8-sig") as f:
                raw = f.read()
        entries, err = parse_dict(raw, args.format)
        if err:
            out = {"ok": False, "tool": "sign_dict_validate", "code": "BAD_REQUEST", "message": err,
                   "issues": []}
        else:
            existing = None
            if args.existing:
                ex = args.existing.strip()
                if ex and ex[0] in "[{":
                    existing = json.loads(ex)
                elif ex and not ex.replace(" ", "").replace("，", "").replace(",", "").replace("\n", "").isalnum():
                    existing = ex
                else:
                    existing = ex
            out = validate_entries(entries, existing)
    except Exception as exc:
        out = {"ok": False, "tool": "sign_dict_validate", "code": "BAD_REQUEST",
               "message": "解析失败: %s" % exc, "issues": []}
    text = json.dumps(out, ensure_ascii=False, indent=2)
    print(text)
    if args.output_json:
        with open(args.output_json, "w", encoding="utf-8") as f:
            f.write(text)
    return 0 if out.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
