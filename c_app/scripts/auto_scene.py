# -*- coding: utf-8 -*-
"""根据案件真实数据生成 3D 现场场景对象（未定位）。
不伪造空间坐标：x/y/z = -1，status='unplaced'，等待用户在 3D 视图中点选落位。
"""
import json
import os
import sqlite3
import sys
import time
import uuid

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DB = os.path.join(ROOT, "data", "xizhao.db")


def kind_of(text):
    t = text or ""
    if "监控" in t or "摄像" in t:
        return "camera"
    if "视频" in t:
        return "video"
    if "音频" in t or "录音" in t:
        return "audio"
    if "照片" in t or "图像" in t:
        return "photo"
    if "足迹" in t or "脚印" in t:
        return "footprint"
    if "尸体" in t or "遗体" in t:
        return "body"
    if "刀具" in t or "凶器" in t or "工具" in t:
        return "tool"
    if "车辆" in t or "汽车" in t:
        return "vehicle"
    if "手机" in t:
        return "phone"
    if "电脑" in t:
        return "computer"
    if "指纹" in t:
        return "fingerprint"
    if "血迹" in t:
        return "blood"
    return "evidence"


def new_id(prefix):
    return "%s_%s%s" % (prefix, format(int(time.time() * 1000), "x"), uuid.uuid4().hex[:12])


def add(cur, case_id, evid, kind, label, note, meta, media_url=""):
    cur.execute(
        "SELECT COUNT(*) FROM scene_annotations WHERE case_id=? AND label=?",
        (case_id, label),
    )
    if cur.fetchone()[0]:
        return 0
    at = time.strftime("%Y-%m-%d %H:%M:%S")
    cur.execute(
        "INSERT INTO scene_annotations(id,case_id,evidence_id,kind,label,x,y,z,note,created_at,"
        "media_url,media_type,thumbnail_url,observed_at,source,status,metadata) "
        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
        (new_id("ann"), case_id, evid or "", kind, label, -1, -1, -1, note or "",
         at, media_url or "", "", "", at, "auto_scene", "unplaced",
         json.dumps(meta, ensure_ascii=False)),
    )
    return 1


def main():
    if len(sys.argv) < 2:
        print(json.dumps({"ok": False, "error": "missing case_id"}))
        return 1
    case_id = sys.argv[1]
    db_path = sys.argv[2] if len(sys.argv) > 2 else DB
    if not os.path.exists(db_path):
        print(json.dumps({"ok": False, "error": "db not found: " + db_path}))
        return 1
    con = sqlite3.connect(db_path, timeout=20)
    cur = con.cursor()
    cur.execute(
        "CREATE TABLE IF NOT EXISTS scene_annotations(id TEXT PRIMARY KEY, case_id TEXT, evidence_id TEXT,"
        " kind TEXT, label TEXT, x REAL, y REAL, z REAL, note TEXT, created_at TEXT, media_url TEXT,"
        " media_type TEXT, thumbnail_url TEXT, observed_at TEXT, source TEXT, status TEXT, metadata TEXT)"
    )
    made = 0
    for eid, code, etype, desc, src in cur.execute(
        "SELECT id,code,COALESCE(type,''),COALESCE(description,''),COALESCE(source,'') "
        "FROM evidence WHERE case_id=? ORDER BY collected_at LIMIT 60",
        (case_id,),
    ).fetchall():
        kind = kind_of((etype or "") + " " + (code or ""))
        label = "%s %s" % (code or "", etype or "")
        media = src if (src or "").startswith(("http://", "https://")) else ""
        made += add(cur, case_id, eid, kind, label, desc, {"auto": True, "object": "evidence", "evidence_id": eid, "description": desc}, media)
    for name, role, tags in cur.execute(
        "SELECT p.name,COALESCE(cp.role,''),COALESCE(p.tags,'') FROM case_persons cp "
        "LEFT JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=? LIMIT 40",
        (case_id,),
    ).fetchall():
        kind = "body" if ("尸" in (role or "") or "被害" in (role or "")) else "witness"
        label = "%s %s" % (name or "", role or "")
        made += add(cur, case_id, "", kind, label, role, {"auto": True, "object": "person", "role": role, "tags": tags})
    for title, dtype in cur.execute(
        "SELECT title,COALESCE(type,'') FROM documents WHERE case_id=? LIMIT 30", (case_id,)
    ).fetchall():
        made += add(cur, case_id, "", "document", "文书 %s" % (title or ""), dtype,
                    {"auto": True, "object": "document", "type": dtype})
    # 真实入库的媒体文件（照片/视频/音频/监控），可在现场视图中交互回放
    for fid, name, mime, kind, summary, linked_mod, linked_id, sha in cur.execute(
        "SELECT id,COALESCE(name,''),COALESCE(mime,''),COALESCE(kind,''),COALESCE(summary,''),"
        "COALESCE(linked_module,''),COALESCE(linked_id,''),COALESCE(sha256,'') "
        "FROM ingested_files WHERE case_id=? AND COALESCE(status,'')!='error' "
        "ORDER BY created_at DESC LIMIT 60",
        (case_id,),
    ).fetchall():
        text = (name or "") + " " + (summary or "")
        low = (name or "").lower()
        if low.endswith((".ply", ".glb", ".gltf", ".obj", ".fbx", ".stl")):
            continue  # 3D 重建由 ingest_api 单独入库
        if kind == "photo" or (mime or "").startswith("image/"):
            skind = "camera" if ("监控" in text or "摄像" in text) else "photo"
            stype = "image"
        elif kind == "video" or (mime or "").startswith("video/"):
            skind = "camera" if ("监控" in text or "摄像" in text) else "video"
            stype = "video"
        elif kind == "audio" or (mime or "").startswith("audio/"):
            skind = "audio"
            stype = "audio"
        else:
            continue
        label = "媒体 %s" % (name or fid)
        note = summary or name or ""
        made += add(
            cur, case_id, linked_id if linked_mod == "evidence" else "", skind, label, note,
            {"auto": True, "object": "media", "file_id": fid, "mime": mime,
             "sha256": sha, "original_kind": kind},
            "/media?id=%s" % fid,
        )
    for code, name, cat in cur.execute(
        "SELECT code,COALESCE(name,''),COALESCE(category,'') FROM properties WHERE case_id=? LIMIT 30",
        (case_id,),
    ).fetchall():
        made += add(cur, case_id, "", "money", "财物 %s %s" % (code or "", name or ""), cat,
                    {"auto": True, "object": "property", "category": cat})
    con.commit()
    con.close()
    print(json.dumps({"ok": True, "created": made, "case_id": case_id}, ensure_ascii=False))


if __name__ == "__main__":
    sys.exit(main())
