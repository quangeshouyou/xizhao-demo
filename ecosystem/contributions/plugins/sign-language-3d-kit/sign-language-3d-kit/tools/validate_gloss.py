#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""validate_gloss - 校验中文->手语 gloss JSON 是否符合约定 schema（离线、纯标准库）。

CLI:
    python tools/validate_gloss.py --gloss '{"gloss":[{"word":"明天","type":"sign","emotion":"neutral"}]}'
    python tools/validate_gloss.py --gloss gloss.json --output-json out.json
    python tools/validate_gloss.py --request req.json
"""
from __future__ import annotations
import argparse
import json
import sys

TYPES = ("sign", "fingerspell", "number", "name", "unknown")
EMOTIONS = ("neutral", "question", "negation", "emphasis")
MAX_WORDS = 40


def load_json_arg(value):
    v = (value or "").strip()
    if not v:
        return None
    if v[0] in "[{":
        return json.loads(v)
    with open(v, encoding="utf-8-sig") as f:
        return json.load(f)


def normalize_gloss(data):
    if isinstance(data, dict):
        g = data.get("gloss")
        if g is None:
            g = data.get("items")
    else:
        g = data
    if isinstance(g, str):
        try:
            g = json.loads(g)
        except Exception:
            g = None
    return g if isinstance(g, list) else None


def validate(data):
    issues = []
    warnings = []
    gloss = normalize_gloss(data)
    if gloss is None:
        msg = "缺少 gloss 数组（支持 {\"gloss\":[...]} 或 [...]）"
        return {"ok": False, "tool": "sign_gloss_validate", "code": "BAD_REQUEST", "message": msg,
                "word_count": 0, "valid_items": 0, "type_counts": {}, "emotion_counts": {},
                "issues": [{"severity": "error", "index": None, "field": "gloss", "message": msg}],
                "warnings": [], "requires_human_review": False}
    if len(gloss) == 0:
        issues.append({"severity": "error", "index": None, "field": "gloss", "message": "gloss 为空"})
    if len(gloss) > MAX_WORDS:
        issues.append({"severity": "warning", "index": None, "field": "gloss",
                       "message": "gloss 超过 %d 项（C 侧将截断）" % MAX_WORDS})
    tc, ec, bad = {}, {}, 0
    for i, it in enumerate(gloss):
        if not isinstance(it, dict):
            issues.append({"severity": "error", "index": i, "field": "item", "message": "条目不是对象"})
            bad += 1
            continue
        word = str(it.get("word") or "").strip()
        if not word:
            issues.append({"severity": "error", "index": i, "field": "word", "message": "word 为空"})
            bad += 1
        elif len(word.encode("utf-8")) > 64:
            issues.append({"severity": "warning", "index": i, "field": "word",
                           "message": "word 超过 64 字节（C 侧会截断）"})
        t = str(it.get("type") or "sign")
        if t not in TYPES:
            issues.append({"severity": "warning", "index": i, "field": "type",
                           "message": "非法 type %r（将归一为 sign）" % t})
            t = "sign"
        e = str(it.get("emotion") or "neutral")
        if e not in EMOTIONS:
            issues.append({"severity": "warning", "index": i, "field": "emotion",
                           "message": "非法 emotion %r（将归一为 neutral）" % e})
            e = "neutral"
        tc[t] = tc.get(t, 0) + 1
        ec[e] = ec.get(e, 0) + 1
    ok = bad == 0 and not any(x["severity"] == "error" for x in issues)
    return {"ok": ok, "tool": "sign_gloss_validate", "word_count": len(gloss),
            "valid_items": len(gloss) - bad, "type_counts": tc, "emotion_counts": ec,
            "issues": issues, "warnings": warnings, "requires_human_review": False}


def main(argv=None):
    ap = argparse.ArgumentParser(description="校验中文->手语 gloss JSON")
    ap.add_argument("--gloss", default="", help="gloss JSON（文件路径或 JSON 字符串）")
    ap.add_argument("--request", default="", help="统一请求体 JSON（文件路径或字符串），含 gloss/text")
    ap.add_argument("--output-json", default="", help="将结果 JSON 写入该文件路径")
    args = ap.parse_args(argv)
    try:
        data = load_json_arg(args.request) if args.request else load_json_arg(args.gloss)
        if data is None and not sys.stdin.isatty():
            raw = sys.stdin.read()
            data = json.loads(raw) if raw.strip() else None
    except Exception as exc:
        out = {"ok": False, "tool": "sign_gloss_validate", "code": "BAD_REQUEST",
               "message": "JSON 解析失败: %s" % exc, "issues": [], "warnings": []}
        print(json.dumps(out, ensure_ascii=False))
        return 1
    if data is None:
        out = {"ok": False, "tool": "sign_gloss_validate", "code": "NO_INPUT",
               "message": "未提供 gloss 或 request", "issues": [], "warnings": []}
        print(json.dumps(out, ensure_ascii=False))
        return 1
    out = validate(data)
    text = json.dumps(out, ensure_ascii=False, indent=2)
    print(text)
    if args.output_json:
        with open(args.output_json, "w", encoding="utf-8") as f:
            f.write(text)
    return 0 if out.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
