#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""闻简文件解析器：仅用 Python 标准库读取文件并输出 JSON。
用法: python ingest_parse.py <文件路径>
输出: {"ok":bool,"kind":"...","mime":"...","text":"...","meta":{...},"error":"..."}
不执行上传文件，只做解析读取。
"""
import sys
import os
import io
import re
import json
import shutil
import zipfile
import subprocess
import xml.etree.ElementTree as ET
from html.parser import HTMLParser
import csv

MAX_TEXT = 200 * 1024          # 文本 UTF-8 字节上限 200KB
MAX_ARCHIVE_LIST = 200
MAX_ZIP_MEMBER = 64 * 1024 * 1024     # 单成员解压上限 64MB
MAX_ZIP_TOTAL = 256 * 1024 * 1024     # 总解压上限 256MB
MAX_ZIP_RATIO = 100                   # 单成员压缩比上限 100 倍
NO_WINDOW = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0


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


def truncate_utf8(s, limit=MAX_TEXT):
    if not s:
        return ""
    b = s.encode("utf-8", "replace")
    if len(b) <= limit:
        return s
    b = b[:limit]
    while b:
        try:
            return b.decode("utf-8")
        except UnicodeDecodeError:
            b = b[:-1]
    return ""


def clean_text(s):
    if not s:
        return ""
    s = s.replace("\x00", "")
    s = re.sub(r"[\x01-\x08\x0b\x0c\x0e-\x1f\x7f]", " ", s)
    return s


def read_text_file(path):
    with open(path, "rb") as f:
        raw = f.read()
    for enc in ("utf-8-sig", "utf-8", "gb18030"):
        try:
            return raw.decode(enc), enc
        except UnicodeDecodeError:
            pass
    return raw.decode("utf-8", "replace"), "utf-8(replace)"


class HtmlText(HTMLParser):
    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.parts = []
        self.title_parts = []
        self.skip = 0
        self.in_title = False

    def handle_starttag(self, tag, attrs):
        tag = tag.lower()
        if tag in ("script", "style", "noscript"):
            self.skip += 1
        elif tag == "title":
            self.in_title = True
        elif tag in ("p", "div", "br", "li", "tr", "h1", "h2", "h3", "h4", "h5", "h6"):
            self.parts.append("\n")

    def handle_endtag(self, tag):
        tag = tag.lower()
        if tag in ("script", "style", "noscript") and self.skip > 0:
            self.skip -= 1
        elif tag == "title":
            self.in_title = False
        elif tag in ("p", "div", "li", "tr"):
            self.parts.append("\n")

    def handle_data(self, data):
        if self.skip:
            return
        if self.in_title:
            self.title_parts.append(data)
        self.parts.append(data)


def local_tag(el):
    t = el.tag
    if isinstance(t, str) and "}" in t:
        return t.rsplit("}", 1)[1]
    return t if isinstance(t, str) else ""


def xml_collect_paragraphs(data):
    root = ET.fromstring(data)
    paras = []
    for p in root.iter():
        if local_tag(p) != "p":
            continue
        buf = []
        for e in p.iter():
            lt = local_tag(e)
            if lt == "t" and e.text:
                buf.append(e.text)
            elif lt == "tab":
                buf.append("\t")
            elif lt in ("br", "cr"):
                buf.append("\n")
        if buf:
            paras.append("".join(buf))
    return "\n".join(paras)


def xml_collect_texts(data, tags=("t",)):
    root = ET.fromstring(data)
    out = []
    for e in root.iter():
        if local_tag(e) in tags and e.text:
            out.append(e.text)
    return out


def parse_docx(path):
    with zipfile.ZipFile(path) as z:
        check_zip_safety(z)
        names = z.namelist()
        if "word/document.xml" not in names:
            return None, {"entries": len(names)}, "DOCX 缺少 word/document.xml"
        data = safe_read(z, "word/document.xml")
    text = xml_collect_paragraphs(data)
    return text, {"paragraphs": text.count("\n") + 1 if text else 0}, ""


def parse_pptx(path):
    with zipfile.ZipFile(path) as z:
        check_zip_safety(z)
        slides = []
        for n in z.namelist():
            m = re.match(r"ppt/slides/slide(\d+)\.xml$", n)
            if m:
                slides.append((int(m.group(1)), n))
        slides.sort()
        texts = []
        for _, n in slides:
            parts = xml_collect_texts(safe_read(z, n))
            if parts:
                texts.append("\n".join(parts))
    return "\n\n".join(texts), {"slides": len(slides)}, ""


def parse_xlsx(path):
    with zipfile.ZipFile(path) as z:
        check_zip_safety(z)
        names = z.namelist()
        shared = []
        if "xl/sharedStrings.xml" in names:
            shared = xml_collect_texts(safe_read(z, "xl/sharedStrings.xml"))
        sheets = 0
        if "xl/workbook.xml" in names:
            try:
                root = ET.fromstring(safe_read(z, "xl/workbook.xml"))
                sheets = sum(1 for e in root.iter() if local_tag(e) == "sheet")
            except Exception:
                sheets = 0
    text = "\n".join(shared)
    return text, {"sheets": sheets, "shared_strings": len(shared)}, ""


def parse_pdf(path):
    exe = shutil.which("pdftotext")
    if not exe:
        return None, {}, "未找到 pdftotext（PATH 中不可用），无法解析 PDF 文本"
    try:
        p = subprocess.run([exe, "-layout", path, "-"],
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=180,
                           creationflags=NO_WINDOW)
    except Exception as e:
        return None, {}, "pdftotext 调用失败：%s" % e
    if p.returncode != 0:
        err = p.stderr.decode("utf-8", "replace").strip()
        return None, {}, "pdftotext 解析失败：%s" % (err or ("退出码 %d" % p.returncode))
    text = p.stdout.decode("utf-8", "replace")
    pages = text.count("\f")
    if pages == 0 and text.strip():
        pages = 1
    return text, {"pages": pages}, ""


def parse_html(path):
    raw, enc = read_text_file(path)
    hp = HtmlText()
    try:
        hp.feed(raw)
        hp.close()
    except Exception:
        pass
    text = "".join(hp.parts)
    text = re.sub(r"[ \t]+\n", "\n", text)
    text = re.sub(r"\n{3,}", "\n\n", text).strip()
    meta = {"encoding": enc}
    title = "".join(hp.title_parts).strip()
    if title:
        meta["title"] = title[:200]
    return text, meta, ""


def parse_csv(path):
    raw, enc = read_text_file(path)
    rows = 0
    cols = 0
    try:
        reader = csv.reader(io.StringIO(raw))
        for row in reader:
            if rows == 0:
                cols = len(row)
            rows += 1
            if rows >= 200000:
                break
    except Exception:
        pass
    return raw, {"rows": rows, "cols": cols, "encoding": enc}, ""


def parse_json(path):
    raw, enc = read_text_file(path)
    meta = {"encoding": enc}
    try:
        v = json.loads(raw)
        meta["top_type"] = type(v).__name__
        if isinstance(v, (dict, list)):
            meta["items"] = len(v)
    except Exception as e:
        meta["invalid"] = str(e)[:200]
    return raw, meta, ""


def parse_image(path, ext):
    mimes = {
        "png": "image/png", "jpg": "image/jpeg", "jpeg": "image/jpeg",
        "gif": "image/gif", "bmp": "image/bmp", "webp": "image/webp",
        "tif": "image/tiff", "tiff": "image/tiff",
    }
    mime = mimes.get(ext)
    if not mime:
        _, mime = sniff(path)
        if not mime:
            mime = "image/" + (ext or "octet-stream")
    meta = {"ocr": False}
    text = ""
    exe = shutil.which("tesseract")
    if exe:
        attempts = [
            [exe, path, "stdout", "-l", "chi_sim+eng"],
            [exe, path, "stdout"],
        ]
        for cmd in attempts:
            try:
                p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   timeout=180, creationflags=NO_WINDOW)
            except Exception:
                continue
            if p.returncode == 0:
                t = p.stdout.decode("utf-8", "replace").strip()
                if t:
                    text = t
                    meta["ocr"] = True
                    break
            else:
                meta["ocr_error"] = p.stderr.decode("utf-8", "replace")[:200]
    return mime, text, meta


def parse_wav_meta(path):
    meta = {}
    try:
        import wave
        with wave.open(path, "rb") as w:
            rate = w.getframerate()
            frames = w.getnframes()
            if rate > 0:
                meta["duration"] = round(frames / float(rate), 2)
            meta["channels"] = w.getnchannels()
            meta["sample_rate"] = rate
    except Exception:
        pass
    return meta


ARCHIVE_MAGIC = {
    "zip": b"PK\x03\x04", "rar": b"Rar!", "7z": b"7z\xbc\xaf\x27\x1c",
    "gz": b"\x1f\x8b", "bz2": b"BZh", "xz": b"\xfd7zXZ",
}


def detect_zip_office(path):
    try:
        with zipfile.ZipFile(path) as z:
            check_zip_safety(z)
            names = z.namelist()
        if any(n.startswith("word/") for n in names):
            return "docx"
        if any(n.startswith("ppt/") for n in names):
            return "pptx"
        if any(n.startswith("xl/") for n in names):
            return "xlsx"
    except Exception:
        pass
    return None


def parse_archive(path, ext):
    meta = {"format": ext or "unknown"}
    if zipfile.is_zipfile(path):
        try:
            with zipfile.ZipFile(path) as z:
                check_zip_safety(z)
                names = z.namelist()
            meta["entries"] = len(names)
            meta["files"] = [n[:300] for n in names[:MAX_ARCHIVE_LIST]]
            text = "\n".join(names)
            return "application/zip", text, meta, ""
        except Exception as e:
            return "application/zip", "", meta, "ZIP 读取失败：%s" % e
    # 非 zip 结构只返回元数据
    return "application/octet-stream", "", meta, "仅支持 zip 结构内容解析"


def sniff(path):
    try:
        with open(path, "rb") as f:
            head = f.read(64)
    except Exception:
        return None, ""
    if head.startswith(b"%PDF"):
        return "pdf", "application/pdf"
    if head.startswith(b"PK\x03\x04"):
        return "archive", "application/zip"
    if head.startswith(b"\x89PNG\r\n\x1a\n"):
        return "image", "image/png"
    if head.startswith(b"\xff\xd8\xff"):
        return "image", "image/jpeg"
    if head.startswith(b"GIF8"):
        return "image", "image/gif"
    if head.startswith(b"BM"):
        return "image", "image/bmp"
    if head[:4] == b"RIFF" and head[8:12] == b"WAVE":
        return "audio", "audio/wav"
    if head[:4] in (b"II*\x00", b"MM\x00*"):
        return "image", "image/tiff"
    if head[:3] == b"ID3" or head[:2] == b"\xff\xfb" or head[:2] == b"\xff\xf3":
        return "audio", "audio/mpeg"
    if head[:4] == b"OggS":
        return "audio", "audio/ogg"
    if head[:4] == b"fLaC":
        return "audio", "audio/flac"
    if len(head) >= 12 and head[4:8] == b"ftyp":
        return "video", "video/mp4"
    if head[:4] == b"RIFF" and head[8:12] == b"AVI ":
        return "video", "video/x-msvideo"
    return None, ""


MIME_BY_EXT = {
    "pdf": "application/pdf",
    "docx": "application/vnd.openxmlformats-officedocument.wordprocessingml.document",
    "pptx": "application/vnd.openxmlformats-officedocument.presentationml.presentation",
    "xlsx": "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet",
    "txt": "text/plain", "log": "text/plain",
    "md": "text/markdown", "markdown": "text/markdown",
    "html": "text/html", "htm": "text/html",
    "csv": "text/csv", "json": "application/json",
    "mp3": "audio/mpeg", "wav": "audio/wav", "m4a": "audio/mp4",
    "aac": "audio/aac", "flac": "audio/flac", "ogg": "audio/ogg",
    "mp4": "video/mp4", "mov": "video/quicktime", "avi": "video/x-msvideo",
    "mkv": "video/x-matroska", "webm": "video/webm",
    "zip": "application/zip", "rar": "application/vnd.rar",
    "7z": "application/x-7z-compressed", "gz": "application/gzip",
    "tar": "application/x-tar",
}


def kind_for_ext(ext):
    if ext in ("txt", "log"):
        return "text"
    if ext in ("md", "markdown"):
        return "markdown"
    if ext in ("html", "htm"):
        return "html"
    if ext == "csv":
        return "csv"
    if ext == "json":
        return "json"
    if ext == "pdf":
        return "pdf"
    if ext == "docx":
        return "docx"
    if ext == "pptx":
        return "pptx"
    if ext == "xlsx":
        return "xlsx"
    if ext in ("png", "jpg", "jpeg", "gif", "bmp", "webp", "tif", "tiff"):
        return "image"
    if ext in ("mp3", "wav", "m4a", "aac", "flac", "ogg"):
        return "audio"
    if ext in ("mp4", "mov", "avi", "mkv", "webm"):
        return "video"
    if ext in ("zip", "rar", "7z", "gz", "tar", "bz2", "xz"):
        return "archive"
    if ext in ("ply", "glb", "gltf", "obj", "fbx", "stl"):
        return "model"
    return None


def result(ok, kind, mime, text="", meta=None, error=""):
    text = truncate_utf8(clean_text(text))
    if meta is None:
        meta = {}
    if not isinstance(meta, dict):
        meta = {"value": meta}
    meta.setdefault("size_bytes", None)
    return {
        "ok": bool(ok),
        "kind": kind or "other",
        "mime": mime or "application/octet-stream",
        "text": text,
        "meta": meta,
        "error": error or "",
    }


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass

    if len(sys.argv) < 2:
        print(json.dumps(result(False, "other", "application/octet-stream",
                                error="缺少文件路径参数"), ensure_ascii=False))
        return 0

    path = sys.argv[1]
    if not os.path.isfile(path):
        print(json.dumps(result(False, "other", "application/octet-stream",
                                error="文件不存在：%s" % path), ensure_ascii=False))
        return 0

    try:
        size = os.path.getsize(path)
    except Exception:
        size = 0
    ext = os.path.splitext(path)[1].lower().lstrip(".")
    if ext in ("doc", "xls", "ppt"):
        return print_json(result(False, "other", "application/octet-stream", "",
                                 {"size_bytes": size, "legacy_office": ext},
                                 "不支持旧版 Office（%s），请另存为 docx/pptx/xlsx" % ext))

    kind = kind_for_ext(ext)
    mime = MIME_BY_EXT.get(ext, "")

    sniff_kind, sniff_mime = sniff(path)
    if sniff_kind and (kind is None or (sniff_kind != kind and sniff_kind in ("pdf", "image", "audio", "video"))):
        kind = sniff_kind
        mime = sniff_mime or mime

    if kind is None:
        # 无扩展名：按魔数，其次按可打印文本
        if sniff_kind:
            kind = sniff_kind
            mime = sniff_mime
        else:
            try:
                with open(path, "rb") as f:
                    sample = f.read(4096)
                if sample and b"\x00" not in sample:
                    kind = "text"
                    mime = "text/plain"
                else:
                    kind = "other"
            except Exception:
                kind = "other"
        if kind == "archive":
            office = detect_zip_office(path)
            if office:
                kind = office
                mime = MIME_BY_EXT.get(office, "application/zip")
    if not mime:
        mime = MIME_BY_EXT.get(kind, "application/octet-stream")

    meta = {"size_bytes": size}
    text = ""
    err = ""

    try:
        if kind == "docx":
            text, m, err = parse_docx(path)
            meta.update(m)
        elif kind == "pptx":
            text, m, err = parse_pptx(path)
            meta.update(m)
        elif kind == "xlsx":
            text, m, err = parse_xlsx(path)
            meta.update(m)
        elif kind == "pdf":
            text, m, err = parse_pdf(path)
            meta.update(m)
        elif kind == "html":
            text, m, err = parse_html(path)
            meta.update(m)
        elif kind == "markdown" or kind == "text":
            text, enc = read_text_file(path)
            meta["encoding"] = enc
        elif kind == "csv":
            text, m, err = parse_csv(path)
            meta.update(m)
        elif kind == "json":
            text, m, err = parse_json(path)
            meta.update(m)
        elif kind == "image":
            mime, text, m = parse_image(path, ext)
            meta.update(m)
        elif kind == "audio":
            meta.update(parse_wav_meta(path))
        elif kind == "video":
            pass
        elif kind == "model":
            mime = "application/octet-stream"
            meta["model_format"] = ext
            if ext == "ply":
                try:
                    with open(path, "rb") as mf:
                        head = mf.read(2048).decode("latin1", "ignore")
                    meta["ply_header"] = head.split("end_header")[0][:1200]
                    import re as _re
                    mm = _re.search(r"element vertex\s+(\d+)", head)
                    if mm:
                        meta["vertices"] = int(mm.group(1))
                except Exception:
                    pass
            text = "三维模型/3DGS 点云文件（本地扫描资产）"
        elif kind == "archive":
            mime, text, m, err = parse_archive(path, ext)
            meta.update(m)
        else:
            err = "不支持的文件类型"
    except ZipBombError as e:
        err = "ZIP 安全校验失败：%s" % e
    except zipfile.BadZipFile:
        err = "文件不是有效的 Office/ZIP 包"
    except ET.ParseError as e:
        err = "XML 解析失败：%s" % e
    except Exception as e:
        err = "解析异常：%s" % e

    ok = err == ""
    if text is None:
        text = ""
    return print_json(result(ok, kind, mime, text, meta, err))


def print_json(obj):
    print(json.dumps(obj, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as e:
        try:
            sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        except Exception:
            pass
        print(json.dumps(result(False, "other", "application/octet-stream",
                                error="脚本异常：%s" % e), ensure_ascii=False))
        sys.exit(0)
