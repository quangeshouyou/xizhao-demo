#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""case-memory-kit 本地自测（纯标准库，离线运行）。"""

from __future__ import annotations

import json
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, 'tools'))

from mem_core import tokenize, parse_time, recency_decay, mmr_select   # noqa: E402
from memory_index import build_index                                    # noqa: E402
from memory_search import search_index                                  # noqa: E402
from memory_conflict import detect_conflicts                            # noqa: E402

DOCS = [
    {'id': 'd1', 'title': '仓库被盗案现场勘查',
     'content': '2026年12月20日东门监控发现嫌疑人张某携带撬棍进入仓库，现场提取鞋印与指纹。',
     'entities': ['张某', '东门仓库'], 'tags': ['盗窃', '现场勘查'], 'time': '2026-12-20',
     'facts': [{'entity': '张某', 'slot': '手机号', 'value': '13800138000'}]},
    {'id': 'd2', 'title': '监控视频分析记录',
     'content': '东门摄像头拍到一辆京A12345轿车，驾驶员疑似嫌疑人，车辆向东行驶。',
     'entities': ['京A12345', '东门'], 'tags': ['监控', '车辆'], 'time': '2026-12-21'},
    {'id': 'd3', 'title': '询问笔录',
     'content': '证人李四称当晚看到两个人搬运纸箱。',
     'entities': ['李四'], 'tags': ['笔录'], 'time': '2026-12-19'},
    {'id': 'd4', 'title': '去年旧案失窃记录',
     'content': '去年仓库失窃案现场同样发现鞋印。',
     'entities': ['旧案'], 'tags': ['盗窃'], 'time': '2025-06-01'},
]


class TestCore(unittest.TestCase):
    def test_tokenize(self):
        t = tokenize('东门监控 ABC123 车辆')
        self.assertIn('东门', t)
        self.assertIn('监控', t)
        self.assertIn('abc123', t)
        self.assertIn('车辆', t)

    def test_time_and_decay(self):
        dt = parse_time('2026-12-20')
        self.assertIsNotNone(dt)
        now = parse_time('2026-12-23')
        r_recent = recency_decay('2026-12-20', now, 180)
        r_old = recency_decay('2025-06-01', now, 180)
        self.assertGreater(r_recent, 0.9)
        self.assertLess(r_old, 0.2)
        self.assertEqual(recency_decay('2026-12-20', now, 0), 1.0)


class TestIndexSearch(unittest.TestCase):
    def setUp(self):
        self.idx = build_index(DOCS)

    def test_index(self):
        self.assertEqual(self.idx['doc_count'], 4)
        self.assertGreater(self.idx['vocabulary_size'], 20)
        self.assertIn('avg_len', self.idx)
        self.assertEqual(self.idx['docs'][0]['id'], 'd1')
        self.assertGreater(self.idx['docs'][0]['tf']['title'].get('仓库', 0), 0)

    def test_search_basic_and_fields(self):
        res = search_index(self.idx, '东门 监控 盗窃', top_k=3, now='2026-12-23')
        self.assertGreaterEqual(res['result_count'], 1)
        r0 = res['results'][0]
        self.assertIn(r0['id'], ('d1', 'd2'))
        self.assertLessEqual(r0['score'], 1.0)
        self.assertGreater(r0['raw_bm25'], 0)
        self.assertTrue(r0['snippet'])
        self.assertTrue(r0['matched_terms'])

    def test_synonym_expansion(self):
        res = search_index(self.idx, '盗窃', top_k=4, now='2026-12-23')
        ids = [r['id'] for r in res['results']]
        self.assertIn('d1', ids)
        self.assertIn('d4', ids)
        self.assertTrue(res['expanded_terms'])

    def test_entity_boost(self):
        res = search_index(self.idx, '京A12345', top_k=3, now='2026-12-23')
        r0 = res['results'][0]
        self.assertEqual(r0['id'], 'd2')
        self.assertGreater(r0['entity_boost'], 0)
        self.assertIn('京A12345', r0['entity_hits'])

    def test_recency_prefers_recent(self):
        res = search_index(self.idx, '盗窃', top_k=4, now='2026-12-23', half_life_days=180)
        scores = {r['id']: r['score'] for r in res['results']}
        self.assertIn('d1', scores)
        self.assertIn('d4', scores)
        self.assertGreater(scores['d1'], scores['d4'])

    def test_mmr_diversity(self):
        idx = build_index([
            {'id': 'a', 'title': '东门监控', 'content': '东门监控拍到嫌疑人进入仓库', 'entities': [], 'tags': [], 'time': '2026-12-20'},
            {'id': 'b', 'title': '东门监控', 'content': '东门监控拍到嫌疑人进入仓库', 'entities': [], 'tags': [], 'time': '2026-12-20'},
            {'id': 'c', 'title': '东门监控补充', 'content': '东门监控显示嫌疑人驾驶车辆离开', 'entities': [], 'tags': [], 'time': '2026-12-20'},
        ])
        res = search_index(idx, '东门 监控 嫌疑人', top_k=2, mmr_lambda=0.3, now='2026-12-23')
        ids = [r['id'] for r in res['results']]
        self.assertEqual(len(ids), 2)
        self.assertIn('c', ids)  # 低 lambda 时避免选两条几乎相同的记忆

    def test_empty_query_no_hit(self):
        res = search_index(self.idx, '完全不存在的词汇xyz', top_k=3, now='2026-12-23')
        self.assertEqual(res['result_count'], 0)
        self.assertTrue(res['warnings'])


class TestConflict(unittest.TestCase):
    def test_conflict_and_consistent(self):
        existing = build_index(DOCS)
        new_conflict = [{'id': 'n1', 'title': '补充笔录', 'content': '张某使用手机号13900139000',
                         'time': '2026-12-22',
                         'facts': [{'entity': '张某', 'slot': '手机号', 'value': '13900139000'}]}]
        res = detect_conflicts(existing, new_conflict)
        self.assertEqual(res['conflict_count'], 1)
        c = res['conflicts'][0]
        self.assertEqual(c['entity'], '张某')
        self.assertEqual(c['slot'], '手机号')
        self.assertEqual(c['existing_value'], '13800138000')
        self.assertEqual(c['new_value'], '13900139000')
        self.assertEqual(c['existing_doc_id'], 'd1')

        new_same = [{'id': 'n2', 'title': '核对', 'content': '张某手机号核对一致',
                     'facts': [{'entity': '张某', 'slot': '手机号', 'value': '13800138000'}]}]
        res2 = detect_conflicts(existing, new_same)
        self.assertEqual(res2['conflict_count'], 0)
        self.assertEqual(res2['consistent_count'], 1)


if __name__ == '__main__':
    unittest.main(verbosity=2)
