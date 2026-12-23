# -*- coding: utf-8 -*-
"""Windows EVTX 解析插件（标准库实现）。

真实解析: EVTX 文件头 (ElfFile)、chunk 头 (ElfChnk, 64KB)、记录头 (**,
record_id, FILETIME written_time)。事件字段 (EventID/Channel/Computer/
Provider/Level) 采用 UTF-16LE 字符串启发式提取，confidence_basis='heuristic'。
坏块跳过并在 summary 标记 partial。
"""
import datetime
import json
import os
import struct
import sys

PLUGIN_ID = "evtx"
PLUGIN_VERSION = "1.0.0"

HEADER_SIZE = 4096
CHUNK_SIZE = 65536
CHUNK_HEADER_RECORDS_OFFSET = 512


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


def filetime_to_iso(ft):
    if ft <= 0:
        return ""
    try:
        secs = ft / 10000000.0 - 11644473600.0
        if secs < -11644473600.0 or secs > 4102444800.0:
            return ""
        dt = datetime.datetime.fromtimestamp(secs, datetime.timezone.utc)
        return dt.strftime("%Y-%m-%dT%H:%M:%S.") + ("%03d" % (dt.microsecond // 1000)) + "Z"
    except Exception:
        return ""


def utf16le_strings(blob):
    """从二进制里收集可读 UTF-16LE 字符串（>=2 字符）。"""
    res = []
    cur = []
    n = len(blob)
    i = 0
    while i + 1 < n:
        code = blob[i] | (blob[i + 1] << 8)
        i += 2
        if (0x20 <= code < 0xD800) or (0xE000 <= code < 0xFFFE) or code in (9, 10, 13):
            cur.append(chr(code))
        else:
            if len(cur) >= 2:
                s = "".join(cur).strip()
                if s:
                    res.append(s)
            cur = []
    if len(cur) >= 2:
        s = "".join(cur).strip()
        if s:
            res.append(s)
    return res


KNOWN_CHANNELS = ("Security", "System", "Application", "Setup", "Forwarded Events")


def extract_fields(strings):
    out = {"event_id": "", "channel": "", "computer": "", "provider": "", "level": ""}
    low = [s.strip().lower() for s in strings]

    def after(keys):
        for k, s in enumerate(low):
            if s in keys:
                for t in strings[k + 1:k + 4]:
                    ts = t.strip()
                    if ts and ts.lower() not in ("eventid", "timecreated", "channel", "computer",
                                                  "provider", "level", "eventdata", "data",
                                                  "event", "eventrecordid", "keywords"):
                        return ts
        return ""

    eid = after(("eventid", "event_id"))
    if eid and eid.isdigit():
        out["event_id"] = eid
    ch = after(("channel",))
    if not ch:
        for s in strings:
            if s.strip() in KNOWN_CHANNELS:
                ch = s.strip()
                break
    if ch:
        out["channel"] = ch
    comp = after(("computer", "computername"))
    if comp:
        out["computer"] = comp
    prov = after(("provider", "providername"))
    if not prov:
        for s in strings:
            if s.strip().startswith("Microsoft-Windows-"):
                prov = s.strip()
                break
    if prov:
        out["provider"] = prov
    lvl = after(("level",))
    if lvl and lvl.isdigit():
        out["level"] = lvl
    return out


def run(job, out_path):
    ctx = Ctx(job, out_path)
    try:
        path = job.get("input_path", "")
        try:
            with open(path, "rb") as f:
                data = f.read()
        except Exception as e:
            ctx.fail("E_BAD_INPUT", "无法读取输入文件: %s" % e)
            return 2
        if len(data) > 512 * 1024 * 1024:
            ctx.fail("E_BAD_INPUT", "输入文件超过 512MB 解析上限")
            return 2
        if len(data) < HEADER_SIZE or data[:8] != b"ElfFile\x00":
            ctx.fail("E_BAD_INPUT", "不是有效的 EVTX 文件（缺少 ElfFile 文件头）")
            return 2
        try:
            first_chunk, last_chunk, next_rec = struct.unpack_from("<QQQ", data, 8)
            hdr_part_size = struct.unpack_from("<I", data, 32)[0]
            minor, major = struct.unpack_from("<HH", data, 36)
            hdr_block_size = struct.unpack_from("<H", data, 40)[0]
            chunk_count = struct.unpack_from("<H", data, 42)[0]
        except Exception:
            first_chunk = last_chunk = next_rec = 0
            hdr_part_size = 0
            minor = major = 0
            hdr_block_size = HEADER_SIZE
            chunk_count = 0
        ctx.meta("evtx", {
            "first_chunk": int(first_chunk),
            "last_chunk": int(last_chunk),
            "next_record_id": int(next_rec),
            "version": "%d.%d" % (major, minor),
        })
        region = data[HEADER_SIZE:]
        total_chunks = len(region) // CHUNK_SIZE
        if chunk_count and total_chunks == 0:
            total_chunks = 0
        valid_chunks = 0
        bad_chunks = 0
        bad_records = 0
        record_count = 0
        skipped_short = 0
        max_records = ctx.max_entities

        for ci in range(total_chunks):
            if record_count >= max_records:
                ctx.partial = True
                ctx.truncated = True
                ctx.notes.append("事件记录超过实体上限 %d 已截断" % max_records)
                break
            cbase = ci * CHUNK_SIZE
            chunk = region[cbase:cbase + CHUNK_SIZE]
            if len(chunk) < CHUNK_HEADER_RECORDS_OFFSET or chunk[:8] != b"ElfChnk\x00":
                bad_chunks += 1
                continue
            valid_chunks += 1
            p = CHUNK_HEADER_RECORDS_OFFSET
            while p + 24 <= CHUNK_SIZE:
                sig = struct.unpack_from("<I", chunk, p)[0]
                if sig == 0:
                    break
                if sig != 0x00002A2A:
                    nxt = chunk.find(b"\x2a\x2a\x00\x00", p + 4)
                    if nxt < 0 or nxt < p:
                        bad_records += 1
                        break
                    p = nxt
                    continue
                rsize = struct.unpack_from("<I", chunk, p + 4)[0]
                if rsize < 24 or p + rsize > CHUNK_SIZE:
                    bad_records += 1
                    nxt = chunk.find(b"\x2a\x2a\x00\x00", p + 4)
                    if nxt < 0:
                        break
                    p = nxt
                    continue
                rec_id, written = struct.unpack_from("<QQ", chunk, p + 8)
                binxml = chunk[p + 24:p + rsize]
                observed = filetime_to_iso(written)
                strings = utf16le_strings(binxml)
                fields = extract_fields(strings)
                found = sum(1 for k in ("event_id", "channel", "computer", "provider") if fields[k])
                conf = 0.65 if found >= 2 else (0.55 if found == 1 else 0.4)
                if record_count >= max_records:
                    ctx.partial = True
                    ctx.truncated = True
                    break
                attrs = {
                    "record_id": str(rec_id),
                    "event_id": fields["event_id"],
                    "channel": fields["channel"],
                    "computer": fields["computer"],
                    "provider": fields["provider"],
                    "level": fields["level"],
                    "written_filetime": str(written),
                    "record_size": int(rsize),
                    "string_count": len(strings),
                    "strings_sample": strings[:24],
                }
                ctx.entity("event", "evtx-evt-%d" % (record_count + 1), attrs,
                           "chunk:%d+off:%d" % (ci, p),
                           "evtx-record-header+utf16le-heuristic",
                           conf, "heuristic", observed, str(written))
                record_count += 1
                p += rsize
        if bad_chunks:
            ctx.partial = True
            ctx.notes.append("跳过 %d 个无效 chunk" % bad_chunks)
        if bad_records:
            ctx.partial = True
            ctx.notes.append("跳过 %d 个损坏记录" % bad_records)
        if total_chunks == 0:
            ctx.partial = True
            ctx.notes.append("文件头之后没有完整 chunk 数据")
        ctx.summary(
            limitations=[
                "EventID/Channel/Computer/Provider 为 UTF-16LE 字符串启发式提取，未实现完整 BinXML 模板解块",
                "坏 chunk/坏记录被跳过",
            ],
            extra={
                "chunks_total": total_chunks,
                "chunks_valid": valid_chunks,
                "chunks_bad": bad_chunks,
                "records": record_count,
                "bad_records": bad_records,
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
        sys.stderr.write("usage: evtx_parser.py --job <job.json> --out <out.ndjson>\n")
        return 2
    try:
        with open(job_path, "r", encoding="utf-8") as f:
            job = json.load(f)
    except Exception as e:
        sys.stderr.write("E_BAD_INPUT: job.json 读取失败: %s\n" % e)
        return 2
    rc = run(job, out_path)
    if rc == 2:
        sys.stderr.write("E_BAD_INPUT: evtx parse failed\n")
    elif rc == 3:
        sys.stderr.write("E_INTERNAL: evtx parse exception\n")
    return rc


if __name__ == "__main__":
    sys.exit(main())
