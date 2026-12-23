#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ocr_pages.py - 卷宗页面级文本解析（标准库 + pdftotext / pypdfium2 + API-first 视觉 OCR）

用法:
    python ocr_pages.py <输入文件路径> <输出JSON路径> [--ocr api|offline|off]
                        [--engine auto|rapidocr|tesseract|pdfium_rapidocr]
                        [--token TOKEN] [--db PATH] [--vision-url URL] [--vision-timeout SEC]
    python ocr_pages.py <输入文件路径> --out <输出JSON路径> [...]

OCR 策略（--ocr，默认 api）：
  api      API-first：PDF 文本层仍由 pdftotext 优先提取；有效字符不足的扫描页用
           pypdfium2 以 300dpi 渲染为 PNG（最长边 ≤2500、限制大小），图片压缩后，
           逐页串行 POST 桌面视觉 API（默认 http://127.0.0.1:8766/vision/analyze，
           可用 XIZHAO_VISION_URL 覆盖）{image(base64), mime, mode:'ocr', case_id?, evidence_id?}
           携带 X-Sync-Token（--token / XIZHAO_SYNC_TOKEN / data/xizhao.db app_settings.sync_token）。
           成功写入 page.text、method='api_ocr'、engine='vision_api'；
           失败（503 未配置 / 401 令牌失败 / 超时 / 不可达）时 text 为空、needs_ocr=true，
           notes 明确原因；默认绝不调用 tesseract/RapidOCR 离线引擎。
  offline  旧离线行为：RapidOCR -> tesseract 回退（按 --engine 细分）。
  off      不执行任何 OCR，只保留文本层与 needs_ocr/needs_vision 标记。
  --engine rapidocr|tesseract|pdfium_rapidocr 且未显式给 --ocr 时视为 --ocr offline。

输出 JSON（向后兼容，新增字段均为追加）:
{
  "ok": bool,
  "engine": "pdftotext" | "docx" | "plain" | "rapidocr" | "tesseract" | "vision_api"
            | "none" | "pdftotext+api_ocr" | "pdftotext+rapidocr" ...,
  "engine_requested": "api" | "auto" | "rapidocr" | "tesseract" | "pdfium_rapidocr" | "off",
  "engines_used": [{"name": "pdftotext"|"pypdfium2"|"vision_api"|"rapidocr"|"tesseract", "version": ...}, ...],
  "ocr_api_used": bool,
  "ocr_mode": "api" | "offline" | "off",
  "pages": [
    {"page_no": 1, "text": "...", "method": "pdf_text" | "docx" | "plain"
                                                | "api_ocr"
                                                | "image_vision" | "image_ocr"
                                                | "rapidocr" | "pdf_ocr",
     "needs_ocr": false, "needs_vision": false,
     "conf": 0.0?, "engine": "vision_api"?, "width": int?, "height": int?,
     "notes": "?", "lines": [{"text": "...", "conf": 0.99}]?}
  ],
  "total_pages": N,
  "notes": "全局说明",
  "error": "失败原因（ok=false 时）"
}

规则：
  - PDF：优先本地 pdftotext（-layout 逐页按 \\f 分页），每页有效字符 < 20 标记 needs_ocr=true；
    未找到 pdftotext 时 ok=false 并说明；不伪造文本。
    api 模式下低文本页用 pypdfium2 单页渲染后调用视觉 OCR API（失败保持 needs_ocr=true）。
    offline 模式下才使用 RapidOCR -> tesseract 本地引擎。
  - DOCX：zipfile 安全读取 word/document.xml，按段落提取，并识别分页符拆页（method=docx）；
    ZIP 炸弹防护：单成员 ≤64MB、总解压 ≤256MB、压缩比 ≤100。
  - 图片：api 模式压缩图片后调用视觉 OCR API（method=api_ocr，engine=vision_api）；
    offline 模式优先级 RapidOCR -> 本地 tesseract；均不可用/未识别出文本时 text 为空、
    needs_ocr/needs_vision=true 并说明，不伪造文本。
  - --engine 语义（仅 offline 模式生效）：
      auto             PDF 文本层优先，低文本页/图片按 RapidOCR -> tesseract 回退
      rapidocr         仅允许 RapidOCR（PDF 仍需 pypdfium2 渲染），不回退 tesseract
      tesseract        仅允许 tesseract（PDF 由 pypdfium2 渲染），不回退 RapidOCR
      pdfium_rapidocr  pypdfium2 渲染 + RapidOCR（图片直接 RapidOCR）
  - 文本类（txt/md/log/csv/json/html 等）：按 \\f 分页（无分页符则一页），method=plain。
  - 每文档最多 200 页，单页文本上限 512KB。
"""
import base64
import io
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import urllib.error
import urllib.request
import zipfile
import xml.etree.ElementTree as ET

try:
    import ocr_engines as oe
except Exception as _oe_err:  # pragma: no cover - 仅在部署缺文件时触发
    oe = None
    _OCR_ENGINES_IMPORT_ERROR = str(_oe_err)

MAX_PAGES = 200
MAX_PAGE_TEXT = 512 * 1024
MAX_ARCHIVE_LIST = 200
MAX_ZIP_MEMBER = 64 * 1024 * 1024
MAX_ZIP_TOTAL = 256 * 1024 * 1024
MAX_ZIP_RATIO = 100
MAX_IMAGE_BYTES = 64 * 1024 * 1024
NO_WINDOW = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0

IMAGE_EXTS = {"png", "jpg", "jpeg", "gif", "bmp", "webp", "tif", "tiff"}
TEXT_EXTS = {"txt", "log", "md", "markdown", "csv", "json", "jsonl", "html", "htm", "xml", "yaml", "yml"}
VALID_ENGINES = ("auto", "rapidocr", "tesseract", "pdfium_rapidocr")
VALID_OCR_MODES = ("api", "offline", "off")
_PDFTOTEXT_VERSION_CACHE = {}

# ---- API-first 视觉 OCR 配置 ----
VISION_URL_ENV = "XIZHAO_VISION_URL"
VISION_DEFAULT_BASE = "http://127.0.0.1:8766"
TOKEN_ENV = "XIZHAO_SYNC_TOKEN"
VISION_TIMEOUT_DEFAULT = 60.0
MAX_VISION_EDGE = 2500          # 单页/图片最长边上限（像素）
MAX_VISION_BYTES = 6 * 1024 * 1024  # 单张图片发送字节上限（压缩目标）
MAX_VISION_B64_INPUT = 12 * 1024 * 1024  # 图片原文件上限（base64 后约 16MB）

_CFG = {
    "ocr_mode": "api",
    "token": "",
    "token_source": "",
    "vision_url": None,
    "vision_timeout": VISION_TIMEOUT_DEFAULT,
    "case_id": "",
    "evidence_id": "",
    "db": None,
}
_API_USED = False


def _ocr_mode():
    m = _CFG.get("ocr_mode") or "api"
    return m if m in VALID_OCR_MODES else "api"


def _reset_runtime_state():
    global _API_USED
    _API_USED = False


def _read_token_from_db(path):
    if not path or not os.path.isfile(path):
        return None
    try:
        import sqlite3
        con = sqlite3.connect(path, timeout=3)
        try:
            row = con.execute("SELECT v FROM app_settings WHERE k='sync_token'").fetchone()
        finally:
            con.close()
        if row and row[0]:
            return str(row[0])
    except Exception:
        return None
    return None


def _resolve_token(explicit_token=None, db_path=None):
    """令牌解析顺序：--token > XIZHAO_SYNC_TOKEN 环境变量 > --db > 自动探测 data/xizhao.db。"""
    if explicit_token:
        return explicit_token, "cli --token"
    env_tok = os.environ.get(TOKEN_ENV, "")
    if env_tok:
        return env_tok, "env %s" % TOKEN_ENV
    if db_path:
        tok = _read_token_from_db(db_path)
        if tok:
            return tok, "db %s" % db_path
    script_dir = os.path.dirname(os.path.abspath(__file__))
    cwd = os.getcwd()
    cands = []
    env_db = os.environ.get("XIZHAO_DB", "")
    if env_db:
        cands.append(env_db)
    cands += [
        os.path.join(script_dir, "..", "data", "xizhao.db"),
        os.path.join(script_dir, "..", "..", "data", "xizhao.db"),
        os.path.join(script_dir, "data", "xizhao.db"),
        os.path.join(cwd, "data", "xizhao.db"),
        os.path.join(cwd, "..", "data", "xizhao.db"),
        os.path.join(os.path.dirname(sys.executable), "data", "xizhao.db"),
    ]
    for c in cands:
        try:
            cc = os.path.abspath(c)
        except Exception:
            continue
        tok = _read_token_from_db(cc)
        if tok:
            return tok, "db %s" % cc
    return "", ""


def _vision_endpoint():
    u = _CFG.get("vision_url") or os.environ.get(VISION_URL_ENV) or VISION_DEFAULT_BASE
    u = (u or "").strip()
    if not u:
        u = VISION_DEFAULT_BASE
    if u.rstrip("/").endswith("/vision/analyze"):
        return u
    return u.rstrip("/") + "/vision/analyze"


def _vision_timeout():
    t = _CFG.get("vision_timeout")
    if t:
        try:
            return float(t)
        except Exception:
            pass
    for env_name in ("XIZHAO_VISION_TIMEOUT", "XIZHAO_VISION_TIMEOUT_SEC"):
        v = os.environ.get(env_name, "")
        if v:
            try:
                f = float(v)
                if f > 0:
                    return f
            except Exception:
                pass
    return VISION_TIMEOUT_DEFAULT


def _sniff_mime(data, ext=""):
    if data.startswith(b"\x89PNG\r\n\x1a\n"):
        return "image/png"
    if data.startswith(b"\xff\xd8\xff"):
        return "image/jpeg"
    if data.startswith(b"GIF8"):
        return "image/gif"
    if data.startswith(b"BM"):
        return "image/bmp"
    if data[:4] in (b"II*\x00", b"MM\x00*"):
        return "image/tiff"
    if data.startswith(b"RIFF") and data[8:12] == b"WEBP":
        return "image/webp"
    e = (ext or "").lower().lstrip(".")
    return {
        "png": "image/png", "jpg": "image/jpeg", "jpeg": "image/jpeg",
        "gif": "image/gif", "bmp": "image/bmp", "webp": "image/webp",
        "tif": "image/tiff", "tiff": "image/tiff",
    }.get(e, "image/png")


def _vision_call_bytes(img_bytes, mime, timeout=None):
    """POST 视觉 OCR API。返回 {ok, text, error, reason, status}。"""
    endpoint = _vision_endpoint()
    token = _CFG.get("token") or ""
    if timeout is None:
        timeout = _vision_timeout()
    payload = {
        "image": base64.b64encode(img_bytes).decode("ascii"),
        "mime": mime or "image/png",
        "mode": "ocr",
    }
    if _CFG.get("case_id"):
        payload["case_id"] = _CFG["case_id"]
    if _CFG.get("evidence_id"):
        payload["evidence_id"] = _CFG["evidence_id"]
    headers = {"Content-Type": "application/json"}
    if token:
        headers["X-Sync-Token"] = token
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    req = urllib.request.Request(endpoint, data=body, headers=headers, method="POST")

    def _extract_msg(parsed, raw):
        if isinstance(parsed, dict):
            for k in ("message", "msg", "error"):
                v = parsed.get(k)
                if isinstance(v, str) and v.strip():
                    return v.strip()
        try:
            s = raw.decode("utf-8", "replace").strip()
        except Exception:
            s = ""
        return s[:200]

    status = 0
    raw = b""
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            status = getattr(resp, "status", 200) or 200
            raw = resp.read(8 * 1024 * 1024)
    except urllib.error.HTTPError as e:
        status = e.code
        try:
            raw = e.read(1024 * 1024)
        except Exception:
            raw = b""
    except (socket.timeout, TimeoutError):
        return {"ok": False, "text": "", "status": 0, "reason": "timeout",
                "error": "视觉 OCR 请求超时（%.1fs）" % timeout}
    except urllib.error.URLError as e:
        rs = getattr(e, "reason", None)
        if isinstance(rs, (socket.timeout, TimeoutError)):
            return {"ok": False, "text": "", "status": 0, "reason": "timeout",
                    "error": "视觉 OCR 请求超时（%.1fs）" % timeout}
        return {"ok": False, "text": "", "status": 0, "reason": "unreachable",
                "error": "视觉 OCR 服务不可达（%s）：%s" % (endpoint, rs)}
    except Exception as e:
        if "timed out" in str(e).lower():
            return {"ok": False, "text": "", "status": 0, "reason": "timeout",
                    "error": "视觉 OCR 请求超时（%.1fs）" % timeout}
        return {"ok": False, "text": "", "status": 0, "reason": "error",
                "error": "视觉 OCR 请求异常：%s" % e}

    parsed = None
    try:
        parsed = json.loads(raw.decode("utf-8", "replace")) if raw else None
    except Exception:
        parsed = None
    msg = _extract_msg(parsed, raw)

    if status == 401:
        if not token:
            err = ("未找到同步令牌（--token / %s / app_settings.sync_token 均不可用），"
                   "视觉 OCR 令牌校验失败（401）" % TOKEN_ENV)
        else:
            err = "视觉 OCR 令牌校验失败（401）：%s" % (msg or "令牌无效")
        return {"ok": False, "text": "", "status": status, "reason": "unauthorized", "error": err}
    if status == 503:
        return {"ok": False, "text": "", "status": status, "reason": "not_configured",
                "error": "视觉 OCR 服务未配置（503）：%s" % (msg or "未配置视觉服务")}
    if status != 200:
        return {"ok": False, "text": "", "status": status, "reason": "http_%d" % status,
                "error": "视觉 OCR 服务错误（HTTP %d）：%s" % (status, msg or "未知错误")}
    if not isinstance(parsed, dict):
        return {"ok": False, "text": "", "status": status, "reason": "bad_json",
                "error": "视觉 OCR 返回非 JSON 响应（HTTP 200）"}
    if parsed.get("ok") is False:
        return {"ok": False, "text": "", "status": status, "reason": "api_failed",
                "error": "视觉 OCR 返回失败：%s" % (msg or "ok=false")}
    text = parsed.get("text")
    if not isinstance(text, str) or not text.strip():
        text = parsed.get("message")
    if not isinstance(text, str) or not text.strip():
        return {"ok": False, "text": "", "status": status, "reason": "empty",
                "error": "视觉 OCR 未返回文本"}
    return {"ok": True, "text": clean_text(text).strip(), "status": status, "reason": "", "error": ""}


def _compress_image_bytes(data, mime):
    """用 Pillow（如可用）把图片限制到最长边 ≤2500、大小 ≤ MAX_VISION_BYTES。"""
    try:
        from PIL import Image
    except Exception:
        return data, mime
    try:
        im = Image.open(io.BytesIO(data))
        im.load()
    except Exception:
        return data, mime
    try:
        changed = False
        if max(im.size) > MAX_VISION_EDGE:
            im.thumbnail((MAX_VISION_EDGE, MAX_VISION_EDGE))
            changed = True
        if im.mode not in ("RGB", "L"):
            im = im.convert("RGB")
            changed = True
        if not changed and mime in ("image/png", "image/jpeg") and len(data) <= MAX_VISION_BYTES:
            return data, mime
        for q in (85, 70, 55, 40):
            buf = io.BytesIO()
            im.save(buf, format="JPEG", quality=q, optimize=True)
            out = buf.getvalue()
            if len(out) <= MAX_VISION_BYTES:
                return out, "image/jpeg"
        return out, "image/jpeg"
    except Exception:
        return data, mime


def _render_pdf_page_for_api(pdf_path, page_index, dpi=300, max_edge=MAX_VISION_EDGE):
    """用 pypdfium2 单页渲染为 PNG/JPEG 字节（不落临时文件）。

    返回 (bytes, mime, width, height)；失败抛异常。
    """
    probe = oe.pdfium_probe() if oe is not None else {"available": False, "reason": "ocr_engines 不可用"}
    if oe is None:
        try:
            import pypdfium2  # noqa: F401
        except Exception:
            raise RuntimeError(oe_unavailable_msg())
    elif not probe.get("available"):
        raise RuntimeError(probe.get("reason") or "pypdfium2 不可用")
    import pypdfium2 as pdfium  # type: ignore
    doc = pdfium.PdfDocument(pdf_path)
    try:
        page = doc[page_index]
        try:
            scale = float(dpi) / 72.0
            bitmap = page.render(scale=scale)
            for _ in range(3):
                try:
                    w = int(bitmap.width)
                    h = int(bitmap.height)
                except Exception:
                    w = h = 0
                if not (max_edge and w > 0 and h > 0 and max(w, h) > max_edge):
                    break
                try:
                    bitmap.close()
                except Exception:
                    pass
                scale = scale * float(max_edge) / float(max(w, h)) * 0.999
                bitmap = page.render(scale=scale)
            try:
                if oe is not None and hasattr(oe, "_bitmap_to_png_bytes"):
                    png, w, h = oe._bitmap_to_png_bytes(bitmap)
                else:
                    pil = bitmap.to_pil()
                    buf = io.BytesIO()
                    pil.save(buf, format="PNG")
                    png, w, h = buf.getvalue(), int(pil.width), int(pil.height)
            finally:
                try:
                    bitmap.close()
                except Exception:
                    pass
        finally:
            try:
                page.close()
            except Exception:
                pass
    finally:
        try:
            doc.close()
        except Exception:
            pass
    if len(png) > MAX_VISION_BYTES:
        png, mime = _compress_image_bytes(png, "image/png")
    else:
        mime = "image/png"
    return png, mime, w, h


def oe_unavailable_msg():
    return "ocr_engines 模块导入失败：%s" % _OCR_ENGINES_IMPORT_ERROR if oe is None else ""



def pdftotext_version(exe):
    if not exe:
        return None
    if exe in _PDFTOTEXT_VERSION_CACHE:
        return _PDFTOTEXT_VERSION_CACHE[exe]
    ver = None
    try:
        p = subprocess.run([exe, "-v"], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           timeout=10, creationflags=NO_WINDOW)
        out = (p.stdout + p.stderr).decode("utf-8", "replace")
        m = re.search(r"version\s+([0-9][^\s]*)", out, re.IGNORECASE)
        if m:
            ver = m.group(1)
    except Exception:
        ver = None
    _PDFTOTEXT_VERSION_CACHE[exe] = ver
    return ver


def _ocr_unavailable_reason():
    if oe is None:
        return "ocr_engines 模块导入失败：%s" % _OCR_ENGINES_IMPORT_ERROR
    return None


def _engine_entry(name, version=None):
    e = {"name": name}
    if version is not None:
        e["version"] = version
    else:
        e["version"] = None
    return e


def _append_engine(engines_used, entry):
    """按 name 去重追加（保留首次出现顺序，补全 version）。"""
    if not entry:
        return
    name = entry.get("name")
    for e in engines_used:
        if e.get("name") == name:
            if not e.get("version") and entry.get("version"):
                e.update(entry)
            return
    engines_used.append(dict(entry))


class ZipBombError(Exception):
    pass


def check_zip_safety(z):
    """ZIP 炸弹防护：单文件 ≤64MB、总解压 ≤256MB、压缩比 >100 拒绝。"""
    total = 0
    for info in z.infolist():
        name = info.filename or ""
        try:
            fs = int(info.file_size or 0)
            cs = int(info.compress_size or 0)
        except Exception:
            raise ZipBombError("成员 %s 大小字段异常" % name[:120])
        if fs > MAX_ZIP_MEMBER:
            raise ZipBombError("成员 %s 解压后超过 64MB（%d 字节）" % (name[:120], fs))
        total += fs
        if total > MAX_ZIP_TOTAL:
            raise ZipBombError("总解压大小超过 256MB")
        if fs > 0:
            if cs <= 0:
                raise ZipBombError("成员 %s 压缩比异常（压缩后 0 字节）" % name[:120])
            if fs / float(cs) > MAX_ZIP_RATIO:
                raise ZipBombError("成员 %s 压缩比超过 100 倍（%.1f）" % (name[:120], fs / float(cs)))
    return total


def safe_read(z, name, limit=MAX_ZIP_MEMBER):
    with z.open(name) as f:
        data = f.read(limit + 1)
    if len(data) > limit:
        raise ZipBombError("成员 %s 实际读取超过 64MB" % name[:120])
    return data


def clean_text(s, cap=MAX_PAGE_TEXT):
    if not s:
        return ""
    s = s.replace("\x00", "")
    s = re.sub(r"[\x01-\x08\x0b\x0c\x0e-\x1f\x7f]", " ", s)
    if len(s) > cap:
        s = s[:cap]
    return s


def effective_len(s):
    if not s:
        return 0
    return len(re.sub(r"\s+", "", s))


def read_text_file(path):
    with open(path, "rb") as f:
        raw = f.read(MAX_ZIP_MEMBER + 1)
    if len(raw) > MAX_ZIP_MEMBER:
        raw = raw[:MAX_ZIP_MEMBER]
    for enc in ("utf-8-sig", "utf-8", "gb18030"):
        try:
            return raw.decode(enc), enc
        except UnicodeDecodeError:
            pass
    return raw.decode("utf-8", "replace"), "utf-8(replace)"


def sniff_kind(path, ext):
    try:
        with open(path, "rb") as f:
            head = f.read(64)
    except Exception:
        head = b""
    if head.startswith(b"%PDF"):
        return "pdf"
    if head.startswith(b"PK\x03\x04"):
        return "zip"
    if head.startswith(b"\x89PNG\r\n\x1a\n"):
        return "image"
    if head.startswith(b"\xff\xd8\xff"):
        return "image"
    if head.startswith(b"GIF8"):
        return "image"
    if head.startswith(b"BM"):
        return "image"
    if head[:4] in (b"II*\x00", b"MM\x00*"):
        return "image"
    if ext in ("png", "jpg", "jpeg", "gif", "bmp", "webp", "tif", "tiff"):
        return "image"
    if ext in TEXT_EXTS:
        return "text"
    if not ext and head and b"\x00" not in head:
        return "text"
    return "other"


def find_pdftotext(script_dir):
    cands = []
    env = os.environ.get("PDFTOTEXT_EXE") or os.environ.get("OCR_PDFTOTEXT")
    if env:
        cands.append(env)
    # 脚本目录 ../tools、脚本目录、exe 目录 tools（自包含包）、开发目录
    cands.append(os.path.join(script_dir, "..", "tools", "pdftotext.exe"))
    cands.append(os.path.join(script_dir, "..", "..", "tools", "pdftotext.exe"))
    cands.append(os.path.join(script_dir, "tools", "pdftotext.exe"))
    cands.append(os.path.join(script_dir, "pdftotext.exe"))
    cands.append(os.path.join(os.path.dirname(sys.executable), "tools", "pdftotext.exe"))
    for c in cands:
        try:
            if c and os.path.isfile(c):
                return os.path.abspath(c)
        except Exception:
            pass
    return shutil.which("pdftotext")


def _apply_pdf_ocr_page(pg, text, engine_name, conf, lines):
    """把成功的 OCR 结果写入 PDF 页；文本为空返回 False（不修改页面）。"""
    txt = clean_text(text).strip()
    if not txt:
        return False
    pg["text"] = txt
    pg["method"] = "rapidocr" if engine_name == "rapidocr" else "pdf_ocr"
    pg["needs_ocr"] = False
    pg["needs_vision"] = False
    if conf is not None:
        pg["conf"] = conf
    if lines:
        clean_lines = []
        for l in lines:
            lt = clean_text(l.get("text", "")).strip()
            if not lt:
                continue
            item = {"text": lt}
            if l.get("conf") is not None:
                item["conf"] = l["conf"]
            clean_lines.append(item)
        if clean_lines:
            pg["lines"] = clean_lines
    dpi = oe.PDF_RENDER_DPI if oe is not None else 300
    pg["notes"] = "由 pypdfium2 以 %ddpi 渲染后经 %s 识别" % (dpi, engine_name)
    return True


def _ocr_pdf_low_pages(pdf_path, pages, low_indices, requested_engine, notes, engines_used):
    """对 PDF 低文本页执行 pypdfium2 渲染 + OCR，返回成功使用的 OCR 引擎集合。"""
    used = set()
    if not low_indices:
        return used
    if oe is None:
        notes.append("OCR 不可用：%s" % _ocr_unavailable_reason())
        return used
    rapid_probe = oe.rapidocr_probe()
    pdfium_probe = oe.pdfium_probe()
    tess = oe.find_tesseract()

    allow_rapid = requested_engine in ("auto", "rapidocr", "pdfium_rapidocr")
    allow_tess = requested_engine in ("auto", "tesseract")
    rapid_ok = bool(allow_rapid and rapid_probe.get("available"))
    tess_ok = bool(allow_tess and tess)

    # 明确说明不可用的引擎/请求
    if allow_rapid and not rapid_probe.get("available"):
        prefix = "请求引擎 RapidOCR 不可用" if requested_engine in ("rapidocr", "pdfium_rapidocr") else "RapidOCR 不可用"
        notes.append("%s：%s" % (prefix, rapid_probe.get("reason")))
    if allow_tess and not tess:
        if requested_engine == "tesseract":
            notes.append("请求引擎 tesseract 不可用：未找到 tesseract 可执行文件")
        elif requested_engine == "auto" and not rapid_ok:
            notes.append("未找到 tesseract 可执行文件")

    if not pdfium_probe.get("available"):
        notes.append("有 %d 页需 OCR，但 %s；保持 needs_ocr 标记" % (len(low_indices), pdfium_probe.get("reason")))
        return used
    if not rapid_ok and not tess_ok:
        if requested_engine == "tesseract":
            why = "tesseract 不可用"
        elif requested_engine in ("rapidocr", "pdfium_rapidocr"):
            why = "RapidOCR 不可用"
        else:
            why = "RapidOCR 与 tesseract 均不可用"
        notes.append("共 %d 页需 OCR，但%s，未执行 OCR，保持 needs_ocr=true（不伪造文本）" % (len(low_indices), why))
        return used

    tmpdir = tempfile.mkdtemp(prefix="ocr_pdf_")
    try:
        try:
            rendered = oe.render_pdf_pages(pdf_path, low_indices, tmpdir, dpi=oe.PDF_RENDER_DPI)
            _append_engine(engines_used, oe.pdfium_engine_info())
        except Exception as e:
            notes.append("pypdfium2 渲染失败：%s；保持 needs_ocr 标记" % e)
            return used

        for idx in low_indices:
            pg = pages[idx]
            rinfo = rendered.get(idx) or {}
            if rinfo.get("error") or not rinfo.get("path"):
                notes.append("第 %d 页渲染失败：%s" % (idx + 1, rinfo.get("error") or "未生成图片"))
                continue
            img_path = rinfo["path"]
            success = False
            if rapid_ok:
                rr = oe.rapidocr_recognize_path(img_path)
                if rr.get("ok") and (rr.get("text") or "").strip():
                    if _apply_pdf_ocr_page(pg, rr.get("text", ""), "rapidocr", rr.get("conf"), rr.get("lines")):
                        used.add("rapidocr")
                        _append_engine(engines_used, oe.rapidocr_engine_info())
                        success = True
                else:
                    msg = rr.get("error") or "未识别出有效文本"
                    notes.append("第 %d 页 RapidOCR 未成功：%s" % (idx + 1, msg))
            if not success and tess_ok:
                tr = oe.tesseract_ocr_path(tess, img_path)
                if tr.get("ok") and (tr.get("text") or "").strip():
                    if _apply_pdf_ocr_page(pg, tr.get("text", ""), "tesseract", None, None):
                        used.add("tesseract")
                        _append_engine(engines_used, oe.tesseract_engine_info(tess))
                        success = True
                else:
                    msg = tr.get("error") or "未识别出有效文本"
                    notes.append("第 %d 页 tesseract 未成功：%s" % (idx + 1, msg))
            if not success:
                old_note = pg.get("notes", "")
                add = "OCR 未识别出有效文本（保持 needs_ocr=true，不伪造文本）"
                pg["notes"] = (old_note + "；" + add) if old_note else add
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)
    return used


def _set_page_api_failure(pg, why):
    pg["text"] = ""
    pg["needs_ocr"] = True
    pg["needs_vision"] = False
    old_note = pg.get("notes", "")
    add = "视觉 OCR 失败：%s（不执行离线 OCR，不伪造文本）" % why
    pg["notes"] = (old_note + "；" + add) if old_note else add


def _ocr_pdf_low_pages_api(pdf_path, pages, low_indices, notes, engines_used):
    """API-first：对低文本 PDF 页用 pypdfium2 渲染后逐页串行调用视觉 OCR API。

    返回是否至少有一页经由 API 成功识别。失败保持 needs_ocr=true 并写明确 notes，
    绝不回退到 tesseract/RapidOCR 离线引擎。
    """
    global _API_USED
    if not low_indices:
        return False
    try:
        import pypdfium2  # noqa: F401
    except Exception:
        why = "未安装 pypdfium2，无法渲染扫描页（未执行离线 OCR）"
        notes.append("共 %d 页需 OCR，但%s；保持 needs_ocr=true" % (len(low_indices), why))
        for idx in low_indices:
            _set_page_api_failure(pages[idx], why)
        return False
    _append_engine(engines_used, oe.pdfium_engine_info() if oe is not None else _engine_entry("pypdfium2", None))
    api_ok = False
    vis_entry = {"name": "vision_api", "version": None}
    for idx in low_indices:
        pg = pages[idx]
        try:
            img_bytes, mime, w, h = _render_pdf_page_for_api(pdf_path, idx)
        except Exception as e:
            why = "pypdfium2 渲染失败：%s" % e
            notes.append("第 %d 页渲染失败：%s；保持 needs_ocr=true" % (idx + 1, why))
            _set_page_api_failure(pg, why)
            continue
        resp = _vision_call_bytes(img_bytes, mime)
        if resp.get("ok") and resp.get("text"):
            txt = clean_text(resp["text"]).strip()
            if not txt:
                _set_page_api_failure(pg, "视觉 OCR 未返回有效文本")
                notes.append("第 %d 页视觉 OCR 未返回有效文本；保持 needs_ocr=true" % (idx + 1))
                continue
            pg["text"] = txt
            pg["method"] = "api_ocr"
            pg["needs_ocr"] = False
            pg["needs_vision"] = False
            pg["engine"] = "vision_api"
            if w:
                pg["width"] = w
            if h:
                pg["height"] = h
            pg["notes"] = "由 pypdfium2 渲染后经视觉 OCR API 识别（engine=vision_api）"
            api_ok = True
            _API_USED = True
            _append_engine(engines_used, vis_entry)
        else:
            why = resp.get("error") or "视觉 OCR 调用失败"
            notes.append("第 %d 页视觉 OCR 失败：%s（保持 needs_ocr=true，不执行离线 OCR）" % (idx + 1, why))
            _set_page_api_failure(pg, why)
    return api_ok


def _parse_image_api(path, ext):
    """API-first 图片 OCR：压缩后 POST 视觉 API；失败不调用离线引擎。"""
    global _API_USED
    notes = []
    engines_used = []
    w, h = image_dims(path, ext)
    try:
        with open(path, "rb") as f:
            raw = f.read(MAX_IMAGE_BYTES + 1)
    except Exception as e:
        return False, "none", [], "读取图片失败：%s" % e, notes, engines_used
    if len(raw) > MAX_IMAGE_BYTES:
        raw = raw[:MAX_IMAGE_BYTES]
    mime = _sniff_mime(raw, ext)
    img_bytes, mime = _compress_image_bytes(raw, mime)
    if len(img_bytes) > MAX_VISION_B64_INPUT:
        why = "图片过大（%d 字节），超过视觉 OCR 发送上限" % len(img_bytes)
        notes.append(why)
        pg = {
            "page_no": 1, "text": "", "method": "image_vision",
            "needs_ocr": True, "needs_vision": True,
            "notes": "视觉 OCR 失败：%s（不执行离线 OCR，不伪造文本）" % why,
        }
        if w:
            pg["width"] = w
        if h:
            pg["height"] = h
        return True, "none", [pg], "", notes, engines_used

    resp = _vision_call_bytes(img_bytes, mime)
    if resp.get("ok") and resp.get("text"):
        txt = clean_text(resp["text"]).strip()
        if txt:
            pg = {
                "page_no": 1,
                "text": txt,
                "method": "api_ocr",
                "needs_ocr": False,
                "needs_vision": False,
                "engine": "vision_api",
                "notes": "图片经视觉 OCR API 识别（engine=vision_api）",
            }
            if w:
                pg["width"] = w
            if h:
                pg["height"] = h
            _API_USED = True
            _append_engine(engines_used, {"name": "vision_api", "version": None})
            return True, "vision_api", [pg], "", notes, engines_used

    why = resp.get("error") or "视觉 OCR 未返回有效文本"
    notes.append("图片视觉 OCR 失败：%s（保持 needs_ocr=true，不执行离线 OCR）" % why)
    pg = {
        "page_no": 1,
        "text": "",
        "method": "image_vision",
        "needs_ocr": True,
        "needs_vision": True,
        "notes": "视觉 OCR 失败：%s（不执行离线 OCR，不伪造文本）" % why,
    }
    if w:
        pg["width"] = w
    if h:
        pg["height"] = h
    return True, "none", [pg], "", notes, engines_used


def parse_pdf(path, script_dir, requested_engine="auto"):
    notes = []
    engines_used = []
    exe = find_pdftotext(script_dir)
    if not exe:
        return False, "none", [], "未找到 pdftotext（tools 目录与 PATH 均不可用），无法解析 PDF 文本", notes, engines_used
    try:
        p = subprocess.run([exe, "-layout", "-enc", "UTF-8", path, "-"],
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=180,
                           creationflags=NO_WINDOW)
    except Exception as e:
        return False, "pdftotext", [], "pdftotext 调用失败：%s" % e, notes, engines_used
    if p.returncode != 0:
        err = p.stderr.decode("utf-8", "replace").strip()
        return False, "pdftotext", [], "pdftotext 解析失败：%s" % (err or ("退出码 %d" % p.returncode)), notes, engines_used
    _append_engine(engines_used, _engine_entry("pdftotext", pdftotext_version(exe)))
    raw = p.stdout.decode("utf-8", "replace")
    chunks = raw.split("\f")
    # pdftotext 通常在每个页面结尾输出 \f（含最后一页），去掉末尾空块
    if chunks and chunks[-1].strip() == "":
        chunks = chunks[:-1]
    if not chunks:
        chunks = [raw]
    if len(chunks) > MAX_PAGES:
        notes.append("PDF 共 %d 页，超过上限 %d，仅解析前 %d 页" % (len(chunks), MAX_PAGES, MAX_PAGES))
        chunks = chunks[:MAX_PAGES]
    pages = []
    low_indices = []
    for i, ch in enumerate(chunks):
        txt = clean_text(ch).strip("\r\n")
        eff = effective_len(txt)
        needs_ocr = eff < 20
        pg = {
            "page_no": i + 1,
            "text": txt,
            "method": "pdf_text",
            "needs_ocr": needs_ocr,
            "needs_vision": False,
        }
        if needs_ocr:
            low_indices.append(i)
            pg["notes"] = "页面有效字符不足 20（%d），可能为扫描件需 OCR" % eff
        pages.append(pg)

    used_ocr = set()
    mode = _ocr_mode()
    if low_indices and mode == "off":
        notes.append("OCR 已禁用（--ocr off）：共 %d 页有效字符不足 20，保持 needs_ocr=true" % len(low_indices))
    elif low_indices and mode == "api":
        _ocr_pdf_low_pages_api(path, pages, low_indices, notes, engines_used)
        resolved = sum(1 for i in low_indices if not pages[i].get("needs_ocr"))
        if resolved:
            used_ocr.add("api_ocr")
            notes.append("共 %d 页文本层有效字符不足 20，其中 %d 页经视觉 OCR API 识别成功（api_ocr）"
                         % (len(low_indices), resolved))
        if resolved < len(low_indices):
            notes.append("共 %d 页有效字符不足 20 仍未解决，保持 needs_ocr=true（视觉 OCR API 不可用或失败，不执行离线 OCR，不伪造文本）"
                         % (len(low_indices) - resolved))
    elif low_indices:
        used_ocr = _ocr_pdf_low_pages(path, pages, low_indices, requested_engine, notes, engines_used)
        resolved = sum(1 for i in low_indices if not pages[i].get("needs_ocr"))
        if resolved:
            notes.append("共 %d 页文本层有效字符不足 20，其中 %d 页经 OCR 识别成功（%s）"
                         % (len(low_indices), resolved, "/".join(sorted(used_ocr)) if used_ocr else "unknown"))
        if resolved < len(low_indices):
            notes.append("共 %d 页有效字符不足 20 仍未解决，保持 needs_ocr=true（OCR 未执行或未识别出文本，不伪造文本）"
                         % (len(low_indices) - resolved))

    engine_name = "pdftotext"
    for name in ("rapidocr", "tesseract", "api_ocr"):
        if name in used_ocr:
            engine_name += "+" + name
    return True, engine_name, pages, "", notes, engines_used


def local_tag(el):
    t = el.tag
    if isinstance(t, str) and "}" in t:
        return t.rsplit("}", 1)[1]
    return t if isinstance(t, str) else ""


def parse_docx(path):
    notes = []
    engines_used = [_engine_entry("docx", None)]
    try:
        with zipfile.ZipFile(path) as z:
            check_zip_safety(z)
            names = z.namelist()
            if "word/document.xml" not in names:
                return False, "docx", [], "DOCX 缺少 word/document.xml", notes, engines_used
            data = safe_read(z, "word/document.xml")
    except ZipBombError as e:
        return False, "docx", [], "ZIP 安全校验失败：%s" % e, notes, engines_used
    except zipfile.BadZipFile:
        return False, "docx", [], "文件不是有效的 DOCX/ZIP 包", notes, engines_used
    try:
        root = ET.fromstring(data)
    except ET.ParseError as e:
        return False, "docx", [], "DOCX XML 解析失败：%s" % e, notes, engines_used

    pages_lines = [[]]

    def flush():
        pages_lines.append([])

    def walk_para(p):
        """按子节点顺序收集文本，遇到分页符则切页。"""
        buf = []
        for e in p.iter():
            lt = local_tag(e)
            if lt == "t" and e.text:
                buf.append(e.text)
            elif lt == "tab":
                buf.append("\t")
            elif lt == "br":
                if e.attrib and e.attrib.get("{http://schemas.openxmlformats.org/wordprocessingml/2006/main}type") == "page":
                    if buf:
                        pages_lines[-1].append("".join(buf))
                        buf = []
                    flush()
                else:
                    buf.append("\n")
            elif lt == "cr":
                buf.append("\n")
            elif lt == "lastRenderedPageBreak":
                if buf:
                    pages_lines[-1].append("".join(buf))
                    buf = []
                flush()
        if buf:
            pages_lines[-1].append("".join(buf))

    body = None
    for e in root.iter():
        if local_tag(e) == "body":
            body = e
            break
    if body is None:
        return False, "docx", [], "DOCX 缺少 body 节点", notes, engines_used
    for child in list(body):
        lt = local_tag(child)
        if lt == "p":
            walk_para(child)
        elif lt == "tbl":
            for p in child.iter():
                if local_tag(p) == "p":
                    walk_para(p)

    raw_pages = ["\n".join(lines) for lines in pages_lines]
    # 去掉末尾连续空页（仅保留至少 1 页）
    while len(raw_pages) > 1 and raw_pages[-1].strip() == "":
        raw_pages.pop()
    if len(raw_pages) > MAX_PAGES:
        notes.append("DOCX 共 %d 页，超过上限 %d，仅保留前 %d 页" % (len(raw_pages), MAX_PAGES, MAX_PAGES))
        raw_pages = raw_pages[:MAX_PAGES]
    pages = []
    for i, txt in enumerate(raw_pages):
        txt = clean_text(txt)
        pages.append({
            "page_no": i + 1,
            "text": txt,
            "method": "docx",
            "needs_ocr": False,
            "needs_vision": False,
        })
    return True, "docx", pages, "", notes, engines_used


def image_dims(path, ext):
    """尽力获取图片宽高（PNG/JPEG/BMP/GIF），失败返回 (None, None)。"""
    try:
        with open(path, "rb") as f:
            head = f.read(64 * 1024)
        if head.startswith(b"\x89PNG\r\n\x1a\n") and len(head) >= 24:
            w, h = struct.unpack(">II", head[16:24])
            return w, h
        if head.startswith(b"GIF8") and len(head) >= 10:
            w, h = struct.unpack("<HH", head[6:10])
            return w, h
        if head.startswith(b"BM") and len(head) >= 26:
            w, h = struct.unpack("<ii", head[18:26])
            return abs(w), abs(h)
        if head.startswith(b"\xff\xd8"):
            i = 2
            n = len(head)
            while i + 9 < n:
                if head[i] != 0xFF:
                    i += 1
                    continue
                marker = head[i + 1]
                if marker in (0xD8, 0xD9, 0x01) or 0xD0 <= marker <= 0xD7:
                    i += 2
                    continue
                seg_len = struct.unpack(">H", head[i + 2:i + 4])[0]
                if marker in (0xC0, 0xC1, 0xC2, 0xC3, 0xC5, 0xC6, 0xC7, 0xC9, 0xCA, 0xCB, 0xCD, 0xCE, 0xCF):
                    h, w = struct.unpack(">HH", head[i + 5:i + 9])
                    return w, h
                if seg_len < 2:
                    break
                i += 2 + seg_len
    except Exception:
        pass
    return None, None


def parse_image(path, ext, requested_engine="auto"):
    mode = _ocr_mode()
    if mode == "api":
        return _parse_image_api(path, ext)
    if mode == "off":
        notes = ["OCR 已禁用（--ocr off）：图片未执行 OCR，标记 needs_ocr=true（不伪造文本）"]
        w, h = image_dims(path, ext)
        pg = {
            "page_no": 1, "text": "", "method": "image_vision",
            "needs_ocr": True, "needs_vision": True,
            "notes": "OCR 已禁用（--ocr off），未执行任何 OCR（不伪造文本）",
        }
        if w:
            pg["width"] = w
        if h:
            pg["height"] = h
        return True, "none", [pg], "", notes, []

    notes = []
    engines_used = []
    w, h = image_dims(path, ext)

    if oe is None:
        notes.append("OCR 不可用：%s" % _ocr_unavailable_reason())
        pg = {
            "page_no": 1, "text": "", "method": "image_vision",
            "needs_ocr": True, "needs_vision": True,
            "notes": "OCR 适配模块不可用，需视觉服务识别",
        }
        if w:
            pg["width"] = w
        if h:
            pg["height"] = h
        return True, "none", [pg], "", notes, engines_used

    rapid_probe = oe.rapidocr_probe()
    tess = oe.find_tesseract()
    allow_rapid = requested_engine in ("auto", "rapidocr", "pdfium_rapidocr")
    allow_tess = requested_engine in ("auto", "tesseract")

    # 2) RapidOCR（首选）
    if allow_rapid:
        if not rapid_probe.get("available"):
            prefix = "请求引擎 RapidOCR 不可用" if requested_engine in ("rapidocr", "pdfium_rapidocr") else "RapidOCR 不可用"
            notes.append("%s：%s" % (prefix, rapid_probe.get("reason")))
        else:
            rr = oe.rapidocr_recognize_path(path)
            if rr.get("ok") and (rr.get("text") or "").strip():
                txt = clean_text(rr.get("text", "")).strip()
                notes.append("图片使用 RapidOCR 识别（engine=rapidocr）")
                pg = {
                    "page_no": 1,
                    "text": txt,
                    "method": "rapidocr",
                    "needs_ocr": False,
                    "needs_vision": False,
                    "engine": "rapidocr",
                }
                if rr.get("conf") is not None:
                    pg["conf"] = rr["conf"]
                clean_lines = []
                for l in (rr.get("lines") or []):
                    lt = clean_text(l.get("text", "")).strip()
                    if not lt:
                        continue
                    item = {"text": lt}
                    if l.get("conf") is not None:
                        item["conf"] = l["conf"]
                    clean_lines.append(item)
                if clean_lines:
                    pg["lines"] = clean_lines
                if w:
                    pg["width"] = w
                if h:
                    pg["height"] = h
                _append_engine(engines_used, oe.rapidocr_engine_info())
                return True, "rapidocr", [pg], "", notes, engines_used
            else:
                msg = rr.get("error") or "未识别出有效文本"
                notes.append("RapidOCR 未成功：%s" % msg)

    # 3) tesseract（次选 / 显式指定）
    if allow_tess:
        if not tess:
            if requested_engine == "tesseract":
                notes.append("请求引擎 tesseract 不可用：未找到 tesseract 可执行文件")
            elif requested_engine == "auto" and not (allow_rapid and rapid_probe.get("available")):
                notes.append("未找到 tesseract 可执行文件")
        else:
            tr = oe.tesseract_ocr_path(tess, path)
            for n in tr.get("notes") or []:
                if n not in notes:
                    notes.append(n)
            if tr.get("ok") and (tr.get("text") or "").strip():
                txt = clean_text(tr.get("text", "")).strip()
                notes.append("图片使用本地 tesseract OCR（engine=tesseract）")
                pg = {
                    "page_no": 1,
                    "text": txt,
                    "method": "image_ocr",
                    "needs_ocr": False,
                    "needs_vision": False,
                    "engine": "tesseract",
                }
                if w:
                    pg["width"] = w
                if h:
                    pg["height"] = h
                _append_engine(engines_used, oe.tesseract_engine_info(tess))
                return True, "tesseract", [pg], "", notes, engines_used
            else:
                msg = tr.get("error") or "未识别出有效文本"
                notes.append("tesseract 未识别出有效文本：%s" % msg)

    # 4) 无可用 OCR/视觉能力：不伪造文本，标记 needs_vision
    if requested_engine in ("rapidocr", "pdfium_rapidocr"):
        why = "请求的 RapidOCR 引擎不可用或未识别出文本"
    elif requested_engine == "tesseract":
        why = "请求的 tesseract 引擎不可用或未识别出文本"
    elif tess:
        why = "本地 OCR 引擎（RapidOCR/tesseract）均未识别出有效文本"
    else:
        why = "未配置视觉服务（%s）且无可用本地 OCR 引擎（RapidOCR/tesseract）" % VISION_URL_ENV
    notes.append(why + "，标记 needs_vision=true（不伪造文本）")
    pg = {
        "page_no": 1,
        "text": "",
        "method": "image_vision",
        "needs_ocr": False,
        "needs_vision": True,
        "notes": "无可用 OCR 结果，需视觉服务识别（不伪造文本）",
    }
    if w:
        pg["width"] = w
    if h:
        pg["height"] = h
    return True, "none", [pg], "", notes, engines_used


def parse_plain(path):
    notes = []
    txt, enc = read_text_file(path)
    notes.append("文本编码：%s" % enc)
    # 先按分页符拆页，再逐页清洗（clean_text 会移除 \f 控制字符）
    chunks = txt.replace("\r\n", "\n").replace("\r", "\n").split("\f")
    if chunks and len(chunks) > 1 and chunks[-1] == "":
        chunks = chunks[:-1]
    if len(chunks) > MAX_PAGES:
        notes.append("文本共 %d 页（分页符），超过上限 %d，仅解析前 %d 页" % (len(chunks), MAX_PAGES, MAX_PAGES))
        chunks = chunks[:MAX_PAGES]
    pages = []
    for i, ch in enumerate(chunks):
        pages.append({
            "page_no": i + 1,
            "text": clean_text(ch).strip("\n"),
            "method": "plain",
            "needs_ocr": False,
            "needs_vision": False,
        })
    return True, "plain", pages, "", notes, [_engine_entry("plain", None)]


def build_result(ok, engine, pages, error="", notes=None, engines_used=None, engine_requested="auto"):
    return {
        "ok": bool(ok),
        "engine": engine or "none",
        "engine_requested": engine_requested or "auto",
        "engines_used": list(engines_used or []),
        "ocr_api_used": bool(_API_USED),
        "ocr_mode": _ocr_mode(),
        "pages": pages or [],
        "total_pages": len(pages or []),
        "notes": "；".join(notes) if isinstance(notes, list) else (notes or ""),
        "error": error or "",
    }


def _parse_cli_args(argv):
    """解析 CLI：<in> <out> | <in> --out <out>，可选 --engine/--ocr/--token/--db/--vision-url 等。"""
    in_path = None
    out_path = None
    engine = "auto"
    ocr_mode = None
    token = None
    db_path = None
    vision_url = None
    vision_timeout = None
    case_id = None
    evidence_id = None
    err = None

    def _need_val(i, name):
        if i + 1 >= len(argv):
            return None, "--%s 缺少取值" % name
        return argv[i + 1], None

    i = 0
    while i < len(argv):
        a = argv[i]
        if a == "--out":
            v, e = _need_val(i, "out")
            if e:
                err = e
                break
            out_path = v
            i += 2
        elif a.startswith("--out="):
            out_path = a.split("=", 1)[1]
            i += 1
        elif a == "--engine":
            v, e = _need_val(i, "engine")
            if e:
                err = e
                break
            engine = v
            i += 2
        elif a.startswith("--engine="):
            engine = a.split("=", 1)[1]
            i += 1
        elif a == "--ocr":
            v, e = _need_val(i, "ocr")
            if e:
                err = e
                break
            ocr_mode = v
            i += 2
        elif a.startswith("--ocr="):
            ocr_mode = a.split("=", 1)[1]
            i += 1
        elif a == "--token":
            v, e = _need_val(i, "token")
            if e:
                err = e
                break
            token = v
            i += 2
        elif a.startswith("--token="):
            token = a.split("=", 1)[1]
            i += 1
        elif a == "--db":
            v, e = _need_val(i, "db")
            if e:
                err = e
                break
            db_path = v
            i += 2
        elif a.startswith("--db="):
            db_path = a.split("=", 1)[1]
            i += 1
        elif a == "--vision-url":
            v, e = _need_val(i, "vision-url")
            if e:
                err = e
                break
            vision_url = v
            i += 2
        elif a.startswith("--vision-url="):
            vision_url = a.split("=", 1)[1]
            i += 1
        elif a == "--vision-timeout":
            v, e = _need_val(i, "vision-timeout")
            if e:
                err = e
                break
            vision_timeout = v
            i += 2
        elif a.startswith("--vision-timeout="):
            vision_timeout = a.split("=", 1)[1]
            i += 1
        elif a == "--case-id":
            v, e = _need_val(i, "case-id")
            if e:
                err = e
                break
            case_id = v
            i += 2
        elif a.startswith("--case-id="):
            case_id = a.split("=", 1)[1]
            i += 1
        elif a == "--evidence-id":
            v, e = _need_val(i, "evidence-id")
            if e:
                err = e
                break
            evidence_id = v
            i += 2
        elif a.startswith("--evidence-id="):
            evidence_id = a.split("=", 1)[1]
            i += 1
        elif a in ("-h", "--help"):
            err = "HELP"
            break
        elif a.startswith("--"):
            err = "未知参数：%s" % a
            break
        elif in_path is None:
            in_path = a
            i += 1
        elif out_path is None:
            out_path = a
            i += 1
        else:
            err = "多余参数：%s" % a
            break
    if not err:
        if engine not in VALID_ENGINES:
            err = "无效的 --engine 取值：%r（可选：%s）" % (engine, "|".join(VALID_ENGINES))
        elif ocr_mode is not None and ocr_mode not in VALID_OCR_MODES:
            err = "无效的 --ocr 取值：%r（可选：%s）" % (ocr_mode, "|".join(VALID_OCR_MODES))
        elif vision_timeout is not None:
            try:
                ft = float(vision_timeout)
                if ft <= 0:
                    raise ValueError()
                vision_timeout = ft
            except Exception:
                err = "无效的 --vision-timeout 取值：%r" % (vision_timeout,)
    return {
        "in_path": in_path,
        "out_path": out_path,
        "engine": engine,
        "ocr": ocr_mode,
        "token": token,
        "db": db_path,
        "vision_url": vision_url,
        "vision_timeout": vision_timeout,
        "case_id": case_id,
        "evidence_id": evidence_id,
        "err": err,
    }


def main():
    global _API_USED
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    _reset_runtime_state()
    argv = sys.argv[1:]
    usage = ("用法: python ocr_pages.py <输入文件> <输出JSON> | --out <输出JSON> "
             "[--ocr api|offline|off] [--engine auto|rapidocr|tesseract|pdfium_rapidocr] "
             "[--token TOKEN] [--db PATH] [--vision-url URL] [--vision-timeout SEC]")
    if len(argv) < 2:
        print(usage, file=sys.stderr)
        return 2
    opts = _parse_cli_args(argv)
    if opts["err"] == "HELP":
        print(usage)
        return 0
    if opts["err"]:
        print(opts["err"] + "\n" + usage, file=sys.stderr)
        return 2
    in_path = opts["in_path"]
    out_path = opts["out_path"]
    engine = opts["engine"]
    if not in_path:
        print("缺少输入文件路径\n" + usage, file=sys.stderr)
        return 2
    if not out_path:
        print("缺少输出 JSON 路径\n" + usage, file=sys.stderr)
        return 2

    # 生效 OCR 策略：显式 --ocr 优先；--engine rapidocr/tesseract/pdfium_rapidocr 视为 offline 显式请求
    if opts["ocr"] is not None:
        ocr_mode = opts["ocr"]
    elif engine != "auto":
        ocr_mode = "offline"
    else:
        ocr_mode = "api"
    token, token_source = _resolve_token(opts["token"], opts["db"])
    _CFG.update({
        "ocr_mode": ocr_mode,
        "token": token,
        "token_source": token_source,
        "vision_url": opts["vision_url"],
        "vision_timeout": opts["vision_timeout"],
        "case_id": opts["case_id"] or os.environ.get("XIZHAO_CASE_ID", ""),
        "evidence_id": opts["evidence_id"] or os.environ.get("XIZHAO_EVIDENCE_ID", ""),
        "db": opts["db"],
    })
    if engine != "auto":
        engine_requested = engine
    elif ocr_mode == "api":
        engine_requested = "api"
    elif ocr_mode == "off":
        engine_requested = "off"
    else:
        engine_requested = "auto"

    script_dir = os.path.dirname(os.path.abspath(__file__))
    res = None
    try:
        if not os.path.isfile(in_path):
            res = build_result(False, "none", [], "文件不存在：%s" % in_path,
                               engine_requested=engine_requested)
        else:
            ext = os.path.splitext(in_path)[1].lower().lstrip(".")
            kind = sniff_kind(in_path, ext)
            if kind == "zip":
                # 检查是否为 docx
                try:
                    with zipfile.ZipFile(in_path) as z:
                        names = z.namelist()
                    if any(n.startswith("word/") for n in names):
                        kind = "docx"
                    else:
                        kind = "other"
                except Exception:
                    kind = "other"
            if kind == "pdf":
                ok, eng, pages, err, notes, engines_used = parse_pdf(in_path, script_dir, engine)
                res = build_result(ok, eng, pages, err, notes, engines_used, engine_requested)
            elif kind == "docx":
                ok, eng, pages, err, notes, engines_used = parse_docx(in_path)
                res = build_result(ok, eng, pages, err, notes, engines_used, engine_requested)
            elif kind == "image":
                ok, eng, pages, err, notes, engines_used = parse_image(in_path, ext, engine)
                res = build_result(ok, eng, pages, err, notes, engines_used, engine_requested)
            elif kind == "text":
                ok, eng, pages, err, notes, engines_used = parse_plain(in_path)
                res = build_result(ok, eng, pages, err, notes, engines_used, engine_requested)
            else:
                res = build_result(False, "none", [], "不支持的文件类型：%s" % (ext or "unknown"),
                                   engine_requested=engine_requested)
    except Exception as e:
        res = build_result(False, "none", [], "解析异常：%s" % e, engine_requested=engine_requested)

    if res is None:
        res = build_result(False, "none", [], "解析失败", engine_requested=engine_requested)
    out_dir = os.path.dirname(os.path.abspath(out_path))
    if out_dir and not os.path.isdir(out_dir):
        os.makedirs(out_dir, exist_ok=True)
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(res, f, ensure_ascii=False)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except SystemExit:
        raise
    except Exception as e:
        try:
            sys.stderr.write("ocr_pages.py 异常: %s\n" % e)
        except Exception:
            pass
        sys.exit(1)
