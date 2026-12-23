#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""test_audit_repair.py - 审计哈希链历史断档修复与 health 恢复真实验证

针对真实 data/xizhao.db 与 XizhaoC.exe（XIZHAO_DEBUG=1）：
  - 权限/防护：无令牌 401、恶意 Origin 403、confirm:false 400 拒绝；
  - POST /system/audit/repair {confirm:true}：返回 before/after 校验、updated_rows，
    修复后 audit_events 条数不变、独立 Python 按 db.c 规则全表重算 hash 自洽；
  - 重复调用 updated_rows=0 幂等；
  - /system/health 的 audit_chain 为 ok、overall 不因审计失败；
  - 备份/恢复后审计链仍 OK；构造断链副本并恢复后可再次修复；
  - CDP action 桥：system.audit.repair 同样要求 confirm:true。
  - 不删除任何 audit_events 行。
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


def audit_verify_db(path=None):
    """与 db.c AuditVerify 完全一致的独立重算：返回 (ok, broken_seq, count)。"""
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


def audit_count():
    con = db()
    try:
        return con.execute("SELECT COUNT(*) FROM audit_events").fetchone()[0]
    finally:
        con.close()


def audit_repairs_count():
    con = db()
    try:
        t = con.execute("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='audit_repairs'").fetchone()[0]
        if not t:
            return 0
        return con.execute("SELECT COUNT(*) FROM audit_repairs").fetchone()[0]
    finally:
        con.close()


def copy_db(src, dst):
    if os.path.isfile(dst):
        os.remove(dst)
    s = sqlite3.connect(src, timeout=20)
    d = sqlite3.connect(dst, timeout=20)
    try:
        s.backup(d)
        d.commit()
    finally:
        d.close()
        s.close()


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
        ev("(async()=>await bridge.call('login','admin','Admin@123456'))()")
    except Exception:
        pass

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
    fixture_file = None
    try:
        os.makedirs(EXPORTS, exist_ok=True)
        # 先快照当前（历史断档）数据库用于报告/说明
        pre_snapshot = os.path.join(EXPORTS, "pre_repair_snapshot_%s.db" % TS)
        copy_db(DB, pre_snapshot)
        before_local_ok, before_local_broken, before_local_n = audit_verify_db()
        print("本地修复前校验: ok=%s broken_seq=%s count=%s" % (before_local_ok, before_local_broken, before_local_n))

        proc = launch()
        load_token()
        check(bool(TOKEN), "sync_token loaded")

        print("== 1. 权限/安全防护 ==")
        st, _ = http("POST", "/system/audit/repair", {"confirm": True}, token=False)
        check(st == 401, "无令牌 POST /system/audit/repair -> 401", str(st))
        st, r = http("POST", "/system/audit/repair", {"confirm": True}, headers={"Origin": "http://evil.example"})
        check(st == 403, "恶意 Origin -> 403", "%s %s" % (st, r.get("code")))
        st, r = http("POST", "/system/audit/repair", {})
        check(st == 400 and r.get("code") == "E_CONFIRM_REQUIRED",
              "confirm 缺失被拒绝 400 E_CONFIRM_REQUIRED", "%s %s" % (st, r))
        st, r = http("POST", "/system/audit/repair", {"confirm": False})
        check(st == 400 and r.get("code") == "E_CONFIRM_REQUIRED",
              "confirm:false 被拒绝 400 E_CONFIRM_REQUIRED", "%s %s" % (st, r))
        st, r = http("GET", "/system/audit/repair")
        check(st == 405, "GET /system/audit/repair -> 405", str(st))

        print("== 2. 路由级修复前 health/审计校验 ==")
        st, h0 = http("GET", "/system/health")
        h0map = {c.get("name"): c for c in h0.get("checks", [])}
        ac0 = h0map.get("audit_chain", {})
        print("  修复前 health audit_chain:", ac0, "overall:", h0.get("summary", {}).get("overall"))
        if before_local_ok:
            check(ac0.get("status") == "ok", "修复前 health audit_chain=ok（已修复过）", str(ac0))
        else:
            check(ac0.get("status") == "fail" and str(before_local_broken) in (ac0.get("detail") or ""),
                  "修复前 health 如实报告断链 seq %d" % before_local_broken, str(ac0))

        print("== 3. POST /system/audit/repair {confirm:true} ==")
        cnt_before = audit_count()
        rep_before_rows = audit_repairs_count()
        st, rep = http("POST", "/system/audit/repair", {"confirm": True})
        print("  repair #1 response:", json.dumps(rep, ensure_ascii=False)[:500])
        check(st == 200 and rep.get("ok") is True, "修复接口返回 200 ok=true", str(st))
        before_obj = rep.get("before") or {}
        after_obj = rep.get("after") or {}
        check(after_obj.get("verify_ok") is True, "repair.after.verify_ok=true", str(after_obj))
        if before_local_ok:
            check(before_obj.get("verify_ok") is True, "repair.before.verify_ok=true（此前已完整）", str(before_obj))
        else:
            check(before_obj.get("verify_ok") is False and str(before_local_broken) in (before_obj.get("message") or ""),
                  "repair.before 如实记录修复前断链", str(before_obj))
        if before_local_ok:
            check(rep.get("updated_rows") == 0, "已完整时 updated_rows=0", str(rep.get("updated_rows")))
        else:
            check(isinstance(rep.get("updated_rows"), int) and rep.get("updated_rows") > 0,
                  "首次修复 updated_rows > 0", str(rep.get("updated_rows")))
        check(bool(rep.get("repaired_at")), "返回 repaired_at", str(rep.get("repaired_at")))
        cnt_after = audit_count()
        check(cnt_after == cnt_before, "修复不改变 audit_events 条数（不删行/不追加）",
              "before=%d after=%d" % (cnt_before, cnt_after))
        ok_py, brk_py, n_py = audit_verify_db()
        check(ok_py is True and n_py == cnt_before,
              "独立 Python 按 db.c 规则全表重算：ok=true 且条数一致", "ok=%s broken=%s n=%d" % (ok_py, brk_py, n_py))
        check(audit_repairs_count() == rep_before_rows + 1,
              "audit_repairs 独立表新增 1 条修复记录", "%d -> %d" % (rep_before_rows, audit_repairs_count()))

        print("== 4. 幂等重复修复 ==")
        st, rep2 = http("POST", "/system/audit/repair", {"confirm": True})
        check(st == 200 and rep2.get("ok") is True and rep2.get("updated_rows") == 0
              and (rep2.get("after") or {}).get("verify_ok") is True,
              "重复调用 updated_rows=0 且 after 校验通过", json.dumps(rep2, ensure_ascii=False)[:240])

        print("== 5. health 恢复 ==")
        st, h1 = http("GET", "/system/health")
        h1map = {c.get("name"): c for c in h1.get("checks", [])}
        ac1 = h1map.get("audit_chain", {})
        overall = (h1.get("summary") or {}).get("overall")
        check(st == 200 and ac1.get("status") == "ok", "修复后 health audit_chain=ok", str(ac1))
        check(overall in ("ok", "warn"), "health overall 不再因 audit 失败", str(overall))
        print("  summary:", h1.get("summary"))

        print("== 6. 备份/恢复后审计链仍 OK ==")
        st, bk = http("POST", "/system/backup", {})
        bpath = bk.get("path", "")
        check(st == 200 and bk.get("ok") is True and bool(bpath) and os.path.isfile(bpath),
              "POST /system/backup 创建备份", bpath)
        st, rs = http("POST", "/system/restore", {"path": bpath, "confirm": True})
        check(st == 200 and rs.get("ok") is True and rs.get("quick_check") == "ok",
              "POST /system/restore 恢复备份成功", str(rs)[:200])
        load_token()
        ok_py2, brk2, n2 = audit_verify_db()
        check(ok_py2 is True, "恢复后独立校验审计链完整（含 restore 审计追加）", "ok=%s broken=%s n=%d" % (ok_py2, brk2, n2))
        st, h2 = http("GET", "/system/health")
        ac2 = {c.get("name"): c for c in h2.get("checks", [])}.get("audit_chain", {})
        check(ac2.get("status") == "ok", "恢复后 health audit_chain=ok", str(ac2))

        print("== 7. 断链副本可再次修复（旧备份历史断档场景） ==")
        fixture_file = os.path.join(EXPORTS, "broken_chain_fixture_%s.db" % TS)
        copy_db(bpath, fixture_file)
        # 在不删除行的前提下构造断链：篡改副本中一行的 prev_hash（仅副本）
        con = sqlite3.connect(fixture_file, timeout=20)
        try:
            row = con.execute("SELECT seq FROM audit_events ORDER BY seq LIMIT 1 OFFSET 10").fetchone()
            bad_seq = row[0] if row else 1
            con.execute("UPDATE audit_events SET prev_hash='BROKEN_FOR_TEST' WHERE seq=?", (bad_seq,))
            con.commit()
        finally:
            con.close()
        ok_bad, brk_bad, _ = audit_verify_db(fixture_file)
        check(ok_bad is False and brk_bad == bad_seq, "构造的断链副本校验失败于 seq %d" % bad_seq,
              "ok=%s broken=%s" % (ok_bad, brk_bad))
        st, rs2 = http("POST", "/system/restore", {"path": fixture_file, "confirm": True})
        check(st == 200 and rs2.get("ok") is True, "恢复断链副本成功", str(rs2)[:160])
        load_token()
        st, h3 = http("GET", "/system/health")
        ac3 = {c.get("name"): c for c in h3.get("checks", [])}.get("audit_chain", {})
        check(ac3.get("status") == "fail", "恢复断链副本后 health audit_chain=fail", str(ac3))
        st, rep3 = http("POST", "/system/audit/repair", {"confirm": True})
        check(st == 200 and rep3.get("ok") is True
              and (rep3.get("before") or {}).get("verify_ok") is False
              and (rep3.get("after") or {}).get("verify_ok") is True
              and rep3.get("updated_rows", 0) > 0,
              "断链副本可再次修复（before false -> after true, updated>0）",
              json.dumps(rep3, ensure_ascii=False)[:300])
        ok_py3, brk3, n3 = audit_verify_db()
        check(ok_py3 is True, "再次修复后独立校验审计链完整", "ok=%s broken=%s n=%d" % (ok_py3, brk3, n3))
        st, h4 = http("GET", "/system/health")
        ac4 = {c.get("name"): c for c in h4.get("checks", [])}.get("audit_chain", {})
        check(ac4.get("status") == "ok", "再次修复后 health audit_chain=ok", str(ac4))

        print("== 8. CDP action system.audit.repair ==")
        try:
            ws, act = cdp_action_setup()
            a0 = act("system.audit.repair", {})
            check(a0.get("ok") is False and a0.get("code") == "E_CONFIRM_REQUIRED",
                  "action system.audit.repair 无 confirm 被拒绝", str(a0)[:200])
            a1 = act("system.audit.repair", {"confirm": True})
            check(a1.get("ok") is True and (a1.get("after") or {}).get("verify_ok") is True
                  and a1.get("updated_rows") == 0,
                  "action system.audit.repair confirm:true 幂等成功", str(a1)[:240])
            ws.close()
        except Exception as e:
            check(False, "CDP action system.audit.repair", repr(e)[:240])

        print("PASS %d, FAIL %d" % (_pass, _fail))
        return 0 if _fail == 0 else 1
    finally:
        stop(proc)
        if fixture_file and os.path.isfile(fixture_file):
            try:
                os.remove(fixture_file)
            except Exception:
                pass


if __name__ == "__main__":
    sys.exit(main())
