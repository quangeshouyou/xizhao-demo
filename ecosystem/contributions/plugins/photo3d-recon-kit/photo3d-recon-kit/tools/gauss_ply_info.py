#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gauss_ply_info —— 3DGS PLY 统计与完整性校验（photo3d-recon-kit）
================================================================

解析标准 3DGS PLY（ASCII / binary_little_endian / binary_big_endian），输出：
- 高斯数量、SH 阶数、包围盒
- 尺度（exp(scale_i)）与不透明度（sigmoid(opacity)）统计
- 标准属性完整性校验与提示

CLI：
    python tools/gauss_ply_info.py --input <model.ply> [--sample 50000] [--output-json out.json]
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys

from gauss_ply import bbox_of_columns, percentile, read_ply, sigmoid, vertex_element

REQUIRED = ['x', 'y', 'z', 'f_dc_0', 'f_dc_1', 'f_dc_2', 'opacity',
            'scale_0', 'scale_1', 'scale_2', 'rot_0', 'rot_1', 'rot_2', 'rot_3']


def sh_degree_of(n_rest):
    for d in (0, 1, 2, 3):
        if n_rest == 3 * ((d + 1) ** 2 - 1):
            return d
    return None


def gauss_info(path, sample=0, _ply=None):
    """分析 3DGS PLY 文件并返回结果 dict。sample>0 时对统计量按步长采样。"""
    ply = _ply or read_ply(path)
    el = vertex_element(ply)
    cols = el['columns']
    names = set(cols.keys())
    count = el['count']
    missing = [k for k in REQUIRED if k not in names]
    n_rest = len([n for n in names if n.startswith('f_rest_')])
    sh_deg = sh_degree_of(n_rest)

    # 采样索引
    if sample and count > sample:
        step = max(1, count // sample)
        idx = list(range(0, count, step))[:sample]
    else:
        idx = None

    def col(name):
        arr = cols.get(name)
        if arr is None:
            return []
        return arr if idx is None else [arr[i] for i in idx]

    scales = []
    for k in ('scale_0', 'scale_1', 'scale_2'):
        if k in names:
            scales.extend(math.exp(max(-30.0, min(30.0, v))) for v in col(k))
    scales.sort()

    opacs = []
    if 'opacity' in names:
        opacs = sorted(sigmoid(v) for v in col('opacity'))

    result = {
        'tool': 'gauss_ply_info',
        'file': os.path.abspath(path),
        'file_size_bytes': os.path.getsize(path),
        'ply_format': ply['format'],
        'gaussians': count,
        'attributes': sorted(names) if len(names) <= 40 else sorted(names)[:40] + ['...'],
        'attribute_count': len(names),
        'sh_degree': sh_deg,
        'f_rest_count': n_rest,
        'standard_3dgs': not missing,
        'missing_attributes': missing,
        'bbox': bbox_of_columns(cols),
        'scale': {
            'min': round(scales[0], 8) if scales else 0.0,
            'p50': round(percentile(scales, 0.5), 8) if scales else 0.0,
            'p95': round(percentile(scales, 0.95), 8) if scales else 0.0,
            'max': round(scales[-1], 8) if scales else 0.0,
        },
        'opacity': {
            'mean': round(sum(opacs) / len(opacs), 6) if opacs else 0.0,
            'p10': round(percentile(opacs, 0.10), 6) if opacs else 0.0,
            'p50': round(percentile(opacs, 0.50), 6) if opacs else 0.0,
            'p90': round(percentile(opacs, 0.90), 6) if opacs else 0.0,
            'visible_ratio_gt_0_5': round(sum(1 for v in opacs if v > 0.5) / len(opacs), 4) if opacs else 0.0,
        },
        'sampled': bool(idx is not None),
    }
    # 标准属性检查：rot 是否归一化
    if all(k in names for k in ('rot_0', 'rot_1', 'rot_2', 'rot_3')):
        qs = [cols[k] for k in ('rot_0', 'rot_1', 'rot_2', 'rot_3')]
        nrm_ok = True
        for i in (idx if idx is not None else range(min(count, 2000))):
            n = math.sqrt(sum(q[i] * q[i] for q in qs))
            if abs(n - 1.0) > 0.05:
                nrm_ok = False
                break
        result['rot_normalized'] = nrm_ok
    warnings = []
    if missing:
        warnings.append('缺少标准 3DGS 属性: ' + ', '.join(missing))
    if sh_deg is None:
        warnings.append('f_rest 数量 %d 不符合 SH0–SH3 规范' % n_rest)
    if count == 0:
        warnings.append('高斯数量为 0')
    result['warnings'] = warnings
    return result


def main(argv=None):
    ap = argparse.ArgumentParser(description='3DGS PLY 统计与完整性校验')
    ap.add_argument('--input', required=True, help='3DGS PLY 文件路径')
    ap.add_argument('--sample', type=int, default=0, help='统计采样上限（0=全量）')
    ap.add_argument('--output-json', default='', help='可选：结果写入 JSON 文件')
    args = ap.parse_args(argv)
    res = gauss_info(args.input, sample=args.sample)
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
