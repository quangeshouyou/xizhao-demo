# -*- coding: utf-8 -*-
"""PCAP / PCAPNG 解析插件（标准库实现）。

能力: 经典 pcap (LE/BE, us/ns) 与 pcapng 最小 SHB/IDB/EPB；
以太网/VLAN/IPv4/IPv6/TCP/UDP/DNS/HTTP(80/8080 明文摘要)。
不做 TLS 解密、不做完整 TCP 流重组。
"""
import datetime
import json
import os
import socket
import struct
import sys

PLUGIN_ID = "pcap"
PLUGIN_VERSION = "1.0.0"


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

    def link(self, src, dst, rel, confidence=0.8, basis="derived"):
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


def iso_ts(sec, frac):
    try:
        dt = datetime.datetime.fromtimestamp(sec + frac, datetime.timezone.utc)
        return dt.strftime("%Y-%m-%dT%H:%M:%S.") + ("%03d" % int(frac * 1000)) + "Z"
    except Exception:
        return ""


def qtype_name(t):
    m = {1: "A", 2: "NS", 5: "CNAME", 6: "SOA", 12: "PTR", 15: "MX", 16: "TXT", 28: "AAAA", 33: "SRV"}
    return m.get(t, str(t))


def parse_pcap_records(data):
    """返回 (format, linktype, records[(ts_sec_float, orig_len, frame_bytes)], meta_info)"""
    if len(data) < 4:
        raise ValueError("file too small")
    magic = data[:4]
    if magic == b"\xd4\xc3\xb2\xa1":
        endian, nano = "<", False
    elif magic == b"\xa1\xb2\xc3\xd4":
        endian, nano = ">", False
    elif magic == b"\x4d\x3c\xb2\xa1":
        endian, nano = "<", True
    elif magic == b"\xa1\xb2\x3c\x4d":
        endian, nano = ">", True
    else:
        raise ValueError("unknown pcap magic")
    if len(data) < 24:
        fail = "pcap global header truncated"
        raise ValueError(fail)
    vmaj, vmin, tz, sig, snap, net = struct.unpack_from(endian + "HHiiii", data, 4)
    recs = []
    p = 24
    n = len(data)
    while p + 16 <= n:
        ts_sec, ts_frac, incl_len, orig_len = struct.unpack_from(endian + "IIII", data, p)
        p += 16
        if incl_len > 16 * 1024 * 1024 or p + incl_len > n:
            break
        frame = data[p:p + incl_len]
        p += incl_len
        ts = ts_sec + (ts_frac / 1e9 if nano else ts_frac / 1e6)
        recs.append((ts, orig_len if orig_len else incl_len, frame))
    return "pcap", net, recs, {"version": "%d.%d" % (vmaj, vmin), "snaplen": snap,
                               "nanosecond": nano}


def parse_pcapng_blocks(data):
    """最小 pcapng: SHB/IDB/EPB。返回 (records, meta)"""
    if len(data) < 12:
        raise ValueError("pcapng too small")
    if data[:4] != b"\x0a\x0d\x0d\x0a":
        raise ValueError("not pcapng")
    # byte-order magic at 8
    bom = data[8:12]
    if bom == b"\x4d\x3c\x2b\x1a":
        endian = "<"
    elif bom == b"\x1a\x2b\x3c\x4d":
        endian = ">"
    else:
        raise ValueError("bad pcapng byte-order magic")
    recs = []
    interfaces = []
    p = 0
    n = len(data)
    while p + 12 <= n:
        try:
            btype, blen = struct.unpack_from(endian + "II", data, p)
        except Exception:
            break
        if blen < 12 or blen % 4 != 0 or p + blen > n:
            break
        if btype == 0x0A0D0D0A:  # SHB
            bm = data[p + 8:p + 12]
            if bm == b"\x4d\x3c\x2b\x1a":
                endian = "<"
            elif bm == b"\x1a\x2b\x3c\x4d":
                endian = ">"
            else:
                break
            # interface list resets? section scoped; keep
        elif btype == 0x00000001:  # IDB
            if blen >= 20:
                linktype, reserved, snaplen = struct.unpack_from(endian + "HHI", data, p + 8)
                tsresol = 6
                # parse options from p+16 to p+blen-4
                q = p + 16
                endq = p + blen - 4
                while q + 4 <= endq:
                    opt_code, opt_len = struct.unpack_from(endian + "HH", data, q)
                    q += 4
                    if opt_code == 0:
                        break
                    if opt_code == 9 and opt_len >= 1 and q < endq:
                        val = data[q]
                        tsresol = val & 0x7F
                    q += (opt_len + 3) & ~3
                interfaces.append({"linktype": linktype, "snaplen": snaplen, "tsresol": tsresol})
        elif btype == 0x00000006:  # EPB
            if blen >= 32 and len(interfaces) > 0:
                iface_id, ts_hi, ts_lo, cap_len, orig_len = struct.unpack_from(endian + "IIIII", data, p + 8)
                if iface_id < len(interfaces):
                    iface = interfaces[iface_id]
                    raw_ts = (ts_hi << 32) | ts_lo
                    tsres = iface.get("tsresol", 6)
                    if tsres >= 128:  # binary resolution; not expected
                        div = float(1 << (tsres & 0x7F))
                    else:
                        div = float(10 ** tsres)
                    ts = raw_ts / div if div else 0.0
                    start = p + 28
                    frame = data[start:start + cap_len]
                    recs.append((ts, orig_len, frame, iface.get("linktype", 1)))
        p += blen
    return recs, {"interfaces": interfaces, "block_count_present": True}


class Analyzer(object):
    def __init__(self, ctx):
        self.ctx = ctx
        self.flows = {}
        self.flow_order = []
        self.dns_count = 0
        self.http_count = 0
        self.http_pending = {}
        self.http_order = []
        self.flow_written = set()
        self.max_flows = 3000
        self.max_dns = 3000
        self.max_http = 2000
        self.packet_count = 0
        self.total_bytes = 0
        self.first_ts = None
        self.last_ts = None
        self.skipped_non_ip = 0
        self.notes = []

    def flow_key(self, proto, sip, sport, dip, dport):
        a = (sip, sport)
        b = (dip, dport)
        if a > b:
            a, b = b, a
        return (proto, a, b)

    def record_flow(self, proto, sip, sport, dip, dport, size, ts):
        key = self.flow_key(proto, sip, sport, dip, dport)
        f = self.flows.get(key)
        if f is None:
            if len(self.flows) >= self.max_flows:
                self.ctx.partial = True
                self.ctx.truncated = True
                return None, None
            fid = "pcap-flow-%d" % (len(self.flows) + 1)
            f = {
                "id": fid, "proto": proto,
                "src_ip": sip, "src_port": sport,
                "dst_ip": dip, "dst_port": dport,
                "packets": 0, "bytes": 0,
                "start_ts": ts, "end_ts": ts,
                "first_ts_raw": None,
            }
            self.flows[key] = f
            self.flow_order.append(key)
        f["packets"] += 1
        f["bytes"] += size
        if ts < f["start_ts"]:
            f["start_ts"] = ts
        if ts > f["end_ts"]:
            f["end_ts"] = ts
        return key, f

    def parse_dns(self, payload, ts, sip, sport, dip, dport):
        if len(payload) < 12:
            return
        if self.dns_count >= self.max_dns:
            self.ctx.partial = True
            self.ctx.truncated = True
            return
        txid, flags, qd, an, ns, ar = struct.unpack(">HHHHHH", payload[:12])
        qr = (flags >> 15) & 1
        if qd < 1:
            return
        p = 12
        labels = []
        try:
            while p < len(payload):
                ln = payload[p]
                p += 1
                if ln == 0:
                    break
                if ln & 0xC0:
                    break
                labels.append(payload[p:p + ln].decode("ascii", "replace"))
                p += ln
            if p + 4 > len(payload):
                return
            qtype, qclass = struct.unpack(">HH", payload[p:p + 4])
        except Exception:
            return
        if not labels:
            return
        qname = ".".join(labels).lower()
        if qr == 0:
            self.dns_count += 1
            eid = "pcap-dns-%d" % self.dns_count
            self.ctx.entity(
                "dns_event", eid,
                {
                    "direction": "query",
                    "qname": qname,
                    "qtype": qtype_name(qtype),
                    "qtype_code": qtype,
                    "qclass": qclass,
                    "src_ip": sip, "src_port": sport,
                    "dst_ip": dip, "dst_port": dport,
                    "txid": txid,
                },
                "frame@%s" % iso_ts(ts, 0), "udp-dns-query",
                0.95, "parsed", iso_ts(ts, 0), "%.6f" % ts)

    def parse_http(self, payload, ts, sip, sport, dip, dport, key):
        if not payload:
            return
        if self.http_count >= self.max_http:
            self.ctx.partial = True
            self.ctx.truncated = True
            return
        # 响应
        if payload[:5] == b"HTTP/":
            line = payload.split(b"\r\n", 1)[0].decode("latin-1", "replace")
            parts = line.split(" ")
            status = 0
            if len(parts) >= 2 and parts[1].isdigit():
                status = int(parts[1])
            pend = self.http_pending.pop(key, None)
            if pend is not None:
                self.http_count += 1
                eid = "pcap-http-%d" % self.http_count
                tsrq = pend["ts"]
                attrs = {
                    "method": pend["method"], "host": pend["host"], "uri": pend["uri"],
                    "status": status,
                    "client_ip": pend["sip"], "client_port": pend["sport"],
                    "server_ip": pend["dip"], "server_port": pend["dport"],
                    "user_agent": pend["ua"],
                    "request_bytes": pend["bytes"], "response_bytes": len(payload),
                }
                self.ctx.entity("http_event", eid, attrs,
                                "tcp:%s:%d->%s:%d" % (pend["sip"], pend["sport"], pend["dip"], pend["dport"]),
                                "tcp-payload-http", 0.9, "parsed",
                                iso_ts(tsrq, 0), "%.6f" % tsrq)
            else:
                self.http_count += 1
                eid = "pcap-http-%d" % self.http_count
                attrs = {
                    "method": "", "host": "", "uri": "", "status": status,
                    "client_ip": dip, "client_port": dport,
                    "server_ip": sip, "server_port": sport,
                    "user_agent": "", "request_bytes": 0, "response_bytes": len(payload),
                }
                self.ctx.entity("http_event", eid, attrs,
                                "tcp:%s:%d->%s:%d" % (sip, sport, dip, dport),
                                "tcp-payload-http", 0.75, "parsed",
                                iso_ts(ts, 0), "%.6f" % ts)
            return
        # 请求
        methods = (b"GET ", b"POST ", b"HEAD ", b"PUT ", b"DELETE ", b"OPTIONS ", b"PATCH ")
        if not payload.startswith(methods):
            return
        try:
            head = payload.split(b"\r\n\r\n", 1)[0]
            lines = head.split(b"\r\n")
            first = lines[0].decode("latin-1", "replace").split(" ")
            method = first[0]
            uri = first[1] if len(first) > 1 else ""
            host = ""
            ua = ""
            for ln in lines[1:]:
                low = ln.lower()
                if low.startswith(b"host:"):
                    host = ln[5:].strip().decode("latin-1", "replace")
                elif low.startswith(b"user-agent:"):
                    ua = ln[11:].strip().decode("latin-1", "replace")
        except Exception:
            return
        if len(self.http_order) >= self.max_http + 100:
            self.http_order.pop(0)
        if key not in self.http_pending:
            self.http_order.append(key)
        self.http_pending[key] = {
            "method": method, "uri": uri[:2000], "host": host[:500], "ua": ua[:300],
            "sip": sip, "sport": sport, "dip": dip, "dport": dport,
            "ts": ts, "bytes": len(payload),
        }

    def flush_pending_http(self):
        for key in list(self.http_pending.keys()):
            pend = self.http_pending.pop(key)
            if self.http_count >= self.max_http:
                break
            self.http_count += 1
            eid = "pcap-http-%d" % self.http_count
            attrs = {
                "method": pend["method"], "host": pend["host"], "uri": pend["uri"],
                "status": 0,
                "client_ip": pend["sip"], "client_port": pend["sport"],
                "server_ip": pend["dip"], "server_port": pend["dport"],
                "user_agent": pend["ua"],
                "request_bytes": pend["bytes"], "response_bytes": 0,
            }
            self.ctx.entity("http_event", eid, attrs,
                            "tcp:%s:%d->%s:%d" % (pend["sip"], pend["sport"], pend["dip"], pend["dport"]),
                            "tcp-payload-http", 0.8, "parsed",
                            iso_ts(pend["ts"], 0), "%.6f" % pend["ts"])

    def handle_ipv4(self, data, ts, size):
        if len(data) < 20:
            return
        ver_ihl = data[0]
        if (ver_ihl >> 4) != 4:
            return
        ihl = (ver_ihl & 0x0F) * 4
        if ihl < 20 or len(data) < ihl:
            return
        total_len = struct.unpack_from(">H", data, 2)[0]
        proto = data[9]
        sip = socket.inet_ntop(socket.AF_INET, data[12:16])
        dip = socket.inet_ntop(socket.AF_INET, data[16:20])
        end = min(len(data), total_len if total_len >= ihl else len(data))
        self.handle_transport(proto, data[ihl:end], ts, size, sip, dip)

    def handle_ipv6(self, data, ts, size):
        if len(data) < 40:
            return
        if (data[0] >> 4) != 6:
            return
        plen = struct.unpack_from(">H", data, 4)[0]
        nxt = data[6]
        sip = socket.inet_ntop(socket.AF_INET6, data[8:24])
        dip = socket.inet_ntop(socket.AF_INET6, data[24:40])
        end = min(len(data), 40 + plen if plen else len(data))
        payload = data[40:end]
        hops = 0
        while nxt in (0, 43, 60) and hops < 4:
            hops += 1
            if len(payload) < 8:
                return
            nxt = payload[0]
            hlen = (payload[1] + 1) * 8
            payload = payload[hlen:]
        self.handle_transport(nxt, payload, ts, size, sip, dip)

    def handle_transport(self, proto, payload, ts, size, sip, dip):
        if proto == 6:  # TCP
            if len(payload) < 20:
                return
            sport, dport, seq, ack = struct.unpack_from(">HHII", payload, 0)
            doff = ((payload[12] >> 4) & 0x0F) * 4
            if doff < 20 or doff > len(payload):
                doff = 20
            key, f = self.record_flow("TCP", sip, sport, dip, dport, size, ts)
            if f is None:
                return
            tcp_payload = payload[doff:]
            if (dport in (80, 8080) or sport in (80, 8080)) and tcp_payload:
                self.parse_http(tcp_payload, ts, sip, sport, dip, dport, key)
        elif proto == 17:  # UDP
            if len(payload) < 8:
                return
            sport, dport, ulen, csum = struct.unpack_from(">HHHH", payload, 0)
            self.record_flow("UDP", sip, sport, dip, dport, size, ts)
            udp_payload = payload[8:min(len(payload), ulen if ulen >= 8 else len(payload))]
            if (sport == 53 or dport == 53) and udp_payload:
                self.parse_dns(udp_payload, ts, sip, sport, dip, dport)
        elif proto == 1 or proto == 58:  # ICMP / ICMPv6
            self.record_flow("ICMP" if proto == 1 else "ICMPv6", sip, 0, dip, 0, size, ts)

    def handle_frame(self, linktype, frame, ts, size):
        self.packet_count += 1
        self.total_bytes += size
        if self.first_ts is None or ts < self.first_ts:
            self.first_ts = ts
        if self.last_ts is None or ts > self.last_ts:
            self.last_ts = ts
        if linktype == 1:  # Ethernet
            if len(frame) < 14:
                return
            etype = struct.unpack_from(">H", frame, 12)[0]
            off = 14
            while etype in (0x8100, 0x88A8) and len(frame) >= off + 4:
                etype = struct.unpack_from(">H", frame, off + 2)[0]
                off += 4
            if etype == 0x0800:
                self.handle_ipv4(frame[off:], ts, size)
            elif etype == 0x86DD:
                self.handle_ipv6(frame[off:], ts, size)
            else:
                self.skipped_non_ip += 1
        elif linktype == 101:  # raw IP
            if frame:
                if (frame[0] >> 4) == 4:
                    self.handle_ipv4(frame, ts, size)
                elif (frame[0] >> 4) == 6:
                    self.handle_ipv6(frame, ts, size)
        elif linktype == 0:  # loopback null
            if len(frame) >= 4:
                fam = struct.unpack_from("<I", frame, 0)[0]
                if fam == 2:
                    self.handle_ipv4(frame[4:], ts, size)
                elif fam in (10, 24, 28, 30):
                    self.handle_ipv6(frame[4:], ts, size)
        elif linktype == 113:  # Linux SLL
            if len(frame) >= 16:
                proto = struct.unpack_from(">H", frame, 14)[0]
                if proto == 0x0800:
                    self.handle_ipv4(frame[16:], ts, size)
                elif proto == 0x86DD:
                    self.handle_ipv6(frame[16:], ts, size)
        else:
            self.skipped_non_ip += 1

    def emit_flows(self):
        for key in self.flow_order:
            f = self.flows[key]
            dur = max(0.0, f["end_ts"] - f["start_ts"])
            attrs = {
                "proto": f["proto"],
                "src_ip": f["src_ip"], "src_port": f["src_port"],
                "dst_ip": f["dst_ip"], "dst_port": f["dst_port"],
                "packets": f["packets"], "bytes": f["bytes"],
                "start_time": iso_ts(f["start_ts"], 0),
                "end_time": iso_ts(f["end_ts"], 0),
                "duration_ms": round(dur * 1000.0, 3),
            }
            self.ctx.entity("flow_event", f["id"], attrs,
                            "5tuple:%s:%d-%s:%d" % (f["src_ip"], f["src_port"], f["dst_ip"], f["dst_port"]),
                            "packet-header-aggregate", 0.95, "parsed",
                            iso_ts(f["start_ts"], 0), "%.6f" % f["start_ts"])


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
        fmt = None
        linktype = 1
        recs = []
        fmeta = {}
        try:
            if data[:4] == b"\x0a\x0d\x0d\x0a":
                fmt = "pcapng"
                ng_recs, ngmeta = parse_pcapng_blocks(data)
                for item in ng_recs:
                    recs.append({"ts": item[0], "size": item[1], "frame": item[2], "linktype": item[3]})
                fmeta = ngmeta
                if not fmeta.get("interfaces"):
                    ctx.partial = True
                    ctx.notes.append("pcapng 未发现 IDB 接口块")
            else:
                fmt, linktype, precs, fmeta = parse_pcap_records(data)
                for item in precs:
                    recs.append({"ts": item[0], "size": item[1], "frame": item[2], "linktype": linktype})
        except Exception as e:
            ctx.fail("E_BAD_INPUT", "不是有效的 pcap/pcapng 文件: %s" % e)
            return 2
        ctx.meta(fmt, {"link_type": linktype, "file_meta": fmeta})
        az = Analyzer(ctx)
        for r in recs:
            try:
                az.handle_frame(r["linktype"], r["frame"], r["ts"], r["size"])
            except Exception:
                ctx.partial = True
                continue
        az.flush_pending_http()
        az.emit_flows()
        if az.skipped_non_ip:
            ctx.notes.append("跳过 %d 个非 IP 帧" % az.skipped_non_ip)
        ctx.summary(
            limitations=[
                "未解密 TLS/HTTPS（仅统计 flow）",
                "未做完整 TCP 流重组（HTTP 按单包载荷摘要）",
                "仅识别 80/8080 明文 HTTP",
                "pcapng 仅支持最小 SHB/IDB/EPB 块",
            ],
            extra={
                "format": fmt,
                "packets": az.packet_count,
                "bytes": az.total_bytes,
                "flows": len(az.flows),
                "dns_events": az.dns_count,
                "http_events": az.http_count,
                "first_time": iso_ts(az.first_ts, 0) if az.first_ts else "",
                "last_time": iso_ts(az.last_ts, 0) if az.last_ts else "",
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
        sys.stderr.write("usage: pcap_parser.py --job <job.json> --out <out.ndjson>\n")
        return 2
    try:
        with open(job_path, "r", encoding="utf-8") as f:
            job = json.load(f)
    except Exception as e:
        sys.stderr.write("E_BAD_INPUT: job.json 读取失败: %s\n" % e)
        return 2
    rc = run(job, out_path)
    if rc == 2:
        sys.stderr.write("E_BAD_INPUT: pcap parse failed\n")
    elif rc == 3:
        sys.stderr.write("E_INTERNAL: pcap parse exception\n")
    return rc


if __name__ == "__main__":
    sys.exit(main())
