#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
timestamp_convert —— 时间戳互转工具（digital-forensics-kit）
============================================================

支持的输入类型（--kind，缺省 auto 自动识别）：
  - unix_s   : Unix 秒（1970-01-01 起，整数或小数）
  - unix_ms  : Unix 毫秒（1970-01-01 起）
  - filetime : Windows FILETIME（1601-01-01 UTC 起，单位 100 纳秒）
  - webkit   : Chrome / WebKit 时间（1601-01-01 UTC 起，单位微秒）
  - ole      : OLE Automation 日期（1899-12-30 起的天数，浮点）
  - iso      : ISO 8601 时间字符串（无时区按 UTC 处理）

输出 JSON 包含：iso_utc、iso_local（本机时区）、unix_s、unix_ms、filetime、webkit、ole_date。
说明：OLE 日期在 Windows 中传统上按本地时间解释，本工具统一按 UTC 基准换算（忽略历史时区差异），
     用于取证粗略换算与比对；需要严格时区还原时请结合原始系统时区另行核对。

CLI：
    python tools/timestamp_convert.py --input 1700000000 [--kind auto] [--output-json out.json]
    python tools/timestamp_convert.py --input 0x1da2... --kind filetime
    python tools/timestamp_convert.py --input 2023-11-14T22:13:20Z

可被 import：from timestamp_convert import convert_timestamp, convert_datetime
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from datetime import datetime, timedelta, timezone

EPOCH_UNIX = datetime(1970, 1, 1, tzinfo=timezone.utc)
EPOCH_FILETIME = datetime(1601, 1, 1, tzinfo=timezone.utc)
EPOCH_OLE = datetime(1899, 12, 30, tzinfo=timezone.utc)

VALID_KINDS = ("auto", "unix_s", "unix_ms", "filetime", "webkit", "ole", "iso")


# ---------------------------------------------------------------------------
# 解析：各种输入 → UTC datetime
# ---------------------------------------------------------------------------

def _from_unix_seconds(value):
    return EPOCH_UNIX + timedelta(seconds=float(value))


def _from_unix_ms(value):
    return EPOCH_UNIX + timedelta(milliseconds=float(value))


def _from_filetime(ticks):
    ticks = int(ticks)
    if ticks < 0:
        raise ValueError("FILETIME 不能为负数")
    sub = ticks % 10  # 100ns 余数（微秒以下精度）
    micros = ticks // 10
    return EPOCH_FILETIME + timedelta(microseconds=micros), sub


def _from_webkit(micros):
    micros = int(micros)
    if micros < 0:
        raise ValueError("WebKit 时间不能为负数")
    return EPOCH_FILETIME + timedelta(microseconds=micros)


def _from_ole(days):
    return EPOCH_OLE + timedelta(days=float(days))


def _parse_iso(text):
    s = text.strip()
    if s.endswith("Z") or s.endswith("z"):
        s = s[:-1] + "+00:00"
    try:
        dt = datetime.fromisoformat(s)
    except ValueError:
        for fmt in ("%Y-%m-%d %H:%M:%S", "%Y-%m-%d %H:%M", "%Y-%m-%d"):
            try:
                dt = datetime.strptime(text.strip(), fmt)
                break
            except ValueError:
                dt = None
        if dt is None:
            raise ValueError("无法解析 ISO 时间: %r" % text)
    if dt.tzinfo is None:
        dt = dt.replace(tzinfo=timezone.utc)
    return dt.astimezone(timezone.utc)


def _parse_number(text):
    """解析十进制或 0x 十六进制数字，返回 int 或 float。"""
    s = str(text).strip().replace("_", "")
    try:
        if s.lower().startswith(("0x", "-0x", "+0x")):
            return int(s, 16)
        if any(ch in s for ch in (".", "e", "E")):
            return float(s)
        return int(s)
    except ValueError:
        raise ValueError("无法解析数值: %r" % text)


def detect_kind(value):
    """按数值范围自动识别时间戳类型。"""
    v = float(value)
    if v >= 1e17:
        return "filetime"
    if v >= 1e15:
        return "webkit"
    if v >= 1e11:
        return "unix_ms"
    if v >= 1e8:
        return "unix_s"
    if 20000 <= v <= 80000:
        return "ole"
    raise ValueError("无法自动识别时间戳类型（值=%r），请使用 --kind 显式指定" % (value,))


def convert_timestamp(value, kind="auto"):
    """将输入时间戳或 ISO 字符串转换为全部表示的 dict。"""
    raw_input = str(value)
    if kind not in VALID_KINDS:
        raise ValueError("不支持的 kind=%r，可选：%s" % (kind, ", ".join(VALID_KINDS)))

    extra = {}
    if kind == "auto":
        s = raw_input.strip()
        looks_iso = (len(s) >= 8 and ("-" in s) and not s.lower().startswith(("0x", "-0x")))
        if looks_iso:
            kind = "iso"
        else:
            num = _parse_number(s)
            kind = detect_kind(num)

    if kind == "iso":
        dt = _parse_iso(raw_input)
        if dt.microsecond:
            extra["sub_microsecond_note"] = "输入含微秒以下不可表示精度"
    else:
        num = _parse_number(raw_input)
        if kind == "unix_s":
            dt = _from_unix_seconds(num)
        elif kind == "unix_ms":
            dt = _from_unix_ms(num)
        elif kind == "filetime":
            dt, sub = _from_filetime(num)
            if sub:
                extra["sub_microsecond_ticks"] = sub
        elif kind == "webkit":
            dt = _from_webkit(num)
        elif kind == "ole":
            dt = _from_ole(num)
        else:  # pragma: no cover
            raise ValueError("不支持的 kind: %s" % kind)

    return convert_datetime(dt, kind_detected=kind, raw_input=raw_input, extra=extra)


def convert_datetime(dt, kind_detected=None, raw_input=None, extra=None):
    """将 datetime（naive 视为 UTC）转换为全部表示形式。"""
    if dt.tzinfo is None:
        dt = dt.replace(tzinfo=timezone.utc)
    dt = dt.astimezone(timezone.utc)
    extra = dict(extra or {})

    # 1601 起的微秒数与 100ns tick 数（整数精确运算）
    delta_ft = dt - EPOCH_FILETIME
    total_us = (delta_ft.days * 86400 + delta_ft.seconds) * 1_000_000 + delta_ft.microseconds
    filetime = total_us * 10
    webkit = total_us

    delta_unix = dt - EPOCH_UNIX
    unix_seconds_int = delta_unix.days * 86400 + delta_unix.seconds
    if delta_unix.microseconds == 0:
        unix_s = unix_seconds_int
    else:
        unix_s = round(unix_seconds_int + delta_unix.microseconds / 1_000_000.0, 6)
    unix_ms = int(round(unix_s * 1000))

    ole_days = (dt - EPOCH_OLE).total_seconds() / 86400.0
    ole_date = round(ole_days, 8)

    iso_utc = dt.strftime("%Y-%m-%dT%H:%M:%S") + (".%06d" % dt.microsecond if dt.microsecond else "") + "Z"
    # 转本机时区：Windows 上 1970 年之前的时间可能触发本地时区转换异常，此时降级为 null
    try:
        local_dt = dt.astimezone()
        iso_local = local_dt.isoformat(timespec="seconds" if dt.microsecond == 0 else "microseconds")
        offset_local = local_dt.strftime("%z")
    except (OSError, OverflowError, ValueError):
        local_dt = None
        iso_local = None
        offset_local = None
        extra.setdefault("local_time_note", "本机时区转换不可用（平台限制），请参考 iso_utc")

    result = {
        "tool": "timestamp_convert",
        "input": raw_input,
        "kind_detected": kind_detected,
        "iso_utc": iso_utc,
        "iso_local": iso_local,
        "utc_offset_local": offset_local,
        "readable_utc": dt.strftime("%Y-%m-%d %H:%M:%S UTC"),
        "unix_s": unix_s,
        "unix_ms": unix_ms,
        "filetime": filetime,
        "webkit": webkit,
        "ole_date": ole_date,
    }
    if extra:
        result.update(extra)
    return result


def build_parser():
    parser = argparse.ArgumentParser(
        prog="timestamp_convert.py",
        description="时间戳互转：unix 秒/毫秒、Windows FILETIME、Chrome/WebKit、OLE 日期与 ISO 8601",
    )
    parser.add_argument("--input", required=True, help="待转换的时间戳（十进制/0x 十六进制）或 ISO 时间字符串")
    parser.add_argument("--kind", choices=list(VALID_KINDS), default="auto",
                        help="输入类型（默认 auto 自动识别）")
    parser.add_argument("--output-json", default=None, help="可选：结果 JSON 输出文件路径")
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        result = convert_timestamp(args.input, args.kind)
    except (ValueError, OverflowError, OSError) as exc:
        print(json.dumps({"tool": "timestamp_convert", "error": str(exc)}, ensure_ascii=False), file=sys.stderr)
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
