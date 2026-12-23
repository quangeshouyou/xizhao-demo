#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""hash-chain-audit 自测脚本（纯标准库 unittest）。

运行：python scripts/test_hash_chain.py
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import hash_chain as hc  # noqa: E402

SCRIPT = os.path.join(HERE, "hash_chain.py")


def run_cli(*args):
    return subprocess.run(
        [sys.executable, SCRIPT] + list(args),
        capture_output=True, text=True, encoding="utf-8",
    )


def read_records(path):
    with open(path, "r", encoding="utf-8") as fh:
        return [json.loads(line) for line in fh if line.strip()]


def write_records(path, records):
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        for r in records:
            fh.write(json.dumps(r, ensure_ascii=False, separators=(",", ":")) + "\n")


class HashChainTestBase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="hc_test_")
        self.chain = os.path.join(self.tmp, "chain.jsonl")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def build_three(self):
        hc.append_record(self.chain, "officer:zhang", "evidence.intake",
                         {"evidence_id": "E-001", "name": "现场指纹卡"}, ts="2026-12-19T02:00:00Z")
        hc.append_record(self.chain, "officer:li", "evidence.transfer",
                         {"evidence_id": "E-001", "to": "鉴定中心"}, ts="2026-12-19T02:05:00Z")
        hc.append_record(self.chain, "system", "document.export",
                         {"doc": "起诉意见书", "pages": 12}, ts="2026-12-19T02:10:00Z")
        return read_records(self.chain)


class TestAppendAndLink(HashChainTestBase):
    def test_record_fields_and_linkage(self):
        recs = self.build_three()
        self.assertEqual([r["seq"] for r in recs], [1, 2, 3])
        self.assertEqual(recs[0]["prev_hash"], hc.GENESIS_HASH)
        self.assertEqual(recs[1]["prev_hash"], recs[0]["hash"])
        self.assertEqual(recs[2]["prev_hash"], recs[1]["hash"])
        for r in recs:
            self.assertEqual(len(r["hash"]), 64)
            self.assertEqual(r["payload_hash"], hc.payload_hash_of(r["payload"]))
            # 独立重算记录哈希
            body = {k: r[k] for k in ("seq", "ts", "actor", "action", "payload", "payload_hash", "prev_hash")}
            expect = hc.sha256_hex(r["prev_hash"] + hc.canonical_json(body))
            self.assertEqual(r["hash"], expect)
        # 中文按 UTF-8 原文参与哈希（ensure_ascii=False）
        self.assertIn("现场指纹卡", hc.canonical_json(recs[0]["payload"]))

    def test_payload_string_non_json_wrapped(self):
        rec = hc.append_record(self.chain, "a", "b", "纯文本备注")
        self.assertEqual(rec["payload"], {"text": "纯文本备注"})
        self.assertTrue(hc.verify_chain(self.chain)["ok"])

    def test_canonical_json_key_order_independent(self):
        # 不同键顺序的等价 payload 产生相同 payload_hash
        r1 = hc.append_record(self.chain, "a", "x", '{"a":1,"b":2}')
        r2 = hc.append_record(self.chain, "a", "x", '{"b": 2, "a": 1}')
        self.assertEqual(r1["payload_hash"], r2["payload_hash"])


class TestVerifyOk(HashChainTestBase):
    def test_verify_ok(self):
        self.build_three()
        report = hc.verify_chain(self.chain)
        self.assertTrue(report["ok"])
        self.assertEqual(report["total"], 3)
        self.assertIsNone(report["broken_at"])
        self.assertEqual(report["errors"], [])
        self.assertEqual(report["first_ts"], "2026-12-19T02:00:00Z")
        self.assertEqual(report["last_ts"], "2026-12-19T02:10:00Z")
        self.assertEqual(report["head_hash"], read_records(self.chain)[-1]["hash"])

    def test_verify_cli_ok_exit_zero(self):
        self.build_three()
        proc = run_cli("verify", "--file", self.chain)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        data = json.loads(proc.stdout)
        self.assertTrue(data["ok"])

    def test_empty_file(self):
        open(self.chain, "w", encoding="utf-8").close()
        report = hc.verify_chain(self.chain)
        self.assertTrue(report["ok"])
        self.assertEqual(report["total"], 0)
        self.assertEqual(report["head_hash"], hc.GENESIS_HASH)


class TestTamperDetection(HashChainTestBase):
    def test_tamper_payload_detected(self):
        recs = self.build_three()
        # 修改第 2 条记录的 payload 内容
        recs[1]["payload"]["to"] = "被篡改的去向"
        write_records(self.chain, recs)
        report = hc.verify_chain(self.chain)
        self.assertFalse(report["ok"])
        self.assertEqual(report["broken_at"], 2)
        types = {e["type"] for e in report["errors"]}
        self.assertIn("payload_hash_mismatch", types)
        self.assertIn("hash_mismatch", types)
        err = [e for e in report["errors"] if e["type"] == "hash_mismatch"][0]
        self.assertEqual(err["seq"], 2)
        self.assertIsNotNone(err["expected_hash"])
        self.assertIsNotNone(err["actual_hash"])
        self.assertNotEqual(err["expected_hash"], err["actual_hash"])
        body = {k: recs[1][k] for k in ("seq", "ts", "actor", "action", "payload", "payload_hash", "prev_hash")}
        expect_hash = hc.sha256_hex(recs[1]["prev_hash"] + hc.canonical_json(body))
        self.assertEqual(err["expected_hash"], expect_hash)
        self.assertEqual(err["actual_hash"], recs[1]["hash"])

    def test_tamper_payload_via_cli_exit_one(self):
        recs = self.build_three()
        recs[1]["payload"]["to"] = "篡改"
        write_records(self.chain, recs)
        proc = run_cli("verify", "--file", self.chain)
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        data = json.loads(proc.stdout)
        self.assertFalse(data["ok"])
        self.assertEqual(data["broken_at"], 2)
        self.assertTrue(any(e["type"] == "payload_hash_mismatch" for e in data["errors"]))
        self.assertTrue(any(e["type"] == "hash_mismatch" for e in data["errors"]))

    def test_tamper_payload_hash_only(self):
        recs = self.build_three()
        recs[0]["payload_hash"] = "f" * 64
        write_records(self.chain, recs)
        report = hc.verify_chain(self.chain)
        self.assertFalse(report["ok"])
        self.assertEqual(report["broken_at"], 1)
        types = {e["type"] for e in report["errors"]}
        self.assertIn("payload_hash_mismatch", types)
        self.assertIn("hash_mismatch", types)

    def test_tamper_action_detected(self):
        recs = self.build_three()
        recs[0]["action"] = "evidence.delete"
        write_records(self.chain, recs)
        report = hc.verify_chain(self.chain)
        self.assertFalse(report["ok"])
        self.assertEqual(report["broken_at"], 1)
        errs = [e for e in report["errors"] if e["type"] == "hash_mismatch"]
        self.assertEqual(len(errs), 1)
        self.assertEqual(errs[0]["seq"], 1)
        self.assertNotEqual(errs[0]["expected_hash"], errs[0]["actual_hash"])

    def test_delete_middle_record_detected(self):
        recs = self.build_three()
        write_records(self.chain, [recs[0], recs[2]])
        report = hc.verify_chain(self.chain)
        self.assertFalse(report["ok"])
        self.assertEqual(report["broken_at"], 3)  # 第 3 条记录 seq 跳号且 prev_hash 断裂
        types = {e["type"] for e in report["errors"]}
        self.assertIn("seq_mismatch", types)
        self.assertIn("prev_hash_mismatch", types)
        prev_err = [e for e in report["errors"] if e["type"] == "prev_hash_mismatch"][0]
        self.assertEqual(prev_err["expected_prev_hash"], recs[0]["hash"])
        self.assertEqual(prev_err["actual_prev_hash"], recs[1]["hash"])

    def test_insert_forged_record_detected(self):
        recs = self.build_three()
        forged = dict(recs[0])
        forged["seq"] = 2
        forged["actor"] = "attacker"
        # 攻击者不重算 hash，直接插入
        write_records(self.chain, [recs[0], forged, recs[1], recs[2]])
        report = hc.verify_chain(self.chain)
        self.assertFalse(report["ok"])
        self.assertEqual(report["broken_at"], 2)

    def test_invalid_json_line_detected(self):
        self.build_three()
        with open(self.chain, "a", encoding="utf-8") as fh:
            fh.write("这不是JSON\n")
        report = hc.verify_chain(self.chain)
        self.assertFalse(report["ok"])
        self.assertEqual(report["errors"][0]["type"], "invalid_json")


class TestExport(HashChainTestBase):
    def test_export_report_ok(self):
        self.build_three()
        out = os.path.join(self.tmp, "report.json")
        report = hc.export_report(self.chain, out)
        self.assertTrue(os.path.exists(out))
        with open(out, "r", encoding="utf-8") as fh:
            saved = json.load(fh)
        self.assertTrue(saved["ok"])
        self.assertEqual(saved["record_count"], 3)
        self.assertEqual(len(saved["records"]), 3)
        self.assertEqual(saved["report_type"], "hash-chain-audit-report")
        self.assertEqual(saved["records"][1]["action"], "evidence.transfer")
        self.assertEqual(saved["file_sha256"], saved["verification"]["file_sha256"])
        self.assertIn("generated_at", saved)

    def test_export_cli_and_broken_chain(self):
        recs = self.build_three()
        recs[2]["actor"] = "modifier"
        write_records(self.chain, recs)
        out = os.path.join(self.tmp, "report_broken.json")
        proc = run_cli("export", "--file", self.chain, "--out", out)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        with open(out, "r", encoding="utf-8") as fh:
            saved = json.load(fh)
        self.assertFalse(saved["ok"])
        self.assertEqual(saved["broken_at"], 3)
        self.assertTrue(any(e["type"] == "hash_mismatch" for e in saved["errors"]))


class TestAppendCli(HashChainTestBase):
    def test_cli_append_roundtrip(self):
        p1 = run_cli("append", "--file", self.chain, "--actor", "officer:wang",
                     "--action", "evidence.seal", "--payload", '{"k":"v","n":1}',
                     "--ts", "2026-12-19T03:00:00+08:00")
        self.assertEqual(p1.returncode, 0, p1.stderr)
        p2 = run_cli("append", "--file", self.chain, "--actor", "system",
                     "--action", "audit.export", "--payload", '{"report":"r1"}')
        self.assertEqual(p2.returncode, 0, p2.stderr)
        recs = read_records(self.chain)
        self.assertEqual(len(recs), 2)
        self.assertEqual(recs[0]["payload"], {"k": "v", "n": 1})
        self.assertEqual(recs[0]["ts"], "2026-12-18T19:00:00Z")  # +08:00 转 UTC
        self.assertEqual(recs[1]["seq"], 2)
        self.assertEqual(recs[1]["prev_hash"], recs[0]["hash"])
        self.assertTrue(hc.verify_chain(self.chain)["ok"])

    def test_append_rejects_bad_tail(self):
        hc.append_record(self.chain, "a", "b", {})
        with open(self.chain, "a", encoding="utf-8") as fh:
            fh.write("garbage\n")
        with self.assertRaises(ValueError):
            hc.append_record(self.chain, "a", "b", {})


if __name__ == "__main__":
    unittest.main(verbosity=2)
