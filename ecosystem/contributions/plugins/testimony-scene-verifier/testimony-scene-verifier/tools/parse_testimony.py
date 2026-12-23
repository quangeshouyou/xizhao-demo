#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
parse_testimony —— 证言中文空间语义解析（仅解析，不做几何判断）
================================================================
输出观察者位置、可见性/位置/距离断言草稿（claims），可选附带场景名称匹配结果，
便于调用方检查解析质量或在标注场景前预览断言。

CLI：
    python tools/parse_testimony.py --testimony "我站在门口，看到张三蹲在冰箱旁边，离我大约3米。"
    python tools/parse_testimony.py --request req.json [--output-json out.json]
"""

from __future__ import annotations

import argparse
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from verify_scene import (  # noqa: E402
    build_request_from_args,
    load_json_arg,
    normalize_scene,
    parse_claims,
    resolve_entity,
    write_output,
)


def parse_testimony(text, scene=None, observer=None):
    """解析单份证言，返回断言草稿；scene 仅用于标注名称匹配结果，不参与几何核验。"""
    parsed = parse_claims(text or "")
    scene_norm = normalize_scene(scene) if scene else None
    claims = []
    clarifications = []
    obs_place = parsed["observer_place"]
    observer_place_entity = None
    if scene_norm and obs_place:
        ent, _ = resolve_entity(obs_place, scene_norm, kinds=("object", "room", "anchor"))
        if ent is None:
            clarifications.append("未在场景中找到观察者所在地点‘%s’" % obs_place)
        else:
            observer_place_entity = {"id": ent["id"], "name": ent["name"], "kind": ent["kind"]}
    for d in parsed["claims"]:
        item = {
            "type": d["type"],
            "subject": d.get("subject") or "我",
            "target": d.get("target") or "",
            "place": d.get("place"),
            "polarity": d.get("polarity"),
            "claimed_m": d.get("claimed_m"),
            "qualitative": d.get("qualitative"),
            "sentence": d.get("sentence") or "",
            "raw": d.get("raw") or "",
        }
        if scene_norm:
            kinds = ("object", "anchor") if d["type"] in ("visibility", "distance") else ("object", "anchor", "room")
            ent, _ = resolve_entity(item["target"], scene_norm, kinds=kinds)
            item["target_matched"] = {"id": ent["id"], "name": ent["name"], "kind": ent["kind"]} if ent else None
            if item["target"] and ent is None:
                clarifications.append("未在场景中找到‘%s’（%s 断言目标）" % (item["target"], d["type"]))
            if d["type"] == "location":
                pent, _ = resolve_entity(item["place"] or "", scene_norm, kinds=("object", "room", "anchor"))
                item["place_matched"] = {"id": pent["id"], "name": pent["name"], "kind": pent["kind"]} if pent else None
                if item["place"] and pent is None:
                    clarifications.append("未在场景中找到‘%s’（位置断言地点）" % item["place"])
        claims.append(item)
    return {
        "ok": True,
        "tool": "testimony_scene_parse",
        "text": text or "",
        "observer": observer if isinstance(observer, dict) else None,
        "observer_place": obs_place,
        "observer_place_matched": observer_place_entity,
        "sentences": parsed.get("sentences") or [],
        "claims": claims,
        "claim_count": len(claims),
        "clarifications": clarifications,
        "note": "仅语义解析，不做几何核验；几何核验请调用 verify_scene。",
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description="解析证言中的空间断言（仅解析）")
    ap.add_argument("--request", default="", help="请求体 JSON 文件路径或 JSON 字符串")
    ap.add_argument("--scene", default="", help="可选：场景 JSON（用于名称匹配标注）")
    ap.add_argument("--testimony", default="", help="证言文本")
    ap.add_argument("--observer", default="", help="可选：观察者 JSON")
    ap.add_argument("--output-json", default="", help="将结果 JSON 写入该文件")
    args = ap.parse_args(argv)
    req = build_request_from_args(args)
    text = args.testimony or req.get("testimony") or ""
    if not text and req.get("testimonies"):
        first = req["testimonies"][0]
        text = first.get("text", "") if isinstance(first, dict) else str(first)
    scene = load_json_arg(args.scene) if args.scene else req.get("scene")
    observer = load_json_arg(args.observer) if args.observer else req.get("observer")
    res = parse_testimony(text, scene, observer)
    write_output(res, args.output_json)
    return 0


if __name__ == "__main__":
    sys.exit(main())
