#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
hypothesis_rank —— 假设推演排序（case-insight-kit）
=================================================

对假设列表做简化贝叶斯加权更新：
    logit = ln(prior/(1-prior)) + 1.2·Σ(weight×reliability)_support − 1.2·Σ(weight×reliability)_contradict
    posterior = sigmoid(logit)；再对所有假设做归一化相对置信度并排序。
输出后验、贡献分解、置信等级与下一步核查建议。

CLI：
    python tools/hypothesis_rank.py --hypotheses hypo.json [--output-json out.json]
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys


def _sigmoid(x):
    try:
        if x >= 0:
            z = math.exp(-x)
            return 1.0 / (1.0 + z)
        z = math.exp(x)
        return z / (1.0 + z)
    except OverflowError:
        return 0.0 if x < 0 else 1.0


def _evidence_sum(items):
    total = 0.0
    n = 0
    for it in items or []:
        if not isinstance(it, dict):
            continue
        w = float(it.get('weight', 0.0))
        r = float(it.get('reliability', 1.0))
        w = max(0.0, min(1.0, w))
        r = max(0.0, min(1.0, r))
        total += w * r
        n += 1
    return total, n


def rank_hypotheses(hypotheses):
    if not isinstance(hypotheses, list):
        raise ValueError('hypotheses 必须是数组')
    warnings = []
    items = []
    for i, h in enumerate(hypotheses):
        if not isinstance(h, dict):
            continue
        hid = str(h.get('id') or ('h_%02d' % (i + 1)))
        claim = h.get('claim') or h.get('title') or ''
        prior = h.get('prior')
        if prior is None or not (0.0 < float(prior) < 1.0):
            warnings.append('假设 %s 缺少有效先验（0<prior<1），按 0.5 计算' % hid)
            prior = 0.5
        prior = float(prior)
        sup_sum, sup_n = _evidence_sum(h.get('support'))
        con_sum, con_n = _evidence_sum(h.get('contradict'))
        logit = math.log(prior / (1.0 - prior)) + 1.2 * sup_sum - 1.2 * con_sum
        posterior = _sigmoid(logit)
        steps = list(h.get('next_steps') or [])
        if not steps:
            if sup_n == 0:
                steps.append('尚无支持证据：补充能够验证或排除该假设的物证/笔录/监控线索')
            if con_n > sup_n:
                steps.append('反驳证据多于支持证据：优先核实反驳证据的真实性与关联性')
            if sup_n and con_n == 0:
                steps.append('尝试寻找反证以检验该假设，避免确认偏误')
        items.append({
            'id': hid,
            'claim': claim,
            'prior': round(prior, 4),
            'support_sum': round(sup_sum, 4),
            'support_count': sup_n,
            'contradict_sum': round(con_sum, 4),
            'contradict_count': con_n,
            'logit': round(logit, 4),
            'posterior': round(posterior, 4),
            'next_steps': steps[:5],
        })
    total = sum(it['posterior'] for it in items) or 1.0
    for it in items:
        it['normalized'] = round(it['posterior'] / total, 4)
        p = it['posterior']
        it['confidence_level'] = '高' if p >= 0.7 else ('中' if p >= 0.4 else '低')
    items.sort(key=lambda x: (-x['posterior'], x['id']))
    for rank, it in enumerate(items, 1):
        it['rank'] = rank
    if not items:
        warnings.append('未提供有效假设')
    return {
        'tool': 'hypothesis_rank',
        'hypothesis_count': len(items),
        'ranked': items,
        'top_hypothesis': items[0] if items else None,
        'warnings': warnings,
        'disclaimer': '假设推演仅为侦查思路排序与证据补强提示，不构成事实认定或法律结论，需结合实物证据与人工判断。',
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='假设推演排序')
    ap.add_argument('--hypotheses', required=True, help='假设数组 JSON 文件路径或 JSON 字符串')
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    raw = args.hypotheses
    if os.path.isfile(raw):
        with open(raw, encoding='utf-8') as f:
            hyps = json.load(f)
    else:
        hyps = json.loads(raw)
    if isinstance(hyps, dict):
        hyps = hyps.get('hypotheses') or []
    res = rank_hypotheses(hyps)
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
