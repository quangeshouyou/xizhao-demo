#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""digital-forensics-kit 四个工具的真实运行测试（纯标准库 unittest）。

运行：python tests/test_kit.py
"""

import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS_DIR = os.path.normpath(os.path.join(HERE, "..", "tools"))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

import file_hash  # noqa: E402
import pcap_summary  # noqa: E402
import archive_inventory  # noqa: E402
import timestamp_convert  # noqa: E402


def run_tool(tool_name, *args):
    script = os.path.join(TOOLS_DIR, tool_name)
    return subprocess.run(
        [sys.executable, script] + list(args),
        capture_output=True, text=True, encoding="utf-8",
    )


class KitTestBase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="dfk_test_")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)


# ---------------------------------------------------------------------------
# 1) file_hash
# ---------------------------------------------------------------------------

class TestFileHash(KitTestBase):
    def test_hash_matches_hashlib(self):
        data = "犀照数字取证测试 hello-2026".encode("utf-8") * 50000  # 约 1.9MB，跨多个分块
        path = os.path.join(self.tmp, "sample.bin")
        with open(path, "wb") as fh:
            fh.write(data)
        expect_sha = hashlib.sha256(data).hexdigest()
        expect_md5 = hashlib.md5(data).hexdigest()

        res = file_hash.hash_file(path)
        self.assertEqual(res["size_bytes"], len(data))
        self.assertEqual(res["sha256"], expect_sha)
        self.assertEqual(res["md5"], expect_md5)
        self.assertEqual(res["hashes"], {"sha256": expect_sha, "md5": expect_md5})
        self.assertEqual(res["name"], "sample.bin")
        self.assertEqual(res["tool"], "file_hash")
        self.assertTrue(res["modified_utc"].endswith("Z"))

    def test_only_sha256(self):
        path = os.path.join(self.tmp, "a.txt")
        with open(path, "wb") as fh:
            fh.write(b"abc")
        res = file_hash.hash_file(path, ["sha256"])
        self.assertEqual(res["sha256"], hashlib.sha256(b"abc").hexdigest())
        self.assertNotIn("md5", res)

    def test_cli_and_output_json(self):
        path = os.path.join(self.tmp, "cli.bin")
        with open(path, "wb") as fh:
            fh.write(b"forensics")
        out = os.path.join(self.tmp, "out", "hash.json")
        proc = run_tool("file_hash.py", "--input", path, "--output-json", out)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        data = json.loads(proc.stdout)
        self.assertEqual(data["sha256"], hashlib.sha256(b"forensics").hexdigest())
        self.assertEqual(data["size_bytes"], 9)
        self.assertTrue(os.path.exists(out))
        with open(out, "r", encoding="utf-8") as fh:
            saved = json.load(fh)
        self.assertEqual(saved["md5"], hashlib.md5(b"forensics").hexdigest())

    def test_missing_file_error(self):
        proc = run_tool("file_hash.py", "--input", os.path.join(self.tmp, "nope.bin"))
        self.assertEqual(proc.returncode, 1)
        err = json.loads(proc.stderr)
        self.assertIn("error", err)


# ---------------------------------------------------------------------------
# 2) pcap_summary
# ---------------------------------------------------------------------------

class TestPcapSummary(KitTestBase):
    def _check_sample_result(self, res):
        self.assertEqual(res["tool"], "pcap_summary")
        self.assertEqual(res["format"], "pcap")
        self.assertEqual(res["linktype"], 1)
        self.assertEqual(res["packet_count"], 9)
        self.assertEqual(res["protocols"].get("TCP"), 5)
        self.assertEqual(res["protocols"].get("UDP"), 2)
        self.assertEqual(res["protocols"].get("ICMP"), 2)
        self.assertEqual(res["duration_seconds"], 3.0)
        self.assertIsNotNone(res["first_ts"])
        self.assertIsNotNone(res["last_ts"])
        self.assertTrue(res["first_ts"] < res["last_ts"])
        # Top 会话：192.168.1.10 → 93.184.216.34 共 3 个包
        top = res["top_conversations"][0]
        self.assertEqual(top, {"src": "192.168.1.10", "dst": "93.184.216.34", "packets": 3})
        # Top 端口：443 与 50000 各 4 个包
        port_map = {(p["protocol"], p["port"]): p["packets"] for p in res["top_ports"]}
        self.assertEqual(port_map.get(("TCP", 443)), 4)
        self.assertEqual(port_map.get(("TCP", 50000)), 4)
        self.assertEqual(port_map.get(("UDP", 53)), 2)
        self.assertEqual(port_map.get(("UDP", 53553)), 2)
        self.assertEqual(port_map.get(("TCP", 80)), 1)

    def test_make_sample_and_summarize_little_endian(self):
        path = os.path.join(self.tmp, "sample_le.pcap")
        n = pcap_summary.make_sample_pcap(path, endian="little")
        self.assertEqual(n, 9)
        res = pcap_summary.summarize_pcap(path)
        self.assertEqual(res["endianness"], "little")
        self.assertEqual(res["timestamp_resolution"], "microsecond")
        self._check_sample_result(res)
        self.assertEqual(res["sha256"], hashlib.sha256(open(path, "rb").read()).hexdigest())

    def test_make_sample_and_summarize_big_endian(self):
        path = os.path.join(self.tmp, "sample_be.pcap")
        pcap_summary.make_sample_pcap(path, endian="big")
        with open(path, "rb") as fh:
            self.assertEqual(fh.read(4), b"\xa1\xb2\xc3\xd4")
        res = pcap_summary.summarize_pcap(path)
        self.assertEqual(res["endianness"], "big")
        self._check_sample_result(res)

    def test_cli_make_sample_and_analyze(self):
        pcap_path = os.path.join(self.tmp, "cli_sample.pcap")
        p1 = run_tool("pcap_summary.py", "--make-sample", pcap_path)
        self.assertEqual(p1.returncode, 0, p1.stderr)
        self.assertTrue(os.path.exists(pcap_path))
        out = os.path.join(self.tmp, "pcap.json")
        p2 = run_tool("pcap_summary.py", "--input", pcap_path, "--output-json", out)
        self.assertEqual(p2.returncode, 0, p2.stderr)
        data = json.loads(p2.stdout)
        self.assertEqual(data["packet_count"], 9)
        self.assertTrue(os.path.exists(out))
        with open(out, "r", encoding="utf-8") as fh:
            self.assertEqual(json.load(fh)["packet_count"], 9)

    def test_pcapng_rejected_with_hint(self):
        path = os.path.join(self.tmp, "ng.pcapng")
        with open(path, "wb") as fh:
            fh.write(b"\x0a\x0d\x0d\x0a" + b"\x00" * 60)
        with self.assertRaises(ValueError) as ctx:
            pcap_summary.summarize_pcap(path)
        self.assertIn("PCAPNG", str(ctx.exception))
        proc = run_tool("pcap_summary.py", "--input", path)
        self.assertEqual(proc.returncode, 1)
        self.assertIn("PCAPNG", json.loads(proc.stderr)["error"])

    def test_bad_magic_rejected(self):
        path = os.path.join(self.tmp, "bad.pcap")
        with open(path, "wb") as fh:
            fh.write(b"\xde\xad\xbe\xef" + b"\x00" * 40)
        with self.assertRaises(ValueError):
            pcap_summary.summarize_pcap(path)

    def test_truncated_packet_warning(self):
        path = os.path.join(self.tmp, "trunc.pcap")
        pcap_summary.make_sample_pcap(path)
        with open(path, "rb") as fh:
            data = fh.read()
        # 截掉最后 10 字节，使最后一个包不完整
        with open(path, "wb") as fh:
            fh.write(data[:-10])
        res = pcap_summary.summarize_pcap(path)
        self.assertEqual(res["packet_count"], 8)
        self.assertTrue(res["truncated"])
        self.assertTrue(any("截断" in w for w in res["warnings"]))


# ---------------------------------------------------------------------------
# 3) archive_inventory
# ---------------------------------------------------------------------------

class TestArchiveInventory(KitTestBase):
    def _make_apk_zip(self, path):
        files = {
            "AndroidManifest.xml": b"<manifest package=\"com.example.demo\"/>",
            "classes.dex": b"dex\n035\x00" + b"FAKE-DEX-CONTENT" * 10,
            "classes2.dex": b"dex\n035\x00" + b"SECOND-DEX" * 5,
            "lib/arm64-v8a/libdemo.so": b"\x7fELF" + b"ARM64-SO" * 20,
            "lib/armeabi-v7a/libdemo.so": b"\x7fELF" + b"ARM32-SO" * 20,
            "META-INF/MANIFEST.MF": b"Manifest-Version: 1.0\n",
            "META-INF/CERT.SF": b"Signature-Version: 1.0\n",
            "META-INF/CERT.RSA": b"FAKE-CERT",
            "res/layout/main.xml": b"<LinearLayout/>",
            "resources.arsc": b"ARSC-DATA",
            "assets/data/config.json": b"{\"k\":1}",
        }
        with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as zf:
            zf.writestr("res/", b"")  # 目录条目
            for name, content in files.items():
                zf.writestr(name, content)
        return files

    def test_inspect_apk(self):
        path = os.path.join(self.tmp, "demo.apk")
        files = self._make_apk_zip(path)
        res = archive_inventory.inspect_archive(path)

        self.assertEqual(res["tool"], "archive_inventory")
        self.assertTrue(res["is_apk"])
        self.assertEqual(res["sha256"], hashlib.sha256(open(path, "rb").read()).hexdigest())

        s = res["summary"]
        self.assertEqual(s["file_count"], len(files))
        self.assertEqual(s["dir_count"], 1)
        self.assertEqual(s["entry_count"], len(files) + 1)
        self.assertEqual(s["dex_count"], 2)
        self.assertEqual(s["native_lib_count"], 2)
        self.assertEqual(s["abis"], ["arm64-v8a", "armeabi-v7a"])
        self.assertTrue(s["has_android_manifest"])
        self.assertTrue(s["has_signature_files"])
        self.assertEqual(s["meta_inf_count"], 3)
        self.assertEqual(s["assets_file_count"], 1)
        self.assertEqual(s["res_file_count"], 1)
        self.assertEqual(s["total_uncompressed_bytes"], sum(len(v) for v in files.values()))

        k = res["key_files"]
        self.assertEqual(k["android_manifest"]["name"], "AndroidManifest.xml")
        self.assertEqual(len(k["dex_files"]), 2)
        self.assertEqual([d["name"] for d in k["native_libs"]],
                         ["lib/arm64-v8a/libdemo.so", "lib/armeabi-v7a/libdemo.so"])
        self.assertEqual(k["native_libs"][0]["abi"], "arm64-v8a")
        self.assertIn("META-INF/CERT.RSA", k["signing_files"])
        self.assertIn("META-INF/MANIFEST.MF", k["signing_files"])
        self.assertIn("resources.arsc", k["other_notable"])

        # 条目 SHA-256 与压缩方式
        by_name = {e["name"]: e for e in res["entries"]}
        dex_entry = by_name["classes.dex"]
        self.assertEqual(dex_entry["sha256"], hashlib.sha256(files["classes.dex"]).hexdigest())
        self.assertEqual(dex_entry["size"], len(files["classes.dex"]))
        self.assertEqual(dex_entry["method"], "deflated")
        self.assertEqual(dex_entry["crc32"], "%08x" % (zipfile.crc32(files["classes.dex"]) & 0xFFFFFFFF))
        self.assertTrue(by_name["res/"]["is_dir"])
        self.assertIsNone(by_name["res/"]["sha256"])

    def test_plain_zip_not_apk(self):
        path = os.path.join(self.tmp, "docs.zip")
        with zipfile.ZipFile(path, "w", zipfile.ZIP_STORED) as zf:
            zf.writestr("readme.txt", "hello archive")
            zf.writestr("dir/note.txt", "note")
        res = archive_inventory.inspect_archive(path)
        self.assertFalse(res["is_apk"])
        self.assertIsNone(res["key_files"]["android_manifest"])
        self.assertEqual(res["summary"]["dex_count"], 0)
        self.assertEqual(res["summary"]["compression_methods"], {"stored": 2})
        e = [x for x in res["entries"] if x["name"] == "readme.txt"][0]
        self.assertEqual(e["sha256"], hashlib.sha256(b"hello archive").hexdigest())

    def test_cli_and_invalid_zip(self):
        path = os.path.join(self.tmp, "cli.zip")
        with zipfile.ZipFile(path, "w") as zf:
            zf.writestr("a.txt", "A")
        out = os.path.join(self.tmp, "inv.json")
        proc = run_tool("archive_inventory.py", "--input", path, "--output-json", out)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(json.loads(proc.stdout)["summary"]["file_count"], 1)
        with open(out, "r", encoding="utf-8") as fh:
            self.assertEqual(json.load(fh)["tool"], "archive_inventory")

        bad = os.path.join(self.tmp, "notzip.bin")
        with open(bad, "wb") as fh:
            fh.write(b"this is not a zip file")
        with self.assertRaises(ValueError):
            archive_inventory.inspect_archive(bad)
        proc2 = run_tool("archive_inventory.py", "--input", bad)
        self.assertEqual(proc2.returncode, 1)


# ---------------------------------------------------------------------------
# 4) timestamp_convert
# ---------------------------------------------------------------------------

class TestTimestampConvert(KitTestBase):
    UNIX_S = 1700000000                 # 2023-11-14T22:13:20Z
    FILETIME = 133444736000000000       # (1700000000 + 11644473600) * 1e7
    WEBKIT = 13344473600000000          # 同上，微秒
    OLE = 45244.92592593                # 1700000000/86400 + 25569 四舍五入 8 位

    def _assert_common(self, res):
        self.assertEqual(res["iso_utc"], "2023-11-14T22:13:20Z")
        self.assertEqual(res["unix_s"], self.UNIX_S)
        self.assertEqual(res["unix_ms"], 1700000000000)
        self.assertEqual(res["filetime"], self.FILETIME)
        self.assertEqual(res["webkit"], self.WEBKIT)
        self.assertAlmostEqual(res["ole_date"], self.OLE, places=6)
        self.assertIn("iso_local", res)
        self.assertTrue(res["readable_utc"].startswith("2023-11-14 22:13:20"))

    def test_unix_seconds_auto(self):
        res = timestamp_convert.convert_timestamp("1700000000")
        self.assertEqual(res["kind_detected"], "unix_s")
        self._assert_common(res)
        self.assertIsInstance(res["unix_s"], int)

    def test_unix_ms_auto(self):
        res = timestamp_convert.convert_timestamp("1700000000000")
        self.assertEqual(res["kind_detected"], "unix_ms")
        self._assert_common(res)

    def test_filetime_auto_and_hex(self):
        res = timestamp_convert.convert_timestamp(str(self.FILETIME))
        self.assertEqual(res["kind_detected"], "filetime")
        self._assert_common(res)
        res_hex = timestamp_convert.convert_timestamp(hex(self.FILETIME), kind="filetime")
        self._assert_common(res_hex)

    def test_webkit_auto(self):
        res = timestamp_convert.convert_timestamp(str(self.WEBKIT))
        self.assertEqual(res["kind_detected"], "webkit")
        self._assert_common(res)

    def test_ole_auto_and_explicit(self):
        res = timestamp_convert.convert_timestamp("45244.92592593")
        self.assertEqual(res["kind_detected"], "ole")
        self.assertAlmostEqual(res["unix_s"], self.UNIX_S, delta=0.01)
        self.assertTrue(res["iso_utc"].startswith("2023-11-14T22:13:20"))  # OLE 浮点舍入允许毫秒级误差

    def test_iso_input(self):
        res = timestamp_convert.convert_timestamp("2023-11-14T22:13:20Z")
        self.assertEqual(res["kind_detected"], "iso")
        self._assert_common(res)
        # 带本地偏移的 ISO
        res2 = timestamp_convert.convert_timestamp("2023-11-15T06:13:20+08:00")
        self.assertEqual(res2["unix_s"], self.UNIX_S)

    def test_millisecond_precision(self):
        res = timestamp_convert.convert_timestamp("1700000000123", kind="unix_ms")
        self.assertEqual(res["iso_utc"], "2023-11-14T22:13:20.123000Z")
        self.assertEqual(res["unix_ms"], 1700000000123)

    def test_epochs(self):
        ft0 = timestamp_convert.convert_timestamp("0", kind="filetime")
        self.assertEqual(ft0["iso_utc"], "1601-01-01T00:00:00Z")
        self.assertEqual(ft0["webkit"], 0)
        ole0 = timestamp_convert.convert_timestamp("0", kind="ole")
        self.assertEqual(ole0["iso_utc"], "1899-12-30T00:00:00Z")
        unix0 = timestamp_convert.convert_timestamp("0", kind="unix_s")
        self.assertEqual(unix0["filetime"], 116444736000000000)
        self.assertEqual(unix0["webkit"], 11644473600000000)

    def test_sub_microsecond_remainder(self):
        res = timestamp_convert.convert_timestamp(str(self.FILETIME + 7), kind="filetime")
        self.assertEqual(res["sub_microsecond_ticks"], 7)
        self.assertEqual(res["iso_utc"], "2023-11-14T22:13:20Z")

    def test_invalid_input(self):
        with self.assertRaises(ValueError):
            timestamp_convert.convert_timestamp("abc", kind="auto")
        with self.assertRaises(ValueError):
            timestamp_convert.convert_timestamp("5", kind="auto")  # 无法自动识别
        # 小数值显式指定 unix_s 仍可正常换算
        res = timestamp_convert.convert_timestamp("123", kind="unix_s")
        self.assertEqual(res["iso_utc"], "1970-01-01T00:02:03Z")

    def test_cli_and_output_json(self):
        out = os.path.join(self.tmp, "ts.json")
        proc = run_tool("timestamp_convert.py", "--input", "1700000000",
                        "--kind", "unix_s", "--output-json", out)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        data = json.loads(proc.stdout)
        self._assert_common(data)
        with open(out, "r", encoding="utf-8") as fh:
            self.assertEqual(json.load(fh)["iso_utc"], "2023-11-14T22:13:20Z")
        bad = run_tool("timestamp_convert.py", "--input", "abc")
        self.assertEqual(bad.returncode, 1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
