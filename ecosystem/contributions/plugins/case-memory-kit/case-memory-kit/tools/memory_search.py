#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
memory_search —— 案件长期记忆检索（case-memory-kit）
==================================================

检索管线：查询分词 → 同义词扩展 → 多字段 BM25F → 实体精确加权 →
时间衰减（半衰期）→ 归一化 → MMR 多样性去重 → Top-K。

CLI：
    python tools/memory_search.py --index index.json --query "仓库盗窃 监控" \
        --top-k 5 --half-life-days 180 --mmr-lambda 0.75 [--now 2026-12-23] [--output-json out.json]
"""

from __future__ import annotations

import argparse
import datetime
import json
import sys

from mem_core import (bigrams, bm25f_score, entity_bonus, mmr_select, parse_time,
                      recency_decay, tokenize)


def _expand_query(query, synonyms):
    """返回 [(term, weight)]，同义词扩展词权重 0.6。"""
    base_tokens = tokenize(query)
    weights = {}
    for t in base_tokens:
        weights[t] = max(weights.get(t, 0.0), 1.0)
    q_lower = (query or '').lower()
    for key, syns in (synonyms or {}).items():
        if key and (key in query or key.lower() in q_lower or key in base_tokens):
            for sw in syns or []:
                for t in tokenize(sw):
                    if t not in weights:
                        weights[t] = 0.6
    return sorted(weights.items(), key=lambda x: (-x[1], x[0]))


def _snippet(doc, matched):
    content = str(doc.get('content') or '')
    if not content:
        return ''
    for t in matched:
        i = content.lower().find(t.lower())
        if i >= 0 and len(t) >= 2:
            a = max(0, i - 50)
            b = min(len(content), i + 120)
            return ('…' if a > 0 else '') + content[a:b] + ('…' if b < len(content) else '')
    return content[:160] + ('…' if len(content) > 160 else '')


def search_index(index, query, top_k=5, half_life_days=180, mmr_lambda=0.75, now=None):
    docs = index.get('docs') or []
    idf = index.get('idf') or {}
    avg_len = index.get('avg_len') or {}
    synonyms = index.get('synonyms') or {}
    if now is None:
        now_dt = datetime.datetime.now()
    elif isinstance(now, datetime.datetime):
        now_dt = now
    else:
        now_dt = parse_time(now)
    query_terms = _expand_query(query, synonyms)
    expanded = sorted({t for t, w in query_terms if w < 1.0})

    candidates = []
    for d in docs:
        s, matched = bm25f_score(query_terms, d, idf, avg_len, synonyms)
        if s <= 0:
            continue
        e_bonus, e_hits = entity_bonus(query, d.get('entities') or [])
        rec = recency_decay(d.get('time'), now_dt, half_life_days)
        final = s * (1.0 + e_bonus) * rec
        candidates.append({
            'id': d.get('id'),
            'title': d.get('title'),
            'time': d.get('time'),
            'score': round(final, 6),
            'raw_bm25': round(s, 6),
            'entity_boost': round(e_bonus, 4),
            'entity_hits': e_hits,
            'recency': round(rec, 4),
            'matched_terms': sorted(set(matched))[:30],
            'expanded_terms': [t for t in expanded if t in matched][:20],
            'snippet': _snippet(d, matched),
            'sim_text': bigrams(str(d.get('title') or '') + ' ' + str(d.get('content') or '')),
        })
    if not candidates:
        return {
            'tool': 'memory_search', 'query': query, 'top_k': top_k,
            'query_terms': [t for t, _w in query_terms], 'expanded_terms': expanded,
            'result_count': 0, 'results': [],
            'now': now_dt.strftime('%Y-%m-%dT%H:%M:%S') if now_dt else None,
            'warnings': ['没有命中的记忆文档'],
        }
    max_score = max(c['score'] for c in candidates) or 1.0
    for c in candidates:
        c['score'] = round(c['score'] / max_score, 4)
    picked = mmr_select(candidates, int(top_k), lam=float(mmr_lambda))
    for c in picked:
        c.pop('sim_text', None)
        c['score'] = c['score']
    return {
        'tool': 'memory_search',
        'query': query,
        'top_k': top_k,
        'query_terms': [t for t, _w in query_terms][:60],
        'expanded_terms': expanded[:30],
        'half_life_days': half_life_days,
        'mmr_lambda': mmr_lambda,
        'now': now_dt.strftime('%Y-%m-%dT%H:%M:%S') if now_dt else None,
        'result_count': len(picked),
        'results': picked,
        'warnings': [],
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='案件长期记忆检索')
    ap.add_argument('--index', required=True)
    ap.add_argument('--query', required=True)
    ap.add_argument('--top-k', type=int, default=5)
    ap.add_argument('--half-life-days', type=float, default=180)
    ap.add_argument('--mmr-lambda', type=float, default=0.75)
    ap.add_argument('--now', default='')
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    with open(args.index, encoding='utf-8') as f:
        index = json.load(f)
    res = search_index(index, args.query, top_k=args.top_k,
                       half_life_days=args.half_life_days, mmr_lambda=args.mmr_lambda,
                       now=args.now or None)
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
