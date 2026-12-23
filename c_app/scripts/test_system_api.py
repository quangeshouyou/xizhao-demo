#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""第 18-21 轮桌面端系统能力真实验证（XizhaoC.exe + 真实 HTTP + SQLite + CDP 动作桥）。

覆盖：
  - 令牌 / OriginGuard 防护
  - GET /system/info、/system/health、/system/backups（真实检查）
  - POST /linkage/analyze、/linkage/summary（真实组装 DB 数据；临时插入两案共享人员与资金流水后验证并清理）
  - POST /system/backup（Online Backup）→ 校验文件 SHA256/integrity/审计
  - POST /system/restore：confirm:false 拒绝、越界路径拒绝、真实恢复到自建备份（插入标记行后恢复，验证标记消失、行数一致、审计链完整）
  - Agent 行动账本：提案批准 → checkpoint 记录 → agent.rollback 回滚状态；不可回滚工具标记 unsupported
  - CDP WebView bridge actions：system.info / system.health / system.backups / linkage.analyze / linkage.summary / agent.checkpoints
"""
import datetime
import hashlib
import json
import os
import sqlite3
import subprocess
import sys
import time
import urllib.error
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DB = os.path.join(ROOT, "data", "xizhao.db")
EXPORTS = os.path.join(ROOT, "data", "exports")
EXE = os.path.join(ROOT, "XizhaoC.exe")
BASE = "http://127.0.0.1:8766"
CDP = "http://127.0.0.1:9223"
TS = str(int(time.time()))
TOKEN = ""
_pass = 0
_fail = 0

CASE1 = "case_sys_link_%s_1" % TS
CASE2 = "case_sys_link_%s_2" % TS
PERSON_SHARED = "person_sys_link_%s" % TS
PERSON_ONLY = "person_sys_link_%s_only" % TS
TX_ID1 = "tx_sys_link_%s_1" % TS
TX_ID2 = "tx_sys_link_%s_2" % TS
CASE_AGENT = "case_sys_roll_%s" % TS
PROP_ID1 = "prop_sys_roll_%s_1" % TS
PROP_ID2 = "prop_sys_roll_%s_2" % TS
PERSON_AGENT = "回滚测试人员_%s" % TS
CASE_MARKER = "case_sys_marker_%s" % TS


def check(cond, name, detail=""):
    global _pass, _fail
    if cond:
        _pass += 1
        print("[PASS] %s %s" % (name, detail))
    else:
        _fail += 1
        print("[FAIL] %s %s" % (name, detail))


def db():
    con = sqlite3.connect(DB, timeout=20)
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


def now_local():
    return datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S")


def http(method, path, body=None, token=True, headers=None, timeout=60):
    h = {"Content-Type": "application/json"}
    if token:
        h["X-Sync-Token"] = TOKEN
    if headers:
        h.update(headers)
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


def wait_until(fn, timeout=40, interval=0.4, desc=""):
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


def load_token():
    global TOKEN
    con = db()
    row = con.execute("SELECT v FROM app_settings WHERE k='sync_token'").fetchone()
    con.close()
    TOKEN = row[0] if row else ""


def stop(proc):
    if proc is None:
        return
    try:
        subprocess.run(["taskkill", "/F", "/PID", str(proc.pid)],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)
    except Exception:
        pass
    time.sleep(1.0)


def launch():
    env = dict(os.environ)
    env["XIZHAO_DEBUG"] = "1"
    env["XIZHAO_ORCH_POLL_MS"] = "600000"
    env["XIZHAO_PATROL_INTERVAL_MS"] = "600000"
    env["XIZHAO_PUSH_NO_LLM"] = "1"
    proc = subprocess.Popen([EXE], cwd=ROOT, env=env)
    wait_until(lambda: urllib.request.urlopen(BASE + "/ping", timeout=2).status == 200, 40, 0.5, "ping")
    return proc


def cleanup_rows():
    def fn(con):
        tabs = {r[0] for r in con.execute("SELECT name FROM sqlite_master WHERE type='table'")}
        for cid in (CASE1, CASE2, CASE_AGENT, CASE_MARKER):
            if "finance_transactions" in tabs:
                con.execute("DELETE FROM finance_transactions WHERE case_id=?", (cid,))
            if "case_persons" in tabs:
                con.execute("DELETE FROM case_persons WHERE case_id=?", (cid,))
            if "case_events" in tabs:
                con.execute("DELETE FROM case_events WHERE case_id=?", (cid,))
            if "agent_proposals" in tabs:
                con.execute("DELETE FROM agent_proposals WHERE case_id=?", (cid,))
            if "cases" in tabs:
                con.execute("DELETE FROM cases WHERE id=?", (cid,))
        if "finance_transactions" in tabs:
            con.execute("DELETE FROM finance_transactions WHERE id IN (?,?)", (TX_ID1, TX_ID2))
        if "case_persons" in tabs:
            con.execute("DELETE FROM case_persons WHERE person_id IN (?,?)", (PERSON_SHARED, PERSON_ONLY))
        if "agent_checkpoints" in tabs:
            con.execute("DELETE FROM agent_checkpoints WHERE run_id IN (?,?)", (PROP_ID1, PROP_ID2))
        if "agent_proposals" in tabs:
            con.execute("DELETE FROM agent_proposals WHERE id IN (?,?)", (PROP_ID1, PROP_ID2))
        if "persons" in tabs:
            con.execute("DELETE FROM persons WHERE id IN (?,?) OR name=?", (PERSON_SHARED, PERSON_ONLY, PERSON_AGENT))
    try:
        db_exec_retry(fn)
    except Exception as e:
        print("pre-cleanup error:", e)


def audit_verify_db(path=None):
    """与 db.c AuditVerify 相同算法，返回 (ok, broken_seq, count)。"""
    con = sqlite3.connect(path or DB, timeout=20)
    try:
        rows = con.execute("SELECT seq,actor,action,resource,resource_id,at,prev_hash,hash,detail "
                           "FROM audit_events ORDER BY seq").fetchall()
    finally:
        con.close()
    prev = "GENESIS"
    for (seq, actor, action, res, rid, at, ph, h, detail) in rows:
        canon = "%s|%d|%s|%s|%s|%s|%s|%s" % (
            prev, int(seq), actor or "", action or "", res or "", rid or "", at or "", detail or "")
        calc = hashlib.sha256(canon.encode("utf-8")).hexdigest()
        if (not ph) or (not h) or ph.lower() != prev.lower() or h.lower() != calc:
            return False, int(seq), len(rows)
        prev = h
    return True, 0, len(rows)


def audit_tail_append_ok(action_name):
    con = db()
    try:
        rows = con.execute("SELECT seq,actor,action,resource,resource_id,at,prev_hash,hash,detail "
                           "FROM audit_events ORDER BY seq DESC LIMIT 2").fetchall()
    finally:
        con.close()
    if len(rows) < 2:
        return False, "too few audit rows"
    cur = rows[0]
    prv = rows[1]
    if cur["action"] != action_name:
        return False, "last action=%s" % cur["action"]
    if (cur["prev_hash"] or "").lower() != (prv["hash"] or "").lower():
        return False, "prev_hash mismatch"
    canon = "%s|%d|%s|%s|%s|%s|%s|%s" % (
        prv["hash"] or "", int(cur["seq"]), cur["actor"] or "", cur["action"] or "",
        cur["resource"] or "", cur["resource_id"] or "", cur["at"] or "", cur["detail"] or "")
    calc = hashlib.sha256(canon.encode("utf-8")).hexdigest()
    if calc.lower() != (cur["hash"] or "").lower():
        return False, "hash mismatch"
    return True, "seq=%d" % cur["seq"]


def insert_linkage_fixture():
    now = now_local()
    def fn(con):
        for cid, no, ttl, typ in (
            (CASE1, "LNK-%s-1" % TS, "串并案测试案件甲", "THEFT"),
            (CASE2, "LNK-%s-2" % TS, "串并案测试案件乙", "FRAUD"),
        ):
            con.execute(
                "INSERT INTO cases(id,case_no,type,title,status,severity,org_id,owner,summary,occurred_at,created_at) "
                "VALUES(?,?,?,?,?,?,?,?,?,?,?)",
                (cid, no, typ, ttl, "INVESTIGATING", "MEDIUM", "test", "admin", "linkage test", now, now))
        con.execute(
            "INSERT INTO persons(id,name,gender,id_no,tags,created_at) VALUES(?,?,?,?,?,?)",
            (PERSON_SHARED, "共享人员", "男", "110101199001011234", "嫌疑人", now))
        con.execute(
            "INSERT INTO persons(id,name,gender,id_no,tags,created_at) VALUES(?,?,?,?,?,?)",
            (PERSON_ONLY, "单案人员", "女", "", "证人", now))
        con.execute("INSERT INTO case_persons(id,case_id,person_id,role) VALUES(?,?,?,?)",
                    ("cp_%s_1" % TS, CASE1, PERSON_SHARED, "嫌疑人"))
        con.execute("INSERT INTO case_persons(id,case_id,person_id,role) VALUES(?,?,?,?)",
                    ("cp_%s_2" % TS, CASE2, PERSON_SHARED, "嫌疑人"))
        con.execute("INSERT INTO case_persons(id,case_id,person_id,role) VALUES(?,?,?,?)",
                    ("cp_%s_3" % TS, CASE1, PERSON_ONLY, "证人"))
        con.execute(
            "INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?)",
            (CASE1, "admin", "串并案测试", "现场活动记录", "2026-01-01 10:00:00", "GENESIS", "h1_" + TS))
        con.execute(
            "INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?)",
            (CASE2, "admin", "串并案测试", "现场活动记录", "2026-01-01 12:00:00", "GENESIS", "h2_" + TS))
        con.execute(
            "INSERT INTO finance_transactions(id,case_id,account_from,account_to,amount,at,source) VALUES(?,?,?,?,?,?,?)",
            (TX_ID1, CASE1, "110101199001011234", "acc_B", "200000", "2026-01-01 10:05:00", "test"))
        con.execute(
            "INSERT INTO finance_transactions(id,case_id,account_from,account_to,amount,at,source) VALUES(?,?,?,?,?,?,?)",
            (TX_ID2, CASE2, "acc_B", "acc_C", "180000", "2026-01-02 11:00:00", "test"))
    db_exec_retry(fn)


def count_rows():
    con = db()
    try:
        out = {}
        for t in ("cases", "persons", "evidence", "documents", "meetings", "ingested_files", "agent_tasks"):
            out[t] = con.execute("SELECT COUNT(*) FROM %s" % t).fetchone()[0]
        out["audit"] = con.execute("SELECT COUNT(*) FROM audit_events").fetchone()[0]
        return out
    finally:
        con.close()


def cdp_action_setup():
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

    def ev(expr):
        r = c.call("Runtime.evaluate", {"expression": expr, "returnByValue": True, "awaitPromise": True})
        if "exceptionDetails" in r:
            return None
        return r.get("result", {}).get("value")

    wait_until(lambda: ev("typeof bridge !== 'undefined' && typeof bridge.call === 'function'"), 15, 0.4, "bridge ready")
    try:
        lg = ev("(async()=>await bridge.call('login','admin','Admin@123456'))()")
        print("  bridge login:", str(lg)[:120])
    except Exception as e:
        print("  bridge login warn:", e)

    def act(name, args):
        expr = ("(async()=>{try{const raw=await bridge.call('action',%s,JSON.stringify(%s));"
                "return typeof raw==='string'?raw:JSON.stringify(raw);}catch(e){return JSON.stringify({ok:false,message:String(e)});}})()"
                % (json.dumps(name), json.dumps(args, ensure_ascii=False)))
        val = ev(expr)
        try:
            return json.loads(val)
        except Exception:
            return {"ok": False, "message": "cdp eval failed: %r" % (val,)}

    return ws, act


def main():
    global _pass, _fail
    proc = None
    try:
        print("== pre-cleanup ==")
        cleanup_rows()

        # 让真实迁移步骤再次执行（重置 user_version=0，验证升级前自动备份与幂等迁移）
        try:
            con = db()
            con.execute("PRAGMA user_version=0")
            con.commit()
            con.close()
        except Exception as e:
            print("reset user_version warn:", e)
        mig_before = [f for f in os.listdir(EXPORTS) if f.lower().startswith("pre_migrate_")] if os.path.isdir(EXPORTS) else []

        print("== launch XizhaoC.exe (XIZHAO_DEBUG=1) ==")
        proc = launch()
        load_token()
        check(bool(TOKEN), "sync_token loaded")

        print("== 1. 防护与 system.info / health / backups ==")
        st, r = http("GET", "/system/info", token=False)
        check(st == 401, "GET /system/info without token -> 401", str(st))
        st, r = http("GET", "/system/info", headers={"Origin": "http://evil.example"})
        check(st == 403, "bad Origin rejected -> 403", "%s %s" % (st, r.get("code")))
        st, info = http("GET", "/system/info")
        check(st == 200 and info.get("ok") is True, "GET /system/info ok", str(st))
        for k in ("app_version", "db_path", "db_size", "db_version", "counts", "services",
                  "data_dir", "disk_free_mb"):
            check(k in info, "system.info has %s" % k, str(info.get(k))[:100])
        check(int(info.get("db_version", 0)) >= 1, "user_version migrated >= 1", str(info.get("db_version")))
        check(int(info.get("db_size", 0)) > 0, "db_size > 0", str(info.get("db_size")))
        check(int(info.get("disk_free_mb", 0)) > 0, "disk_free_mb > 0", str(info.get("disk_free_mb")))
        cnts = info.get("counts", {})
        check(all(k in cnts for k in ("cases", "evidence", "persons", "documents", "meetings",
                                      "ingested_files", "captures", "agent_tasks")),
              "system.info counts keys complete", str(list(cnts.keys())))
        svc = info.get("services", {})
        check(svc.get("agent") == 8766 and svc.get("sync") == 8765 and svc.get("ingest") == 8767,
              "system.info services ports", str(svc))
        check(str(info.get("db_path", "")).lower().endswith("xizhao.db"), "db_path points xizhao.db")
        # 迁移备份已生成（本次 0 -> 1 升级真实产生）
        backups0 = [f for f in os.listdir(EXPORTS) if f.lower().startswith("pre_migrate_")]
        check(len(backups0) > len(mig_before), "pre_migrate backup created by migration",
              "before=%d after=%d %s" % (len(mig_before), len(backups0), backups0[-1:] if backups0 else []))

        st, health = http("GET", "/system/health")
        check(st == 200 and isinstance(health.get("checks"), list) and len(health["checks"]) >= 5,
              "GET /system/health returns checks", "n=%s" % len(health.get("checks", [])))
        cmap = {c.get("name"): c for c in health.get("checks", [])}
        check(cmap.get("database", {}).get("status") == "ok", "health database ok", str(cmap.get("database")))
        exp_ok, exp_broken, exp_n = audit_verify_db()
        ac = cmap.get("audit_chain", {})
        if exp_ok:
            check(ac.get("status") == "ok", "health audit_chain ok (matches direct verify)", str(ac))
        else:
            check(ac.get("status") == "fail" and str(exp_broken) in (ac.get("detail") or ""),
                  "health audit_chain reports real break at seq %d" % exp_broken, str(ac))
        check("llm_config" in cmap, "health llm_config present", str(cmap.get("llm_config")))
        check("ocr_scripts" in cmap and "ocr_tools" in cmap, "health ocr checks present")
        check("plugins_scripts" in cmap, "health plugins/scripts check present", str(cmap.get("plugins_scripts")))
        check(isinstance(health.get("summary"), dict) and health["summary"].get("overall") in ("ok", "warn", "fail"),
              "health summary present", str(health.get("summary")))
        # 不泄露密钥：检查没有 ds_key 明文配置字段
        htxt = json.dumps(health, ensure_ascii=False)
        check("sk-" not in htxt and "ds_key" not in htxt, "health response does not leak secrets")

        st, bks = http("GET", "/system/backups")
        check(st == 200 and bks.get("ok") is True and isinstance(bks.get("backups"), list),
              "GET /system/backups ok", "count=%s" % bks.get("count"))

        print("== 2. 串并案 / 时空 / 资金分析 ==")
        insert_linkage_fixture()
        payload = {"case_ids": [CASE1, CASE2],
                   "config": {"window_minutes": 30, "txn_count_threshold": 5, "txn_amount_threshold": 100000}}
        st, lk = http("POST", "/linkage/analyze", payload)
        check(st == 200 and lk.get("ok") is True, "POST /linkage/analyze ok", str(st))
        check(lk.get("case_count") == 2, "linkage case_count == 2", str(lk.get("case_count")))
        check(lk.get("version") == "linkage-1", "linkage version", str(lk.get("version")))
        ic = lk.get("input_counts", {})
        check(ic.get("cases") == 2 and ic.get("persons", 0) >= 2 and ic.get("events", 0) >= 2
              and ic.get("transactions") == 2 and ic.get("vehicles") == 0 and ic.get("communications") == 0,
              "linkage input_counts assembled from real DB", str(ic))
        links = lk.get("cross_case_links", [])
        shared_hit = [l for l in links if l.get("cross_case") is True and
                      any(n.get("ref_id") == PERSON_SHARED for n in l.get("nodes", []))]
        check(len(shared_hit) >= 1, "cross-case shared person link detected", "n=%d" % len(shared_hit))
        notes = " ".join(lk.get("notes", []))
        check("vehicles 表不存在" in notes and "communications 表不存在" in notes,
              "linkage notes explain missing tables", notes[:120])
        check("persons 表缺少列" in notes, "linkage notes explain missing person columns", notes[:160])
        st, sm = http("POST", "/linkage/summary", payload)
        check(st == 200 and sm.get("ok") is True and isinstance(sm.get("summary"), str) and len(sm["summary"]) > 50,
              "POST /linkage/summary ok", str(len(sm.get("summary", ""))))
        check(isinstance(sm.get("stats"), dict) and sm["stats"].get("cross_case_links", 0) >= 1,
              "linkage summary includes stats", str(sm.get("stats")))
        check(("LNK-%s-1" % TS) in sm.get("summary", ""), "summary references real case_no")
        con = db()
        aud = con.execute("SELECT COUNT(*) FROM audit_events WHERE action='LINKAGE_ANALYZE'").fetchone()[0]
        con.close()
        check(aud >= 1, "audit LINKAGE_ANALYZE recorded", "n=%d" % aud)
        # 清理串并案测试数据（保留审计）
        def clean_link(con):
            for cid in (CASE1, CASE2):
                con.execute("DELETE FROM finance_transactions WHERE case_id=?", (cid,))
                con.execute("DELETE FROM case_persons WHERE case_id=?", (cid,))
                con.execute("DELETE FROM case_events WHERE case_id=?", (cid,))
                con.execute("DELETE FROM cases WHERE id=?", (cid,))
            con.execute("DELETE FROM persons WHERE id IN (?,?)", (PERSON_SHARED, PERSON_ONLY))
        db_exec_retry(clean_link)

        print("== 3. Agent 行动账本 / 回滚 ==")
        def seed_agent(con):
            now = now_local()
            con.execute(
                "INSERT INTO cases(id,case_no,type,title,status,severity,org_id,owner,summary,occurred_at,created_at) "
                "VALUES(?,?,?,?,?,?,?,?,?,?,?)",
                (CASE_AGENT, "ROLL-%s" % TS, "THEFT", "回滚测试案件", "ACCEPTED", "NORMAL", "test", "admin", "rollback test", now, now))
            con.execute(
                "INSERT INTO agent_proposals(id,case_id,tool,args,status,created_at,decided_at,result) "
                "VALUES(?,?,?,?,?,?,?,?)",
                (PROP_ID1, CASE_AGENT, "case_transition",
                 json.dumps({"id": CASE_AGENT, "to": "FILED"}, ensure_ascii=False),
                 "pending", now, "", ""))
            con.execute(
                "INSERT INTO agent_proposals(id,case_id,tool,args,status,created_at,decided_at,result) "
                "VALUES(?,?,?,?,?,?,?,?)",
                (PROP_ID2, "", "create_person",
                 json.dumps({"name": PERSON_AGENT, "gender": "男"}, ensure_ascii=False),
                 "pending", now, "", ""))
        db_exec_retry(seed_agent)
        st, conf = http("POST", "/agent/proposal/confirm", {"id": PROP_ID1, "approve": True, "actor": "admin"})
        check(st == 200 and conf.get("ok") is True and conf.get("status") == "approved",
              "proposal case_transition approved", str(conf)[:160])
        ckpt1 = conf.get("checkpoint_id", "")
        check(ckpt1.startswith("ckpt_"), "proposal response has checkpoint_id", ckpt1)
        con = db()
        row = con.execute("SELECT status FROM cases WHERE id=?", (CASE_AGENT,)).fetchone()
        con.close()
        check(row is not None and row[0] == "FILED", "case transitioned to FILED", str(row and row[0]))
        st, cps = http("GET", "/agent/checkpoints?run_id=" + PROP_ID1)
        check(st == 200 and cps.get("ok") and cps.get("count") == 1, "GET /agent/checkpoints by run_id", str(cps)[:200])
        cp1 = cps.get("checkpoints", [{}])[0]
        check(cp1.get("rollbackable") is True and cp1.get("rolled_back") is False and
              cp1.get("target_table") == "cases" and cp1.get("target_id") == CASE_AGENT,
              "checkpoint metadata rollbackable", str(cp1)[:200])
        check("ACCEPTED" in (cp1.get("before_json") or ""), "checkpoint before_json has ACCEPTED", str(cp1.get("before_json")))
        st, rb0 = http("POST", "/agent/rollback", {"checkpoint_id": ckpt1, "confirm": False})
        check(st == 400 and rb0.get("ok") is False and rb0.get("code") == "E_CONFIRM_REQUIRED",
              "rollback confirm:false rejected", str(rb0))
        st, rb1 = http("POST", "/agent/rollback", {"checkpoint_id": ckpt1, "confirm": True, "actor": "admin"})
        check(st == 200 and rb1.get("ok") is True and rb1.get("restored_columns") == ["status"],
              "agent.rollback restores status", str(rb1)[:200])
        con = db()
        row = con.execute("SELECT status FROM cases WHERE id=?", (CASE_AGENT,)).fetchone()
        con.close()
        check(row is not None and row[0] == "ACCEPTED", "case status restored ACCEPTED", str(row and row[0]))
        st, rb2 = http("POST", "/agent/rollback", {"checkpoint_id": ckpt1, "confirm": True, "actor": "admin"})
        check(st == 409 and rb2.get("ok") is False and rb2.get("code") == "E_ALREADY_ROLLED_BACK",
              "second rollback rejected", str(rb2))
        st, cps2 = http("GET", "/agent/checkpoints?run_id=" + PROP_ID1)
        cp2 = cps2.get("checkpoints", [{}])[0]
        check(cp2.get("rolled_back") is True and cp2.get("rollbackable") is False, "checkpoint marked rolled_back")
        con = db()
        rb_aud = con.execute("SELECT COUNT(*) FROM audit_events WHERE action='AGENT_ROLLBACK' AND resource_id=?",
                             (ckpt1,)).fetchone()[0]
        con.close()
        check(rb_aud >= 1, "audit AGENT_ROLLBACK recorded", "n=%d" % rb_aud)

        st, conf2 = http("POST", "/agent/proposal/confirm", {"id": PROP_ID2, "approve": True, "actor": "admin"})
        check(st == 200 and conf2.get("ok") is True and conf2.get("status") == "approved",
              "proposal create_person approved", str(conf2)[:160])
        ckpt2 = conf2.get("checkpoint_id", "")
        check(ckpt2.startswith("ckpt_"), "create_person checkpoint recorded", ckpt2)
        st, cps3 = http("GET", "/agent/checkpoints?run_id=" + PROP_ID2)
        cp3 = cps3.get("checkpoints", [{}])[0]
        check(cp3.get("supported") is False and cp3.get("rollbackable") is False,
              "create_person checkpoint marked unsupported", str(cp3)[:200])
        st, rb3 = http("POST", "/agent/rollback", {"checkpoint_id": ckpt2, "confirm": True})
        check(st == 400 and rb3.get("ok") is False and rb3.get("code") == "E_ROLLBACK_UNSUPPORTED",
              "unsupported rollback does not fake success", str(rb3))

        def clean_agent(con):
            con.execute("DELETE FROM case_events WHERE case_id=?", (CASE_AGENT,))
            con.execute("DELETE FROM agent_proposals WHERE id IN (?,?)", (PROP_ID1, PROP_ID2))
            con.execute("DELETE FROM agent_checkpoints WHERE run_id IN (?,?)", (PROP_ID1, PROP_ID2))
            con.execute("DELETE FROM persons WHERE name=? OR id IN (?,?)", (PERSON_AGENT, PERSON_SHARED, PERSON_ONLY))
            con.execute("DELETE FROM cases WHERE id=?", (CASE_AGENT,))
        db_exec_retry(clean_agent)

        print("== 4. 备份（Online Backup） ==")
        pre = count_rows()
        st, bk = http("POST", "/system/backup", {})
        check(st == 200 and bk.get("ok") is True and bk.get("integrity") == "ok", "POST /system/backup ok", str(bk)[:200])
        bpath = bk.get("path", "")
        check(bool(bpath) and os.path.isfile(bpath), "backup file exists", bpath)
        check(os.path.basename(bpath).startswith("backup_") and bpath.lower().endswith(".db"),
              "backup filename auto generated", os.path.basename(bpath))
        try:
            exp_dir = os.path.realpath(EXPORTS).lower()
            real_bpath = os.path.realpath(bpath).lower()
            check(real_bpath.startswith(exp_dir + os.sep), "backup path within data/exports", bpath)
        except Exception as e:
            check(False, "backup path check", str(e))
        with open(bpath, "rb") as f:
            data = f.read()
        check(len(data) == int(bk.get("size", -1)), "backup size matches", "%d vs %s" % (len(data), bk.get("size")))
        check(hashlib.sha256(data).hexdigest() == bk.get("sha256"), "backup sha256 matches")
        con = sqlite3.connect(bpath)
        try:
            ic = con.execute("PRAGMA integrity_check").fetchone()[0]
            tabs = {r[0] for r in con.execute("SELECT name FROM sqlite_master WHERE type='table'")}
            uver = con.execute("PRAGMA user_version").fetchone()[0]
        finally:
            con.close()
        check(ic == "ok", "backup PRAGMA integrity_check ok", str(ic))
        check({"cases", "users", "audit_events"} <= tabs, "backup has required tables")
        check(uver >= 1, "backup carries user_version", str(uver))
        con = db()
        bark = con.execute("SELECT COUNT(*) FROM audit_events WHERE action='SYSTEM_BACKUP'").fetchone()[0]
        con.close()
        check(bark >= 1, "audit SYSTEM_BACKUP recorded", "n=%d" % bark)
        st, bks2 = http("GET", "/system/backups")
        names = [x.get("name") for x in bks2.get("backups", [])]
        check(os.path.basename(bpath) in names, "GET /system/backups lists backup", str(len(names)))

        print("== 5. 恢复（拒绝校验 + 真实恢复自检） ==")
        st, bad = http("POST", "/system/restore", {"path": bpath, "confirm": False})
        check(st == 400 and bad.get("ok") is False and bad.get("code") == "E_CONFIRM_REQUIRED",
              "restore confirm:false rejected", str(bad))
        st, bad2 = http("POST", "/system/restore", {"path": os.path.join(ROOT, "data", "xizhao.db"), "confirm": True})
        check(st == 400 and bad2.get("ok") is False and bad2.get("code") == "E_BAD_PATH",
              "restore path outside exports rejected", str(bad2))
        # 插入标记行（不在备份中），恢复后应消失
        def add_marker(con):
            now = now_local()
            con.execute(
                "INSERT INTO cases(id,case_no,type,title,status,severity,org_id,owner,summary,occurred_at,created_at) "
                "VALUES(?,?,?,?,?,?,?,?,?,?,?)",
                (CASE_MARKER, "MRK-%s" % TS, "THEFT", "恢复标记案件", "ACCEPTED", "NORMAL", "test", "admin", "marker", now, now))
        db_exec_retry(add_marker)
        con = db()
        marker_before = con.execute("SELECT COUNT(*) FROM cases WHERE id=?", (CASE_MARKER,)).fetchone()[0]
        con.close()
        check(marker_before == 1, "marker row inserted after backup")
        st, rr = http("POST", "/system/restore", {"path": bpath, "confirm": True})
        check(st == 200 and rr.get("ok") is True and rr.get("quick_check") == "ok",
              "POST /system/restore real restore ok", str(rr)[:200])
        check(rr.get("restored_from") == bpath, "restore restored_from matches backup")
        pre_path = rr.get("pre_backup", "")
        check(bool(pre_path) and os.path.isfile(pre_path) and os.path.basename(pre_path).startswith("pre_restore_"),
              "pre_restore backup created", pre_path)
        # 验证恢复后数据状态
        con = db()
        try:
            marker_after = con.execute("SELECT COUNT(*) FROM cases WHERE id=?", (CASE_MARKER,)).fetchone()[0]
            done_aud = con.execute("SELECT COUNT(*) FROM audit_events WHERE action='SYSTEM_RESTORE_DONE'").fetchone()[0]
            new_counts = {}
            for t in ("cases", "persons", "evidence", "documents", "meetings", "ingested_files", "agent_tasks"):
                new_counts[t] = con.execute("SELECT COUNT(*) FROM %s" % t).fetchone()[0]
            qc = con.execute("PRAGMA quick_check").fetchone()[0]
            uver = con.execute("PRAGMA user_version").fetchone()[0]
        finally:
            con.close()
        check(marker_after == 0, "marker row gone after restore")
        check(qc == "ok", "restored db quick_check ok")
        check(uver >= 1, "restored db user_version >= 1", str(uver))
        check(done_aud >= 1, "audit SYSTEM_RESTORE_DONE recorded in restored db", "n=%d" % done_aud)
        same = all(pre[t] == new_counts[t] for t in ("cases", "persons", "evidence", "documents", "meetings", "ingested_files"))
        check(same, "core table counts match pre-backup snapshot", "%s vs %s" % (pre, new_counts))
        # pre_restore 备份里应含 SYSTEM_RESTORE_START 审计
        try:
            con = sqlite3.connect(pre_path)
            start_aud = con.execute("SELECT COUNT(*) FROM audit_events WHERE action='SYSTEM_RESTORE_START'").fetchone()[0]
            con.close()
        except Exception as e:
            start_aud = 0
            print("  pre_restore audit read err:", e)
        check(start_aud >= 1, "pre_restore backup contains SYSTEM_RESTORE_START audit", "n=%d" % start_aud)
        # 恢复后令牌保持可用 & 健康检查审计链完整
        load_token()
        st, h2 = http("GET", "/system/health")
        h2map = {c.get("name"): c for c in h2.get("checks", [])}
        r_ok, r_broken, r_n = audit_verify_db()
        h2ac = h2map.get("audit_chain", {})
        if r_ok:
            check(st == 200 and h2ac.get("status") == "ok", "audit chain intact after restore", str(h2ac))
        else:
            check(st == 200 and h2ac.get("status") == "fail" and str(r_broken) in (h2ac.get("detail") or ""),
                  "restored db audit_verify consistent (pre-existing break seq %d)" % r_broken, str(h2ac))
        tail_ok, tail_info = audit_tail_append_ok("SYSTEM_RESTORE_DONE")
        check(tail_ok, "SYSTEM_RESTORE_DONE appended with valid hash link", tail_info)
        check(h2map.get("database", {}).get("status") == "ok", "health database ok after restore")

        print("== 6. CDP WebView bridge actions ==")
        try:
            ws, act = cdp_action_setup()
            ai = act("system.info", {})
            check(ai.get("ok") is True and ai.get("services", {}).get("agent") == 8766 and int(ai.get("db_version", 0)) >= 1,
                  "action system.info via CDP", str(ai)[:160])
            ah = act("system.health", {})
            check(("ok" in ah) and isinstance(ah.get("checks"), list) and len(ah["checks"]) >= 5 and
                  isinstance(ah.get("summary"), dict) and ah["summary"].get("overall") in ("ok", "warn", "fail"),
                  "action system.health via CDP", "n=%s overall=%s" % (len(ah.get("checks", [])), ah.get("summary", {}).get("overall")))
            ab = act("system.backups", {})
            check(ab.get("ok") is True and isinstance(ab.get("backups"), list) and len(ab["backups"]) >= 1,
                  "action system.backups via CDP", "count=%s" % ab.get("count"))
            al = act("linkage.analyze", {"case_ids": ["case_demo_1"]})
            check(al.get("ok") is True and al.get("case_count") == 1 and isinstance(al.get("input_counts"), dict),
                  "action linkage.analyze via CDP", "case_count=%s" % al.get("case_count"))
            asm = act("linkage.summary", {"case_ids": ["case_demo_1"]})
            check(asm.get("ok") is True and isinstance(asm.get("summary"), str) and len(asm["summary"]) > 20,
                  "action linkage.summary via CDP", str(len(asm.get("summary", ""))))
            acp = act("agent.checkpoints", {"limit": 5})
            check(acp.get("ok") is True and isinstance(acp.get("checkpoints"), list),
                  "action agent.checkpoints via CDP", "count=%s" % acp.get("count"))
            ws.close()
        except Exception as e:
            check(False, "CDP bridge actions", repr(e)[:240])

        print("PASS %d, FAIL %d" % (_pass, _fail))
        return 0 if _fail == 0 else 1
    finally:
        stop(proc)
        try:
            cleanup_rows()
        except Exception as e:
            print("cleanup warn:", e)


if __name__ == "__main__":
    sys.exit(main())
