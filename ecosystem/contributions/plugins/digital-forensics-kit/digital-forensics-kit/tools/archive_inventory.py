#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
archive_inventory —— ZIP/APK 归档清单工具（digital-forensics-kit）
==================================================================

功能：
  - 以只读方式打开 ZIP/APK（读取中央目录，不解压到磁盘）。
  - 逐条列出：名称、原始大小、压缩后大小、压缩方式、CRC32、SHA-256（流式计算内容哈希）。
  - 识别关键文件并汇总：
      * .so 原生库（含 ABI 推断，如 lib/arm64-v8a/libfoo.so）
      * .dex 文件（classes.dex 等）
      * AndroidManifest.xml
      * META-INF/ 元数据与签名文件（.RSA/.DSA/.EC/.SF、MANIFEST.MF）
      * resources.arsc、库/资源/资产目录计数
  - 自动判断是否为 APK（含 AndroidManifest.xml 且含 .dex 或扩展名为 .apk）。

CLI：
    python tools/archive_inventory.py --input app.apk [--output-json out.json]

可被 import：from archive_inventory import inspect_archive
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import sys
import zipfile

METHOD_NAMES = {
    0: "stored",
    1: "shrunk",
    6: "imploded",
    8: "deflated",
    9: "deflate64",
    12: "bzip2",
    14: "lzma",
    93: "zstd",
}
SIG_EXTS = (".rsa", ".dsa", ".ec")


def _method_name(code):
    return METHOD_NAMES.get(code, "type_%d" % code)


def _detect_abi(name):
    """从 lib/<abi>/xxx.so 推断 ABI，否则返回 unknown。"""
    parts = name.split("/")
    if len(parts) >= 3 and parts[0] == "lib":
        return parts[1]
    return "unknown"


def inspect_archive(path):
    """只读清点 ZIP/APK 归档，返回结构化 dict；非法归档抛出 ValueError。"""
    abs_path = os.path.abspath(path)
    if not os.path.isfile(abs_path):
        raise ValueError("文件不存在: %s" % abs_path)

    with open(abs_path, "rb") as fh:
        file_sha256 = hashlib.sha256(fh.read()).hexdigest()
    file_size = os.path.getsize(abs_path)

    if not zipfile.is_zipfile(abs_path):
        raise ValueError("不是有效的 ZIP/APK 归档（无法定位中央目录）: %s" % abs_path)

    entries = []
    native_libs = []
    dex_files = []
    meta_inf = []
    manifest = None
    resources = []
    other_notable = []
    signing_files = []
    abis = set()
    asset_count = 0
    res_count = 0
    file_count = 0
    dir_count = 0
    total_uncompressed = 0
    total_compressed = 0
    method_counter = {}

    with zipfile.ZipFile(abs_path, "r") as zf:
        for zi in zf.infolist():
            name = zi.filename
            method = _method_name(zi.compress_type)
            method_counter[method] = method_counter.get(method, 0) + 1
            if zi.is_dir():
                dir_count += 1
                entries.append({
                    "name": name,
                    "is_dir": True,
                    "size": 0,
                    "compressed_size": zi.compress_size,
                    "method": method,
                    "crc32": None,
                    "sha256": None,
                })
                continue

            file_count += 1
            total_uncompressed += zi.file_size
            total_compressed += zi.compress_size
            hasher = hashlib.sha256()
            read_size = 0
            try:
                with zf.open(zi, "r") as member:
                    while True:
                        chunk = member.read(1024 * 1024)
                        if not chunk:
                            break
                        hasher.update(chunk)
                        read_size += len(chunk)
            except (zipfile.BadZipFile, RuntimeError, OSError) as exc:
                raise ValueError("读取条目失败（%s）：%s" % (name, exc))
            sha = hasher.hexdigest()
            entry = {
                "name": name,
                "is_dir": False,
                "size": zi.file_size,
                "compressed_size": zi.compress_size,
                "method": method,
                "crc32": "%08x" % (zi.CRC & 0xFFFFFFFF),
                "sha256": sha,
            }
            entries.append(entry)

            lower = name.lower()
            base = lower.rsplit("/", 1)[-1]
            if name == "AndroidManifest.xml":
                manifest = {"name": name, "size": zi.file_size, "sha256": sha}
            if lower.endswith(".dex"):
                dex_files.append({"name": name, "size": zi.file_size, "sha256": sha})
            if lower.endswith(".so") or ".so." in base:
                abi = _detect_abi(name)
                abis.add(abi)
                native_libs.append({"name": name, "abi": abi, "size": zi.file_size, "sha256": sha})
            if name.startswith("META-INF/"):
                meta_inf.append({"name": name, "size": zi.file_size, "sha256": sha})
                if base.endswith(SIG_EXTS) or base.endswith(".sf") or base == "manifest.mf":
                    signing_files.append(name)
            if lower.endswith(".arsc"):
                resources.append({"name": name, "size": zi.file_size, "sha256": sha})
                other_notable.append(name)
            if name.startswith("assets/") and not zi.is_dir():
                asset_count += 1
            if name.startswith("res/") and not zi.is_dir():
                res_count += 1

    ext = os.path.splitext(abs_path)[1].lower()
    is_apk = manifest is not None and (len(dex_files) > 0 or ext == ".apk")

    result = {
        "tool": "archive_inventory",
        "file": abs_path,
        "name": os.path.basename(abs_path),
        "file_size_bytes": file_size,
        "sha256": file_sha256,
        "is_apk": is_apk,
        "summary": {
            "entry_count": len(entries),
            "file_count": file_count,
            "dir_count": dir_count,
            "total_uncompressed_bytes": total_uncompressed,
            "total_compressed_bytes": total_compressed,
            "compression_methods": dict(sorted(method_counter.items())),
            "dex_count": len(dex_files),
            "native_lib_count": len(native_libs),
            "abis": sorted(abis),
            "has_android_manifest": manifest is not None,
            "meta_inf_count": len(meta_inf),
            "has_signature_files": len(signing_files) > 0,
            "res_file_count": res_count,
            "assets_file_count": asset_count,
        },
        "key_files": {
            "android_manifest": manifest,
            "dex_files": dex_files,
            "native_libs": native_libs,
            "meta_inf": meta_inf,
            "signing_files": sorted(signing_files),
            "resources": resources,
            "other_notable": sorted(set(other_notable)),
        },
        "entries": entries,
    }
    return result


def build_parser():
    parser = argparse.ArgumentParser(
        prog="archive_inventory.py",
        description="只读列出 ZIP/APK 条目（大小/压缩方式/SHA-256）并识别 .so/.dex/Manifest/META-INF 等关键文件",
    )
    parser.add_argument("--input", required=True, help="待清点的 ZIP/APK 文件路径")
    parser.add_argument("--output-json", default=None, help="可选：结果 JSON 输出文件路径")
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        result = inspect_archive(args.input)
    except (ValueError, OSError) as exc:
        print(json.dumps({"tool": "archive_inventory", "error": str(exc)}, ensure_ascii=False), file=sys.stderr)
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
