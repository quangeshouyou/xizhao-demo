#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""闻简态势接收 + LLM 主动推送引擎 端到端真实验证。

阶段一（真实 LLM）：启动 XizhaoC.exe（XIZHAO_DEBUG=1，真实 DeepSeek 配置），
  POST /presence/update 上报设备态势，等待后台评估调用真实 LLM，验证：
  mode='llm'、refs 真实存在于 DB、suggested_commands 合法性、body 与快照相关、状态流转。

阶段二（Fallback 与治理，XIZHAO_PUSH_NO_LLM=1 强制离线规则模式）：
  - 2 小时内到期期限 -> priority 4，deliver_after 立即，/presence/push 拉取立即返回
  - 证据缺哈希 + activity=scanning_3d -> priority<4 延后 120s，/presence/push 暂不返回
  - 6 小时 dedupe（同设备/案件/原因不重复）
  - 60s / 30 分钟节流（priority>=4 可突破）
  - /presence/push/ack read/dismissed（设备归属校验）
  - /push/send 手动推送校验与 /presence/pushes 列表
  - 30s 无心跳离线判定（online=false）
  - CDP WebView 桥接动作 presence.list / push.list / push.send / push.ack
  - 审计 PRESENCE_PUSH / event_stream / push_engine_log

结束时清理测试数据（保留审计），停止进程。
"""
import json
import os
import sqlite3
import subprocess
import sys
import time
import datetime
import urllib.error
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DB = os.path.join(ROOT, "data", "xizhao.db")
EXE = os.path.join(ROOT, "XizhaoC.exe")
BASE = "http://127.0.0.1:8766"
CDP = "http://127.0.0.1:9223"
TS = str(int(time.time()))

CASE_LLM = "case_pres_llm_" + TS
CASE_URG = "case_pres_urg_" + TS
CASE_SCAN = "case_pres_scan_" + TS
CASE_THR = "case_pres_thr_" + TS
CASE_T30 = "case_pres_t30_" + TS
CASE_T30U = "case_pres_t30u_" + TS

DEV_LLM = "dev_pres_llm_" + TS
DEV_FB = "dev_pres_fb_" + TS
DEV_SCAN = "dev_pres_scan_" + TS
DEV_T30 = "dev_pres_t30_" + TS

ALL_CASES = [CASE_LLM, CASE_URG, CASE_SCAN, CASE_THR, CASE_T30, CASE_T30U]
ALL_DEVS = [DEV_LLM, DEV_FB, DEV_SCAN, DEV_T30]

TOKEN = ""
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
    con = sqlite3.connect(DB, timeout=15)
    con.row_factory = sqlite3.Row
    return con


def db_exec_retry(fn, tries=20):
    last = None
    for _ in range(tries):
        try:
            con = db()
            try:
                fn(con)
                con.commit()
            finally:
                con.close()
            return
        except Exception as e:
            last = e
            time.sleep(0.3)
    raise last


def now_local(delta_sec=0):
    return (datetime.datetime.now() + datetime.timedelta(seconds=delta_sec)).strftime("%Y-%m-%d %H:%M:%S")


def http(method, path, body=None, token=True, timeout=60):
    h = {"Content-Type": "application/json"}
    if token:
        h["X-Sync-Token"] = TOKEN
    data = json.dumps(body, ensure_ascii=False).encode("utf-8") if body is not None else None
    r = urllib.request.Request(BASE + path, data=data, headers=h, method=method)
    try:
        with urllib.request.urlopen(r, timeout=timeout) as resp:
            b = resp.read()
            try:
                return resp.status, json.loads(b.decode("utf-8")) if b else {}
            except Exception:
                return resp.status, {}
    except urllib.error.HTTPError as e:
        b = e.read()
        try:
            return e.code, json.loads(b.decode("utf-8"))
        except Exception:
            return e.code, {}


def wait_until(fn, timeout=30, interval=0.4, desc=""):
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


def insert_case(con, cid, title, status="INVESTIGATING"):
    now = now_local()
    con.execute(
        "INSERT INTO cases(id,case_no,type,title,status,severity,org_id,owner,summary,occurred_at,created_at) "
        "VALUES(?,?,?,?,?,?,?,?,?,?,?)",
        (cid, "PUSH-" + cid[-8:], "THEFT", title, status, "MEDIUM", "test", "admin", "presence push test", now, now))


def insert_deadline(con, cid, due_delta_sec, node="测试期限节点"):
    did = "dl_" + cid + "_" + str(int(time.time() * 1000) % 100000)
    con.execute(
        "INSERT INTO deadlines(id,case_id,measure_id,node_type,due_at,status,legal_basis) VALUES(?,?,?,?,?,?,?)",
        (did, cid, "", node, now_local(due_delta_sec), "PENDING", "测试法条"))
    return did


def insert_evidence(con, cid, nohash=True, status="DISCOVERED"):
    eid = "ev_" + cid + "_" + str(int(time.time() * 1000) % 100000)
    con.execute(
        "INSERT INTO evidence(id,case_id,code,type,status,source,hash,description,collected_at) VALUES(?,?,?,?,?,?,?,?,?)",
        (eid, cid, "EV-" + eid[-8:], "物证", status, "test", "" if nohash else ("a" * 64), "测试证据", now_local()))
    return eid


def launch(no_llm=False):
    env = dict(os.environ)
    env["XIZHAO_DEBUG"] = "1"
    env["XIZHAO_ORCH_POLL_MS"] = "600000"
    env["XIZHAO_PATROL_INTERVAL_MS"] = "600000"
    if no_llm:
        env["XIZHAO_PUSH_NO_LLM"] = "1"
    else:
        env.pop("XIZHAO_PUSH_NO_LLM", None)
    proc = subprocess.Popen([EXE], cwd=ROOT, env=env)
    wait_until(lambda: urllib.request.urlopen(BASE + "/ping", timeout=2).status == 200, 40, 0.5, "ping")
    return proc


def stop(proc):
    if proc is None:
        return
    try:
        subprocess.run(["taskkill", "/F", "/PID", str(proc.pid)],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)
    except Exception:
        pass
    time.sleep(1.0)


def load_token():
    global TOKEN
    con = db()
    row = con.execute("SELECT v FROM app_settings WHERE k='sync_token'").fetchone()
    con.close()
    TOKEN = row[0] if row else ""
    return TOKEN


def wait_log(dev, pred, timeout=40):
    def f():
        con = db()
        try:
            rows = con.execute(
                "SELECT id,mode,should_push,confidence,reason,created_at FROM push_engine_log "
                "WHERE device_id=? ORDER BY rowid", (dev,)).fetchall()
            for r in rows:
                d = dict(r)
                if pred(d):
                    return d
            return None
        finally:
            con.close()
    return wait_until(f, timeout, 0.5, "push_engine_log dev=%s" % dev)


def push_rows(dev, case_id=None):
    con = db()
    try:
        if case_id:
            rows = con.execute("SELECT * FROM device_pushes WHERE device_id=? AND case_id=? ORDER BY rowid",
                               (dev, case_id)).fetchall()
        else:
            rows = con.execute("SELECT * FROM device_pushes WHERE device_id=? ORDER BY rowid", (dev,)).fetchall()
        return [dict(x) for x in rows]
    finally:
        con.close()


def cleanup():
    def fn(con):
        for d in ALL_DEVS:
            con.execute("DELETE FROM device_pushes WHERE device_id=?", (d,))
            con.execute("DELETE FROM device_push_state WHERE device_id=?", (d,))
            con.execute("DELETE FROM device_presence WHERE device_id=?", (d,))
            con.execute("DELETE FROM push_engine_log WHERE device_id=?", (d,))
        for c in ALL_CASES:
            con.execute("DELETE FROM deadlines WHERE case_id=?", (c,))
            con.execute("DELETE FROM evidence WHERE case_id=?", (c,))
            con.execute("DELETE FROM cases WHERE id=?", (c,))
        for d in ALL_DEVS:
            con.execute("DELETE FROM event_stream WHERE payload LIKE ?", ("%" + d + "%",))
        for c in ALL_CASES:
            con.execute("DELETE FROM event_stream WHERE payload LIKE ?", ("%" + c + "%",))
    try:
        db_exec_retry(fn)
        print("cleanup done (audit rows kept)")
    except Exception as e:
        print("cleanup error:", e)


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


def phase_llm():
    print("== phase 1: real LLM evaluation ==")
    con = db()
    has_key = con.execute("SELECT v FROM app_settings WHERE k='ds_key' AND COALESCE(v,'')<>''").fetchone() is not None
    insert_case(con, CASE_LLM, "真实LLM主动研判测试案件")
    dl = insert_deadline(con, CASE_LLM, 3600, "拘留期限届满")
    ev = insert_evidence(con, CASE_LLM, nohash=True)
    con.commit()
    con.close()
    if not has_key:
        print("[SKIP] ds_key 未配置，跳过真实 LLM 阶段")
        return
    proc = None
    try:
        proc = launch(no_llm=False)
        load_token()
        st, r = http("POST", "/presence/update", {
            "device_id": DEV_LLM, "device_name": "闻简真机", "app": "wenjian",
            "page": "case", "activity": "viewing_case", "case_id": CASE_LLM,
            "evidence_ref": ev, "detail": {"tab": "evidence", "evidence_id": ev},
        })
        check(st == 200 and r.get("ok") is True and bool(r.get("server_time")),
              "LLM phase POST /presence/update", "%s %s" % (st, r))
        log = wait_log(DEV_LLM, lambda d: d["mode"] == "llm", timeout=90)
        check(log is not None and log["mode"] == "llm", "LLM evaluation log recorded",
              "mode=%s should=%s conf=%s" % (log.get("mode"), log.get("should_push"), log.get("confidence")))
        rows = push_rows(DEV_LLM, CASE_LLM)
        if log and int(log["should_push"]) == 1:
            check(len(rows) == 1, "LLM produced one push row", "n=%d" % len(rows))
            if rows:
                p = rows[0]
                check(p["mode"] == "llm" and p["status"] == "pending", "push mode=llm status=pending",
                      "%s/%s" % (p["mode"], p["status"]))
                check(bool(p["title"]) and bool(p["body"]) and p["kind"] in ("info", "hint", "action", "file", "record"),
                      "push title/body/kind valid", "%s|%s" % (p["kind"], p["title"]))
                check(1 <= int(p["priority"]) <= 5, "push priority 1-5", str(p["priority"]))
                refs = json.loads(p["ref_json"] or "[]")
                check(isinstance(refs, list) and len(refs) >= 1, "LLM refs parsed", str(len(refs)))
                # refs 必须真实存在于 DB 对应表
                con = db()
                table_map = {"case": "cases", "evidence": "evidence", "deadline": "deadlines",
                             "document": "documents", "meeting": "meetings", "annotation": "scene_annotations",
                             "capture": "mobile_captures", "proposal": "agent_proposals",
                             "kg_conflict": "kg_conflicts"}
                all_valid = True
                ref_ids = []
                for rf in refs:
                    t = rf.get("type", "")
                    rid = rf.get("id", "")
                    ref_ids.append(rid)
                    tbl = table_map.get(t)
                    if not tbl:
                        all_valid = False
                        continue
                    row = con.execute("SELECT 1 FROM %s WHERE id=? LIMIT 1" % tbl, (rid,)).fetchone()
                    if not row:
                        all_valid = False
                con.close()
                check(all_valid, "LLM refs all exist in DB", json.dumps(refs, ensure_ascii=False)[:200])
                cmds = json.loads(p["suggested_commands_json"] or "[]")
                con = db()
                tool_ids = set()
                st2, cap = http("GET", "/capabilities")
                if st2 == 200 and isinstance(cap, dict):
                    for c in cap.get("commands", []):
                        if isinstance(c, dict) and c.get("id"):
                            tool_ids.add(c["id"])
                con.close()
                cmds_ok = isinstance(cmds, list) and all(isinstance(c, dict) and c.get("commandId") in tool_ids for c in cmds)
                check(cmds_ok, "LLM suggested_commands commandId whitelist valid", json.dumps(cmds, ensure_ascii=False)[:160])
                body = p["body"] or ""
                check(("测试案件" in body) or (dl in body) or (ev in body) or (CASE_LLM in body),
                      "LLM body related to real snapshot", body[:120])
                # 拉取与确认
                stp, rp = http("GET", "/presence/push?device_id=" + DEV_LLM)
                check(stp == 200 and rp.get("ok") and any(x.get("id") == p["id"] for x in rp.get("pushes", [])),
                      "LLM push pulled via /presence/push", "count=%s" % len(rp.get("pushes", [])))
                pulled = next((x for x in rp.get("pushes", []) if x.get("id") == p["id"]), {})
                check(pulled.get("status") == "delivered" and bool(pulled.get("delivered_at")),
                      "pull marks pending->delivered", "%s %s" % (pulled.get("status"), pulled.get("delivered_at")))
                check(isinstance(pulled.get("ref"), dict) and pulled.get("ref", {}).get("id") in ref_ids,
                      "pull ref object parsed", str(pulled.get("ref"))[:100])
                sta, ra = http("POST", "/presence/push/ack",
                               {"device_id": DEV_LLM, "ids": [p["id"]], "action": "read"})
                check(sta == 200 and ra.get("ok") and ra.get("updated") == 1, "ack read updates 1", str(ra))
                con = db()
                pst = con.execute("SELECT status,read_at FROM device_pushes WHERE id=?", (p["id"],)).fetchone()
                con.close()
                check(pst and pst["status"] == "read" and bool(pst["read_at"]), "db status=read read_at set")
        else:
            print("  note: LLM decided not to push; log=%s" % log)
            check(log is not None, "LLM valid decision recorded (no push)", str(log))
    finally:
        stop(proc)


def phase_fallback():
    print("== phase 2: fallback + governance ==")
    con = db()
    insert_case(con, CASE_URG, "紧急期限案件")
    dl_urg = insert_deadline(con, CASE_URG, 3600, "传唤期限届满")
    insert_case(con, CASE_SCAN, "扫描中缺哈希案件")
    ev_scan = insert_evidence(con, CASE_SCAN, nohash=True)
    insert_case(con, CASE_THR, "节流测试案件")
    ev_thr = insert_evidence(con, CASE_THR, nohash=True)
    insert_case(con, CASE_T30, "三十分钟节流案件")
    ev_t30 = insert_evidence(con, CASE_T30, nohash=True)
    insert_case(con, CASE_T30U, "三十分钟突破案件")
    dl_t30u = insert_deadline(con, CASE_T30U, 3600, "拘留期限届满")
    con.commit()
    con.close()

    proc = None
    try:
        proc = launch(no_llm=True)
        load_token()

        # auth 检查
        st, r = http("POST", "/presence/update", {"device_id": DEV_FB}, token=False)
        check(st == 401, "presence/update without token -> 401", str(st))
        st, r = http("POST", "/presence/update", {})
        check(st == 400 and r.get("ok") is False, "presence/update missing device_id -> 400", "%s %s" % (st, r.get("message")))

        # --- A: 紧急（<=2h 期限）+ 活跃 scanning_3d 仍立即投递（priority 4 突破延后） ---
        st, r = http("POST", "/presence/update", {
            "device_id": DEV_FB, "device_name": "闻简现场机", "app": "wenjian",
            "page": "case", "activity": "scanning_3d", "case_id": CASE_URG,
            "case_title": "紧急期限案件", "detail": {"tab": "deadline", "id": dl_urg},
        })
        check(st == 200 and r.get("ok") is True, "fallback update ok", str(r))
        log = wait_log(DEV_FB, lambda d: d["mode"] == "fallback" and int(d["should_push"]) == 1, timeout=25)
        check(log is not None and log["mode"] == "fallback", "fallback push decision logged", str(log.get("reason", ""))[:120])
        rows = push_rows(DEV_FB, CASE_URG)
        check(len(rows) == 1, "fallback push row created", "n=%d" % len(rows))
        if rows:
            p = rows[0]
            check(p["mode"] == "fallback" and int(p["priority"]) == 4 and p["kind"] == "hint",
                  "fallback mode/priority=4/kind=hint", "%s p%s %s" % (p["mode"], p["priority"], p["kind"]))
            check("离线规则" in (p["body"] or "") and "离线规则" in (p["reasoning"] or ""),
                  "fallback body/reasoning marked offline rules")
            refs = json.loads(p["ref_json"] or "[]")
            check(any(rf.get("type") == "deadline" and rf.get("id") == dl_urg for rf in refs) and
                  any(rf.get("type") == "case" and rf.get("id") == CASE_URG for rf in refs),
                  "fallback refs real (deadline+case)", json.dumps(refs, ensure_ascii=False))
            check(p["deliver_after"] <= p["created_at"] or p["deliver_after"] == p["created_at"],
                  "priority>=4 not deferred even when scanning_3d",
                  "deliver=%s created=%s" % (p["deliver_after"], p["created_at"]))
            # 拉取立即返回
            stp, rp = http("GET", "/presence/push?device_id=" + DEV_FB)
            ids = [x.get("id") for x in rp.get("pushes", [])]
            check(stp == 200 and p["id"] in ids, "urgent priority>=4 pull immediate", str(ids))
            # 增量 since=id 再拉为空
            stp2, rp2 = http("GET", "/presence/push?device_id=%s&since=%s" % (DEV_FB, p["id"]))
            check(stp2 == 200 and len(rp2.get("pushes", [])) == 0, "pull since=id increment empty",
                  "count=%s" % len(rp2.get("pushes", [])))
            urg_id = p["id"]

        # --- B: dedupe 6h（同设备同案件同原因不重复） ---
        before_n = len(push_rows(DEV_FB, CASE_URG))
        st, r = http("POST", "/presence/update", {
            "device_id": DEV_FB, "device_name": "闻简现场机", "app": "wenjian",
            "page": "case_detail", "activity": "scanning_3d", "case_id": CASE_URG,
            "case_title": "紧急期限案件", "detail": {"tab": "deadline", "id": dl_urg},
        })
        check(st == 200 and r.get("ok"), "re-update triggers re-evaluation", str(st))
        logd = wait_log(DEV_FB, lambda d: "dedupe_6h" in (d["reason"] or ""), timeout=20)
        check(logd is not None, "dedupe_6h applied", str(logd.get("reason"))[:80] if logd else "")
        after_n = len(push_rows(DEV_FB, CASE_URG))
        check(after_n == before_n, "dedupe no duplicate push row", "before=%d after=%d" % (before_n, after_n))

        # --- C: 60 秒节流（普通 priority<4 被拦，priority>=4 可突破） ---
        st, r = http("POST", "/presence/update", {
            "device_id": DEV_FB, "device_name": "闻简现场机", "app": "wenjian",
            "page": "case", "activity": "viewing_case", "case_id": CASE_THR,
            "case_title": "节流测试案件",
        })
        check(st == 200, "throttle update ok", str(st))
        logt = wait_log(DEV_FB, lambda d: "throttle_60s" in (d["reason"] or ""), timeout=20)
        check(logt is not None, "throttle_60s applied", str(logt.get("reason"))[:80] if logt else "")
        check(len(push_rows(DEV_FB, CASE_THR)) == 0, "throttled push not inserted")

        # --- D: scanning_3d + priority<4 -> deliver_after 延后 120s，/presence/push 暂不返回 ---
        st, r = http("POST", "/presence/update", {
            "device_id": DEV_SCAN, "device_name": "扫描终端", "app": "wenjian",
            "page": "scan", "activity": "scanning_3d", "case_id": CASE_SCAN,
        })
        check(st == 200, "scan deferral update ok", str(st))
        log_s = wait_log(DEV_SCAN, lambda d: d["mode"] == "fallback" and int(d["should_push"]) == 1, timeout=20)
        check(log_s is not None, "scan device fallback candidate logged")
        rows_s = push_rows(DEV_SCAN, CASE_SCAN)
        check(len(rows_s) == 1, "scan fallback row created", "n=%d" % len(rows_s))
        if rows_s:
            ps = rows_s[0]
            check(int(ps["priority"]) < 4, "scan candidate priority<4", str(ps["priority"]))
            check(ps["deliver_after"] > ps["created_at"], "priority<4 deferred 120s during scanning_3d",
                  "deliver=%s created=%s" % (ps["deliver_after"], ps["created_at"]))
            stp, rp = http("GET", "/presence/push?device_id=" + DEV_SCAN)
            check(stp == 200 and len(rp.get("pushes", [])) == 0, "deferred push not returned yet",
                  "count=%s" % len(rp.get("pushes", [])))
            # deliver_after 约 +120s
            try:
                t_del = datetime.datetime.strptime(ps["deliver_after"], "%Y-%m-%d %H:%M:%S")
                t_cre = datetime.datetime.strptime(ps["created_at"], "%Y-%m-%d %H:%M:%S")
                delta = (t_del - t_cre).total_seconds()
                check(100 <= delta <= 125, "deferred delta ~120s", "delta=%ds" % delta)
            except Exception as e:
                check(False, "deferred delta parse", str(e))

        # --- E: 30 分钟 6 条节流（预置 6 条较旧自动推送）+ priority>=4 突破 ---
        def seed_t30(con):
            for i in range(6):
                t = now_local(-180 - i * 5)
                con.execute(
                    "INSERT INTO device_pushes(id,device_id,case_id,kind,title,body,ref_json,suggested_commands_json,"
                    "priority,mode,reasoning,dedupe_key,status,deliver_after,created_at,delivered_at,read_at) "
                    "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                    ("push_seed_%s_%d" % (TS, i), DEV_T30, "", "hint", "历史推送%d" % i, "历史", "[]", "[]",
                     2, "fallback", "seed", "seed%s%d" % (TS, i), "read", t, t, t, t))
        db_exec_retry(seed_t30)
        st, r = http("POST", "/presence/update", {
            "device_id": DEV_T30, "device_name": "节流终端", "app": "wenjian",
            "page": "case", "activity": "viewing_case", "case_id": CASE_T30,
        })
        check(st == 200, "t30 update ok", str(st))
        log30 = wait_log(DEV_T30, lambda d: "throttle_30min" in (d["reason"] or ""), timeout=20)
        check(log30 is not None, "throttle_30min applied", str(log30.get("reason"))[:80] if log30 else "")
        check(len(push_rows(DEV_T30, CASE_T30)) == 0, "30min throttled push not inserted")
        # priority>=4 突破节流
        st, r = http("POST", "/presence/update", {
            "device_id": DEV_T30, "device_name": "节流终端", "app": "wenjian",
            "page": "case", "activity": "viewing_case", "case_id": CASE_T30U,
        })
        check(st == 200, "t30 urgent update ok", str(st))
        wait_until(lambda: len(push_rows(DEV_T30, CASE_T30U)) == 1, 20, 0.5, "urgent bypass throttle")
        rows_u = push_rows(DEV_T30, CASE_T30U)
        check(len(rows_u) == 1 and int(rows_u[0]["priority"]) == 4, "priority>=4 bypasses 30min throttle",
              "n=%d p=%s" % (len(rows_u), rows_u[0]["priority"] if rows_u else ""))

        # --- F: ack dismissed + 设备归属校验 ---
        if rows_u:
            uid = rows_u[0]["id"]
            st, r = http("POST", "/presence/push/ack", {"device_id": "other_dev", "ids": [uid], "action": "dismissed"})
            check(st == 200 and r.get("updated") == 0, "ack device ownership rejects other device", str(r))
            st, r = http("POST", "/presence/push/ack", {"device_id": DEV_T30, "ids": [uid], "action": "dismissed"})
            check(st == 200 and r.get("ok") and r.get("updated") == 1, "ack dismissed updates 1", str(r))
            con = db()
            pst = con.execute("SELECT status FROM device_pushes WHERE id=?", (uid,)).fetchone()
            con.close()
            check(pst and pst["status"] == "dismissed", "db status dismissed")
            st, r = http("POST", "/presence/push/ack", {"device_id": DEV_T30, "ids": [uid], "action": "bogus"})
            check(st == 400 and r.get("ok") is False, "ack invalid action -> 400", str(st))

        # --- G: 手动推送 push.send 校验与列表 ---
        st, r = http("POST", "/push/send", {"device_id": "", "title": "x"})
        check(st == 400 and r.get("ok") is False, "push.send missing device_id -> 400", str(r.get("message")))
        st, r = http("POST", "/push/send", {"device_id": DEV_FB, "title": ""})
        check(st == 400 and r.get("ok") is False, "push.send missing title -> 400", str(r.get("message")))
        st, r = http("POST", "/push/send", {"device_id": DEV_FB, "title": "t", "kind": "bogus"})
        check(st == 400 and r.get("ok") is False, "push.send invalid kind -> 400", str(r.get("message")))
        st, r = http("POST", "/push/send", {"device_id": DEV_FB, "title": "t", "priority": 9})
        check(st == 400 and r.get("ok") is False, "push.send priority out of range -> 400", str(r.get("message")))
        st, r = http("POST", "/push/send", {
            "device_id": DEV_FB, "title": "请补拍现场方位照", "body": "现场方位照片缺失，请补拍。",
            "kind": "action", "priority": 3, "case_id": CASE_URG,
            "ref": {"type": "case", "id": CASE_URG, "label": "紧急期限案件"},
        })
        check(st == 200 and r.get("ok") is True and r.get("id", "").startswith("push_")
              and r.get("message") == "已加入推送队列", "push.send manual ok", str(r))
        manual_id = r.get("id", "")
        con = db()
        mr = con.execute("SELECT * FROM device_pushes WHERE id=?", (manual_id,)).fetchone()
        con.close()
        check(mr is not None and mr["mode"] == "manual" and mr["status"] == "pending"
              and mr["dedupe_key"].startswith("manual:"), "manual push row mode/dedupe_key")
        stl, rl = http("GET", "/presence/pushes?device_id=%s&case_id=%s" % (DEV_FB, CASE_URG))
        check(stl == 200 and rl.get("ok") and any(x.get("id") == manual_id for x in rl.get("pushes", [])),
              "GET /presence/pushes lists manual push", "count=%s" % len(rl.get("pushes", [])))
        # pull 手动推送并 ack read
        stp, rp = http("GET", "/presence/push?device_id=" + DEV_FB)
        mp = next((x for x in rp.get("pushes", []) if x.get("id") == manual_id), None)
        check(mp is not None and mp.get("status") == "delivered", "manual push pull delivered", str(mp and mp.get("status")))
        check(mp is not None and isinstance(mp.get("ref"), dict) and mp["ref"].get("id") == CASE_URG,
              "manual push ref object parsed")
        sta, ra = http("POST", "/presence/push/ack", {"device_id": DEV_FB, "ids": [manual_id], "action": "read"})
        check(sta == 200 and ra.get("ok") and ra.get("updated") == 1, "manual push ack read", str(ra))

        # --- H: 离线判定（30s 无心跳） ---
        def make_offline(con):
            con.execute("UPDATE device_presence SET last_seen_at=? WHERE device_id=?", (now_local(-120), DEV_FB))
        db_exec_retry(make_offline)
        std, rd = http("GET", "/devices/presence")
        check(std == 200 and rd.get("ok") and bool(rd.get("server_time")), "GET /devices/presence ok")
        devmap = {d["device_id"]: d for d in rd.get("devices", [])}
        check(DEV_FB in devmap and devmap[DEV_FB].get("online") is False,
              "stale device online=false (30s)", str(devmap.get(DEV_FB, {}).get("online")))
        check(DEV_T30 in devmap and devmap[DEV_T30].get("online") is True, "fresh device online=true",
              str(devmap.get(DEV_T30, {}).get("online")))
        if DEV_FB in devmap:
            d = devmap[DEV_FB]
            check(all(k in d for k in ("device_id", "device_name", "app", "page", "activity", "case_id",
                                       "case_title", "meeting_id", "evidence_ref", "detail", "online",
                                       "last_seen_at", "session_id", "updated_at")),
                  "device fields contract complete", ",".join(sorted(d.keys())))
            check(isinstance(d.get("detail"), dict), "device detail parsed object")

        # --- I: 审计/事件/日志 ---
        con = db()
        au = con.execute("SELECT COUNT(*) FROM audit_events WHERE action IN ('PRESENCE_PUSH','PUSH_SENT') "
                         "AND detail LIKE ?", ("%" + DEV_FB + "%",)).fetchone()[0]
        evn = con.execute("SELECT COUNT(*) FROM event_stream WHERE type='PRESENCE_PUSH' AND payload LIKE ?",
                          ("%" + DEV_FB + "%",)).fetchone()[0]
        lgn = con.execute("SELECT COUNT(*) FROM push_engine_log WHERE device_id=?", (DEV_FB,)).fetchone()[0]
        con.close()
        check(au > 0, "audit PRESENCE_PUSH/PUSH_SENT recorded", "n=%d" % au)
        check(evn > 0, "event_stream PRESENCE_PUSH emitted", "n=%d" % evn)
        check(lgn > 0, "push_engine_log recorded", "n=%d" % lgn)

        # --- J: CDP WebView bridge actions ---
        try:
            import websocket
            def cdp_targets():
                with urllib.request.urlopen(CDP + "/json", timeout=5) as rr:
                    return json.load(rr)
            tgt = wait_until(lambda: next((t for t in cdp_targets() if t.get("type") == "page"), None),
                             25, 0.5, "cdp page")
            ws = websocket.create_connection(tgt["webSocketDebuggerUrl"], timeout=20)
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
            wait_until(lambda: cdp_eval(c, "typeof bridge !== 'undefined' && typeof bridge.call === 'function'"),
                       15, 0.4, "bridge ready")
            lg = cdp_eval(c, "(async()=>await bridge.call('login','admin','Admin@123456'))()")
            print("  bridge login:", lg)
            pl = cdp_action(c, "presence.list", {})
            check(pl.get("ok") and isinstance(pl.get("devices"), list) and bool(pl.get("server_time")) and
                  any(x.get("device_id") == DEV_T30 for x in pl.get("devices", [])),
                  "action presence.list via CDP", "n=%s" % len(pl.get("devices", [])))
            pu = cdp_action(c, "push.list", {"limit": 100})
            check(pu.get("ok") and isinstance(pu.get("pushes"), list) and
                  any(x.get("id") == manual_id for x in pu.get("pushes", [])),
                  "action push.list via CDP", "n=%s" % len(pu.get("pushes", [])))
            ps = cdp_action(c, "push.send", {"device_id": DEV_T30, "title": "桥接动作手动推送",
                                             "body": "CDP action push.send", "kind": "hint", "priority": 2,
                                             "case_id": CASE_URG})
            check(ps.get("ok") and str(ps.get("id", "")).startswith("push_"),
                  "action push.send via CDP", str(ps)[:120])
            aid = ps.get("id", "")
            if aid:
                pa = cdp_action(c, "push.ack", {"ids": [aid], "action": "read"})
                check(pa.get("ok") and pa.get("updated", 0) >= 1, "action push.ack via CDP", str(pa)[:120])
                con = db()
                stt = con.execute("SELECT status FROM device_pushes WHERE id=?", (aid,)).fetchone()
                con.close()
                check(stt is not None and stt["status"] == "read", "CDP push.ack persisted read")
            ws.close()
        except Exception as e:
            check(False, "CDP bridge actions", repr(e)[:200])
    finally:
        stop(proc)


def main():
    proc = None
    try:
        # 清理陈旧同名测试数据
        cleanup()
        phase_llm()
        phase_fallback()
        print("PASS %d, FAIL %d" % (_pass, _fail))
        return 0 if _fail == 0 else 1
    finally:
        stop(proc)
        cleanup()


if __name__ == "__main__":
    sys.exit(main())
