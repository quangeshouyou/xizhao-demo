#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""test_ocr_upgrade.py - OCR 引擎升级回归/真实验证

运行：python scripts/test_ocr_upgrade.py
特点：
  * 测试材料全部由本脚本生成（纯标准库 PNG 位图文字、手工多页 PDF、扫描图像 PDF）。
  * 依据本机实际可选依赖分支断言：
      - RapidOCR 已安装：真实识别并断言 text 非空、method=rapidocr、lines/conf；
      - RapidOCR 未安装：验证回退路径（tesseract 或 needs_vision/needs_ocr）与 notes 明确；
      - pypdfium2 已安装：验证 PDF 页渲染 PNG 与 300dpi 尺寸；
      - 未安装：显式验证降级标记，不伪造文本。
  * 输出 [PASS]/[FAIL]，全部通过退出码 0。
"""
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zipfile
import zlib

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
if SCRIPT_DIR not in sys.path:
    sys.path.insert(0, SCRIPT_DIR)

import ocr_engines as oe  # noqa: E402
import ocr_pages  # noqa: E402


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


# ---------------------------------------------------------------------------
# 测试材料生成
# ---------------------------------------------------------------------------

FONT_5X7 = {
    "H": ["10001", "10001", "10001", "11111", "10001", "10001", "10001"],
    "E": ["11111", "10000", "10000", "11110", "10000", "10000", "11111"],
    "L": ["10000", "10000", "10000", "10000", "10000", "10000", "11111"],
    "O": ["01110", "10001", "10001", "10001", "10001", "10001", "01110"],
    "W": ["10001", "10001", "10001", "10101", "10101", "10101", "01010"],
    "R": ["11110", "10001", "10001", "11110", "10100", "10010", "10001"],
    "D": ["11110", "10001", "10001", "10001", "10001", "10001", "11110"],
    " ": ["00000"] * 7,
}


def render_text_pixels(text, scale=14, gap=1, margin=5):
    """用 5x7 点阵放大生成灰度像素（0 黑 / 255 白），纯标准库。"""
    glyphs = [FONT_5X7[c] for c in text]
    gw = 5
    h = 7
    width = (margin * 2 + len(glyphs) * gw + (len(glyphs) - 1) * gap) * scale
    height = (margin * 2 + h) * scale
    px = bytearray([255]) * (width * height)
    x0 = margin * scale
    y0 = margin * scale
    for gi, g in enumerate(glyphs):
        gx = x0 + gi * (gw + gap) * scale
        for ry, row in enumerate(g):
            for rx, ch in enumerate(row):
                if ch == "1":
                    for dy in range(scale):
                        start = (y0 + ry * scale + dy) * width + gx + rx * scale
                        px[start:start + scale] = b"\x00" * scale
    return width, height, bytes(px)


def write_png_gray(path, width, height, gray, filter_type=0):
    """纯标准库写 8-bit 灰度 PNG；filter_type 支持 0/1/2 做反滤波自测用。"""
    rows = []
    bpp = 1
    prev = bytes(width)
    for y in range(height):
        cur = gray[y * width:(y + 1) * width]
        if filter_type == 0:
            rows.append(b"\x00" + cur)
        elif filter_type == 1:  # Sub
            enc = bytearray(cur)
            for i in range(width - 1, 0, -1):
                enc[i] = (cur[i] - cur[i - bpp]) & 0xFF
            rows.append(b"\x01" + bytes(enc))
        elif filter_type == 2:  # Up
            enc = bytes((cur[i] - prev[i]) & 0xFF for i in range(width))
            rows.append(b"\x02" + enc)
        else:
            raise ValueError(filter_type)
        prev = cur
    raw = b"".join(rows)

    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


def build_pdf(path, specs):
    """手工构造最小 PDF。

    specs 元素:
      ("text", "ASCII text")                         文本层页
      ("image_gray", width, height, raw_gray_bytes)  整页灰度图像 XObject 页
    """
    objs = {}
    objs[1] = b"<< /Type /Catalog /Pages 2 0 R >>"
    objs[3] = b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"
    next_id = 4
    page_ids = []
    for spec in specs:
        kind = spec[0]
        page_id = next_id
        content_id = next_id + 1
        next_id += 2
        if kind == "text":
            text = spec[1]
            esc = text.replace("\\", "\\\\").replace("(", "\\(").replace(")", "\\)")
            content = ("BT /F1 20 Tf 72 720 Td (%s) Tj ET" % esc).encode("latin-1")
            page = (b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
                    b"/Resources << /Font << /F1 3 0 R >> >> /Contents %d 0 R >>" % content_id)
        elif kind == "image_gray":
            w, h, raw = spec[1], spec[2], spec[3]
            assert len(raw) == w * h
            img_id = next_id
            next_id += 1
            comp = zlib.compress(raw, 6)
            # 将 1 像素对应 72/300 pt，保证 300dpi 渲染回原始像素尺寸
            w_pt = w * 72.0 / 300.0
            h_pt = h * 72.0 / 300.0
            mbox = ("0 0 %.3f %.3f" % (w_pt, h_pt)).encode("ascii")
            content = ("q %.3f 0 0 %.3f 0 0 cm /Im0 Do Q" % (w_pt, h_pt)).encode("ascii")
            objs[img_id] = (b"<< /Type /XObject /Subtype /Image /Width %d /Height %d "
                            b"/ColorSpace /DeviceGray /BitsPerComponent 8 /Filter /FlateDecode /Length %d >>\nstream\n"
                            % (w, h, len(comp))) + comp + b"\nendstream"
            page = (b"<< /Type /Page /Parent 2 0 R /MediaBox [" + mbox + b"] "
                    b"/Resources << /XObject << /Im0 %d 0 R >> >> /Contents %d 0 R >>" % (img_id, content_id))
        else:
            raise ValueError("unknown pdf spec %r" % (kind,))
        objs[page_id] = page
        objs[content_id] = b"<< /Length %d >>\nstream\n" % len(content) + content + b"\nendstream"
        page_ids.append(page_id)
    kids = b" ".join(b"%d 0 R" % pid for pid in page_ids)
    objs[2] = b"<< /Type /Pages /Kids [" + kids + b"] /Count %d >>" % len(page_ids)

    out = bytearray(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
    offsets = {}
    for num in sorted(objs):
        offsets[num] = len(out)
        out += b"%d 0 obj\n" % num + objs[num] + b"\nendobj\n"
    xref = len(out)
    maxobj = max(objs)
    out += b"xref\n0 %d\n" % (maxobj + 1)
    out += b"0000000000 65535 f \n"
    for num in range(1, maxobj + 1):
        if num in offsets:
            out += ("%010d 00000 n \n" % offsets[num]).encode("ascii")
        else:
            out += b"0000000000 65535 f \n"
    out += b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (maxobj + 1, xref)
    with open(path, "wb") as f:
        f.write(bytes(out))


def build_docx(path, paragraphs):
    body = "".join('<w:p><w:r><w:t xml:space="preserve">%s</w:t></w:r></w:p>' % p.replace("&", "&amp;").replace("<", "&lt;") for p in paragraphs)
    doc = ('<?xml version="1.0" encoding="UTF-8" standalone="yes"?>'
           '<w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main">'
           '<w:body>' + body + '</w:body></w:document>')
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("word/document.xml", doc.encode("utf-8"))


def run_ocr(input_path, out_dir, engine=None, positional=False, tag="out", ocr="offline"):
    """本测试回归旧离线引擎行为，默认显式 --ocr offline（API-first 默认策略见 test_ocr_api_first.py）。"""
    out_path = os.path.join(out_dir, "%s_%s.json" % (tag, engine or "default"))
    script = os.path.join(SCRIPT_DIR, "ocr_pages.py")
    cmd = [sys.executable, script, input_path]
    if positional:
        cmd.append(out_path)
    else:
        cmd += ["--out", out_path]
    if ocr:
        cmd += ["--ocr", ocr]
    if engine:
        cmd += ["--engine", engine]
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=240, cwd=SCRIPT_DIR)
    res = None
    if os.path.isfile(out_path):
        try:
            with open(out_path, "r", encoding="utf-8") as f:
                res = json.load(f)
        except Exception:
            res = None
    return p.returncode, res, p.stdout.decode("utf-8", "replace"), p.stderr.decode("utf-8", "replace")


def legacy_schema_ok(res):
    if not isinstance(res, dict):
        return False
    for k in ("ok", "engine", "pages", "total_pages", "notes", "error"):
        if k not in res:
            return False
    if not isinstance(res.get("pages"), list):
        return False
    for pg in res["pages"]:
        for k in ("page_no", "text", "method", "needs_ocr", "needs_vision"):
            if k not in pg:
                return False
    return True


def engine_names(res):
    return [e.get("name") for e in (res.get("engines_used") or []) if isinstance(e, dict)]


def main():
    r = Runner()
    tmp = tempfile.mkdtemp(prefix="test_ocr_upgrade_")
    try:
        rapid = oe.rapidocr_probe()
        pdfium = oe.pdfium_probe()
        tess = oe.find_tesseract()
        tess_ver = oe.tesseract_version(tess) if tess else None
        pdftotext = ocr_pages.find_pdftotext(SCRIPT_DIR)
        pdftotext_ver = ocr_pages.pdftotext_version(pdftotext) if pdftotext else None

        r.section("环境探测（真实可选依赖）")
        print("RapidOCR: available=%s package=%s version=%s reason=%s"
              % (rapid.get("available"), rapid.get("package"), rapid.get("version"), rapid.get("reason")))
        print("pypdfium2: available=%s version=%s" % (pdfium.get("available"), pdfium.get("version")))
        print("tesseract: %s version=%s" % (tess, tess_ver))
        print("pdftotext: %s version=%s" % (pdftotext, pdftotext_ver))
        r.check("探测返回 rapidocr/pypdfium2 信息结构", isinstance(rapid, dict) and isinstance(pdfium, dict)
                and "available" in rapid and "available" in pdfium)

        # ---- 测试材料 ----
        text_pdf = os.path.join(tmp, "text_only.pdf")
        build_pdf(text_pdf, [
            ("text", "Digital page one with plenty of selectable text characters 2026."),
            ("text", "Digital page two also contains enough embedded characters for layer."),
        ])
        img_w, img_h, img_gray = render_text_pixels("HELLO WORLD", scale=14)
        text_png = os.path.join(tmp, "hello.png")
        write_png_gray(text_png, img_w, img_h, img_gray)
        blank_png = os.path.join(tmp, "blank.png")
        write_png_gray(blank_png, 800, 300, bytes([255]) * (800 * 300))
        lines_png = os.path.join(tmp, "lines.png")
        line_px = bytearray([255]) * (600 * 300)
        for y in (80, 150, 220):
            line_px[y * 600 + 50:y * 600 + 550] = b"\x00" * 500
        write_png_gray(lines_png, 600, 300, bytes(line_px))
        mixed_pdf = os.path.join(tmp, "mixed_text_scanned.pdf")
        build_pdf(mixed_pdf, [
            ("text", "First page has a real embedded text layer with plenty of chars."),
            ("image_gray", img_w, img_h, img_gray),
        ])
        plain_txt = os.path.join(tmp, "plain.txt")
        with open(plain_txt, "w", encoding="utf-8") as f:
            f.write("第一页文本内容\n\f第二页文本内容")
        docx_path = os.path.join(tmp, "sample.docx")
        build_docx(docx_path, ["DOCX paragraph one", "DOCX paragraph two"])

        # ---- CLI 校验 ----
        r.section("CLI 参数校验")
        rc, res_bad, so, se = run_ocr(text_png, tmp, engine="bogus", tag="bad_engine")
        r.check("非法 --engine 返回码 2 且 stderr 明确", rc == 2 and "无效" in se, "rc=%s stderr=%r" % (rc, se[:200]))
        p_help = subprocess.run([sys.executable, os.path.join(SCRIPT_DIR, "ocr_pages.py")],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
        r.check("缺少参数返回码 2", p_help.returncode == 2)

        # ---- PDF 文本层 ----
        r.section("PDF 文本层优先（pdftotext）")
        rc, res_text, so, se = run_ocr(text_pdf, tmp, engine="auto", tag="textpdf")
        r.check("两页文本 PDF 执行成功 rc=0", rc == 0 and isinstance(res_text, dict), "rc=%s stderr=%r" % (rc, se[:200]))
        if isinstance(res_text, dict):
            r.check("文本 PDF JSON 保持旧字段", legacy_schema_ok(res_text))
            r.check("文本 PDF ok=true total_pages=2 engine=pdftotext",
                    res_text.get("ok") is True and res_text.get("total_pages") == 2 and res_text.get("engine") == "pdftotext",
                    "engine=%r total=%r ok=%r" % (res_text.get("engine"), res_text.get("total_pages"), res_text.get("ok")))
            pages = res_text.get("pages") or []
            r.check("文本 PDF 两页均为 pdf_text 且无需 OCR",
                    len(pages) == 2 and all(p.get("method") == "pdf_text" and p.get("needs_ocr") is False for p in pages),
                    pages)
            r.check("文本 PDF 页文本内容正确",
                    len(pages) == 2 and "page one" in pages[0].get("text", "") and "page two" in pages[1].get("text", ""))
            names = engine_names(res_text)
            r.check("文本 PDF engines_used 记录 pdftotext", "pdftotext" in names, names)
            if pdftotext:
                pdt = [e for e in res_text.get("engines_used", []) if e.get("name") == "pdftotext"]
                r.check("engines_used 含 pdftotext version 键", bool(pdt) and "version" in pdt[0], pdt)
        else:
            r.check("文本 PDF JSON 可读取", False)

        # ---- 混合 PDF：auto ----
        r.section("混合 PDF（文本层 + 扫描图像页）--engine auto")
        rc, res_mix, so, se = run_ocr(mixed_pdf, tmp, engine="auto", tag="mixed_auto")
        r.check("混合 PDF auto 执行完成 rc=0", rc == 0 and isinstance(res_mix, dict), "rc=%s stderr=%r" % (rc, se[:200]))
        if isinstance(res_mix, dict):
            r.check("混合 PDF JSON schema 合法", legacy_schema_ok(res_mix))
            pages = res_mix.get("pages") or []
            r.check("混合 PDF 共 2 页，第 1 页仍为 pdf_text",
                    len(pages) == 2 and pages[0].get("method") == "pdf_text" and pages[0].get("needs_ocr") is False
                    and "First page" in pages[0].get("text", ""), pages[:1])
            notes = res_mix.get("notes", "")
            auto_can_ocr = pdfium.get("available") and (rapid.get("available") or bool(tess))
            if auto_can_ocr and len(pages) == 2:
                p2 = pages[1]
                expect_method = "rapidocr" if rapid.get("available") else "pdf_ocr"
                r.check("auto：扫描页 OCR 成功（needs_ocr=false, text 含 HELLO）",
                        p2.get("needs_ocr") is False and "HELLO" in p2.get("text", "").upper(),
                        "text=%r method=%r needs_ocr=%r" % (p2.get("text"), p2.get("method"), p2.get("needs_ocr")))
                r.check("auto：扫描页 method=%s" % expect_method, p2.get("method") == expect_method, p2.get("method"))
                if rapid.get("available"):
                    lines = p2.get("lines")
                    r.check("auto RapidOCR：page.lines 为 [{text,conf}] 且非空",
                            isinstance(lines, list) and len(lines) > 0 and all(isinstance(x, dict) and "text" in x and "conf" in x for x in lines), lines)
                    try:
                        avg = sum(x["conf"] for x in lines) / len(lines)
                        ok_conf = isinstance(p2.get("conf"), (int, float)) and abs(avg - p2["conf"]) < 0.01
                    except Exception:
                        ok_conf = False
                    r.check("auto RapidOCR：page.conf 为平均置信度", ok_conf,
                            "conf=%r lines=%r" % (p2.get("conf"), lines[:2]))
                names = engine_names(res_mix)
                r.check("auto：engines_used 含 pdftotext/pypdfium2/%s" % ("rapidocr" if rapid.get("available") else "tesseract"),
                        all(n in names for n in ["pdftotext", "pypdfium2", "rapidocr" if rapid.get("available") else "tesseract"]), names)
                if not rapid.get("available"):
                    r.check("auto RapidOCR 缺失：notes 明确记录 RapidOCR 不可用/未安装",
                            "RapidOCR" in notes and ("不可用" in notes or "未安装" in notes), notes[:300])
                r.check("auto：top-level engine 反映 OCR 引擎",
                        ("rapidocr" in res_mix.get("engine", "")) if rapid.get("available") else ("tesseract" in res_mix.get("engine", "")),
                        res_mix.get("engine"))
            elif not pdfium.get("available") and len(pages) == 2:
                p2 = pages[1]
                r.check("auto 且缺 pypdfium2：扫描页保持 needs_ocr=true、文本为空",
                        p2.get("needs_ocr") is True and p2.get("text", "") == "" and p2.get("method") == "pdf_text", p2)
                r.check("auto 且缺 pypdfium2：notes 明确 pypdfium2 不可用",
                        "pypdfium2" in notes and ("未安装" in notes or "不可用" in notes), notes[:300])
                r.check("auto 且缺 pypdfium2：engines_used 不含 pypdfium2/OCR", "pypdfium2" not in engine_names(res_mix), engine_names(res_mix))
            elif pdfium.get("available") and not (rapid.get("available") or tess) and len(pages) == 2:
                p2 = pages[1]
                r.check("auto 且无 OCR 引擎：扫描页保持 needs_ocr=true、不伪造文本",
                        p2.get("needs_ocr") is True and p2.get("text", "") == "", p2)
                r.check("auto 且无 OCR 引擎：notes 明确 RapidOCR/tesseract 缺失",
                        ("RapidOCR" in notes and "不可用" in notes) and ("tesseract" in notes), notes[:300])
            else:
                r.check("混合 PDF 分支断言覆盖", False, "unexpected env combination")

        # ---- 混合 PDF：显式 rapidocr / pdfium_rapidocr ----
        r.section("混合 PDF --engine rapidocr / pdfium_rapidocr")
        for eng in ("rapidocr", "pdfium_rapidocr"):
            rc, res, so, se = run_ocr(mixed_pdf, tmp, engine=eng, tag="mixed_" + eng)
            r.check("混合 PDF --engine %s 执行完成 rc=0" % eng, rc == 0 and isinstance(res, dict),
                    "rc=%s stderr=%r" % (rc, se[:200]))
            if not isinstance(res, dict):
                continue
            r.check("%s JSON schema 合法" % eng, legacy_schema_ok(res))
            r.check("%s engine_requested 正确" % eng, res.get("engine_requested") == eng, res.get("engine_requested"))
            pages = res.get("pages") or []
            notes = res.get("notes", "")
            if len(pages) != 2:
                r.check("%s 共 2 页" % eng, False, len(pages))
                continue
            p2 = pages[1]
            if rapid.get("available") and pdfium.get("available"):
                r.check("%s：扫描页 RapidOCR 成功（text 非空含 HELLO, method=rapidocr）" % eng,
                        p2.get("needs_ocr") is False and p2.get("method") == "rapidocr" and "HELLO" in p2.get("text", "").upper(), p2)
                r.check("%s：engines_used 含 pypdfium2 与 rapidocr" % eng,
                        all(n in engine_names(res) for n in ("pdftotext", "pypdfium2", "rapidocr")), engine_names(res))
                if p2.get("method") == "rapidocr":
                    r.check("%s：lines/conf 结构存在" % eng,
                            isinstance(p2.get("lines"), list) and len(p2["lines"]) > 0 and isinstance(p2.get("conf"), (int, float)),
                            {"lines": p2.get("lines"), "conf": p2.get("conf")})
            else:
                r.check("%s 不可用（RapidOCR=%s pypdfium2=%s）：扫描页保持 needs_ocr=true 且 text 为空" % (eng, rapid.get("available"), pdfium.get("available")),
                        p2.get("needs_ocr") is True and p2.get("text", "") == "", p2)
                r.check("%s 不可用：notes 明确原因且不伪造" % eng,
                        "不可用" in notes or "未安装" in notes, notes[:300])
                r.check("%s 不可用：engines_used 不含 rapidocr" % eng, "rapidocr" not in engine_names(res), engine_names(res))

        # ---- 混合 PDF：显式 tesseract ----
        r.section("混合 PDF --engine tesseract")
        rc, res_t, so, se = run_ocr(mixed_pdf, tmp, engine="tesseract", tag="mixed_tesseract")
        r.check("混合 PDF --engine tesseract 执行完成 rc=0", rc == 0 and isinstance(res_t, dict),
                "rc=%s stderr=%r" % (rc, se[:200]))
        if isinstance(res_t, dict):
            r.check("tesseract JSON schema 合法", legacy_schema_ok(res_t))
            pages = res_t.get("pages") or []
            notes = res_t.get("notes", "")
            if len(pages) == 2:
                p2 = pages[1]
                if tess and pdfium.get("available"):
                    r.check("显式 tesseract：扫描页 OCR 成功（method=pdf_ocr, 含 HELLO）",
                            p2.get("needs_ocr") is False and p2.get("method") == "pdf_ocr" and "HELLO" in p2.get("text", "").upper(), p2)
                    r.check("显式 tesseract：engines_used 含 pdftotext/pypdfium2/tesseract 且不含 rapidocr",
                            all(n in engine_names(res_t) for n in ("pdftotext", "pypdfium2", "tesseract"))
                            and "rapidocr" not in engine_names(res_t), engine_names(res_t))
                else:
                    r.check("显式 tesseract 缺依赖：保持 needs_ocr=true 且 notes 明确",
                            p2.get("needs_ocr") is True and p2.get("text", "") == "" and ("tesseract" in notes or "pypdfium2" in notes),
                            {"p2": p2, "notes": notes[:300]})
            else:
                r.check("tesseract 混合 PDF 共 2 页", False, len(pages))

        # ---- PNG 图片 OCR ----
        r.section("PNG 图片 OCR（auto / rapidocr / pdfium_rapidocr / tesseract）")
        rc, res_img, so, se = run_ocr(text_png, tmp, engine="auto", tag="img_auto")
        r.check("PNG auto 执行完成 rc=0", rc == 0 and isinstance(res_img, dict), "rc=%s stderr=%r" % (rc, se[:200]))
        if isinstance(res_img, dict):
            r.check("PNG auto JSON schema 合法", legacy_schema_ok(res_img) and res_img.get("total_pages") == 1)
            pg = (res_img.get("pages") or [{}])[0]
            notes = res_img.get("notes", "")
            if rapid.get("available"):
                r.check("PNG auto（RapidOCR 已安装）：method=rapidocr 且真实文本含 HELLO",
                        pg.get("method") == "rapidocr" and "HELLO" in pg.get("text", "").upper()
                        and pg.get("needs_vision") is False and pg.get("needs_ocr") is False, pg)
                r.check("PNG auto RapidOCR：lines/conf 结构正确",
                        isinstance(pg.get("lines"), list) and len(pg["lines"]) > 0
                        and all("text" in x and "conf" in x for x in pg["lines"])
                        and isinstance(pg.get("conf"), (int, float)), pg)
                r.check("PNG auto RapidOCR：engines_used 记录 rapidocr",
                        "rapidocr" in engine_names(res_img) and res_img.get("engine") == "rapidocr", engine_names(res_img))
            elif tess:
                r.check("PNG auto（RapidOCR 未安装 -> tesseract 回退）：method=image_ocr 且真实文本含 HELLO",
                        pg.get("method") == "image_ocr" and "HELLO" in pg.get("text", "").upper()
                        and pg.get("needs_vision") is False and pg.get("needs_ocr") is False, pg)
                r.check("PNG auto 回退：engines_used 记录 tesseract 且不含 rapidocr",
                        "tesseract" in engine_names(res_img) and "rapidocr" not in engine_names(res_img)
                        and res_img.get("engine") == "tesseract", engine_names(res_img))
                r.check("PNG auto 回退：notes 明确 RapidOCR 不可用/未安装",
                        "RapidOCR" in notes and ("不可用" in notes or "未安装" in notes), notes[:300])
            else:
                r.check("PNG auto（无 OCR 引擎）：needs_vision=true, text 为空",
                        pg.get("needs_vision") is True and pg.get("text", "") == "", pg)
                r.check("PNG auto（无 OCR 引擎）：notes 明确原因",
                        ("RapidOCR" in notes or "tesseract" in notes) and "不伪造" in notes, notes[:300])

        # 显式 rapidocr / pdfium_rapidocr
        for eng in ("rapidocr", "pdfium_rapidocr"):
            rc, res, so, se = run_ocr(text_png, tmp, engine=eng, tag="img_" + eng)
            r.check("PNG --engine %s 执行完成 rc=0" % eng, rc == 0 and isinstance(res, dict),
                    "rc=%s stderr=%r" % (rc, se[:200]))
            if not isinstance(res, dict):
                continue
            r.check("PNG %s JSON schema 合法" % eng, legacy_schema_ok(res))
            pg = (res.get("pages") or [{}])[0]
            notes = res.get("notes", "")
            if rapid.get("available"):
                r.check("PNG %s：RapidOCR 真实识别成功" % eng,
                        pg.get("method") == "rapidocr" and "HELLO" in pg.get("text", "").upper()
                        and isinstance(pg.get("lines"), list) and len(pg["lines"]) > 0
                        and isinstance(pg.get("conf"), (int, float)), pg)
                r.check("PNG %s：engines_used 含 rapidocr" % eng, "rapidocr" in engine_names(res), engine_names(res))
            else:
                r.check("PNG %s（RapidOCR 未安装）：needs_vision=true, text 空, 不回退 tesseract" % eng,
                        pg.get("needs_vision") is True and pg.get("text", "") == ""
                        and pg.get("method") == "image_vision", pg)
                r.check("PNG %s（RapidOCR 未安装）：notes 明确请求引擎不可用" % eng,
                        "RapidOCR" in notes and "不可用" in notes, notes[:300])
                r.check("PNG %s（RapidOCR 未安装）：engines_used 为空" % eng,
                        engine_names(res) == [] and res.get("engine") == "none", engine_names(res))

        # 显式 tesseract
        rc, res_it, so, se = run_ocr(text_png, tmp, engine="tesseract", tag="img_tesseract")
        r.check("PNG --engine tesseract 执行完成 rc=0", rc == 0 and isinstance(res_it, dict),
                "rc=%s stderr=%r" % (rc, se[:200]))
        if isinstance(res_it, dict):
            pg = (res_it.get("pages") or [{}])[0]
            notes = res_it.get("notes", "")
            if tess:
                r.check("PNG tesseract：真实识别成功（method=image_ocr, 含 HELLO）",
                        pg.get("method") == "image_ocr" and "HELLO" in pg.get("text", "").upper()
                        and pg.get("needs_vision") is False, pg)
                r.check("PNG tesseract：engines_used 含 tesseract 且不含 rapidocr",
                        "tesseract" in engine_names(res_it) and "rapidocr" not in engine_names(res_it), engine_names(res_it))
            else:
                r.check("PNG tesseract 未安装：needs_vision=true, notes 明确",
                        pg.get("needs_vision") is True and pg.get("text", "") == "" and "tesseract" in notes, {"pg": pg, "notes": notes[:200]})

        # ---- 空白/线条 PNG 不崩溃 ----
        r.section("空白/线条 PNG 不崩溃且不伪造文本")
        rc, res_blank, so, se = run_ocr(blank_png, tmp, engine="auto", tag="blank_auto")
        r.check("空白 PNG 执行完成 rc=0 且 schema 合法",
                rc == 0 and isinstance(res_blank, dict) and legacy_schema_ok(res_blank), "rc=%s stderr=%r" % (rc, se[:200]))
        if isinstance(res_blank, dict):
            pg = (res_blank.get("pages") or [{}])[0]
            if rapid.get("available") or tess:
                r.check("空白 PNG：无文本 -> needs_vision=true 且 text 为空（不伪造）",
                        pg.get("needs_vision") is True and pg.get("text", "") == "", pg)
                r.check("空白 PNG：notes 说明未识别出有效文本",
                        ("未识别" in res_blank.get("notes", "")) or ("未成功" in res_blank.get("notes", "")), res_blank.get("notes", "")[:300])
            else:
                r.check("空白 PNG（无引擎）：needs_vision=true 且 text 为空",
                        pg.get("needs_vision") is True and pg.get("text", "") == "", pg)
        rc, res_lines, so, se = run_ocr(lines_png, tmp, engine="auto", tag="lines_auto")
        r.check("线条 PNG 执行完成 rc=0 且 schema 合法（不崩溃）",
                rc == 0 and isinstance(res_lines, dict) and legacy_schema_ok(res_lines), "rc=%s stderr=%r" % (rc, se[:200]))
        if isinstance(res_lines, dict):
            pg = (res_lines.get("pages") or [{}])[0]
            r.check("线条 PNG 页面结构完整", isinstance(pg.get("text"), str) and isinstance(pg.get("needs_vision"), bool), pg)

        # ---- 引擎适配层直接测试 ----
        r.section("引擎适配层直接调用（不伪造）")
        rr = oe.rapidocr_recognize_path(text_png)
        if rapid.get("available"):
            r.check("直接调用 RapidOCR：ok=true 且真实文本非空",
                    rr.get("ok") is True and "HELLO" in rr.get("text", "").upper()
                    and isinstance(rr.get("lines"), list) and len(rr["lines"]) > 0, rr)
            r.check("直接调用 RapidOCR：lines 含 conf 且平均 conf 一致",
                    all("conf" in x for x in rr.get("lines", []))
                    and isinstance(rr.get("conf"), (int, float)), rr)
        else:
            r.check("RapidOCR 未安装：直接调用返回 ok=false, text='' 且 error 明确",
                    rr.get("ok") is False and rr.get("text", "") == "" and rr.get("lines") == []
                    and ("RapidOCR" in rr.get("error", "")) and ("未安装" in rr.get("error", "") or "不可用" in rr.get("error", "")), rr)
        if not tess:
            tr0 = oe.tesseract_ocr_path(None, text_png)
            r.check("tesseract 未找到：适配层返回 ok=false 且 error 明确",
                    tr0.get("ok") is False and tr0.get("text", "") == "" and "tesseract" in tr0.get("error", ""), tr0)

        # RapidOCR 新旧 API 输出解析单元测试（不依赖引擎是否安装，纯数据解析）
        class _NewRapidOut:
            txts = (" 第一行 ", "第二行", "")
            scores = (0.91, 0.83, 0.5)

        new_lines = oe._rapid_lines_from_output(_NewRapidOut())
        r.check("RapidOCR 新 API 输出(txts/scores 属性)解析为 lines[{text,conf}]",
                new_lines == [{"text": "第一行", "conf": 0.91}, {"text": "第二行", "conf": 0.83}], new_lines)
        box = [[[0, 0], [10, 0], [10, 10], [0, 10]]]
        old_out = ([[box[0], "HELLO", 0.95], [box[0], "WORLD", 0.75]], [0.12, 0.08])
        old_lines = oe._rapid_lines_from_output(old_out)
        r.check("RapidOCR 旧 API 输出(tuple(result, elapse))解析正确",
                old_lines == [{"text": "HELLO", "conf": 0.95}, {"text": "WORLD", "conf": 0.75}], old_lines)
        r.check("RapidOCR 空输出解析为空列表（不伪造）",
                oe._rapid_lines_from_output((None, [])) == [] and oe._rapid_lines_from_output(None) == [])

        # pypdfium2 渲染 300dpi 验证
        if pdfium.get("available"):
            rdir = os.path.join(tmp, "pdfium_render")
            try:
                rendered = oe.render_pdf_pages(text_pdf, [0], rdir, dpi=300)
                info = rendered.get(0) or {}
                rpath = info.get("path")
                png_ok = False
                dims = None
                if rpath and os.path.isfile(rpath):
                    with open(rpath, "rb") as f:
                        head = f.read(24)
                    if head.startswith(b"\x89PNG\r\n\x1a\n"):
                        dims = struct.unpack(">II", head[16:24])
                        png_ok = True
                r.check("pypdfium2 渲染 PDF 页为有效 PNG", png_ok and os.path.getsize(rpath) > 1000, info)
                r.check("pypdfium2 渲染尺寸接近 300dpi（612x792pt -> ~2550x3300px）",
                        dims is not None and abs(dims[0] - 2550) <= 3 and abs(dims[1] - 3300) <= 3, dims)
                r.check("pypdfium2 渲染宽高元数据与 PNG 一致",
                        dims is not None and info.get("width") == dims[0] and info.get("height") == dims[1], (info, dims))
            except Exception as e:
                r.check("pypdfium2 渲染 PDF 页", False, "异常：%s" % e)
        else:
            try:
                oe.render_pdf_pages(text_pdf, [0], os.path.join(tmp, "pdfium_render"))
                r.check("pypdfium2 未安装时渲染应抛错", False)
            except RuntimeError as e:
                r.check("pypdfium2 未安装：render_pdf_pages 明确抛错", "pypdfium2" in str(e) and ("未安装" in str(e) or "不可用" in str(e)), str(e))

        # ---- DOCX / plain 向后兼容与旧位置参数 ----
        r.section("DOCX / plain 向后兼容与旧 CLI 位置参数")
        rc, res_plain, so, se = run_ocr(plain_txt, tmp, positional=True, tag="plain_positional")
        r.check("旧式位置参数 <in> <out> 仍可用",
                rc == 0 and isinstance(res_plain, dict) and res_plain.get("ok") is True
                and res_plain.get("engine") == "plain" and res_plain.get("total_pages") == 2, "rc=%s stderr=%r" % (rc, se[:200]))
        if isinstance(res_plain, dict):
            r.check("plain engines_used 含 plain", engine_names(res_plain) == ["plain"], engine_names(res_plain))
            r.check("plain 两页文本保持正确",
                    [p.get("text") for p in res_plain.get("pages", [])] == ["第一页文本内容", "第二页文本内容"], res_plain.get("pages"))
        rc, res_docx, so, se = run_ocr(docx_path, tmp, engine="auto", tag="docx")
        r.check("DOCX 解析成功且 schema 合法",
                rc == 0 and isinstance(res_docx, dict) and legacy_schema_ok(res_docx)
                and res_docx.get("ok") is True and res_docx.get("engine") == "docx", "rc=%s stderr=%r" % (rc, se[:200]))
        if isinstance(res_docx, dict):
            r.check("DOCX 文本/引擎记录正确",
                    "DOCX paragraph one" in (res_docx.get("pages") or [{}])[0].get("text", "")
                    and "docx" in engine_names(res_docx), res_docx)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return r.finish()


if __name__ == "__main__":
    sys.exit(main())
