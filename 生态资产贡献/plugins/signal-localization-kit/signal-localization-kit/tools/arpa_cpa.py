#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""arpa_cpa.py - 类 ARPA 运动矢量 / CPA-TCPA 风险与位置预测（纯标准库）。
输入 JSON: {"target":{"x":6,"y":4,"vx":0.13,"vy":0.46},
            "observers":[{"device":"WN-A","x":0,"y":0},{"device":"WN-B","x":10,"y":0}]}
输出：{ok, vector:{speed_mps,speed_kmh,course_deg,predictions:[{t_s,x,y}]}, arpa:[{observer_device,range_m,bearing_deg,cpa_m,tcpa_s,risk}]}
坐标约定：局部平面米制，x 向东、y 向北；航向 0°=北，顺时针。
"""
import json
import math
import sys


def main():
    argv = sys.argv[1:]
    raw = None
    if '--json' in argv:
        i = argv.index('--json')
        raw = argv[i + 1] if i + 1 < len(argv) else ''
    elif argv:
        raw = argv[0]
    if raw is None:
        raw = sys.stdin.read()
    try:
        req = json.loads(raw)
    except Exception as e:
        print(json.dumps({"ok": False, "code": "BAD_JSON", "message": "输入不是合法 JSON: %s" % e}, ensure_ascii=False))
        return 1
    tg = req.get("target") if isinstance(req, dict) else None
    obs = req.get("observers") if isinstance(req, dict) else None
    if not isinstance(tg, dict) or not isinstance(obs, list):
        print(json.dumps({"ok": False, "code": "BAD_REQUEST", "message": "需要 target{x,y,vx,vy} 与 observers[]"}, ensure_ascii=False))
        return 1
    try:
        tx, ty, vx, vy = float(tg["x"]), float(tg["y"]), float(tg.get("vx", 0.0)), float(tg.get("vy", 0.0))
    except Exception:
        print(json.dumps({"ok": False, "code": "BAD_TARGET", "message": "target 需要数字 x/y/vx/vy"}, ensure_ascii=False))
        return 1
    speed = math.hypot(vx, vy)
    has_vec = speed > 0.05
    course = (math.degrees(math.atan2(vx, vy)) % 360.0) if has_vec else None
    preds = []
    if has_vec:
        for secs in (5.0, 10.0, 30.0):
            preds.append({"t_s": secs, "x": round(tx + vx * secs, 2), "y": round(ty + vy * secs, 2)})
    arpa = []
    for o in obs:
        try:
            ox, oy = float(o["x"]), float(o["y"])
        except Exception:
            continue
        rx, ry = tx - ox, ty - oy
        rng = math.hypot(rx, ry)
        brg = math.degrees(math.atan2(rx, ry)) % 360.0
        cpa, tcpa, risk = rng, 0.0, "unknown"
        if has_vec:
            vv = vx * vx + vy * vy
            tcpa = max(0.0, -(rx * vx + ry * vy) / vv)
            cpa = math.hypot(rx + vx * tcpa, ry + vy * tcpa)
            if cpa <= 3.0 and tcpa <= 30.0:
                risk = "high"
            elif cpa <= 8.0 and tcpa <= 60.0:
                risk = "medium"
            else:
                risk = "low"
        arpa.append({
            "observer_device": str(o.get("device", "")), "range_m": round(rng, 2),
            "bearing_deg": round(brg, 1), "cpa_m": round(cpa, 2),
            "tcpa_s": round(tcpa, 1), "risk": risk
        })
    print(json.dumps({
        "ok": True, "tool": "arpa_cpa",
        "vector": {
            "available": has_vec, "vx_mps": round(vx, 3), "vy_mps": round(vy, 3),
            "speed_mps": round(speed, 3), "speed_kmh": round(speed * 3.6, 2),
            "course_deg": round(course, 1) if has_vec else None, "predictions": preds
        },
        "arpa": arpa
    }, ensure_ascii=False))
    return 0


if __name__ == '__main__':
    sys.exit(main())
