#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
video_probe —— 视频元信息探测（surveil-video-analysis-kit）
===========================================================

内置纯 Python 标准库 MP4/MOV 容器解析（moov/mvhd/trak/tkhd/mdhd/hdlr/stsd）：
输出时长、轨道（编码/分辨率/时长）、是否有视频/音频。可选调用 ffprobe 补充
精确容器信息（不强制依赖）。

CLI：
    python tools/video_probe.py --input <video.mp4> [--ffprobe <ffprobe路径>] [--output-json out.json]
"""

from __future__ import annotations

import argparse
import json
import os
import struct
import subprocess
import sys

CONTAINER_BOXES = {b'ftyp', b'moov', b'mdat', b'free', b'skip', b'wide', b'uuid', b'meta'}


def _iter_boxes(f, start, end):
    pos = start
    while pos + 8 <= end:
        f.seek(pos)
        hdr = f.read(8)
        if len(hdr) < 8:
            break
        size = int.from_bytes(hdr[:4], 'big')
        typ = hdr[4:8].decode('latin-1')
        hdr_len = 8
        if size == 1:
            ext = f.read(8)
            if len(ext) < 8:
                break
            size = int.from_bytes(ext, 'big')
            hdr_len = 16
        elif size == 0:
            size = end - pos
        if size < hdr_len:
            break
        box_end = min(pos + size, end)
        yield typ, pos, box_end, pos + hdr_len
        pos = box_end


def _read_full(f, off, end):
    f.seek(off)
    data = f.read(min(end - off, 64))
    if len(data) < 4:
        return None, b''
    return data[0], data[4:]


def _parse_mvhd(f, off, end):
    ver, body = _read_full(f, off, end)
    if ver is None:
        return None
    try:
        if ver == 1:
            timescale, duration = struct.unpack('>IQ', body[16:28])
        else:
            timescale, duration = struct.unpack('>II', body[8:16])
    except Exception:
        return None
    if not timescale:
        return None
    return {'timescale': timescale, 'duration_units': duration,
            'duration_sec': round(duration / float(timescale), 3)}


def _parse_mdhd(f, off, end):
    ver, body = _read_full(f, off, end)
    if ver is None:
        return None
    try:
        if ver == 1:
            timescale, duration = struct.unpack('>IQ', body[16:28])
        else:
            timescale, duration = struct.unpack('>II', body[8:16])
    except Exception:
        return None
    return {'timescale': timescale, 'duration_units': duration,
            'duration_sec': round(duration / float(timescale), 3) if timescale else None}


def _parse_hdlr(f, off, end):
    _ver, body = _read_full(f, off, end)
    if len(body) < 8:
        return ''
    return body[4:8].decode('latin-1', errors='replace')


def _parse_tkhd_size(f, box_start, box_end):
    """从 tkhd 末尾 8 字节读取 width/height（16.16 定点）。"""
    if box_end - box_start < 8:
        return None, None
    f.seek(box_end - 8)
    raw = f.read(8)
    if len(raw) < 8:
        return None, None
    w = struct.unpack('>I', raw[:4])[0] / 65536.0
    h = struct.unpack('>I', raw[4:])[0] / 65536.0
    return (round(w, 2), round(h, 2))


def _parse_stsd(f, off, end):
    _ver, body = _read_full(f, off, end)
    if len(body) < 8:
        return ''
    # body: entry_count(4) + first entry: size(4) + fourcc(4)
    return body[8:12].decode('latin-1', errors='replace')


def _parse_trak(f, start, end):
    info = {'handler': '', 'codec': '', 'width': None, 'height': None,
            'duration_sec': None, 'timescale': None}
    for typ, bs, be, off in _iter_boxes(f, start, end):
        if typ == 'tkhd':
            w, h = _parse_tkhd_size(f, bs, be)
            info['width'], info['height'] = w, h
        elif typ == 'mdia':
            for t2, s2, e2, o2 in _iter_boxes(f, off, be):
                if t2 == 'mdhd':
                    md = _parse_mdhd(f, o2, e2)
                    if md:
                        info['timescale'] = md['timescale']
                        info['duration_sec'] = md['duration_sec']
                elif t2 == 'hdlr':
                    info['handler'] = _parse_hdlr(f, o2, e2).strip()
                elif t2 == 'minf':
                    for t3, s3, e3, o3 in _iter_boxes(f, o2, e2):
                        if t3 == 'stbl':
                            for t4, s4, e4, o4 in _iter_boxes(f, o3, e3):
                                if t4 == 'stsd':
                                    info['codec'] = _parse_stsd(f, o4, e4).strip()
    if info['handler'] == 'vide':
        info['track_type'] = 'video'
    elif info['handler'] == 'soun':
        info['track_type'] = 'audio'
    else:
        info['track_type'] = info['handler'] or 'other'
    return info


def probe_mp4(path):
    """内置 MP4/MOV 解析，返回 dict；非 MP4 容器抛出 ValueError。"""
    size = os.path.getsize(path)
    tracks = []
    movie = None
    has_ftyp = False
    with open(path, 'rb') as f:
        for typ, bs, be, off in _iter_boxes(f, 0, size):
            if typ == 'ftyp':
                has_ftyp = True
            elif typ == 'moov':
                for t2, s2, e2, o2 in _iter_boxes(f, off, be):
                    if t2 == 'mvhd':
                        movie = _parse_mvhd(f, o2, e2)
                    elif t2 == 'trak':
                        tracks.append(_parse_trak(f, o2, e2))
    if not has_ftyp and not tracks:
        raise ValueError('不是有效的 MP4/MOV 容器（未找到 ftyp/moov）')
    return {'movie': movie, 'tracks': tracks}


def detect(input_path, ffprobe=None):
    if not os.path.isfile(input_path):
        raise FileNotFoundError('视频文件不存在: %s' % input_path)
    res = {
        'tool': 'video_probe',
        'file': os.path.abspath(input_path),
        'file_size_bytes': os.path.getsize(input_path),
        'engines': [],
        'duration_sec': None,
        'has_video': False,
        'has_audio': False,
        'tracks': [],
        'warnings': [],
    }
    try:
        mp4 = probe_mp4(input_path)
        res['engines'].append('mp4-internal')
        tracks = []
        for t in mp4['tracks']:
            tracks.append(t)
            if t.get('track_type') == 'video':
                res['has_video'] = True
            if t.get('track_type') == 'audio':
                res['has_audio'] = True
        res['tracks'] = tracks
        if mp4['movie']:
            res['duration_sec'] = mp4['movie']['duration_sec']
            res['movie_timescale'] = mp4['movie']['timescale']
        elif tracks:
            durs = [t['duration_sec'] for t in tracks if t.get('duration_sec')]
            res['duration_sec'] = max(durs) if durs else None
        if not tracks:
            res['warnings'].append('未解析到任何轨道')
    except ValueError as e:
        res['warnings'].append(str(e))

    if ffprobe:
        try:
            r = subprocess.run(
                [ffprobe, '-v', 'error', '-print_format', 'json', '-show_format', '-show_streams', input_path],
                capture_output=True, text=True, timeout=30)
            if r.returncode == 0 and r.stdout.strip():
                fp = json.loads(r.stdout)
                res['ffprobe'] = fp
                res['engines'].append('ffprobe')
                fmt = fp.get('format') or {}
                if fmt.get('duration'):
                    res['duration_sec'] = round(float(fmt['duration']), 3)
                for st in fp.get('streams') or []:
                    if st.get('codec_type') == 'video':
                        res['has_video'] = True
                    elif st.get('codec_type') == 'audio':
                        res['has_audio'] = True
            else:
                res['warnings'].append('ffprobe 失败: ' + (r.stderr or '')[:200])
        except Exception as e:
            res['warnings'].append('ffprobe 调用异常: %s' % e)
    return res


def main(argv=None):
    ap = argparse.ArgumentParser(description='MP4/视频元信息探测')
    ap.add_argument('--input', required=True)
    ap.add_argument('--ffprobe', default='')
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    res = detect(args.input, ffprobe=args.ffprobe or None)
    txt = json.dumps(res, ensure_ascii=False, indent=2, default=lambda o: o if isinstance(o, (bytes, bytearray)) else str(o))
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
