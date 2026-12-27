#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""犀照 × openJiuwen 生态适配桥（xizhao_bridge.py）

把犀照本机 8766 主 API（案件、Agent 对话、反思复核、办案待办、用量）封装为
openJiuwen agent-core / JiuwenSwarm 可注册的 Function-Calling 工具，
并提供「卷宗六维审查」Leader + Teammates 风格的多角色协作演示（与 Agentic Hub
SwarmSkill `dossier-six-dim-review` 的角色定义一致）。

设计要点：
- 仅依赖 Python 3.9+ 标准库，离线可用；不依赖 openJiuwen SDK 也能独立运行自测。
- 若检测到 openjiuwen 运行环境（agent-core / jiuwenswarm），可通过
  `register_to_openjiuwen()` 钩子把本工具集注入（见函数注释，未安装 SDK 时安全跳过）。
- 所有请求走犀照本地服务：8766 主 API（X-Sync-Token / X-Auth-Token 鉴权）。

用法：
  python xizhao_bridge.py --self-test                 # 本地自测（内置 mock 服务，无需启动犀照）
  python xizhao_bridge.py --dump-schema tools_schema.json
  python xizhao_bridge.py --base http://127.0.0.1:8766 --sync-token <TOKEN> --demo-ping
  python xizhao_bridge.py --base http://127.0.0.1:8766 --user admin --password Admin@123456 \
        --swarm-review A2026-00001                  # Leader + 6 角色卷宗六维审查
  python xizhao_bridge.py --base http://127.0.0.1:8766 --user admin --password Admin@123456 \
        --chat "总结威海港口仓库盗窃案的证据缺口" --case-id A2026-00001
"""
from __future__ import annotations

import argparse
import json
import sys
import urllib.error
import urllib.parse
import urllib.request

__version__ = "1.0.0"
DEFAULT_BASE = "http://127.0.0.1:8766"

# 18 个业务 Agent 代码提示（与犀照「可执行能力」网格对应；具体 agent_code 以 /system 或前端配置为准）
AGENT_CODES = [
    "intake", "filing", "intel", "portrait", "scene", "reconstruct", "video", "edigital",
    "interrogation", "evidence", "finance", "property", "deadline", "document", "dossier",
    "supervision", "command", "training",
]

FUNCTION_TOOLS = [
    {
        "type": "function",
        "function": {
            "name": "xizhao_list_cases",
            "description": "列出犀照本机案件（GET /cases），返回案号、标题、类型、状态等。",
            "parameters": {
                "type": "object",
                "properties": {"limit": {"type": "integer", "minimum": 1, "maximum": 200, "default": 20}},
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "xizhao_case_overview",
            "description": "获取指定案件总览（GET /case/overview）：人员/证据/文书/期限计数与案件摘要。",
            "parameters": {
                "type": "object",
                "properties": {"case_id": {"type": "string", "description": "案件编号，如 A2026-00001"}},
                "required": ["case_id"],
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "xizhao_agent_chat",
            "description": "与犀照智能助手对话（POST /agent/chat），可携带 case_id 进入案件上下文；结果仅作办案辅助。",
            "parameters": {
                "type": "object",
                "properties": {
                    "message": {"type": "string", "description": "用户/角色指令"},
                    "case_id": {"type": "string", "description": "可选，案件编号"},
                    "session_id": {"type": "string", "description": "可选，会话 ID"},
                },
                "required": ["message"],
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "xizhao_agent_run",
            "description": "运行指定业务 Agent（POST /agent/run），如 证据审查、期限、文书、组卷等。",
            "parameters": {
                "type": "object",
                "properties": {
                    "agent_code": {"type": "string", "description": "Agent 代码（如 evidence / deadline / document / dossier）"},
                    "case_id": {"type": "string", "description": "案件编号"},
                    "input": {"type": "string", "description": "该 Agent 的输入说明"},
                },
                "required": ["agent_code", "case_id", "input"],
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "xizhao_reflect",
            "description": "对案件执行 AI 深度复核（POST /agent/reflect），生成复核记录与反思记忆。",
            "parameters": {
                "type": "object",
                "properties": {
                    "case_id": {"type": "string"},
                    "question": {"type": "string", "description": "复核关注点"},
                    "rounds": {"type": "integer", "minimum": 1, "maximum": 3, "default": 1},
                },
                "required": ["case_id", "question"],
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "xizhao_add_todo",
            "description": "为案件新增/更新办案待办（POST /agent/todos），待办会同步到闻简端。",
            "parameters": {
                "type": "object",
                "properties": {
                    "case_id": {"type": "string"},
                    "title": {"type": "string"},
                    "priority": {"type": "string", "enum": ["low", "normal", "high"], "default": "normal"},
                },
                "required": ["case_id", "title"],
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "xizhao_usage",
            "description": "查询案件 Agent 用量（GET /agent/usage）。",
            "parameters": {
                "type": "object",
                "properties": {"case_id": {"type": "string"}},
                "required": ["case_id"],
            },
        },
    },
]

# 卷宗六维审查 SwarmSkill 角色（与 ecosystem/contributions/swarm-skills/dossier-six-dim-review 对齐）
SIX_DIM_ROLES = [
    ("procedure-reviewer", "程序审查专家", "审查受立案、强制措施、告知、回避、律师会见等程序节点是否合法完备，标注瑕疵与对应法条。"),
    ("evidence-reviewer", "证据审查专家", "审查证据来源、提取固定、封存送检、告知与链条完整性，提示非法证据与瑕疵补正方向。"),
    ("deadline-reviewer", "期限审查专家", "核对传唤/拘留/逮捕/羁押/办案期限等节点是否存在超期风险，给出剩余时间与级别。"),
    ("document-reviewer", "文书审查专家", "审查法律文书要素完整性、编号连续性、事实一致性与签章送达规范。"),
    ("consistency-reviewer", "一致性审查专家", "比对人内矛盾、人际矛盾、供证矛盾与时空/轨迹冲突，区分真实冲突与表达差异。"),
    ("seven-w-reviewer", "七何要素审查专家", "按何时/何地/何人/何事/如何/为何/何果（七何要素）核查案情事实是否齐备、有无缺口。"),
]


class XizhaoError(RuntimeError):
    """犀照接口调用异常（含 HTTP 状态码与响应体摘要）。"""


class XizhaoClient:
    """犀照本机 API 客户端（urllib，标准库实现）。"""

    def __init__(self, base_url: str = DEFAULT_BASE, sync_token: str | None = None,
                 auth_token: str | None = None, timeout: float = 120.0):
        self.base_url = base_url.rstrip("/")
        self.sync_token = sync_token or ""
        self.auth_token = auth_token or ""
        self.timeout = timeout

    # ---------------- 基础 HTTP ----------------
    def _headers(self, with_auth: bool = True) -> dict:
        h = {"Content-Type": "application/json", "Accept": "application/json"}
        if with_auth and self.sync_token:
            h["X-Sync-Token"] = self.sync_token
        if with_auth and self.auth_token:
            h["X-Auth-Token"] = self.auth_token
            h["Authorization"] = "Bearer " + self.auth_token
        return h

    def request(self, method: str, path: str, params: dict | None = None,
                body: dict | None = None, with_auth: bool = True) -> dict:
        url = self.base_url + path
        if params:
            clean = {k: v for k, v in params.items() if v is not None}
            if clean:
                url += "?" + urllib.parse.urlencode(clean)
        data = json.dumps(body, ensure_ascii=False).encode("utf-8") if body is not None else None
        req = urllib.request.Request(url, data=data, method=method,
                                     headers=self._headers(with_auth))
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as r:
                raw = r.read().decode("utf-8", errors="replace")
        except urllib.error.HTTPError as e:
            raw = e.read().decode("utf-8", errors="replace") if hasattr(e, "read") else ""
            raise XizhaoError(f"HTTP {e.code} {method} {path}: {raw[:300]}") from e
        except urllib.error.URLError as e:
            raise XizhaoError(f"无法连接犀照服务 {url}: {e.reason}") from e
        if not raw.strip():
            return {}
        try:
            return json.loads(raw)
        except json.JSONDecodeError:
            return {"raw": raw}

    # ---------------- 业务接口 ----------------
    def login(self, username: str, password: str) -> str:
        # 犀照 /auth/login 同样要求 X-Sync-Token（此时尚无 auth_token，with_auth=True 只会附带同步令牌）
        r = self.request("POST", "/auth/login", body={"username": username, "password": password})
        tok = ""
        for k in ("token", "auth_token", "X-Auth-Token", "access_token"):
            if isinstance(r, dict) and r.get(k):
                tok = str(r[k]); break
        if not tok and isinstance(r, dict) and isinstance(r.get("data"), dict):
            for k in ("token", "auth_token", "access_token"):
                if r["data"].get(k):
                    tok = str(r["data"][k]); break
        if tok:
            self.auth_token = tok
        return tok

    def ping(self) -> dict:
        return self.request("GET", "/ping", with_auth=False)

    def list_cases(self, limit: int = 20) -> dict:
        return self.request("GET", "/cases", params={"limit": limit})

    def case_overview(self, case_id: str) -> dict:
        return self.request("GET", "/case/overview", params={"case_id": case_id})

    def agent_chat(self, message: str, case_id: str | None = None,
                   session_id: str | None = None) -> dict:
        # 犀照 /agent/chat 主字段为 text（message 为兼容别名）
        body = {"text": message, "message": message, "case_id": case_id, "session_id": session_id,
                "channel": "openjiuwen"}
        return self.request("POST", "/agent/chat", body=body)

    def agent_run(self, agent_code: str, case_id: str, input_text: str) -> dict:
        # 犀照 /agent/run 接收 agents 数组与 reason/trigger（对齐后端 HandleAgentRun）
        return self.request("POST", "/agent/run",
                            body={"case_id": case_id, "agents": [agent_code], "reason": input_text,
                                  "trigger": "openjiuwen"})

    def reflect(self, case_id: str, question: str, rounds: int = 1) -> dict:
        return self.request("POST", "/agent/reflect",
                            body={"case_id": case_id, "question": question, "rounds": rounds})

    def add_todo(self, case_id: str, title: str, priority: str = "normal") -> dict:
        return self.request("POST", "/agent/todos",
                            body={"case_id": case_id, "title": title, "priority": priority})

    def usage(self, case_id: str) -> dict:
        return self.request("GET", "/agent/usage", params={"case_id": case_id})


def extract_text(resp) -> str:
    """从犀照接口响应中提取可读文本（兼容不同字段命名）。"""
    if isinstance(resp, str):
        return resp
    if not isinstance(resp, dict):
        return str(resp)
    for k in ("reply", "answer", "content", "text", "output", "result", "message"):
        v = resp.get(k)
        if isinstance(v, str) and v.strip():
            return v
    for container in (resp.get("data"), resp.get("result")):
        if isinstance(container, dict):
            t = extract_text(container)
            if t:
                return t
        elif isinstance(container, str) and container.strip():
            return container
    return json.dumps(resp, ensure_ascii=False)[:4000]


class XizhaoToolkit:
    """面向 openJiuwen Function-Calling 的工具集（TOOLS 为 JSON Schema 定义）。"""

    TOOLS = FUNCTION_TOOLS

    def __init__(self, client: XizhaoClient):
        self.client = client

    def call(self, name: str, arguments: dict | str | None = None):
        args = arguments or {}
        if isinstance(args, str):
            args = json.loads(args or "{}")
        if name == "xizhao_list_cases":
            return self.client.list_cases(int(args.get("limit", 20)))
        if name == "xizhao_case_overview":
            return self.client.case_overview(args["case_id"])
        if name == "xizhao_agent_chat":
            return self.client.agent_chat(args["message"], args.get("case_id"), args.get("session_id"))
        if name == "xizhao_agent_run":
            return self.client.agent_run(args["agent_code"], args["case_id"], args["input"])
        if name == "xizhao_reflect":
            return self.client.reflect(args["case_id"], args["question"], int(args.get("rounds", 1)))
        if name == "xizhao_add_todo":
            return self.client.add_todo(args["case_id"], args["title"], args.get("priority", "normal"))
        if name == "xizhao_usage":
            return self.client.usage(args["case_id"])
        raise XizhaoError(f"未知工具: {name}")


def register_to_openjiuwen(agent, toolkit: XizhaoToolkit | None = None):
    """把犀照工具注入 openJiuwen agent-core / JiuwenSwarm 风格 Agent 的钩子。

    约定：若 agent 对象提供 register_tool(schema, executor) 或 add_tool 方法则逐个注册；
    未安装 openjiuwen（或对象不支持）时返回 False，由调用方改用 xizhao_bridge.TOOLS
    以 Function-Calling JSON Schema 方式直接传给任意 LLM Agent。
    """
    if toolkit is None:
        toolkit = XizhaoToolkit(XizhaoClient())
    reg = getattr(agent, "register_tool", None)
    if reg is None:
        reg = getattr(agent, "add_tool", None)
    if reg is None:
        return False
    for spec in toolkit.TOOLS:
        fn = spec["function"]
        reg(fn, lambda name=fn["name"], **kw: toolkit.call(name, kw))
    return True


def render_six_dim_report(case_id: str, findings: list[dict]) -> str:
    """Leader 汇总：把 6 个角色的审查结果整理为 Markdown 报告。"""
    lines = [f"# 卷宗六维审查报告 · 案件 {case_id}", "",
             "> 本报告由 openJiuwen Leader + 6 角色 Teammates 协作生成，结论仅作办案辅助，须经办案人员人工复核。", ""]
    for i, f in enumerate(findings, 1):
        lines.append(f"## {i}. {f['role_name']}（{f['role']}）")
        lines.append("")
        lines.append(f.get("text", "").strip() or "（无返回内容）")
        lines.append("")
    lines.append("---")
    lines.append("## 人工复核与处置建议")
    lines.append("- 对高严重度问题建立办案待办并指定责任人复核；")
    lines.append("- 所有结论引用须能回溯到原始卷宗材料或证据编号；")
    lines.append("- AI 输出不构成鉴定意见、起诉意见或定罪结论。")
    return "\n".join(lines)


def run_six_dim_review(client: XizhaoClient, case_id: str, write_todos: bool = False) -> dict:
    """Leader + Teammates：调用犀照 /agent/chat 按 6 个角色分别审查，再由 Leader 汇总。"""
    try:
        overview = client.case_overview(case_id)
        overview_txt = json.dumps(overview, ensure_ascii=False)[:3000]
    except XizhaoError as e:
        overview_txt = f"（案件总览获取失败：{e}）"
    findings = []
    for role, role_name, duty in SIX_DIM_ROLES:
        prompt = (
            f"【卷宗六维审查 · {role_name}】你是{role_name}。职责：{duty}\n"
            f"请基于案件 {case_id} 的卷宗与材料，仅输出本维度的审查发现（每条包含：条目、严重度 高/中/低、"
            f"依据/引用、整改建议、置信度），不要虚构不存在的材料或法条；如材料不足以判断请明确写“材料不足”。\n"
            f"案件总览摘要：{overview_txt}"
        )
        try:
            resp = client.agent_chat(prompt, case_id=case_id, session_id=f"six-dim-{case_id}-{role}")
            text = extract_text(resp)
        except XizhaoError as e:
            text = f"（该角色调用失败：{e}）"
        findings.append({"role": role, "role_name": role_name, "text": text})
        if write_todos:
            try:
                client.add_todo(case_id, f"复核{role_name}审查发现（AI 辅助，须人工确认）", "normal")
            except XizhaoError:
                pass
    report = render_six_dim_report(case_id, findings)
    return {"case_id": case_id, "leader": "xizhao-openjiuwen-bridge", "roles": [r[0] for r in SIX_DIM_ROLES],
            "findings": findings, "report_markdown": report}


# ============================ 自测（内置 mock 服务） ============================
def _self_test() -> int:
    import threading
    from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

    state = {"headers_ok": False, "chat_calls": 0, "todos": 0, "login": False}

    class H(BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def _send(self, obj):
            data = json.dumps(obj, ensure_ascii=False).encode("utf-8")
            self.send_response(200); self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data))); self.end_headers(); self.wfile.write(data)

        def _body(self):
            n = int(self.headers.get("Content-Length") or 0)
            return json.loads(self.rfile.read(n).decode("utf-8")) if n else {}

        def do_GET(self):
            if self.path.startswith("/ping"):
                return self._send({"ok": True, "service": "mock-xizhao"})
            if "X-Sync-Token" not in self.headers:
                self.send_response(401); self.end_headers(); return
            if self.path.startswith("/cases"):
                return self._send({"cases": [{"case_id": "A2026-00001", "title": "威海港口仓库盗窃案"}]})
            if self.path.startswith("/case/overview"):
                return self._send({"case_id": "A2026-00001", "evidence": 4, "documents": 2, "deadlines": 1})
            if self.path.startswith("/agent/usage"):
                return self._send({"case_id": "A2026-00001", "calls": 12})
            self._send({"ok": True})

        def do_POST(self):
            body = self._body()
            if self.path.startswith("/auth/login"):
                state["login"] = True
                return self._send({"token": "mock-auth-token", "role": "admin"})
            if self.headers.get("X-Auth-Token") != "mock-auth-token":
                self.send_response(401); self.end_headers(); return
            if self.path.startswith("/agent/chat"):
                state["chat_calls"] += 1
                state["headers_ok"] = bool(self.headers.get("X-Sync-Token"))
                return self._send({"reply": "MOCK[%s] 已完成审查发现（仅辅助）。" % (body.get("session_id") or "")})
            if self.path.startswith("/agent/todos"):
                state["todos"] += 1
                return self._send({"ok": True, "id": "T1"})
            if self.path.startswith("/agent/reflect"):
                return self._send({"ok": True, "reply": "已生成复核记录"})
            self._send({"ok": True})

    srv = ThreadingHTTPServer(("127.0.0.1", 0), H)
    port = srv.server_address[1]
    th = threading.Thread(target=srv.serve_forever, daemon=True); th.start()
    passed = 0

    def check(cond, msg):
        nonlocal passed
        if not cond:
            raise AssertionError("FAIL: " + msg)
        passed += 1

    try:
        c = XizhaoClient(f"http://127.0.0.1:{port}", sync_token="mock-sync", timeout=5)
        check(c.ping().get("ok") is True, "ping")
        tok = c.login("admin", "Admin@123456")
        check(tok == "mock-auth-token" and state["login"], "login")
        check(c.list_cases(5)["cases"][0]["case_id"] == "A2026-00001", "list_cases")
        check(c.case_overview("A2026-00001")["evidence"] == 4, "case_overview")
        tk = XizhaoToolkit(c)
        r = tk.call("xizhao_agent_chat", {"message": "你好", "case_id": "A2026-00001"})
        check("MOCK" in extract_text(r) and state["headers_ok"], "toolkit chat + token header")
        check(len(XizhaoToolkit.TOOLS) == 7, "7 tool specs")
        tk.call("xizhao_add_todo", {"case_id": "A2026-00001", "title": "复核证据链"})
        check(state["todos"] == 1, "add_todo")
        res = run_six_dim_review(c, "A2026-00001", write_todos=True)
        check(len(res["findings"]) == 6 and state["chat_calls"] == 7, "6 roles chat")
        check("卷宗六维审查报告" in res["report_markdown"], "report markdown")
        check(state["todos"] == 7, "todos written")
        check(register_to_openjiuwen(object(), tk) is False, "hook safe without sdk")
    finally:
        srv.shutdown()
    print(f"SELF-TEST PASS {passed} checks")
    return passed


def main(argv=None):
    ap = argparse.ArgumentParser(description="犀照 × openJiuwen 生态适配桥")
    ap.add_argument("--base", default=DEFAULT_BASE)
    ap.add_argument("--sync-token", default="")
    ap.add_argument("--user", default="")
    ap.add_argument("--password", default="")
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--dump-schema", metavar="PATH")
    ap.add_argument("--demo-ping", action="store_true")
    ap.add_argument("--chat", metavar="TEXT")
    ap.add_argument("--case-id", default="")
    ap.add_argument("--swarm-review", metavar="CASE_ID")
    ap.add_argument("--write-todos", action="store_true")
    ap.add_argument("--out", default="")
    a = ap.parse_args(argv)

    if a.self_test:
        _self_test(); return 0
    if a.dump_schema:
        json.dump({"tools": FUNCTION_TOOLS, "roles": [{"name": r, "display_name": n, "duty": d} for r, n, d in SIX_DIM_ROLES]},
                  open(a.dump_schema, "w", encoding="utf-8"), ensure_ascii=False, indent=1)
        print("schema ->", a.dump_schema); return 0

    client = XizhaoClient(a.base, sync_token=a.sync_token or None)
    if a.user and a.password:
        tok = client.login(a.user, a.password)
        print("login ok" if tok else "login returned no token (continue with sync token)")
    if a.demo_ping:
        print(json.dumps(client.ping(), ensure_ascii=False)); return 0
    if a.chat:
        r = client.agent_chat(a.chat, case_id=a.case_id or None)
        print(extract_text(r)); return 0
    if a.swarm_review:
        res = run_six_dim_review(client, a.swarm_review, write_todos=a.write_todos)
        if a.out:
            open(a.out, "w", encoding="utf-8").write(res["report_markdown"])
            print("report ->", a.out)
        else:
            print(res["report_markdown"])
        return 0
    ap.print_help()
    return 0


if __name__ == "__main__":
    sys.exit(main())
