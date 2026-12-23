#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ocr_engines.py - OCR 可选引擎适配层（RapidOCR / pypdfium2 / tesseract CLI）

设计原则：
  * 所有可选依赖都在真正需要时才 import；未安装/初始化失败会返回明确的
    available=False 与 reason，绝不伪造识别文本或假装引擎可用。
  * RapidOCR 同时兼容 `rapidocr_onnxruntime`（旧 API：engine(img) -> (result, elapse)）
    与 `rapidocr`（新 API：返回带 txts/scores 属性的对象）；统一输出
    {"ok", "text", "lines":[{"text","conf"}], "conf", "error"}。
  * pypdfium2 仅用于把 PDF 指定页渲染成 300dpi PNG；优先用 Pillow 导出 PNG，
    若 Pillow 不可用则直接从位图缓冲区构造 PNG（纯 zlib+struct）。
  * tesseract 作为次选 CLI，保持原有 chi_sim+eng -> 默认语言 的重试顺序。

本模块不直接依赖 ocr_pages.py，可被测试独立调用。
"""
import importlib.metadata
import importlib.util
import io
import os
import re
import shutil
import struct
import subprocess
import sys
import zlib

NO_WINDOW = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0
PDF_RENDER_DPI = 300

_SPEC_CACHE = {}
_VERSION_CACHE = {}
_RAPID_STATE = {"loaded": False, "engine": None, "error": None, "probe": None}


def _has_module(name):
    if name in _SPEC_CACHE:
        return _SPEC_CACHE[name]
    try:
        ok = importlib.util.find_spec(name) is not None
    except Exception:
        ok = False
    _SPEC_CACHE[name] = ok
    return ok


def _dist_version(*names):
    for n in names:
        try:
            return importlib.metadata.version(n)
        except Exception:
            continue
    return None


# ---------------------------------------------------------------------------
# RapidOCR
# ---------------------------------------------------------------------------

def rapidocr_probe():
    """探测 RapidOCR 是否可用（不创建引擎实例，不加载模型）。"""
    if _RAPID_STATE["probe"] is not None:
        return dict(_RAPID_STATE["probe"])
    info = {
        "name": "rapidocr",
        "available": False,
        "package": None,
        "version": None,
        "onnxruntime_version": _dist_version("onnxruntime") if _has_module("onnxruntime") else None,
        "reason": "",
    }
    has_old = _has_module("rapidocr_onnxruntime")
    has_new = _has_module("rapidocr")
    if not has_old and not has_new:
        info["reason"] = "未安装 RapidOCR（需要 rapidocr_onnxruntime 或 rapidocr 以及 onnxruntime）"
    elif not _has_module("onnxruntime"):
        info["reason"] = "已安装 RapidOCR 包但缺少 onnxruntime，无法运行"
    else:
        if has_old:
            info["package"] = "rapidocr_onnxruntime"
            info["version"] = _dist_version("rapidocr-onnxruntime", "rapidocr_onnxruntime")
        else:
            info["package"] = "rapidocr"
            info["version"] = _dist_version("rapidocr")
        info["available"] = True
    _RAPID_STATE["probe"] = dict(info)
    return info


def _load_rapidocr():
    """按需加载并初始化 RapidOCR 引擎；返回 (engine, error)。"""
    probe = rapidocr_probe()
    if not probe["available"]:
        return None, probe["reason"]
    if _RAPID_STATE["loaded"]:
        return _RAPID_STATE["engine"], _RAPID_STATE["error"]
    _RAPID_STATE["loaded"] = True
    try:
        pkg = probe["package"]
        if pkg == "rapidocr_onnxruntime":
            from rapidocr_onnxruntime import RapidOCR  # type: ignore
        else:
            from rapidocr import RapidOCR  # type: ignore
        engine = RapidOCR()
        _RAPID_STATE["engine"] = engine
        _RAPID_STATE["error"] = None
        return engine, None
    except Exception as e:
        msg = "RapidOCR 初始化失败：%s: %s" % (type(e).__name__, e)
        _RAPID_STATE["engine"] = None
        _RAPID_STATE["error"] = msg
        return None, msg


def _to_float_or_none(v):
    if v is None:
        return None
    try:
        return float(v)
    except Exception:
        return None


def _rapid_lines_from_output(output):
    """把 RapidOCR 新旧 API 输出规范化为 [{"text","conf"}]。"""
    if output is None:
        return []
    # 新 API: RapidOCROutput 或 dict 带 txts/scores
    txts = None
    scores = None
    if hasattr(output, "txts"):
        txts = getattr(output, "txts")
        scores = getattr(output, "scores", None)
    elif isinstance(output, dict) and ("txts" in output or "txt" in output):
        txts = output.get("txts", output.get("txt"))
        scores = output.get("scores", output.get("score"))
    if isinstance(txts, (list, tuple)) or (txts is not None and not isinstance(txts, (str, bytes))):
        try:
            txts_list = list(txts)
        except TypeError:
            txts_list = [txts]
        if scores is None:
            score_list = [None] * len(txts_list)
        elif isinstance(scores, (str, bytes)):
            score_list = [scores]
        else:
            try:
                score_list = list(scores)
            except TypeError:
                score_list = [scores]
        lines = []
        for i, t in enumerate(txts_list):
            if t is None:
                continue
            s = str(t).strip()
            if not s:
                continue
            sc = _to_float_or_none(score_list[i] if i < len(score_list) else None)
            line = {"text": s}
            if sc is not None:
                line["conf"] = round(sc, 4)
            lines.append(line)
        return lines
    if isinstance(txts, str):
        s = txts.strip()
        return ([{"text": s}] if s else [])

    # 旧 API: engine(img) -> (result, elapse)
    res = output
    if isinstance(output, tuple) and len(output) == 2:
        first, second = output
        if hasattr(first, "txts") or (isinstance(first, dict) and "txts" in first):
            return _rapid_lines_from_output(first)
        # 如果把 (result, elapse) 解包；result 可能为 None
        res = first
    if isinstance(res, dict):
        res = [res]
    if not isinstance(res, (list, tuple)):
        return []
    lines = []
    for item in res:
        if item is None:
            continue
        txt = None
        sc = None
        if isinstance(item, dict):
            txt = item.get("txt", item.get("text"))
            sc = item.get("score", item.get("conf"))
        elif isinstance(item, (list, tuple)):
            if len(item) >= 3 and isinstance(item[1], str):
                txt = item[1]
                sc = item[2]
            elif len(item) == 2 and isinstance(item[0], str):
                txt = item[0]
                sc = item[1]
            else:
                continue
        elif isinstance(item, str):
            txt = item
        else:
            continue
        if txt is None:
            continue
        s = str(txt).strip()
        if not s:
            continue
        scf = _to_float_or_none(sc)
        line = {"text": s}
        if scf is not None:
            line["conf"] = round(scf, 4)
        lines.append(line)
    return lines


def rapidocr_recognize_path(path):
    """用 RapidOCR 识别单张图片路径。

    返回 {"ok": bool, "text": str, "lines": [{"text","conf"}], "conf": float|None,
          "error": str}
    ok=True 表示引擎真实执行成功（text 可能为空）；ok=False 表示不可用/调用失败。
    """
    engine, err = _load_rapidocr()
    if engine is None:
        return {"ok": False, "text": "", "lines": [], "conf": None,
                "error": err or "RapidOCR 不可用"}
    try:
        output = engine(path)
        lines = _rapid_lines_from_output(output)
    except Exception as e:
        return {"ok": False, "text": "", "lines": [], "conf": None,
                "error": "RapidOCR 识别失败：%s: %s" % (type(e).__name__, e)}
    text = "\n".join(l["text"] for l in lines)
    confs = [l["conf"] for l in lines if "conf" in l]
    avg = round(sum(confs) / len(confs), 4) if confs else None
    return {"ok": True, "text": text, "lines": lines, "conf": avg, "error": ""}


def rapidocr_engine_info(used=False):
    """返回 engines_used 条目（name/version 等）。"""
    probe = rapidocr_probe()
    entry = {"name": "rapidocr", "version": probe.get("version")}
    if probe.get("package"):
        entry["package"] = probe.get("package")
    if probe.get("onnxruntime_version"):
        entry["onnxruntime"] = probe.get("onnxruntime_version")
    return entry


# ---------------------------------------------------------------------------
# pypdfium2 PDF 渲染
# ---------------------------------------------------------------------------

def pdfium_probe():
    available = _has_module("pypdfium2")
    return {
        "name": "pypdfium2",
        "available": available,
        "version": _dist_version("pypdfium2") if available else None,
        "reason": "" if available else "未安装 pypdfium2，无法把扫描 PDF 页渲染为图片",
    }


def _png_chunk(tag, data):
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)


def _encode_rgb_png(width, height, rows_rgb):
    """rows_rgb: list[bytes] 每行 3*width 的 RGB 数据（filter 0）。"""
    raw = b"".join(b"\x00" + bytes(r) for r in rows_rgb)
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + _png_chunk(b"IHDR", ihdr)
            + _png_chunk(b"IDAT", zlib.compress(raw, 6)) + _png_chunk(b"IEND", b""))


def _bitmap_to_png_bytes(bitmap):
    """把 pypdfium2 位图导出为 PNG 字节；优先 Pillow，失败则按原始缓冲区构造。"""
    width = int(bitmap.width)
    height = int(bitmap.height)
    try:
        pil = bitmap.to_pil()
        buf = io.BytesIO()
        pil.save(buf, format="PNG")
        return buf.getvalue(), width, height
    except Exception:
        pass
    n = int(getattr(bitmap, "n_channels", 3))
    stride = int(getattr(bitmap, "stride", width * n))
    mode = str(getattr(bitmap, "mode", ""))
    raw = bytes(bitmap.buffer)
    if len(raw) < stride * height:
        raise RuntimeError("pypdfium2 位图缓冲区长度不足（%d < %d）" % (len(raw), stride * height))
    rows = []
    if n == 1:
        for y in range(height):
            row = raw[y * stride:y * stride + width]
            rgb = bytearray(width * 3)
            for x in range(width):
                v = row[x]
                rgb[3 * x:3 * x + 3] = bytes((v, v, v))
            rows.append(rgb)
    elif n >= 3:
        # pypdfium2 默认 mode=BGR/BGRX；如 mode 明确为 RGB/RGBA 则按 RGB 处理
        rgb_order = mode.upper().startswith("RGB")
        for y in range(height):
            row = raw[y * stride:y * stride + width * n]
            rgb = bytearray(width * 3)
            for x in range(width):
                i = x * n
                if rgb_order:
                    r, g, b = row[i], row[i + 1], row[i + 2]
                else:
                    b, g, r = row[i], row[i + 1], row[i + 2]
                rgb[3 * x] = r
                rgb[3 * x + 1] = g
                rgb[3 * x + 2] = b
            rows.append(rgb)
    else:
        raise RuntimeError("pypdfium2 位图通道数不支持：%s" % n)
    return _encode_rgb_png(width, height, rows), width, height


def render_pdf_pages(pdf_path, page_indices, out_dir, dpi=PDF_RENDER_DPI):
    """用 pypdfium2 将指定 0-based 页渲染为 PNG 到 out_dir。

    返回 dict: {page_index: {"path": png_path|None, "width": w, "height": h, "error": str}}
    pypdfium2 未安装或 PDF 无法打开时抛出 RuntimeError（带明确原因）。
    """
    probe = pdfium_probe()
    if not probe["available"]:
        raise RuntimeError(probe["reason"])
    try:
        import pypdfium2 as pdfium  # type: ignore
    except Exception as e:
        raise RuntimeError("pypdfium2 导入失败：%s: %s" % (type(e).__name__, e))
    os.makedirs(out_dir, exist_ok=True)
    try:
        doc = pdfium.PdfDocument(pdf_path)
        npages = len(doc)
    except Exception as e:
        raise RuntimeError("pypdfium2 打开 PDF 失败：%s: %s" % (type(e).__name__, e))
    results = {}
    try:
        for idx in page_indices:
            if not isinstance(idx, int) or idx < 0 or idx >= npages:
                results[idx] = {"path": None, "width": None, "height": None,
                                "error": "页码越界（0-based %r，共 %d 页）" % (idx, npages)}
                continue
            page = None
            bitmap = None
            try:
                page = doc[idx]
                bitmap = page.render(scale=float(dpi) / 72.0)
                png_bytes, w, h = _bitmap_to_png_bytes(bitmap)
                out_path = os.path.join(out_dir, "page_%04d.png" % (idx + 1))
                with open(out_path, "wb") as f:
                    f.write(png_bytes)
                results[idx] = {"path": out_path, "width": w, "height": h, "error": ""}
            except Exception as e:
                results[idx] = {"path": None, "width": None, "height": None,
                                "error": "第 %d 页渲染失败：%s: %s" % (idx + 1, type(e).__name__, e)}
            finally:
                if bitmap is not None:
                    try:
                        bitmap.close()
                    except Exception:
                        pass
                if page is not None:
                    try:
                        page.close()
                    except Exception:
                        pass
    finally:
        try:
            doc.close()
        except Exception:
            pass
    return results


def pdfium_engine_info():
    probe = pdfium_probe()
    return {"name": "pypdfium2", "version": probe.get("version")}


# ---------------------------------------------------------------------------
# tesseract CLI
# ---------------------------------------------------------------------------

def find_tesseract():
    env = os.environ.get("TESSERACT_EXE") or os.environ.get("OCR_TESSERACT")
    if env and os.path.isfile(env):
        return env
    found = shutil.which("tesseract")
    if found:
        return found
    for cand in (r"C:\Program Files\Tesseract-OCR\tesseract.exe",
                 r"C:\Program Files (x86)\Tesseract-OCR\tesseract.exe"):
        if os.path.isfile(cand):
            return cand
    return None


def tesseract_version(exe):
    if not exe:
        return None
    if exe in _VERSION_CACHE:
        return _VERSION_CACHE[exe]
    ver = None
    try:
        p = subprocess.run([exe, "--version"], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           timeout=10, creationflags=NO_WINDOW)
        out = (p.stdout + p.stderr).decode("utf-8", "replace")
        m = re.search(r"tesseract\s+v?([0-9]+(?:\.[0-9]+)+)", out, re.IGNORECASE)
        if m:
            ver = m.group(1)
    except Exception:
        ver = None
    _VERSION_CACHE[exe] = ver
    return ver


def tesseract_ocr_path(exe, image_path, timeout=120):
    """调用 tesseract CLI 识别图片。

    返回 {"ok": bool, "text": str, "notes": [str], "error": str}；
    ok=True 仅当真实识别出非空文本；失败不伪造文本。
    """
    if not exe:
        return {"ok": False, "text": "", "notes": [], "error": "未找到 tesseract 可执行文件"}
    notes = []
    last_err = ""
    for lang in ("chi_sim+eng", None):
        cmd = [exe, image_path, "stdout"]
        if lang:
            cmd += ["-l", lang]
        try:
            p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                               timeout=timeout, creationflags=NO_WINDOW)
        except Exception as e:
            last_err = "tesseract 调用失败：%s" % e
            notes.append(last_err)
            continue
        if p.returncode == 0:
            txt = p.stdout.decode("utf-8", "replace").replace("\x00", "").strip()
            if txt:
                return {"ok": True, "text": txt, "notes": notes, "error": ""}
            last_err = "tesseract 未识别出有效文本（lang=%s）" % (lang or "default")
            notes.append(last_err)
        else:
            err = p.stderr.decode("utf-8", "replace").strip()[:200]
            last_err = "tesseract 失败（lang=%s，退出码 %d）：%s" % (lang or "default", p.returncode, err or "无错误输出")
            notes.append(last_err)
    return {"ok": False, "text": "", "notes": notes, "error": last_err or "tesseract 未识别出文本"}


def tesseract_engine_info(exe):
    return {"name": "tesseract", "version": tesseract_version(exe)}
