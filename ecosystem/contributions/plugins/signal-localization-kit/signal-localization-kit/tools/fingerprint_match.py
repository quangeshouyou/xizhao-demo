#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""fingerprint_match.py - 无线信号指纹 kNN 定位（纯标准库）。
输入 JSON: {"observation":[{"kind":"ble","bssid":"AA:BB","rssi":-70}],
            "fingerprints":[{"x":4,"y":3,"signals":[{"kind":"ble","bssid":"AA:BB","rssi":-71}]}],
            "k":5,"max_error":14}
输出：{ok, matched, x, y, radius_m, best_mae_db, matched_count, candidates}
共享信号 <2 或最佳误差 > max_error 时 matched=false（不猜测）。
"""
import json
import math
import sys


def key_of(sig):
    kind = str(sig.get("kind", "")).strip().lower()
    sid = sig.get("bssid") or sig.get("address") or sig.get("id") or ""
    return kind + "|" + str(sid)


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
    obs_list = req.get("observation") if isinstance(req, dict) else None
    fps = req.get("fingerprints") if isinstance(req, dict) else None
    if not isinstance(obs_list, list) or not obs_list or not isinstance(fps, list) or not fps:
        print(json.dumps({"ok": False, "code": "BAD_REQUEST", "message": "需要 observation 与 fingerprints 非空数组"}, ensure_ascii=False))
        return 1
    obs = {}
    for s in obs_list:
        try:
            k = key_of(s)
            r = float(s["rssi"])
        except Exception:
            continue
        if not k.split("|", 1)[1]:
            continue
        obs[k] = max(r, obs.get(k, -999.0))
    if len(obs) < 2:
        print(json.dumps({"ok": True, "tool": "fingerprint_match", "matched": False, "reason": "观测共享信号不足（需≥2）", "x": None, "y": None, "radius_m": None, "best_mae_db": None, "matched_count": 0, "candidates": []}, ensure_ascii=False))
        return 0
    k_lim = max(1, min(20, int(req.get("k", 5))))
    max_err = float(req.get("max_error", 14.0))
    scored = []
    for idx, fp in enumerate(fps):
        if not isinstance(fp, dict) or "x" not in fp or "y" not in fp:
            continue
        fmap = {}
        for s in fp.get("signals") or []:
            try:
                fmap[key_of(s)] = float(s["rssi"])
            except Exception:
                continue
        shared = [k for k in obs if k in fmap]
        if len(shared) < 2:
            continue
        mae = sum(abs(obs[k] - fmap[k]) for k in shared) / len(shared)
        union = len(obs) + len(fmap) - len(shared)
        missing = 1.0 - len(shared) / union if union > 0 else 1.0
        err = mae + 8.0 * missing
        scored.append({"idx": idx, "x": float(fp["x"]), "y": float(fp["y"]), "mae": mae, "err": err, "shared": len(shared)})
    if not scored:
        print(json.dumps({"ok": True, "tool": "fingerprint_match", "matched": False, "reason": "无指纹与观测共享足够信号（≥2）", "x": None, "y": None, "radius_m": None, "best_mae_db": None, "matched_count": 0, "candidates": []}, ensure_ascii=False))
        return 0
    scored.sort(key=lambda r: r["err"])
    top = scored[:k_lim]
    best = top[0]
    if best["mae"] > max_err:
        print(json.dumps({"ok": True, "tool": "fingerprint_match", "matched": False, "reason": "最佳匹配误差 %.2fdB 超过阈值 %.1fdB（不猜测）" % (best["mae"], max_err), "x": None, "y": None, "radius_m": None, "best_mae_db": round(best["mae"], 2), "matched_count": len(scored), "candidates": [{"x": round(t["x"], 2), "y": round(t["y"], 2), "mae_db": round(t["mae"], 2), "err": round(t["err"], 2)} for t in top]}, ensure_ascii=False))
        return 0
    sw = wx = wy = 0.0
    for t in top:
        w = 1.0 / ((0.3 + t["err"]) ** 2)
        sw += w
        wx += w * t["x"]
        wy += w * t["y"]
    x, y = wx / sw, wy / sw
    var = sum((1.0 / ((0.3 + t["err"]) ** 2)) * ((t["x"] - x) ** 2 + (t["y"] - y) ** 2) for t in top) / sw
    radius = 2.5 + math.sqrt(max(0.0, var))
    print(json.dumps({"ok": True, "tool": "fingerprint_match", "matched": True, "x": round(x, 2), "y": round(y, 2), "radius_m": round(radius, 2), "best_mae_db": round(best["mae"], 2), "best_err": round(best["err"], 3), "matched_count": len(scored), "candidates": [{"x": round(t["x"], 2), "y": round(t["y"], 2), "mae_db": round(t["mae"], 2), "err": round(t["err"], 2), "shared": t["shared"]} for t in top]}, ensure_ascii=False))
    return 0


if __name__ == '__main__':
    sys.exit(main())
