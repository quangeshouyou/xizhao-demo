#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
cross_case_link —— 跨案串并加权相似度（case-insight-kit）
=======================================================

输入案件数组（case_id/title/entities{person,phone,plate,address,item,time}）：
对不同案件两两比较共享实体，按类型权重计算相似度 1 - Π(1 - w_i)，
输出串并候选对、共享实体与中文依据。

CLI：
    python tools/cross_case_link.py --cases cases.json [--min-score 0.5] [--output-json out.json]
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys

TYPE_WEIGHTS = {
    'phone': 0.95,
    'plate': 0.90,
    'person': 0.70,
    'address': 0.55,
    'item': 0.45,
    'time': 0.35,
}
TYPE_CN = {
    'phone': '手机号', 'plate': '车牌', 'person': '人员',
    'address': '地址', 'item': '物品', 'time': '时间',
}


def norm_entity(v):
    s = str(v or '').strip().upper()
    s = re.sub(r'[\s·•\-_()（）]', '', s)
    return s


def _case_entities(case):
    ents = case.get('entities') or {}
    out = {}
    for t in TYPE_WEIGHTS:
        vals = ents.get(t) or []
        if isinstance(vals, str):
            vals = [vals]
        s = set(norm_entity(v) for v in vals if str(v).strip())
        if s:
            out[t] = s
    return out


def link_cases(cases, min_score=0.5):
    if not isinstance(cases, list):
        raise ValueError('cases 必须是数组')
    parsed = []
    for i, c in enumerate(cases):
        if not isinstance(c, dict):
            continue
        parsed.append({
            'id': str(c.get('case_id') or c.get('case_no') or c.get('id') or ('case_%d' % (i + 1))),
            'title': c.get('title') or '',
            'ents': _case_entities(c),
        })
    pairs = []
    for i in range(len(parsed)):
        for j in range(i + 1, len(parsed)):
            a, b = parsed[i], parsed[j]
            shared = []
            prod = 1.0
            for t, w in TYPE_WEIGHTS.items():
                common = (a['ents'].get(t) or set()) & (b['ents'].get(t) or set())
                for val in sorted(common):
                    shared.append({'type': t, 'type_cn': TYPE_CN[t], 'value': val, 'weight': w})
                    prod *= (1.0 - w)
            score = round(1.0 - prod, 4) if shared else 0.0
            if not shared or score < min_score:
                continue
            reasons = ['共享%s：%s（权重 %.2f）' % (s['type_cn'], s['value'], s['weight']) for s in shared]
            pairs.append({
                'a': {'case_id': a['id'], 'title': a['title']},
                'b': {'case_id': b['id'], 'title': b['title']},
                'score': score,
                'shared': shared,
                'reasons': reasons,
            })
    pairs.sort(key=lambda p: (-p['score'], p['a']['case_id'], p['b']['case_id']))
    warnings = []
    if len(parsed) < 2:
        warnings.append('案件数少于 2，无法进行跨案串并')
    if not any(p['ents'] for p in parsed):
        warnings.append('案件未提供任何实体')
    return {
        'tool': 'cross_case_link',
        'case_count': len(parsed),
        'min_score': min_score,
        'pair_count': len(pairs),
        'pairs': pairs,
        'warnings': warnings,
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='跨案串并加权相似度')
    ap.add_argument('--cases', required=True, help='案件数组 JSON 文件路径或 JSON 字符串')
    ap.add_argument('--min-score', type=float, default=0.5)
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    raw = args.cases
    if os.path.isfile(raw):
        with open(raw, encoding='utf-8') as f:
            cases = json.load(f)
    else:
        cases = json.loads(raw)
    if isinstance(cases, dict):
        cases = cases.get('cases') or []
    res = link_cases(cases, min_score=args.min_score)
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
