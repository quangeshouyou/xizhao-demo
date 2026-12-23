#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""fusion_tracker.py - 多次采样中值 + RANSAC 稳健剔除 + 墙体衰减迭代 + 网格贝叶斯融合（纯标准库）。
输入 JSON: {
  "stations": [{"x":0,"y":0,"rssi":-74.4,"rssi_samples":[-74,-76,-100],"samples":3}
               | {"x":0,"y":0,"distance_m":5.0,"sigma_m":0.4}（硬件测距 RTT/UWB/星闪）],
  "tx_power": -59, "path_n": 2.2,
  "barriers": [{"x1":2.5,"y1":-5,"x2":2.5,"y2":5,"loss_db":10}],
  "priors": [{"x":5,"y":0,"radius":4}] }
输出：{ok, estimate:{x,y,radius_m,sigma_m,effective_n,method}, stations, outliers, barriers, fusion}
说明：RSSI 观测受多径/遮挡影响，结果是估计与置信半径，不构成测量鉴定结论。
"""
import json
import math
import sys


def clamp(v, a, b):
    return a if v < a else (b if v > b else v)


def dist_from_rssi(rssi, tx, pn):
    if pn < 1.2:
        pn = 2.2
    return clamp(10.0 ** ((tx - rssi) / (10.0 * pn)), 0.3, 600.0)


def seg_cross(ax, ay, bx, by, cx, cy, dx, dy):
    d1 = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax)
    d2 = (bx - ax) * (dy - ay) - (by - ay) * (dx - ax)
    d3 = (dx - cx) * (ay - cy) - (dy - cy) * (ax - cx)
    d4 = (dx - cx) * (by - cy) - (dy - cy) * (bx - cx)
    return (((d1 > 1e-9 and d2 < -1e-9) or (d1 < -1e-9 and d2 > 1e-9)) and
            ((d3 > 1e-9 and d4 < -1e-9) or (d3 < -1e-9 and d4 > 1e-9)))


def barrier_loss(barriers, ax, ay, bx, by):
    loss = 0.0
    cross = 0
    for b in barriers:
        if seg_cross(ax, ay, bx, by, b["x1"], b["y1"], b["x2"], b["y2"]):
            loss += b["loss_db"]
            cross += 1
    return loss, cross


def solve_wls(obs):
    """obs: list of dict(x,y,dist,sigma) -> (x,y,rms,radius) 或 None"""
    n = len(obs)
    if n < 2:
        return None
    if n == 2:
        x0, y0, d0 = obs[0]["x"], obs[0]["y"], obs[0]["dist"]
        x1, y1, d1 = obs[1]["x"], obs[1]["y"], obs[1]["dist"]
        dx, dy = x1 - x0, y1 - y0
        D = math.hypot(dx, dy)
        if D < 0.05:
            return None
        a = (d0 * d0 - d1 * d1 + D * D) / (2.0 * D)
        h = math.sqrt(max(0.0, d0 * d0 - a * a))
        bx, by = x0 + a * dx / D, y0 + a * dy / D
        px, py = -dy / D, dx / D
        cands = [(bx + h * px, by + h * py), (bx - h * px, by - h * py)]
        best = None
        for (cx, cy) in cands:
            r = sum((math.hypot(cx - o["x"], cy - o["y"]) - o["dist"]) ** 2 for o in obs)
            rms = math.sqrt(r / n)
            if best is None or rms < best[2]:
                best = (cx, cy, rms)
        return {"x": best[0], "y": best[1], "rms": best[2], "radius": 2.5 + 0.15 * D}
    wx = wy = sw = 0.0
    for o in obs:
        w = 1.0 / (o["sigma"] * o["sigma"] + 1e-6)
        wx += w * o["x"]
        wy += w * o["y"]
        sw += w
    if sw <= 0:
        return None
    x, y = wx / sw, wy / sw
    lam = 1e-3
    for _ in range(60):
        a11 = a12 = a22 = b1 = b2 = 0.0
        for o in obs:
            rx, ry = x - o["x"], y - o["y"]
            r = max(1e-3, math.hypot(rx, ry))
            res = r - o["dist"]
            w = (1.0 / (o["sigma"] * o["sigma"] + 1e-6))
            if abs(res) > 2.0:
                w *= 2.0 / abs(res)
            ux, uy = rx / r, ry / r
            a11 += w * ux * ux
            a12 += w * ux * uy
            a22 += w * uy * uy
            b1 += w * ux * res
            b2 += w * uy * res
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
    for o in obs:
        w = 1.0 / (o["sigma"] * o["sigma"] + 1e-6)
        rx, ry = x - o["x"], y - o["y"]
        r = max(1e-3, math.hypot(rx, ry))
        rsum += w * (r - o["dist"]) ** 2
        sw2 += w
        a11 += w * rx / r * rx / r
        a12 += w * rx / r * ry / r
        a22 += w * ry / r * ry / r
    rms = math.sqrt(rsum / sw2) if sw2 > 0 else 0.0
    det = a11 * a22 - a12 * a12
    cov = (a22 + a11) / det if abs(det) > 1e-9 else 25.0
    if cov < 0:
        cov = 25.0
    return {"x": x, "y": y, "rms": rms, "radius": clamp(math.sqrt(cov) * 1.3, 1.5, 200.0)}


def robust_select(obs):
    """leave-one-out RANSAC：n>=4 时按内点计数 / 中位残差选择稳健模型。返回 (obs_final, excluded_indices)"""
    n = len(obs)
    if n < 4:
        return obs, []
    base = solve_wls(obs)
    if base is None:
        return obs, []

    def inlier_flags(sol):
        flags = []
        for o in obs:
            r = abs(math.hypot(sol["x"] - o["x"], sol["y"] - o["y"]) - o["dist"])
            flags.append(r <= max(2.2, 1.8 * o["sigma"]))
        return flags

    def median_of_inliers(sol, flags):
        vals = sorted(abs(math.hypot(sol["x"] - o["x"], sol["y"] - o["y"]) - o["dist"]) for o, f in zip(obs, flags) if f)
        return vals[len(vals) // 2] if vals else 1e9

    best_sol = base
    best_flags = inlier_flags(base)
    best_cnt = sum(1 for f in best_flags if f)
    best_med = median_of_inliers(base, best_flags)
    for k in range(n):
        sub = [obs[i] for i in range(n) if i != k]
        sol = solve_wls(sub)
        if sol is None:
            continue
        flags = inlier_flags(sol)
        cnt = sum(1 for f in flags if f)
        med = median_of_inliers(sol, flags)
        if cnt > best_cnt or (cnt == best_cnt and med < best_med - 0.15):
            best_sol, best_flags, best_cnt, best_med = sol, flags, cnt, med
    final_obs = [o for o, f in zip(obs, best_flags) if f]
    excluded = [obs[i]["idx"] for i, f in enumerate(best_flags) if not f]
    if len(final_obs) < 3 or len(final_obs) == n:
        return obs, []
    return final_obs, excluded


def grid_fuse(obs, tx, pn, barriers, priors, x0, y0, rad0):
    R = clamp(rad0 * 1.8 + 4.0, 7.0, 30.0)
    n = int(clamp(math.ceil(2.0 * R / 0.5), 40, 120))
    step = 2.0 * R / n
    lws = []
    maxlw = -1e300
    for iy in range(n + 1):
        py = y0 - R + iy * step
        for ix in range(n + 1):
            px = x0 - R + ix * step
            lw = 0.0
            for o in obs:
                d = max(0.3, math.hypot(px - o["x"], py - o["y"]))
                if o["source"] == "ranging":
                    z = (d - o["dist"]) / max(0.3, o["sigma"])
                else:
                    loss = barrier_loss(barriers, o["x"], o["y"], px, py)[0] if barriers else 0.0
                    pr = tx - 10.0 * pn * math.log10(d) - loss
                    sigdb = clamp(4.2 / math.sqrt(max(1, o["samples"])), 2.2, 5.0)
                    z = (pr - o["rssi"]) / sigdb
                lw -= 0.5 * z * z
            for pr_obj in priors:
                sig = max(1.5, float(pr_obj.get("radius", 4.0)))
                z = math.hypot(px - pr_obj["x"], py - pr_obj["y"]) / sig
                lw -= 0.5 * z * z
            lws.append(lw)
            if lw > maxlw:
                maxlw = lw
    sw = sx = sy = 0.0
    for idx, lw in enumerate(lws):
        w = math.exp(lw - maxlw)
        iy, ix = divmod(idx, n + 1)
        sw += w
        sx += w * (x0 - R + ix * step)
        sy += w * (y0 - R + iy * step)
    if sw <= 0:
        return None
    mx, my = sx / sw, sy / sw
    var = sw2 = 0.0
    for idx, lw in enumerate(lws):
        w = math.exp(lw - maxlw)
        iy, ix = divmod(idx, n + 1)
        px = x0 - R + ix * step
        py = y0 - R + iy * step
        var += w * ((px - mx) ** 2 + (py - my) ** 2)
        sw2 += w * w
    sigma = math.sqrt(var / sw)
    return {
        "x": mx, "y": my, "sigma_m": sigma, "posterior_radius_m": clamp(2.0 * sigma, 1.2, 400.0),
        "effective_n": (sw * sw) / sw2 if sw2 > 0 else 0.0, "points": len(lws), "step_m": step,
    }


def main():
    argv = sys.argv[1:]
    raw = None
    if "--json" in argv:
        i = argv.index("--json")
        raw = argv[i + 1] if i + 1 < len(argv) else ""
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
        print(json.dumps({"ok": False, "code": "BAD_REQUEST", "message": "stations 至少需要 2 个观测"}, ensure_ascii=False))
        return 1
    tx = float(req.get("tx_power", -59.0))
    pn = float(req.get("path_n", 2.2))
    if pn < 1.3 or pn > 4.5:
        pn = 2.2
    barriers = []
    for b in req.get("barriers") or []:
        try:
            x1, y1, x2, y2 = float(b["x1"]), float(b["y1"]), float(b["x2"]), float(b["y2"])
            if math.hypot(x2 - x1, y2 - y1) < 0.05:
                continue
            barriers.append({"x1": x1, "y1": y1, "x2": x2, "y2": y2, "loss_db": clamp(float(b.get("loss_db", 6.0)), 0.5, 40.0)})
        except Exception:
            continue
    priors = []
    for p in req.get("priors") or []:
        try:
            priors.append({"x": float(p["x"]), "y": float(p["y"]), "radius": float(p.get("radius", 4.0))})
        except Exception:
            continue
    obs = []
    for i, s in enumerate(stations):
        try:
            if "distance_m" in s and "rssi" not in s and "rssi_samples" not in s:
                x, y = float(s.get("x", s.get("station_x", 0.0))), float(s.get("y", s.get("station_y", 0.0)))
                dist = float(s["distance_m"])
                sigma = clamp(float(s.get("sigma_m", 1.0)), 0.2, 20.0)
                if dist <= 0.05 or dist > 600.0:
                    continue
                obs.append({"idx": i, "x": x, "y": y, "source": "ranging", "dist": dist, "sigma": sigma, "samples": 1})
                continue
            x, y = float(s.get("x", s.get("station_x", 0.0))), float(s.get("y", s.get("station_y", 0.0)))
            samples_raw = s.get("rssi_samples")
            if isinstance(samples_raw, list) and samples_raw:
                vals = sorted(float(v) for v in samples_raw)
                rssi = vals[len(vals) // 2] if len(vals) % 2 else 0.5 * (vals[len(vals) // 2 - 1] + vals[len(vals) // 2])
            else:
                rssi = float(s["rssi"])
                vals = [rssi]
            nsamp = max(1, int(s.get("samples", len(vals))))
            d = dist_from_rssi(rssi, tx, pn)
            sd = (dist_from_rssi(rssi - 4.0, tx, pn) - dist_from_rssi(rssi + 4.0, tx, pn)) / 2.0 / math.sqrt(nsamp)
            sigma = max(0.45, sd)
            obs.append({"idx": i, "x": x, "y": y, "source": "rssi", "rssi": rssi, "samples": nsamp, "dist": d, "sigma": sigma})
        except Exception:
            continue
    if len(obs) < 2:
        print(json.dumps({"ok": False, "code": "BAD_REQUEST", "message": "有效观测不足（需要 ≥2 个带坐标的 RSSI 或测距观测）"}, ensure_ascii=False))
        return 1
    base = solve_wls(obs)
    if base is None:
        print(json.dumps({"ok": False, "code": "NO_SOLUTION", "message": "台站位置重合或无法求解"}, ensure_ascii=False))
        return 1
    active, excluded = robust_select(obs)
    sol = solve_wls(active) or base
    # 墙体迭代补偿
    wall_crossings = 0
    wall_total = 0.0
    for _ in range(3):
        if not barriers:
            break
        wc = 0
        for o in active:
            if o["source"] == "ranging":
                o["wall_loss_db"] = 0.0
                continue
            loss, cross = barrier_loss(barriers, o["x"], o["y"], sol["x"], sol["y"])
            o["wall_loss_db"] = loss
            if loss > 0.0:
                eff = o["rssi"] + loss
                o["dist"] = dist_from_rssi(eff, tx, pn)
                sd = (dist_from_rssi(eff - 4.0, tx, pn) - dist_from_rssi(eff + 4.0, tx, pn)) / 2.0 / math.sqrt(max(1, o["samples"]))
                o["sigma"] = max(0.45, sd)
                wc += cross
                wall_total += loss
        if wc <= 0:
            break
        wall_crossings = wc
        nsol = solve_wls(active)
        if nsol is None:
            break
        moved = abs(nsol["x"] - sol["x"]) + abs(nsol["y"] - sol["y"])
        sol = nsol
        if moved < 0.02:
            break
    fuse = grid_fuse(active, tx, pn, barriers, priors, sol["x"], sol["y"], sol["radius"])
    est_x, est_y = sol["x"], sol["y"]
    est_rad = sol["radius"]
    conf = clamp(0.95 / (1.0 + est_rad / 8.0), 0.05, 0.98)
    if fuse:
        if priors:
            est_x, est_y = fuse["x"], fuse["y"]
            conf = clamp(0.4 * conf + 0.6 * clamp(0.95 / (1.0 + fuse["posterior_radius_m"] / 8.0), 0.05, 0.98), 0.05, 0.98)
        est_rad = clamp(0.5 * est_rad + 0.5 * fuse["posterior_radius_m"], 1.2, 400.0)
    out_st = []
    for o in active:
        item = {"index": o["idx"], "x": round(o["x"], 2), "y": round(o["y"], 2), "source": o["source"],
                "dist_m": round(o["dist"], 2), "sigma_m": round(o["sigma"], 2),
                "samples": o["samples"], "excluded": False}
        if o["source"] == "rssi":
            item["rssi"] = o["rssi"]
            if o.get("wall_loss_db"):
                item["wall_loss_db"] = o["wall_loss_db"]
        out_st.append(item)
    for o in obs:
        if o["idx"] in excluded:
            out_st.append({"index": o["idx"], "x": round(o["x"], 2), "y": round(o["y"], 2), "source": o["source"],
                           "dist_m": round(o["dist"], 2), "sigma_m": round(o["sigma"], 2), "excluded": True, "reject_reason": "robust_outlier"})
    out_st.sort(key=lambda r: r["index"])
    print(json.dumps({
        "ok": True, "tool": "fusion_tracker",
        "estimate": {"x": round(est_x, 2), "y": round(est_y, 2), "radius_m": round(est_rad, 1),
                     "confidence": round(conf, 2), "method": "robust_wls+grid_bayes" if fuse else "robust_wls"},
        "stations": out_st, "outliers": excluded,
        "barriers": {"count": len(barriers), "applied": wall_crossings > 0, "crossings": wall_crossings,
                     "total_loss_db": round(wall_total, 1)},
        "fusion": ({"used": True, "method": "grid_bayes", "posterior_radius_m": round(fuse["posterior_radius_m"], 1),
                    "sigma_m": round(fuse["sigma_m"], 2), "effective_n": round(fuse["effective_n"], 1),
                    "grid_step_m": round(fuse["step_m"], 2), "points": fuse["points"], "priors": len(priors)} if fuse else {"used": False}),
        "note": "结果为估计与置信半径，受多径/遮挡影响，不构成测量鉴定结论，须现场人工核实。"
    }, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
