#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
cross_examine —— 多份证言互核
==============================
对同一目标可见性相反（看到 vs 没看到）或位置声称相距超过 2 米的证言对输出冲突条目，
并给出每份证言的逐条核验摘要。

CLI：
    python tools/cross_examine.py --request req.json [--output-json out.json]
    python tools/cross_examine.py --scene scene.json --testimonies t.json
"""

from __future__ import annotations

import argparse
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from verify_scene import (  # noqa: E402
    build_request_from_args,
    cross_examine,
    load_json_arg,
    normalize_scene,
    verify_one,
    write_output,
)


def run_cross_examine(scene, testimonies, observer=None):
    """接受场景 + 多份证言 [{"id","speaker","text"}]，返回互核结果。"""
    scene_norm = normalize_scene(scene)
    clarifications = []
    cache = {}
    results = []
    for i, t in enumerate(testimonies or []):
        if not isinstance(t, dict) or not (t.get("text") or "").strip():
            continue
        entry = {
            "id": str(t.get("id") or ("t%d" % (i + 1))),
            "speaker": str(t.get("speaker") or ("证人%d" % (i + 1))),
            "text": str(t.get("text")),
        }
        results.append(verify_one(entry, scene_norm, observer, clarifications, cache))
    cross = cross_examine(scene_norm, results)
    seen, clar = set(), []
    for c in clarifications:
        if c not in seen:
            seen.add(c)
            clar.append(c)
    conflicts = sum(1 for x in cross if x["status"] == "contradicted")
    doubts = sum(1 for x in cross if x["status"] == "questionable")
    summary_text = (
        "互核 %d 份证言，发现 %d 处冲突（矛盾 %d、存疑 %d）。" % (len(results), len(cross), conflicts, doubts)
        if results else "未提供有效证言。"
    )
    return {
        "ok": True,
        "tool": "testimony_scene_cross_examine",
        "scene": {
            "name": scene_norm["name"],
            "dims": scene_norm["dims"],
            "object_count": len(scene_norm["objects"]),
            "anchor_count": len(scene_norm["anchors"]),
        },
        "testimony_count": len(results),
        "results_brief": [
            {"id": r["id"], "speaker": r["speaker"], "status": r["status"],
             "confidence": r["confidence"], "claim_count": len(r["claims"])}
            for r in results
        ],
        "cross_exam": cross,
        "summary": {
            "testimonies": len(results),
            "conflicts": len(cross),
            "contradicted": conflicts,
            "questionable": doubts,
            "text": summary_text,
        },
        "clarifications": clar,
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description="多份证言互核")
    ap.add_argument("--request", default="", help="请求体 JSON 文件路径或 JSON 字符串")
    ap.add_argument("--scene", default="", help="场景 JSON 文件路径或 JSON 字符串")
    ap.add_argument("--testimonies", default="", help="多份证言 JSON（文件路径或字符串）")
    ap.add_argument("--testimony", default="", help="可选：单份证言（与 testimonies 合并）")
    ap.add_argument("--observer", default="", help="可选：观察者 JSON")
    ap.add_argument("--output-json", default="", help="将结果 JSON 写入该文件")
    args = ap.parse_args(argv)
    req = build_request_from_args(args)
    scene = load_json_arg(args.scene) if args.scene else req.get("scene")
    observer = load_json_arg(args.observer) if args.observer else req.get("observer")
    testimonies = list(req.get("testimonies") or [])
    if req.get("testimony"):
        testimonies.insert(0, {"id": "s1", "speaker": "证人", "text": req["testimony"]})
    res = run_cross_examine(scene, testimonies, observer)
    write_output(res, args.output_json)
    return 0


if __name__ == "__main__":
    sys.exit(main())
