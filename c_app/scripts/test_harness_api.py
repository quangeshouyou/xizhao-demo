#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Harness 扩展端到端真实验证（XizhaoC.exe + 真实 HTTP 8766 + 真实 SQLite + 本地 mock LLM）。

覆盖：
  - /capabilities 暴露 harness endpoints/actions
  - A. GET/POST /agent/todos（保存/更新/列表/删除/校验，真实落库）
  - C. GET/POST /config/ai 角色模型配置；/agent/chat 按角色选模型、清空覆写回退默认模型
  - B. 本地 mock LLM 返回真实 usage → GET /agent/usage 记录；agent_budgets 每日次数预算拒绝并写审计
  - D. GET /agent/events/stream（ndjson 与 SSE 增量、since/limit、end 尾帧、非法参数）
  - E. POST /agent/run/resume（failed run 断点恢复、attempt 递增、幂等、缺参/不存在）
  - F① GET/POST /system/hmac（启用生成密钥、未签名/篡改/过期拒绝、签名通过、关闭）
  - F② POST /system/token/rotate（新令牌生效、旧令牌 401，测试后恢复原令牌）
  - F③ 敏感接口失败限流（连续 5 次 401 后 429，合法令牌复位）
所有测试数据在 finally 清理，修改过的 app_settings 备份恢复，不破坏已有数据库。
"""
import datetime
import hashlib
import hmac
import http.server
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
import sqlite3
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DB = os.path.join(ROOT, "data", "xizhao.db")
EXE = os.path.join(ROOT, "XizhaoC.exe")
BASE = "http://127.0.0.1:8766"
MOCK_PORT = 18999
TS = str(int(time.time()))
CASE1 = "case_h_api_%s" % TS
CASE2 = "case_h_bud_%s" % TS
SESSION1 = "hsess_%s_1" % TS
SESSION2 = "hsess_%s_2" % TS
RUN_ID = "run_h_resume_%s" % TS
EV_TAG = "ev_harness_%s" % TS
RB_OP = "rbac_op_%s" % TS
RB_VIEW = "rbac_view_%s" % TS
RB_PWD = "Test@123456"
RB_NEWPWD = "NewPass@12345678"
APPROVAL_IDS = []
AUTH_TOKENS = []
BACKUP_KEYS = ["sync_token", "ds_base", "ds_key", "ds_model", "ai_model_chat",
               "ai_model_vision", "ai_model_extract", "ai_model_summary", "ai_model_embedding",
               "hmac_enabled", "hmac_key_enc"]

TOKEN = ""
ORIG_TOKEN = ""
_pass = 0
_fail = 0
_saved_settings = {}
_ds_key_added = False
_mock_models = []
_mock_lock = threading.Lock()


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


def http_raw(method, path, body_bytes=None, token=True, headers=None, timeout=60):
    h = {"Content-Type": "application/json"}
    if token:
        h["X-Sync-Token"] = TOKEN if isinstance(token, bool) else token
    if headers:
        h.update(headers)
    r = urllib.request.Request(BASE + path, data=body_bytes, headers=h, method=method)
    try:
        with urllib.request.urlopen(r, timeout=timeout) as resp:
            data = resp.read()
            return resp.status, dict(resp.headers), data
    except urllib.error.HTTPError as e:
        data = e.read()
        return e.code, dict(e.headers or {}), data


def http(method, path, body=None, token=True, headers=None, timeout=60):
    data = json.dumps(body, ensure_ascii=False).encode("utf-8") if body is not None else None
    st, hdr, raw = http_raw(method, path, data, token=token, headers=headers, timeout=timeout)
    try:
        return st, json.loads(raw.decode("utf-8")) if raw else {}
    except Exception:
        return st, {}


def hsess(method, path, body=None, stoken="", extra=None, timeout=60):
    """会话令牌请求（X-Auth-Token，不携带 X-Sync-Token）：用于验证 RBAC 角色权限。"""
    h = {"Content-Type": "application/json"}
    if stoken:
        h["X-Auth-Token"] = stoken
    if extra:
        h.update(extra)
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


class MockLLM(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def do_POST(self):
        try:
            n = int(self.headers.get("Content-Length", "0") or "0")
            raw = self.rfile.read(n) if n > 0 else b"{}"
            req = json.loads(raw.decode("utf-8") or "{}")
            model = req.get("model", "")
            with _mock_lock:
                _mock_models.append({"model": model, "path": self.path})
            body = {
                "id": "mock-" + TS,
                "object": "chat.completion",
                "choices": [{
                    "index": 0,
                    "message": {"role": "assistant", "content": "模拟回复：已收到"},
                    "finish_reason": "stop",
                }],
                "usage": {"prompt_tokens": 111, "completion_tokens": 222, "total_tokens": 333},
            }
            data = json.dumps(body, ensure_ascii=False).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)
        except Exception as e:
            data = json.dumps({"error": {"message": str(e)}}).encode("utf-8")
            self.send_response(500)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)


def backup_and_prepare_settings():
    global _saved_settings, _ds_key_added, ORIG_TOKEN
    con = db()
    for k in BACKUP_KEYS:
        row = con.execute("SELECT v FROM app_settings WHERE k=?", (k,)).fetchone()
        _saved_settings[k] = row[0] if row else None
    con.close()
    ORIG_TOKEN = _saved_settings.get("sync_token") or ""

    def fn(con):
        # 临时指向本地 mock LLM；若已有 ds_key 则保留原密钥，仅在缺失时补一个测试值
        con.execute("INSERT INTO app_settings(k,v) VALUES('ds_base',?) "
                    "ON CONFLICT(k) DO UPDATE SET v=excluded.v", ("http://127.0.0.1:%d" % MOCK_PORT,))
        cur = con.execute("SELECT v FROM app_settings WHERE k='ds_key'").fetchone()
        if not cur or not (cur[0] or "").strip():
            con.execute("INSERT INTO app_settings(k,v) VALUES('ds_key','sk-test-mock-harness') "
                        "ON CONFLICT(k) DO UPDATE SET v=excluded.v")
            _ds_key_added = True
        # 清空角色覆写与 HMAC 状态，确保测试基线
        for k in ("ai_model_chat", "ai_model_vision", "ai_model_extract", "ai_model_summary",
                  "ai_model_embedding", "hmac_enabled", "hmac_key_enc"):
            con.execute("DELETE FROM app_settings WHERE k=?", (k,))
        for k in ("ai_budget_daily_tokens", "ai_budget_daily_calls"):
            con.execute("DELETE FROM app_settings WHERE k=?", (k,))
    db_exec_retry(fn)


def restore_settings():
    def fn(con):
        for k, v in _saved_settings.items():
            if v is None:
                con.execute("DELETE FROM app_settings WHERE k=?", (k,))
            else:
                con.execute("INSERT INTO app_settings(k,v) VALUES(?,?) "
                            "ON CONFLICT(k) DO UPDATE SET v=excluded.v", (k, v))
        for k in ("ai_budget_daily_tokens", "ai_budget_daily_calls"):
            con.execute("DELETE FROM app_settings WHERE k=?", (k,))
    try:
        db_exec_retry(fn)
    except Exception as e:
        print("restore_settings error:", e)


def setup_fixtures():
    def fn(con):
        now = now_local()
        for cid, no, title in ((CASE1, "H1-" + TS, "Harness 接口测试案件"), (CASE2, "H2-" + TS, "Harness 预算测试案件")):
            con.execute(
                "INSERT OR REPLACE INTO cases(id,case_no,type,title,status,severity,org_id,owner,summary,occurred_at,created_at) "
                "VALUES(?,?,?,?,?,?,?,?,?,?,?)",
                (cid, no, "THEFT", title, "OPEN", "MEDIUM", "test", "admin", "harness test", now, now))
    db_exec_retry(fn)


def cleanup_rows():
    def safe(con, sql, params):
        try:
            con.execute(sql, params)
        except Exception:
            pass

    def fn(con):
        for cid in (CASE1, CASE2):
            safe(con, "DELETE FROM agent_todos WHERE case_id=?", (cid,))
            safe(con, "DELETE FROM agent_usage WHERE case_id=?", (cid,))
            safe(con, "DELETE FROM agent_budgets WHERE scope=?", (cid,))
            safe(con, "DELETE FROM agent_suggestions WHERE task_id IN (SELECT id FROM agent_tasks WHERE case_id=?)", (cid,))
            safe(con, "DELETE FROM agent_tasks WHERE case_id=?", (cid,))
            safe(con, "DELETE FROM agent_blackboard WHERE case_id=?", (cid,))
            safe(con, "DELETE FROM orch_state WHERE case_id=?", (cid,))
            safe(con, "DELETE FROM agent_budget WHERE case_id=?", (cid,))
            safe(con, "DELETE FROM chat_messages WHERE case_id=?", (cid,))
            safe(con, "DELETE FROM cases WHERE id=?", (cid,))
        safe(con, "DELETE FROM agent_run_steps WHERE run_id=?", (RUN_ID,))
        safe(con, "DELETE FROM agent_runs WHERE run_id=?", (RUN_ID,))
        safe(con, "DELETE FROM agent_runs WHERE case_id IN (?,?)", (CASE1, CASE2))
        safe(con, "DELETE FROM chat_messages WHERE session_id IN (?,?)", (SESSION1, SESSION2))
        safe(con, "DELETE FROM event_stream WHERE payload LIKE ?", ("%" + EV_TAG + "%",))
        safe(con, "DELETE FROM agent_todos WHERE case_id='case_h_todo'", ())
        # RBAC 测试数据清理：测试用户 / 审批 / 会话
        for u in (RB_OP, RB_VIEW):
            safe(con, "DELETE FROM users WHERE account=?", (u,))
            safe(con, "DELETE FROM auth_sessions WHERE account=?", (u,))
        safe(con, "DELETE FROM users WHERE account LIKE 'rbac_op_%' OR account LIKE 'rbac_view_%'", ())
        safe(con, "DELETE FROM auth_sessions WHERE account LIKE 'rbac_%'", ())
        for aid in APPROVAL_IDS:
            safe(con, "DELETE FROM approvals WHERE id=?", (aid,))
        safe(con, "DELETE FROM approvals WHERE case_id=?", (CASE1,))
        for tk in AUTH_TOKENS:
            safe(con, "DELETE FROM auth_sessions WHERE token=?", (tk,))
        safe(con, "DELETE FROM auth_sessions WHERE account=?", ("admin",))
    try:
        db_exec_retry(fn)
    except Exception as e:
        print("cleanup error:", e)


def launch():
    env = dict(os.environ)
    env["XIZHAO_DEBUG"] = "1"
    env["XIZHAO_ORCH_POLL_MS"] = "600000"
    env["XIZHAO_PATROL_INTERVAL_MS"] = "600000"
    env["XIZHAO_PUSH_NO_LLM"] = "1"
    env["XIZHAO_WENJIAN_NO_LLM"] = "1"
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
    con = db()
    row = con.execute("SELECT v FROM app_settings WHERE k='sync_token'").fetchone()
    con.close()
    return row[0] if row else ""


def signed_post(path, body_obj, key, ts=None, bad_sig=False):
    global TOKEN
    ts_s = str(int(time.time()) if ts is None else ts)
    body_str = json.dumps(body_obj, ensure_ascii=False)
    canon = "POST\n%s\n%s\n%s" % (path, ts_s, body_str)
    sig = hmac.new(key.encode("utf-8"), canon.encode("utf-8"), hashlib.sha256).hexdigest()
    if bad_sig:
        sig = ("0" if sig[0] != "0" else "1") + sig[1:]
    h = {"Content-Type": "application/json", "X-Sync-Token": TOKEN,
         "X-Xz-Timestamp": ts_s, "X-Xz-Signature": sig}
    r = urllib.request.Request(BASE + path, data=body_str.encode("utf-8"), headers=h, method="POST")
    try:
        with urllib.request.urlopen(r, timeout=30) as resp:
            b = resp.read()
            try:
                return resp.status, json.loads(b.decode("utf-8"))
            except Exception:
                return resp.status, {}
    except urllib.error.HTTPError as e:
        b = e.read()
        try:
            return e.code, json.loads(b.decode("utf-8"))
        except Exception:
            return e.code, {}


def test_capabilities_and_auth():
    print("== /capabilities / 鉴权 / OriginGuard ==")
    st, r = http("GET", "/capabilities")
    hv = r.get("harness") if isinstance(r, dict) else None
    check(st == 200 and isinstance(hv, dict) and any("/agent/todos" in x for x in hv.get("endpoints", []))
          and any(x == "system.token.rotate" for x in hv.get("actions", [])),
          "/capabilities 暴露 harness endpoints/actions", str(hv)[:120])
    check(isinstance(r.get("commands"), list) and len(r.get("commands")) > 0, "/capabilities 保留原 commands")
    st, r = http("POST", "/agent/todos", None, token=False)
    check(st == 401, "无令牌 POST /agent/todos -> 401", str(st))
    st, r = http("GET", "/capabilities", headers={"Origin": "https://evil.example"})
    check(st == 403 and r.get("code") == "E_ORIGIN_FORBIDDEN", "恶意外部 Origin -> 403", str(st))


def test_todos():
    print("== A. /agent/todos CRUD ==")
    st, r = http("POST", "/agent/todos", {
        "case_id": CASE1, "agent": "planner", "title": "核对物证保管链",
        "status": "pending", "priority": 2, "meta": {"k": "v", "n": 7}})
    tid = (r.get("todo") or {}).get("id", "")
    check(st == 200 and r.get("ok") is True and r.get("created") is True and bool(tid),
          "POST save 新建任务", "%s %s" % (st, r.get("message", "")))
    todo = r.get("todo") or {}
    check(todo.get("title") == "核对物证保管链" and todo.get("status") == "pending"
          and todo.get("priority") == 2 and (todo.get("meta") or {}).get("n") == 7,
          "save 字段与 meta 正确", str(todo)[:160])

    st, r = http("GET", "/agent/todos?case_id=" + CASE1)
    todos = r.get("todos") or []
    check(st == 200 and r.get("ok") is True and r.get("count") == 1 and todos and todos[0].get("id") == tid,
          "GET 按 case_id 列表命中", "count=%s" % r.get("count"))

    st, r = http("POST", "/agent/todos", {"action": "update", "id": tid, "status": "doing", "priority": 1})
    todo = r.get("todo") or {}
    check(st == 200 and r.get("ok") is True and todo.get("status") == "doing" and todo.get("priority") == 1,
          "POST update 状态 doing/优先级 1", str(r)[:160])

    st, r = http("GET", "/agent/todos?case_id=%s&status=doing" % CASE1)
    check(st == 200 and r.get("count") == 1, "GET 按 status=doing 过滤", "count=%s" % r.get("count"))

    st, r = http("POST", "/agent/todos", {"action": "save", "title": "坏状态", "status": "nope"})
    check(st == 400 and r.get("ok") is False, "非法 status -> 400", str(st))

    con = db()
    row = con.execute("SELECT status,priority FROM agent_todos WHERE id=?", (tid,)).fetchone()
    con.close()
    check(row is not None and row["status"] == "doing" and row["priority"] == 1, "任务真实落库")

    st, r = http("POST", "/agent/todos", {"action": "delete", "id": tid})
    check(st == 200 and r.get("ok") is True, "POST delete 删除任务", str(r)[:120])
    st, r = http("POST", "/agent/todos", {"action": "delete", "id": tid})
    check(st == 404 and r.get("ok") is False, "重复 delete -> 404", str(st))
    st, r = http("GET", "/agent/todos?case_id=" + CASE1)
    check(st == 200 and r.get("count") == 0, "删除后列表为空", "count=%s" % r.get("count"))


def test_roles_and_usage():
    print("== C/B. 角色路由 / 用量记录 / 预算 ==")
    st, cfg = http("GET", "/config/ai")
    models = cfg.get("models") or {}
    default_model = models.get("default", "")
    check(st == 200 and cfg.get("ok") is True and bool(default_model) and "chat" in models
          and isinstance(models.get("overrides"), dict),
          "GET /config/ai 返回 models 角色解析与 overrides", str(models)[:160])

    st, r = http("POST", "/config/ai", {"roles": {"chat": "mock-role-chat"}})
    models2 = r.get("models") or {}
    check(st == 200 and r.get("ok") is True and r.get("updated") == 1
          and models2.get("chat") == "mock-role-chat"
          and (models2.get("overrides") or {}).get("chat") == "mock-role-chat",
          "POST /config/ai 设置 chat 角色模型", str(r)[:160])
    con = db()
    row = con.execute("SELECT v FROM app_settings WHERE k='ai_model_chat'").fetchone()
    con.close()
    check(row is not None and row[0] == "mock-role-chat", "ai_model_chat 真实写入 app_settings")

    with _mock_lock:
        _mock_models.clear()
    st, r = http("POST", "/agent/chat", {"text": "你好，请总结案件", "case_id": CASE1, "session_id": SESSION1})
    check(st == 200 and r.get("ok") is True and "模拟回复" in (r.get("reply") or ""),
          "POST /agent/chat 走 mock LLM 返回回复", "%s %s" % (st, str(r)[:120]))
    with _mock_lock:
        used_models = [x["model"] for x in _mock_models]
    check(used_models == ["mock-role-chat"], "按角色 chat 选择覆写模型", str(used_models))

    st, u = http("GET", "/agent/usage?case_id=" + CASE1)
    s = u.get("summary") or {}
    rows = u.get("usage") or []
    check(st == 200 and u.get("ok") is True and s.get("calls", 0) >= 1
          and s.get("prompt_tokens") == 111 and s.get("completion_tokens") == 222 and s.get("total_tokens") == 333,
          "GET /agent/usage 记录真实 usage 111/222/333", str(s)[:160])
    first = rows[0] if rows else {}
    check(first.get("model") == "mock-role-chat" and first.get("role") == "chat"
          and first.get("estimated") is False and first.get("ok") is True,
          "usage 明细 model/role/estimated=false", str(first)[:160])

    st, r = http("POST", "/config/ai", {"roles": {"chat": ""}})
    check(st == 200 and r.get("ok") is True and ((r.get("models") or {}).get("overrides") or {}).get("chat") == ""
          and (r.get("models") or {}).get("chat") == default_model,
          "清空角色覆写后回退默认模型", str(r.get("models"))[:160])
    with _mock_lock:
        _mock_models.clear()
    st, r = http("POST", "/agent/chat", {"text": "再问一次", "case_id": CASE1, "session_id": SESSION1})
    with _mock_lock:
        used_models = [x["model"] for x in _mock_models]
    check(st == 200 and used_models == [default_model], "未覆写角色时使用默认模型", str(used_models))
    check(http("GET", "/agent/usage?case_id=%s&from=2100-01-01" % CASE1)[1].get("summary", {}).get("calls") == 0,
          "GET /agent/usage from 过滤生效")

    # 预算：CASE2 每日最多 1 次调用
    st, r = http("POST", "/agent/budgets", {"scope": CASE2, "role": "*", "max_calls": 1, "max_tokens": 0})
    check(st == 200 and r.get("ok") is True, "POST /agent/budgets 设置 max_calls=1", str(r)[:120])
    st, b = http("GET", "/agent/budgets")
    check(st == 200 and any(x.get("scope") == CASE2 for x in (b.get("budgets") or [])), "GET /agent/budgets 列出预算")
    with _mock_lock:
        _mock_models.clear()
    st, r = http("POST", "/agent/chat", {"text": "预算内第一次", "case_id": CASE2, "session_id": SESSION2})
    check(st == 200 and r.get("ok") is True, "预算内第 1 次调用成功", "%s %s" % (st, str(r)[:120]))
    st, r = http("POST", "/agent/chat", {"text": "预算外第二次", "case_id": CASE2, "session_id": SESSION2})
    msg = r.get("message", "")
    check(st == 500 and "预算超限" in msg, "超预算调用被拒绝并提示预算超限", "%s %s" % (st, msg[:120]))
    with _mock_lock:
        n_calls = len(_mock_models)
    check(n_calls == 1, "被拒绝的超预算调用未发出 LLM 请求", "mock_calls=%d" % n_calls)
    st, u = http("GET", "/agent/usage?case_id=" + CASE2)
    check((u.get("summary") or {}).get("calls") == 1, "被拒绝调用未计入 usage 调用次数", str(u.get("summary")))
    con = db()
    n_audit = con.execute("SELECT COUNT(*) FROM audit_events WHERE action='AI_BUDGET_EXCEEDED' AND resource_id=?",
                          (CASE2,)).fetchone()[0]
    con.close()
    check(n_audit >= 1, "超预算拒绝写入审计 AI_BUDGET_EXCEEDED", "n=%d" % n_audit)
    st, r = http("POST", "/agent/budgets", {"action": "delete", "scope": CASE2, "role": "*"})
    check(st == 200 and r.get("ok") is True, "删除预算成功")
    st, r = http("POST", "/agent/chat", {"text": "删除预算后第三次", "case_id": CASE2, "session_id": SESSION2})
    check(st == 200 and r.get("ok") is True, "删除预算后恢复调用", "%s %s" % (st, str(r)[:100]))
    # 清理角色覆写
    http("POST", "/config/ai", {"roles": {"chat": ""}})


def test_events_stream():
    print("== D. /agent/events/stream ==")
    con = db()
    before = con.execute("SELECT COALESCE(MAX(seq),0) FROM event_stream").fetchone()[0]
    con.execute("INSERT INTO event_stream(type,payload,created_at) VALUES(?,?,?)",
                ("harness.test", json.dumps({"tag": EV_TAG}, ensure_ascii=False), now_local()))
    con.commit()
    ev_seq = con.execute("SELECT MAX(seq) FROM event_stream WHERE payload LIKE ?", ("%" + EV_TAG + "%",)).fetchone()[0]
    con.close()

    st, hdr, raw = http_raw("GET", "/agent/events/stream?since=%d&limit=10" % before)
    text = raw.decode("utf-8", errors="replace")
    lines = [ln for ln in text.splitlines() if ln.strip()]
    ev = None
    end = None
    for ln in lines:
        try:
            obj = json.loads(ln)
            if obj.get("type") == "harness.test":
                ev = obj
            if obj.get("type") == "end":
                end = obj
        except Exception:
            pass
    check(st == 200 and "ndjson" in (hdr.get("Content-Type") or hdr.get("content-type", "")),
          "ndjson 流返回 200 + content-type", str(hdr.get("Content-Type")))
    check(ev is not None and ev.get("seq") == ev_seq and (ev.get("payload") or {}).get("tag") == EV_TAG,
          "增量事件按 seq 推送且 payload 解析", str(ev)[:140])
    check(end is not None and end.get("last_seq") == ev_seq, "流以 end 帧收尾并报告 last_seq", str(end))
    check(len(lines) >= 2 and len(lines) <= 11, "limit=10 生效且行数合理", "lines=%d" % len(lines))

    st, hdr, raw = http_raw("GET", "/agent/events/stream?since=%d&limit=10&format=sse" % before)
    stext = raw.decode("utf-8", errors="replace")
    check(st == 200 and "text/event-stream" in (hdr.get("Content-Type") or hdr.get("content-type", "")),
          "SSE 流返回 text/event-stream", str(hdr.get("Content-Type")))
    check(("id: %d" % ev_seq) in stext and "data: " in stext and "event: end" in stext
          and ('"last_seq":%d' % ev_seq) in stext,
          "SSE 帧含 id/event/data/end", stext[-120:].replace("\n", "|"))

    st, r = http("GET", "/agent/events/stream?since=abc")
    check(st == 400 and r.get("ok") is False, "非法 since -> 400", str(st))


def test_resume():
    print("== E. /agent/run/resume ==")
    def fn(con):
        now = now_local()
        con.execute("DELETE FROM agent_run_steps WHERE run_id=?", (RUN_ID,))
        con.execute("DELETE FROM agent_runs WHERE run_id=?", (RUN_ID,))
        con.execute(
            "INSERT INTO agent_runs(run_id,case_id,trigger,trigger_key,status,budget_ms,deadline_at,error,"
            "created_at,started_at,finished_at,agent_codes,reason) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
            (RUN_ID, CASE1, "test", "tk_" + RUN_ID, "failed", 30000, "", "simulated crash",
             now, now, now, "deadline", "harness resume test"))
        con.execute(
            "INSERT INTO agent_run_steps(run_id,step_key,agent_code,status,attempt,checkpoint,input_summary,"
            "output_summary,error,started_at,finished_at) VALUES(?,?,?,?,?,?,?,?,?,?,?)",
            (RUN_ID, "s01_deadline", "deadline", "failed", 1, "failed", "", "", "simulated crash", now, now))
    db_exec_retry(fn)

    st, r = http("POST", "/agent/run/resume", {"run_id": RUN_ID})
    steps = r.get("steps") or []
    step0 = steps[0] if steps else {}
    check(st == 200 and r.get("ok") is True and r.get("resumed") is True and r.get("status") == "done",
          "failed run 恢复并执行完成", str(r)[:160])
    check(step0.get("step_key") == "s01_deadline" and step0.get("status") == "done" and step0.get("attempt") == 2,
          "中断 step 重跑完成且 attempt 递增为 2", str(step0)[:160])
    con = db()
    srow = con.execute("SELECT status,attempt FROM agent_run_steps WHERE run_id=? AND step_key='s01_deadline'",
                       (RUN_ID,)).fetchone()
    con.close()
    check(srow is not None and srow["status"] == "done" and srow["attempt"] == 2, "resume 结果真实落库")

    st, r = http("POST", "/agent/run/resume", {"run_id": RUN_ID})
    check(st == 200 and r.get("ok") is True and r.get("idempotent") is True and r.get("resumed") is False
          and r.get("status") == "done", "重复 resume 幂等返回当前状态", str(r)[:160])
    st, r = http("POST", "/agent/run/resume", {"run_id": "run_no_such_" + TS})
    check(st == 200 and r.get("ok") is False and r.get("found") is False, "不存在 run 返回 found=false", str(r)[:120])
    st, r = http("POST", "/agent/run/resume", {})
    check(st == 400 and r.get("ok") is False, "缺少 run_id -> 400", str(st))


def test_token_rotate():
    global TOKEN
    print("== F2. /system/token/rotate ==")
    old = TOKEN
    st, r = http("POST", "/system/token/rotate", {})
    nt = r.get("token", "")
    check(st == 200 and r.get("ok") is True and len(nt) == 32 and nt != old, "轮换返回新 32 hex 令牌", "len=%d" % len(nt))
    con = db()
    row = con.execute("SELECT v FROM app_settings WHERE k='sync_token'").fetchone()
    con.close()
    check(row is not None and row[0] == nt, "新令牌写入 app_settings.sync_token")
    st_old, _ = http("GET", "/capabilities", token=old)
    check(st_old == 401, "旧令牌立即失效 -> 401", str(st_old))
    TOKEN = nt
    st_new, _ = http("GET", "/capabilities")
    check(st_new == 200, "新令牌访问正常 -> 200", str(st_new))
    con = db()
    n_audit = con.execute("SELECT COUNT(*) FROM audit_events WHERE action='SYNC_TOKEN_ROTATED'").fetchone()[0]
    con.close()
    check(n_audit >= 1, "轮换写入审计 SYNC_TOKEN_ROTATED")
    # 恢复原令牌，避免影响后续测试/已有客户端
    def fn(con):
        con.execute("INSERT INTO app_settings(k,v) VALUES('sync_token',?) "
                    "ON CONFLICT(k) DO UPDATE SET v=excluded.v", (ORIG_TOKEN,))
    db_exec_retry(fn)
    TOKEN = ORIG_TOKEN
    st_back, _ = http("GET", "/capabilities")
    check(st_back == 200, "恢复原令牌后访问正常", str(st_back))


def test_hmac():
    print("== F1. /system/hmac ==")
    st, r = http("GET", "/system/hmac")
    check(st == 200 and r.get("enabled") is False, "GET /system/hmac 初始 disabled", str(r)[:100])
    st, r = http("POST", "/system/hmac", {"action": "enable"})
    key = r.get("key", "")
    check(st == 200 and r.get("ok") is True and r.get("enabled") is True and r.get("generated") is True
          and len(key) == 64, "enable 生成 64hex 密钥并启用", str(r)[:120])
    st, r = http("GET", "/system/hmac")
    check(st == 200 and r.get("enabled") is True and r.get("key_set") is True and "key" not in r,
          "状态显示 enabled/key_set 且不泄露密钥", str(r)[:120])
    st, r = http("POST", "/agent/todos", {"title": "未签名"})
    check(st == 401 and "HMAC" in (r.get("message") or ""), "启用后未签名 POST -> 401", "%s %s" % (st, r.get("message")))
    st, r = signed_post("/agent/todos", {"case_id": CASE1, "title": "签名任务"}, key)
    tid = (r.get("todo") or {}).get("id", "")
    check(st == 200 and r.get("ok") is True and bool(tid), "合法 HMAC 签名 POST 通过", str(r)[:120])
    st, r = signed_post("/agent/todos", {"title": "坏签名"}, key, bad_sig=True)
    check(st == 401, "篡改签名 -> 401", str(st))
    st, r = signed_post("/agent/todos", {"title": "过期"}, key, ts=int(time.time()) - 400)
    check(st == 401, "时间戳超出 300s 窗口 -> 401", str(st))
    # F1b：桌面 WebView 场景（CDP 驱动真实页面，经宿主消息桥 sync.sign 自动签名）
    try:
        test_hmac_desktop()
    except Exception as e:
        check(False, "桌面 WebView HMAC 场景执行异常", str(e)[:160])
    st, r = signed_post("/system/hmac", {"action": "disable"}, key)
    check(st == 200 and r.get("ok") is True and r.get("enabled") is False, "签名关闭 HMAC 成功", str(r)[:100])
    st, r = http("POST", "/agent/todos", {"action": "delete", "id": tid})
    check(st == 200 and r.get("ok") is True, "关闭后未签名 POST 恢复正常", str(r)[:100])
    con = db()
    row = con.execute("SELECT v FROM app_settings WHERE k='hmac_enabled'").fetchone()
    con.close()
    check(row is None or row[0] != "1", "关闭后 hmac_enabled != 1")


def cdp_eval_js(expr, timeout=25):
    """通过 WebView2 CDP 在真实桌面页面执行 JS（需 XIZHAO_DEBUG=1 开启 9223 调试端口）。"""
    import websocket
    tgt = None
    t0 = time.time()
    while time.time() - t0 < 20:
        try:
            with urllib.request.urlopen("http://127.0.0.1:9223/json/list", timeout=2) as r:
                arr = json.loads(r.read().decode("utf-8"))
            for t in arr:
                if t.get("type") == "page" and "app.local" in (t.get("url") or ""):
                    tgt = t
                    break
            if tgt:
                break
        except Exception:
            pass
        time.sleep(0.5)
    if not tgt:
        raise AssertionError("WebView2 CDP target not found (9223)")
    ws = websocket.create_connection(tgt["webSocketDebuggerUrl"], timeout=timeout)
    seq = [0]

    def call(method, params):
        seq[0] += 1
        i = seq[0]
        ws.send(json.dumps({"id": i, "method": method, "params": params}))
        while True:
            m = json.loads(ws.recv())
            if m.get("id") == i:
                return m

    try:
        call("Runtime.enable", {})
        t1 = time.time()
        while time.time() - t1 < 20:
            r = call("Runtime.evaluate", {
                "expression": "typeof bridge !== 'undefined' && typeof bridge.call === 'function' && typeof window.xzSignHeaders === 'function'",
                "returnByValue": True})
            v = r.get("result", {}).get("result", {}).get("value")
            if v:
                break
            time.sleep(0.4)
        r = call("Runtime.evaluate", {"expression": expr, "returnByValue": True, "awaitPromise": True})
        res = r.get("result", {})
        if "exceptionDetails" in res:
            raise RuntimeError(str(res["exceptionDetails"])[:300])
        return res.get("result", {}).get("value")
    finally:
        try:
            ws.close()
        except Exception:
            pass


def test_hmac_desktop():
    print("== F1b. 桌面 WebView HMAC 签名（CDP 真实页面 + sync.sign 桥） ==")
    expr = (
        "(async()=>{try{"
        "const lgRaw = await bridge.call('auth.login','admin','Admin@123456');"
        "let lg={}; try{lg=JSON.parse(lgRaw)}catch(e){}"
        "const tk = await bridge.call('sync.token');"
        "const body = JSON.stringify({case_id:%s,title:'desktop-hmac-sign'});"
        "const sh = await window.xzSignHeaders('POST','/agent/todos', body);"
        "const h1 = Object.assign({'Content-Type':'application/json','X-Sync-Token':tk}, sh);"
        "const r1 = await fetch('http://127.0.0.1:8766/agent/todos',{method:'POST',headers:h1,body});"
        "const t1 = await r1.text();"
        "const r2 = await fetch('http://127.0.0.1:8766/agent/todos',{method:'POST',"
        "headers:{'Content-Type':'application/json','X-Sync-Token':tk},body});"
        "const t2 = await r2.text();"
        "return JSON.stringify({loginOk:lg&&lg.ok===true, role:lg&&lg.role,"
        "display:lg&&lg.display_name,"
        "ts:sh&&sh['X-Xz-Timestamp'], sigLen:(sh&&sh['X-Xz-Signature'])?sh['X-Xz-Signature'].length:0,"
        "signedStatus:r1.status, unsignedStatus:r2.status,"
        "signedOk:(()=>{try{return JSON.parse(t1).ok===true}catch(e){return false}})(),"
        "unsignedHasHmac:t2.indexOf('HMAC')>=0});"
        "}catch(e){return 'ERR:'+e.message;}})()"
    ) % json.dumps(CASE1)
    raw = cdp_eval_js(expr)
    d = {}
    if raw and isinstance(raw, str) and not raw.startswith("ERR"):
        try:
            d = json.loads(raw)
        except Exception:
            d = {}
    check(d.get("loginOk") is True and d.get("role") == "admin" and bool(d.get("display")),
          "桌面桥 auth.login 返回 ok+role=admin+display_name", str(raw)[:140])
    check(bool(d.get("ts")) and d.get("sigLen") == 64,
          "桌面桥 sync.sign 返回时间戳与 64hex 签名（不暴露密钥）", str(raw)[:160])
    check(d.get("signedStatus") == 200 and d.get("signedOk") is True,
          "启用 HMAC 后桌面 WebView 自动签名 POST 通过", str(raw)[:160])
    check(d.get("unsignedStatus") == 401 and d.get("unsignedHasHmac") is True,
          "同一桌面会话无签名 POST 被拒 401（HMAC）", str(raw)[:160])


def test_rbac():
    global AUTH_TOKENS
    print("== G. RBAC 多用户 / 会话 / 审批 ==")
    # 1) 管理员登录：响应包含 role 与会话令牌
    st, r = http("POST", "/auth/login", {"username": "admin", "password": "Admin@123456"})
    admin_tok = r.get("token", "")
    check(st == 200 and r.get("ok") is True and r.get("role") == "admin" and len(admin_tok) >= 32
          and bool(r.get("display_name")),
          "POST /auth/login 返回 role=admin 与会话令牌", str(r)[:120])
    if admin_tok:
        AUTH_TOKENS.append(admin_tok)
    st, r = http("POST", "/auth/login", {"username": "admin", "password": "wrong-pass"})
    check(st == 401 and r.get("ok") is False, "错误密码登录 -> 401", str(st))

    st, r = hsess("GET", "/auth/me", None, admin_tok)
    check(st == 200 and r.get("ok") is True and r.get("role") == "admin" and r.get("account") == "admin",
          "GET /auth/me 会话识别 admin 角色", str(r)[:120])

    st, r = hsess("GET", "/auth/users", None, admin_tok)
    users = r.get("users") or []
    adm = next((u for u in users if u.get("username") == "admin"), None)
    raw_users = json.dumps(r, ensure_ascii=False)
    check(st == 200 and adm is not None and adm.get("role") == "admin"
          and "salt" not in raw_users and "hash" not in raw_users,
          "GET /auth/users 列出 admin 且不泄露 salt/hash", str(r)[:140])

    # 2) 新建 operator / viewer 用户
    st, r = hsess("POST", "/auth/users/save", {
        "username": RB_OP, "password": RB_PWD, "role": "operator", "display_name": "测试办案员"}, admin_tok)
    check(st == 200 and r.get("ok") is True and r.get("created") is True and r.get("role") == "operator",
          "创建 operator 用户", str(r)[:120])
    st, r = hsess("POST", "/auth/users/save", {
        "username": RB_VIEW, "password": RB_PWD, "role": "viewer", "display_name": "测试只读员"}, admin_tok)
    check(st == 200 and r.get("ok") is True and r.get("role") == "viewer",
          "创建 viewer 用户", str(r)[:120])
    st, r = hsess("POST", "/auth/users/save", {
        "username": "rbac_bad_%s" % TS, "password": RB_PWD, "role": "superuser"}, admin_tok)
    check(st == 400 and r.get("ok") is False, "非法角色 -> 400", str(st))
    # 验证密码非明文存储（PBKDF2 加盐哈希）
    con = db()
    row = con.execute("SELECT salt,hash FROM users WHERE account=?", (RB_OP,)).fetchone()
    con.close()
    check(row is not None and len(row["salt"] or "") == 32 and len(row["hash"] or "") == 64
          and row["hash"] != RB_PWD,
          "新用户密码以 32hex 盐 + 64hex PBKDF2 哈希存储（非明文）", str(row is not None))

    # 3) 角色登录
    st, r = http("POST", "/auth/login", {"username": RB_OP, "password": RB_PWD})
    op_tok = r.get("token", "")
    check(st == 200 and r.get("ok") is True and r.get("role") == "operator" and len(op_tok) >= 32,
          "operator 登录返回 role=operator", str(r)[:120])
    if op_tok:
        AUTH_TOKENS.append(op_tok)
    st, r = http("POST", "/auth/login", {"username": RB_VIEW, "password": RB_PWD})
    view_tok = r.get("token", "")
    check(st == 200 and r.get("ok") is True and r.get("role") == "viewer" and len(view_tok) >= 32,
          "viewer 登录返回 role=viewer", str(r)[:120])
    if view_tok:
        AUTH_TOKENS.append(view_tok)

    # 4) viewer 只读
    st, r = hsess("GET", "/capabilities", None, view_tok)
    check(st == 200 and r.get("ok") is True, "viewer 读取 GET /capabilities 允许", str(st))
    st, r = hsess("POST", "/agent/todos", {"case_id": CASE1, "title": "viewer-write"}, view_tok)
    check(st == 403 and r.get("ok") is False and r.get("code") == "E_RBAC_FORBIDDEN",
          "viewer POST 写接口被拒 403 JSON", "%s %s" % (st, r.get("code")))
    st, r = hsess("GET", "/auth/users", None, view_tok)
    check(st == 403 and r.get("code") == "E_RBAC_FORBIDDEN", "viewer 访问用户管理 -> 403", str(st))
    st, r = hsess("POST", "/auth/approvals", {"target_action": "system.restore", "case_id": CASE1}, view_tok)
    check(st == 403, "viewer 提交审批 -> 403", str(st))

    # 5) operator 业务写可、系统管理接口禁
    st, r = hsess("POST", "/agent/todos", {"case_id": CASE1, "title": "operator-write"}, op_tok)
    op_todo = (r.get("todo") or {}).get("id", "")
    check(st == 200 and r.get("ok") is True and op_todo, "operator 业务写 POST /agent/todos 允许", str(r)[:120])
    con = db()
    old_tok_row = con.execute("SELECT v FROM app_settings WHERE k='sync_token'").fetchone()
    con.close()
    st, r = hsess("POST", "/system/token/rotate", {}, op_tok)
    check(st == 403 and r.get("code") == "E_RBAC_FORBIDDEN", "operator 禁止 /system/token/rotate -> 403", str(st))
    con = db()
    new_tok_row = con.execute("SELECT v FROM app_settings WHERE k='sync_token'").fetchone()
    con.close()
    check(old_tok_row and new_tok_row and old_tok_row[0] == new_tok_row[0], "被拒轮换未改动 sync_token")
    st, r = hsess("POST", "/system/hmac", {"action": "enable"}, op_tok)
    check(st == 403, "operator 禁止 /system/hmac 配置 -> 403", str(st))
    st, r = hsess("GET", "/system/hmac", None, op_tok)
    check(st == 200 and r.get("enabled") is False, "operator 允许读取 /system/hmac 状态", str(st))
    st, r = hsess("POST", "/system/restore", {"path": "x", "confirm": True}, op_tok)
    check(st == 403, "operator 禁止 /system/restore -> 403", str(st))
    st, r = hsess("POST", "/auth/users/save", {"username": RB_OP, "role": "admin"}, op_tok)
    check(st == 403, "operator 禁止用户管理 -> 403", str(st))

    # 6) 审批基础：operator 提交 -> admin 审批 -> 执行受控
    st, r = hsess("POST", "/auth/approvals", {
        "target_action": "system.restore", "case_id": CASE1,
        "payload": {"path": "nonexistent-for-approval.db"}}, op_tok)
    aid = r.get("id", "")
    if aid:
        APPROVAL_IDS.append(aid)
    check(st == 200 and r.get("ok") is True and r.get("status") == "pending"
          and r.get("requested_by") == RB_OP,
          "operator 提交待审批记录（pending）", str(r)[:140])
    st, r = hsess("POST", "/auth/approvals", {
        "target_action": "case.delete", "case_id": CASE1, "payload": {"case_id": CASE1}}, op_tok)
    aid2 = r.get("id", "")
    if aid2:
        APPROVAL_IDS.append(aid2)
    check(st == 200 and r.get("ok") is True, "operator 提交第二个审批（case.delete）", str(r)[:100])
    st, r = hsess("POST", "/auth/approvals", {"action": "review", "id": aid, "approve": True}, op_tok)
    check(st == 403, "operator 不能审批自己的申请 -> 403", str(st))
    st, r = hsess("GET", "/auth/approvals?status=pending&case_id=" + CASE1, None, admin_tok)
    pend = r.get("approvals") or []
    check(st == 200 and any(a.get("id") == aid for a in pend), "GET /auth/approvals 按状态/案件过滤命中", "count=%s" % r.get("count"))
    st, r = hsess("POST", "/auth/approvals", {"action": "review", "id": aid, "approve": True, "note": "同意"}, admin_tok)
    check(st == 200 and r.get("ok") is True and r.get("status") == "approved" and r.get("reviewed_by") == "admin",
          "admin 审批通过 -> approved", str(r)[:120])
    st, r = hsess("POST", "/auth/approvals", {"action": "review", "id": aid, "approve": False}, admin_tok)
    check(st == 400 and r.get("ok") is False, "重复审批已处理记录 -> 400", str(st))
    st, r = hsess("POST", "/auth/approvals", {"action": "review", "id": aid2, "approve": True}, admin_tok)
    check(st == 200 and r.get("status") == "approved", "admin 审批第二个记录通过", str(r)[:100])
    st, r = hsess("POST", "/auth/approvals", {"action": "execute", "id": aid2}, admin_tok)
    check(st == 400 and r.get("code") == "E_APPROVAL_NOT_AUTOMATED",
          "已批准但未接入自动执行的动作返回明确提示", "%s %s" % (st, r.get("code")))
    st, r = hsess("POST", "/auth/approvals", {"action": "execute", "id": aid}, op_tok)
    check(st == 403, "operator 不能执行审批 -> 403", str(st))

    # 7) 修改自己密码 / 管理员重置密码 / 禁用 / 角色变更使会话失效
    st, r = hsess("POST", "/auth/password", {"old_password": RB_PWD, "new_password": RB_NEWPWD}, op_tok)
    check(st == 200 and r.get("ok") is True, "operator 修改自己密码成功", str(r)[:100])
    st, r = http("POST", "/auth/login", {"username": RB_OP, "password": RB_PWD})
    check(st == 401, "旧密码登录失败 -> 401", str(st))
    st, r = http("POST", "/auth/login", {"username": RB_OP, "password": RB_NEWPWD})
    check(st == 200 and r.get("role") == "operator", "新密码登录成功且角色保持 operator", str(r)[:100])
    if r.get("token"):
        AUTH_TOKENS.append(r["token"])
    st, r = hsess("POST", "/auth/users/save", {"username": RB_OP, "password": RB_PWD}, admin_tok)
    check(st == 200 and r.get("ok") is True and r.get("role") == "operator", "管理员重置 operator 密码（保持角色）", str(r)[:100])
    st, r = hsess("POST", "/auth/users/save", {"username": RB_VIEW, "disabled": True}, admin_tok)
    check(st == 200 and r.get("disabled") is True, "管理员禁用 viewer 账号", str(r)[:100])
    st, r = http("POST", "/auth/login", {"username": RB_VIEW, "password": RB_PWD})
    check(st == 401, "禁用账号登录被拒 -> 401", str(st))
    # 角色降级使现有 HTTP 会话失效
    st, r = http("POST", "/auth/login", {"username": RB_OP, "password": RB_PWD})
    op_tok2 = r.get("token", "")
    if op_tok2:
        AUTH_TOKENS.append(op_tok2)
    st, r = hsess("POST", "/auth/users/save", {"username": RB_OP, "role": "viewer"}, admin_tok)
    check(st == 200 and r.get("role") == "viewer", "管理员将 operator 降级为 viewer", str(r)[:100])
    st, _ = hsess("GET", "/capabilities", None, op_tok2)
    check(st == 401, "角色变更后旧会话即时失效 -> 401", str(st))
    st, r = http("POST", "/auth/login", {"username": RB_OP, "password": RB_PWD})
    if r.get("token"):
        AUTH_TOKENS.append(r["token"])
    check(st == 200 and r.get("role") == "viewer", "重新登录后角色为 viewer", str(r)[:100])

    # 8) 删除用户与审计
    st, r = hsess("POST", "/auth/users/delete", {"username": RB_VIEW}, admin_tok)
    check(st == 200 and r.get("ok") is True, "管理员删除 viewer 用户", str(r)[:100])
    st, r = hsess("POST", "/auth/users/delete", {"username": "admin"}, admin_tok)
    check(st == 400 and r.get("ok") is False, "不能删除当前登录/最后一个管理员", str(r)[:100])
    con = db()
    audits = {x[0] for x in con.execute(
        "SELECT DISTINCT action FROM audit_events WHERE action IN "
        "('LOGIN','USER_CREATED','USER_UPDATED','USER_DELETED','APPROVAL_CREATED',"
        "'APPROVAL_APPROVED','RBAC_DENIED','PASSWORD_CHANGED','LOGIN_FAILED')")}
    con.close()
    need = {"LOGIN", "USER_CREATED", "USER_UPDATED", "USER_DELETED", "APPROVAL_CREATED",
            "APPROVAL_APPROVED", "RBAC_DENIED", "PASSWORD_CHANGED"}
    check(need.issubset(audits), "RBAC 全部关键操作写入审计", str(sorted(need - audits)))


def test_fail_limit():
    print("== F3. 敏感接口失败限流 ==")
    http("GET", "/capabilities")  # 合法请求重置计数
    # 缺少令牌：明确 401 提示，且连续多次也不计入失败限流
    for _ in range(7):
        st, r = http("GET", "/capabilities", token=False)
    check(st == 401 and "缺少同步令牌" in (r.get("message") or "") and r.get("code") == "E_TOKEN_REQUIRED",
          "缺少 X-Sync-Token -> 401 且提示可操作（不计限流）",
          "%s %s" % (st, (r.get("message") or "")[:60]))
    codes = []
    for i in range(5):
        st, _ = http("GET", "/capabilities", token="bad-token-%d" % i)
        codes.append(st)
    check(codes == [401] * 5, "连续 5 次错误令牌均返回 401（此前 7 次缺令牌未计数）", str(codes))
    st, _, raw = http_raw("GET", "/capabilities", None, token="bad-token-6")
    try:
        body429 = json.loads(raw.decode("utf-8")) if raw else {}
    except Exception:
        body429 = {}
    check(st == 429, "第 6 次错误令牌被限流 -> 429", str(st))
    st, hdr, _ = http_raw("GET", "/capabilities", None, token="bad-token-6b")
    ra = hdr.get("Retry-After") or hdr.get("retry-after") or ""
    check(st == 429 and ra.isdigit() and 1 <= int(ra) <= 60,
          "429 响应携带 Retry-After 剩余秒数", "st=%s Retry-After=%s" % (st, ra))
    check("秒后重试" in (body429.get("message") or "") and body429.get("code") == "E_AUTH_RATE_LIMITED"
          and isinstance(body429.get("retry_after"), int),
          "429 消息含 N 秒后重试与错误码", str(body429)[:140])
    st, _ = http("GET", "/ping", token=False)
    check(st == 200, "限流封禁期间 /ping 始终可用", str(st))
    st, _ = http("GET", "/capabilities")
    check(st == 200, "封禁期间合法令牌仍可立即访问并复位限流", str(st))
    st, _ = http("GET", "/capabilities", token="bad-token-7")
    check(st == 401, "复位后错误令牌恢复 401（非 429）", str(st))
    st, r = http("GET", "/capabilities", token="bad-token-8")
    check(st == 401 and r.get("code") == "E_TOKEN_INVALID" and "同步令牌校验失败" in (r.get("message") or ""),
          "错误令牌返回 E_TOKEN_INVALID 明确提示", "%s %s" % (st, (r.get("message") or "")[:50]))
    st, r = http("GET", "/capabilities", token=False)
    check(st == 401 and r.get("code") == "E_TOKEN_REQUIRED" and "缺少同步令牌" in (r.get("message") or ""),
          "缺令牌与错误令牌提示区分明确", "%s %s" % (st, (r.get("message") or "")[:50]))
    http("GET", "/capabilities")  # 复位


def main():
    global TOKEN
    proc = None
    server = None
    try:
        cleanup_rows()
        backup_and_prepare_settings()
        setup_fixtures()
        server = ThreadingHTTPServer(("127.0.0.1", MOCK_PORT), MockLLM)
        t = threading.Thread(target=server.serve_forever, daemon=True)
        t.start()
        proc = launch()
        TOKEN = load_token()
        check(bool(TOKEN), "sync_token loaded", "len=%d" % len(TOKEN))
        test_capabilities_and_auth()
        test_todos()
        test_roles_and_usage()
        test_events_stream()
        test_resume()
        test_token_rotate()
        test_rbac()
        test_hmac()
        test_fail_limit()
    except Exception as e:
        import traceback
        traceback.print_exc()
        check(False, "测试执行异常", str(e))
    finally:
        stop(proc)
        if server is not None:
            try:
                server.shutdown()
                server.server_close()
            except Exception:
                pass
        cleanup_rows()
        restore_settings()
        # 恢复后确认令牌一致
        try:
            cur = load_token()
            print("settings restored (sync_token restored=%s)" % ("yes" if cur == ORIG_TOKEN else "no"))
        except Exception as e:
            print("post-check error:", e)
    print("\nPASS %d, FAIL %d, SKIP 0" % (_pass, _fail))
    return 0 if _fail == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
