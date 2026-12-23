# -*- coding: utf-8 -*-
"""UFDR 取证报告解析插件（标准库实现）。

UFDR 实际为 zip；解析内部 report.xml（ElementTree），按标签名大小写不敏感
模糊匹配 device/account/message/call/contact/file/location/event。
未知叶子节点输出低置信 artifact。非 zip / 无 report.xml 返回 E_BAD_INPUT。
"""
import datetime
import json
import os
import re
import sys
import xml.etree.ElementTree as ET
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

PLUGIN_ID = "ufdr"
PLUGIN_VERSION = "1.0.0"

DIRECT = {
    "device": "device", "deviceinfo": "device", "device_info": "device",
    "phone": "device", "handset": "device",
    "account": "account", "user": "account", "profile": "account", "identity": "account",
    "message": "message", "msg": "message", "sms": "message", "mms": "message",
    "chat": "message", "email": "message", "im": "message",
    "call": "call", "callevent": "call", "calllog": "call", "call_log": "call",
    "contact": "contact", "person": "contact", "addressbook": "contact",
    "file": "file", "attachment": "file", "media": "file", "document": "file",
    "location": "location", "gps": "location", "position": "location", "geo": "location",
    "event": "event", "timeline": "event", "log": "event",
}
FUZZY = [
    ("device", ("device", "handset")),
    ("account", ("account",)),
    ("message", ("message", "sms", "mms", "chat")),
    ("call", ("call",)),
    ("contact", ("contact",)),
    ("file", ("file", "attachment")),
    ("location", ("location", "gps")),
    ("event", ("event",)),
]
IGNORE_TAGS = {
    "report", "reports", "extraction", "extractionreport", "case", "cases",
    "evidence", "evidenceitems", "items", "records", "data", "dataset",
    "header", "metadata", "summary", "meta", "info", "config", "configuration",
}


def local_tag(tag):
    if not isinstance(tag, str):
        return ""
    if "}" in tag:
        tag = tag.split("}", 1)[1]
    if ":" in tag:
        tag = tag.split(":", 1)[1]
    return tag


def classify(tag):
    t = local_tag(tag).strip().lower()
    if not t:
        return None
    if t in DIRECT:
        return DIRECT[t]
    if t in IGNORE_TAGS:
        return None
    # 复数容器（messages/calls/contacts/...）跳过
    if t.endswith("s") and len(t) > 3:
        # 少数本身以 s 结尾的已由 DIRECT 命中；这里跳过容器
        return None
    for cat, keys in FUZZY:
        for k in keys:
            if k in t:
                return cat
    return None


def norm_time(val):
    if not val:
        return ""
    v = str(val).strip()
    if re.match(r"^\d{10}$", v):
        try:
            return datetime.datetime.fromtimestamp(int(v), datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        except Exception:
            return ""
    if re.match(r"^\d{13}$", v):
        try:
            return datetime.datetime.fromtimestamp(int(v) / 1000.0, datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        except Exception:
            return ""
    if re.match(r"^\d{4}-\d{2}-\d{2}", v):
        if v.endswith("Z") or "+" in v[10:]:
            return v
        return v.replace(" ", "T")
    return ""


def pick_time(attrs):
    for k, v in attrs.items():
        kl = k.lower()
        if ("time" in kl or "date" in kl or kl in ("when", "timestamp", "sent_at", "created_at")):
            if v:
                return str(v), norm_time(v)
    return "", ""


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

    def link(self, src, dst, rel, confidence=0.6, basis="heuristic"):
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


def collect_attrs(elem):
    attrs = {}
    for k, v in elem.attrib.items():
        key = local_tag(k).strip()
        if key:
            attrs[key.lower() if key.isupper() else key] = v
    for ch in elem:
        ctag = local_tag(ch.tag).strip().lower()
        if not ctag:
            continue
        if len(ch) == 0:
            val = (ch.text or "").strip()
            if val:
                if ctag in attrs:
                    prev = str(attrs[ctag])
                    if len(prev) < 2000:
                        attrs[ctag] = prev + " | " + val[:500]
                else:
                    attrs[ctag] = val[:2000]
        else:
            # 嵌套只取直接文本与属性摘要
            txt = (ch.text or "").strip()
            if txt and ctag not in attrs:
                attrs[ctag] = txt[:500]
    return attrs


def run(job, out_path):
    ctx = Ctx(job, out_path)
    try:
        path = job.get("input_path", "")
        try:
            zf = zipfile.ZipFile(path, "r")
        except Exception as e:
            ctx.fail("E_BAD_INPUT", "UFDR 不是有效 zip: %s" % e)
            return 2
        with zf:
            try:
                check_zip_limits(zf)
            except ArchiveLimitError as e:
                ctx.fail(e.code, str(e))
                return 2
            names = zf.namelist()
            xml_name = None
            for n in names:
                if n.lower() == "report.xml":
                    xml_name = n
                    break
            if xml_name is None:
                for n in names:
                    if n.lower().endswith("report.xml"):
                        xml_name = n
                        break
            if xml_name is None:
                ctx.fail("E_BAD_INPUT", "UFDR 内缺少 report.xml")
                return 2
            try:
                blob = safe_read_member(zf, xml_name)
            except ArchiveLimitError as e:
                ctx.fail(e.code, str(e))
                return 2
            except Exception as e:
                ctx.fail("E_BAD_INPUT", "读取 report.xml 失败: %s" % e)
                return 2
            if len(blob) > 128 * 1024 * 1024:
                ctx.fail("E_BAD_INPUT", "report.xml 超过 128MB 上限")
                return 2
            try:
                root = ET.fromstring(blob)
            except Exception as e:
                ctx.fail("E_BAD_INPUT", "report.xml 不是有效 XML: %s" % e)
                return 2
            ctx.meta("ufdr", {"report_xml": xml_name, "entries": len(names)})
            cat_counter = {}
            unknown_count = 0
            unknown_cap = 200
            skip_unknown = set()
            account_index = {}
            pending_links = []

            def process_record(elem, cat):
                nonlocal account_index
                attrs = collect_attrs(elem)
                # id 字段
                raw_id = ""
                for k in ("id", "uid", "guid", "recordid", "record_id"):
                    if attrs.get(k):
                        raw_id = str(attrs[k])
                        break
                cat_counter[cat] = cat_counter.get(cat, 0) + 1
                idx = cat_counter[cat]
                if raw_id:
                    safe = re.sub(r"[^A-Za-z0-9._\-]", "_", raw_id)[:80]
                    eid = "ufdr-%s-%s" % (cat, safe)
                else:
                    eid = "ufdr-%s-%d" % (cat, idx)
                t_raw, t_iso = pick_time(attrs)
                e = ctx.entity(cat, eid, attrs, "report.xml:%s#%d" % (local_tag(elem.tag), idx),
                               "zip+report.xml+ElementTree", 0.85, "parsed",
                               t_iso, t_raw)
                if cat == "account" and e:
                    for k in ("username", "email", "identifier", "account", "user", "address", "phone", "number"):
                        if attrs.get(k):
                            account_index[str(attrs[k]).strip().lower()] = e
                if cat in ("message", "call", "contact", "event") and e:
                    for k in ("from", "to", "sender", "receiver", "address", "number", "username", "email", "account"):
                        if attrs.get(k):
                            pending_links.append((e, str(attrs[k]).strip().lower()))

            def walk(elem, in_record=False):
                nonlocal unknown_count
                tag = local_tag(elem.tag)
                if not tag:
                    return
                if not in_record:
                    cat = classify(tag)
                    if cat:
                        process_record(elem, cat)
                        return
                has_child_elems = len(list(elem)) > 0
                if not has_child_elems:
                    if in_record:
                        return
                    tl = tag.lower()
                    if tl in IGNORE_TAGS:
                        return
                    if unknown_count < unknown_cap:
                        unknown_count += 1
                        attrs = {}
                        for k, v in elem.attrib.items():
                            attrs[local_tag(k)] = v
                        txt = (elem.text or "").strip()
                        if txt:
                            attrs["text"] = txt[:1000]
                        if not attrs:
                            return
                        ctx.entity("artifact", "ufdr-unknown-%d" % unknown_count,
                                   {"tag": tag, "attributes_or_text": attrs},
                                   "report.xml:unknown:%d" % unknown_count,
                                   "xml-leaf-fuzzy-unknown", 0.3, "heuristic")
                    else:
                        ctx.partial = True
                        ctx.truncated = True
                for ch in list(elem):
                    walk(ch, in_record=False if not in_record else False)

            walk(root, in_record=False)
            if unknown_count >= unknown_cap:
                ctx.partial = True
                ctx.truncated = True
                ctx.notes.append("未知节点超过 %d 条已截断" % unknown_cap)
            # 简单关联: message/call/contact 中出现的账号标识 -> account 实体
            for eid, key in pending_links:
                aid = account_index.get(key)
                if aid and aid != eid:
                    ctx.link(eid, aid, "references_account", 0.6, "heuristic")
            ctx.summary(
                limitations=[
                    "UFDR 仅解析 zip 内 report.xml",
                    "标签按名称大小写不敏感模糊匹配，未知叶子节点以低置信 artifact 输出",
                    "不解析附件文件内容",
                ],
                extra={
                    "records": sum(cat_counter.values()),
                    "per_category": cat_counter,
                    "unknown_artifacts": unknown_count,
                })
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
        sys.stderr.write("usage: ufdr_parser.py --job <job.json> --out <out.ndjson>\n")
        return 2
    try:
        with open(job_path, "r", encoding="utf-8") as f:
            job = json.load(f)
    except Exception as e:
        sys.stderr.write("E_BAD_INPUT: job.json 读取失败: %s\n" % e)
        return 2
    rc = run(job, out_path)
    if rc == 2:
        sys.stderr.write("E_BAD_INPUT: ufdr parse failed\n")
    elif rc == 3:
        sys.stderr.write("E_INTERNAL: ufdr parse exception\n")
    return rc


if __name__ == "__main__":
    sys.exit(main())
