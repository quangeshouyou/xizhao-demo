#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""scene-semantic-kit 本地自测（纯标准库，离线运行）。"""

from __future__ import annotations

import json
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, 'tools'))

from parse_scene_command import parse_command          # noqa: E402
from apply_scene_actions import apply_scene            # noqa: E402
from summarize_scene import summarize_scene            # noqa: E402


def base_scene():
    return {
        'name': '测试现场',
        'rooms': [
            {'id': 'r_kitchen', 'name': '厨房', 'floor': 1},
            {'id': 'r_living', 'name': '客厅', 'floor': 1},
            {'id': 'r_main', 'name': '主卧', 'floor': 1},
            {'id': 'r_foyer', 'name': '玄关', 'floor': 1},
            {'id': 'r_up', 'name': '书房', 'floor': 2},
        ],
        'objects': [
            {'id': 'o_fridge', 'name': '冰箱', 'type': '家电', 'room': '厨房'},
            {'id': 'o_table', 'name': '餐桌', 'type': '家具', 'room': '厨房'},
            {'id': 'o_sofa', 'name': '沙发', 'type': '家具', 'room': '客厅'},
            {'id': 'o_tv', 'name': '电视', 'type': '家电', 'room': '客厅'},
            {'id': 'o_bed', 'name': '床', 'type': '家具', 'room': '主卧'},
            {'id': 'o_desk', 'name': '书桌', 'type': '家具', 'room': '书房', 'floor': 2},
        ],
        'markers': [],
        'camera': {},
        'selection': None,
    }


class TestParse(unittest.TestCase):
    def test_room_object_highlight(self):
        r = parse_command('把厨房的冰箱高亮')
        self.assertEqual(len(r['actions']), 1)
        a = r['actions'][0]
        self.assertEqual(a['op'], 'highlight')
        self.assertEqual(a['room_of_object'], '厨房')
        self.assertEqual(a['target_objects'], ['冰箱'])
        self.assertFalse(r['needs_clarify'])

    def test_hide_types_all(self):
        r = parse_command('隐藏所有家具')
        a = r['actions'][0]
        self.assertEqual(a['op'], 'hide')
        self.assertEqual(a['target_types'], ['家具'])
        self.assertTrue(a['params'].get('all'))

    def test_mark_foyer_as_evidence(self):
        r = parse_command('标记玄关为物证')
        a = r['actions'][0]
        self.assertEqual(a['op'], 'mark')
        self.assertEqual(a['target_rooms'], ['玄关'])
        self.assertEqual(a['target_objects'], [])
        self.assertFalse(r['needs_clarify'])

    def test_focus_and_solo_floor(self):
        r = parse_command('聚焦主卧')
        self.assertEqual(r['actions'][0]['op'], 'focus')
        r2 = parse_command('只显示二楼')
        self.assertEqual(r2['actions'][0]['op'], 'solo')
        self.assertEqual(r2['actions'][0]['floor'], 2)

    def test_opacity(self):
        r = parse_command('把客厅透明度调到30%')
        a = r['actions'][0]
        self.assertEqual(a['op'], 'opacity')
        self.assertEqual(a['target_rooms'], ['客厅'])
        self.assertAlmostEqual(a['params']['opacity'], 0.3, places=3)
        r2 = parse_command('厨房半透明')
        self.assertAlmostEqual(r2['actions'][0]['params']['opacity'], 0.5, places=3)

    def test_multi_clause_and_negation(self):
        r = parse_command('先高亮冰箱再隐藏沙发')
        self.assertEqual([a['op'] for a in r['actions']], ['highlight', 'hide'])
        r2 = parse_command('不要高亮冰箱')
        self.assertEqual(r2['actions'][0]['op'], 'highlight')
        self.assertTrue(r2['actions'][0]['negated'])

    def test_missing_target_clarify(self):
        r = parse_command('高亮')
        self.assertTrue(r['needs_clarify'])
        self.assertIn('target', r['missing'])
        self.assertTrue(r['clarify_hint'])
        r2 = parse_command('随便看看')
        self.assertTrue(r2['needs_clarify'])


class TestApply(unittest.TestCase):
    def _run(self, cmd, scene=None, **kw):
        sc = json.loads(json.dumps(scene or base_scene()))
        parsed = parse_command(cmd)
        return apply_scene(sc, parsed['actions'], clarify_hint=parsed.get('clarify_hint', ''), **kw)

    def test_highlight_and_audit(self):
        res = self._run('把厨房的冰箱高亮')
        objs = {o['id']: o for o in res['scene']['objects']}
        self.assertTrue(objs['o_fridge']['highlighted'])
        self.assertFalse(objs['o_sofa']['highlighted'])
        self.assertEqual(len(res['audit']), 1)
        self.assertEqual(res['audit'][0]['before'][0]['highlighted'], False)
        self.assertEqual(res['audit'][0]['after'][0]['highlighted'], True)
        self.assertTrue(res['audit'][0]['ts'].endswith('Z'))

    def test_hide_all_furniture(self):
        res = self._run('隐藏所有家具')
        objs = {o['id']: o for o in res['scene']['objects']}
        for oid in ('o_table', 'o_sofa', 'o_bed', 'o_desk'):
            self.assertFalse(objs[oid]['visible'])
        self.assertTrue(objs['o_fridge']['visible'])
        self.assertTrue(objs['o_tv']['visible'])

    def test_mark_room_and_object_and_unmark(self):
        res = self._run('标记玄关为物证', label='门锁痕迹')
        mks = res['scene']['markers']
        self.assertEqual(len(mks), 1)
        self.assertEqual(mks[0]['target_type'], 'room')
        self.assertEqual(mks[0]['target_name'], '玄关')
        self.assertEqual(mks[0]['label'], '门锁痕迹')

        res2 = self._run('标记冰箱为物证', scene=res['scene'], evidence_id='EV-001', label='冰箱表面指纹')
        mks2 = res2['scene']['markers']
        self.assertEqual(len(mks2), 2)
        objs = {o['id']: o for o in res2['scene']['objects']}
        self.assertIsNotNone(objs['o_fridge']['marker'])
        self.assertEqual(mks2[-1]['evidence_id'], 'EV-001')

        res3 = self._run('取消标记冰箱', scene=res2['scene'])
        objs3 = {o['id']: o for o in res3['scene']['objects']}
        self.assertIsNone(objs3['o_fridge']['marker'])
        self.assertEqual(len(res3['scene']['markers']), 1)
        self.assertTrue(res3['audit'][0]['removed_markers'])

    def test_focus_opacity_solo_reset(self):
        res = self._run('聚焦主卧')
        sel = res['scene']['selection']
        self.assertEqual(sel['focus_rooms'], ['主卧'])
        self.assertIn('o_bed', sel['focus_objects'])
        res2 = self._run('把客厅透明度调到30%', scene=res['scene'])
        objs = {o['id']: o for o in res2['scene']['objects']}
        self.assertAlmostEqual(objs['o_sofa']['opacity'], 0.3)
        self.assertAlmostEqual(objs['o_tv']['opacity'], 0.3)
        self.assertAlmostEqual(objs['o_fridge']['opacity'], 1.0)
        res3 = self._run('只显示二楼', scene=res2['scene'])
        objs3 = {o['id']: o for o in res3['scene']['objects']}
        self.assertTrue(objs3['o_desk']['visible'])
        self.assertFalse(objs3['o_fridge']['visible'])
        res4 = self._run('复位', scene=res3['scene'])
        for o in res4['scene']['objects']:
            self.assertTrue(o['visible'])
            self.assertAlmostEqual(o['opacity'], 1.0)
            self.assertFalse(o['highlighted'])

    def test_chain_actions_and_viewer_ops(self):
        res = self._run('先高亮电视再隐藏沙发然后标记电视为物证')
        self.assertEqual(len(res['audit']), 3)
        objs = {o['id']: o for o in res['scene']['objects']}
        self.assertTrue(objs['o_tv']['highlighted'])
        self.assertFalse(objs['o_sofa']['visible'])
        self.assertIsNotNone(objs['o_tv']['marker'])
        res2 = self._run('截图', scene=res['scene'])
        self.assertEqual(res2['audit'][0].get('action_required'), 'screenshot')

    def test_summary(self):
        res = self._run('把厨房的冰箱高亮')
        s = summarize_scene(res['scene'])
        self.assertEqual(s['objects'], 6)
        self.assertEqual(s['rooms'], 5)
        self.assertEqual(s['highlighted'], 1)
        self.assertEqual(s['hidden'], 0)
        self.assertIn('测试现场', s['summary_text'])
        self.assertIn('高亮 1', s['summary_text'])


if __name__ == '__main__':
    unittest.main(verbosity=2)
