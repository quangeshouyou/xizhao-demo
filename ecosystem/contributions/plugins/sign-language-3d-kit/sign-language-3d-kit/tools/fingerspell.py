#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""fingerspell - 拼音 -> 字母指语序列（归一 + 非法字符校验，离线、纯标准库）。

说明：不内置中文->拼音词典；调用方需提供拼音（如 dongmen / dong1 men2）。
CLI:
    python tools/fingerspell.py --word 东门 --pinyin dongmen
    python tools/fingerspell.py --items '[{"word":"东门","pinyin":"dongmen"}]'
"""
from __future__ import annotations
import argparse
import json
import sys

LETTERS = set("abcdefghijklmnopqrstuvwxyz")
DIGITS = set("0123456789")
SEPS = set("'’ -")


def normalize_pinyin(pinyin):
    """归一拼音：小写、去空白/分隔符/声调数字、ü→v；返回 (letters, bad_chars)。"""
    raw = str(pinyin or "").strip().lower()
    letters = []
    bad = []
    for ch in raw:
        if ch in SEPS or ch.isspace():
            continue
        if ch in DIGITS:
            continue
        if ch in LETTERS:
            letters.append(ch)
        elif ch == "ü":
            letters.append("v")
        else:
            bad.append(ch)
    return "".join(letters), bad


def process_item(word, pinyin):
    word = str(word or "").strip()
    issues = []
    if not word:
        issues.append({"severity": "error", "field": "word", "message": "word 为空"})
    if not str(pinyin or "").strip():
        issues.append({"severity": "error", "field": "pinyin", "message": "缺少拼音（无法转字母指语）"})
        return {"word": word, "pinyin": "", "letters": [], "letter_count": 0,
                "ok": False, "issues": issues}
    letters, bad = normalize_pinyin(pinyin)
    for ch in sorted(set(bad)):
        issues.append({"severity": "error", "field": "pinyin",
                       "message": "拼音含非法字符 %r（仅允许 a-z、ü、声调数字、空格/分隔符）" % ch})
    if not letters and not bad:
        issues.append({"severity": "error", "field": "pinyin", "message": "拼音无有效字母"})
    return {"word": word, "pinyin": letters, "letters": list(letters),
            "letter_count": len(letters), "ok": not any(i["severity"] == "error" for i in issues),
            "issues": issues}


def process_items(items):
    results = [process_item(it.get("word"), it.get("pinyin")) for it in items]
    ok = all(r["ok"] for r in results) and len(results) > 0
    return {"ok": ok, "tool": "sign_fingerspell", "count": len(results), "items": results,
            "requires_human_review": False}


def main(argv=None):
    ap = argparse.ArgumentParser(description="拼音 -> 字母指语序列")
    ap.add_argument("--word", default="", help="词语")
    ap.add_argument("--pinyin", default="", help="拼音")
    ap.add_argument("--items", default="", help="JSON 数组 [{word,pinyin}]（文件路径或字符串）")
    ap.add_argument("--output-json", default="", help="将结果 JSON 写入该文件路径")
    args = ap.parse_args(argv)
    try:
        if args.items:
            v = args.items.strip()
            items = json.loads(v) if v[0] in "[{" else json.load(open(v, encoding="utf-8-sig"))
            if isinstance(items, dict):
                items = items.get("items") or items.get("words") or []
            out = process_items(items)
        elif args.word or args.pinyin:
            out = process_items([{"word": args.word, "pinyin": args.pinyin}])
        else:
            out = {"ok": False, "tool": "sign_fingerspell", "code": "NO_INPUT",
                   "message": "请提供 --word/--pinyin 或 --items"}
    except Exception as exc:
        out = {"ok": False, "tool": "sign_fingerspell", "code": "BAD_REQUEST",
               "message": "参数解析失败: %s" % exc}
    text = json.dumps(out, ensure_ascii=False, indent=2)
    print(text)
    if args.output_json:
        with open(args.output_json, "w", encoding="utf-8") as f:
            f.write(text)
    return 0 if out.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
