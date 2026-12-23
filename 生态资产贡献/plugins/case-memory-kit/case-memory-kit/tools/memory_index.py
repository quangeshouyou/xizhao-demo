#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
memory_index —— 案件记忆索引构建（case-memory-kit）
=================================================

把记忆文档数组构建为 BM25F 索引 JSON：四字段（title/entities/tags/content）
词频与长度、全局 IDF、平均字段长度、同义词表与原始文档（含 facts）。

文档字段：
    id, title, content, entities[], tags[], time(ISO), facts[{entity, slot, value, time}]

CLI：
    python tools/memory_index.py --docs docs.json --output index.json [--synonyms syn.json]
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys

from mem_core import (DEFAULT_SYNONYMS, FIELD_WEIGHTS, term_freq, tokenize)

FIELD_TEXT = {
    'title': lambda d: str(d.get('title') or ''),
    'content': lambda d: str(d.get('content') or ''),
    'entities': lambda d: ' '.join(str(x) for x in (d.get('entities') or [])),
    'tags': lambda d: ' '.join(str(x) for x in (d.get('tags') or [])),
}


def build_index(docs, synonyms=None):
    if not isinstance(docs, list):
        raise ValueError('docs 必须是数组')
    syn = dict(DEFAULT_SYNONYMS)
    if synonyms:
        syn.update(synonyms)
    out_docs = []
    df = {}
    field_len_sum = {f: 0 for f in FIELD_WEIGHTS}
    for i, d in enumerate(docs):
        if not isinstance(d, dict):
            continue
        tf_all = {}
        lengths = {}
        doc_terms = set()
        for field, fn in FIELD_TEXT.items():
            toks = tokenize(fn(d))
            tf = term_freq(toks)
            tf_all[field] = tf
            lengths[field] = len(toks)
            field_len_sum[field] += len(toks)
            doc_terms.update(tf.keys())
        for term in doc_terms:
            df[term] = df.get(term, 0) + 1
        out_docs.append({
            'id': d.get('id') or ('doc_%03d' % (i + 1)),
            'title': d.get('title') or '',
            'content': d.get('content') or '',
            'entities': d.get('entities') or [],
            'tags': d.get('tags') or [],
            'time': d.get('time'),
            'facts': d.get('facts') or [],
            'lengths': lengths,
            'tf': tf_all,
        })
    n = len(out_docs)
    avg_len = {f: (field_len_sum[f] / float(n) if n else 1.0) or 1.0 for f in FIELD_WEIGHTS}
    idf = {}
    for term, c in df.items():
        idf[term] = round(math.log(1.0 + (n - c + 0.5) / (c + 0.5)), 6)
    return {
        'tool': 'memory_index',
        'version': 1,
        'doc_count': n,
        'field_weights': FIELD_WEIGHTS,
        'avg_len': {k: round(v, 4) for k, v in avg_len.items()},
        'vocabulary_size': len(df),
        'idf': idf,
        'synonyms': syn,
        'docs': out_docs,
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='构建案件记忆 BM25F 索引')
    ap.add_argument('--docs', required=True, help='文档 JSON 文件路径或 JSON 字符串')
    ap.add_argument('--synonyms', default='', help='可选：同义词 JSON 文件路径')
    ap.add_argument('--output', required=True, help='索引输出 JSON 路径')
    args = ap.parse_args(argv)
    if os.path.isfile(args.docs):
        with open(args.docs, encoding='utf-8') as f:
            docs = json.load(f)
    else:
        docs = json.loads(args.docs)
    if isinstance(docs, dict):
        docs = docs.get('docs') or []
    synonyms = None
    if args.synonyms:
        with open(args.synonyms, encoding='utf-8') as f:
            synonyms = json.load(f)
    idx = build_index(docs, synonyms=synonyms)
    with open(args.output, 'w', encoding='utf-8') as f:
        json.dump(idx, f, ensure_ascii=False)
    print(json.dumps({
        'tool': 'memory_index', 'output': os.path.abspath(args.output),
        'doc_count': idx['doc_count'], 'vocabulary_size': idx['vocabulary_size'],
        'avg_len': idx['avg_len'],
    }, ensure_ascii=False, indent=2))
    return 0


if __name__ == '__main__':
    sys.exit(main())
