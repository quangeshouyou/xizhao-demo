#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""桌面端采集平台能力（第 13-17 轮）端到端验证。

覆盖：/time；采集契约 v1 + 幂等；采集会话/时间线；检查表模板 + 模板化 summary；
OCR 人工复核队列；封签/扣押条码核对；照片卷宗 PDF/OFD 导出；证据链导出包 zip + 校验；
CDP 桥接动作。真实 HTTP + 数据库 + 文件系统验证；结束时清理测试数据。
"""
import base64
import hashlib
import json
import os
import sqlite3
import subprocess
import sys
import time
import urllib.error
import urllib.request
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DB = os.path.join(ROOT, "data", "xizhao.db")
EXE = os.path.join(ROOT, "XizhaoC.exe")
BASE = "http://127.0.0.1:8766"
CDP = "http://127.0.0.1:9223"
TS = str(int(time.time()))
CASE_ID = "case_cplat_" + TS
TOKEN = ""

PNG_1x1 = base64.b64decode(
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8/5+hHgAHggJ/PzWvWQAAAABJRU5ErkJggg==")

_pass = 0
_fail = 0


def check(cond, name, detail=""):
    global _pass, _fail
    if cond:
        _pass += 1
        print("[PASS] %s %s" % (name, detail))
    else:
        _fail += 1
        print("[FAIL] %s %s" % (name, detail))


def db():
    con = sqlite3.connect(DB, timeout=10)
    con.row_factory = sqlite3.Row
    return con


def wait_until(fn, timeout=30, interval=0.25, desc=""):
    t0 = time.time()
    last = None
    while time.time() - t0 < timeout:
        try:
            v = fn()
            if v:
                return v
            last = v
        except Exception as e:
            last = e
        time.sleep(interval)
    raise AssertionError("timeout waiting: %s (last=%r)" % (desc, last))


def http(method, path, body=None, token=True, headers=None, timeout=90):
    h = {"Content-Type": "application/json"}
    if token:
        h["X-Sync-Token"] = TOKEN
    if headers:
        h.update(headers)
    data = None
    if body is not None:
        data = json.dumps(body, ensure_ascii=False).encode("utf-8")
    r = urllib.request.Request(BASE + path, data=data, headers=h, method=method)
    try:
        with urllib.request.urlopen(r, timeout=timeout) as resp:
            b = resp.read()
            try:
                return resp.status, json.loads(b.decode("utf-8")) if b else {}, b
            except Exception:
                return resp.status, {}, b
    except urllib.error.HTTPError as e:
        b = e.read()
        try:
            return e.code, json.loads(b.decode("utf-8")), b
        except Exception:
            return e.code, {}, b


def make_body(data, **kw):
    b = {"file_base64": base64.b64encode(data).decode("ascii")}
    b.update(kw)
    return b


def cdp_eval(c, expr):
    r = c.call("Runtime.evaluate", {"expression": expr, "returnByValue": True, "awaitPromise": True})
    if "exceptionDetails" in r:
        return None
    return r.get("result", {}).get("value")


def cdp_action(c, name, args):
    expr = ("(async()=>{try{const raw=await bridge.call('action',%s,JSON.stringify(%s));"
            "return typeof raw==='string'?raw:JSON.stringify(raw);}catch(e){return JSON.stringify({ok:false,message:String(e)});}})()"
            % (json.dumps(name), json.dumps(args, ensure_ascii=False)))
    val = cdp_eval(c, expr)
    try:
        return json.loads(val)
    except Exception:
        return {"ok": False, "message": "cdp eval failed: %r" % (val,)}


def main():
    global TOKEN
    proc = None
    saved_caps = []
    saved_evs = []
    export_files = []
    try:
        con = db()
        now = time.strftime("%Y-%m-%d %H:%M:%S")
        con.execute("INSERT INTO cases(id,case_no,type,title,status,severity,org_id,owner,summary,occurred_at,created_at) "
                    "VALUES(?,?,?,?,?,?,?,?,?,?,?)",
                    (CASE_ID, "CPLAT-" + TS, "OTHER", "采集平台测试案件", "OPEN", "MEDIUM", "test", "admin",
                     "capture platform test", now, now))
        con.commit()
        con.close()

        env = dict(os.environ)
        env["XIZHAO_DEBUG"] = "1"
        env["XIZHAO_ORCH_POLL_MS"] = "600000"
        env["XIZHAO_PATROL_INTERVAL_MS"] = "600000"
        print("== launch XizhaoC.exe ==")
        proc = subprocess.Popen([EXE], cwd=ROOT, env=env)
        wait_until(lambda: urllib.request.urlopen(BASE + "/ping", timeout=2).status == 200, 40, 0.5, "ping")
        con = db()
        row = con.execute("SELECT v FROM app_settings WHERE k='sync_token'").fetchone()
        con.close()
        TOKEN = row[0] if row else ""
        check(bool(TOKEN), "sync_token loaded")

        print("== 1) /time ==")
        st, r, _ = http("GET", "/time", token=False)
        check(st == 401, "GET /time no token -> 401", str(st))
        t0 = int(time.time() * 1000)
        st, r, _ = http("GET", "/time")
        check(st == 200 and r.get("ok") is True and isinstance(r.get("server_time_ms"), (int, float))
              and abs(r["server_time_ms"] - t0) < 60000,
              "GET /time ok + server_time_ms", str(r.get("server_time_ms")))
        import re as _re
        check(bool(_re.match(r"^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}$", r.get("beijing_time", ""))),
              "GET /time beijing_time format", r.get("beijing_time", ""))

        print("== 2) capture/save contract v1 + idempotency ==")
        cid = "client-" + TS + "-1"
        meta = {"capture_type": "方位照", "source": "harmony", "watermark_text": "2026-12-18 现场",
                "measured": [{"label": "现场宽度", "length_cm": 320}], "gps": {"lat": 37.5, "lng": 122.1}}
        body = make_body(PNG_1x1, case_id=CASE_ID, kind="photo", title="方位照一", mime="image/png",
                         meta=meta, client_id=cid, client_time_ms=1797528000000, time_offset_ms=120,
                         contract_version=1, ocr_fields={"name": "张三", "id_no": "110101199001011234"},
                         fields_confirmed=False, seal_codes=["CAP-A-1"], task_id="task-1",
                         review={"note": "待核"}, unknown_extra={"hello": "world"}, custom_top="keepme")
        st, r, _ = http("POST", "/capture/save", body)
        check(st == 200 and r.get("ok") and r.get("idempotent") is False, "save #1 ok non-idempotent", str(r.get("message")))
        cap1 = r.get("capture_id", "")
        ev1 = r.get("evidence_id", "")
        code1 = r.get("code", "")
        mh1 = r.get("manifest_hash", "")
        if cap1:
            saved_caps.append(cap1)
        if ev1:
            saved_evs.append(ev1)
        check(cap1.startswith("cap_") and len(code1) > 10 and len(mh1) == 64,
              "save response contract fields", "%s / %s" % (code1, mh1[:12]))
        check(r.get("client_id") == cid and r.get("contract_version") == 1, "client_id/contract_version in response")
        m = r.get("meta", {})
        check(m.get("ocr_fields", {}).get("id_no") == "110101199001011234"
              and m.get("fields_confirmed") is False and m.get("task_id") == "task-1"
              and m.get("seal_codes") == ["CAP-A-1"] and m.get("time_offset_ms") == 120
              and m.get("client_time_ms") == 1797528000000,
              "optional contract fields stored in meta")
        check(m.get("unknown_extra", {}).get("hello") == "world" and m.get("custom_top") == "keepme",
              "unknown top-level fields preserved into meta")
        st, r2, _ = http("POST", "/capture/save", body)
        check(st == 200 and r2.get("ok") and r2.get("idempotent") is True and r2.get("capture_id") == cap1
              and r2.get("evidence_id") == ev1 and r2.get("code") == code1 and r2.get("sha256") == r.get("sha256")
              and r2.get("manifest_hash") == mh1,
              "duplicate client_id -> idempotent same capture/evidence/code", str(r2.get("message")))
        con = db()
        cnt_cap = con.execute("SELECT COUNT(*) FROM mobile_captures WHERE case_id=? AND client_id=?", (CASE_ID, cid)).fetchone()[0]
        cnt_ev = con.execute("SELECT COUNT(*) FROM evidence WHERE case_id=?", (CASE_ID,)).fetchone()[0]
        cnt_ce = con.execute("SELECT COUNT(*) FROM case_events WHERE case_id=?", (CASE_ID,)).fetchone()[0]
        check(cnt_cap == 1 and cnt_ev == 1 and cnt_ce == 1,
              "idempotent save creates no duplicate rows", "%d/%d/%d" % (cnt_cap, cnt_ev, cnt_ce))
        rowc = con.execute("SELECT client_id,manifest_hash,session_id FROM mobile_captures WHERE id=?", (cap1,)).fetchone()
        check(rowc and rowc["client_id"] == cid and rowc["manifest_hash"] == mh1, "mobile_captures new columns persisted")
        con.close()
        # list outputs new fields
        st, rl, _ = http("GET", "/captures?case_id=" + CASE_ID)
        it0 = next((x for x in rl.get("captures", []) if x["id"] == cap1), None)
        check(st == 200 and it0 and it0.get("client_id") == cid and it0.get("manifest_hash") == mh1
              and it0.get("session_id") == "" and it0.get("time_offset_ms") == 120,
              "/captures outputs contract v1 fields", str(it0.get("time_offset_ms") if it0 else None))

        print("== 3) sessions + timeline ==")
        st, rs, _ = http("POST", "/capture/session/create", {"case_id": CASE_ID})
        check(st == 200 and rs.get("ok") and rs.get("session_id", "").startswith("cs_")
              and rs.get("title", "").startswith("现场采集-"), "POST /capture/session/create default title", rs.get("title", ""))
        sid = rs.get("session_id", "")
        # save with explicit session_id -> attached + session event
        st, r3, _ = http("POST", "/capture/save", make_body(
            b"%PDF-1.4\npage1\n", case_id=CASE_ID, kind="document", title="文档页", mime="application/pdf",
            meta={"capture_type": "页码完整", "source": "desktop"},
            ocr_fields={"name": "李四", "plate": "京A12345", "vin": "LSVAA1234567890"},
            session_id=sid, client_id="client-" + TS + "-doc"))
        check(st == 200 and r3.get("ok") and r3.get("session_id") == sid, "save with session_id attached", str(r3.get("session_id")))
        cap_doc = r3.get("capture_id", "")
        if cap_doc:
            saved_caps.append(cap_doc)
        if r3.get("evidence_id"):
            saved_evs.append(r3["evidence_id"])
        # save without session_id auto-attaches open session
        st, r4, _ = http("POST", "/capture/save", make_body(
            PNG_1x1, case_id=CASE_ID, kind="photo", title="自动挂接", mime="image/png",
            meta={"capture_type": "细目照", "source": "desktop"}))
        check(st == 200 and r4.get("ok") and r4.get("session_id") == sid,
              "save auto-attaches open session", str(r4.get("session_id")))
        cap2 = r4.get("capture_id", "")
        if cap2:
            saved_caps.append(cap2)
        if r4.get("evidence_id"):
            saved_evs.append(r4["evidence_id"])
        con = db()
        se = con.execute("SELECT kind,ref_id FROM capture_session_events WHERE session_id=? ORDER BY rowid", (sid,)).fetchall()
        kinds = [x["kind"] for x in se]
        check("session_created" in kinds and kinds.count("capture_added") >= 2,
              "session events session_created + capture_added", str(kinds))
        con.close()
        st, rg, _ = http("GET", "/capture/session?id=" + sid)
        check(st == 200 and rg.get("ok") and rg.get("session", {}).get("id") == sid
              and len(rg.get("captures", [])) >= 3 and len(rg.get("events", [])) >= 3,
              "GET /capture/session returns session+captures+events", str(len(rg.get("captures", []))))
        st, rsl, _ = http("GET", "/capture/sessions?case_id=" + CASE_ID)
        check(st == 200 and rsl.get("count", 0) >= 1 and any(x["id"] == sid for x in rsl.get("sessions", [])),
              "GET /capture/sessions lists session")
        st, rtl, _ = http("GET", "/capture/timeline?case_id=%s&limit=50" % CASE_ID)
        tl = rtl.get("timeline", [])
        tkind = {x["kind"] for x in tl}
        check(st == 200 and rtl.get("ok") and len(tl) >= 3 and "capture" in tkind and "event" in tkind,
              "GET /capture/timeline merged", "count=%d kinds=%s" % (len(tl), tkind))
        check(all(("id" in x and "ref_id" in x and "time" in x and "detail" in x and "title" in x) for x in tl),
              "timeline item contract fields")
        st, rcl, _ = http("POST", "/capture/session/close", {"id": sid})
        check(st == 200 and rcl.get("ok") and rcl.get("status") == "closed", "POST /capture/session/close")
        con = db()
        srow = con.execute("SELECT status,closed_at FROM capture_sessions WHERE id=?", (sid,)).fetchone()
        kinds = [x["kind"] for x in con.execute("SELECT kind FROM capture_session_events WHERE session_id=?", (sid,)).fetchall()]
        check(srow and srow["status"] == "closed" and srow["closed_at"] and "session_closed" in kinds,
              "session closed persisted + event")
        con.close()
        # after close, new save should not auto attach
        st, r5, _ = http("POST", "/capture/save", make_body(
            PNG_1x1, case_id=CASE_ID, kind="photo", title="关闭后", mime="image/png",
            meta={"capture_type": "概貌照", "source": "desktop"}))
        check(st == 200 and r5.get("ok") and r5.get("session_id") == "", "closed session not auto-attached",
              str(r5.get("session_id")))
        if r5.get("capture_id"):
            saved_caps.append(r5["capture_id"])
        if r5.get("evidence_id"):
            saved_evs.append(r5["evidence_id"])

        print("== 4) templates + summary checklist ==")
        st, rt, _ = http("GET", "/capture/templates?case_id=" + CASE_ID)
        check(st == 200 and rt.get("ok") and rt.get("template", {}).get("id") == "default"
              and len(rt.get("default", {}).get("items", [])) >= 4,
              "GET /capture/templates default fallback", str(rt.get("template", {}).get("id")))
        bad = {"case_id": CASE_ID, "name": "bad", "items": [{"key": "", "name": "x", "target": 1}]}
        st, rbad, _ = http("POST", "/capture/template/save", bad)
        check(st == 400 and rbad.get("ok") is False, "template save rejects invalid items", "%s %s" % (st, rbad.get("code")))
        bad2 = {"case_id": CASE_ID, "name": "bad", "items": []}
        st, rbad2, _ = http("POST", "/capture/template/save", bad2)
        check(st == 400, "template save rejects empty items", str(st))
        tpl_items = [
            {"key": "方位照", "name": "方位照", "target": 1, "hint": "补充方位"},
            {"key": "细目照", "name": "细目照", "target": 2, "hint": "补充细目"},
        ]
        st, rts, _ = http("POST", "/capture/template/save", {"case_id": CASE_ID, "name": "本案模板", "items": tpl_items})
        check(st == 200 and rts.get("ok") and rts.get("template", {}).get("version") == 1
              and len(rts["template"]["items"]) == 2, "POST /capture/template/save create v1")
        tid = rts.get("template", {}).get("id", "")
        st, rts2, _ = http("POST", "/capture/template/save", {"id": tid, "name": "本案模板v2", "items": tpl_items})
        check(st == 200 and rts2.get("template", {}).get("version") == 2
              and rts2["template"]["name"] == "本案模板v2", "template update version+1")
        st, rt2, _ = http("GET", "/capture/templates?case_id=" + CASE_ID)
        check(st == 200 and rt2.get("template", {}).get("id") == tid
              and any(x["id"] == tid for x in rt2.get("templates", [])),
              "GET templates effective case-specific")
        st, rsum, _ = http("GET", "/captures?case_id=" + CASE_ID)
        # summary is an action in data_cmds, but also test HTTP? capture.summary only action; call via CDP later.
        # Here call action via local bridge only later. Validate template logic via HTTP done.

        print("== 5) review queue ==")
        st, rv, _ = http("GET", "/capture/review?case_id=%s&status=pending" % CASE_ID)
        items = rv.get("items", [])
        check(st == 200 and rv.get("ok") and any(x.get("capture_id") == cap_doc for x in items)
              and all(x.get("status") == "pending" for x in items),
              "GET /capture/review pending lists document/ocr captures", "count=%d" % len(items))
        check(any(x.get("capture_id") == cap1 for x in items), "ocr_fields capture also in pending")
        st, rvc, _ = http("POST", "/capture/review/confirm", {
            "capture_id": cap_doc, "action": "confirm", "fields": {"name": "李四确认", "id_no": "220101199002022222"},
            "note": "人工核对无误"})
        check(st == 200 and rvc.get("ok") and rvc.get("status") == "confirmed"
              and rvc.get("review", {}).get("status") == "confirmed"
              and any(f.get("ok") for f in rvc.get("kg_facts", [])),
              "POST /capture/review/confirm updates + kg facts", str(len(rvc.get("kg_facts", []))))
        con = db()
        mrow = con.execute("SELECT meta_json FROM mobile_captures WHERE id=?", (cap_doc,)).fetchone()
        mj = json.loads(mrow["meta_json"])
        check(mj.get("review", {}).get("status") == "confirmed"
              and mj.get("review", {}).get("confirmed_by") == "桌面"
              and mj.get("review", {}).get("note") == "人工核对无误"
              and mj.get("ocr_fields", {}).get("name") == "李四确认"
              and mj.get("ocr_fields", {}).get("id_no") == "220101199002022222"
              and mj.get("ocr_fields", {}).get("plate") == "京A12345",
              "meta_json merged ocr_fields + review")
        au = con.execute("SELECT COUNT(*) FROM audit_events WHERE action='CAPTURE_REVIEW' AND resource_id=?", (cap_doc,)).fetchone()[0]
        kf = con.execute("SELECT COUNT(*) FROM kg_facts WHERE case_id=? AND subject=? AND status='active'",
                         (CASE_ID, "capture:" + cap_doc)).fetchone()[0]
        check(au >= 1 and kf >= 3, "audit CAPTURE_REVIEW + kg facts rows", "au=%d kf=%d" % (au, kf))
        con.close()
        st, rvr, _ = http("POST", "/capture/review/confirm", {"capture_id": cap1, "action": "reject", "note": "模糊"})
        check(st == 200 and rvr.get("ok") and rvr.get("status") == "rejected", "review reject ok")
        st, rvp, _ = http("GET", "/capture/review?case_id=%s&status=pending" % CASE_ID)
        ids_p = [x["capture_id"] for x in rvp.get("items", [])]
        check(cap_doc not in ids_p and cap1 not in ids_p, "confirmed/rejected removed from pending", str(ids_p))
        st, rvf, _ = http("GET", "/capture/review?case_id=%s&status=confirmed" % CASE_ID)
        check(st == 200 and any(x["capture_id"] == cap_doc for x in rvf.get("items", [])), "review status filter confirmed")
        st, rvbad, _ = http("POST", "/capture/review/confirm", {"capture_id": "cap_nope", "action": "confirm"})
        check(st == 404, "review confirm nonexistent capture -> 404", str(st))

        print("== 6) seal verify ==")
        # expected evidence codes: code1 and r3 code and r4/r5 codes
        con = db()
        exp = [x["code"] for x in con.execute("SELECT code FROM evidence WHERE case_id=? AND COALESCE(code,'')<>''", (CASE_ID,)).fetchall()]
        con.close()
        check(len(exp) >= 3, "evidence codes prepared", str(len(exp)))
        scanned = [(" " + c.lower() + " ") for c in exp]
        st, rsv, _ = http("POST", "/capture/seal/verify", {"case_id": CASE_ID, "scanned_codes": scanned, "note": "全部核对"})
        check(st == 200 and rsv.get("ok") and rsv.get("conclusion") == "match"
              and len(rsv.get("missing", [])) == 0 and len(rsv.get("unexpected", [])) == 0
              and len(rsv.get("matched", [])) == len(exp)
              and rsv.get("expected_count") == len(exp) and rsv.get("scanned_count") == len(exp),
              "seal verify match (normalized space/case)", str(rsv.get("conclusion")))
        check_id_match = rsv.get("check_id", "")
        st, rsm, _ = http("POST", "/capture/seal/verify", {
            "case_id": CASE_ID, "scanned_codes": exp[1:] + ["EXTRA-999"], "note": "差异"})
        check(st == 200 and rsm.get("ok") and rsm.get("conclusion") == "mismatch"
              and len(rsm.get("missing", [])) == 1 and len(rsm.get("unexpected", [])) == 1
              and rsm["missing"][0] == exp[0] and rsm["unexpected"][0] == "EXTRA-999",
              "seal verify detects missing + unexpected", "%s/%s" % (rsm.get("missing"), rsm.get("unexpected")))
        con = db()
        chk = con.execute("SELECT * FROM seal_checks WHERE id=?", (rsm.get("check_id"),)).fetchone()
        sg = con.execute("SELECT type,content FROM agent_suggestions WHERE case_id=? AND type='seal_mismatch' ORDER BY rowid DESC LIMIT 1",
                         (CASE_ID,)).fetchone()
        au = con.execute("SELECT COUNT(*) FROM audit_events WHERE action='SEAL_VERIFIED' AND resource_id=?", (rsm.get("check_id"),)).fetchone()[0]
        check(chk is not None and json.loads(chk["missing_json"]) == [exp[0]]
              and json.loads(chk["unexpected_json"]) == ["EXTRA-999"] and au >= 1,
              "seal_checks row + audit SEAL_VERIFIED")
        check(sg is not None and json.loads(sg["content"]).get("check_id") == rsm.get("check_id"),
              "agent_suggestions seal_mismatch created")
        con.close()
        st, rsh, _ = http("GET", "/capture/seal/checks?case_id=" + CASE_ID)
        check(st == 200 and rsh.get("count", 0) >= 2
              and any(x["id"] == rsm.get("check_id") and x["conclusion"] == "mismatch" for x in rsh.get("checks", [])),
              "GET /capture/seal/checks history", str(rsh.get("count")))
        st, rbad, _ = http("POST", "/capture/seal/verify", {"case_id": CASE_ID, "scanned_codes": "notarray"})
        check(st == 400, "seal verify bad scanned_codes -> 400", str(st))

        print("== 7) dossier PDF/OFD ==")
        st, rd, _ = http("POST", "/capture/dossier", {"case_id": CASE_ID, "title": "测试照片卷宗"})
        check(st == 200 and rd.get("ok") and rd.get("captures", 0) >= 4
              and isinstance(rd.get("checklist"), list) and len(rd["checklist"]) >= 2
              and isinstance(rd.get("manifest"), dict),
              "POST /capture/dossier ok", str(rd.get("captures")))
        pdfp = rd.get("pdf_path", "")
        ofdp = rd.get("ofd_path", "")
        check(os.path.isfile(pdfp) and open(pdfp, "rb").read(5) == b"%PDF-", "dossier PDF exists & %PDF- header", pdfp)
        check(os.path.isfile(ofdp) and open(ofdp, "rb").read(2) == b"PK", "dossier OFD exists & PK header", ofdp)
        check(os.path.dirname(pdfp).lower().endswith(os.path.join("data", "exports").lower()),
              "dossier paths under data/exports")
        if pdfp:
            export_files.append(pdfp)
        if ofdp:
            export_files.append(ofdp)
        mf = rd.get("manifest", {})
        check(mf.get("count", 0) >= 4 and isinstance(mf.get("files"), list) and mf.get("total_sha256"),
              "dossier manifest HashManifestBuild", "count=%s" % mf.get("count"))
        con = db()
        au = con.execute("SELECT COUNT(*) FROM audit_events WHERE action='CAPTURE_DOSSIER' AND resource_id=?", (CASE_ID,)).fetchone()[0]
        con.close()
        check(au >= 1, "audit CAPTURE_DOSSIER")
        # body text sanity: PDF should contain text markers? just size check
        check(os.path.getsize(pdfp) > 1000 and os.path.getsize(ofdp) > 200, "PDF/OFD non-trivial size")

        print("== 8) export package + verify ==")
        st, rp, _ = http("POST", "/capture/export-package", {"case_id": CASE_ID})
        check(st == 200 and rp.get("ok") and rp.get("path", "").endswith(".zip")
              and len(rp.get("package_sha256", "")) == 64
              and isinstance(rp.get("files"), list) and isinstance(rp.get("manifest"), dict),
              "POST /capture/export-package ok", str(rp.get("file_count")))
        pkg = rp.get("path", "")
        if pkg:
            export_files.append(pkg)
        check(os.path.isfile(pkg) and os.path.dirname(pkg).lower().endswith(os.path.join("data", "exports").lower()),
              "package zip exists under data/exports")
        pk_sha = hashlib.sha256(open(pkg, "rb").read()).hexdigest() if os.path.isfile(pkg) else ""
        check(pk_sha == rp.get("package_sha256"), "package_sha256 matches file bytes")
        names = []
        try:
            with zipfile.ZipFile(pkg) as z:
                names = z.namelist()
                bad = z.testzip()
            check(bad is None, "python zipfile CRC test ok")
        except Exception as e:
            check(False, "python zipfile open", repr(e))
        check("capture_manifest.json" in names and "checksums.txt" in names
              and "package_manifest.json" in names
              and any(n.startswith("captures/") for n in names),
              "zip has required entries", str(len(names)))
        with zipfile.ZipFile(pkg) as z:
            cm = json.loads(z.read("capture_manifest.json").decode("utf-8"))
            pm = json.loads(z.read("package_manifest.json").decode("utf-8"))
            checks_txt = z.read("checksums.txt").decode("utf-8")
            cap_entries = [x for x in cm.get("captures", []) if x["id"] == cap1]
            ok_sha = False
            if cap_entries:
                ent = cap_entries[0]
                ok_sha = (ent["sha256"] == hashlib.sha256(PNG_1x1).hexdigest() and ent["sm3"]
                          and len(ent["sm3"]) == 64 and ent["file"] in names)
            check(cm.get("count") == rp.get("captures") and ok_sha, "capture_manifest sha256/sm3/meta")
            pm_names = {f["path"] for f in pm.get("files", [])}
            check(pm_names == set(n for n in names if n != "package_manifest.json"),
                  "package_manifest lists every entry except itself")
            check(set(x["path"] for x in pm["files"]) <= set(names) and
                  all(len(x["sha256"]) == 64 and len(x["sm3"]) == 64 for x in pm["files"]), "package_manifest hashes present")
            check(all(f["sha256"] in checks_txt for f in pm["files"] if f["path"].startswith("captures/")),
                  "checksums.txt contains capture hashes")
        st, rv, _ = http("POST", "/capture/package/verify", {"path": pkg})
        check(st == 200 and rv.get("ok") is True and rv.get("valid") is True
              and rv.get("checked", 0) >= 2 and len(rv.get("errors", [])) == 0,
              "POST /capture/package/verify valid package", "checked=%s" % rv.get("checked"))
        # path outside exports rejected
        st, rb, _ = http("POST", "/capture/package/verify", {"path": os.path.join(ROOT, "data", "xizhao.db")})
        check(st == 403 and rb.get("ok") is False and rb.get("valid") is False, "verify path outside exports rejected", str(st))
        # tamper package content (rewrite stored zip with modified capture bytes)
        tampered = False
        try:
            with zipfile.ZipFile(pkg, "r") as z:
                ents = [(i.filename, z.read(i.filename)) for i in z.infolist()]
            with zipfile.ZipFile(pkg, "w", zipfile.ZIP_STORED) as z:
                for nm, data in ents:
                    if not tampered and nm.startswith("captures/") and len(data) > 0:
                        data = data[:-1] + bytes([data[-1] ^ 0xFF])
                        tampered = True
                    z.writestr(nm, data)
        except Exception as e:
            print("tamper error", e)
        st, rtam, _ = http("POST", "/capture/package/verify", {"path": pkg})
        check(tampered and st == 200 and rtam.get("valid") is False and rtam.get("ok") is False
              and len(rtam.get("errors", [])) >= 1,
              "verify tampered package fails", str(rtam.get("errors", [])[:2]))
        # cleanup tampered zip so only clean artifacts? keep for inspection then remove later

        print("== 9) CDP bridge actions ==")
        try:
            import websocket
            def cdp_targets():
                with urllib.request.urlopen(CDP + "/json", timeout=5) as rr:
                    return json.load(rr)
            tgt = wait_until(lambda: next((t for t in cdp_targets() if t.get("type") == "page"), None), 25, 0.5, "cdp page")
            ws = websocket.create_connection(tgt["webSocketDebuggerUrl"], timeout=30)
            mid = [0]

            class C:
                def call(self, method, params):
                    mid[0] += 1
                    ws.send(json.dumps({"id": mid[0], "method": method, "params": params or {}}))
                    while True:
                        m = json.loads(ws.recv())
                        if m.get("id") == mid[0]:
                            if "error" in m:
                                raise RuntimeError(str(m["error"]))
                            return m.get("result", {})
            c = C()
            c.call("Runtime.enable", {})
            wait_until(lambda: cdp_eval(c, "typeof bridge !== 'undefined' && typeof bridge.call === 'function'"), 15, 0.4, "bridge ready")
            lg = cdp_eval(c, "(async()=>await bridge.call('login','admin','Admin@123456'))()")
            print("  bridge login:", lg)
            a1 = cdp_action(c, "capture.session.create", {"case_id": CASE_ID, "title": "桥接会话"})
            check(a1.get("ok") and a1.get("session_id", "").startswith("cs_"), "action capture.session.create")
            asid = a1.get("session_id", "")
            a2 = cdp_action(c, "capture.session", {"id": asid})
            check(a2.get("ok") and a2.get("session", {}).get("id") == asid, "action capture.session")
            a3 = cdp_action(c, "capture.sessions", {"case_id": CASE_ID})
            check(a3.get("ok") and a3.get("count", 0) >= 2, "action capture.sessions")
            a4 = cdp_action(c, "capture.timeline", {"case_id": CASE_ID, "limit": 20})
            check(a4.get("ok") and len(a4.get("timeline", [])) >= 3, "action capture.timeline")
            a5 = cdp_action(c, "capture.templates", {"case_id": CASE_ID})
            check(a5.get("ok") and a5.get("template", {}).get("id") == tid, "action capture.templates")
            a6 = cdp_action(c, "capture.summary", {"case_id": CASE_ID})
            chk = {x.get("key"): x for x in a6.get("checklist", [])}
            check(a6.get("ok") and "方位照" in chk and chk["方位照"].get("target") == 1
                  and chk["细目照"].get("target") == 2 and chk["细目照"].get("count", 0) >= 1
                  and a6.get("template", {}).get("id") == tid
                  and isinstance(a6.get("suggestions"), list) and a6.get("complete") is False,
                  "action capture.summary uses case template checklist", str(a6.get("template")))
            a7 = cdp_action(c, "capture.review.list", {"case_id": CASE_ID, "status": "confirmed"})
            check(a7.get("ok") and any(x.get("capture_id") == cap_doc for x in a7.get("items", [])),
                  "action capture.review.list")
            a8 = cdp_action(c, "capture.seal.checks", {"case_id": CASE_ID})
            check(a8.get("ok") and a8.get("count", 0) >= 2, "action capture.seal.checks")
            a9 = cdp_action(c, "capture.seal.verify", {"case_id": CASE_ID, "scanned_codes": exp})
            check(a9.get("ok") and a9.get("conclusion") == "match", "action capture.seal.verify")
            a10 = cdp_action(c, "capture.session.close", {"id": asid})
            check(a10.get("ok") and a10.get("status") == "closed", "action capture.session.close")
            a11 = cdp_action(c, "capture.package.verify", {"path": pkg})
            check(a11.get("ok") is False and a11.get("valid") is False, "action capture.package.verify (tampered)")
            a12 = cdp_action(c, "capture.review.confirm", {"capture_id": "cap_nope", "action": "confirm"})
            check(a12.get("ok") is False, "action capture.review.confirm error path")
            ws.close()
        except Exception as e:
            check(False, "CDP bridge actions", repr(e)[:200])

        print("PASS %d, FAIL %d" % (_pass, _fail))
        return 0 if _fail == 0 else 1
    finally:
        try:
            con = db()
            con.execute("DELETE FROM mobile_captures WHERE case_id=?", (CASE_ID,))
            con.execute("DELETE FROM evidence_custody WHERE evidence_id IN (SELECT id FROM evidence WHERE case_id=?)", (CASE_ID,))
            con.execute("DELETE FROM evidence WHERE case_id=?", (CASE_ID,))
            con.execute("DELETE FROM case_events WHERE case_id=?", (CASE_ID,))
            con.execute("DELETE FROM event_stream WHERE payload LIKE ?", ("%" + CASE_ID + "%",))
            con.execute("DELETE FROM agent_run_steps WHERE run_id IN (SELECT run_id FROM agent_runs WHERE case_id=?)", (CASE_ID,))
            con.execute("DELETE FROM agent_runs WHERE case_id=?", (CASE_ID,))
            con.execute("DELETE FROM agent_tasks WHERE case_id=?", (CASE_ID,))
            con.execute("DELETE FROM agent_suggestions WHERE case_id=?", (CASE_ID,))
            con.execute("DELETE FROM agent_blackboard WHERE case_id=?", (CASE_ID,))
            con.execute("DELETE FROM kg_nodes WHERE case_id=?", (CASE_ID,))
            con.execute("DELETE FROM kg_edges WHERE case_id=?", (CASE_ID,))
            con.execute("DELETE FROM kg_facts WHERE case_id=?", (CASE_ID,))
            con.execute("DELETE FROM kg_conflicts WHERE case_id=?", (CASE_ID,))
            con.execute("DELETE FROM capture_session_events WHERE case_id=?", (CASE_ID,))
            con.execute("DELETE FROM capture_sessions WHERE case_id=?", (CASE_ID,))
            con.execute("DELETE FROM capture_checklists WHERE case_id=?", (CASE_ID,))
            con.execute("DELETE FROM seal_checks WHERE case_id=?", (CASE_ID,))
            con.execute("DELETE FROM cases WHERE id=?", (CASE_ID,))
            con.commit()
            con.close()
            for cid in saved_caps:
                for ext in ("png", "jpg", "webp", "mp4", "pdf", "bin"):
                    fp = os.path.join(ROOT, "data", "captures", CASE_ID, cid + "." + ext)
                    if os.path.isfile(fp):
                        os.remove(fp)
            cdir = os.path.join(ROOT, "data", "captures", CASE_ID)
            if os.path.isdir(cdir) and not os.listdir(cdir):
                os.rmdir(cdir)
            for f in export_files:
                try:
                    if f and os.path.isfile(f):
                        os.remove(f)
                except Exception:
                    pass
            print("cleanup done (audit rows kept)")
        except Exception as e:
            print("cleanup error:", e)
        if proc is not None:
            try:
                subprocess.run(["taskkill", "/F", "/PID", str(proc.pid)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)
            except Exception:
                pass


if __name__ == "__main__":
    sys.exit(main())
