# -*- coding: utf-8 -*-
"""APK 解析插件（标准库实现，不反编译、不验签）。

统一协议:
  python apk_parser.py --job <job.json> --out <out.ndjson>
NDJSON 行 record 类型: meta / entity / link / summary / error
"""
import io
import json
import os
import re
import struct
import sys
import zipfile

# ---- 归档安全上限（与 scripts/ingest_parse.py 保持同一策略） ----
MAX_ZIP_ENTRIES = 4096
MAX_ZIP_MEMBER = 64 * 1024 * 1024      # 单成员解压上限 64MB
MAX_ZIP_TOTAL = 256 * 1024 * 1024      # 总解压上限 256MB
MAX_ZIP_RATIO = 100                    # 单成员压缩比上限 100 倍


class ArchiveLimitError(Exception):
    def __init__(self, code, message):
        Exception.__init__(self, message)
        self.code = code


def check_zip_limits(zf):
    """单成员大小/总量/压缩比/条目数上限检查；超限抛 ArchiveLimitError(E_LIMIT)。"""
    infos = zf.infolist()
    if len(infos) > MAX_ZIP_ENTRIES:
        raise ArchiveLimitError("E_LIMIT", "ZIP 条目数超过上限 %d" % MAX_ZIP_ENTRIES)
    total = 0
    for info in infos:
        if info.is_dir():
            continue
        fs = info.file_size or 0
        cs = info.compress_size or 0
        if fs < 0 or fs > MAX_ZIP_MEMBER:
            raise ArchiveLimitError("E_LIMIT", "ZIP 成员 %s 超过 64MB 上限" % info.filename[:120])
        total += fs
        if total > MAX_ZIP_TOTAL:
            raise ArchiveLimitError("E_LIMIT", "ZIP 解压总量超过 256MB 上限")
        if cs <= 0:
            if fs > 0:
                raise ArchiveLimitError("E_LIMIT", "ZIP 成员压缩数据异常（疑似压缩炸弹）")
        elif fs / float(cs) > MAX_ZIP_RATIO:
            raise ArchiveLimitError("E_LIMIT", "ZIP 成员 %s 压缩比超过 %d 倍上限" % (info.filename[:120], MAX_ZIP_RATIO))


def safe_read_member(zf, info, limit=MAX_ZIP_MEMBER):
    """按上限读取单个 ZIP 成员，超出抛 ArchiveLimitError(E_LIMIT)。"""
    name = info.filename if hasattr(info, "filename") else str(info)
    if isinstance(info, str):
        info = zf.getinfo(info)
    if (info.file_size or 0) > limit:
        raise ArchiveLimitError("E_LIMIT", "ZIP 成员 %s 超过上限" % name[:120])
    out = bytearray()
    with zf.open(info, "r") as fp:
        while True:
            chunk = fp.read(1024 * 1024)
            if not chunk:
                break
            out.extend(chunk)
            if len(out) > limit:
                raise ArchiveLimitError("E_LIMIT", "ZIP 成员 %s 实际解压超过上限" % name[:120])
    return bytes(out)
import hashlib

PLUGIN_ID = "apk"
PLUGIN_VERSION = "1.0.0"


def now_job():
    return {}


class Ctx(object):
    def __init__(self, job, out_path):
        self.job = job
        self.case_id = job.get("case_id", "")
        self.source_file = job.get("source_file") or os.path.basename(job.get("input_path", ""))
        self.source_sha256 = job.get("input_sha256", "")
        self.job_id = job.get("job_id", "")
        self.input_sha256 = job.get("input_sha256", "")
        limits = job.get("limits") or {}
        self.max_entities = int(limits.get("max_entities") or 100000)
        if self.max_entities <= 0:
            self.max_entities = 100000
        self.out = open(out_path, "w", encoding="utf-8", newline="\n")
        self.entity_count = 0
        self.link_count = 0
        self.counts = {}
        self.partial = False
        self.truncated = False
        self.notes = []
        self._ids = set()

    def close(self):
        try:
            self.out.close()
        except Exception:
            pass

    def _write(self, obj):
        self.out.write(json.dumps(obj, ensure_ascii=False, separators=(",", ":")) + "\n")

    def meta(self, fmt, extra=None):
        o = {
            "record": "meta",
            "plugin_id": PLUGIN_ID,
            "plugin_version": PLUGIN_VERSION,
            "job_id": self.job_id,
            "input_sha256": self.input_sha256,
            "source_file": self.source_file,
            "format": fmt,
        }
        if extra:
            o.update(extra)
        self._write(o)

    def _unique_id(self, base):
        if base not in self._ids:
            self._ids.add(base)
            return base
        i = 2
        while base + "-" + str(i) in self._ids:
            i += 1
        v = base + "-" + str(i)
        self._ids.add(v)
        return v

    def entity(self, etype, eid, attrs, locator, method, confidence,
               confidence_basis, observed_at="", time_raw=""):
        if self.entity_count >= self.max_entities:
            self.partial = True
            self.truncated = True
            return None
        eid = self._unique_id(str(eid))
        e = {
            "record": "entity",
            "id": eid,
            "type": etype,
            "case_id": self.case_id,
            "source_file": self.source_file,
            "source_sha256": self.source_sha256,
            "confidence": round(float(confidence), 3),
            "confidence_basis": confidence_basis,
            "observed_at": observed_at or "",
            "time_raw": time_raw or "",
            "attrs": attrs if isinstance(attrs, dict) else {},
            "provenance": {
                "plugin_id": PLUGIN_ID,
                "plugin_version": PLUGIN_VERSION,
                "job_id": self.job_id,
                "input_sha256": self.input_sha256,
                "locator": locator or "",
                "method": method or "",
            },
        }
        self._write(e)
        self.entity_count += 1
        self.counts[etype] = self.counts.get(etype, 0) + 1
        return eid

    def link(self, src, dst, rel, confidence=0.9, basis="parsed"):
        if not src or not dst or self.link_count >= self.max_entities:
            return
        self._write({
            "record": "link",
            "from": src,
            "to": dst,
            "rel": rel,
            "confidence": round(float(confidence), 3),
            "basis": basis,
        })
        self.link_count += 1

    def summary(self, limitations=None, extra=None):
        o = {
            "record": "summary",
            "plugin_id": PLUGIN_ID,
            "plugin_version": PLUGIN_VERSION,
            "partial": bool(self.partial),
            "truncated": bool(self.truncated),
            "entity_count": self.entity_count,
            "link_count": self.link_count,
            "counts": self.counts,
            "limitations": limitations or [],
            "notes": "; ".join(self.notes),
        }
        if extra:
            o.update(extra)
        self._write(o)

    def fail(self, code, message):
        self._write({
            "record": "error",
            "plugin_id": PLUGIN_ID,
            "plugin_version": PLUGIN_VERSION,
            "code": code,
            "message": message,
        })


# ---------------- AXML 最小解析 ----------------

def _read_len8(data, p):
    n = data[p]
    p += 1
    if n & 0x80:
        n = ((n & 0x7F) << 8) | data[p]
        p += 1
    return n, p


def _read_len16(data, p):
    n = struct.unpack_from("<H", data, p)[0]
    p += 2
    if n & 0x8000:
        n2 = struct.unpack_from("<H", data, p)[0]
        p += 2
        n = ((n & 0x7FFF) << 16) | n2
    return n, p


def parse_string_pool(data, off):
    ctype, hsz, csize = struct.unpack_from("<HHI", data, off)
    if ctype != 0x0001:
        raise ValueError("not string pool")
    count, style_count, flags, strings_start, styles_start = struct.unpack_from("<IIIII", data, off + 8)
    utf8 = bool(flags & 0x100)
    if count > 200000:
        raise ValueError("string pool too large")
    offs = []
    p = off + hsz
    for i in range(count):
        if p + 4 > len(data):
            raise ValueError("string offsets truncated")
        offs.append(struct.unpack_from("<I", data, p)[0])
        p += 4
    base = off + strings_start
    strings = []
    for so in offs:
        q = base + so
        if q >= len(data):
            strings.append("")
            continue
        try:
            if utf8:
                _, q = _read_len8(data, q)      # utf16 length
                blen, q = _read_len8(data, q)   # byte length
                raw = data[q:q + blen]
                strings.append(raw.decode("utf-8", "replace"))
            else:
                slen, q = _read_len16(data, q)
                raw = data[q:q + slen * 2]
                strings.append(raw.decode("utf-16-le", "replace"))
        except Exception:
            strings.append("")
    return strings, csize


def parse_axml(blob):
    """返回 dict: package, version_name, version_code, min_sdk, target_sdk,
    permissions[], components[], parsed(bool), strings[]"""
    res = {
        "package": "", "version_name": "", "version_code": "",
        "min_sdk": "", "target_sdk": "",
        "permissions": [], "components": [], "parsed": False, "strings": [],
    }
    if len(blob) < 8:
        return res
    ctype, hsz, total = struct.unpack_from("<HHI", blob, 0)
    if ctype != 0x0003:
        return res
    end = min(len(blob), total if total >= 8 else len(blob))
    p = hsz if hsz >= 8 else 8
    strings = []
    try:
        if p + 8 <= end:
            t2 = struct.unpack_from("<H", blob, p)[0]
            if t2 == 0x0001:
                strings, sz = parse_string_pool(blob, p)
                p += sz
        res["strings"] = strings
        if not strings:
            return res

        def s(idx):
            if idx is None or idx == 0xFFFFFFFF:
                return ""
            if 0 <= idx < len(strings):
                return strings[idx]
            return ""

        while p + 8 <= end:
            ctype2, chsz, csize = struct.unpack_from("<HHI", blob, p)
            if csize < 8 or p + csize > end:
                break
            if ctype2 == 0x0102:  # start element
                if p + 36 > end:
                    break
                name_idx = struct.unpack_from("<I", blob, p + 20)[0]
                ename = s(name_idx)
                attr_start = struct.unpack_from("<H", blob, p + 24)[0]
                attr_size = struct.unpack_from("<H", blob, p + 26)[0]
                attr_count = struct.unpack_from("<H", blob, p + 28)[0]
                if attr_size < 20:
                    attr_size = 20
                ap = p + chsz + attr_start
                attrs = {}
                for i in range(min(attr_count, 256)):
                    a = ap + i * attr_size
                    if a + 20 > end:
                        break
                    ans, aname, rawv = struct.unpack_from("<III", blob, a)
                    tv_size, tv_res0, tv_type, tv_data = struct.unpack_from("<HBBI", blob, a + 12)
                    key = s(aname)
                    if not key:
                        continue
                    if rawv != 0xFFFFFFFF:
                        val = s(rawv)
                    elif tv_type == 0x03:  # TYPE_STRING
                        val = s(tv_data)
                    elif tv_type in (0x10, 0x11):  # INT_DEC / INT_HEX
                        val = str(tv_data)
                    elif tv_type == 0x12:  # BOOLEAN
                        val = "true" if tv_data else "false"
                    else:
                        val = str(tv_data)
                    attrs[key] = val
                if ename == "manifest":
                    res["package"] = attrs.get("package", res["package"])
                    res["version_name"] = attrs.get("versionName", res["version_name"])
                    res["version_code"] = attrs.get("versionCode", res["version_code"])
                elif ename == "uses-sdk":
                    res["min_sdk"] = attrs.get("minSdkVersion", res["min_sdk"])
                    res["target_sdk"] = attrs.get("targetSdkVersion", res["target_sdk"])
                elif ename in ("uses-permission", "uses-permission-sdk-23"):
                    pn = attrs.get("name", "")
                    if pn and pn not in res["permissions"]:
                        res["permissions"].append(pn)
                elif ename in ("activity", "activity-alias", "service", "receiver", "provider"):
                    cn = attrs.get("name", "")
                    if cn and len(res["components"]) < 200:
                        res["components"].append({"kind": ename, "name": cn})
                res["parsed"] = True
            p += csize
    except Exception:
        pass
    if not res["parsed"]:
        # 启发式回退：从字符串池猜包名/权限/版本
        try:
            if not res["strings"]:
                # 从原始字节里扒 UTF-8 词
                res["strings"] = re.findall(rb"[ -~]{4,120}", blob)[:2000]
                res["strings"] = [x.decode("ascii", "ignore") for x in res["strings"]]
            perm = [x for x in res["strings"] if x.startswith("android.permission.")]
            res["permissions"] = sorted(set(perm))[:200]
            pkgs = [x for x in res["strings"] if re.match(r"^[a-zA-Z][\w]*(\.[a-zA-Z][\w]*){2,}$", x)]
            if pkgs:
                from collections import Counter
                res["package"] = Counter(pkgs).most_common(1)[0][0]
        except Exception:
            pass
    return res


# ---------------- DEX 解析 ----------------

def _uleb128(data, p):
    r = 0
    s = 0
    for _ in range(5):
        if p >= len(data):
            raise ValueError("uleb eof")
        b = data[p]
        p += 1
        r |= (b & 0x7F) << s
        if not (b & 0x80):
            break
        s += 7
    return r, p


def parse_dex(data):
    """返回 dict: string_count, class_count, strings(list), classes(list)"""
    out = {"string_count": 0, "class_count": 0, "strings": [], "classes": []}
    if len(data) < 112 or data[:4] != b"dex\n":
        return None
    (file_size, header_size, endian) = struct.unpack_from("<III", data, 32)
    (string_ids_size, string_ids_off, type_ids_size, type_ids_off) = struct.unpack_from("<IIII", data, 56)
    (proto_ids_size, proto_ids_off, field_ids_size, field_ids_off) = struct.unpack_from("<IIII", data, 72)
    (method_ids_size, method_ids_off, class_defs_size, class_defs_off) = struct.unpack_from("<IIII", data, 88)
    out["string_count"] = int(string_ids_size)
    out["class_count"] = int(class_defs_size)
    n = int(string_ids_size)
    if string_ids_off <= 0 or string_ids_off + n * 4 > len(data):
        n = 0
    # 只读取前 4000 个字符串用于预览，但计数为真实 string_ids_size
    cap = min(n, 4000)
    strings = []
    for i in range(cap):
        off = struct.unpack_from("<I", data, string_ids_off + i * 4)[0]
        if off <= 0 or off >= len(data):
            strings.append("")
            continue
        try:
            slen, p = _uleb128(data, off)
            end = data.find(b"\x00", p, min(len(data), p + 20000))
            if end < 0:
                end = min(len(data), p + 200)
            s = data[p:end].decode("utf-8", "replace")
            strings.append(s[:2000])
        except Exception:
            strings.append("")
    out["strings"] = strings
    # type ids -> descriptor strings
    type_desc = []
    tn = int(type_ids_size)
    if type_ids_off > 0 and type_ids_off + tn * 4 <= len(data):
        for i in range(min(tn, 4000)):
            si = struct.unpack_from("<I", data, type_ids_off + i * 4)[0]
            if 0 <= si < len(strings):
                type_desc.append(strings[si])
            else:
                type_desc.append("")
    classes = []
    cn = int(class_defs_size)
    if class_defs_off > 0 and class_defs_off + cn * 32 <= len(data):
        for i in range(min(cn, 1000)):
            cidx = struct.unpack_from("<I", data, class_defs_off + i * 32)[0]
            if 0 <= cidx < len(type_desc):
                d = type_desc[cidx]
                if d.startswith("L") and d.endswith(";"):
                    d = d[1:-1].replace("/", ".")
                classes.append(d)
    out["classes"] = classes
    return out


# ---------------- 主流程 ----------------

def sha256_bytes(b):
    h = hashlib.sha256()
    h.update(b)
    return h.hexdigest()


def run(job, out_path):
    ctx = Ctx(job, out_path)
    path = job.get("input_path", "")
    try:
        try:
            zf = zipfile.ZipFile(path, "r")
        except Exception as e:
            ctx.fail("E_BAD_INPUT", "不是有效的 ZIP/APK 文件: %s" % e)
            return 2
        with zf:
            try:
                check_zip_limits(zf)
            except ArchiveLimitError as e:
                ctx.fail(e.code, str(e))
                return 2
            ctx.meta("apk")
            infos = zf.infolist()
            names = {i.filename: i for i in infos}
            # 1) AndroidManifest.xml
            manifest = {
                "package": "", "version_name": "", "version_code": "",
                "min_sdk": "", "target_sdk": "", "permissions": [],
                "components": [], "parsed": False, "strings": [],
            }
            if "AndroidManifest.xml" in names:
                try:
                    mblob = safe_read_member(zf, "AndroidManifest.xml")
                    manifest = parse_axml(mblob)
                except ArchiveLimitError as e:
                    ctx.fail(e.code, str(e))
                    return 2
                except Exception as e:
                    ctx.notes.append("AndroidManifest.xml 解析失败: %s" % e)
                    ctx.partial = True
            else:
                ctx.notes.append("缺少 AndroidManifest.xml")
                ctx.partial = True
            mbasis = "parsed" if manifest.get("parsed") else "heuristic"
            mconf = 0.9 if manifest.get("parsed") else (0.5 if manifest.get("package") else 0.3)
            app_attrs = {
                "package": manifest.get("package", ""),
                "version_name": manifest.get("version_name", ""),
                "version_code": manifest.get("version_code", ""),
                "min_sdk": manifest.get("min_sdk", ""),
                "target_sdk": manifest.get("target_sdk", ""),
                "permissions": manifest.get("permissions", []),
                "components": manifest.get("components", []),
                "file_count": len(infos),
                "manifest_parsed": bool(manifest.get("parsed")),
            }
            app_id = ctx.entity("app", "apk-app", app_attrs, "AndroidManifest.xml",
                                "zip+axml" if manifest.get("parsed") else "zip+string-heuristic",
                                mconf, mbasis)
            # 2) permissions
            for i, pn in enumerate(manifest.get("permissions", [])[:300]):
                pid = ctx.entity("permission", "apk-perm-%d" % (i + 1),
                                 {"name": pn, "declared_in_manifest": True},
                                 "AndroidManifest.xml", "axml-attribute",
                                 mconf, mbasis)
                if pid and app_id:
                    ctx.link(app_id, pid, "requests_permission", mconf, mbasis)
            # 3) 文件清单
            file_cap = 3000
            file_ids = {}
            for idx, info in enumerate(infos):
                if info.is_dir():
                    continue
                if idx >= file_cap:
                    ctx.partial = True
                    ctx.truncated = True
                    ctx.notes.append("文件清单超过 %d 条已截断" % file_cap)
                    break
                fname = info.filename
                fsize = info.file_size
                fsha = ""
                if fsize <= 64 * 1024 * 1024:
                    try:
                        h = hashlib.sha256()
                        with zf.open(info, "r") as fp:
                            while True:
                                chunk = fp.read(1024 * 1024)
                                if not chunk:
                                    break
                                h.update(chunk)
                            fsha = h.hexdigest()
                    except Exception:
                        fsha = ""
                fid = ctx.entity("file", "apk-file-%d" % (idx + 1),
                                 {"name": fname, "size": fsize, "sha256": fsha,
                                  "compressed_size": info.compress_size},
                                 "zip:" + fname, "zip-entry+sha256",
                                 0.95, "parsed")
                if fid:
                    file_ids[fname] = fid
            # 4) DEX 类/字符串
            dex_files = [n for n in names if re.match(r"^classes\d*\.dex$", n)]
            dex_files.sort()
            for di, dn in enumerate(dex_files[:16]):
                try:
                    dinfo = names[dn]
                    if dinfo.file_size > 128 * 1024 * 1024:
                        ctx.notes.append("%s 超过 128MB 跳过" % dn)
                        ctx.partial = True
                        continue
                    dblob = safe_read_member(zf, dinfo)
                except ArchiveLimitError as e:
                    ctx.fail(e.code, str(e))
                    return 2
                except Exception as e:
                    ctx.notes.append("%s 读取失败: %s" % (dn, e))
                    ctx.partial = True
                    continue
                parsed = parse_dex(dblob)
                if not parsed:
                    item = ctx.entity("dex_artifact", "apk-dex-%d" % (di + 1),
                                      {"file": dn, "size": len(dblob), "sha256": sha256_bytes(dblob),
                                       "parse_error": "not a valid DEX header"},
                                      "zip:" + dn, "dex-header", 0.4, "heuristic")
                    if item and app_id:
                        ctx.link(app_id, item, "contains", 0.5, "heuristic")
                    continue
                dsha = sha256_bytes(dblob)
                # 字符串只保留可读且去重的前 300 条
                preview = []
                seen = set()
                for s in parsed["strings"]:
                    if s and s not in seen and len(preview) < 300:
                        seen.add(s)
                        preview.append(s[:300])
                did = ctx.entity("dex_artifact", "apk-dex-%d" % (di + 1),
                                 {"file": dn, "size": len(dblob), "sha256": dsha,
                                  "string_count": parsed["string_count"],
                                  "class_count": parsed["class_count"],
                                  "classes": parsed["classes"][:300],
                                  "strings_preview": preview},
                                 "zip:" + dn, "dex-string-ids+class-defs",
                                 0.95, "parsed")
                if did and app_id:
                    ctx.link(app_id, did, "contains", 0.95, "parsed")
                # 每个 dex 的 file 实体关联
                if did and dn in file_ids:
                    ctx.link(did, file_ids[dn], "describes_file", 0.9, "parsed")
            ctx.summary(limitations=[
                "未反编译 DEX（仅解析 string_ids/type_ids/class_defs）",
                "未验证 APK 签名",
                "AndroidManifest 使用最小 AXML 解块，复杂属性可能缺失",
            ])
            return 0
    except Exception as e:
        try:
            ctx.fail("E_INTERNAL", "解析异常: %s" % e)
        except Exception:
            pass
        return 3
    finally:
        ctx.close()


def main():
    job_path = None
    out_path = None
    args = sys.argv[1:]
    i = 0
    while i < len(args):
        if args[i] == "--job" and i + 1 < len(args):
            job_path = args[i + 1]
            i += 2
        elif args[i] == "--out" and i + 1 < len(args):
            out_path = args[i + 1]
            i += 2
        else:
            i += 1
    if not job_path or not out_path:
        sys.stderr.write("usage: apk_parser.py --job <job.json> --out <out.ndjson>\n")
        return 2
    try:
        with open(job_path, "r", encoding="utf-8") as f:
            job = json.load(f)
    except Exception as e:
        sys.stderr.write("E_BAD_INPUT: job.json 读取失败: %s\n" % e)
        return 2
    rc = run(job, out_path)
    if rc == 2:
        sys.stderr.write("E_BAD_INPUT: apk parse failed\n")
    elif rc == 3:
        sys.stderr.write("E_INTERNAL: apk parse exception\n")
    return rc


if __name__ == "__main__":
    sys.exit(main())
