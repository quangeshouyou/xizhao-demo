#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
memory_conflict —— 新旧记忆事实冲突检测（case-memory-kit）
=======================================================

比对已有记忆与新写入记忆中的结构化事实 facts（entity/slot/value/time）：
- 同实体同属性同取值 → 一致
- 同实体同属性不同取值 → 冲突（保留双方取值、来源文档与时间，建议人工复核）
- 双方任一缺失 time 也照常比对，不猜测哪方有效

CLI：
    python tools/memory_conflict.py --existing index.json --new-docs new_docs.json [--output-json out.json]
"""

from __future__ import annotations

import argparse
import json
import os
import sys


def _norm(s):
    return ''.join(str(s or '').split()).lower()


def _load_docs(obj):
    if isinstance(obj, dict):
        if 'docs' in obj:
            return obj['docs']
        return [obj]
    return obj


def detect_conflicts(existing_docs, new_docs):
    ex_facts = []
    for d in _load_docs(existing_docs):
        for f in (d.get('facts') or []):
            ex_facts.append({
                'doc_id': d.get('id'), 'title': d.get('title'), 'time': d.get('time'),
                'entity': f.get('entity'), 'slot': f.get('slot'), 'value': f.get('value'),
                'time_fact': f.get('time'),
                'key': (_norm(f.get('entity')), _norm(f.get('slot'))),
                'nv': _norm(f.get('value')),
            })
    conflicts, consistent = [], []
    checked = 0
    for d in _load_docs(new_docs):
        for f in (d.get('facts') or []):
            checked += 1
            key = (_norm(f.get('entity')), _norm(f.get('slot')))
            nv = _norm(f.get('value'))
            for ef in ex_facts:
                if ef['key'] != key:
                    continue
                if ef['nv'] == nv:
                    consistent.append({
                        'entity': f.get('entity'), 'slot': f.get('slot'), 'value': f.get('value'),
                        'existing_doc_id': ef['doc_id'], 'new_doc_id': d.get('id'),
                    })
                else:
                    conflicts.append({
                        'entity': f.get('entity'),
                        'slot': f.get('slot'),
                        'existing_value': ef['value'],
                        'new_value': f.get('value'),
                        'existing_doc_id': ef['doc_id'],
                        'existing_doc_title': ef['title'],
                        'existing_time': ef['time'],
                        'new_doc_id': d.get('id'),
                        'new_doc_title': d.get('title'),
                        'new_time': d.get('time'),
                        'suggestion': '同实体同属性取值不一致，请人工复核并确认现行有效值（系统不自动覆盖）',
                    })
    return {
        'tool': 'memory_conflict',
        'existing_fact_count': len(ex_facts),
        'checked_new_facts': checked,
        'conflict_count': len(conflicts),
        'consistent_count': len(consistent),
        'conflicts': conflicts,
        'consistent': consistent[:50],
        'warnings': [] if (d_has_facts(existing_docs) or checked) else ['双方均未提供 facts，无法检测冲突'],
    }


def d_has_facts(obj):
    return any((d.get('facts') or []) for d in _load_docs(obj))


def main(argv=None):
    ap = argparse.ArgumentParser(description='新旧记忆事实冲突检测')
    ap.add_argument('--existing', required=True, help='已有记忆索引/文档 JSON 文件')
    ap.add_argument('--new-docs', required=True, help='新记忆文档 JSON 文件或 JSON 字符串')
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    with open(args.existing, encoding='utf-8') as f:
        existing = json.load(f)
    if os.path.isfile(args.new_docs):
        with open(args.new_docs, encoding='utf-8') as f:
            new_docs = json.load(f)
    else:
        new_docs = json.loads(args.new_docs)
    res = detect_conflicts(existing, new_docs)
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
