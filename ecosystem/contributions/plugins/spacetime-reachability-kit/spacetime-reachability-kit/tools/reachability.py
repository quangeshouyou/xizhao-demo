#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""reachability - 时空可达性推理（纯标准库、离线）。"""
from __future__ import annotations
import argparse
import json
import math
import sys
from datetime import datetime, timezone

DEFAULTS = {"walk_mps": 1.5, "jog_mps": 3.0, "run_mps": 5.0, "drive_mps": 12.0,
            "same_place_radius": 1.5, "coincide_window_s": 60}
TIME_FMTS = ("%Y-%m-%d %H:%M:%S", "%Y-%m-%dT%H:%M:%S", "%Y/%m/%d %H:%M:%S",
             "%Y-%m-%d %H:%M", "%Y/%m/%d %H:%M", "%H:%M:%S", "%H:%M")


def parse_time(text):
    s = str(text or "").strip()
    if not s:
        return None
    s = s.replace("Z", "").strip()
    for fmt in TIME_FMTS:
        try:
            dt = datetime.strptime(s, fmt)
        except ValueError:
            continue
        if fmt in ("%H:%M:%S", "%H:%M"):
            dt = dt.replace(year=2000, month=1, day=1)
        return dt.replace(tzinfo=timezone.utc).timestamp()
    return None


def _vec3(v):
    if isinstance(v, (list, tuple)) and len(v) >= 3:
        try:
            return [float(v[0]), float(v[1]), float(v[2])]
        except Exception:
            return None
    if isinstance(v, dict):
        try:
            return [float(v["x"]), float(v["y"]), float(v["z"])]
        except Exception:
            return None
    return None


def resolve_pos(ev, scene):
    p = _vec3(ev.get("pos"))
    if p is not None:
        return p, None
    place = str(ev.get("place") or "").strip()
    if not place or not isinstance(scene, dict):
        return None, None
    norm = lambda s: "".join(str(s or "").split()).lower()
    np = norm(place)
    for o in scene.get("objects") or []:
        if not isinstance(o, dict):
            continue
        names = [norm(o.get("id")), norm(o.get("name"))]
        if np in names:
            mn, mx = _vec3(o.get("min")), _vec3(o.get("max"))
            if mn and mx:
                return [(mn[i] + mx[i]) / 2.0 for i in range(3)], str(o.get("id") or o.get("name") or "")
    for a in scene.get("anchors") or []:
        if not isinstance(a, dict):
            continue
        al = [norm(a.get("id")), norm(a.get("label"))]
        if np in al:
            dims = scene.get("dims") or {}
            try:
                dx, dy, dz = float(dims.get("x", 1)), float(dims.get("y", 1)), float(dims.get("z", 1))
                return [float(a.get("x", 0)) * dx, float(a.get("y", 0)) * dy, float(a.get("z", 0)) * dz], str(a.get("id") or "")
            except Exception:
                return None, None
    return None, None


def dist(a, b):
    return math.sqrt(sum((a[i] - b[i]) ** 2 for i in range(3)))


def judge(req):
    if not isinstance(req, dict):
        return {"ok": False, "tool": "spacetime_reachability", "code": "BAD_REQUEST", "message": "请求必须为 JSON 对象"}
    events = req.get("events")
    if not isinstance(events, list) or len(events) == 0:
        return {"ok": False, "tool": "spacetime_reachability", "code": "NO_INPUT", "message": "events 为空或不是数组"}
    scene = req.get("scene") if isinstance(req.get("scene"), dict) else {}
    opts = dict(DEFAULTS)
    for k, v in (req.get("options") or {}).items():
        if k in opts and isinstance(v, (int, float)):
            opts[k] = float(v)
    evs = []
    for i, e in enumerate(events):
        if not isinstance(e, dict):
            continue
        t = parse_time(e.get("time"))
        pos, oid = resolve_pos(e, scene)
        s, end = parse_time(e.get("end")), None
        evs.append({"idx": i, "id": str(e.get("id") or ("e%d" % (i + 1))), "subject": str(e.get("subject") or ""),
                    "t": t, "pos": pos, "oid": oid, "place": str(e.get("place") or ""),
                    "source": str(e.get("source") or ""), "end": end})
    pairs = []
    by_subject = {}
    for e in evs:
        by_subject.setdefault(e["subject"], []).append(e)
    for subj, arr in by_subject.items():
        arr.sort(key=lambda x: (x["t"] is None, x["t"] if x["t"] is not None else 0.0, x["idx"]))
        for a, b in zip(arr, arr[1:]):
            if a["t"] is None or b["t"] is None or a["pos"] is None or b["pos"] is None:
                status, transport, expl = "unknown", "无法判断", "时间或位置未知，无法判定可达性"
                gap = (b["t"] - a["t"]) if (a["t"] is not None and b["t"] is not None) else None
                d = dist(a["pos"], b["pos"]) if (a["pos"] and b["pos"]) else None
                reqm = None
            else:
                gap = b["t"] - a["t"]
                d = dist(a["pos"], b["pos"])
                if gap <= 0 and d > 0:
                    status, transport, expl, reqm = "impossible", "超出驾车速度", "同一时刻出现在两个不同地点（物理不可达）", None
                else:
                    reqm = d / max(1.0, gap)
                    if reqm <= opts["walk_mps"]:
                        status, transport = "feasible", "步行"
                    elif reqm <= opts["jog_mps"]:
                        status, transport = "tight", "慢跑"
                    elif reqm <= opts["run_mps"]:
                        status, transport = "tight", "奔跑"
                    elif reqm <= opts["drive_mps"]:
                        status, transport = "tight", "驾车"
                    else:
                        status, transport = "impossible", "超出驾车速度"
                    expl = "时间差 %s 秒，距离 %s 米，所需速度 %s 米/秒 → %s（%s）" % (
                        _fmt(gap), _fmt(d), _fmt(reqm), status, transport)
            pairs.append({"a": a["id"], "b": b["id"], "subject": subj, "time_gap_s": _r(gap),
                          "distance_m": _r(d), "required_mps": _r(reqm), "status": status,
                          "transport": transport, "explanation": expl,
                          "place1": a["place"], "place2": b["place"],
                          "a_source": a["source"], "b_source": b["source"]})
    # 同现
    coincidences = []
    groups = {}
    for i in range(len(evs)):
        for j in range(i + 1, len(evs)):
            a, b = evs[i], evs[j]
            if a["subject"] == b["subject"] or a["t"] is None or b["t"] is None:
                continue
            if a["pos"] is None or b["pos"] is None:
                continue
            same = (a["oid"] and b["oid"] and a["oid"] == b["oid"]) or (dist(a["pos"], b["pos"]) <= opts["same_place_radius"])
            if not same:
                continue
            dt = abs(a["t"] - b["t"])
            overlap = False
            if a.get("end") is not None and b.get("end") is not None:
                overlap = max(a["t"], b["t"]) <= min(a["end"], b["end"])
            if dt <= opts["coincide_window_s"] or overlap:
                key = a["oid"] or b["oid"] or ("近距:%.2f" % dist(a["pos"], b["pos"]))
                groups.setdefault(key, set()).update([a["id"], b["id"]])
    for key, ids in list(groups.items())[:12]:
        subj = sorted({e["subject"] for e in evs if e["id"] in ids})
        coincidences.append({"place": key, "events": sorted(ids), "subjects": subj,
                             "explanation": "多主体同地点且时间接近（同现），须人工核实是否同案关系"})
    cnt = {"feasible": 0, "tight": 0, "impossible": 0, "unknown": 0}
    for p in pairs:
        cnt[p["status"]] = cnt.get(p["status"], 0) + 1
    text = "共核验 %d 对相邻事件：可达(feasible) %d 对、时间紧张(tight) %d 对、不可达(impossible) %d 对、无法判断(unknown) %d 对；多主体同现 %d 组。" % (
        len(pairs), cnt["feasible"], cnt["tight"], cnt["impossible"], cnt["unknown"], len(coincidences))
    return {"ok": True, "tool": "spacetime_reachability", "event_count": len(evs), "pairs": pairs,
            "coincidences": coincidences,
            "summary": dict(cnt, total_pairs=len(pairs), coincidence_count=len(coincidences), text=text),
            "requires_human_review": True}


def _r(v):
    return None if v is None else round(float(v), 3)


def _fmt(v):
    return "?" if v is None else ("%.2f" % v)


def _load(v):
    v = (v or "").strip()
    if not v:
        return None
    if v[0] in "[{":
        return json.loads(v)
    with open(v, encoding="utf-8-sig") as f:
        return json.load(f)


def main(argv=None):
    ap = argparse.ArgumentParser(description="时空可达性核验")
    ap.add_argument("--request", default="")
    ap.add_argument("--scene", default="")
    ap.add_argument("--events", default="")
    ap.add_argument("--options", default="")
    ap.add_argument("--output-json", default="")
    args = ap.parse_args(argv)
    try:
        req = _load(args.request) if args.request else {}
        if not isinstance(req, dict):
            req = {}
        if args.scene:
            req["scene"] = _load(args.scene)
        if args.events:
            req["events"] = _load(args.events)
        if args.options:
            req["options"] = _load(args.options)
    except Exception as exc:
        out = {"ok": False, "tool": "spacetime_reachability", "code": "BAD_REQUEST", "message": "参数解析失败: %s" % exc}
        print(json.dumps(out, ensure_ascii=False))
        return 1
    out = judge(req)
    text = json.dumps(out, ensure_ascii=False, indent=2)
    print(text)
    if args.output_json:
        with open(args.output_json, "w", encoding="utf-8") as f:
            f.write(text)
    return 0 if out.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
