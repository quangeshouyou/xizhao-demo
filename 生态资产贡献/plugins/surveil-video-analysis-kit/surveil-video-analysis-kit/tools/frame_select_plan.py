#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
frame_select_plan —— 监控视频抽帧计划生成（surveil-video-analysis-kit）
=====================================================================

按视频时长生成可执行的抽帧时间点：
- ratio：按时间比例智能选帧（5 帧默认 0.05/0.25/0.45/0.65/0.85，避开片头片尾黑帧）
- uniform：均匀分布
- 可限定时间窗 [start, end]

CLI：
    python tools/frame_select_plan.py --duration 120 [--frames 5] [--mode ratio] \
        [--window 10 90] [--prefix cam1] [--output-json out.json]
"""

from __future__ import annotations

import argparse
import json
import sys

RATIO_POINTS = [0.05, 0.25, 0.45, 0.65, 0.85]


def plan_frames(duration, frames=5, mode='ratio', window=None, prefix='frame'):
    if duration is None or duration <= 0:
        raise ValueError('duration 必须大于 0')
    if frames < 1:
        raise ValueError('frames 必须 >= 1')
    if mode not in ('ratio', 'uniform'):
        raise ValueError('mode 必须为 ratio 或 uniform')
    w_start, w_end = 0.0, float(duration)
    if window:
        if len(window) != 2:
            raise ValueError('window 需要 [start, end]')
        w_start = max(0.0, float(window[0]))
        w_end = min(float(duration), float(window[1]))
        if w_end <= w_start:
            raise ValueError('window 无效：end 必须大于 start 且在时长范围内')
    span = w_end - w_start
    if mode == 'ratio':
        if frames == len(RATIO_POINTS):
            ratios = RATIO_POINTS
        else:
            ratios = [(i + 0.5) / frames for i in range(frames)]
        reason_base = '时间比例选帧（避开片头片尾）'
    else:
        ratios = [(i + 0.5) / frames for i in range(frames)]
        reason_base = '均匀抽帧'
    points = []
    for i, r in enumerate(ratios, 1):
        t = w_start + span * float(r)
        t = round(min(max(t, 0.0), float(duration)), 3)
        points.append({
            'seq': i,
            'time_s': t,
            'timecode': '%02d:%02d:%02d' % (int(t // 3600), int((t % 3600) // 60), int(t % 60)),
            'filename': '%s_%03d_%06.2fs.jpg' % (prefix, i, t),
            'ratio_in_window': round(float(r), 4),
            'reason': reason_base,
        })
    return {
        'tool': 'frame_select_plan',
        'duration_s': float(duration),
        'window': [round(w_start, 3), round(w_end, 3)],
        'mode': mode,
        'frame_count': len(points),
        'points': points,
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='监控视频抽帧计划生成')
    ap.add_argument('--duration', type=float, required=True)
    ap.add_argument('--frames', type=int, default=5)
    ap.add_argument('--mode', default='ratio', choices=['ratio', 'uniform'])
    ap.add_argument('--window', type=float, nargs=2, default=None, metavar=('START', 'END'))
    ap.add_argument('--prefix', default='frame')
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    res = plan_frames(args.duration, frames=args.frames, mode=args.mode,
                      window=args.window, prefix=args.prefix)
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
