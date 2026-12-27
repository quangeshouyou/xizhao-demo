#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
file_hash —— 文件哈希校验工具（digital-forensics-kit）
=====================================================

计算指定文件的 SHA-256 / MD5 哈希值、字节大小与修改时间，输出 JSON。
用于电子数据完整性校验、证据入库前后的同一性核对。

CLI：
    python tools/file_hash.py --input <文件路径> [--algorithms sha256,md5] [--output-json <结果.json>]

输出 JSON 示例：
    {
      "tool": "file_hash",
      "file": "E:/data/sample.bin",
      "name": "sample.bin",
      "size_bytes": 1234,
      "hashes": {"sha256": "…", "md5": "…"},
      "sha256": "…",
      "md5": "…",
      "modified_utc": "2026-12-19T02:00:00Z",
      "algorithm_note": "MD5 仅用于历史比对/完整性辅助，不建议单独作为电子数据同一性认定依据。"
    }

可被 import：from file_hash import hash_file, compute_hashes
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import sys
from datetime import datetime, timezone

SUPPORTED_ALGORITHMS = ("sha256", "md5")
CHUNK_SIZE = 1024 * 1024  # 1 MiB


def compute_hashes(path, algorithms=SUPPORTED_ALGORITHMS, chunk_size=CHUNK_SIZE):
    """流式计算文件哈希，返回 (hashes_dict, size_bytes)。

    参数：
        path: 文件路径。
        algorithms: 算法名称可迭代对象，支持 "sha256" / "md5"。
        chunk_size: 分块读取大小（字节）。
    """
    algos = []
    for a in algorithms:
        a = str(a).strip().lower()
        if a not in SUPPORTED_ALGORITHMS:
            raise ValueError("不支持的哈希算法: %r（仅支持 %s）" % (a, ", ".join(SUPPORTED_ALGORITHMS)))
        if a not in algos:
            algos.append(a)
    if not algos:
        raise ValueError("algorithms 不能为空")

    hashers = {a: hashlib.new(a) for a in algos}
    size = 0
    with open(path, "rb") as fh:
        while True:
            chunk = fh.read(chunk_size)
            if not chunk:
                break
            size += len(chunk)
            for h in hashers.values():
                h.update(chunk)
    return {a: hashers[a].hexdigest() for a in algos}, size


def hash_file(path, algorithms=SUPPORTED_ALGORITHMS):
    """计算文件哈希并返回结构化 dict（字段见模块文档）。"""
    abs_path = os.path.abspath(path)
    if not os.path.isfile(abs_path):
        raise FileNotFoundError("文件不存在或不是普通文件: %s" % abs_path)

    hashes, size = compute_hashes(abs_path, algorithms)
    st = os.stat(abs_path)
    mtime = datetime.fromtimestamp(st.st_mtime, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

    result = {
        "tool": "file_hash",
        "file": abs_path,
        "name": os.path.basename(abs_path),
        "size_bytes": size,
        "hashes": hashes,
        "modified_utc": mtime,
    }
    # 同时在顶层给出算法结果，便于调用方直接读取
    for a, v in hashes.items():
        result[a] = v
    if "md5" in hashes:
        result["algorithm_note"] = "MD5 仅用于历史比对/完整性辅助，不建议单独作为电子数据同一性认定依据。"
    return result


def build_parser():
    parser = argparse.ArgumentParser(
        prog="file_hash.py",
        description="计算文件的 SHA-256 / MD5 / 大小，输出 JSON",
    )
    parser.add_argument("--input", required=True, help="待计算哈希的文件路径")
    parser.add_argument("--algorithms", default="sha256,md5",
                        help="逗号分隔的算法列表（sha256,md5），默认两者都算")
    parser.add_argument("--output-json", default=None, help="可选：结果 JSON 输出文件路径")
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    algorithms = [a.strip().lower() for a in args.algorithms.split(",") if a.strip()]
    try:
        result = hash_file(args.input, algorithms)
    except (ValueError, OSError) as exc:
        print(json.dumps({"tool": "file_hash", "error": str(exc)}, ensure_ascii=False), file=sys.stderr)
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
