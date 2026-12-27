#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
colmap_stats —— COLMAP 稀疏重建文本模型统计与质量评估（photo3d-recon-kit）
========================================================================

解析 COLMAP 导出的 TXT 模型（cameras.txt / images.txt / points3D.txt）：
- 相机数、注册图像数、3D 点数
- 每视角观测数、平均重投影误差、Track 长度
- 相机中心包围盒与基线尺度（衡量是否有足够视差）
- 质量告警（高重投影误差、点数/观测偏少、基线过短）

CLI：
    python tools/colmap_stats.py --input <sparse_txt_dir> [--max-error-px 1.5] [--output-json out.json]
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys

from gauss_ply import percentile


def _rows(path):
    out = []
    with open(path, encoding='utf-8', errors='replace') as f:
        for line in f:
            s = line.strip()
            if not s or s.startswith('#'):
                continue
            out.append(s.split())
    return out


def _cam_center(qw, qx, qy, qz, tx, ty, tz):
    """由 COLMAP 四元数(wxyz)与平移 t 计算相机中心 C = -R^T t。"""
    n = math.sqrt(qw * qw + qx * qx + qy * qy + qz * qz) or 1.0
    w, x, y, z = qw / n, qx / n, qy / n, qz / n
    r00 = 1 - 2 * (y * y + z * z)
    r01 = 2 * (x * y - w * z)
    r02 = 2 * (x * z + w * y)
    r10 = 2 * (x * y + w * z)
    r11 = 1 - 2 * (x * x + z * z)
    r12 = 2 * (y * z - w * x)
    r20 = 2 * (x * z - w * y)
    r21 = 2 * (y * z + w * x)
    r22 = 1 - 2 * (x * x + y * y)
    cx = -(r00 * tx + r10 * ty + r20 * tz)
    cy = -(r01 * tx + r11 * ty + r21 * tz)
    cz = -(r02 * tx + r12 * ty + r22 * tz)
    return (cx, cy, cz)


def colmap_stats(sparse_dir, max_error_px=1.5):
    """统计 COLMAP TXT 稀疏模型，返回质量评估 dict。"""
    if os.path.isfile(sparse_dir):
        sparse_dir = os.path.dirname(sparse_dir)
    cam_p = os.path.join(sparse_dir, 'cameras.txt')
    img_p = os.path.join(sparse_dir, 'images.txt')
    pts_p = os.path.join(sparse_dir, 'points3D.txt')
    if not os.path.isfile(img_p):
        raise FileNotFoundError('缺少 images.txt（请确认传入的是 COLMAP TXT 稀疏模型目录）')

    cameras = {}
    if os.path.isfile(cam_p):
        for r in _rows(cam_p):
            try:
                cid = int(r[0])
                cameras[cid] = {'model': r[1], 'width': int(r[2]), 'height': int(r[3])}
            except Exception:
                continue

    images = []
    if os.path.isfile(img_p):
        lines = []
        with open(img_p, encoding='utf-8', errors='replace') as f:
            for line in f:
                s = line.rstrip('\n')
                if s.strip().startswith('#') or not s.strip():
                    continue
                lines.append(s)
        i = 0
        while i < len(lines):
            r = lines[i].split()
            if len(r) >= 10:
                try:
                    iid = int(r[0])
                    qw, qx, qy, qz = map(float, r[1:5])
                    tx, ty, tz = map(float, r[5:8])
                    cid = int(r[8])
                    name = ' '.join(r[9:])
                except Exception:
                    i += 1
                    continue
                obs = 0
                p3d = 0
                if i + 1 < len(lines):
                    r2 = lines[i + 1].split()
                    if len(r2) >= 3 and (len(r2) % 3 == 0):
                        try:
                            floats = float(r2[0])
                            _ = floats
                            obs = len(r2) // 3
                            for k in range(2, len(r2), 3):
                                try:
                                    if int(r2[k]) > 0:
                                        p3d += 1
                                except Exception:
                                    pass
                        except Exception:
                            obs, p3d = 0, 0
                    i += 2
                else:
                    i += 1
                images.append({'id': iid, 'name': name, 'camera_id': cid,
                               'center': _cam_center(qw, qx, qy, qz, tx, ty, tz),
                               'observations': obs, 'points3d': p3d})
            else:
                i += 1

    errors = []
    track_lengths = []
    if os.path.isfile(pts_p):
        for r in _rows(pts_p):
            if len(r) < 8:
                continue
            try:
                errors.append(float(r[7]))
            except Exception:
                continue
            track_lengths.append((len(r) - 8) // 2)

    obs_list = [im['observations'] for im in images]
    centers = [im['center'] for im in images]
    baseline = 0.0
    if len(centers) >= 2:
        mn = [min(c[i] for c in centers) for i in range(3)]
        mx = [max(c[i] for c in centers) for i in range(3)]
        baseline = math.sqrt(sum((mx[i] - mn[i]) ** 2 for i in range(3)))

    errors_sorted = sorted(errors)
    obs_sorted = sorted(obs_list)
    mean_err = sum(errors) / len(errors) if errors else 0.0
    med_err = percentile(errors_sorted, 0.5) if errors_sorted else 0.0
    warnings = []
    if len(images) == 0:
        warnings.append('未解析到注册图像，重建失败或 images.txt 为空')
    elif len(images) < 8:
        warnings.append('注册图像仅 %d 张，视角覆盖不足' % len(images))
    if errors and mean_err > max_error_px:
        warnings.append('平均重投影误差 %.3fpx 超过阈值 %.2fpx，几何一致性偏弱' % (mean_err, max_error_px))
    if len(errors) < 500:
        warnings.append('3D 点仅 %d 个（少于 500），稀疏结构偏弱' % len(errors))
    if images and sum(obs_list) / max(1, len(images)) < 50:
        warnings.append('平均每视角观测仅 %.1f 个，建议增加重叠与纹理' % (sum(obs_list) / len(images)))
    if len(images) >= 2 and baseline < 0.05:
        warnings.append('相机中心基线仅 %.4f（与场景尺度成正比），视差可能过小' % baseline)

    return {
        'tool': 'colmap_stats',
        'sparse_dir': os.path.abspath(sparse_dir),
        'camera_models': sorted({c['model'] for c in cameras.values()}),
        'camera_count': len(cameras),
        'registered_images': len(images),
        'points3d_count': len(errors),
        'mean_reprojection_error_px': round(mean_err, 4),
        'median_reprojection_error_px': round(med_err, 4),
        'p90_reprojection_error_px': round(percentile(errors_sorted, 0.9), 4) if errors_sorted else 0.0,
        'mean_observations_per_image': round(sum(obs_list) / len(obs_list), 2) if obs_list else 0.0,
        'median_observations_per_image': round(percentile(obs_sorted, 0.5), 2) if obs_sorted else 0.0,
        'mean_track_length': round(sum(track_lengths) / len(track_lengths), 2) if track_lengths else 0.0,
        'camera_center_bbox_baseline': round(baseline, 4),
        'images': [{'name': im['name'], 'observations': im['observations'],
                    'points3d': im['points3d']} for im in images[:200]],
        'warnings': warnings,
        'quality_ok': not warnings,
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='COLMAP 稀疏模型统计与质量评估')
    ap.add_argument('--input', required=True, help='COLMAP TXT 稀疏模型目录')
    ap.add_argument('--max-error-px', type=float, default=1.5)
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    res = colmap_stats(args.input, max_error_px=args.max_error_px)
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
