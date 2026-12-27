#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""host_ocr.py - 宿主屏幕截图本地 OCR 辅助脚本（供 xz_host.c HVisionInsight 调用）

用法: python scripts/host_ocr.py <image.png>
输出一个 JSON 对象: {ok, engine, version, text, lines:[{text,conf}], confidence, error}
优先 RapidOCR，其次 tesseract CLI；都不可用返回 ok=false 与原因，不伪造识别结果。
"""
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))


def emit(out):
    sys.stdout.write(json.dumps(out, ensure_ascii=False))
    sys.stdout.flush()


def main():
    out = {"ok": False, "engine": "", "version": "", "text": "", "lines": [],
           "confidence": None, "error": ""}
    if len(sys.argv) < 2:
        out["error"] = "缺少图片路径参数"
        emit(out)
        return
    path = sys.argv[1]
    if not os.path.isfile(path):
        out["error"] = "图片文件不存在"
        emit(out)
        return
    try:
        import ocr_engines
    except Exception as e:  # pragma: no cover
        out["error"] = "无法加载 ocr_engines.py: %s" % e
        emit(out)
        return
    errs = []
    try:
        r = ocr_engines.rapidocr_recognize_path(path)
        if r.get("ok"):
            lines = []
            for ln in r.get("lines", []):
                txt = (ln.get("text") or "").strip()
                if not txt:
                    continue
                lines.append({"text": txt, "conf": ln.get("conf")})
            info = ocr_engines.rapidocr_engine_info(True)
            out.update({
                "ok": True, "engine": "rapidocr", "version": info.get("version") or "",
                "text": "\n".join(l["text"] for l in lines), "lines": lines,
                "confidence": r.get("conf"), "error": "",
            })
            emit(out)
            return
        errs.append(r.get("error") or "RapidOCR 不可用")
    except Exception as e:
        errs.append("RapidOCR 异常: %s" % e)
    try:
        exe = ocr_engines.find_tesseract()
        if exe:
            t = ocr_engines.tesseract_ocr_path(exe, path, timeout=30)
            if t.get("ok"):
                txt = t.get("text") or ""
                lines = [{"text": ln.strip(), "conf": None} for ln in txt.splitlines() if ln.strip()]
                out.update({
                    "ok": True, "engine": "tesseract", "version": ocr_engines.tesseract_version(exe) or "",
                    "text": txt, "lines": lines, "confidence": None, "error": "",
                })
                emit(out)
                return
            errs.append(t.get("error") or "tesseract 失败")
        else:
            errs.append("未找到 tesseract")
    except Exception as e:
        errs.append("tesseract 异常: %s" % e)
    out["error"] = "；".join([x for x in errs if x])
    emit(out)


if __name__ == "__main__":
    main()
