#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
pcap_summary —— 经典 PCAP 流量摘要工具（digital-forensics-kit）
================================================================

功能：
  - 解析经典 PCAP（libpcap）文件：magic 0xa1b2c3d4 / 0xd4c3b2a1（微秒），
    同时兼容纳秒版本 0xa1b23c4d / 0x4d3cb2a1；支持大小端。
  - 链路类型：Ethernet II（linktype=1，含 802.1Q VLAN 标签）、Raw IP（101）、Linux SLL（113）。
  - 网络/传输层：IPv4 的 TCP / UDP / ICMP 统计端口；基础 IPv6（无扩展头）与 ARP 计数。
  - 输出：包总数、时间起止、协议分布、Top IP 会话（src→dst 计数）、Top 端口。
  - PCAPNG（pcapng）格式会返回明确的“不支持”错误提示。
  - --make-sample 生成一个含 TCP/UDP/ICMP 的小示例 pcap，供测试与演示。
  - 仅作流量概览，不解析应用层载荷，不重构 TCP 流。

CLI：
    python tools/pcap_summary.py --input capture.pcap [--top-n 10] [--output-json out.json]
    python tools/pcap_summary.py --make-sample sample.pcap

可被 import：from pcap_summary import summarize_pcap, make_sample_pcap
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import socket
import struct
import sys
from collections import Counter
from datetime import datetime, timezone

# magic（文件前 4 字节）→ (字节序, 时间戳小数部分的单位：每秒 10^6 或 10^9)
PCAP_MAGICS = {
    b"\xd4\xc3\xb2\xa1": ("<", 6),   # 0xa1b2c3d4 小端，微秒
    b"\xa1\xb2\xc3\xd4": (">", 6),   # 0xa1b2c3d4 大端，微秒
    b"\x4d\x3c\xb2\xa1": ("<", 9),   # 0xa1b23c4d 小端，纳秒
    b"\xa1\xb2\x3c\x4d": (">", 9),   # 0xa1b23c4d 大端，纳秒
}
PCAPNG_MAGIC = b"\x0a\x0d\x0d\x0a"
LINKTYPE_NAMES = {1: "Ethernet", 101: "Raw IP", 113: "Linux SLL"}


# ---------------------------------------------------------------------------
# 工具函数
# ---------------------------------------------------------------------------

def _ip4_str(raw):
    return "%d.%d.%d.%d" % (raw[0], raw[1], raw[2], raw[3])


def _ip6_str(raw):
    """将 16 字节 IPv6 地址压缩为标准文本表示。"""
    return socket.inet_ntop(socket.AF_INET6, raw)


def _ts_to_iso(ts):
    """Unix 时间戳（float）→ UTC ISO 字符串（毫秒精度）。"""
    dt = datetime.fromtimestamp(ts, tz=timezone.utc)
    return dt.strftime("%Y-%m-%dT%H:%M:%S") + ".%03dZ" % (dt.microsecond // 1000)


def _parse_transport(proto, l4):
    """解析传输层头部，返回 (协议名, src_port, dst_port)。"""
    if proto == 6:  # TCP
        if len(l4) >= 4:
            return "TCP", struct.unpack("!HH", l4[:4])[0], struct.unpack("!HH", l4[:4])[1]
        return "TCP", None, None
    if proto == 17:  # UDP
        if len(l4) >= 4:
            sp, dp = struct.unpack("!HH", l4[:4])
            return "UDP", sp, dp
        return "UDP", None, None
    if proto == 1:  # ICMP
        return "ICMP", None, None
    return "IPv4-其他(proto=%d)" % proto, None, None


def parse_packet(data, linktype):
    """解析单个数据包，返回 dict：
        {"protocol", "src", "dst", "src_port", "dst_port"} 或 None（无法解析/非 IP）。
    """
    # 1) 链路层：提取 EtherType 与网络层起点
    if linktype == 1:  # Ethernet II
        if len(data) < 14:
            return None
        ethertype = struct.unpack("!H", data[12:14])[0]
        off = 14
        # 剥离 802.1Q / QinQ VLAN 标签
        while ethertype in (0x8100, 0x88A8, 0x9100):
            if len(data) < off + 4:
                return None
            ethertype = struct.unpack("!H", data[off + 2:off + 4])[0]
            off += 4
        l3 = data[off:]
    elif linktype == 101:  # Raw IP
        if not data:
            return None
        ver = data[0] >> 4
        ethertype = 0x0800 if ver == 4 else (0x86DD if ver == 6 else 0)
        l3 = data
    elif linktype == 113:  # Linux SLL（16 字节头部，协议类型在 14..16）
        if len(data) < 16:
            return None
        ethertype = struct.unpack("!H", data[14:16])[0]
        l3 = data[16:]
    else:
        return None

    if ethertype == 0x0806:  # ARP
        return {"protocol": "ARP", "src": None, "dst": None, "src_port": None, "dst_port": None}
    if ethertype == 0x86DD:  # IPv6（无扩展头的基础解析）
        if len(l3) < 40:
            return None
        nh = l3[6]
        src = _ip6_str(l3[8:24])
        dst = _ip6_str(l3[24:40])
        proto_name, sp, dp = _parse_transport(nh, l3[40:])
        if proto_name.startswith("IPv4-其他"):
            proto_name = "IPv6-其他(nh=%d)" % nh
        return {"protocol": proto_name, "src": src, "dst": dst, "src_port": sp, "dst_port": dp}
    if ethertype != 0x0800:  # 非 IPv4
        return {"protocol": "其他(ethertype=0x%04x)" % ethertype, "src": None, "dst": None,
                "src_port": None, "dst_port": None}

    # 2) IPv4
    if len(l3) < 20:
        return None
    ver_ihl = l3[0]
    if (ver_ihl >> 4) != 4:
        return None
    ihl = (ver_ihl & 0x0F) * 4
    if ihl < 20 or len(l3) < ihl:
        return None
    proto = l3[9]
    src = _ip4_str(l3[12:16])
    dst = _ip4_str(l3[16:20])
    total_len = struct.unpack("!H", l3[2:4])[0]
    end = min(len(l3), total_len) if total_len >= ihl else len(l3)
    l4 = l3[ihl:end]
    proto_name, sp, dp = _parse_transport(proto, l4)
    return {"protocol": proto_name, "src": src, "dst": dst, "src_port": sp, "dst_port": dp}


# ---------------------------------------------------------------------------
# PCAP 摘要
# ---------------------------------------------------------------------------

def summarize_pcap(path, top_n=10):
    """读取经典 PCAP 文件并返回摘要 dict；格式不支持或损坏时抛出 ValueError。"""
    abs_path = os.path.abspath(path)
    if not os.path.isfile(abs_path):
        raise ValueError("文件不存在: %s" % abs_path)

    with open(abs_path, "rb") as fh:
        raw_all = fh.read()
    file_size = len(raw_all)
    file_sha256 = hashlib.sha256(raw_all).hexdigest()

    if file_size < 24:
        raise ValueError("文件过短（%d 字节），不是有效的 PCAP 文件" % file_size)
    magic_bytes = raw_all[:4]
    if magic_bytes == PCAPNG_MAGIC:
        raise ValueError(
            "检测到 PCAPNG（pcapng）格式，本工具仅支持经典 PCAP（magic 0xa1b2c3d4 / 0xd4c3b2a1）。"
            "请先用 Wireshark/editcap 转换：editcap -F pcap input.pcapng output.pcap"
        )
    if magic_bytes not in PCAP_MAGICS:
        raise ValueError(
            "未知的 PCAP magic 0x%s；仅支持经典 PCAP（0xa1b2c3d4 / 0xd4c3b2a1）" % magic_bytes.hex()
        )

    endian, frac_digits = PCAP_MAGICS[magic_bytes]
    magic, vmaj, vmin, thiszone, sigfigs, snaplen, linktype = struct.unpack(endian + "IHHiIII", raw_all[:24])
    frac_div = float(10 ** frac_digits)

    warnings = []
    protocols = Counter()
    conversations = Counter()
    ports = Counter()

    packet_count = 0
    first_ts = None
    last_ts = None
    off = 24
    truncated = False
    while off < file_size:
        if off + 16 > file_size:
            warnings.append("文件末尾存在不完整的包记录头（偏移 %d），已停止解析" % off)
            truncated = True
            break
        ts_sec, ts_frac, incl_len, orig_len = struct.unpack(endian + "IIII", raw_all[off:off + 16])
        off += 16
        if incl_len > 262144000:
            warnings.append("包长度异常（incl_len=%d，偏移 %d），已停止解析" % (incl_len, off - 16))
            truncated = True
            break
        if off + incl_len > file_size:
            warnings.append("包数据被截断（偏移 %d，需要 %d 字节，剩余 %d 字节），已停止解析"
                            % (off - 16, incl_len, file_size - off))
            truncated = True
            break
        pkt = raw_all[off:off + incl_len]
        off += incl_len
        packet_count += 1

        ts = ts_sec + (ts_frac / frac_div)
        if first_ts is None or ts < first_ts:
            first_ts = ts
        if last_ts is None or ts > last_ts:
            last_ts = ts

        info = parse_packet(pkt, linktype)
        if info is None:
            protocols["UNPARSED"] += 1
            continue
        proto = info["protocol"]
        protocols[proto] += 1
        if info["src"] and info["dst"]:
            conversations[(info["src"], info["dst"])] += 1
        # Top 端口：同一包内源端口与目的端口各计一次（相同则只计一次）
        seen_ports = set()
        for p in (info["src_port"], info["dst_port"]):
            if p is not None and p not in seen_ports:
                seen_ports.add(p)
                ports[(proto, p)] += 1

    top_n = max(1, int(top_n))
    top_conversations = [
        {"src": k[0], "dst": k[1], "packets": v}
        for k, v in sorted(conversations.items(), key=lambda kv: (-kv[1], kv[0][0], kv[0][1]))[:top_n]
    ]
    top_ports = [
        {"port": k[1], "protocol": k[0], "packets": v}
        for k, v in sorted(ports.items(), key=lambda kv: (-kv[1], kv[0][1], kv[0][0]))[:top_n]
    ]

    result = {
        "tool": "pcap_summary",
        "file": abs_path,
        "file_size_bytes": file_size,
        "sha256": file_sha256,
        "format": "pcap",
        "magic": "0x%08x" % magic,
        "endianness": "little" if endian == "<" else "big",
        "timestamp_resolution": "microsecond" if frac_digits == 6 else "nanosecond",
        "version": "%d.%d" % (vmaj, vmin),
        "linktype": linktype,
        "linktype_name": LINKTYPE_NAMES.get(linktype, "unknown(%d)" % linktype),
        "packet_count": packet_count,
        "first_ts": _ts_to_iso(first_ts) if first_ts is not None else None,
        "last_ts": _ts_to_iso(last_ts) if last_ts is not None else None,
        "duration_seconds": round(last_ts - first_ts, 6) if first_ts is not None else None,
        "protocols": dict(sorted(protocols.items(), key=lambda kv: (-kv[1], kv[0]))),
        "top_conversations": top_conversations,
        "top_ports": top_ports,
        "truncated": truncated,
        "warnings": warnings + ["仅统计包头信息，未解析应用层载荷；定向会话按 src→dst 计数。"],
    }
    if linktype not in LINKTYPE_NAMES:
        result["warnings"].append("非预期链路类型 linktype=%d，仅做有限解析。" % linktype)
    return result


# ---------------------------------------------------------------------------
# 示例 PCAP 生成
# ---------------------------------------------------------------------------

def _checksum(data):
    """RFC 1071 互联网校验和。"""
    if len(data) % 2 == 1:
        data += b"\x00"
    total = 0
    for i in range(0, len(data), 2):
        total += (data[i] << 8) + data[i + 1]
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return (~total) & 0xFFFF


def _mac(text):
    return bytes(int(x, 16) for x in text.split(":"))


def _eth(src_mac, dst_mac, ethertype, payload):
    return dst_mac + src_mac + struct.pack("!H", ethertype) + payload


def _ipv4(src, dst, proto, payload, ident=1, ttl=64):
    src_b = socket.inet_aton(src)
    dst_b = socket.inet_aton(dst)
    total_len = 20 + len(payload)
    header = struct.pack("!BBHHHBBH4s4s", 0x45, 0, total_len, ident, 0x4000, ttl, proto, 0, src_b, dst_b)
    csum = _checksum(header)
    header = struct.pack("!BBHHHBBH4s4s", 0x45, 0, total_len, ident, 0x4000, ttl, proto, csum, src_b, dst_b)
    return header + payload


def _tcp(sport, dport, seq, ack, flags, payload=b""):
    offset_flags = (5 << 12) | flags
    header = struct.pack("!HHIIHHHH", sport, dport, seq, ack, offset_flags, 64240, 0, 0)
    return header + payload


def _udp(sport, dport, payload=b""):
    return struct.pack("!HHHH", sport, dport, 8 + len(payload), 0) + payload


def _icmp(icmp_type, code, ident, seq, payload=b""):
    body = struct.pack("!BBHHH", icmp_type, code, 0, ident, seq) + payload
    csum = _checksum(body)
    return struct.pack("!BBHHH", icmp_type, code, csum, ident, seq) + payload


def _build_sample_packets():
    """构造示例包列表 [(ts_sec, ts_usec, frame_bytes)]。"""
    client_mac = _mac("00:11:22:33:44:55")
    gw_mac = _mac("66:77:88:99:aa:bb")
    srv_mac = _mac("aa:bb:cc:dd:ee:ff")
    c_ip, s_ip, dns_ip, gw_ip = "192.168.1.10", "93.184.216.34", "8.8.8.8", "192.168.1.1"
    base = 1766110000  # 示例时间基准（UTC 2026-12-19 02:06:40）
    pkts = [
        # 1) TCP 三次握手（HTTPS）
        (base + 0, 0, _eth(client_mac, srv_mac, 0x0800, _ipv4(c_ip, s_ip, 6, _tcp(50000, 443, 1000, 0, 0x002)))),
        (base + 0, 12345, _eth(srv_mac, client_mac, 0x0800, _ipv4(s_ip, c_ip, 6, _tcp(443, 50000, 5000, 1001, 0x012)))),
        (base + 0, 24000, _eth(client_mac, srv_mac, 0x0800, _ipv4(c_ip, s_ip, 6, _tcp(50000, 443, 1001, 5001, 0x010)))),
        (base + 0, 50000, _eth(client_mac, srv_mac, 0x0800, _ipv4(c_ip, s_ip, 6, _tcp(50000, 443, 1001, 5001, 0x018, b"sample-tls-data")))),
        # 2) UDP DNS 查询与应答
        (base + 1, 0, _eth(client_mac, gw_mac, 0x0800, _ipv4(c_ip, dns_ip, 17, _udp(53553, 53, b"sample-dns-query")))),
        (base + 1, 50000, _eth(gw_mac, client_mac, 0x0800, _ipv4(dns_ip, c_ip, 17, _udp(53, 53553, b"sample-dns-answer")))),
        # 3) ICMP 回显请求与应答
        (base + 2, 0, _eth(client_mac, gw_mac, 0x0800, _ipv4(c_ip, gw_ip, 1, _icmp(8, 0, 1, 1, b"ping")))),
        (base + 2, 1000, _eth(gw_mac, client_mac, 0x0800, _ipv4(gw_ip, c_ip, 1, _icmp(0, 0, 1, 1, b"ping")))),
        # 4) 内网 HTTP 请求
        (base + 3, 0, _eth(client_mac, gw_mac, 0x0800, _ipv4(c_ip, gw_ip, 6, _tcp(50123, 80, 2000, 0, 0x018, b"GET / HTTP/1.1\r\n\r\n")))),
    ]
    return pkts


def make_sample_pcap(path, endian="little"):
    """生成一个含 TCP/UDP/ICMP 的小示例 PCAP 文件，返回生成包数量。"""
    if endian not in ("little", "big"):
        raise ValueError("endian 仅支持 little / big")
    e = "<" if endian == "little" else ">"
    pkts = _build_sample_packets()
    parent = os.path.dirname(os.path.abspath(path))
    if parent and not os.path.isdir(parent):
        os.makedirs(parent, exist_ok=True)
    with open(path, "wb") as fh:
        # 全局头：magic、v2.4、thiszone=0、sigfigs=0、snaplen=65535、linktype=1(Ethernet)
        fh.write(struct.pack(e + "IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1))
        for ts_sec, ts_usec, frame in pkts:
            fh.write(struct.pack(e + "IIII", ts_sec, ts_usec, len(frame), len(frame)))
            fh.write(frame)
    return len(pkts)


# ---------------------------------------------------------------------------
# 命令行入口
# ---------------------------------------------------------------------------

def build_parser():
    parser = argparse.ArgumentParser(
        prog="pcap_summary.py",
        description="经典 PCAP 流量摘要（包总数/时间起止/协议分布/Top 会话/Top 端口），支持 --make-sample",
    )
    parser.add_argument("--input", default=None, help="待分析的 PCAP 文件路径")
    parser.add_argument("--make-sample", default=None, metavar="OUT_PCAP",
                        help="生成示例 PCAP 到指定路径（例如 --make-sample sample.pcap）")
    parser.add_argument("--top-n", type=int, default=10, help="Top 会话/端口返回条数（默认 10）")
    parser.add_argument("--output-json", default=None, help="可选：结果 JSON 输出文件路径")
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    if not args.make_sample and not args.input:
        parser.error("需要 --input <pcap> 或 --make-sample <out.pcap>")

    if args.make_sample:
        try:
            n = make_sample_pcap(args.make_sample)
        except (ValueError, OSError) as exc:
            print(json.dumps({"tool": "pcap_summary", "error": str(exc)}, ensure_ascii=False), file=sys.stderr)
            return 1
        res = {"tool": "pcap_summary", "sample_created": True,
               "output": os.path.abspath(args.make_sample), "packet_count": n}
        print(json.dumps(res, ensure_ascii=False, indent=2))
        return 0

    try:
        result = summarize_pcap(args.input, top_n=args.top_n)
    except (ValueError, OSError) as exc:
        print(json.dumps({"tool": "pcap_summary", "error": str(exc)}, ensure_ascii=False), file=sys.stderr)
        return 1

    text = json.dumps(result, ensure_ascii=False, indent=2)
    if args.output_json:
        out_dir = os.path.dirname(os.path.abspath(args.output_json))
        if out_dir and not os.path.isdir(out_dir):
            os.makedirs(out_dir, exist_ok=True)
        with open(args.output_json, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text + "\n")
    print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
