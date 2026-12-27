#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""equip_plan.py - 警用装备蜂群任务规划与动作白名单校验（纯标准库，干跑不触碰真实设备）。
输入 JSON：
  规则任务模式：
  {"goal":"search_rescue|search_suspect|surveil|patrol|forensics|case_full",
   "case_id":"A1", "devices":[{"id","name","category","protocol","case_id","online","battery","capabilities"}],
   "params":{}}
  显式步骤校验模式：
  {"steps":[{"device_id":"d1","action":"takeoff","params":{...},"label":"","reason":""}],
   "devices":[...]}
输出：{ok, tool:"equip_plan", goal, steps:[{step,device_id,device_name,action,label,params,status,reason}],
       counts:{planned,done,pending,failed,skipped}, warnings, devices_considered, requires_human_review}
"""
import json
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from equip_catalog import CATEGORIES, CAT_BY_ID, check_action  # noqa: E402

RULE_GOALS = {
    "search_rescue": ("搜救搜索协同任务", [
        ("life_detector", "scan", "生命探测扫描"),
        ("thermal", "thermal_scan", "热成像搜索"),
        ("drone", "thermal_scan", "无人机热成像搜寻"),
        ("robot_dog", "patrol", "机器狗巡逻搜索"),
        ("ptz_ball", "snapshot", "布控球抓拍"),
        ("bodycam", "record_start", "执法记录仪录像"),
        ("pda", "signal_scan", "移动终端信号扫描"),
        ("pda", "report_location", "上报本机位置"),
        ("beacon", "beacon_on", "肩灯信标"),
        ("e_anklet", "locate", "电子脚环定位"),
    ]),
    "search_suspect": ("搜捕嫌疑人协同任务", [
        ("ptz_ball", "snapshot", "布控球抓拍"),
        ("ptz_ball", "track_plate", "车牌布控"),
        ("bodycam", "record_start", "执法记录仪录像"),
        ("drone", "thermal_scan", "无人机热成像搜寻"),
        ("robot_dog", "patrol", "机器狗巡查"),
        ("pda", "signal_scan", "移动终端信号扫描"),
        ("e_anklet", "locate", "电子脚环定位"),
        ("vehicle", "locate", "警车定位"),
        ("ar_glasses", "display_push", "AR眼镜推送目标"),
    ]),
    "surveil": ("监控布控协同任务", [
        ("ptz_ball", "record_start", "布控球录像"),
        ("bodycam", "record_start", "执法记录仪录像"),
        ("drone", "record_start", "无人机录像"),
        ("mobile_command", "live_stream", "指挥车图传"),
        ("vehicle", "record_start", "车载录像"),
    ]),
    "patrol": ("立体巡逻协同任务", [
        ("vehicle", "locate", "警车定位"),
        ("robot_dog", "patrol", "机器狗巡逻"),
        ("drone", "thermal_scan", "无人机巡查"),
        ("beacon", "beacon_on", "警员肩灯定位"),
        ("pda", "report_location", "警务通上报位置"),
        ("ar_glasses", "locate", "AR眼镜定位"),
    ]),
    "forensics": ("现场取证协同任务", [
        ("bodycam", "snapshot", "执法记录仪抓拍"),
        ("ar_glasses", "snapshot", "AR第一视角抓拍"),
        ("phone_forensics", "analyze", "手机取证分析"),
        ("id_reader", "read_id", "身份证读取"),
        ("ims_detector", "sample_scan", "毒品/爆炸物采样检测"),
        ("alcohol_tester", "test", "酒精检测"),
    ]),
    "case_full": ("刑侦全流程装备协同任务", [
        ("pda", "signal_scan", "移动终端信号扫描"),
        ("life_detector", "scan", "生命探测扫描"),
        ("thermal", "thermal_scan", "热成像搜索"),
        ("drone", "thermal_scan", "无人机热成像搜寻"),
        ("robot_dog", "patrol", "机器狗现场巡查"),
        ("ptz_ball", "snapshot", "布控球抓拍"),
        ("bodycam", "record_start", "执法记录仪录像"),
        ("ar_glasses", "snapshot", "AR第一视角抓拍"),
        ("vehicle", "locate", "警车定位"),
        ("phone_forensics", "analyze", "手机取证分析"),
        ("id_reader", "read_id", "身份证读取"),
        ("ims_detector", "sample_scan", "毒品/爆炸物采样检测"),
        ("alcohol_tester", "test", "酒精检测"),
    ]),
}

GOAL_ALIASES = [
    ("search_rescue", ["搜救", "rescue", "搜索救援"]),
    ("search_suspect", ["搜捕", "嫌疑人", "suspect"]),
    ("surveil", ["布控", "监控", "surveil"]),
    ("patrol", ["巡逻", "patrol"]),
    ("forensics", ["取证", "forensic"]),
    ("case_full", ["全流程", "案件", "investigation", "case_full"]),
]

PARAM_KEYS = {
    "x", "y", "lat", "lng", "alt", "angle", "pan", "tilt", "zoom", "seconds", "text", "distance", "direction",
    "plate", "name", "threshold", "duration", "route", "hotspot", "radius", "channel", "mode", "fence",
    "megaphone", "area", "target", "source", "tag", "person", "dx", "dy", "waypoints", "count", "speed",
    "heading", "azimuth", "floor", "reason", "note", "id_no", "sample", "device",
}


def norm_goal(raw):
    s = str(raw or "").strip().lower()
    if s in RULE_GOALS:
        return s
    for gid, keys in GOAL_ALIASES:
        for k in keys:
            if k.lower() in s:
                return gid
    return None


def sanitize_params(params):
    out = {}
    if not isinstance(params, dict):
        return out
    for k, v in params.items():
        if k not in PARAM_KEYS:
            continue
        if isinstance(v, bool):
            out[k] = v
        elif isinstance(v, (int, float)) and math.isfinite(v) and -1e9 < v < 1e9:
            out[k] = v
        elif isinstance(v, str):
            out[k] = v[:299]
        elif isinstance(v, list):
            arr = []
            for e in v[:16]:
                if isinstance(e, (int, float)) and not isinstance(e, bool):
                    arr.append(e)
                elif isinstance(e, str):
                    arr.append(e[:159])
            if arr:
                out[k] = arr
    return out


def pick_device(devices, category, case_id):
    best = None
    best_score = -1e9
    for d in devices:
        if not isinstance(d, dict) or str(d.get("category", "")) != category:
            continue
        sc = 0.0
        if case_id and d.get("case_id") == case_id:
            sc += 500
        if d.get("online") is True or d.get("online") == 1:
            sc += 200
        try:
            sc += float(d.get("battery", 0) or 0) * 0.5
        except Exception:
            pass
        proto = str(d.get("protocol", ""))
        if proto == "sim":
            sc += 1
        if proto in ("http", "https", "tcp"):
            sc += 30
        if sc > best_score:
            best_score = sc
            best = d
    return best


def validate_steps(steps, devices):
    dev_map = {str(d.get("id", "")): d for d in devices if isinstance(d, dict)}
    plan, warnings = [], []
    for idx, s in enumerate(steps[:6]):
        if not isinstance(s, dict):
            continue
        did = str(s.get("device_id") or s.get("device") or "")
        act = str(s.get("action") or "")
        d = dev_map.get(did)
        if not d:
            warnings.append("步骤 %d 引用未知设备 %s，已丢弃" % (idx + 1, did))
            continue
        ok, reason = check_action(str(d.get("category", "")), act, d.get("capabilities"))
        if not ok:
            warnings.append("步骤 %d 动作 %s 被白名单拒绝：%s" % (idx + 1, act, reason))
            continue
        plan.append({
            "step": len(plan) + 1, "device_id": did, "device_name": d.get("name") or did,
            "action": act, "label": str(s.get("label") or act), "reason": str(s.get("reason") or ""),
            "params": sanitize_params(s.get("params")), "status": "PLANNED",
        })
    return plan, warnings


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
    devices = req.get("devices") if isinstance(req.get("devices"), list) else []
    case_id = str(req.get("case_id", ""))
    base_params = sanitize_params(req.get("params"))
    warnings = []
    plan = []
    goal = None
    title = "动作白名单校验"
    if isinstance(req.get("steps"), list):
        plan, warnings = validate_steps(req["steps"], devices)
        if not plan:
            print(json.dumps({"ok": False, "code": "INVALID_PLAN", "message": "所有步骤均未通过设备/动作白名单校验", "warnings": warnings}, ensure_ascii=False))
            return 1
    else:
        goal = norm_goal(req.get("goal") or req.get("type") or "")
        if not goal:
            print(json.dumps({"ok": False, "code": "BAD_GOAL", "message": "未知目标（支持 search_rescue/search_suspect/surveil/patrol/forensics/case_full）"}, ensure_ascii=False))
            return 1
        title, reqs = RULE_GOALS[goal]
        for cat, act, label in reqs:
            st = {"step": len(plan) + 1, "label": label, "category_required": cat, "action": act, "params": dict(base_params)}
            d = pick_device(devices, cat, case_id)
            if not d:
                st["status"] = "SKIPPED"
                st["reason"] = "未接入该类装备"
            else:
                st["device_id"] = str(d.get("id", ""))
                st["device_name"] = str(d.get("name") or d.get("id", ""))
                ok, why = check_action(cat, act, d.get("capabilities"))
                if not ok:
                    st["status"] = "SKIPPED"
                    st["reason"] = why
                else:
                    st["status"] = "PLANNED"
            plan.append(st)
    skipped = sum(1 for s in plan if s.get("status") == "SKIPPED")
    planned = len(plan) - skipped
    summary = "任务「%s」共 %d 步：可执行 %d 步，因缺少装备/能力跳过 %d 步（干跑规划，未下发真实设备）。" % (title, len(plan), planned, skipped)
    print(json.dumps({
        "ok": True, "tool": "equip_plan", "goal": goal, "title": title, "case_id": case_id,
        "steps": plan, "counts": {"planned": planned, "done": 0, "pending": 0, "failed": 0, "skipped": skipped},
        "warnings": warnings, "summary": summary, "devices_considered": len(devices),
        "requires_human_review": True,
        "note": "干跑规划器：只做装备/动作/参数白名单校验与设备选择，不下发指令；真实执行由犀照 /equip/mission 或 /equip/command 完成。",
    }, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
