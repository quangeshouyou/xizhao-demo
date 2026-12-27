#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
cross_video_collide —— 多段监控视频事件跨视频碰撞关联（surveil-video-analysis-kit）
=================================================================================

输入事件数组（video/start/end/target/region/event），对来自不同视频的事件对：
- 时间重叠或间隔 <= window_s 才参与碰撞
- 目标（人/车/车牌）归一化后相同 → 强匹配
- 区域相同 → 辅助加分
计算置信分并输出候选关联对、匹配依据与排序。

CLI：
    python tools/cross_video_collide.py --events events.json \
        [--window-s 60] [--min-score 0.4] [--output-json out.json]
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys

from osd_time_normalize import parse_timestamp


def _epoch(ts):
    if isinstance(ts, (int, float)):
        return int(ts)
    r = parse_timestamp(str(ts))
    if r:
        return r[1]
    try:
        return int(float(ts))
    except Exception:
        return None


def norm_target(t):
    if t is None:
        return ''
    s = str(t).strip().upper()
    s = re.sub(r'[\s·•\-_()（）]', '', s)
    return s


def norm_region(r):
    if r is None:
        return ''
    return re.sub(r'\s+', '', str(r)).strip()


def collide(events, window_s=60, min_score=0.4):
    norm = []
    for i, e in enumerate(events):
        if not isinstance(e, dict):
            continue
        st = _epoch(e.get('start'))
        en = _epoch(e.get('end'),) if e.get('end') is not None else st
        if st is None:
            continue
        if en is None or en < st:
            en = st
        norm.append({
            'index': i,
            'id': e.get('id') or ('ev_%03d' % (i + 1)),
            'video': str(e.get('video') or ''),
            'start': st, 'end': en,
            'start_iso': e.get('start'),
            'end_iso': e.get('end'),
            'target': norm_target(e.get('target')),
            'target_raw': e.get('target'),
            'region': norm_region(e.get('region')),
            'region_raw': e.get('region'),
            'event': e.get('event') or '',
        })
    pairs = []
    for i in range(len(norm)):
        for j in range(i + 1, len(norm)):
            a, b = norm[i], norm[j]
            if a['video'] == b['video']:
                continue
            gap = 0
            if a['end'] < b['start']:
                gap = b['start'] - a['end']
            elif b['end'] < a['start']:
                gap = a['start'] - b['end']
            if gap > window_s:
                continue
            time_score = 1.0 if gap == 0 else max(0.0, 1.0 - gap / float(window_s))
            reasons = []
            if gap == 0:
                reasons.append('时间重叠')
            else:
                reasons.append('时间间隔 %ds（窗口 %ds）' % (gap, window_s))
            if a['target'] and b['target']:
                if a['target'] == b['target']:
                    t_score = 1.0
                    reasons.append('目标一致：%s' % (a['target_raw'] or a['target']))
                else:
                    t_score = 0.0
                    reasons.append('目标不同：%s vs %s' % (a['target_raw'], b['target_raw']))
            else:
                t_score = 0.0
                reasons.append('至少一方缺少目标标识')
            if a['region'] and b['region'] and a['region'] == b['region']:
                r_score = 1.0
                reasons.append('区域相同：%s' % (a['region_raw'] or a['region']))
            else:
                r_score = 0.0
            score = round(0.55 * time_score + 0.35 * t_score + 0.10 * r_score, 4)
            if score < min_score:
                continue
            if a['event'] and b['event'] and a['event'] == b['event']:
                reasons.append('事件类型一致：%s' % a['event'])
            pairs.append({
                'a': {'id': a['id'], 'video': a['video'], 'start': a['start_iso'], 'end': a['end_iso'],
                      'target': a['target_raw'], 'region': a['region_raw'], 'event': a['event']},
                'b': {'id': b['id'], 'video': b['video'], 'start': b['start_iso'], 'end': b['end_iso'],
                      'target': b['target_raw'], 'region': b['region_raw'], 'event': b['event']},
                'time_gap_s': gap,
                'score': score,
                'score_parts': {'time': round(time_score, 3), 'target': round(t_score, 3),
                                'region': round(r_score, 3)},
                'reasons': reasons,
            })
    pairs.sort(key=lambda p: (-p['score'], p['time_gap_s']))
    best = {}
    for p in pairs:
        for side in ('a', 'b'):
            eid = p[side]['id']
            if eid not in best:
                best[eid] = {'with': p['b' if side == 'a' else 'a']['id'],
                             'score': p['score'], 'time_gap_s': p['time_gap_s']}
    return {
        'tool': 'cross_video_collide',
        'event_count': len(events),
        'valid_event_count': len(norm),
        'window_s': window_s,
        'min_score': min_score,
        'pair_count': len(pairs),
        'pairs': pairs,
        'best_match_per_event': best,
        'warnings': ['无可用事件（缺少 start 时间或 events 为空）'] if not norm else [],
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='监控视频事件跨视频碰撞关联')
    ap.add_argument('--events', required=True, help='事件 JSON 文件路径或 JSON 字符串')
    ap.add_argument('--window-s', type=int, default=60)
    ap.add_argument('--min-score', type=float, default=0.4)
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    raw = args.events
    if os.path.isfile(raw):
        with open(raw, encoding='utf-8') as f:
            events = json.load(f)
    else:
        events = json.loads(raw)
    if isinstance(events, dict):
        events = events.get('events') or []
    res = collide(events, window_s=args.window_s, min_score=args.min_score)
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
