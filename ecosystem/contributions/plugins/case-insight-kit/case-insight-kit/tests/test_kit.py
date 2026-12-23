#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""case-insight-kit 本地自测（纯标准库，离线运行）。"""

from __future__ import annotations

import datetime
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, 'tools'))

from evidence_health import assess                 # noqa: E402
from cross_case_link import link_cases             # noqa: E402
from hypothesis_rank import rank_hypotheses        # noqa: E402


class TestHealth(unittest.TestCase):
    def test_full_case_high_score(self):
        case = {
            'case_id': 'A1',
            'evidence': [
                {'id': 'e1', 'hash': 'abc', 'source': '现场东门', 'collected_at': '2026-12-20 10:00:00',
                 'custody': [{'time': '2026-12-20 10:00:00'}, {'time': '2026-12-20 11:00:00'}]},
                {'id': 'e2', 'hash': 'def', 'source': '监控导出', 'collected_at': '2026-12-20 10:30:00',
                 'custody': [{'time': '2026-12-20 10:30:00'}]},
            ],
            'documents': [
                {'id': 'd1', 'number': 'X-001', 'date': '2026-12-20', 'signed': True},
                {'id': 'd2', 'number': 'X-002', 'date': '2026-12-20', 'signed': True},
            ],
            'deadlines': [{'id': 'dl1', 'due': '2026-12-25', 'done': True}],
        }
        res = assess(case, as_of=datetime.datetime(2026, 12, 23))
        self.assertEqual(res['score'], 100.0)
        self.assertEqual(res['level'], '优')
        self.assertEqual(res['issue_count'], 0)

    def test_missing_fields_and_overdue(self):
        case = {
            'case_id': 'A2',
            'evidence': [
                {'id': 'e1', 'source': '现场', 'collected_at': '2026-12-20 10:00:00'},
                {'id': 'e2', 'hash': 'x', 'source': '现场', 'collected_at': '2026-12-20 10:00:00',
                 'custody': [{'time': '2026-12-21 10:00:00'}, {'time': '2026-12-20 10:00:00'}]},
            ],
            'documents': [{'id': 'd1', 'number': 'X-1', 'date': '', 'signed': False}],
            'deadlines': [{'id': 'dl1', 'due': '2026-12-01', 'done': False}],
        }
        res = assess(case, as_of=datetime.datetime(2026, 12, 23))
        self.assertLess(res['score'], 80)
        sev = {i['severity'] for i in res['issues']}
        self.assertIn('high', sev)
        self.assertTrue(any('逾期' in i['message'] for i in res['issues']))
        self.assertTrue(any('倒序' in i['message'] for i in res['issues']))
        self.assertIn('A2', res['summary'])

    def test_empty_case_issues(self):
        res = assess({'case_id': 'A3', 'evidence': []}, as_of=datetime.datetime(2026, 12, 23))
        self.assertLess(res['score'], 60)
        self.assertEqual(res['level'], '风险')
        self.assertTrue(any(i['dimension'] == 'evidence_integrity' for i in res['issues']))


class TestCrossCase(unittest.TestCase):
    def test_link(self):
        cases = [
            {'case_id': 'A', 'title': '仓库被盗案',
             'entities': {'person': ['张三'], 'phone': ['13800138000'], 'plate': ['京A12345'], 'address': ['东门仓库']}},
            {'case_id': 'B', 'title': '另一盗窃案',
             'entities': {'person': ['张三'], 'phone': ['138 0013 8000'], 'address': ['城西路口']}},
            {'case_id': 'C', 'title': '无关案',
             'entities': {'person': ['李四'], 'phone': ['13911112222']}},
        ]
        res = link_cases(cases, min_score=0.5)
        self.assertEqual(res['pair_count'], 1)
        p = res['pairs'][0]
        self.assertEqual({p['a']['case_id'], p['b']['case_id']}, {'A', 'B'})
        self.assertGreater(p['score'], 0.9)
        types = {s['type'] for s in p['shared']}
        self.assertEqual(types, {'person', 'phone'})
        self.assertTrue(any('手机号' in r for r in p['reasons']))

    def test_no_entities(self):
        res = link_cases([{'case_id': 'A'}, {'case_id': 'B'}])
        self.assertEqual(res['pair_count'], 0)
        self.assertTrue(res['warnings'])


class TestHypothesis(unittest.TestCase):
    def test_rank_and_normalize(self):
        hyps = [
            {'id': 'h1', 'claim': '外部人员夜间侵入盗窃', 'prior': 0.3,
             'support': [{'weight': 1.0, 'reliability': 1.0}], 'contradict': []},
            {'id': 'h2', 'claim': '内部人员监守自盗', 'prior': 0.3,
             'support': [], 'contradict': [{'weight': 1.0, 'reliability': 1.0}]},
        ]
        res = rank_hypotheses(hyps)
        self.assertEqual(res['ranked'][0]['id'], 'h1')
        self.assertEqual(res['top_hypothesis']['id'], 'h1')
        self.assertGreater(res['ranked'][0]['posterior'], res['ranked'][1]['posterior'])
        total_norm = sum(it['normalized'] for it in res['ranked'])
        self.assertAlmostEqual(total_norm, 1.0, places=3)
        self.assertTrue(res['ranked'][0]['next_steps'])
        self.assertIn('disclaimer', res)

    def test_missing_prior_warning(self):
        res = rank_hypotheses([{'id': 'h1', 'claim': '缺先验'}])
        self.assertTrue(res['warnings'])
        self.assertAlmostEqual(res['ranked'][0]['prior'], 0.5, places=3)


if __name__ == '__main__':
    unittest.main(verbosity=2)
