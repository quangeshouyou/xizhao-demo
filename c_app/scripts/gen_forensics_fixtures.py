#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成电子取证解析插件测试样本（5 类真实结构 + 错误样本）。

用法: python gen_forensics_fixtures.py <输出目录>
生成:
  sample.apk          最小 ZIP/APK：真实 AXML string pool + 元素块、最小 DEX 字符串/类表
  sample.pcap         经典 pcap：DNS query/response + HTTP GET/200 + 第二个 UDP 流
  sample.pcapng       最小 pcapng（SHB/IDB/EPB 含 DNS 查询）
  sample.evtx         最小 EVTX：ElfFile 头 + ElfChnk + 2 条记录 + 1 个坏 chunk
  sample.ab           未加密 Android AB 备份（tar.gz 内含 accounts.xml）
  sample_encrypted.ab 加密 AB 备份（应返回 E_ENCRYPTED）
  sample.ufdr         zip + report.xml（device/account/message/call/contact/file/location/event + 未知节点）
  sample_ios.zip      iOS 备份 zip（Info.plist/Manifest.plist/Manifest.db + 文件）
  bad.apk / bad.evtx / bad.ab / bad.ufdr / bad.pcap  错误样本（应返回 E_BAD_INPUT）
"""
import datetime
import gzip
import hashlib
import io
import json
import os
import plistlib
import socket
import sqlite3
import struct
import sys
import tarfile
import tempfile
import zipfile


# ---------------- APK ----------------

def build_axml():
    strings = []

    def sidx(s):
        if s not in strings:
            strings.append(s)
        return strings.index(s)

    # (name, [(attr_name, kind, value)])
    elements = [
        ("manifest", [("package", "str", "com.example.demo"),
                      ("versionCode", "int", 7),
                      ("versionName", "str", "1.2.3")]),
        ("uses-sdk", [("minSdkVersion", "int", 24), ("targetSdkVersion", "int", 33)]),
        ("uses-permission", [("name", "str", "android.permission.INTERNET")]),
        ("uses-permission", [("name", "str", "android.permission.CAMERA")]),
        ("application", [("label", "str", "Demo")]),
        ("activity", [("name", "str", ".MainActivity")]),
    ]
    # 预注册字符串
    sidx("")
    for ename, attrs in elements:
        sidx(ename)
        for an, kind, val in attrs:
            sidx(an)
            if kind == "str":
                sidx(str(val))
    # 字符串池
    sp_data = bytearray()
    offsets = []
    for s in strings:
        offsets.append(len(sp_data))
        b = s.encode("utf-8")
        # utf16len 与 utf8len 均 < 0x80
        sp_data.append(len(s) & 0xFF)
        sp_data.append(len(b) & 0xFF)
        sp_data += b
        sp_data.append(0)
    while len(sp_data) % 4:
        sp_data.append(0)
    sp_header_size = 28
    sp_size = sp_header_size + 4 * len(strings) + len(sp_data)
    sp_chunk = bytearray()
    sp_chunk += struct.pack("<HHI", 0x0001, sp_header_size, sp_size)
    sp_chunk += struct.pack("<IIIII", len(strings), 0, 0x100,
                            sp_header_size + 4 * len(strings), 0)
    for o in offsets:
        sp_chunk += struct.pack("<I", o)
    sp_chunk += sp_data
    assert len(sp_chunk) == sp_size, (len(sp_chunk), sp_size)

    chunks = bytearray()
    for ename, attrs in elements:
        n = len(attrs)
        csize = 16 + 20 + 20 * n
        chunks += struct.pack("<HHI", 0x0102, 16, csize)
        chunks += struct.pack("<II", 1, 0xFFFFFFFF)  # lineNumber, comment
        chunks += struct.pack("<IIHHHHHH", 0xFFFFFFFF, sidx(ename), 20, 20, n, 0, 0, 0)
        for an, kind, val in attrs:
            if kind == "str":
                vi = sidx(str(val))
                chunks += struct.pack("<IIIHBBI", 0xFFFFFFFF, sidx(an), vi, 8, 0, 0x03, vi)
            else:
                chunks += struct.pack("<IIIHBBI", 0xFFFFFFFF, sidx(an), 0xFFFFFFFF, 8, 0, 0x10, int(val))
        # 闭合空元素
        chunks += struct.pack("<HHI", 0x0103, 16, 24)
        chunks += struct.pack("<IIII", 1, 0xFFFFFFFF, 0xFFFFFFFF, sidx(ename))
    total = 8 + len(sp_chunk) + len(chunks)
    out = bytearray()
    out += struct.pack("<HHI", 0x0003, 8, total)
    out += sp_chunk
    out += chunks
    return bytes(out)


def build_dex():
    strings = [
        "Lcom/example/demo/MainActivity;",
        "Lcom/example/demo/Util;",
        "Ljava/lang/Object;",
        "hello-dex-string",
        "onCreate",
    ]
    types = [0, 1, 2]
    classes = [(0, 1, 2), (1, 1, 2)]
    header_size = 112
    string_ids_off = header_size
    type_ids_off = string_ids_off + 4 * len(strings)
    class_defs_off = type_ids_off + 4 * len(types)
    data_off = class_defs_off + 32 * len(classes)
    data = bytearray()
    offsets = []
    for s in strings:
        offsets.append(data_off + len(data))
        b = s.encode("utf-8")
        # uleb128 utf16_size（均为 < 128）
        data.append(len(s) & 0xFF)
        data += b
        data.append(0)
    file_size = data_off + len(data)
    hdr = bytearray(header_size)
    hdr[0:8] = b"dex\n035\x00"
    struct.pack_into("<I", hdr, 32, file_size)
    struct.pack_into("<I", hdr, 36, header_size)
    struct.pack_into("<I", hdr, 40, 0x12345678)
    struct.pack_into("<I", hdr, 56, len(strings))
    struct.pack_into("<I", hdr, 60, string_ids_off)
    struct.pack_into("<I", hdr, 64, len(types))
    struct.pack_into("<I", hdr, 68, type_ids_off)
    struct.pack_into("<I", hdr, 96, len(classes))
    struct.pack_into("<I", hdr, 100, class_defs_off)
    struct.pack_into("<I", hdr, 104, len(data))
    struct.pack_into("<I", hdr, 108, data_off)
    out = bytearray()
    out += hdr
    for o in offsets:
        out += struct.pack("<I", o)
    for t in types:
        out += struct.pack("<I", t)
    for cidx, access, sup in classes:
        out += struct.pack("<IIIIIIII", cidx, access, sup, 0, 0xFFFFFFFF, 0, 0, 0)
    out += data
    assert len(out) == file_size, (len(out), file_size)
    return bytes(out)


def make_apk(path):
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("AndroidManifest.xml", build_axml())
        zf.writestr("classes.dex", build_dex())
        zf.writestr("META-INF/MANIFEST.MF", "Manifest-Version: 1.0\nCreated-By: fixture\n")
        zf.writestr("res/raw/note.txt", "apk resource note")
        zf.writestr("lib/arm64-v8a/libdemo.so", b"\x7fELF fake shared object")


# ---------------- PCAP ----------------

def ip4_bytes(ip):
    return socket.inet_aton(ip)


def eth_frame(payload, ethertype=0x0800):
    dst = b"\x02\x00\x00\x00\x00\x02"
    src = b"\x02\x00\x00\x00\x00\x01"
    return dst + src + struct.pack(">H", ethertype) + payload


def ipv4_packet(proto, src, dst, payload):
    total = 20 + len(payload)
    hdr = struct.pack(">BBHHHBBH4s4s", 0x45, 0, total, 0x1234, 0x4000, 64, proto, 0,
                      ip4_bytes(src), ip4_bytes(dst))
    return hdr + payload


def tcp_segment(sport, dport, payload, flags=0x18, seq=1, ack=1):
    hdr = struct.pack(">HHIIBBHHH", sport, dport, seq, ack, 0x50, flags, 65535, 0, 0)
    return hdr + payload


def udp_segment(sport, dport, payload):
    return struct.pack(">HHHH", sport, dport, 8 + len(payload), 0) + payload


def dns_query_packet(txid, qname, qtype=1):
    q = bytearray()
    q += struct.pack(">HHHHHH", txid, 0x0100, 1, 0, 0, 0)
    for lab in qname.split("."):
        b = lab.encode("ascii")
        q.append(len(b))
        q += b
    q.append(0)
    q += struct.pack(">HH", qtype, 1)
    return bytes(q)


def dns_response_packet(txid, qname, answer_ip="93.184.216.34"):
    q = bytearray()
    q += struct.pack(">HHHHHH", txid, 0x8180, 1, 1, 0, 0)
    for lab in qname.split("."):
        b = lab.encode("ascii")
        q.append(len(b))
        q += b
    q.append(0)
    q += struct.pack(">HH", 1, 1)
    q += b"\xc0\x0c" + struct.pack(">HHIH", 1, 1, 60, 4) + socket.inet_aton(answer_ip)
    return bytes(q)


def pcap_frames():
    frames = []
    # 1) DNS query
    dq = dns_query_packet(0x1234, "example.com")
    f1 = eth_frame(ipv4_packet(17, "192.168.1.10", "8.8.8.8",
                               udp_segment(54321, 53, dq)))
    frames.append((1700000000, 123456, f1))
    # 2) DNS response
    dr = dns_response_packet(0x1234, "example.com")
    f2 = eth_frame(ipv4_packet(17, "8.8.8.8", "192.168.1.10",
                               udp_segment(53, 54321, dr)))
    frames.append((1700000000, 223456, f2))
    # 3) HTTP request
    req = (b"GET /index.html HTTP/1.1\r\nHost: example.com\r\n"
           b"User-Agent: ForensicsFixture/1.0\r\n\r\n")
    f3 = eth_frame(ipv4_packet(6, "192.168.1.10", "93.184.216.34",
                               tcp_segment(50000, 80, req)))
    frames.append((1700000001, 10000, f3))
    # 4) HTTP response
    resp = b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello"
    f4 = eth_frame(ipv4_packet(6, "93.184.216.34", "192.168.1.10",
                               tcp_segment(80, 50000, resp)))
    frames.append((1700000001, 150000, f4))
    # 5) 第二个 UDP 流
    f5 = eth_frame(ipv4_packet(17, "192.168.1.10", "192.168.1.20",
                               udp_segment(50001, 9999, b"ping-payload")))
    frames.append((1700000002, 500000, f5))
    return frames


def make_pcap(path):
    frames = pcap_frames()
    out = bytearray()
    out += struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1)
    for sec, usec, fr in frames:
        out += struct.pack("<IIII", sec, usec, len(fr), len(fr))
        out += fr
    with open(path, "wb") as f:
        f.write(out)


def make_pcapng(path):
    frames = pcap_frames()
    fr = frames[0][2]          # 仅放 DNS 查询帧
    sec, usec = 1700000000, 123456
    raw_ts = sec * 1000000 + usec
    bs = bytearray()
    # SHB
    shb = struct.pack("<II", 0x0A0D0D0A, 28) + struct.pack("<IHHq", 0x1A2B3C4D, 1, 0, -1) + struct.pack("<I", 28)
    bs += shb
    # IDB
    bs += struct.pack("<IIHHII", 1, 20, 1, 0, 65535, 20)
    # EPB
    data = fr + b"\x00" * ((4 - len(fr) % 4) % 4)
    total = 32 + len(data)
    epb = struct.pack("<IIIIIII", 6, total, 0, raw_ts >> 32, raw_ts & 0xFFFFFFFF,
                      len(fr), len(fr)) + data + struct.pack("<I", total)
    bs += epb
    with open(path, "wb") as f:
        f.write(bs)


# ---------------- EVTX ----------------

def filetime_from_epoch(epoch):
    return int((epoch + 11644473600.0) * 10000000.0)


def build_evtx_record(record_id, epoch, strings):
    ft = filetime_from_epoch(epoch)
    blob = bytearray(b"\x0f\x01\x01\x00")
    for s in strings:
        blob += s.encode("utf-16-le") + b"\x00\x00"
    blob += b"\x00\x00"
    if len(blob) % 2:
        blob += b"\x00"
    size = 24 + len(blob)
    rec = struct.pack("<IIQQ", 0x00002A2A, size, record_id, ft) + bytes(blob)
    return rec


def make_evtx(path, with_bad_chunk=True):
    header = bytearray(4096)
    header[0:8] = b"ElfFile\x00"
    struct.pack_into("<QQQ", header, 8, 0, 0, 3)
    struct.pack_into("<I", header, 32, 128)
    struct.pack_into("<HH", header, 36, 1, 3)
    struct.pack_into("<H", header, 40, 4096)
    struct.pack_into("<H", header, 42, 2 if with_bad_chunk else 1)
    chunk = bytearray(65536)
    chunk[0:8] = b"ElfChnk\x00"
    struct.pack_into("<QQQQ", chunk, 8, 1, 2, 100, 101)
    p = 512
    rec1 = build_evtx_record(100, 1714557600, [
        "EventID", "4624", "TimeCreated", "2024-05-01T10:00:00Z",
        "Channel", "Security", "Computer", "WIN-TEST01",
        "Provider", "Microsoft-Windows-Security-Auditing", "Level", "4",
        "EventData", "TargetUserName", "alice", "LogonType", "3",
    ])
    rec2 = build_evtx_record(101, 1714557660, [
        "EventID", "4625", "TimeCreated", "2024-05-01T10:01:00Z",
        "Channel", "System", "Computer", "WIN-TEST01",
        "Provider", "Microsoft-Windows-Security-Auditing", "Level", "3",
        "EventData", "TargetUserName", "bob", "Status", "0xc000006d",
    ])
    chunk[p:p + len(rec1)] = rec1
    p += len(rec1)
    chunk[p:p + len(rec2)] = rec2
    out = bytearray()
    out += header
    out += chunk
    if with_bad_chunk:
        out += b"\x00" * 65536
    with open(path, "wb") as f:
        f.write(out)


# ---------------- Android AB ----------------

def make_tar_bytes(entries):
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w") as tf:
        for name, data in entries:
            ti = tarfile.TarInfo(name=name)
            ti.size = len(data)
            ti.mtime = 1714557600
            tf.addfile(ti, io.BytesIO(data))
    return buf.getvalue()


def make_ab(path):
    entries = [
        ("apps/com.example.demo/files/note.txt", b"hello from android backup\n"),
        ("apps/com.example.demo/shared_prefs/prefs.xml",
         b"<?xml version='1.0'?><map><string name='k'>v</string></map>"),
        ("apps/com.android.providers.contacts/accounts.xml",
         b'<?xml version="1.0" encoding="utf-8"?><accounts>'
         b'<account name="alice@example.com" type="com.google"/>'
         b'<account name="bob@example.com" type="com.google"/></accounts>'),
        ("shared/0/other.bin", b"\x00\x01\x02\x03"),
    ]
    tar_bytes = make_tar_bytes(entries)
    payload = gzip.compress(tar_bytes)
    data = b"ANDROID BACKUP\n5\n1\nnone\n" + payload
    with open(path, "wb") as f:
        f.write(data)


def make_ab_encrypted(path):
    data = b"ANDROID BACKUP\n5\n1\nAES-256\n" + b"ENCRYPTED-DATA-NOT-DECODABLE" * 4
    with open(path, "wb") as f:
        f.write(data)


# ---------------- UFDR ----------------

REPORT_XML = """<?xml version="1.0" encoding="UTF-8"?>
<report version="1.0">
  <devices>
    <device id="DEV-001" manufacturer="TestPhone" model="TP-1">
      <name>Demo Device</name>
      <os>Android 13</os>
    </device>
  </devices>
  <accounts>
    <account id="ACC-001">
      <username>alice@example.com</username>
      <service>email</service>
    </account>
  </accounts>
  <messages>
    <message id="MSG-001" from="alice@example.com" to="bob@example.com" timestamp="2024-05-01T10:20:30Z">
      <body>Hello Bob</body>
    </message>
  </messages>
  <calls>
    <call id="CALL-001" from="13800000000" to="13900000000" timestamp="2024-05-01T11:00:00Z">
      <duration>65</duration>
    </call>
  </calls>
  <contacts>
    <contact id="CON-001">
      <name>Bob</name>
      <phone>13900000000</phone>
      <email>bob@example.com</email>
    </contact>
  </contacts>
  <files>
    <file id="FILE-001">
      <name>note.txt</name>
      <size>12</size>
    </file>
  </files>
  <locations>
    <location id="LOC-001" timestamp="2024-05-01T12:00:00Z">
      <lat>39.9042</lat>
      <lon>116.4074</lon>
    </location>
  </locations>
  <events>
    <event id="EVT-001" timestamp="2024-05-01T13:00:00Z">
      <description>Login</description>
    </event>
  </events>
  <custom>
    <weirdnode code="X1">unknown value</weirdnode>
  </custom>
</report>
"""


def make_ufdr(path):
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("report.xml", REPORT_XML.encode("utf-8"))
        zf.writestr("attachments/note.txt", "attachment content")


# ---------------- iOS backup zip ----------------

def make_ios_zip(path):
    info = {
        "Device Name": "iPhone Test",
        "Product Type": "iPhone14,5",
        "Product Version": "17.4",
        "Serial Number": "SN123456",
        "Unique Identifier": "00008110-0000000000000001",
        "IMEI": "123456789012345",
        "Phone Number": "+8613800000000",
        "Last Backup Date": datetime.datetime(2024, 5, 1, 10, 0, 0),
    }
    manifest = {
        "IsEncrypted": False,
        "Version": "10.0",
        "Lockdown": {
            "DeviceName": "iPhone Test",
            "ProductType": "iPhone14,5",
            "ProductVersion": "17.4",
            "SerialNumber": "SN123456",
            "UniqueDeviceID": "00008110-0000000000000001",
        },
    }
    accounts_plist = {
        "Accounts": [
            {"AccountIdentifier": "alice@icloud.com", "AccountDescription": "iCloud"}
        ]
    }
    tmpd = tempfile.mkdtemp(prefix="iosdb_")
    dbp = os.path.join(tmpd, "Manifest.db")
    con = sqlite3.connect(dbp)
    con.execute("CREATE TABLE Files(fileID TEXT, domain TEXT, relativePath TEXT, flags INTEGER)")
    rows = [
        ("aabbccddeeff00112233445566778899aabbccdd", "AppDomain-com.example.app",
         "Documents/data.txt", 1),
        ("bbccddeeff00112233445566778899aabbccddee", "HomeDomain",
         "Library/Accounts/Accounts3.plist", 1),
        ("ccddeeff00112233445566778899aabbccddeeff", "CameraRollDomain",
         "Media/DCIM/100APPLE/IMG_0001.JPG", 1),
    ]
    con.executemany("INSERT INTO Files VALUES(?,?,?,?)", rows)
    con.commit()
    con.close()
    with open(dbp, "rb") as f:
        db_bytes = f.read()
    os.remove(dbp)
    os.rmdir(tmpd)

    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("Info.plist", plistlib.dumps(info))
        zf.writestr("Manifest.plist", plistlib.dumps(manifest))
        zf.writestr("Manifest.db", db_bytes)
        zf.writestr("aa/aabbccddeeff00112233445566778899aabbccdd", b"hello ios backup")
        zf.writestr("bb/bbccddeeff00112233445566778899aabbccddee", plistlib.dumps(accounts_plist))
        zf.writestr("cc/ccddeeff00112233445566778899aabbccddeeff", b"\xff\xd8\xff\xe0 fake jpg")


def main():
    if len(sys.argv) < 2:
        out_dir = tempfile.mkdtemp(prefix="forensics_fixtures_")
    else:
        out_dir = sys.argv[1]
    os.makedirs(out_dir, exist_ok=True)
    made = []

    def out(name):
        p = os.path.join(out_dir, name)
        made.append(p)
        return p

    make_apk(out("sample.apk"))
    make_pcap(out("sample.pcap"))
    make_pcapng(out("sample.pcapng"))
    make_evtx(out("sample.evtx"), with_bad_chunk=True)
    make_evtx(out("sample_clean.evtx"), with_bad_chunk=False)
    make_ab(out("sample.ab"))
    make_ab_encrypted(out("sample_encrypted.ab"))
    make_ufdr(out("sample.ufdr"))
    make_ios_zip(out("sample_ios.zip"))

    # 错误样本
    with open(out("bad.apk"), "wb") as f:
        f.write(b"this is not a zip apk file")
    with open(out("bad.pcap"), "wb") as f:
        f.write(b"not a pcap at all" * 8)
    with open(out("bad.evtx"), "wb") as f:
        f.write(b"not an evtx file" * 300)
    with open(out("bad.ab"), "wb") as f:
        f.write(b"random backup bytes without header" * 10)
    with zipfile.ZipFile(out("bad.ufdr"), "w") as zf:
        zf.writestr("readme.txt", "no report.xml here")

    info = {"out_dir": out_dir, "files": made}
    print(json.dumps(info, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
