#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
osd_time_normalize —— 监控 OSD 时间戳归一化与异常检测（surveil-video-analysis-kit）
================================================================================

从多行 OSD 文本/字幕/日志中识别常见日期时间格式，归一化为 ISO 与 epoch，
检测时间倒退、超长间隔与重复，输出时间线 JSON。

支持格式（按优先级）：
- 2026-12-20 14:03:22 / 2026/12/20 14:03:22 / 2026.12.20 14:03:22 / 2026年12月20日 14时03分22秒
- 20261220 140322 / 20261220140322
- 12-20 14:03:22（无年份，使用 --year，默认 2026）

CLI：
    python tools/osd_time_normalize.py --input osd.txt [--year 2026] [--gap-s 5] [--output-json out.json]
"""

from __future__ import annotations

import argparse
import calendar
import datetime
import json
import os
import re
import sys

PATTERNS = [
    # 2026-12-20 14:03:22 / 2026/12/20 14:03:22 / 2026.12.20 14:03:22
    re.compile(r'(\d{4})[-/.](\d{1,2})[-/.](\d{1,2})[\sT]*(\d{1,2}):(\d{2}):(\d{2})'),
    # 2026年12月20日 14时03分22秒（也接受 : 分隔）
    re.compile(r'(\d{4})年(\d{1,2})月(\d{1,2})日\s*(\d{1,2})[时:：](\d{1,2})[分:：](\d{1,2})秒?'),
    # 20261220 140322 或 20261220140322
    re.compile(r'(?<!\d)(\d{4})(\d{2})(\d{2})[\s_-]?(\d{2})(\d{2})(\d{2})(?!\d)'),
    # 12-20 14:03:22（无年份）
    re.compile(r'(?<!\d)(\d{1,2})[-/](\d{1,2})\s+(\d{1,2}):(\d{2}):(\d{2})(?!\d)'),
]


def parse_timestamp(text, year=2026):
    """从一行文本中提取第一个合法时间戳，返回 (iso, epoch, raw) 或 None。"""
    for idx, pat in enumerate(PATTERNS):
        m = pat.search(text or '')
        if not m:
            continue
        g = m.groups()
        try:
            if idx == 3:
                mo, da, hh, mm, ss = map(int, g)
                y = int(year)
            else:
                y, mo, da, hh, mm, ss = map(int, g)
            dt = datetime.datetime(y, mo, da, hh, mm, ss)
        except ValueError:
            continue
        iso = dt.strftime('%Y-%m-%dT%H:%M:%S')
        epoch = calendar.timegm(dt.timetuple())
        return iso, epoch, m.group(0)
    return None


def normalize_lines(lines, year=2026, gap_s=5):
    entries = []
    missing = []
    for i, line in enumerate(lines, 1):
        r = parse_timestamp(line, year=year)
        if not r:
            if (line or '').strip():
                missing.append({'line_no': i, 'text': (line or '')[:120]})
            continue
        iso, epoch, raw = r
        entries.append({'line_no': i, 'raw': raw, 'iso': iso, 'epoch': epoch,
                        'text': (line or '').strip()[:160]})
    jumps = []
    for k in range(1, len(entries)):
        prev, cur = entries[k - 1], entries[k]
        delta = cur['epoch'] - prev['epoch']
        if delta < 0:
            jumps.append({'type': 'backwards', 'from': prev['iso'], 'to': cur['iso'],
                          'delta_s': delta, 'line_no': cur['line_no']})
        elif delta > gap_s:
            jumps.append({'type': 'gap', 'from': prev['iso'], 'to': cur['iso'],
                          'delta_s': delta, 'line_no': cur['line_no']})
        elif delta == 0:
            jumps.append({'type': 'duplicate', 'from': prev['iso'], 'to': cur['iso'],
                          'delta_s': 0, 'line_no': cur['line_no']})
    span = (entries[-1]['epoch'] - entries[0]['epoch']) if len(entries) >= 2 else 0
    warnings = []
    if not entries:
        warnings.append('未识别到任何时间戳')
    if missing:
        warnings.append('%d 行未识别到时间戳' % len(missing))
    if any(j['type'] == 'backwards' for j in jumps):
        warnings.append('检测到时间倒退，可能存在多路视频拼接或 OSD 时钟回拨')
    return {
        'tool': 'osd_time_normalize',
        'count': len(entries),
        'year_assumed': int(year),
        'timezone_note': '无时区的 OSD 时间按 UTC 计算 epoch（naive），跨时区比对时需人工统一',
        'start_iso': entries[0]['iso'] if entries else None,
        'end_iso': entries[-1]['iso'] if entries else None,
        'span_seconds': span,
        'entries': entries,
        'missing_lines': missing[:50],
        'jumps': jumps,
        'anomalies': len(jumps),
        'warnings': warnings,
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='监控 OSD 时间戳归一化与异常检测')
    ap.add_argument('--input', default='', help='文本文件路径')
    ap.add_argument('--lines', nargs='*', default=None, help='直接提供文本行')
    ap.add_argument('--year', type=int, default=2026)
    ap.add_argument('--gap-s', type=int, default=5)
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    if args.lines is not None:
        lines = args.lines
    elif args.input:
        with open(args.input, encoding='utf-8', errors='replace') as f:
            lines = f.read().splitlines()
    else:
        raise SystemExit('需要 --input 或 --lines')
    res = normalize_lines(lines, year=args.year, gap_s=args.gap_s)
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
