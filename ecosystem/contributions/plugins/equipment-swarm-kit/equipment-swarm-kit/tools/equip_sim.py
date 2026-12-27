#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""equip_sim.py - 警用装备虚拟仿真执行器（纯标准库；所有结果标记 simulated:true，仅用于演示/测试/策略预演）。
输入 JSON：{"devices":[{"id","category","name","x","y","battery"...}],
            "steps":[{"device_id","action","params"}]}
输出：{ok, tool:"equip_sim", results:[{step,device_id,device_name,action,status,simulated:true,result}],
       telemetry:[{device_id,status,battery,x,y,...}], counts:{done,failed}, note}
"""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from equip_catalog import check_action  # noqa: E402


def num(o, k, default=0.0):
    try:
        v = o.get(k, default)
        return float(v)
    except Exception:
        return default


def sim_action(dev, action, params):
    """确定性虚拟执行，状态存回 dev；返回 result dict（always simulated:true）。"""
    r = {"ok": True, "simulated": True, "device_id": dev["id"], "action": action,
         "note": "虚拟演示设备（未连接真实硬件，仅用于功能验证/培训/策略预演）"}
    x, y = num(dev, "x"), num(dev, "y")
    alt = num(dev, "alt")
    heading = num(dev, "heading")
    bat = num(dev, "battery", 90.0)
    if bat > 0.5:
        bat -= 0.5
    status = dev.get("status", "READY")
    if action == "takeoff":
        status = "AIRBORNE"; alt = alt if alt > 10 else 12.0
    elif action == "land":
        status = "LANDED"; alt = 0.0
    elif action in ("rth", "return"):
        status = "RETURNING"
    elif action == "hover":
        status = "HOVERING"
    elif action in ("goto", "navigate", "forward", "back", "left", "right"):
        if "x" in params:
            x += num(params, "x")
        elif "distance" in params:
            x += num(params, "distance", 1.0)
        if "y" in params:
            y += num(params, "y")
        status = "MOVING"
    elif action == "ptz_move":
        heading = (heading + num(params, "pan", 15.0) + 360.0) % 360.0
        status = "TRACKING"
    elif action in ("patrol", "record_start", "live_stream"):
        status = "RECORDING"
    elif action in ("record_stop", "stop"):
        status = "IDLE"
    elif action == "stand":
        status = "STANDING"
    elif action == "lie":
        status = "LYING"
    elif action in ("beacon_on", "siren", "ptt_on"):
        status = "ACTIVE"
    elif action in ("beacon_off", "ptt_off"):
        status = "IDLE"
    if action == "snapshot":
        r["image"] = "sim://snapshot/%s.jpg" % dev["id"]
    if action in ("live_stream", "record_start"):
        r["stream_url"] = "sim://stream/%s" % dev["id"]
    if action == "locate":
        r.update({"x": x, "y": y, "lat": dev.get("lat", 39.90), "lng": dev.get("lng", 116.40), "alt": alt})
    if action == "thermal_scan":
        r["hotspots"] = [{"x": x + num(params, "dx", 2.0), "y": y + num(params, "dy", 1.5),
                          "temp_c": 36.8, "confidence": 0.86, "source": "simulated"}]
        r["count"] = 1
    if action == "scan" and dev.get("category") == "life_detector":
        r["detections"] = [{"x": num(params, "x", 4.0), "y": num(params, "y", 3.0),
                            "strength": 0.82, "accuracy": 3.0, "source": "simulated_life_radar"}]
        r["count"] = 1
    if action == "signal_scan":
        r.update({"wifi": 3, "ble": 4, "nearlink": 2, "scan_note": "虚拟演示：未执行真实射频扫描"})
    if action in ("identify_card", "read_id"):
        r.update({"name": "模拟人员", "id_no": "SIM-0000-0001"})
    if action in ("megaphone", "broadcast", "message_send", "display_push"):
        r.update({"text": str(params.get("text", "")), "delivered": True})
    if action in ("sample_scan", "test"):
        r.update({"result": "negative", "confidence": 0.9})
    if action == "fence_set":
        r.update({"fence": str(params.get("fence", "")), "active": True})
    if action == "obd_read":
        r.update({"speed": num(dev, "speed"), "rpm": 1800, "fuel": 62})
    dev["status"] = status
    dev["battery"] = round(bat, 2)
    dev["x"] = x
    dev["y"] = y
    dev["alt"] = alt
    dev["heading"] = heading
    return r


def main():
    argv = sys.argv[1:]
    raw = None
    if "--json" in argv:
        i = argv.index("--json")
        raw = argv[i + 1] if i + 1 < len(argv) else "{}"
    elif argv:
        raw = argv[0]
    if raw is None:
        raw = sys.stdin.read() or "{}"
    try:
        req = json.loads(raw) if raw.strip() else {}
    except Exception as e:
        print(json.dumps({"ok": False, "code": "BAD_JSON", "message": "输入不是合法 JSON: %s" % e}, ensure_ascii=False))
        return 1
    if not isinstance(req, dict):
        print(json.dumps({"ok": False, "code": "BAD_REQUEST", "message": "输入需为 JSON 对象"}, ensure_ascii=False))
        return 1
    devices = []
    for d in req.get("devices") or []:
        if not isinstance(d, dict) or not d.get("id") or not d.get("category"):
            continue
        item = dict(d)
        item["id"] = str(item["id"])
        item["category"] = str(item["category"])
        item.setdefault("name", item["id"])
        devices.append(item)
    if not devices:
        print(json.dumps({"ok": False, "code": "BAD_REQUEST", "message": "需要 devices 数组（id/category）"}, ensure_ascii=False))
        return 1
    dev_map = {d["id"]: d for d in devices}
    steps = req.get("steps")
    if not isinstance(steps, list) or not steps:
        print(json.dumps({"ok": False, "code": "BAD_REQUEST", "message": "需要 steps 数组（device_id/action/params）"}, ensure_ascii=False))
        return 1
    results = []
    done = failed = 0
    for idx, s in enumerate(steps[:12]):
        if not isinstance(s, dict):
            continue
        did = str(s.get("device_id") or "")
        act = str(s.get("action") or "")
        params = s.get("params") if isinstance(s.get("params"), dict) else {}
        d = dev_map.get(did)
        if not d:
            results.append({"step": idx + 1, "device_id": did, "action": act, "status": "FAILED", "simulated": True,
                            "error": "设备不存在"})
            failed += 1
            continue
        ok, why = check_action(d["category"], act, d.get("capabilities"))
        if not ok:
            results.append({"step": idx + 1, "device_id": did, "device_name": d.get("name"), "action": act,
                            "status": "FAILED", "simulated": True, "error": why})
            failed += 1
            continue
        res = sim_action(d, act, params)
        results.append({"step": idx + 1, "device_id": did, "device_name": d.get("name"), "action": act,
                        "status": "DONE", "simulated": True, "result": res})
        done += 1
    telemetry = [{"device_id": d["id"], "category": d["category"], "status": d.get("status", "READY"),
                  "battery": d.get("battery"), "x": d.get("x"), "y": d.get("y"), "alt": d.get("alt"),
                  "heading": d.get("heading")} for d in devices]
    print(json.dumps({"ok": True, "tool": "equip_sim", "results": results, "telemetry": telemetry,
                      "counts": {"done": done, "failed": failed},
                      "note": "全部为虚拟仿真（simulated:true），不代表真实硬件动作；真实控制请使用犀照 /equip/command（http/tcp/queue）。"}, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
