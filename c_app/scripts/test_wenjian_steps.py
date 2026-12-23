#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""闻简全步骤接收 / 智能关联 / 汇总（/wenjian/steps 等）端到端真实验证。

启动 XizhaoC.exe（XIZHAO_DEBUG=1，XIZHAO_WENJIAN_NO_LLM=1 强制规则摘要），
真实 HTTP + SQLite 验证：
  - 批量上报/单条对象上报/批内去重/重复上报幂等/超过 200 条拒绝
  - 自动关联：case_id(id/case_no)、case_title、refs(captureId/evidenceRef/taskId)
  - 未匹配保留 linked=0，GET unassigned=1 可查
  - 手动 link（含同步空案件归属的 capture/task，校验 404/400）
  - GET /wenjian/steps 过滤（case_id/device_id/feature/limit）与字段契约
  - GET /wenjian/summary 规则摘要真实数据（llm=false）
  - event_stream wenjian.step / 审计 WENJIAN_STEPS_LINK
结束时清理测试数据（审计保留）。
"""
import datetime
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
EXE = os.path.join(ROOT, "XizhaoC.exe")
BASE = "http://127.0.0.1:8766"
TS = str(int(time.time()))
TOKEN = ""

CASE_A = "case_wj_" + TS
CASE_TITLE = "闻简步骤智能关联测试案件_" + TS
CASE_NO = "WJ-" + TS
CAP_A = "cap_wj_" + TS
EV_A = "ev_wj_" + TS
TASK_A = "task_wj_" + TS
CAP_EMPTY = "cap_wj_empty_" + TS
TASK_EMPTY = "task_wj_empty_" + TS
DEV = "dev_wj_" + TS
PFX = "wjstep_" + TS + "_"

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


def launch():
    env = dict(os.environ)
    env["XIZHAO_DEBUG"] = "1"
    env["XIZHAO_ORCH_POLL_MS"] = "600000"
    env["XIZHAO_PATROL_INTERVAL_MS"] = "600000"
    env["XIZHAO_WENJIAN_NO_LLM"] = "1"
    env["XIZHAO_PUSH_NO_LLM"] = "1"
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


def setup_fixtures():
    def fn(con):
        now = now_local()
        con.execute(
            "INSERT OR REPLACE INTO cases(id,case_no,type,title,status,severity,org_id,owner,summary,occurred_at,created_at) "
            "VALUES(?,?,?,?,?,?,?,?,?,?,?)",
            (CASE_A, CASE_NO, "THEFT", CASE_TITLE, "OPEN", "MEDIUM", "test", "admin",
             "wenjian steps test", now, now))
        con.execute(
            "INSERT OR REPLACE INTO mobile_captures(id,case_id,kind,capture_type,title,mime,size,sha256,file_path,"
            "evidence_id,evidence_code,meta_json,source,created_by,created_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
            (CAP_A, CASE_A, "photo", "中心照", "测试采集", "image/png", 0, "", "", "", "", "{}", "test", "admin", now))
        con.execute(
            "INSERT OR REPLACE INTO mobile_captures(id,case_id,kind,capture_type,title,mime,size,sha256,file_path,"
            "evidence_id,evidence_code,meta_json,source,created_by,created_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
            (CAP_EMPTY, "", "photo", "概貌照", "空案件采集", "image/png", 0, "", "", "", "", "{}", "test", "admin", now))
        con.execute(
            "INSERT OR REPLACE INTO evidence(id,case_id,code,type,status,source,hash,description,collected_at) "
            "VALUES(?,?,?,?,?,?,?,?,?)",
            (EV_A, CASE_A, "EV-WJ-" + TS, "物证", "DISCOVERED", "test", "", "闻简关联测试证据", now))
        con.execute(
            "INSERT OR REPLACE INTO capture_tasks(id,task_id,case_id,title,description,priority,status,capture_type,"
            "due_at,source,created_by,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
            (TASK_A, "T-" + TS, CASE_A, "现场任务", "", "normal", "pending", "photo", 0, "test", "admin", 0, 0))
        con.execute(
            "INSERT OR REPLACE INTO capture_tasks(id,task_id,case_id,title,description,priority,status,capture_type,"
            "due_at,source,created_by,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
            (TASK_EMPTY, "T-E-" + TS, "", "空案件任务", "", "normal", "pending", "photo", 0, "test", "admin", 0, 0))
    db_exec_retry(fn)


def cleanup():
    def fn(con):
        def safe(sql, params):
            try:
                con.execute(sql, params)
            except Exception:
                pass
        safe("DELETE FROM wenjian_steps WHERE step_id LIKE ?", (PFX + "%",))
        safe("DELETE FROM case_memory WHERE case_id=?", (CASE_A,))
        safe("DELETE FROM case_wenjian_digest_state WHERE case_id=?", (CASE_A,))
        safe("DELETE FROM kg_facts WHERE case_id=?", (CASE_A,))
        safe("DELETE FROM kg_conflicts WHERE case_id=?", (CASE_A,))
        safe("DELETE FROM kg_nodes WHERE case_id=?", (CASE_A,))
        safe("DELETE FROM kg_edges WHERE case_id=?", (CASE_A,))
        safe("DELETE FROM mobile_captures WHERE id IN (?,?)", (CAP_A, CAP_EMPTY))
        safe("DELETE FROM capture_tasks WHERE id IN (?,?)", (TASK_A, TASK_EMPTY))
        safe("DELETE FROM evidence WHERE id=?", (EV_A,))
        safe("DELETE FROM cases WHERE id=?", (CASE_A,))
        safe("DELETE FROM event_stream WHERE payload LIKE ?", ("%" + TS + "%",))
        safe("DELETE FROM device_presence WHERE device_id=?", (DEV,))
        safe("DELETE FROM device_pushes WHERE device_id=?", (DEV,))
        safe("DELETE FROM push_engine_log WHERE device_id=?", (DEV,))
    try:
        db_exec_retry(fn)
        print("cleanup done (audit rows kept)")
    except Exception as e:
        print("cleanup error:", e)


def main():
    proc = None
    try:
        cleanup()
        setup_fixtures()
        proc = launch()
        load_token()
        check(bool(TOKEN), "sync_token loaded", "len=%d" % len(TOKEN))

        S1, S2, S3, S4, S5 = [PFX + str(i) for i in range(1, 6)]

        print("== 鉴权 / OriginGuard / 方法限制 ==")
        st, r = http("POST", "/wenjian/steps", None, token=False)
        check(st == 401, "no token -> 401", str(st))
        st, r = http("GET", "/wenjian/steps", token=False)
        check(st == 401, "GET steps no token -> 401", str(st))
        st, r = http("GET", "/wenjian/steps", headers={"Origin": "https://evil.example"})
        check(st == 403 and r.get("code") == "E_ORIGIN_FORBIDDEN", "OriginGuard rejects evil origin",
              "%s %s" % (st, r.get("code")))

        print("== 批量上报 / 批内去重 / 智能关联 ==")
        batch = [
            {"step_id": S1, "device_id": DEV, "device_name": "闻简测试机", "session_id": "sess_" + TS,
             "case_id": CASE_A, "case_title": "", "feature": "capture", "step": "打开相机",
             "status": "done", "detail": {"tab": "camera", "scene": "现场"}, "refs": {"captureId": CAP_A},
             "created_at": "2026-12-18T10:00:00.000"},
            {"step_id": S2, "device_id": DEV, "device_name": "闻简测试机", "session_id": "sess_" + TS,
             "case_id": "", "case_title": CASE_TITLE, "feature": "capture", "step": "拍照",
             "status": "done", "detail": "拍摄中心现场照片", "refs": {"captureId": CAP_A}},
            {"step_id": S3, "device_id": DEV, "device_name": "闻简测试机", "session_id": "sess_" + TS,
             "case_id": "", "case_title": "", "feature": "scan", "step": "扫描现场",
             "status": "running", "detail": {"points": 1200},
             "refs": {"captureId": CAP_A, "evidenceRef": EV_A, "taskId": TASK_A}},
            {"step_id": S4, "device_id": DEV, "device_name": "闻简测试机", "session_id": "sess_" + TS,
             "case_id": "no_such_case_" + TS, "case_title": "不存在的案件标题_" + TS,
             "feature": "meeting", "step": "会议录音", "status": "done", "detail": "未关联步骤",
             "refs": {"captureId": CAP_EMPTY, "taskId": TASK_EMPTY}},
            {"step_id": S1, "device_id": DEV, "feature": "capture", "step": "重复条目", "status": "done"},
        ]
        st, r = http("POST", "/wenjian/steps", {"steps": batch})
        check(st == 200 and r.get("ok") is True, "POST /wenjian/steps batch 200", "%s %s" % (st, r))
        check(r.get("accepted") == 4 and r.get("duplicates") == 1 and r.get("linked") == 3,
              "batch accepted=4 duplicates=1 linked=3", str(r))

        con = db()
        rows = {x["step_id"]: dict(x) for x in con.execute(
            "SELECT * FROM wenjian_steps WHERE step_id LIKE ?", (PFX + "%",)).fetchall()}
        con.close()
        check(len(rows) == 4, "4 rows persisted", "n=%d" % len(rows))
        r1 = rows.get(S1, {})
        r2 = rows.get(S2, {})
        r3 = rows.get(S3, {})
        r4 = rows.get(S4, {})
        check(r1.get("linked") == 1 and r1.get("linked_case_id") == CASE_A,
              "S1 auto link by case_id", "%s/%s" % (r1.get("linked"), r1.get("linked_case_id")))
        check(r1.get("created_at") == "2026-12-18 10:00:00", "created_at normalized", str(r1.get("created_at")))
        check("camera" in (r1.get("detail_json") or ""), "detail_json persisted", (r1.get("detail_json") or "")[:60])
        check(r1.get("refs_json", "").find(CAP_A) >= 0, "refs_json persisted", (r1.get("refs_json") or "")[:80])
        check(r2.get("linked") == 1 and r2.get("linked_case_id") == CASE_A,
              "S2 auto link by case_title", "%s/%s" % (r2.get("linked"), r2.get("linked_case_id")))
        check(r3.get("linked") == 1 and r3.get("linked_case_id") == CASE_A,
              "S3 auto link by refs capture/evidence/task", "%s/%s" % (r3.get("linked"), r3.get("linked_case_id")))
        check(r4.get("linked") == 0 and (r4.get("linked_case_id") or "") == "",
              "S4 unmatched keeps linked=0", "%s/%r" % (r4.get("linked"), r4.get("linked_case_id")))
        check(bool(r1.get("received_at")), "received_at recorded", str(r1.get("received_at")))

        print("== 单条对象上报 / 幂等重复 ==")
        st, r = http("POST", "/wenjian/steps", {
            "step_id": S5, "device_id": DEV, "device_name": "闻简测试机", "session_id": "sess_" + TS,
            "case_id": "", "case_title": "", "feature": "capture", "step": "导出笔录",
            "status": "done", "detail": "单条上报", "refs": {"captureId": CAP_EMPTY},
        })
        check(st == 200 and r.get("ok") is True and r.get("accepted") == 1 and r.get("duplicates") == 0
              and r.get("linked") == 0, "single object body accepted", str(r))
        st, r = http("POST", "/wenjian/steps", {"steps": [{"step_id": S1, "device_id": DEV, "feature": "capture",
                                                           "step": "重复上报", "status": "done"}]})
        check(st == 200 and r.get("accepted") == 0 and r.get("duplicates") == 1 and r.get("linked") == 0,
              "repeat step_id idempotent duplicate", str(r))

        print("== 批量上限 ==")
        big = [{"step_id": PFX + "big_" + str(i), "device_id": DEV} for i in range(201)]
        st, r = http("POST", "/wenjian/steps", {"steps": big})
        check(st == 400 and r.get("ok") is False, "201 steps -> 400", "%s %s" % (st, r.get("code")))

        print("== GET /wenjian/steps 查询与字段契约 ==")
        st, r = http("GET", "/wenjian/steps?case_id=%s&limit=2" % CASE_A)
        check(st == 200 and r.get("ok") is True, "GET steps by case_id 200", str(st))
        check(r.get("total") == 3 and len(r.get("steps", [])) == 2,
              "case_id filter total=3 limit=2", "total=%s len=%s" % (r.get("total"), len(r.get("steps", []))))
        if r.get("steps"):
            s = r["steps"][0]
            need = ("step_id", "device_id", "device_name", "session_id", "case_id", "case_title", "feature",
                    "step", "status", "detail", "refs", "created_at", "received_at", "linked_case_id", "linked")
            check(all(k in s for k in need), "step fields contract complete", ",".join(sorted(s.keys())))
            check(s.get("linked") is True and s.get("linked_case_id") == CASE_A, "linked fields values",
                  "%s %s" % (s.get("linked"), s.get("linked_case_id")))
        st, r = http("GET", "/wenjian/steps?device_id=%s&feature=scan" % DEV)
        check(st == 200 and r.get("total") == 1 and r["steps"][0]["step_id"] == S3,
              "device_id+feature filter", "total=%s" % r.get("total"))
        st, r = http("GET", "/wenjian/steps?unassigned=1&device_id=%s" % DEV)
        ids = set(x.get("step_id") for x in r.get("steps", []))
        check(st == 200 and S4 in ids and S5 in ids and S1 not in ids and r.get("total") == 2,
              "unassigned=1 returns unlinked only", "total=%s ids=%s" % (r.get("total"), sorted(ids)))

        print("== 手动 link 与空归属同步 ==")
        st, r = http("POST", "/wenjian/steps/link", {"step_ids": [S4, S5], "case_id": CASE_A})
        check(st == 200 and r.get("ok") is True and r.get("linked") == 2, "POST /wenjian/steps/link linked=2", str(r))
        con = db()
        l4 = con.execute("SELECT linked,linked_case_id FROM wenjian_steps WHERE step_id=?", (S4,)).fetchone()
        l5 = con.execute("SELECT linked,linked_case_id FROM wenjian_steps WHERE step_id=?", (S5,)).fetchone()
        cap_e = con.execute("SELECT case_id FROM mobile_captures WHERE id=?", (CAP_EMPTY,)).fetchone()
        task_e = con.execute("SELECT case_id FROM capture_tasks WHERE id=?", (TASK_EMPTY,)).fetchone()
        con.close()
        check(l4 is not None and l4["linked"] == 1 and l4["linked_case_id"] == CASE_A, "S4 manually linked")
        check(l5 is not None and l5["linked"] == 1 and l5["linked_case_id"] == CASE_A, "S5 manually linked")
        check(cap_e is not None and cap_e["case_id"] == CASE_A, "empty capture case_id synced", str(cap_e and cap_e["case_id"]))
        check(task_e is not None and task_e["case_id"] == CASE_A, "empty task case_id synced", str(task_e and task_e["case_id"]))
        st, r = http("POST", "/wenjian/steps/link", {"step_ids": [S4], "case_id": "no_case_" + TS})
        check(st == 404 and r.get("ok") is False and r.get("code") == "E_CASE_NOT_FOUND",
              "link nonexistent case -> 404", "%s %s" % (st, r.get("code")))
        st, r = http("POST", "/wenjian/steps/link", {"step_ids": [], "case_id": CASE_A})
        check(st == 400 and r.get("ok") is False, "link empty step_ids -> 400", str(st))
        st, r = http("GET", "/wenjian/steps?case_id=%s" % CASE_A)
        check(st == 200 and r.get("total") == 5, "all 5 steps linked to case", "total=%s" % r.get("total"))

        print("== GET /wenjian/summary（规则摘要，llm=false） ==")
        st, r = http("GET", "/wenjian/summary?case_id=%s&limit=3" % CASE_A)
        check(st == 200 and r.get("ok") is True, "summary 200", str(st))
        check(r.get("case_id") == CASE_A, "summary case_id echo", str(r.get("case_id")))
        check(r.get("total") == 5, "summary total=5", str(r.get("total")))
        check(r.get("llm") is False, "summary llm=false under NO_LLM", str(r.get("llm")))
        check(len(r.get("steps", [])) == 3, "summary steps respects limit=3", str(len(r.get("steps", []))))
        fm = {x.get("feature"): x.get("count") for x in r.get("features", [])}
        check(fm.get("capture") == 3 and fm.get("scan") == 1 and fm.get("meeting") == 1,
              "summary feature counts real", str(fm))
        txt = r.get("summary_text") or ""
        check(bool(txt) and CASE_TITLE in txt and "5" in txt and "闻简" in txt,
              "summary_text based on real data", txt[:140])
        check(bool(r.get("generated_at")), "summary generated_at present", str(r.get("generated_at")))
        st, r = http("GET", "/wenjian/summary?case_id=no_case_%s" % TS)
        check(st == 404 and r.get("ok") is False and r.get("code") == "E_CASE_NOT_FOUND",
              "summary nonexistent case -> 404", "%s %s" % (st, r.get("code")))

        print("== 事件 / 审计 ==")
        con = db()
        evn = con.execute("SELECT COUNT(*) FROM event_stream WHERE type='wenjian.step' AND payload LIKE ?",
                          ("%" + DEV + "%",)).fetchone()[0]
        evl = con.execute("SELECT COUNT(*) FROM event_stream WHERE type='wenjian.steps_linked' AND payload LIKE ?",
                          ("%" + CASE_A + "%",)).fetchone()[0]
        aun = con.execute("SELECT COUNT(*) FROM audit_events WHERE action='WENJIAN_STEPS_LINK' AND resource_id=?",
                          (CASE_A,)).fetchone()[0]
        con.close()
        check(evn >= 5, "event_stream wenjian.step emitted", "n=%d" % evn)
        check(evl >= 1, "event_stream wenjian.steps_linked emitted", "n=%d" % evl)
        check(aun >= 1, "audit WENJIAN_STEPS_LINK recorded", "n=%d" % aun)

        print("PASS %d, FAIL %d" % (_pass, _fail))
        return 0 if _fail == 0 else 1
    finally:
        stop(proc)
        cleanup()


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    sys.exit(main())
