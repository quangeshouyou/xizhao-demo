#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
recon_plan —— 照片/视频重建输入清点与档位规划（photo3d-recon-kit）
=================================================================

扫描输入目录（或单文件）中的照片与视频：
- 读取 JPEG/PNG 像素尺寸（纯标准库）
- 视频时长在 ffprobe 可用时读取，否则按文件大小给出提示
- 统计数量/分辨率/大小，识别低清与疑似重复
- 给出重建档位（fast/standard/high）、训练参数与预估耗时

CLI：
    python tools/recon_plan.py --input <目录或文件> [--quality auto] [--output-json out.json]
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import statistics
import subprocess
import sys

PHOTO_EXT = ('.jpg', '.jpeg', '.png', '.webp', '.bmp')
VIDEO_EXT = ('.mp4', '.mov', '.mkv', '.avi', '.m4v', '.webm')

PROFILES = {
    'fast': {'steps': 6000, 'width': 960, 'height': 720, 'max_images': 120, 'cap_max': 200000,
             'estimate_minutes': '6-10'},
    'standard': {'steps': 18000, 'width': 1280, 'height': 960, 'max_images': 180, 'cap_max': 450000,
                 'estimate_minutes': '25-40'},
    'high': {'steps': 30000, 'width': 1440, 'height': 1080, 'max_images': 240, 'cap_max': 500000,
             'estimate_minutes': '50-70'},
}


def jpeg_size(path):
    """解析 JPEG 像素尺寸，返回 (width, height) 或 None。"""
    try:
        with open(path, 'rb') as f:
            if f.read(2) != b'\xff\xd8':
                return None
            while True:
                b = f.read(1)
                if not b:
                    return None
                if b != b'\xff':
                    continue
                marker = f.read(1)
                while marker == b'\xff':
                    marker = f.read(1)
                if not marker:
                    return None
                m = marker[0]
                if m in (0xD8, 0xD9) or 0xD0 <= m <= 0xD7:
                    continue
                seg = f.read(2)
                if len(seg) < 2:
                    return None
                seg_len = (seg[0] << 8) | seg[1]
                if m in (0xC0, 0xC1, 0xC2, 0xC3, 0xC5, 0xC6, 0xC7,
                         0xC9, 0xCA, 0xCB, 0xCD, 0xCE, 0xCF):
                    data = f.read(5)
                    if len(data) < 5:
                        return None
                    h = (data[1] << 8) | data[2]
                    w = (data[3] << 8) | data[4]
                    return (w, h)
                if seg_len < 2:
                    return None
                f.seek(seg_len - 2, 1)
    except Exception:
        return None


def png_size(path):
    """解析 PNG 像素尺寸，返回 (width, height) 或 None。"""
    try:
        with open(path, 'rb') as f:
            sig = f.read(24)
            if len(sig) < 24 or sig[:8] != b'\x89PNG\r\n\x1a\n' or sig[12:16] != b'IHDR':
                return None
            w = (sig[16] << 24) | (sig[17] << 16) | (sig[18] << 8) | sig[19]
            h = (sig[20] << 24) | (sig[21] << 16) | (sig[22] << 8) | sig[23]
            return (w, h)
    except Exception:
        return None


def image_size(path):
    ext = os.path.splitext(path)[1].lower()
    if ext in ('.jpg', '.jpeg'):
        return jpeg_size(path)
    if ext == '.png':
        return png_size(path)
    return None


def video_duration(path, ffprobe=None):
    """ffprobe 可用时返回视频时长（秒），否则返回 None。"""
    exe = ffprobe or shutil.which('ffprobe')
    if not exe:
        return None
    try:
        r = subprocess.run(
            [exe, '-v', 'error', '-show_entries', 'format=duration',
             '-of', 'default=noprint_wrappers=1:nokey=1', path],
            capture_output=True, text=True, timeout=20)
        if r.returncode == 0 and r.stdout.strip():
            return round(float(r.stdout.strip()), 3)
    except Exception:
        pass
    return None


def collect_files(input_path):
    photos, videos = [], []
    if os.path.isfile(input_path):
        ext = os.path.splitext(input_path)[1].lower()
        (videos if ext in VIDEO_EXT else photos).append(input_path)
        return photos, videos
    for dp, dn, fn in os.walk(input_path):
        dn[:] = [d for d in sorted(dn) if not d.startswith('.')]
        for f in sorted(fn):
            if f.startswith('.'):
                continue
            p = os.path.join(dp, f)
            ext = os.path.splitext(f)[1].lower()
            if ext in PHOTO_EXT:
                photos.append(p)
            elif ext in VIDEO_EXT:
                videos.append(p)
    return photos, videos


def build_plan(input_path, quality='auto', ffprobe=None):
    if not os.path.exists(input_path):
        raise FileNotFoundError('输入路径不存在: %s' % input_path)
    photos, videos = collect_files(input_path)
    if not photos and not videos:
        raise ValueError('目录内未找到可用的照片或视频文件')

    sizes, dims, small_photos = [], [], []
    same_size_groups = {}
    for p in photos:
        try:
            sz = os.path.getsize(p)
        except OSError:
            continue
        sizes.append(sz)
        dim = image_size(p)
        if dim:
            dims.append(max(dim))
            dims.append(max(dim))
            if max(dim) < 800:
                small_photos.append({'file': os.path.basename(p), 'size': list(dim)})
        same_size_groups.setdefault(sz, 0)
        same_size_groups[sz] += 1

    video_info = []
    total_frames = 0
    for v in videos:
        dur = video_duration(v, ffprobe=ffprobe)
        video_info.append({'file': os.path.basename(v), 'duration_sec': dur,
                           'size_bytes': os.path.getsize(v)})
        total_frames += 5

    views = len(photos) + total_frames
    med_dim = statistics.median(dims) if dims else 0

    warnings = []
    if views < 8:
        warnings.append('可用视角仅 %d 个，低于 8 个时 SfM 很可能失败，建议补拍重叠视角' % views)
    elif views < 16:
        warnings.append('视角数 %d 偏少，建议补充到 16 个以上并保证 60%% 以上相邻重叠' % views)
    if small_photos:
        warnings.append('有 %d 张照片最长边小于 800px，细节可能不足' % len(small_photos))
    dups = sum(c for c in same_size_groups.values() if c > 1 and c < 20)
    if dups:
        warnings.append('存在字节大小完全相同的照片（疑似重复）：请人工去重以避免 SfM 误匹配')
    if videos and not photos:
        warnings.append('仅含视频输入：将按每段视频 5 个时间点智能抽帧，建议同时提供关键角度照片')

    if quality == 'auto':
        if views < 16:
            quality = 'fast'
            warnings.append('auto 档：视角数偏少，选择 fast')
        elif med_dim and med_dim < 1000:
            quality = 'fast'
            warnings.append('auto 档：照片分辨率偏低（中位最长边 %dpx），选择 fast' % int(med_dim))
        elif views <= 60:
            quality = 'standard'
        else:
            quality = 'high'
    if quality not in PROFILES:
        raise ValueError('未知档位: %s' % quality)
    prof = dict(PROFILES[quality])

    return {
        'tool': 'recon_plan',
        'input': os.path.abspath(input_path),
        'photo_count': len(photos),
        'video_count': len(videos),
        'views_estimate': views,
        'median_long_edge_px': int(med_dim) if med_dim else None,
        'total_photo_bytes': sum(sizes),
        'small_photos': small_photos[:10],
        'videos': video_info[:20],
        'recommended_quality': quality,
        'quality_used': quality,
        'params': {
            'steps': prof['steps'],
            'width': prof['width'],
            'height': prof['height'],
            'max_images': prof['max_images'],
            'cap_max': prof['cap_max'],
            'use_video_frames': bool(videos),
            'frames_per_video': 5 if videos else 0,
        },
        'estimate_minutes': prof['estimate_minutes'],
        'estimate_note': '耗时为 RTX 3060 6GB 级显卡的经验区间，实际取决于视角数与显卡性能；失败时保留日志与返回码，不伪造成功。',
        'warnings': warnings,
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='照片/视频 3DGS 重建输入清点与档位规划')
    ap.add_argument('--input', required=True, help='照片/视频目录或单个文件')
    ap.add_argument('--quality', default='auto', choices=['auto', 'fast', 'standard', 'high'])
    ap.add_argument('--ffprobe', default='', help='可选：ffprobe 可执行文件路径')
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    res = build_plan(args.input, quality=args.quality, ffprobe=args.ffprobe or None)
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
