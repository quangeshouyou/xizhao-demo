#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""photo3d-recon-kit 本地自测（纯标准库，可离线运行）。"""

from __future__ import annotations

import json
import math
import os
import shutil
import struct
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, 'tools'))

from gauss_ply import read_ply, write_ply, vertex_element, bbox_of_columns   # noqa: E402
from gauss_ply_info import gauss_info                                        # noqa: E402
from gauss_ply_transform import transform_gauss                              # noqa: E402
from recon_plan import build_plan                                            # noqa: E402
from colmap_stats import colmap_stats                                        # noqa: E402
from recon_command import build_command                                      # noqa: E402

PROPS = [('float', 'x'), ('float', 'y'), ('float', 'z'),
         ('float', 'f_dc_0'), ('float', 'f_dc_1'), ('float', 'f_dc_2'),
         ('float', 'opacity'),
         ('float', 'scale_0'), ('float', 'scale_1'), ('float', 'scale_2'),
         ('float', 'rot_0'), ('float', 'rot_1'), ('float', 'rot_2'), ('float', 'rot_3')]


def make_gauss_ply(path, pts=None, write=True):
    if pts is None:
        pts = [
            # x, y, z, scale_0..2(log), opacity(logit), rot wxyz
            (-1.0, 0.0, 0.0, math.log(0.01), math.log(0.02), math.log(0.03), 0.0, 1.0, 0.0, 0.0, 0.0),
            (1.0, 2.0, 4.0, math.log(0.02), math.log(0.02), math.log(0.02), 2.0, 1.0, 0.0, 0.0, 0.0),
        ]
    cols = {n: [] for _t, n in PROPS}
    for p in pts:
        x, y, z, s0, s1, s2, o, qw, qx, qy, qz = p
        for k, v in zip(['x', 'y', 'z', 'f_dc_0', 'f_dc_1', 'f_dc_2', 'opacity',
                         'scale_0', 'scale_1', 'scale_2', 'rot_0', 'rot_1', 'rot_2', 'rot_3'],
                        [x, y, z, 0.1, 0.2, 0.3, o, s0, s1, s2, qw, qx, qy, qz]):
            cols[k].append(v)
    if write:
        write_ply(path, PROPS, cols, count=len(pts))
        return path
    return cols


class TestGaussPly(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix='p3d_')

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_roundtrip_and_info(self):
        p = make_gauss_ply(os.path.join(self.tmp, 'a.ply'))
        ply = read_ply(p)
        el = vertex_element(ply)
        self.assertEqual(el['count'], 2)
        self.assertEqual(ply['format'], 'binary_little_endian')
        info = gauss_info(p)
        self.assertTrue(info['standard_3dgs'])
        self.assertEqual(info['gaussians'], 2)
        self.assertEqual(info['sh_degree'], 0)
        self.assertTrue(info['rot_normalized'])
        bb = info['bbox']
        self.assertAlmostEqual(bb['min'][0], -1.0)
        self.assertAlmostEqual(bb['max'][0], 1.0)
        self.assertAlmostEqual(bb['size'][1], 2.0)
        self.assertAlmostEqual(bb['size'][2], 4.0)
        self.assertGreater(info['opacity']['mean'], 0.5)
        self.assertAlmostEqual(info['scale']['min'], 0.01, places=5)
        self.assertAlmostEqual(info['scale']['max'], 0.03, places=5)

    def test_ascii_ply(self):
        p = os.path.join(self.tmp, 'ascii.ply')
        hdr = ('ply\nformat ascii 1.0\nelement vertex 1\nproperty float x\nproperty float y\n'
               'property float z\nend_header\n1.5 2.5 3.5\n')
        open(p, 'w', encoding='ascii').write(hdr)
        ply = read_ply(p)
        el = vertex_element(ply)
        self.assertEqual(el['columns']['x'], [1.5])
        self.assertEqual(el['columns']['z'], [3.5])

    def test_transform_center_scale_translate(self):
        src = make_gauss_ply(os.path.join(self.tmp, 'src.ply'))
        out = os.path.join(self.tmp, 'out1.ply')
        res = transform_gauss(src, out, center_origin=True, scale_to_max_dim=2.0)
        bb = res['bbox_after']
        self.assertAlmostEqual(bb['center'][0], 0.0, places=5)
        self.assertAlmostEqual(max(bb['size']), 2.0, places=5)
        self.assertAlmostEqual(res['total_uniform_scale'], 0.5, places=6)
        # 对数尺度应同步加 log(0.5)
        ply2 = read_ply(out)
        cols2 = vertex_element(ply2)['columns']
        self.assertAlmostEqual(cols2['scale_0'][0], math.log(0.01) + math.log(0.5), places=5)

    def test_transform_fit_bbox_and_yaw(self):
        src = make_gauss_ply(os.path.join(self.tmp, 'src.ply'))
        ref = make_gauss_ply(os.path.join(self.tmp, 'ref.ply'), pts=[
            (10.0, 10.0, 10.0, 0, 0, 0, 0, 1, 0, 0, 0),
            (14.0, 16.0, 18.0, 0, 0, 0, 0, 1, 0, 0, 0),
        ])
        out = os.path.join(self.tmp, 'fit.ply')
        res = transform_gauss(src, out, fit_bbox_to=ref)
        bb = res['bbox_after']
        self.assertAlmostEqual(bb['center'][0], 12.0, places=4)
        self.assertAlmostEqual(bb['center'][1], 13.0, places=4)
        self.assertAlmostEqual(max(bb['size']), 8.0, places=4)
        # yaw 90°：点 (1,2,4) 绕 Y 旋转 → (z, y, -x) 方向
        out2 = os.path.join(self.tmp, 'yaw.ply')
        res2 = transform_gauss(src, out2, yaw_deg=90.0)
        self.assertTrue(res2['quaternion_updated'])
        cols2 = vertex_element(read_ply(out2))['columns']
        # 第一点 (-1,0,0) → (0,0,1)
        self.assertAlmostEqual(cols2['x'][0], 0.0, places=5)
        self.assertAlmostEqual(cols2['z'][0], 1.0, places=5)
        # 四元数仍为单位长度
        for i in range(2):
            n = math.sqrt(sum(cols2[k][i] ** 2 for k in ('rot_0', 'rot_1', 'rot_2', 'rot_3')))
            self.assertAlmostEqual(n, 1.0, places=5)

    def test_recon_plan(self):
        d = os.path.join(self.tmp, 'photos')
        os.makedirs(d)
        # 构造 10 张最小可解析 JPEG（SOF0 声明 1600x1200）
        def fake_jpeg(path, w, h):
            body = b'\xff\xd8\xff\xc0' + struct.pack('>HBHHB', 17, 8, h, w, 3) + b'\x00' * 12 + b'\xff\xd9'
            open(path, 'wb').write(body)
        for i in range(10):
            fake_jpeg(os.path.join(d, 'IMG_%02d.jpg' % i), 1600, 1200)
        plan = build_plan(d)
        self.assertEqual(plan['photo_count'], 10)
        self.assertEqual(plan['views_estimate'], 10)
        self.assertEqual(plan['median_long_edge_px'], 1600)
        self.assertEqual(plan['recommended_quality'], 'fast')
        self.assertTrue(any('视角' in w for w in plan['warnings']))

        d2 = os.path.join(self.tmp, 'photos2')
        os.makedirs(d2)
        for i in range(40):
            fake_jpeg(os.path.join(d2, 'P_%02d.jpg' % i), 1600, 1200)
        plan2 = build_plan(d2)
        self.assertEqual(plan2['recommended_quality'], 'standard')
        self.assertEqual(plan2['params']['steps'], 18000)

    def test_colmap_stats(self):
        d = os.path.join(self.tmp, 'sparse')
        os.makedirs(d)
        open(os.path.join(d, 'cameras.txt'), 'w', encoding='utf-8').write(
            '# comment\n1 PINHOLE 1600 1200 1000 1000 800 600\n')
        open(os.path.join(d, 'images.txt'), 'w', encoding='utf-8').write(
            '1 1 0 0 0 0 0 0 1 img1.jpg\n'
            '10 20 -1 30 40 1\n'
            '2 1 0 0 0 1 0 0 1 img2.jpg\n'
            '11 21 -1 31 41 1\n')
        open(os.path.join(d, 'points3D.txt'), 'w', encoding='utf-8').write(
            '1 0.1 0.2 0.3 128 128 128 0.5 1 0 2 1\n'
            '2 0.4 0.5 0.6 128 128 128 0.7 1 2 2 3\n')
        res = colmap_stats(d)
        self.assertEqual(res['registered_images'], 2)
        self.assertEqual(res['points3d_count'], 2)
        self.assertAlmostEqual(res['mean_reprojection_error_px'], 0.6, places=4)
        self.assertEqual(res['mean_observations_per_image'], 2.0)
        self.assertAlmostEqual(res['camera_center_bbox_baseline'], 1.0, places=4)
        self.assertTrue(res['warnings'])  # 图像/点数太少应有告警

    def test_recon_command(self):
        d = os.path.join(self.tmp, 'photos')
        os.makedirs(d)
        open(os.path.join(d, 'a.jpg'), 'wb').write(b'x')
        sc = os.path.join(self.tmp, 'photo3d_recon.py')
        open(sc, 'w', encoding='utf-8').write('# stub\n')
        col = os.path.join(self.tmp, 'colmap.exe')
        open(col, 'wb').write(b'')
        res = build_command('C001', d, os.path.join(self.tmp, 'out'), colmap_exe=col,
                            script=sc, target_ply='', use_video_frames=True)
        self.assertTrue(res['preflight_ok'])
        self.assertIn('--use-video-frames', res['command'])
        self.assertIn('--case-id', res['command'])
        self.assertFalse(res['ran'])
        res2 = build_command('C001', d, os.path.join(self.tmp, 'out'), script=sc)
        self.assertFalse(res2['preflight_ok'])


if __name__ == '__main__':
    unittest.main(verbosity=2)
