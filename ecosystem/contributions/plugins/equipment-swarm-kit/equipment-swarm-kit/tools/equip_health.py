#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""equip_health.py - 警用装备健康巡检与告警建议（纯标准库，确定性）。
输入 JSON：{"devices":[{"id","name","category","battery":88,"last_seen_s_ago":5,"online":true,
                       "status":"ONLINE","pending_commands":[{"id":"cmd1","action":"scan","age_s":45}]}]}
输出：{ok, tool:"equip_health", device_count, online_count, offline_count, low_battery_count,
       problem_count, problems:[{type,severity,device_id,device_name,message,suggestion}], events:[...]}
"""
import json
import sys

OFFLINE_S = 90
LOW_BAT = 20
STALE_CMD_S = 30
ALARM_WORDS = ("SOS", "ALARM", "PANIC", "EMERGENCY")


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
    if not isinstance(req, dict) or not isinstance(req.get("devices"), list):
        print(json.dumps({"ok": False, "code": "BAD_REQUEST", "message": "需要 devices 数组"}, ensure_ascii=False))
        return 1
    devices = [d for d in req["devices"] if isinstance(d, dict) and d.get("id")]
    problems = []
    online = lowbat = 0
    for d in devices:
        did = str(d.get("id"))
        dname = str(d.get("name") or did)
        try:
            age = float(d.get("last_seen_s_ago", 0) or 0)
        except Exception:
            age = 0.0
        is_online = d.get("online", True) not in (False, 0, "0", "false", "False")
        if not is_online or age > OFFLINE_S:
            problems.append({
                "type": "offline", "severity": "medium", "device_id": did, "device_name": dname,
                "message": "超过 %d 秒未收到遥测（最近 %ds 前），可能离线或电量耗尽" % (OFFLINE_S, int(age)),
                "suggestion": "检查设备网络/网关；queue/rtsp/gb28181/sdk 协议确认设备正在 GET /equip/commands 拉取并 POST /equip/ack 回执；http/tcp 设备检查 endpoint 连通性；必要时重新登记或使用 sim 演示设备"
            })
        else:
            online += 1
        try:
            bat = float(d.get("battery"))
            if bat < LOW_BAT:
                lowbat += 1
                problems.append({
                    "type": "low_battery", "severity": "medium", "device_id": did, "device_name": dname,
                    "message": "电量 %.0f%% 低于 %d%%" % (bat, LOW_BAT),
                    "suggestion": "尽快返航/更换电池或充电，避免关键任务中断"
                })
        except Exception:
            pass
        stt = str(d.get("status") or "").upper()
        if any(w in stt for w in ALARM_WORDS):
            problems.append({
                "type": "device_alarm", "severity": "high", "device_id": did, "device_name": dname,
                "message": "设备触发告警状态：%s" % stt,
                "suggestion": "立即核实现场情况、通知最近警力处置，并在案件时间线/待办中记录"
            })
        for c in d.get("pending_commands") or []:
            if not isinstance(c, dict):
                continue
            try:
                cage = float(c.get("age_s", 0) or 0)
            except Exception:
                cage = 0.0
            if cage > STALE_CMD_S:
                problems.append({
                    "type": "stale_command", "severity": "high", "device_id": did, "device_name": dname,
                    "command_id": str(c.get("id", "")), "action": str(c.get("action", "")),
                    "message": "指令 %s（%s）超过 %d 秒未回执（已等待 %ds）" % (c.get("id", ""), c.get("action", ""), STALE_CMD_S, int(cage)),
                    "suggestion": "确认设备/网关在线与协议适配：GET /equip/commands 拉取、POST /equip/ack 回执；http/tcp 设备检查 endpoint 或超时"
                })
    events = [{"kind": p["type"], "severity": p["severity"], "device_id": p["device_id"], "message": p["message"]} for p in problems]
    out = {
        "ok": True, "tool": "equip_health", "device_count": len(devices), "online_count": online,
        "offline_count": len(devices) - online, "low_battery_count": lowbat,
        "problem_count": len(problems), "problems": problems, "events": events,
        "note": "巡检只基于输入遥测/在线时间/回执年龄做确定性评估，不虚构在线状态。",
    }
    print(json.dumps(out, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
