#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
list_objects —— 列出场景对象 / 锚点 / 房间及其 AABB 与米制坐标
==============================================================
帮助调用方查看场景里可用的名称（对象名、房间名、锚点标签）与坐标，便于拼接
observer.pos / 证言文本中的地点名称，排查“未在场景中找到”的澄清项。

CLI：
    python tools/list_objects.py --scene scene.json [--output-json out.json]
    python tools/list_objects.py --request req.json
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
    write_output,
)


def _r(v, nd=3):
    return [round(float(x), nd) for x in v]


def list_objects(scene):
    """返回场景对象/锚点/房间清单（含 AABB、中心、尺寸）与常用别名提示。"""
    norm = normalize_scene(scene)
    objects = [
        {
            "id": o["id"], "name": o["name"], "type": o["type"],
            "min": _r(o["aabb"][0]), "max": _r(o["aabb"][1]),
            "center": _r(o["center"]), "size": _r(o["size"]),
        }
        for o in norm["objects"]
    ]
    anchors = [
        {
            "id": a["id"], "label": a["label"], "kind": a["kind"],
            "pos_m": _r(a["pos"]), "aabb_side_m": 0.15,
        }
        for a in norm["anchors"]
    ]
    rooms = [
        {
            "id": rm["id"], "name": rm["name"],
            "min": _r(rm["aabb"][0]), "max": _r(rm["aabb"][1]),
            "center": _r(rm["center"]), "size": _r(rm["size"]),
        }
        for rm in norm["rooms"]
    ]
    names = [o["name"] for o in objects] + [a["label"] for a in anchors] + [rm["name"] for rm in rooms]
    text = "场景“%s”：%d 个对象、%d 个锚点、%d 个房间；可用名称：%s。" % (
        norm["name"], len(objects), len(anchors), len(rooms),
        "、".join(names[:30]) + ("…" if len(names) > 30 else "") if names else "（无）")
    return {
        "ok": True,
        "tool": "testimony_scene_list_objects",
        "scene": {"name": norm["name"], "dims": norm["dims"]},
        "objects": objects,
        "anchors": anchors,
        "rooms": rooms,
        "aliases_hint": {
            "门": ["门", "门口", "入口", "房门", "大门", "正门", "后门"],
            "窗": ["窗", "窗户", "窗边", "窗台", "窗子", "窗前"],
            "墙": ["墙", "墙壁", "墙角", "墙边", "墙面", "墙根"],
            "方位": "证言中的“旁/边/附近/里/中/上/下/内/外/前/后”等后缀会自动剥离后匹配",
        },
        "summary_text": text,
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description="列出场景对象/锚点/房间及 AABB")
    ap.add_argument("--request", default="", help="请求体 JSON 文件路径或 JSON 字符串")
    ap.add_argument("--scene", default="", help="场景 JSON 文件路径或 JSON 字符串")
    ap.add_argument("--output-json", default="", help="将结果 JSON 写入该文件")
    args = ap.parse_args(argv)
    req = build_request_from_args(args)
    scene = load_json_arg(args.scene) if args.scene else req.get("scene")
    res = list_objects(scene or {})
    write_output(res, args.output_json)
    return 0


if __name__ == "__main__":
    sys.exit(main())
