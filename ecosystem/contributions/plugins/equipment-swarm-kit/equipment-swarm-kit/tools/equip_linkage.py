#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""equip_linkage.py - 装备执行结果 → 刑侦全流程联动草稿（纯标准库，确定性，不写库）。
输入 JSON：{"case_id":"A1","steps":[{"device_id","device_name","action","label","command_id","simulated",
                                    "result":{"detections":[...],"hotspots":[...],"image":"...","stream_url":"...",
                                              "id_no":"...","name":"...","result":"negative"}}]}
输出：{ok, tool:"equip_linkage", case_id, life_points:[{x,y,strength,accuracy,source}],
       evidence_drafts:[{type,source,description,hash_seed}], clue_drafts:[{kind,label,payload}],
       todo_drafts:[{title,priority,meta}], counts:{...}}
说明：草稿供调用方写入证据/哈希保管链/线索时间线/待办；实际落库由犀照后端 /equip/mission 自动完成。
"""
import hashlib
import json
import sys


def jstr(o, k):
    v = o.get(k, "") if isinstance(o, dict) else ""
    return str(v) if v is not None else ""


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
    case_id = str(req.get("case_id", ""))
    if not case_id:
        print(json.dumps({"ok": False, "code": "BAD_REQUEST", "message": "缺少 case_id"}, ensure_ascii=False))
        return 1
    steps = req.get("steps") if isinstance(req.get("steps"), list) else []
    life, ev, clues, todos = [], [], [], []
    for st in steps:
        if not isinstance(st, dict):
            continue
        res = st.get("result") if isinstance(st.get("result"), dict) else st
        did = str(st.get("device_id", ""))
        dname = str(st.get("device_name") or did)
        act = str(st.get("action", ""))
        label = str(st.get("label") or act)
        cid = str(st.get("command_id", ""))
        sim = bool(st.get("simulated"))
        for key, source in (("detections", "equip_life_detector"), ("hotspots", "equip_thermal")):
            arr = res.get(key)
            if not isinstance(arr, list):
                continue
            for p in arr:
                if not isinstance(p, dict) or "x" not in p or "y" not in p:
                    continue
                life.append({
                    "x": float(p.get("x", 0)), "y": float(p.get("y", 0)),
                    "strength": float(p.get("strength", p.get("confidence", 0.7))),
                    "accuracy": float(p.get("accuracy", 3.0)),
                    "source": str(p.get("source") or source),
                })
                if len(life) >= 8:
                    break
        img = jstr(res, "image")
        stream = jstr(res, "stream_url")
        if img or stream:
            desc = "装备抓拍/图传：%s（%s %s）%s%s%s" % (label, dname, act, " 图像=" if img else "", img or stream,
                                                " [虚拟演示数据]" if sim else "")
            src = "equip:%s:%s%s" % (did, cid, ":simulated" if sim else "")
            seed = img or stream
            ev.append({"type": "视听资料", "source": src, "description": desc,
                       "hash_seed": hashlib.sha256(("%s|%s" % (src, seed)).encode("utf-8")).hexdigest()})
        if jstr(res, "id_no") or (jstr(res, "name") and act == "identify_card"):
            clues.append({"kind": "identity", "label": "装备读取证件：%s %s%s" % (jstr(res, "name"), jstr(res, "id_no"), "（虚拟演示）" if sim else ""),
                          "payload": res})
        if act in ("sample_scan", "test"):
            ev.append({"type": "检测结果", "source": "equip:%s:%s%s" % (did, cid, ":simulated" if sim else ""),
                       "description": "装备检测结果：%s → %s%s" % (label, jstr(res, "result") or "见原始结果", " [虚拟演示数据]" if sim else ""),
                       "hash_seed": jstr(res, "result")})
        if act in ("analyze", "export"):
            ev.append({"type": "电子数据", "source": "equip:%s:%s%s" % (did, cid, ":simulated" if sim else ""),
                       "description": "电子数据装备：%s %s%s" % (dname, label, " [虚拟演示数据]" if sim else ""),
                       "hash_seed": act})
    if life:
        clues.append({"kind": "equip_detection",
                      "label": "装备联动：生命探测/热成像发现 %d 个疑似目标点位，已写入信号定位融合" % len(life),
                      "payload": {"points": life, "count": len(life)}})
    if ev or clues or life:
        title = "复核装备协同结果：证据 %d 份 / 线索 %d 条 / 生命热成像点 %d 个" % (len(ev), len(clues), len(life))
        todos.append({"title": title, "priority": "high" if life else "normal",
                      "meta": {"evidence": len(ev), "clues": len(clues), "life_points": len(life)}})
    print(json.dumps({
        "ok": True, "tool": "equip_linkage", "case_id": case_id,
        "life_points": life, "evidence_drafts": ev, "clue_drafts": clues, "todo_drafts": todos,
        "counts": {"life_points": len(life), "evidence": len(ev), "clues": len(clues), "todos": len(todos)},
        "note": "草稿供调用方落库；犀照后端会自动生成证据(SHA-256+保管链)/线索/待办并写入信号定位融合。",
    }, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
