#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""scripts/test_forensics_plugins.py - 取证解析插件回归测试（无需链接 C，不依赖服务）

流程：
  1. 检查 forensics.c 与 5 个插件脚本存在（条件不满足则整体 SKIP，不算失败）；
  2. 调用 scripts/gen_forensics_fixtures.py 在临时目录生成样本；
  3. 直接以与 forensics.c 相同的协议
       python <parser.py> --job <job.json> --out <out.ndjson>
     运行 5 个插件解析器；
  4. 正样本：退出码 0、NDJSON 每行合法且含 record、存在 meta/summary、
     至少一个 entity，且每个 entity 具备必需字段 id/type/confidence/attrs/provenance；
     错样本：NDJSON 中出现 record=error 且含非空 code/message。

用法: python scripts/test_forensics_plugins.py
"""
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCRIPTS = os.path.join(ROOT, "scripts")

PASS = 0
FAIL = 0
SKIP = 0

# 说明：以 ASCII 前缀输出，兼容 cmd 与 Git Bash
def ok(msg):
    global PASS
    PASS += 1
    print("  [PASS] " + msg)


def bad(msg):
    global FAIL
    FAIL += 1
    print("  [FAIL] " + msg)


def skip(msg):
    global SKIP
    SKIP += 1
    print("  [SKIP] " + msg)


def check(cond, msg):
    if cond:
        ok(msg)
    else:
        bad(msg)
    return bool(cond)


PLUGINS = [
    {
        "id": "apk",
        "script": os.path.join("plugins", "apk", "apk_parser.py"),
        "manifest": os.path.join("plugins", "apk", "manifest.json"),
        "valid": ["sample.apk"],
        "invalid": [("bad.apk", None)],
    },
    {
        "id": "pcap",
        "script": os.path.join("plugins", "pcap", "pcap_parser.py"),
        "manifest": os.path.join("plugins", "pcap", "manifest.json"),
        "valid": ["sample.pcap", "sample.pcapng"],
        "invalid": [("bad.pcap", None)],
    },
    {
        "id": "evtx",
        "script": os.path.join("plugins", "evtx", "evtx_parser.py"),
        "manifest": os.path.join("plugins", "evtx", "manifest.json"),
        "valid": ["sample.evtx", "sample_clean.evtx"],
        "invalid": [("bad.evtx", None)],
    },
    {
        "id": "mobile",
        "script": os.path.join("plugins", "mobile", "mobile_parser.py"),
        "manifest": os.path.join("plugins", "mobile", "manifest.json"),
        "valid": ["sample.ab", "sample_ios.zip"],
        "invalid": [("bad.ab", None), ("sample_encrypted.ab", "E_ENCRYPTED")],
    },
    {
        "id": "ufdr",
        "script": os.path.join("plugins", "ufdr", "ufdr_parser.py"),
        "manifest": os.path.join("plugins", "ufdr", "manifest.json"),
        "valid": ["sample.ufdr"],
        "invalid": [("bad.ufdr", None)],
    },
]


def read_ndjson(path):
    """返回 (records, parse_errors)"""
    recs = []
    errs = []
    if not os.path.exists(path):
        return recs, ["missing output file"]
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for lineno, line in enumerate(f, 1):
            line = line.strip()
            if not line:
                continue
            try:
                obj = json.loads(line)
            except Exception as e:
                errs.append("line %d invalid json: %s" % (lineno, e))
                continue
            if not isinstance(obj, dict) or not isinstance(obj.get("record"), str):
                errs.append("line %d missing record field" % lineno)
                continue
            recs.append(obj)
    return recs, errs


def run_parser(script, plugin_id, input_path, job_dir, tag):
    job_path = os.path.join(job_dir, "%s_%s_job.json" % (plugin_id, tag))
    out_path = os.path.join(job_dir, "%s_%s_out.ndjson" % (plugin_id, tag))
    if os.path.exists(out_path):
        os.remove(out_path)
    job = {
        "job_id": "test-%s-%s" % (plugin_id, tag),
        "plugin_id": plugin_id,
        "plugin_version": "1.0.0",
        "input_path": os.path.abspath(input_path),
        "input_sha256": "0" * 64,
        "case_id": "case-test",
        "evidence_id": "EV-TEST",
        "source_file": os.path.basename(input_path),
        "options": {},
        "limits": {"timeout_sec": 30, "max_output_bytes": 50000000, "max_entities": 100000},
    }
    with open(job_path, "w", encoding="utf-8") as f:
        json.dump(job, f, ensure_ascii=False)
    try:
        p = subprocess.run([sys.executable, script, "--job", job_path, "--out", out_path],
                           cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60)
        rc = p.returncode
        stderr = p.stderr.decode("utf-8", errors="replace")[:300]
    except subprocess.TimeoutExpired:
        return 124, "", [], ["timeout"], "timeout"
    except Exception as e:
        return 125, "", [], [str(e)], str(e)
    recs, errs = read_ndjson(out_path)
    return rc, out_path, recs, errs, stderr


def validate_entity(e):
    """与 forensics.c ValidateLine 一致的 entity 必需字段"""
    if not isinstance(e.get("id"), str) or not e["id"]:
        return False
    if not isinstance(e.get("type"), str) or not e["type"]:
        return False
    c = e.get("confidence")
    if isinstance(c, bool) or not isinstance(c, (int, float)):
        return False
    if not isinstance(e.get("attrs"), dict):
        return False
    if not isinstance(e.get("provenance"), dict):
        return False
    return True


def main():
    forensics_c = os.path.join(ROOT, "forensics.c")
    if not os.path.exists(forensics_c):
        skip("forensics.c 不存在，跳过取证插件测试")
        print("PASS %d FAIL %d SKIP %d" % (PASS, FAIL, SKIP))
        return 0

    missing = []
    for pl in PLUGINS:
        sp = os.path.join(ROOT, pl["script"])
        mp = os.path.join(ROOT, pl["manifest"])
        if not os.path.exists(sp) or not os.path.exists(mp):
            missing.append(pl["script"])
    if missing:
        skip("插件脚本/manifest 缺失（%s），跳过取证插件测试" % ", ".join(missing))
        print("PASS %d FAIL %d SKIP %d" % (PASS, FAIL, SKIP))
        return 0

    gen = os.path.join(SCRIPTS, "gen_forensics_fixtures.py")
    if not os.path.exists(gen):
        skip("scripts/gen_forensics_fixtures.py 不存在，跳过取证插件测试")
        print("PASS %d FAIL %d SKIP %d" % (PASS, FAIL, SKIP))
        return 0

    work = tempfile.mkdtemp(prefix="xizhao_forensics_plugintest_")
    fixtures_dir = os.path.join(work, "fixtures")
    job_dir = os.path.join(work, "jobs")
    os.makedirs(job_dir, exist_ok=True)
    try:
        print("=== 取证解析插件回归测试（5 个 Python 解析器） ===")
        p = subprocess.run([sys.executable, gen, fixtures_dir], cwd=ROOT,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
        check(p.returncode == 0, "gen_forensics_fixtures.py 生成样本成功 (rc=%d)" % p.returncode)
        if p.returncode != 0:
            print("stderr:", p.stderr.decode("utf-8", errors="replace")[:500])
            print("PASS %d FAIL %d SKIP %d" % (PASS, FAIL, SKIP))
            return 1

        for pl in PLUGINS:
            script = os.path.join(ROOT, pl["script"])
            pid = pl["id"]
            print("\n[%s] %s" % (pid, pl["script"]))

            # 正样本
            for name in pl["valid"]:
                path = os.path.join(fixtures_dir, name)
                if not os.path.exists(path):
                    bad("%s 正样本 %s 缺失" % (pid, name))
                    continue
                rc, out_path, recs, errs, stderr = run_parser(script, pid, path, job_dir, "ok_" + name.replace(".", "_"))
                good_json = check(rc == 0 and len(errs) == 0,
                                  "%s/%s 退出码 0 且 NDJSON 每行合法 (rc=%d errs=%d)" % (pid, name, rc, len(errs)))
                if not good_json:
                    if stderr:
                        print("       stderr: " + stderr)
                    if errs:
                        print("       errs: " + "; ".join(errs[:5]))
                    continue
                rec_types = [r.get("record") for r in recs]
                entities = [r for r in recs if r.get("record") == "entity"]
                check("meta" in rec_types, "%s/%s 输出包含 meta 记录" % (pid, name))
                check("summary" in rec_types, "%s/%s 输出包含 summary 记录" % (pid, name))
                check(len(entities) >= 1, "%s/%s 输出至少 1 个 entity（实际 %d）" % (pid, name, len(entities)))
                bad_fields = [e for e in entities if not validate_entity(e)]
                check(len(bad_fields) == 0,
                      "%s/%s 所有 entity 具备必需字段 id/type/confidence/attrs/provenance（%d 个实体）" %
                      (pid, name, len(entities)))
                err_recs = [r for r in recs if r.get("record") == "error"]
                check(not err_recs, "%s/%s 正样本无 error 记录" % (pid, name))

            # 错样本
            for name, want_code in pl["invalid"]:
                path = os.path.join(fixtures_dir, name)
                if not os.path.exists(path):
                    bad("%s 错样本 %s 缺失" % (pid, name))
                    continue
                rc, out_path, recs, errs, stderr = run_parser(script, pid, path, job_dir, "bad_" + name.replace(".", "_"))
                check(len(errs) == 0, "%s/%s 错样本 NDJSON 每行合法（%d 行）" % (pid, name, len(recs)))
                err_recs = [r for r in recs if r.get("record") == "error"]
                has_err = len(err_recs) > 0
                check(has_err, "%s/%s 错样本返回 error 记录（rc=%d）" % (pid, name, rc))
                if has_err:
                    e0 = err_recs[0]
                    check(isinstance(e0.get("code"), str) and len(e0["code"]) > 0 and
                          isinstance(e0.get("message"), str) and len(e0["message"]) > 0,
                          "%s/%s error 记录含非空 code/message (code=%s)" % (pid, name, e0.get("code")))
                    if want_code:
                        check(e0.get("code") == want_code,
                              "%s/%s error code == %s（实际 %s）" % (pid, name, want_code, e0.get("code")))
    finally:
        shutil.rmtree(work, ignore_errors=True)

    print("\n=== 结果：PASS %d FAIL %d SKIP %d ===" % (PASS, FAIL, SKIP))
    print("PASS %d FAIL %d SKIP %d" % (PASS, FAIL, SKIP))
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
