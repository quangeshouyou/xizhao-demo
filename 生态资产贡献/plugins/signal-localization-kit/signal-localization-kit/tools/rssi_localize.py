#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""rssi_localize.py - RSSI→距离 + 锚点自校准 + 双站圆交会/多站加权最小二乘定位（纯标准库）。
输入 JSON（--json 或 stdin）:
  {"stations":[{"x":0,"y":0,"rssi":-74.4},...], "tx_power":-59, "path_n":2.2,
   "calibration_pairs":[{"distance_m":2.0,"rssi":-65.6},...]}
输出：{ok, tx_power, path_n, calibration, distances, estimate{x,y,radius_m,ambiguous,method}, candidates, residual_m}
退出码：0 成功；1 参数错误/ok=false。
"""
import json
import math
import sys


def clamp(v, a, b):
    return a if v < a else (b if v > b else v)


def dist_from_rssi(rssi, tx, pn):
    d = 10.0 ** ((tx - rssi) / (10.0 * pn))
    return clamp(d, 0.3, 600.0)


def calibrate(pairs, def_n=2.2, def_tx=-59.0):
    xs, ys = [], []
    for p in pairs or []:
        try:
            d = float(p["distance_m"])
            r = float(p["rssi"])
        except Exception:
            continue
        if d < 0.4:
            continue
        xs.append(math.log10(d))
        ys.append(r)
    n = len(xs)
    if n < 4:
        return False, def_n, def_tx, n, 0.0
    mx = sum(xs) / n
    my = sum(ys) / n
    var = sum(x * x for x in xs) - n * mx * mx
    if var <= 0.02:
        return False, def_n, def_tx, n, 0.0
    cov = sum(xs[i] * ys[i] for i in range(n)) - n * mx * my
    slope = cov / var
    nn = clamp(-slope / 10.0, 1.5, 4.5)
    tx = clamp(my - slope * mx, -95.0, -30.0)
    rms = math.sqrt(sum((tx - 10.0 * nn * x - ys[i]) ** 2 for i, x in enumerate(xs)) / n)
    return True, nn, tx, n, rms


def solve_two(obs):
    (x0, y0, d0, w0), (x1, y1, d1, w1) = obs[0], obs[1]
    dx, dy = x1 - x0, y1 - y0
    D = math.hypot(dx, dy)
    if D < 0.05:
        return None
    a = (d0 * d0 - d1 * d1 + D * D) / (2.0 * D)
    h2 = d0 * d0 - a * a
    bx, by = x0 + a * dx / D, y0 + a * dy / D
    h = math.sqrt(h2) if h2 > 0 else 0.0
    px, py = -dy / D, dx / D
    c = [(bx + h * px, by + h * py), (bx - h * px, by - h * py)]
    res = []
    sw = w0 + w1
    for (cx, cy) in c:
        r = 0.0
        for (ox, oy, dd, w) in obs:
            e = math.hypot(cx - ox, cy - oy) - dd
            r += w * e * e
        res.append(math.sqrt(r / sw) if sw > 0 else 0.0)
    candidates = []
    for i, (cx, cy) in enumerate(c):
        candidates.append({
            "x": round(cx, 2), "y": round(cy, 2), "residual_m": round(res[i], 2),
            "note": "station_circle_intersection" + ("_mirror" if i == 1 and h > 0.35 else "")
        })
    ambiguous = bool(h > 0.35)
    best = 1 if res[1] < res[0] else 0
    radius = 2.5 + 0.15 * D + (2.0 if ambiguous else 0.0)
    return {
        "x": round(c[best][0], 2), "y": round(c[best][1], 2),
        "radius_m": round(radius, 1), "ambiguous": ambiguous,
        "method": "two_station_intersection", "residual_m": round(res[best], 2),
        "candidates": candidates[:2] if ambiguous else candidates[:1]
    }


def solve_wls(obs):
    sw = sum(o[3] for o in obs)
    x = sum(o[3] * o[0] for o in obs) / sw
    y = sum(o[3] * o[1] for o in obs) / sw
    for _ in range(60):
        a11 = a12 = a22 = b1 = b2 = 0.0
        for (ox, oy, dd, w) in obs:
            rx, ry = x - ox, y - oy
            r = math.hypot(rx, ry)
            if r < 1e-3:
                r = 1e-3
            res = r - dd
            ux, uy = rx / r, ry / r
            a11 += w * ux * ux
            a12 += w * ux * uy
            a22 += w * uy * uy
            b1 += w * ux * res
            b2 += w * uy * res
        lam = 1e-3
        a11 += lam * (a11 + 1.0)
        a22 += lam * (a22 + 1.0)
        det = a11 * a22 - a12 * a12
        if abs(det) < 1e-12:
            break
        dx = -(a22 * b1 - a12 * b2) / det
        dy = -(-a12 * b1 + a11 * b2) / det
        step = math.hypot(dx, dy)
        if step > 30.0:
            dx *= 30.0 / step
            dy *= 30.0 / step
        x += dx
        y += dy
        if step < 1e-4:
            break
    rsum = sw2 = a11 = a12 = a22 = 0.0
    for (ox, oy, dd, w) in obs:
        rx, ry = x - ox, y - oy
        r = math.hypot(rx, ry)
        if r < 1e-3:
            r = 1e-3
        rsum += w * (r - dd) ** 2
        sw2 += w
        a11 += w * rx / r * rx / r
        a12 += w * rx / r * ry / r
        a22 += w * ry / r * ry / r
    residual = math.sqrt(rsum / sw2) if sw2 > 0 else 0.0
    det = a11 * a22 - a12 * a12
    cov = (a22 + a11) / det if abs(det) > 1e-9 else 25.0
    if cov < 0:
        cov = 25.0
    radius = clamp(math.sqrt(cov) * 1.3, 1.5, 200.0)
    return {
        "x": round(x, 2), "y": round(y, 2), "radius_m": round(radius, 1),
        "ambiguous": False, "method": "station_cross_wls", "residual_m": round(residual, 2),
        "candidates": [{"x": round(x, 2), "y": round(y, 2), "residual_m": round(residual, 2), "note": "station_wls"}]
    }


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
    stations = req.get("stations") if isinstance(req, dict) else None
    if not isinstance(stations, list) or len(stations) < 2:
        print(json.dumps({"ok": False, "code": "BAD_REQUEST", "message": "stations 至少需要 2 个台站观测 {x,y,rssi}"}, ensure_ascii=False))
        return 1
    def_tx = float(req.get("tx_power", -59.0))
    def_pn = float(req.get("path_n", 2.2))
    used, pn, tx, npairs, crms = calibrate(req.get("calibration_pairs"), def_pn, def_tx)
    if 'tx_power' in req:
        tx = def_tx
    if 'path_n' in req:
        pn = def_pn
    obs = []
    distances = []
    for i, s in enumerate(stations):
        try:
            x, y, rssi = float(s["x"]), float(s["y"]), float(s["rssi"])
        except Exception:
            print(json.dumps({"ok": False, "code": "BAD_STATION", "message": "stations[%d] 需要数字 x/y/rssi" % i}, ensure_ascii=False))
            return 1
        d = dist_from_rssi(rssi, tx, pn)
        dlo = dist_from_rssi(rssi + 4.0, tx, pn)
        dhi = dist_from_rssi(rssi - 4.0, tx, pn)
        sd = max(0.6, (dhi - dlo) / 2.0)
        w = 1.0 / (sd * sd)
        obs.append((x, y, d, w))
        distances.append({"index": i, "x": x, "y": y, "rssi": rssi, "dist_m": round(d, 2), "sigma_m": round(sd, 2)})
    est = solve_two(obs) if len(obs) == 2 else solve_wls(obs)
    if est is None:
        print(json.dumps({"ok": False, "code": "NO_SOLUTION", "message": "台站位置重合，无法求解"}, ensure_ascii=False))
        return 1
    out = {
        "ok": True, "tool": "rssi_localize", "tx_power": round(tx, 2), "path_n": round(pn, 3),
        "calibration": {"used": bool(used), "pairs": npairs, "rms_db": round(crms, 2)},
        "distances": distances, "estimate": est
    }
    print(json.dumps(out, ensure_ascii=False))
    return 0


if __name__ == '__main__':
    sys.exit(main())
