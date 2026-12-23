# -*- coding: utf-8 -*-
"""手机备份解析插件（标准库实现）。

支持:
  1) Android AB 备份 (.ab): ANDROID BACKUP 头 + tar[.gz] 解包（加密返回 E_ENCRYPTED）
  2) iOS 备份目录或 zip: plistlib 解析 Info.plist / Manifest.plist，
     sqlite3 读取 Manifest.db 文件映射并计算文件 sha256
输出 device / file / app / account 实体。
"""
import gzip
import hashlib
import io
import json
import os
import plistlib
import re
import sqlite3
import struct
import sys
import tarfile
import tempfile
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

# ---- Android AB(tar/gzip) 安全上限 ----
MAX_AB_TAR_BYTES = 256 * 1024 * 1024     # gzip 解压后 tar 总字节上限
MAX_TAR_ENTRIES = 20000                  # tar 成员条目数上限
MAX_TAR_TOTAL = 256 * 1024 * 1024        # tar 成员声明总大小上限


def bounded_gzip_decompress(payload, limit=MAX_AB_TAR_BYTES):
    """有界 gzip 解压，防止 gzip 炸弹；超出 limit 抛 ArchiveLimitError(E_LIMIT)。"""
    out = bytearray()
    with gzip.GzipFile(fileobj=io.BytesIO(payload), mode="rb") as gf:
        while True:
            chunk = gf.read(1024 * 1024)
            if not chunk:
                break
            out.extend(chunk)
            if len(out) > limit:
                raise ArchiveLimitError("E_LIMIT", "AB 备份 gzip 解压超过 256MB 上限")
    return bytes(out)
import xml.etree.ElementTree as ET

PLUGIN_ID = "mobile"
PLUGIN_VERSION = "1.0.0"
EMAIL_RE = re.compile(r"[A-Za-z0-9._%+\-]+@[A-Za-z0-9.\-]+\.[A-Za-z]{2,}")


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
        self._write({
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
        })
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


def is_text_name(name):
    low = (name or "").lower()
    return low.endswith((".xml", ".txt", ".json", ".prop", ".conf", ".log", ".ini", ".csv", ".plist"))


def text_preview(raw, limit=2000):
    if raw is None:
        return ""
    if len(raw) > 256 * 1024:
        raw = raw[:256 * 1024]
    try:
        s = raw.decode("utf-8", "replace")
    except Exception:
        return ""
    return s[:limit]


def parse_ab(ctx, data):
    # 头: ANDROID BACKUP\n<ver>\n<compression>\n<encryption>\n
    parts = data.split(b"\n", 4)
    if len(parts) < 5 or parts[0].strip() != b"ANDROID BACKUP":
        ctx.fail("E_BAD_INPUT", "不是有效的 Android AB 备份（缺少 ANDROID BACKUP 头）")
        return 2
    try:
        backup_ver = int(parts[1].strip().decode("ascii", "replace"))
        compression = int(parts[2].strip().decode("ascii", "replace"))
    except Exception:
        ctx.fail("E_BAD_INPUT", "Android AB 头部字段无效")
        return 2
    enc = parts[3].strip().decode("ascii", "replace")
    if enc and enc.lower() != "none":
        ctx.fail("E_ENCRYPTED", "Android AB 备份已加密（%s），MVP 不支持解密" % enc)
        return 2
    payload = parts[4]
    try:
        if compression == 1:
            tar_bytes = bounded_gzip_decompress(payload)
        elif compression == 0:
            if len(payload) > MAX_AB_TAR_BYTES:
                ctx.fail("E_LIMIT", "AB 备份 tar 数据超过 256MB 上限")
                return 2
            tar_bytes = payload
        else:
            ctx.fail("E_BAD_INPUT", "未知的 AB 压缩类型: %d" % compression)
            return 2
    except ArchiveLimitError as e:
        ctx.fail(e.code, str(e))
        return 2
    except Exception as e:
        ctx.fail("E_BAD_INPUT", "AB 备份 gzip 解压失败: %s" % e)
        return 2
    ctx.meta("android_ab", {"backup_version": backup_ver, "compression": compression,
                            "encryption": "none"})
    try:
        tf = tarfile.open(fileobj=io.BytesIO(tar_bytes), mode="r:")
    except Exception as e:
        ctx.fail("E_BAD_INPUT", "AB 备份 tar 解包失败: %s" % e)
        return 2
    device_id = ctx.entity("device", "mobile-device", {
        "format": "android_ab",
        "backup_version": backup_ver,
        "compression": compression,
        "encryption": "none",
    }, "AB header", "android-ab-header", 0.9, "parsed")
    file_count = 0
    total_bytes = 0
    pkg_stats = {}
    account_ids = []
    accounts_found = set()
    file_cap = 2000
    try:
        members = tf.getmembers()
    except Exception as e:
        ctx.fail("E_BAD_INPUT", "AB 备份 tar 读取失败: %s" % e)
        return 2
    if len(members) > MAX_TAR_ENTRIES:
        ctx.fail("E_LIMIT", "AB 备份 tar 条目数超过上限 %d" % MAX_TAR_ENTRIES)
        return 2
    declared_total = 0
    for m in members:
        if m.isfile():
            sz = m.size or 0
            if sz < 0:
                ctx.fail("E_BAD_INPUT", "AB 备份 tar 成员大小非法")
                return 2
            declared_total += sz
            if declared_total > MAX_TAR_TOTAL:
                ctx.fail("E_LIMIT", "AB 备份 tar 解压总量超过 256MB 上限")
                return 2
    for m in members:
        if not m.isfile():
            continue
        name = m.name.lstrip("./").lstrip("/")
        if name.startswith("./"):
            name = name[2:]
        raw = None
        size = m.size
        sha = ""
        try:
            fp = tf.extractfile(m)
            if fp is not None:
                h = hashlib.sha256()
                chunks = []
                total = 0
                while True:
                    c = fp.read(1024 * 1024)
                    if not c:
                        break
                    h.update(c)
                    if total < 4 * 1024 * 1024:
                        chunks.append(c)
                    total += len(c)
                    if total > MAX_TAR_TOTAL:
                        raise ArchiveLimitError("E_LIMIT", "AB 备份 tar 成员读取超过 256MB 上限")
                sha = h.hexdigest()
                raw = b"".join(chunks)[:4 * 1024 * 1024]
        except ArchiveLimitError as e:
            ctx.fail(e.code, str(e))
            return 2
        except Exception:
            sha = ""
        total_bytes += size
        file_count += 1
        # app 归属
        pkg = ""
        if name.startswith("apps/"):
            seg = name.split("/")
            if len(seg) >= 2 and seg[1]:
                pkg = seg[1]
        if pkg:
            st = pkg_stats.setdefault(pkg, {"files": 0, "bytes": 0})
            st["files"] += 1
            st["bytes"] += size
        # 账户解析: accounts.xml
        base = os.path.basename(name).lower()
        if base == "accounts.xml" and raw is not None:
            try:
                root = ET.fromstring(raw)
                for el in root.iter():
                    tag = el.tag
                    if isinstance(tag, str) and "}" in tag:
                        tag = tag.split("}", 1)[1]
                    if tag and tag.lower().endswith("account"):
                        nm = el.attrib.get("name") or el.attrib.get("account") or ""
                        tp = el.attrib.get("type", "")
                        if not nm:
                            for ch in el:
                                cn = ch.tag.split("}")[-1].lower()
                                if cn in ("name", "accountname") and ch.text:
                                    nm = ch.text.strip()
                                elif cn in ("type", "accounttype") and ch.text:
                                    tp = ch.text.strip()
                        if nm and nm not in accounts_found:
                            accounts_found.add(nm)
                            aid = ctx.entity("account", "mobile-account-%d" % (len(accounts_found)),
                                             {"identifier": nm, "account_type": tp,
                                              "source_path": name},
                                             "tar:" + name, "ab-accounts.xml",
                                             0.9, "parsed")
                            if aid:
                                account_ids.append(aid)
            except Exception:
                for em in EMAIL_RE.findall(text_preview(raw, 65536)):
                    if em not in accounts_found:
                        accounts_found.add(em)
                        aid = ctx.entity("account", "mobile-account-%d" % (len(accounts_found)),
                                         {"identifier": em, "account_type": "",
                                          "source_path": name},
                                         "tar:" + name, "ab-accounts.xml-regex",
                                         0.5, "heuristic")
                        if aid:
                            account_ids.append(aid)
        # 文件实体
        if file_count <= file_cap:
            attrs = {"path": name, "size": size, "sha256": sha, "package": pkg}
            if is_text_name(name) and raw is not None and size <= 256 * 1024:
                attrs["text_preview"] = text_preview(raw, 2000)
            fid = ctx.entity("file", "mobile-file-%d" % file_count, attrs,
                             "tar:" + name, "tar-member+sha256",
                             0.95, "parsed")
        elif file_count == file_cap + 1:
            ctx.partial = True
            ctx.truncated = True
            ctx.notes.append("文件清单超过 %d 条已截断" % file_cap)
    # app 实体
    app_ids = {}
    for i, (pkg, st) in enumerate(sorted(pkg_stats.items())[:500]):
        aid = ctx.entity("app", "mobile-app-%d" % (i + 1),
                         {"package": pkg, "file_count": st["files"], "bytes": st["bytes"]},
                         "apps/" + pkg, "ab-tar-path", 0.9, "parsed")
        if aid:
            app_ids[pkg] = aid
            if device_id:
                ctx.link(device_id, aid, "has_app", 0.9, "parsed")
    # 更新 device 统计
    ctx.summary(
        limitations=[
            "Android AB 仅支持未加密备份（encryption=none）",
            "不解析 SQLite 数据库内容，仅列清单/文本预览/sha256",
            "账号从 accounts.xml 提取",
        ],
        extra={
            "format": "android_ab",
            "files": file_count,
            "bytes": total_bytes,
            "apps": len(app_ids),
            "accounts": len(accounts_found),
        })
    return 0


def _safe_plist(raw):
    try:
        return plistlib.loads(raw)
    except Exception:
        return None


def _ios_device_attrs(info, manifest):
    attrs = {"format": "ios_backup"}
    if isinstance(info, dict):
        keys = {
            "Device Name": "device_name", "Display Name": "display_name",
            "Product Type": "product_type", "Product Version": "product_version",
            "Build Version": "build_version", "Serial Number": "serial_number",
            "Unique Identifier": "unique_identifier", "Target Identifier": "target_identifier",
            "IMEI": "imei", "Phone Number": "phone_number",
            "iTunes Version": "itunes_version", "Last Backup Date": "last_backup_date",
            "IsEncrypted": "is_encrypted",
        }
        for k, v in keys.items():
            if k in info:
                val = info[k]
                if hasattr(val, "isoformat"):
                    val = val.isoformat()
                attrs[v] = val if isinstance(val, (str, int, float, bool)) else str(val)
    if isinstance(manifest, dict):
        if "IsEncrypted" in manifest and "is_encrypted" not in attrs:
            attrs["is_encrypted"] = bool(manifest.get("IsEncrypted"))
        if "Version" in manifest:
            attrs["manifest_version"] = str(manifest.get("Version"))
        lk = manifest.get("Lockdown")
        if isinstance(lk, dict):
            lmap = {"DeviceName": "device_name", "ProductType": "product_type",
                    "ProductVersion": "product_version", "SerialNumber": "serial_number",
                    "UniqueDeviceID": "unique_identifier", "BuildVersion": "build_version"}
            for k, v in lmap.items():
                if k in lk and not attrs.get(v):
                    attrs[v] = str(lk[k])
    return attrs


def _extract_accounts_from_plist(obj, out_set):
    """递归扫描 plist 对象里的账号字段。"""
    if isinstance(obj, dict):
        low = {str(k).lower(): k for k in obj.keys()}
        ident = None
        for k in ("accountidentifier", "email", "username", "account", "user", "identifier"):
            if k in low:
                v = obj[low[k]]
                if isinstance(v, str) and v.strip():
                    ident = v.strip()
                    break
        if ident and "@" in ident or (ident and len(ident) >= 3 and any(ch.isdigit() for ch in ident)):
            desc = ""
            for k in ("accountdescription", "description", "displayname", "name"):
                if k in low and isinstance(obj[low[k]], str):
                    desc = obj[low[k]]
                    break
            out_set.add((ident, desc))
        for v in obj.values():
            _extract_accounts_from_plist(v, out_set)
    elif isinstance(obj, list):
        for v in obj:
            _extract_accounts_from_plist(v, out_set)


def parse_ios(ctx, reader, entries, kind_fmt):
    """reader: 提供 read(name)->bytes|None, size(name)->int|None, exists(name)->bool
    entries: 已知文件清单 [(id, path, domain, flags)] 或 None（无 Manifest.db 时）"""
    info_raw = reader.read("Info.plist") if reader.exists("Info.plist") else None
    man_raw = reader.read("Manifest.plist") if reader.exists("Manifest.plist") else None
    info = _safe_plist(info_raw) if info_raw else None
    manifest = _safe_plist(man_raw) if man_raw else None
    if info is None and manifest is None and not reader.exists("Manifest.db"):
        ctx.fail("E_BAD_INPUT", "不是有效的 iOS 备份（缺少 Info.plist/Manifest.plist/Manifest.db）")
        return 2
    ctx.meta(kind_fmt, {})
    dattrs = _ios_device_attrs(info, manifest)
    device_id = ctx.entity("device", "mobile-device", dattrs,
                           "Info.plist/Manifest.plist", "plistlib",
                           0.95 if (info or manifest) else 0.5, "parsed")

    file_records = []  # (file_id, display_path, domain, flags, reader_name)
    if entries is not None:
        for (fid, relpath, domain, flags) in entries:
            rname = fid[:2] + "/" + fid
            if not reader.exists(rname):
                rname = fid
            if not reader.exists(rname):
                # 有些 zip 用相对路径直接存 relativePath
                if domain and relpath and reader.exists(relpath):
                    rname = relpath
                else:
                    continue
            display = (domain + "/" + relpath) if domain else (relpath or fid)
            file_records.append((fid, display, domain or "", flags, rname))
    else:
        for name in reader.names():
            base = os.path.basename(name)
            if base in ("Manifest.plist", "Info.plist", "Manifest.db", "Status.plist"):
                continue
            if name.endswith("/"):
                continue
            file_records.append(("", name, "", 1, name))

    file_cap = 2000
    total_bytes = 0
    domains = {}
    account_pairs = set()
    file_count = 0
    for idx, (fid, display, domain, flags, rname) in enumerate(file_records):
        if idx >= file_cap:
            ctx.partial = True
            ctx.truncated = True
            ctx.notes.append("iOS 备份文件超过 %d 条已截断" % file_cap)
            break
        raw = reader.read(rname)
        size = len(raw) if raw is not None else (reader.size(rname) or 0)
        sha = hashlib.sha256(raw).hexdigest() if raw is not None else ""
        total_bytes += size
        file_count += 1
        if domain.startswith("AppDomain-"):
            pkg = domain[len("AppDomain-"):]
            st = domains.setdefault(pkg, {"files": 0, "bytes": 0})
            st["files"] += 1
            st["bytes"] += size
        low_path = display.lower()
        attrs = {
            "file_id": fid, "path": display, "domain": domain,
            "flags": int(flags), "size": size, "sha256": sha,
        }
        # 账号从 plist/文本中的账号文件提取
        if raw is not None and ("account" in low_path or low_path.endswith("accounts3.plist")) and size <= 2 * 1024 * 1024:
            po = _safe_plist(raw)
            if po is not None:
                _extract_accounts_from_plist(po, account_pairs)
            else:
                for em in EMAIL_RE.findall(text_preview(raw, 131072)):
                    account_pairs.add((em, ""))
        if is_text_name(display) and raw is not None and size <= 256 * 1024 and "text_preview" not in attrs:
            attrs["text_preview"] = text_preview(raw, 1000)
        fid_e = ctx.entity("file", "mobile-file-%d" % (idx + 1), attrs,
                           rname, "ios-manifest-db+sha256" if entries is not None else "backup-file+sha256",
                           0.95, "parsed")
    app_ids = {}
    for i, (pkg, st) in enumerate(sorted(domains.items())[:500]):
        aid = ctx.entity("app", "mobile-app-%d" % (i + 1),
                         {"bundle_id": pkg, "file_count": st["files"], "bytes": st["bytes"]},
                         "AppDomain-" + pkg, "ios-manifest-domain", 0.9, "parsed")
        if aid:
            app_ids[pkg] = aid
            if device_id:
                ctx.link(device_id, aid, "has_app", 0.9, "parsed")
    acc_list = sorted(account_pairs)
    acc_ids = []
    for i, (ident, desc) in enumerate(acc_list[:200]):
        aid = ctx.entity("account", "mobile-account-%d" % (i + 1),
                         {"identifier": ident, "description": desc},
                         "backup-account-file", "plist-or-regex",
                         0.75 if desc else 0.6, "heuristic")
        if aid:
            acc_ids.append(aid)
            if device_id:
                ctx.link(device_id, aid, "has_account", 0.7, "heuristic")
    ctx.summary(
        limitations=[
            "iOS 备份仅解析 plist 清单与 Manifest.db 文件映射",
            "不解密加密备份内容（仅列出文件与哈希）",
            "账号为 plist/文本启发式提取",
        ],
        extra={
            "format": kind_fmt,
            "files": file_count,
            "bytes": total_bytes,
            "apps": len(app_ids),
            "accounts": len(acc_list),
        })
    return 0


class DirReader(object):
    def __init__(self, root):
        self.root = os.path.realpath(root)
        self._names = []
        for dirpath, dirnames, filenames in os.walk(self.root):
            # 不进入符号链接目录
            dirnames[:] = [d for d in dirnames
                           if not os.path.islink(os.path.join(dirpath, d))]
            for fn in filenames:
                full = os.path.join(dirpath, fn)
                if os.path.islink(full):
                    continue
                real = os.path.realpath(full)
                if not self._inside(real):
                    continue
                rel = os.path.relpath(real, self.root).replace("\\", "/")
                self._names.append(rel)

    def _inside(self, real_path):
        try:
            return os.path.commonpath([self.root, real_path]) == self.root
        except Exception:
            return False

    def _full(self, name):
        """将相对名称解析为 root 内的真实路径；拒绝绝对路径、..、符号链接逃逸。"""
        if not isinstance(name, str) or not name:
            return None
        norm = name.replace("\\", "/")
        if norm.startswith("/") or re.match(r"^[A-Za-z]:", norm):
            return None
        parts = norm.split("/")
        if any(p == ".." for p in parts):
            return None
        try:
            cand = os.path.realpath(os.path.join(self.root, *[p for p in parts if p not in ("", ".")]))
        except Exception:
            return None
        if not self._inside(cand) or cand == self.root:
            return None
        return cand

    def names(self):
        return self._names

    def exists(self, name):
        full = self._full(name)
        return bool(full is not None and os.path.isfile(full))

    def read(self, name):
        try:
            full = self._full(name)
            if full is None:
                return None
            with open(full, "rb") as f:
                return f.read()
        except Exception:
            return None

    def size(self, name):
        try:
            full = self._full(name)
            if full is None:
                return None
            return os.path.getsize(full)
        except Exception:
            return None


class ZipReader(object):
    def __init__(self, zf):
        self.zf = zf
        self._names = zf.namelist()
        self._set = set(self._names)

    def names(self):
        return self._names

    def exists(self, name):
        return name in self._set

    def read(self, name):
        try:
            if self.size(name) is not None and self.size(name) > MAX_ZIP_MEMBER:
                return None
            return self.zf.read(name)
        except Exception:
            return None

    def size(self, name):
        try:
            return self.zf.getinfo(name).file_size
        except Exception:
            return None


def parse_ios_manifest_db_bytes(ctx, db_bytes, reader, name_of_db):
    """解析 Manifest.db 字节，返回 entries 列表。"""
    tmp_path = None
    entries = []
    try:
        fd, tmp_path = tempfile.mkstemp(prefix="iosmanifest_", suffix=".db")
        with os.fdopen(fd, "wb") as f:
            f.write(db_bytes)
        con = sqlite3.connect(tmp_path)
        try:
            cur = con.cursor()
            cur.execute("SELECT name FROM sqlite_master WHERE type='table' AND name='Files'")
            if cur.fetchone():
                cur.execute("SELECT fileID, domain, relativePath, flags FROM Files")
                for row in cur.fetchall():
                    fid = row[0] or ""
                    domain = row[1] or ""
                    rel = row[2] or ""
                    try:
                        flags = int(row[3] or 0)
                    except Exception:
                        flags = 0
                    entries.append((str(fid), str(rel), str(domain), flags))
        finally:
            con.close()
    except Exception as e:
        ctx.notes.append("Manifest.db 读取失败: %s" % e)
        ctx.partial = True
        entries = []
    finally:
        if tmp_path:
            try:
                os.remove(tmp_path)
            except Exception:
                pass
    return entries


def run(job, out_path):
    ctx = Ctx(job, out_path)
    try:
        path = job.get("input_path", "")
        if os.path.isdir(path):
            reader = DirReader(path)
            entries = None
            if reader.exists("Manifest.db"):
                db_bytes = reader.read("Manifest.db")
                if db_bytes is not None:
                    entries = parse_ios_manifest_db_bytes(ctx, db_bytes, reader, "Manifest.db")
                else:
                    ctx.partial = True
                    ctx.notes.append("Manifest.db 读取失败")
            return parse_ios(ctx, reader, entries, "ios_backup_dir")
        try:
            with open(path, "rb") as f:
                head = f.read(64)
        except Exception as e:
            ctx.fail("E_BAD_INPUT", "无法读取输入文件: %s" % e)
            return 2
        # 1) Android AB
        if head.startswith(b"ANDROID BACKUP"):
            try:
                with open(path, "rb") as f:
                    data = f.read()
            except Exception as e:
                ctx.fail("E_BAD_INPUT", "无法读取 AB 文件: %s" % e)
                return 2
            if len(data) > 1024 * 1024 * 1024:
                ctx.fail("E_BAD_INPUT", "AB 文件超过 1GB 上限")
                return 2
            return parse_ab(ctx, data)
        # 2) zip (iOS backup zip)
        if head[:4] == b"PK\x03\x04" or zipfile.is_zipfile(path):
            try:
                zf = zipfile.ZipFile(path, "r")
            except Exception as e:
                ctx.fail("E_BAD_INPUT", "ZIP 打开失败: %s" % e)
                return 2
            with zf:
                try:
                    check_zip_limits(zf)
                except ArchiveLimitError as e:
                    ctx.fail(e.code, str(e))
                    return 2
                reader = ZipReader(zf)
                has_marker = any(os.path.basename(n) in ("Manifest.plist", "Info.plist", "Manifest.db")
                                 for n in reader.names())
                if not has_marker:
                    ctx.fail("E_BAD_INPUT", "ZIP 不是 iOS 备份（缺少 Manifest.plist/Info.plist/Manifest.db）")
                    return 2
                entries = None
                if reader.exists("Manifest.db"):
                    db_bytes = reader.read("Manifest.db")
                    if db_bytes is not None:
                        entries = parse_ios_manifest_db_bytes(ctx, db_bytes, reader, "Manifest.db")
                return parse_ios(ctx, reader, entries, "ios_backup_zip")
        ctx.fail("E_BAD_INPUT", "无法识别的手机备份格式（非 AB / iOS 备份目录 / iOS 备份 zip）")
        return 2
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
        sys.stderr.write("usage: mobile_parser.py --job <job.json> --out <out.ndjson>\n")
        return 2
    try:
        with open(job_path, "r", encoding="utf-8") as f:
            job = json.load(f)
    except Exception as e:
        sys.stderr.write("E_BAD_INPUT: job.json 读取失败: %s\n" % e)
        return 2
    rc = run(job, out_path)
    if rc == 2:
        sys.stderr.write("E_BAD_INPUT: mobile parse failed\n")
    elif rc == 3:
        sys.stderr.write("E_INTERNAL: mobile parse exception\n")
    return rc


if __name__ == "__main__":
    sys.exit(main())
