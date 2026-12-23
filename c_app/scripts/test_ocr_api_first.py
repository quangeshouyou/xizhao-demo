#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""test_ocr_api_first.py - 卷宗页面解析 API-first OCR 真实验证

用 Python 启动本地 mock HTTP server 模拟桌面视觉 API（POST /vision/analyze），
验证 ocr_pages.py：
  1. 默认 OCR 策略为 api：PDF 文本层优先（pdftotext），扫描页用 pypdfium2 渲染后
     走 POST /vision/analyze mode=ocr → method=api_ocr / engine=vision_api；
  2. 图片直接压缩后走视觉 API → method=api_ocr；
  3. 请求头 X-Sync-Token 正确（--token / XIZHAO_SYNC_TOKEN / --db 读取 sync_token）；
  4. 503 / 401 / 超时 时 text 为空、needs_ocr=true、notes 明确，且不调用离线引擎；
  5. 大尺寸 PDF 页渲染最长边限制 ≤2500；
  6. --ocr off 不发送任何请求；--engine rapidocr 视为 offline 显式请求；
  7. 顶层 ocr_api_used / engines_used 字段正确，旧字段兼容。

输出 [PASS]/[FAIL]，全部通过退出码 0。
"""
import base64
import json
import os
import sqlite3
import struct
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

import test_ocr_upgrade as tou  # 复用 PDF/PNG 构造工具（不会执行其 main）


class Runner:
    def __init__(self):
        self.passed = 0
        self.failed = 0
        self.failures = []

    def section(self, name):
        print("\n=== %s ===" % name)

    def check(self, name, cond, detail=""):
        ok = bool(cond)
        if ok:
            self.passed += 1
            print("[PASS] %s" % name)
        else:
            self.failed += 1
            self.failures.append((name, detail))
            print("[FAIL] %s%s" % (name, (" | " + str(detail)) if detail else ""))
        return ok

    def finish(self):
        print("\n=== SUMMARY ===")
        print("passed=%d failed=%d" % (self.passed, self.failed))
        if self.failed:
            for name, detail in self.failures:
                print("  FAILED: %s | %s" % (name, detail))
            print("RESULT: FAIL")
            return 1
        print("RESULT: PASS")
        return 0


class MockVisionState:
    def __init__(self, mode="ok", expect_token=None, text="MOCK 视觉 OCR 文本 HELLO WORLD 第一页"):
        self.mode = mode
        self.expect_token = expect_token
        self.text = text
        self.requests = []
        self.lock = threading.Lock()


def make_handler(state):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass

        def _send(self, code, obj):
            data = json.dumps(obj, ensure_ascii=False).encode("utf-8")
            try:
                self.send_response(code)
                self.send_header("Content-Type", "application/json; charset=utf-8")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)
            except Exception:
                pass

        def do_POST(self):
            try:
                clen = int(self.headers.get("Content-Length") or "0")
            except Exception:
                clen = 0
            raw = self.rfile.read(clen) if clen > 0 else b""
            rec = {
                "path": self.path,
                "token": self.headers.get("X-Sync-Token"),
                "content_type": self.headers.get("Content-Type"),
                "body_len": len(raw),
                "json_ok": False,
                "mode": None,
                "mime": None,
                "image_bytes": 0,
                "image_magic": "",
                "image_dims": None,
                "case_id": None,
                "evidence_id": None,
            }
            try:
                body = json.loads(raw.decode("utf-8"))
                rec["json_ok"] = True
                rec["mode"] = body.get("mode")
                rec["mime"] = body.get("mime")
                rec["case_id"] = body.get("case_id")
                rec["evidence_id"] = body.get("evidence_id")
                img_b64 = body.get("image") or ""
                img = base64.b64decode(img_b64) if img_b64 else b""
                rec["image_bytes"] = len(img)
                if img.startswith(b"\x89PNG\r\n\x1a\n"):
                    rec["image_magic"] = "png"
                    if len(img) >= 24:
                        w, h = struct.unpack(">II", img[16:24])
                        rec["image_dims"] = (w, h)
                elif img.startswith(b"\xff\xd8\xff"):
                    rec["image_magic"] = "jpeg"
                elif img.startswith(b"GIF8"):
                    rec["image_magic"] = "gif"
                else:
                    rec["image_magic"] = "other"
            except Exception as e:
                rec["parse_error"] = str(e)
            with state.lock:
                state.requests.append(rec)

            if self.path != "/vision/analyze":
                self._send(404, {"ok": False, "message": "not found"})
                return
            if state.mode == "timeout":
                time.sleep(3.0)
                self._send(200, {"ok": True, "text": state.text})
                return
            if state.mode == "503":
                self._send(503, {"ok": False, "message": "未配置视觉服务（vision_base/vision_key）"})
                return
            if state.mode == "401":
                self._send(401, {"ok": False, "message": "令牌校验失败"})
                return
            if state.expect_token and rec["token"] != state.expect_token:
                self._send(401, {"ok": False, "message": "令牌校验失败"})
                return
            self._send(200, {"ok": True, "text": state.text})

    return Handler


class MockServer:
    def __init__(self, state):
        self.state = state
        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), make_handler(state))
        self.httpd.daemon_threads = True
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    @property
    def url(self):
        return "http://127.0.0.1:%d" % self.port

    def close(self):
        try:
            self.httpd.shutdown()
            self.httpd.server_close()
        except Exception:
            pass


def build_clean_env(extra=None, drop_token=True):
    """构造 PATH 中移除 tesseract、并设置不存在的 TESSERACT_EXE，确保离线引擎不可用。"""
    env = dict(os.environ)
    parts = env.get("PATH", "").split(os.pathsep)
    kept = [p for p in parts if "tesseract" not in p.lower()]
    env["PATH"] = os.pathsep.join(kept)
    env["TESSERACT_EXE"] = r"C:\__no_such_tesseract__\tesseract.exe"
    env["OCR_TESSERACT"] = env["TESSERACT_EXE"]
    if drop_token:
        env.pop("XIZHAO_SYNC_TOKEN", None)
    env.pop("XIZHAO_VISION_URL", None)
    env.pop("XIZHAO_VISION_TIMEOUT", None)
    env.pop("XIZHAO_VISION_TIMEOUT_SEC", None)
    if extra:
        env.update(extra)
    return env


def run_ocr(input_path, out_path, extra_args=None, env=None):
    script = os.path.join(SCRIPT_DIR, "ocr_pages.py")
    cmd = [sys.executable, script, input_path, "--out", out_path] + list(extra_args or [])
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       timeout=120, cwd=SCRIPT_DIR, env=env)
    res = None
    if os.path.isfile(out_path):
        try:
            with open(out_path, "r", encoding="utf-8") as f:
                res = json.load(f)
        except Exception:
            res = None
    return p.returncode, res, p.stdout.decode("utf-8", "replace"), p.stderr.decode("utf-8", "replace")


def engine_names(res):
    return [e.get("name") for e in (res.get("engines_used") or []) if isinstance(e, dict)]


def main():
    r = Runner()
    tmp = tempfile.mkdtemp(prefix="test_ocr_api_first_")
    servers = []
    try:
        # ---- 测试材料 ----
        img_w, img_h, img_gray = tou.render_text_pixels("HELLO WORLD", scale=14)
        png_path = os.path.join(tmp, "scan.png")
        tou.write_png_gray(png_path, img_w, img_h, img_gray)

        text_pdf = os.path.join(tmp, "text_only.pdf")
        tou.build_pdf(text_pdf, [
            ("text", "Digital page one with plenty of selectable text characters 2026."),
            ("text", "Digital page two also contains enough embedded characters for layer."),
        ])
        mixed_pdf = os.path.join(tmp, "mixed_text_scanned.pdf")
        tou.build_pdf(mixed_pdf, [
            ("text", "First page has a real embedded text layer with plenty of chars."),
            ("image_gray", img_w, img_h, img_gray),
        ])
        # 大尺寸扫描页：2000 x 2600 像素（300dpi 对应），验证渲染最长边限制 ≤2500
        big_w, big_h = 2000, 2600
        big_raw = bytearray([255]) * (big_w * big_h)
        for y in range(200, big_h - 200, 120):
            big_raw[y * big_w + 100:y * big_w + big_w - 100] = b"\x00" * (big_w - 200)
        big_pdf = os.path.join(tmp, "big_scan.pdf")
        tou.build_pdf(big_pdf, [("image_gray", big_w, big_h, bytes(big_raw))])

        # 临时 DB（验证从 --db 读取 sync_token）
        tmp_db = os.path.join(tmp, "test_xizhao.db")
        con = sqlite3.connect(tmp_db)
        con.execute("CREATE TABLE app_settings(k TEXT PRIMARY KEY, v TEXT)")
        con.execute("INSERT INTO app_settings(k,v) VALUES('sync_token',?)", ("db-token-abc123",))
        con.commit()
        con.close()

        # ---- 1. 混合 PDF：默认 api 模式，文本层优先 + 扫描页走 mock vision ----
        r.section("1. 混合 PDF 默认 api 策略（mock /vision/analyze 200）")
        st_ok = MockVisionState(mode="ok", expect_token="tok-ok-1")
        srv_ok = MockServer(st_ok)
        servers.append(srv_ok)
        env = build_clean_env({"XIZHAO_VISION_URL": srv_ok.url, "XIZHAO_SYNC_TOKEN": "tok-ok-1"})
        out = os.path.join(tmp, "mixed_api.json")
        rc, res, so, se = run_ocr(mixed_pdf, out, env=env)
        r.check("混合 PDF api 模式 rc=0 且输出 JSON 可读", rc == 0 and isinstance(res, dict),
                "rc=%s stderr=%r" % (rc, se[:200]))
        if isinstance(res, dict):
            r.check("旧字段兼容（ok/engine/pages/total_pages/notes/error）",
                    all(k in res for k in ("ok", "engine", "pages", "total_pages", "notes", "error"))
                    and isinstance(res.get("pages"), list))
            r.check("顶层新增 ocr_api_used=true 与 ocr_mode=api",
                    res.get("ocr_api_used") is True and res.get("ocr_mode") == "api",
                    "api_used=%r mode=%r" % (res.get("ocr_api_used"), res.get("ocr_mode")))
            r.check("engine_requested 默认 api", res.get("engine_requested") == "api", res.get("engine_requested"))
            pages = res.get("pages") or []
            r.check("混合 PDF 共 2 页", len(pages) == 2, len(pages))
            if len(pages) == 2:
                p1, p2 = pages[0], pages[1]
                r.check("第 1 页仍为 pdftotext 文本层（pdf_text）",
                        p1.get("method") == "pdf_text" and p1.get("needs_ocr") is False
                        and "First page" in p1.get("text", ""), p1)
                r.check("第 2 页走 API OCR：method=api_ocr/text 非空/needs_ocr=false/engine=vision_api",
                        p2.get("method") == "api_ocr" and "MOCK" in p2.get("text", "")
                        and p2.get("needs_ocr") is False and p2.get("needs_vision") is False
                        and p2.get("engine") == "vision_api", p2)
            names = engine_names(res)
            r.check("engines_used 含 pdftotext/pypdfium2/vision_api",
                    all(n in names for n in ("pdftotext", "pypdfium2", "vision_api")), names)
            r.check("顶层 engine 反映 api_ocr（pdftotext+api_ocr）",
                    res.get("engine") == "pdftotext+api_ocr", res.get("engine"))
            notes = res.get("notes", "")
            r.check("notes 说明经视觉 OCR API 识别成功",
                    "视觉 OCR API" in notes or "api_ocr" in notes, notes[:240])
            r.check("失败/离线引擎关键字不出现（未调用离线 OCR）",
                    "tesseract" not in notes.lower() and "rapidocr" not in notes.lower(), notes[:240])
            with st_ok.lock:
                reqs = list(st_ok.requests)
            r.check("只对扫描页发送 1 次请求（文本层页不请求）", len(reqs) == 1, len(reqs))
            if reqs:
                q = reqs[0]
                r.check("请求路径为 /vision/analyze", q.get("path") == "/vision/analyze", q.get("path"))
                r.check("请求头 X-Sync-Token 正确", q.get("token") == "tok-ok-1", q.get("token"))
                r.check("请求体 mode=ocr 且含 base64 图片",
                        q.get("json_ok") is True and q.get("mode") == "ocr"
                        and q.get("image_bytes", 0) > 1000, q)
                r.check("图片为有效 PNG 且 mime=image/png",
                        q.get("image_magic") == "png" and q.get("mime") == "image/png", q)
                dims = q.get("image_dims")
                r.check("渲染图片尺寸合理（<=2500）",
                        dims is not None and max(dims) <= 2500, dims)

        # ---- 2. 文本 PDF：文本层足够时不调用 API ----
        r.section("2. 文本层 PDF 不调用视觉 API")
        st_text = MockVisionState(mode="ok")
        srv_text = MockServer(st_text)
        servers.append(srv_text)
        env2 = build_clean_env({"XIZHAO_VISION_URL": srv_text.url, "XIZHAO_SYNC_TOKEN": "tok-x"})
        rc, res_t, so, se = run_ocr(text_pdf, os.path.join(tmp, "textapi.json"), env=env2)
        r.check("文本 PDF rc=0 engine=pdftotext ocr_api_used=false",
                rc == 0 and isinstance(res_t, dict) and res_t.get("engine") == "pdftotext"
                and res_t.get("ocr_api_used") is False and res_t.get("total_pages") == 2,
                res_t if not isinstance(res_t, dict) else (res_t.get("engine"), res_t.get("ocr_api_used")))
        with st_text.lock:
            nreq = len(st_text.requests)
        r.check("文本 PDF 未发送视觉 API 请求", nreq == 0, nreq)

        # ---- 3. PNG 图片：API-first ----
        r.section("3. 图片默认走视觉 API")
        st_img = MockVisionState(mode="ok", expect_token="tok-img",
                                 text="图片 OCR 结果 HELLO WORLD")
        srv_img = MockServer(st_img)
        servers.append(srv_img)
        env3 = build_clean_env({"XIZHAO_VISION_URL": srv_img.url, "XIZHAO_SYNC_TOKEN": "tok-img"})
        rc, res_i, so, se = run_ocr(png_path, os.path.join(tmp, "imgapi.json"), env=env3)
        r.check("PNG api 模式 rc=0", rc == 0 and isinstance(res_i, dict), "rc=%s %r" % (rc, se[:200]))
        if isinstance(res_i, dict):
            pg = (res_i.get("pages") or [{}])[0]
            r.check("PNG 走 api_ocr：text/method/engine/needs_ocr",
                    "图片 OCR 结果" in pg.get("text", "") and pg.get("method") == "api_ocr"
                    and pg.get("engine") == "vision_api" and pg.get("needs_ocr") is False
                    and pg.get("needs_vision") is False, pg)
            r.check("PNG ocr_api_used=true 且 engine=vision_api",
                    res_i.get("ocr_api_used") is True and res_i.get("engine") == "vision_api"
                    and "vision_api" in engine_names(res_i), (res_i.get("engine"), engine_names(res_i)))
            r.check("PNG 顶层 notes 不含离线引擎", "tesseract" not in res_i.get("notes", "").lower()
                    and "rapidocr" not in res_i.get("notes", "").lower(), res_i.get("notes", "")[:200])
            with st_img.lock:
                reqs = list(st_img.requests)
            png_req_ok = (len(reqs) == 1 and reqs[0].get("token") == "tok-img"
                          and reqs[0].get("mode") == "ocr"
                          and reqs[0].get("image_magic") in ("png", "jpeg"))
            if png_req_ok and reqs[0].get("image_magic") == "png":
                png_req_ok = reqs[0].get("image_dims") == (img_w, img_h)
            r.check("PNG 发送 1 次请求且 token/mode/图片正确", png_req_ok, reqs)

        # ---- 4. 503 未配置视觉服务 ----
        r.section("4. 视觉 API 503（未配置视觉服务）")
        st_503 = MockVisionState(mode="503")
        srv_503 = MockServer(st_503)
        servers.append(srv_503)
        env4 = build_clean_env({"XIZHAO_VISION_URL": srv_503.url, "XIZHAO_SYNC_TOKEN": "tok-503"})
        rc, res_503, so, se = run_ocr(mixed_pdf, os.path.join(tmp, "mixed_503.json"), env=env4)
        r.check("混合 PDF 503 rc=0 且 schema 合法",
                rc == 0 and isinstance(res_503, dict) and res_503.get("ok") is True,
                "rc=%s %r" % (rc, se[:200]))
        if isinstance(res_503, dict):
            pages = res_503.get("pages") or []
            p2 = pages[1] if len(pages) == 2 else {}
            r.check("503：扫描页 text 为空、needs_ocr=true",
                    p2.get("text") == "" and p2.get("needs_ocr") is True, p2)
            r.check("503：页面 notes 明确 503/未配置",
                    "503" in p2.get("notes", "") and "未配置" in p2.get("notes", ""), p2.get("notes"))
            r.check("503：顶层 notes 明确 503/未配置",
                    "503" in res_503.get("notes", "") and "未配置" in res_503.get("notes", ""),
                    res_503.get("notes", "")[:300])
            r.check("503：ocr_api_used=false 且无离线引擎",
                    res_503.get("ocr_api_used") is False
                    and "tesseract" not in engine_names(res_503)
                    and "rapidocr" not in engine_names(res_503),
                    (res_503.get("ocr_api_used"), engine_names(res_503)))
            r.check("503：未调用离线 OCR（notes 无 tesseract/RapidOCR 识别成功字样）",
                    "tesseract" not in res_503.get("notes", "").lower()
                    and "rapidocr" not in res_503.get("notes", "").lower(),
                    res_503.get("notes", "")[:300])
        rc, res_i503, so, se = run_ocr(png_path, os.path.join(tmp, "img_503.json"), env=env4)
        if isinstance(res_i503, dict):
            pg = (res_i503.get("pages") or [{}])[0]
            r.check("图片 503：text 空、needs_ocr=true、notes 明确 503/未配置",
                    pg.get("text") == "" and pg.get("needs_ocr") is True
                    and "503" in pg.get("notes", "") and "未配置" in pg.get("notes", ""), pg)
            r.check("图片 503：不调用离线引擎（engine=none/vision_api 均不可）",
                    res_i503.get("engine") == "none" and engine_names(res_i503) == [],
                    (res_i503.get("engine"), engine_names(res_i503)))

        # ---- 5. 401 令牌失败（错误 token / 服务端校验 401） ----
        r.section("5. 视觉 API 401 令牌失败")
        st_401 = MockVisionState(mode="ok", expect_token="correct-token")
        srv_401 = MockServer(st_401)
        servers.append(srv_401)
        env5 = build_clean_env({"XIZHAO_VISION_URL": srv_401.url, "XIZHAO_SYNC_TOKEN": "wrong-token"})
        rc, res_401, so, se = run_ocr(png_path, os.path.join(tmp, "img_401.json"), env=env5)
        if isinstance(res_401, dict):
            pg = (res_401.get("pages") or [{}])[0]
            r.check("401：text 为空、needs_ocr=true", pg.get("text") == "" and pg.get("needs_ocr") is True, pg)
            notes401 = res_401.get("notes", "") + " " + pg.get("notes", "")
            r.check("401：notes 明确令牌失败（401）", "401" in notes401 and "令牌" in notes401, notes401[:300])
            r.check("401：不调用离线引擎", "tesseract" not in notes401.lower()
                    and "rapidocr" not in notes401.lower(), notes401[:300])
            with st_401.lock:
                reqs = list(st_401.requests)
            r.check("401：服务端确实收到错误 token", len(reqs) == 1 and reqs[0].get("token") == "wrong-token", reqs)
        # 固定模式 401（服务端直接 401）
        st_401b = MockVisionState(mode="401")
        srv_401b = MockServer(st_401b)
        servers.append(srv_401b)
        env5b = build_clean_env({"XIZHAO_VISION_URL": srv_401b.url})
        rc, res_401b, so, se = run_ocr(png_path, os.path.join(tmp, "img_401b.json"), env=env5b)
        if isinstance(res_401b, dict):
            both = res_401b.get("notes", "")
            r.check("401 固定响应：notes 明确 401/令牌（无令牌时提示未找到同步令牌）",
                    "401" in both and "令牌" in both, both[:300])

        # ---- 6. 超时 ----
        r.section("6. 视觉 API 超时")
        st_to = MockVisionState(mode="timeout")
        srv_to = MockServer(st_to)
        servers.append(srv_to)
        env6 = build_clean_env({"XIZHAO_VISION_URL": srv_to.url, "XIZHAO_SYNC_TOKEN": "tok-to",
                                "XIZHAO_VISION_TIMEOUT": "0.5"})
        t0 = time.time()
        rc, res_to, so, se = run_ocr(png_path, os.path.join(tmp, "img_timeout.json"), env=env6)
        dt = time.time() - t0
        r.check("超时请求在客户端超时设置内返回（未挂死）", rc == 0 and dt < 10.0, dt)
        if isinstance(res_to, dict):
            pg = (res_to.get("pages") or [{}])[0]
            allnotes = res_to.get("notes", "") + " " + pg.get("notes", "")
            r.check("超时：text 为空、needs_ocr=true", pg.get("text") == "" and pg.get("needs_ocr") is True, pg)
            r.check("超时：notes 明确超时", "超时" in allnotes, allnotes[:300])
            r.check("超时：不调用离线引擎", "tesseract" not in allnotes.lower()
                    and "rapidocr" not in allnotes.lower(), allnotes[:300])

        # ---- 7. 令牌来源：--db 读取 app_settings.sync_token / --token 优先 ----
        r.section("7. 令牌来源（--db / --token）")
        st_tok = MockVisionState(mode="ok", expect_token="db-token-abc123")
        srv_tok = MockServer(st_tok)
        servers.append(srv_tok)
        # 不设置 XIZHAO_SYNC_TOKEN，靠 --db 读取
        env7 = build_clean_env({"XIZHAO_VISION_URL": srv_tok.url})
        rc, res_tok, so, se = run_ocr(png_path, os.path.join(tmp, "img_db_token.json"),
                                      extra_args=["--db", tmp_db], env=env7)
        if isinstance(res_tok, dict):
            pg = (res_tok.get("pages") or [{}])[0]
            r.check("--db 读取 sync_token 并成功 api_ocr",
                    pg.get("method") == "api_ocr" and pg.get("needs_ocr") is False, pg)
            with st_tok.lock:
                reqs = list(st_tok.requests)
            r.check("服务端收到来自 DB 的 token", len(reqs) == 1 and reqs[0].get("token") == "db-token-abc123", reqs)
        # --token 覆盖 DB
        st_tok2 = MockVisionState(mode="ok", expect_token="cli-token-xyz")
        srv_tok2 = MockServer(st_tok2)
        servers.append(srv_tok2)
        env7b = build_clean_env({"XIZHAO_VISION_URL": srv_tok2.url})
        rc, res_tok2, so, se = run_ocr(png_path, os.path.join(tmp, "img_cli_token.json"),
                                       extra_args=["--db", tmp_db, "--token", "cli-token-xyz"], env=env7b)
        if isinstance(res_tok2, dict):
            pg = (res_tok2.get("pages") or [{}])[0]
            r.check("--token 优先于 DB 并成功 api_ocr",
                    pg.get("method") == "api_ocr", pg)
            with st_tok2.lock:
                reqs = list(st_tok2.requests)
            r.check("服务端收到 --token", len(reqs) == 1 and reqs[0].get("token") == "cli-token-xyz", reqs)

        # ---- 8. 大尺寸扫描页渲染最长边 ≤2500 ----
        r.section("8. 大尺寸 PDF 扫描页渲染限制（最长边 ≤2500）")
        st_big = MockVisionState(mode="ok", expect_token="tok-big", text="BIG PAGE OCR")
        srv_big = MockServer(st_big)
        servers.append(srv_big)
        env8 = build_clean_env({"XIZHAO_VISION_URL": srv_big.url, "XIZHAO_SYNC_TOKEN": "tok-big"})
        rc, res_big, so, se = run_ocr(big_pdf, os.path.join(tmp, "big_api.json"), env=env8)
        if isinstance(res_big, dict) and st_big.requests:
            q = st_big.requests[0]
            dims = q.get("image_dims") or (0, 0)
            r.check("大页渲染最长边限制为 2500 且未超限",
                    2400 <= max(dims) <= 2500 and min(dims) > 0, dims)
            r.check("大页 api_ocr 成功写入文本",
                    (res_big.get("pages") or [{}])[0].get("method") == "api_ocr"
                    and "BIG PAGE OCR" in (res_big.get("pages") or [{}])[0].get("text", ""), res_big.get("pages"))
        else:
            r.check("大页渲染请求发送成功", False, "rc=%s %r" % (rc, se[:200]))

        # ---- 9. --ocr off 与 --engine rapidocr 视为 offline ----
        r.section("9. --ocr off 与 --engine 兼容")
        st_off = MockVisionState(mode="ok")
        srv_off = MockServer(st_off)
        servers.append(srv_off)
        env9 = build_clean_env({"XIZHAO_VISION_URL": srv_off.url, "XIZHAO_SYNC_TOKEN": "tok-off"})
        rc, res_off, so, se = run_ocr(mixed_pdf, os.path.join(tmp, "mixed_off.json"),
                                      extra_args=["--ocr", "off"], env=env9)
        if isinstance(res_off, dict):
            p2 = (res_off.get("pages") or [{}, {}])[1]
            r.check("--ocr off：扫描页保持 needs_ocr=true 且 text 空",
                    p2.get("needs_ocr") is True and p2.get("text") == "", p2)
            r.check("--ocr off：notes 说明已禁用且未发送请求",
                    "禁用" in res_off.get("notes", "") and len(st_off.requests) == 0,
                    (res_off.get("notes", "")[:120], len(st_off.requests)))
            r.check("--ocr off：ocr_mode=off / ocr_api_used=false",
                    res_off.get("ocr_mode") == "off" and res_off.get("ocr_api_used") is False,
                    (res_off.get("ocr_mode"), res_off.get("ocr_api_used")))

        st_eng = MockVisionState(mode="ok")
        srv_eng = MockServer(st_eng)
        servers.append(srv_eng)
        env9b = build_clean_env({"XIZHAO_VISION_URL": srv_eng.url, "XIZHAO_SYNC_TOKEN": "tok-eng"})
        rc, res_eng, so, se = run_ocr(png_path, os.path.join(tmp, "img_engine_rapidocr.json"),
                                      extra_args=["--engine", "rapidocr"], env=env9b)
        if isinstance(res_eng, dict):
            pg = (res_eng.get("pages") or [{}])[0]
            r.check("--engine rapidocr 视为 offline：engine_requested=rapidocr 且不调用视觉 API",
                    res_eng.get("engine_requested") == "rapidocr"
                    and res_eng.get("ocr_mode") == "offline"
                    and pg.get("method") != "api_ocr" and len(st_eng.requests) == 0,
                    (res_eng.get("engine_requested"), res_eng.get("ocr_mode"), pg.get("method"), len(st_eng.requests)))

        # ---- 10. 非法 --ocr 参数 ----
        r.section("10. CLI 参数校验")
        rc, res_bad, so, se = run_ocr(png_path, os.path.join(tmp, "bad_ocr.json"),
                                      extra_args=["--ocr", "bogus"], env=env9)
        r.check("非法 --ocr 返回码 2 且 stderr 明确", rc == 2 and "无效" in se, "rc=%s %r" % (rc, se[:200]))
        rc, res_bool, so, se = run_ocr(png_path, os.path.join(tmp, "bad_timeout.json"),
                                       extra_args=["--vision-timeout", "abc"], env=env9)
        r.check("非法 --vision-timeout 返回码 2", rc == 2, "rc=%s %r" % (rc, se[:200]))
    finally:
        for s in servers:
            s.close()
        import shutil
        shutil.rmtree(tmp, ignore_errors=True)
    return r.finish()


if __name__ == "__main__":
    sys.exit(main())
