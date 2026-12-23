#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gauss_ply_transform —— 3DGS PLY 相似变换与空间对齐（photo3d-recon-kit）
=====================================================================

支持对 3DGS PLY 施加：包围盒对齐参考模型（等比缩放+中心对齐）、居中到原点、
按最大边归一化、绕 Y 轴偏航旋转、平移、统一缩放；同步更新高斯的对数尺度
（exp 尺度随缩放变化）与 wxyz 四元数（绕 Y 旋转左乘）。

CLI：
    python tools/gauss_ply_transform.py --input a.ply --output b.ply \
        [--fit-bbox-to ref.ply] [--center-origin] [--scale-to-max-dim 2.0] \
        [--yaw-deg 90] [--translate 1 0 0] [--scale 1.0] [--output-json out.json]
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys

from gauss_ply import bbox_of_columns, read_ply, vertex_element, write_ply

SIG = ('scale_0', 'scale_1', 'scale_2')
ROT = ('rot_0', 'rot_1', 'rot_2', 'rot_3')


def transform_gauss(input_path, output_path, fit_bbox_to=None, center_origin=False,
                    scale_to_max_dim=None, yaw_deg=0.0, translate=None, scale=1.0,
                    _ply=None):
    """执行变换并写出 PLY，返回审计结果 dict。"""
    if fit_bbox_to and scale_to_max_dim:
        raise ValueError('fit_bbox_to 与 scale_to_max_dim 不能同时指定')
    ply = _ply or read_ply(input_path)
    el = vertex_element(ply)
    cols = el['columns']
    for k in ('x', 'y', 'z'):
        if k not in cols:
            raise ValueError('输入 PLY 缺少坐标属性 %s' % k)
    count = el['count']
    if count == 0:
        raise ValueError('输入 PLY 高斯数量为 0')
    props = [p for p in el['properties'] if p['type'] != 'list']
    xs = list(cols['x'])
    ys = list(cols['y'])
    zs = list(cols['z'])
    bbox_before = bbox_of_columns(cols)

    # 1) 计算基准相似缩放与中心
    s_total = 1.0
    steps = []

    def recenter(center):
        nonlocal xs, ys, zs
        cx, cy, cz = center
        for i in range(count):
            xs[i] -= cx
            ys[i] -= cy
            zs[i] -= cz

    def apply_scale(f):
        nonlocal xs, ys, zs, s_total
        if abs(f - 1.0) < 1e-12:
            return
        for i in range(count):
            xs[i] *= f
            ys[i] *= f
            zs[i] *= f
        s_total *= f

    if fit_bbox_to:
        ref = read_ply(fit_bbox_to)
        rel = vertex_element(ref)
        rb = bbox_of_columns(rel['columns'])
        cur_max = max(bbox_before['size']) or 1e-9
        ref_max = max(rb['size']) or 1e-9
        f = ref_max / cur_max
        recenter(bbox_before['center'])
        apply_scale(f)
        # 平移到参考包围盒中心
        for i in range(count):
            xs[i] += rb['center'][0]
            ys[i] += rb['center'][1]
            zs[i] += rb['center'][2]
        steps.append({'op': 'fit_bbox_to', 'file': os.path.abspath(fit_bbox_to),
                      'uniform_scale': round(f, 8), 'ref_center': rb['center'],
                      'ref_size': rb['size']})
    elif center_origin:
        recenter(bbox_before['center'])
        steps.append({'op': 'center_origin', 'offset': [-v for v in bbox_before['center']]})

    if scale_to_max_dim:
        cur_max = max(bbox_before['size']) or 1e-9
        f = float(scale_to_max_dim) / cur_max
        apply_scale(f)
        steps.append({'op': 'scale_to_max_dim', 'uniform_scale': round(f, 8),
                      'target_max_dim': float(scale_to_max_dim)})

    # 2) 额外统一缩放
    if scale and abs(scale - 1.0) > 1e-12:
        apply_scale(float(scale))
        steps.append({'op': 'scale', 'factor': float(scale)})

    # 3) 绕 Y 轴偏航旋转（位置 + 四元数 wxyz）
    have_rot = all(k in cols for k in ROT)
    if yaw_deg:
        th = math.radians(float(yaw_deg))
        c, s = math.cos(th), math.sin(th)
        for i in range(count):
            x, z = xs[i], zs[i]
            xs[i] = x * c + z * s
            zs[i] = -x * s + z * c
        if have_rot:
            cw, sw = math.cos(th * 0.5), math.sin(th * 0.5)
            q0, q1, q2, q3 = list(cols['rot_0']), list(cols['rot_1']), list(cols['rot_2']), list(cols['rot_3'])
            for i in range(count):
                w, x, y, z = q0[i], q1[i], q2[i], q3[i]
                nw = cw * w - sw * y
                nx = cw * x + sw * z
                ny = cw * y + sw * w
                nz = cw * z - sw * x
                n = math.sqrt(nw * nw + nx * nx + ny * ny + nz * nz) or 1.0
                q0[i], q1[i], q2[i], q3[i] = nw / n, nx / n, ny / n, nz / n
            cols['rot_0'], cols['rot_1'], cols['rot_2'], cols['rot_3'] = q0, q1, q2, q3
        steps.append({'op': 'yaw', 'deg': float(yaw_deg)})

    # 4) 平移
    if translate and any(abs(t) > 1e-12 for t in translate):
        tx, ty, tz = [float(v) for v in translate]
        for i in range(count):
            xs[i] += tx
            ys[i] += ty
            zs[i] += tz
        steps.append({'op': 'translate', 'vector': [tx, ty, tz]})

    # 5) 更新对数尺度（exp(scale)*s_total）
    have_scale = all(k in cols for k in SIG)
    if have_scale and abs(s_total - 1.0) > 1e-12:
        add = math.log(s_total)
        for k in SIG:
            cols[k] = [v + add for v in cols[k]]

    cols['x'], cols['y'], cols['z'] = xs, ys, zs
    col_count = el['count']
    out_props = [(p['type'], p['name']) for p in props]
    out_cols = {n: cols[n] for _t, n in out_props}
    # 过滤因列表属性导致列不齐的极端情况
    for n in out_cols:
        if len(out_cols[n]) != col_count:
            out_cols[n] = (list(out_cols[n]) + [0] * col_count)[:col_count]
    write_ply(output_path, out_props, out_cols, count=col_count,
              comments=['transformed by photo3d-recon-kit gauss_ply_transform'])
    bbox_after = bbox_of_columns(out_cols)
    return {
        'tool': 'gauss_ply_transform',
        'input': os.path.abspath(input_path),
        'output': os.path.abspath(output_path),
        'gaussians': count,
        'steps': steps,
        'total_uniform_scale': round(s_total, 8),
        'scale_log_delta': round(math.log(s_total), 8) if have_scale else 0.0,
        'quaternion_updated': bool(have_rot and yaw_deg),
        'log_scale_updated': bool(have_scale and abs(s_total - 1.0) > 1e-12),
        'bbox_before': bbox_before,
        'bbox_after': bbox_after,
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='3DGS PLY 相似变换与对齐')
    ap.add_argument('--input', required=True, help='输入 3DGS PLY')
    ap.add_argument('--output', required=True, help='输出 PLY（binary_little_endian）')
    ap.add_argument('--fit-bbox-to', default='', help='参考 3DGS PLY（包围盒等比对齐）')
    ap.add_argument('--center-origin', action='store_true', help='包围盒居中到原点')
    ap.add_argument('--scale-to-max-dim', type=float, default=None, help='按最大边等比缩放到该尺寸')
    ap.add_argument('--yaw-deg', type=float, default=0.0, help='绕 Y 轴偏航旋转角度（度）')
    ap.add_argument('--translate', type=float, nargs=3, default=None, metavar=('TX', 'TY', 'TZ'))
    ap.add_argument('--scale', type=float, default=1.0, help='额外统一缩放系数')
    ap.add_argument('--output-json', default='', help='可选：结果写入 JSON 文件')
    args = ap.parse_args(argv)
    res = transform_gauss(
        args.input, args.output,
        fit_bbox_to=args.fit_bbox_to or None,
        center_origin=args.center_origin,
        scale_to_max_dim=args.scale_to_max_dim,
        yaw_deg=args.yaw_deg,
        translate=args.translate,
        scale=args.scale,
    )
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
