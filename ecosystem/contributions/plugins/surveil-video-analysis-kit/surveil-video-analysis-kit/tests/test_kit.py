#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""surveil-video-analysis-kit 本地自测（纯标准库，离线运行）。"""

from __future__ import annotations

import json
import os
import shutil
import struct
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, 'tools'))

from video_probe import detect, probe_mp4               # noqa: E402
from osd_time_normalize import normalize_lines, parse_timestamp   # noqa: E402
from cross_video_collide import collide                 # noqa: E402
from frame_select_plan import plan_frames               # noqa: E402


def box(typ, payload):
    return struct.pack('>I', 8 + len(payload)) + typ.encode('ascii') + payload


def make_min_mp4(path):
    ftyp = box('ftyp', b'isom' + struct.pack('>I', 512) + b'isomiso2')
    mvhd = box('mvhd', b'\x00\x00\x00\x00' + struct.pack('>IIII', 0, 0, 1000, 12000) + b'\x00' * 64)
    # tkhd 末尾 8 字节为 16.16 定点的 width/height
    tkhd = box('tkhd', b'\x00' * 76 + struct.pack('>II', 1920 << 16, 1080 << 16))
    mdhd = box('mdhd', b'\x00\x00\x00\x00' + struct.pack('>IIII', 0, 0, 90000, 180000) + b'\x00' * 4)
    hdlr = box('hdlr', b'\x00\x00\x00\x00' + b'\x00' * 4 + b'vide' + b'\x00' * 12)
    stsd = box('stsd', b'\x00\x00\x00\x00' + struct.pack('>I', 1) + struct.pack('>I', 20) + b'avc1' + b'\x00' * 8)
    minf = box('minf', box('stbl', stsd))
    mdia = box('mdia', mdhd + hdlr + minf)
    trak = box('trak', tkhd + mdia)
    moov = box('moov', mvhd + trak)
    open(path, 'wb').write(ftyp + moov)


class TestVideoProbe(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix='sv_')

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_mp4_probe(self):
        p = os.path.join(self.tmp, 'cam1.mp4')
        make_min_mp4(p)
        mp4 = probe_mp4(p)
        self.assertAlmostEqual(mp4['movie']['duration_sec'], 12.0, places=3)
        self.assertEqual(len(mp4['tracks']), 1)
        t = mp4['tracks'][0]
        self.assertEqual(t['track_type'], 'video')
        self.assertEqual(t['codec'], 'avc1')
        self.assertAlmostEqual(t['width'], 1920.0, places=2)
        self.assertAlmostEqual(t['height'], 1080.0, places=2)
        self.assertAlmostEqual(t['duration_sec'], 2.0, places=3)
        res = detect(p)
        self.assertTrue(res['has_video'])
        self.assertFalse(res['has_audio'])
        self.assertAlmostEqual(res['duration_sec'], 12.0, places=3)
        self.assertIn('mp4-internal', res['engines'])

    def test_not_mp4(self):
        p = os.path.join(self.tmp, 'bad.mp4')
        open(p, 'wb').write(b'not a video at all')
        with self.assertRaises(ValueError):
            probe_mp4(p)
        res = detect(p)
        self.assertTrue(res['warnings'])


class TestOsd(unittest.TestCase):
    def test_formats(self):
        cases = [
            ('CAM1 2026-12-20 14:03:22 东门', '2026-12-20T14:03:22'),
            ('2026/12/20 14:03:22', '2026-12-20T14:03:22'),
            ('20261220 140322', '2026-12-20T14:03:22'),
            ('12-20 14:03:22', '2026-12-20T14:03:22'),
            ('2026年12月20日 14时03分22秒', '2026-12-20T14:03:22'),
        ]
        for text, iso in cases:
            r = parse_timestamp(text)
            self.assertIsNotNone(r, text)
            self.assertEqual(r[0], iso, text)
        self.assertIsNone(parse_timestamp('无时间戳文本'))

    def test_normalize_and_jumps(self):
        lines = [
            'CAM1 2026-12-20 14:00:00 东门',
            '2026/12/20 14:00:03 画面正常',
            '20261220 140010',
            '12-20 14:00:20',
            '2026年12月20日 14时00分30秒',
            '2026-12-20 14:00:05 回拨',
            '没有时间的一行',
            '2026-12-20 14:05:00 大间隔',
        ]
        res = normalize_lines(lines, gap_s=5)
        self.assertEqual(res['count'], 7)
        self.assertEqual(len(res['missing_lines']), 1)
        types = [j['type'] for j in res['jumps']]
        self.assertIn('backwards', types)
        self.assertIn('gap', types)
        self.assertGreaterEqual(res['anomalies'], 2)


class TestCollide(unittest.TestCase):
    def test_cross_video_pair(self):
        events = [
            {'id': 'e1', 'video': 'cam1', 'start': '2026-12-20 14:00:00', 'end': '2026-12-20 14:00:20',
             'target': '京A·12345', 'region': '东门', 'event': '进入'},
            {'id': 'e2', 'video': 'cam2', 'start': '2026-12-20 14:00:25', 'end': '2026-12-20 14:00:45',
             'target': '京a12345', 'region': '东门', 'event': '进入'},
            {'id': 'e3', 'video': 'cam1', 'start': '2026-12-20 14:00:10', 'end': '2026-12-20 14:00:30',
             'target': '京A12345', 'region': '东门'},
            {'id': 'e4', 'video': 'cam3', 'start': '2026-12-20 15:30:00', 'end': '2026-12-20 15:31:00',
             'target': '京B99999', 'region': '西门'},
        ]
        res = collide(events, window_s=60, min_score=0.4)
        self.assertGreaterEqual(res['pair_count'], 1)
        p12 = next(p for p in res['pairs'] if {p['a']['id'], p['b']['id']} == {'e1', 'e2'})
        self.assertGreater(p12['score'], 0.9)
        self.assertTrue(any('目标一致' in r for r in p12['reasons']))
        self.assertEqual(p12['time_gap_s'], 5)
        self.assertAlmostEqual(res['pairs'][0]['score'], 1.0, places=3)
        self.assertTrue(all(p['a']['video'] != p['b']['video'] for p in res['pairs']))

    def test_no_match_outside_window(self):
        events = [
            {'video': 'cam1', 'start': '2026-12-20 14:00:00', 'target': '张三'},
            {'video': 'cam2', 'start': '2026-12-20 14:10:00', 'target': '张三'},
        ]
        res = collide(events, window_s=60)
        self.assertEqual(res['pair_count'], 0)


class TestFramePlan(unittest.TestCase):
    def test_ratio_and_uniform(self):
        r = plan_frames(100, frames=5, mode='ratio', prefix='cam1')
        self.assertEqual([p['time_s'] for p in r['points']], [5.0, 25.0, 45.0, 65.0, 85.0])
        self.assertTrue(r['points'][0]['filename'].startswith('cam1_001_'))
        u = plan_frames(100, frames=4, mode='uniform')
        self.assertEqual([p['time_s'] for p in u['points']], [12.5, 37.5, 62.5, 87.5])
        w = plan_frames(100, frames=5, mode='ratio', window=[10, 30])
        self.assertEqual([p['time_s'] for p in w['points']], [11.0, 15.0, 19.0, 23.0, 27.0])
        self.assertEqual(w['window'], [10.0, 30.0])


if __name__ == '__main__':
    unittest.main(verbosity=2)
