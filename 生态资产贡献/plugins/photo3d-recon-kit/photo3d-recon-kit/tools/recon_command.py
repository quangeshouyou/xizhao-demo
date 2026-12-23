#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
recon_command —— 照片/视频 3DGS 重建命令生成与前置校验（photo3d-recon-kit）
==========================================================================

生成通用重建管线 photo3d_recon.py 的完整命令（媒体整理/视频智能抽帧 →
COLMAP SfM → gsplat 3DGS 训练 → 对齐），并校验脚本、输入目录、COLMAP 等前置条件。
默认只生成命令（不执行）；run=true 时执行并返回真实退出码与日志尾部。

CLI：
    python tools/recon_command.py --case-id C001 --photos-dir ./photos --output-dir ./out \
        [--colmap-exe /path/to/colmap] [--quality fast] [--script scripts/photo3d_recon.py] \
        [--target-ply scan.ply] [--use-video-frames] [--run] [--timeout-s 3600]
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys


def build_command(case_id, photos_dir, output_dir, colmap_exe='', quality='fast',
                  script='', python='', target_ply='', use_video_frames=False,
                  frames_per_video=5, timeout_s=3600, run=False):
    if quality not in ('fast', 'standard', 'high'):
        raise ValueError('quality 必须为 fast/standard/high')
    py = python or sys.executable
    sc = script or os.path.join('scripts', 'photo3d_recon.py')
    checks = []

    if not os.path.isdir(photos_dir):
        checks.append({'name': 'photos_dir', 'ok': False,
                       'detail': '照片/视频目录不存在: %s' % os.path.abspath(photos_dir)})
    else:
        n = sum(len(fs) for _dp, _dn, fs in os.walk(photos_dir))
        checks.append({'name': 'photos_dir', 'ok': n > 0,
                       'detail': '目录内文件数: %d' % n})
    if not os.path.isfile(sc):
        checks.append({'name': 'script', 'ok': False,
                       'detail': '重建脚本不存在: %s（请用 --script 指定 photo3d_recon.py 的实际路径）' % sc})
    else:
        checks.append({'name': 'script', 'ok': True, 'detail': os.path.abspath(sc)})
    if colmap_exe:
        ok = os.path.isfile(colmap_exe)
        checks.append({'name': 'colmap_exe', 'ok': ok,
                       'detail': colmap_exe if ok else 'COLMAP 可执行文件不存在: %s' % colmap_exe})
    else:
        checks.append({'name': 'colmap_exe', 'ok': False,
                       'detail': '未提供 --colmap-exe（COLMAP 需单独安装并在命令中指定）'})
    if target_ply:
        ok = os.path.isfile(target_ply)
        checks.append({'name': 'target_ply', 'ok': ok,
                       'detail': os.path.abspath(target_ply) if ok else '目标扫描 PLY 不存在: %s' % target_ply})

    cmd = [py, sc,
           '--case-id', case_id,
           '--photos-dir', photos_dir,
           '--output-dir', output_dir,
           '--quality', quality]
    if colmap_exe:
        cmd += ['--colmap-exe', colmap_exe]
    if target_ply:
        cmd += ['--target-ply', target_ply]
    if use_video_frames:
        cmd += ['--use-video-frames', '--frames-per-video', str(int(frames_per_video))]

    result = {
        'tool': 'recon_command',
        'command': cmd,
        'command_line': ' '.join('"%s"' % c if (' ' in c or not c) else c for c in cmd),
        'quality': quality,
        'preflight_checks': checks,
        'preflight_ok': all(c['ok'] for c in checks),
        'ran': False,
    }
    if run:
        if not result['preflight_ok']:
            result['error'] = '前置检查未通过，已拒绝执行'
            return result
        os.makedirs(output_dir, exist_ok=True)
        try:
            r = subprocess.run(cmd, capture_output=True, text=True, errors='replace',
                               timeout=timeout_s, cwd=os.path.dirname(os.path.abspath(sc)) or None)
            result['ran'] = True
            result['exit_code'] = r.returncode
            result['stdout_tail'] = (r.stdout or '')[-4000:]
            result['stderr_tail'] = (r.stderr or '')[-4000:]
        except subprocess.TimeoutExpired as e:
            result['ran'] = True
            result['exit_code'] = None
            result['error'] = '执行超时（%ds）' % timeout_s
            result['stdout_tail'] = (e.stdout or '')[-2000:] if isinstance(e.stdout, str) else ''
            result['stderr_tail'] = (e.stderr or '')[-2000:] if isinstance(e.stderr, str) else ''
    return result


def main(argv=None):
    ap = argparse.ArgumentParser(description='生成并校验照片/视频 3DGS 重建命令')
    ap.add_argument('--case-id', required=True)
    ap.add_argument('--photos-dir', required=True)
    ap.add_argument('--output-dir', required=True)
    ap.add_argument('--colmap-exe', default='')
    ap.add_argument('--quality', default='fast', choices=['fast', 'standard', 'high'])
    ap.add_argument('--script', default='')
    ap.add_argument('--python', default='')
    ap.add_argument('--target-ply', default='')
    ap.add_argument('--use-video-frames', action='store_true')
    ap.add_argument('--frames-per-video', type=int, default=5)
    ap.add_argument('--run', action='store_true')
    ap.add_argument('--timeout-s', type=int, default=3600)
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    res = build_command(
        args.case_id, args.photos_dir, args.output_dir,
        colmap_exe=args.colmap_exe, quality=args.quality, script=args.script,
        python=args.python, target_ply=args.target_ply,
        use_video_frames=args.use_video_frames, frames_per_video=args.frames_per_video,
        timeout_s=args.timeout_s, run=args.run)
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
