#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""scripts/run_all_tests.py - 犀照 c_app 统一测试入口（供 Git Bash / cmd / test.bat 调用）

功能：
  - 使用 MSVC cl.exe 在 scripts/tmp_build 下分别编译并运行 7 个 C 测试目标：
      test_compliance / test_case_review / test_cite_verify / test_hypothesis /
      test_trace_export / test_eval / test_webfix_regress
  - 运行 JS 测试（若 node 可用且脚本存在）：
      test_plan_offline.js / test_scene3d_measure.js / test_scene3d_uncertainty.js
  - 运行 Python 测试：test_forensics_plugins.py
  - 捕获输出，按退出码与输出中的 "FAIL 0" 等判定 PASS/FAIL，并解析 PASS/FAIL/SKIP 数量
  - 输出汇总表；任一失败返回非零；默认清理 scripts/tmp_build，--keep 保留日志/产物

用法：
  python scripts/run_all_tests.py [--keep] [--msvc <VC Tools 目录>]
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCRIPTS = os.path.join(ROOT, "scripts")
TMP = os.path.join(SCRIPTS, "tmp_build")

# (名称, 源文件列表(相对项目根), 附加系统库, 是否要求输出含 FAIL 0)
C_TESTS = [
    ("test_compliance", ["scripts/test_compliance.c", "compliance.c", "cJSON.c"],
     ["bcrypt.lib", "crypt32.lib", "winhttp.lib", "advapi32.lib"]),
    ("test_case_review", ["scripts/test_case_review.c", "case_review.c", "cJSON.c"], []),
    ("test_cite_verify", ["scripts/test_cite_verify.c", "cite_verify.c", "cJSON.c"], []),
    ("test_hypothesis", ["scripts/test_hypothesis.c", "hypothesis.c", "cJSON.c"], []),
    ("test_scan_fusion", ["scripts/test_scan_fusion.c", "scan_fusion.c", "cJSON.c"], []),
    ("test_trace_export", ["scripts/test_trace_export.c", "trace_export.c", "compliance.c", "cJSON.c"],
     ["bcrypt.lib", "crypt32.lib", "winhttp.lib", "advapi32.lib"]),
    ("test_eval", ["scripts/test_eval.c", "eval.c", "case_review.c", "cJSON.c"], []),
    ("test_webfix_regress",
     ["scripts/test_webfix_regress.c", "compliance.c", "eval.c", "case_review.c", "cJSON.c"],
     ["bcrypt.lib", "crypt32.lib", "winhttp.lib", "advapi32.lib"]),
    ("test_origin_guard", ["scripts/test_origin_guard.c", "origin_guard.c"],
     ["ws2_32.lib"]),
    ("test_scans_security",
     ["scripts/test_scans_security.c", "scans.c", "scan_fusion.c", "db.c", "sqlite_dyn.c", "sqlite3.c", "cJSON.c"],
     ["bcrypt.lib", "crypt32.lib", "winhttp.lib", "advapi32.lib", "ws2_32.lib"]),
    ("test_agents_security",
     ["scripts/test_agents_security.c", "agents.c", "care_mem.c", "db.c", "sqlite_dyn.c", "sqlite3.c", "cJSON.c"],
     ["bcrypt.lib", "crypt32.lib", "advapi32.lib", "ws2_32.lib"]),
    ("test_forensics_security",
     ["scripts/test_forensics_security.c", "forensics.c", "db.c", "sqlite_dyn.c", "sqlite3.c", "cJSON.c"],
     ["bcrypt.lib", "crypt32.lib", "advapi32.lib", "ws2_32.lib"]),
    ("test_harness",
     ["scripts/test_harness.c", "harness.c", "db.c", "sqlite_dyn.c", "sqlite3.c", "cJSON.c"],
     ["bcrypt.lib", "crypt32.lib", "advapi32.lib", "ws2_32.lib"]),
]

JS_TESTS = [
    "test_plan_offline.js",
    "test_scene3d_measure.js",
    "test_scene3d_uncertainty.js",
]

PY_TESTS = [
    "test_forensics_plugins.py",
    "test_wenjian_steps.py",
    "test_harness_api.py",
    "test_care_api.py",
]

RE_SUMMARY = re.compile(
    r"PASS\s+(\d+)\s*[,，]?\s*FAIL\s+(\d+)(?:\s*[,，]?\s*SKIP\s+(\d+))?"
)
LINE_PASS = re.compile(r"(?m)^\s*(?:\[PASS\]|PASS\s)", re.I)


def decode_bytes(b):
    if b is None:
        return ""
    for enc in ("utf-8", "gbk", "mbcs"):
        try:
            return b.decode(enc)
        except Exception:
            continue
    return b.decode("utf-8", errors="replace")


def find_msvc(explicit=None):
    """返回 (msvc_root, sdk_root, sdk_ver)"""
    candidates = []
    if explicit:
        candidates.append(explicit)
    env_root = os.environ.get("MSVC_ROOT")
    if env_root:
        candidates.append(env_root)
    base = r"C:\Program Files\Microsoft Visual Studio\2022"
    for ed in ("Professional", "Community", "Enterprise", "BuildTools"):
        vc = os.path.join(base, ed, "VC", "Tools", "MSVC")
        if os.path.isdir(vc):
            vers = sorted([d for d in os.listdir(vc)
                           if os.path.isdir(os.path.join(vc, d)) and re.match(r"\d+\.", d)],
                          key=lambda s: [int(x) for x in re.findall(r"\d+", s)])
            if vers:
                candidates.append(os.path.join(vc, vers[-1]))
    msvc = None
    for c in candidates:
        if os.path.isfile(os.path.join(c, "bin", "Hostx64", "x64", "cl.exe")):
            msvc = c
            break
    if not msvc:
        return None, None, None

    sdk_candidates = []
    sdk_env = os.environ.get("WindowsSdkDir")
    if sdk_env:
        sdk_candidates.append(sdk_env.rstrip("\\/"))
    sdk_candidates.append(r"C:\Program Files (x86)\Windows Kits\10")
    sdk = None
    sdk_ver = None
    for s in sdk_candidates:
        inc = os.path.join(s, "Include")
        if os.path.isdir(inc):
            vers = sorted([d for d in os.listdir(inc)
                           if os.path.isdir(os.path.join(inc, d)) and re.match(r"10\.0\.\d+\.\d+", d)],
                          key=lambda v: [int(x) for x in v.split(".")])
            if vers:
                sdk = s
                sdk_ver = os.environ.get("WindowsSDKVersion", "").strip("\\/") or vers[-1]
                if not os.path.isdir(os.path.join(inc, sdk_ver)):
                    sdk_ver = vers[-1]
                break
    return msvc, sdk, sdk_ver


def msvc_env(msvc, sdk, sdk_ver):
    env = dict(os.environ)
    def prepend(key, parts, sep=";"):
        old = env.get(key, "")
        env[key] = sep.join(parts + ([old] if old else []))
    bin64 = os.path.join(msvc, "bin", "Hostx64", "x64")
    prepend("PATH", [bin64, os.path.join(sdk, "bin", sdk_ver, "x64")])
    env["INCLUDE"] = ";".join([
        os.path.join(msvc, "include"),
        os.path.join(sdk, "Include", sdk_ver, "ucrt"),
        os.path.join(sdk, "Include", sdk_ver, "um"),
        os.path.join(sdk, "Include", sdk_ver, "shared"),
        os.path.join(sdk, "Include", sdk_ver, "winrt"),
        os.path.join(sdk, "Include", sdk_ver, "cppwinrt"),
    ])
    env["LIB"] = ";".join([
        os.path.join(msvc, "lib", "x64"),
        os.path.join(sdk, "Lib", sdk_ver, "ucrt", "x64"),
        os.path.join(sdk, "Lib", sdk_ver, "um", "x64"),
    ])
    return env


def parse_counts(text, default_pass=None):
    """解析输出中的 PASS/FAIL/SKIP 计数；取最后一个汇总匹配。"""
    matches = RE_SUMMARY.findall(text)
    if matches:
        p, f, s = matches[-1]
        return int(p), int(f), int(s) if s else 0
    # SUMMARY pass=X fail=Y（安全加固类测试）
    m = re.search(r"pass\s*=\s*(\d+)\s*[,，]?\s*fail\s*=\s*(\d+)(?:\s*[,，]?\s*skip\s*=\s*(\d+))?", text, re.I)
    if m:
        return int(m.group(1)), int(m.group(2)), int(m.group(3)) if m.group(3) else 0
    # JS 测试: "39 passed, 0 failed"
    m = re.search(r"(\d+)\s+passed,\s*(\d+)\s+failed", text)
    if m:
        return int(m.group(1)), int(m.group(2)), 0
    # 兜底：统计行数
    p = len(LINE_PASS.findall(text))
    f = len(re.findall(r"(?m)^\s*\[?FAIL\]?", text, re.I))
    if default_pass is not None:
        p = default_pass
    return p, f, 0


def run_proc(cmd, cwd=ROOT, env=None, timeout=240):
    t0 = time.time()
    try:
        p = subprocess.run(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                           timeout=timeout)
        return p.returncode, decode_bytes(p.stdout), time.time() - t0, False
    except FileNotFoundError as e:
        return 127, "command not found: %s" % e, time.time() - t0, False
    except subprocess.TimeoutExpired as e:
        return 124, "TIMEOUT after %ss\n" % timeout + decode_bytes(e.stdout), time.time() - t0, True


def compile_target(msvc, sdk, sdk_ver, name, sources, libs, log_path):
    env = msvc_env(msvc, sdk, sdk_ver)
    cl = os.path.join(msvc, "bin", "Hostx64", "x64", "cl.exe")
    exe = os.path.join(TMP, name + ".exe")
    cmd = [cl, "/nologo", "/MT", "/O2", "/W3", "/utf-8",
           "/D_CRT_SECURE_NO_WARNINGS", "/DUSE_AMALGAMATION", "/I" + ROOT,
           "/Fo" + TMP + "\\", "/Fe" + exe]
    cmd += [os.path.join(ROOT, s) for s in sources]
    cmd += ["/link", "/SUBSYSTEM:CONSOLE"] + libs
    rc, out, dt, timed_out = run_proc(cmd, cwd=ROOT, env=env, timeout=240)
    with open(log_path, "w", encoding="utf-8", errors="replace") as f:
        f.write(" ".join(cmd) + "\n\n" + out)
    return rc, out, exe


def run_c_test(msvc, sdk, sdk_ver, name, sources, libs, keep, extra_args=None):
    log_path = os.path.join(TMP, name + ".log")
    # 并发期间其他 agent 可能正在改主程序 C 文件，编译失败重试一次
    rc, out, exe = compile_target(msvc, sdk, sdk_ver, name, sources, libs, log_path)
    if rc != 0:
        time.sleep(1.0)
        rc, out, exe = compile_target(msvc, sdk, sdk_ver, name, sources, libs, log_path)
    if rc != 0:
        return {
            "name": name, "status": "FAIL", "pass": 0, "fail": 1, "skip": 0,
            "time": 0.0, "note": "编译失败 (rc=%d)" % rc, "out": out[-4000:],
            "static": "",
        }
    run_rc, run_out, dt, timed_out = run_proc([exe] + list(extra_args or []), cwd=ROOT, timeout=300)
    with open(log_path, "a", encoding="utf-8", errors="replace") as f:
        f.write("\n\n===== RUN =====\n" + run_out)
    p, f, s = parse_counts(run_out)
    has_fail0 = ("FAIL 0" in run_out or re.search(r"FAIL\s+0\b", run_out) is not None
                 or re.search(r"FAIL\s*=\s*0\b", run_out, re.I) is not None)
    failed_lines = re.findall(r"(?m)^\s*\[FAIL\].*$", run_out)
    status = "PASS"
    note = ""
    if run_rc != 0 or p <= 0 or not has_fail0 or failed_lines or f != 0:
        status = "FAIL"
        note = "exit=%d pass=%d fail=%d%s" % (
            run_rc, p, f, " TIMEOUT" if timed_out else "")
        if failed_lines:
            note += " ; " + failed_lines[0].strip()[:120]
    elif s > 0:
        skip_lines = re.findall(r"(?m)^\s*\[(?:STATIC )?SKIP\].*$", run_out)
        reason = (" ; " + " | ".join(x.strip() for x in skip_lines[:2])) if skip_lines else ""
        note = "SKIP %d%s" % (s, reason[:200])
    static = ""
    m = re.search(r"(?m)^静态检查.*$", run_out)
    if m:
        static = m.group(0).strip()
    return {
        "name": name, "status": status, "pass": p, "fail": f, "skip": s,
        "time": dt, "note": note, "out": run_out[-4000:], "static": static,
    }


def run_js_test(js_path, node_exe):
    name = os.path.basename(js_path)
    if not os.path.exists(js_path):
        return {"name": name, "status": "SKIP", "pass": 0, "fail": 0, "skip": 1,
                "time": 0.0, "note": "脚本不存在", "out": "", "static": ""}
    if not node_exe:
        return {"name": name, "status": "SKIP", "pass": 0, "fail": 0, "skip": 1,
                "time": 0.0, "note": "未检测到 node，跳过", "out": "", "static": ""}
    rc, out, dt, timed_out = run_proc([node_exe, js_path], cwd=ROOT, timeout=120)
    with open(os.path.join(TMP, name + ".log"), "w", encoding="utf-8", errors="replace") as f:
        f.write(out)
    p, f, s = parse_counts(out)
    if p == 0:
        p = len(re.findall(r"(?m)^PASS\b", out))
    failed_lines = re.findall(r"(?m)^FAIL\b.*$", out)
    ok = (rc == 0 and not timed_out and not failed_lines and f == 0 and p > 0
          and ("ALL PASS" in out or "0 failed" in out or rc == 0))
    return {
        "name": name, "status": "PASS" if ok else "FAIL", "pass": p, "fail": f, "skip": s,
        "time": dt, "note": "" if ok else ("exit=%d" % rc + (" ; " + failed_lines[0][:100] if failed_lines else "")),
        "out": out[-4000:], "static": "",
    }


def run_py_test(py_path):
    name = os.path.basename(py_path)
    if not os.path.exists(py_path):
        return {"name": name, "status": "SKIP", "pass": 0, "fail": 0, "skip": 1,
                "time": 0.0, "note": "脚本不存在", "out": "", "static": ""}
    rc, out, dt, timed_out = run_proc([sys.executable, py_path], cwd=ROOT, timeout=300)
    with open(os.path.join(TMP, name + ".log"), "w", encoding="utf-8", errors="replace") as f:
        f.write(out)
    p, f, s = parse_counts(out)
    failed_lines = re.findall(r"(?m)^\s*\[FAIL\].*$", out)
    ok = (rc == 0 and not timed_out and f == 0 and not failed_lines)
    note = ""
    if not ok:
        note = "exit=%d" % rc + (" ; " + failed_lines[0].strip()[:120] if failed_lines else "")
    elif s > 0:
        skip_lines = re.findall(r"(?m)^\s*\[(?:STATIC )?SKIP\].*$", out)
        reason = (" ; " + " | ".join(x.strip() for x in skip_lines[:2])) if skip_lines else ""
        note = "SKIP %d%s" % (s, reason[:200])
    return {
        "name": name, "status": "PASS" if ok else "FAIL", "pass": p, "fail": f, "skip": s,
        "time": dt, "note": note, "out": out[-4000:], "static": "",
    }


def main():
    ap = argparse.ArgumentParser(description="犀照 c_app 统一测试入口")
    ap.add_argument("--keep", action="store_true", help="保留临时编译目录与日志")
    ap.add_argument("--msvc", default=None, help="显式指定 MSVC Tools 目录（含 bin/Hostx64/x64/cl.exe）")
    args = ap.parse_args()

    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass

    print("项目根目录: %s" % ROOT)
    results = []

    msvc, sdk, sdk_ver = find_msvc(args.msvc)
    node_exe = shutil.which("node")

    # 准备临时构建目录（清空旧的）
    if os.path.isdir(TMP):
        shutil.rmtree(TMP, ignore_errors=True)
    os.makedirs(TMP, exist_ok=True)

    if msvc:
        print("MSVC: %s" % msvc)
        print("SDK : %s %s" % (sdk, sdk_ver))
        print("node: %s" % (node_exe or "未检测到"))
        print("python: %s" % sys.executable)
        print("")
        for name, sources, libs in C_TESTS:
            print("[运行] %s ..." % name, flush=True)
            missing = [s for s in sources if not os.path.exists(os.path.join(ROOT, s))]
            if missing:
                results.append({"name": name, "status": "FAIL", "pass": 0, "fail": 1, "skip": 0,
                                "time": 0.0, "note": "缺少源文件: " + ", ".join(missing),
                                "out": "", "static": ""})
                continue
            extra_args = None
            if name == "test_scan_fusion":
                fixture_dir = os.path.join(TMP, "scan_fusion_fixtures")
                gen_rc, gen_out, _, _ = run_proc(
                    [sys.executable, os.path.join(SCRIPTS, "gen_scan_fusion_fixtures.py"), fixture_dir],
                    cwd=ROOT, timeout=120)
                if gen_rc != 0:
                    results.append({"name": name, "status": "FAIL", "pass": 0, "fail": 1, "skip": 0,
                                    "time": 0.0, "note": "夹具生成失败 (rc=%d)" % gen_rc,
                                    "out": gen_out[-4000:], "static": ""})
                    print("        -> FAIL  夹具生成失败 (rc=%d) %s" % (gen_rc, gen_out.strip()[:160]), flush=True)
                    continue
                extra_args = [fixture_dir]
            r = run_c_test(msvc, sdk, sdk_ver, name, sources, libs, args.keep, extra_args=extra_args)
            print("        -> %s  PASS=%d FAIL=%d SKIP=%d  (%.1fs) %s" % (
                r["status"], r["pass"], r["fail"], r["skip"], r["time"], r["note"]), flush=True)
            results.append(r)
    else:
        print("[警告] 未找到 MSVC cl.exe，跳过所有 C 测试并标记 FAIL")
        for name, _, _ in C_TESTS:
            results.append({"name": name, "status": "FAIL", "pass": 0, "fail": 1, "skip": 0,
                            "time": 0.0, "note": "未找到 MSVC cl.exe", "out": "", "static": ""})

    for js in JS_TESTS:
        print("[运行] %s ..." % js, flush=True)
        r = run_js_test(os.path.join(SCRIPTS, js), node_exe)
        print("        -> %s  PASS=%d FAIL=%d SKIP=%d  (%.1fs) %s" % (
            r["status"], r["pass"], r["fail"], r["skip"], r["time"], r["note"]), flush=True)
        results.append(r)

    for py in PY_TESTS:
        print("[运行] %s ..." % py, flush=True)
        r = run_py_test(os.path.join(SCRIPTS, py))
        print("        -> %s  PASS=%d FAIL=%d SKIP=%d  (%.1fs) %s" % (
            r["status"], r["pass"], r["fail"], r["skip"], r["time"], r["note"]), flush=True)
        results.append(r)

    # 汇总表
    print("\n" + "=" * 78)
    print("测试汇总")
    print("=" * 78)
    print("%-26s %-6s %7s %6s %6s %8s  %s" % ("测试", "状态", "PASS", "FAIL", "SKIP", "耗时(s)", "说明"))
    print("-" * 78)
    total_pass = total_fail = total_skip = 0
    failed_tests = 0
    for r in results:
        print("%-26s %-6s %7d %6d %6d %8.1f  %s" % (
            r["name"], r["status"], r["pass"], r["fail"], r["skip"], r["time"], r["note"]))
        total_pass += r["pass"]
        total_fail += r["fail"]
        total_skip += r["skip"]
        if r["status"] == "FAIL":
            failed_tests += 1
    print("-" * 78)
    print("测试项: %d  PASS %d  FAIL %d  SKIP %d" % (
        len(results), len(results) - failed_tests, failed_tests,
        sum(1 for r in results if r["status"] == "SKIP")))
    print("功能断言合计: PASS %d  FAIL %d  SKIP %d" % (total_pass, total_fail, total_skip))

    # 静态检查单独列出（不计入功能 PASS）
    for r in results:
        if r.get("static"):
            print("%s: %s" % (r["name"], r["static"]))

    # 失败项输出摘要
    if failed_tests:
        print("\n" + "=" * 78)
        print("失败项输出摘要（最后 40 行）")
        print("=" * 78)
        for r in results:
            if r["status"] == "FAIL":
                print("\n--- %s ---" % r["name"])
                lines = [ln for ln in r.get("out", "").splitlines() if ln.strip()]
                for ln in lines[-40:]:
                    print(ln)

    print("\n日志与临时构建目录: %s (%s)" % (TMP, "已保留 --keep" if args.keep else "已清理"))
    if not args.keep:
        shutil.rmtree(TMP, ignore_errors=True)

    if failed_tests > 0:
        print("总结果: FAIL（%d 个测试项失败）" % failed_tests)
        return 1
    print("总结果: PASS（全部测试通过%s）" % ("，含 SKIP 项，原因见上表/日志" if total_skip > 0 else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
