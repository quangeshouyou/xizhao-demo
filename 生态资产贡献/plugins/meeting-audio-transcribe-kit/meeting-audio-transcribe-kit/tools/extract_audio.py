#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
extract_audio —— 会议/视频音轨提取（meeting-audio-transcribe-kit）
=================================================================

把音频或视频文件提取/规整为 16kHz 单声道 16-bit PCM WAV，
与犀照桌面端（WebAudio 解码 + 16k 重采样）及闻简 HarmonyOS 原生 extractWav 的产物一致。

- WAV（PCM16 / PCM32-float）输入：纯 Python 标准库解析、混单声道、线性重采样；
- 视频与压缩音频（mp4/mov/mkv/webm/mp3/m4a…）：调用本机 ffmpeg
  （依次尝试环境变量 FFMPEG_PATH → Python 包 imageio_ffmpeg 自带二进制 → PATH 中 ffmpeg）；
- 两条路径均不可用时返回 ok=false 并说明原因，不伪造结果。

CLI：
    python tools/extract_audio.py --input <文件> [--output <wav>] [--sample-rate 16000]
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile

DEFAULT_SR = 16000


def find_ffmpeg():
    """按优先级定位 ffmpeg 可执行文件，找不到返回 None。"""
    p = os.environ.get('FFMPEG_PATH', '').strip()
    if p and os.path.isfile(p):
        return p
    try:
        import imageio_ffmpeg  # type: ignore
        f = imageio_ffmpeg.get_ffmpeg_exe()
        if f and os.path.isfile(f):
            return f
    except Exception:
        pass
    w = shutil.which('ffmpeg')
    if w:
        return w
    return None


def _read_wav_pcm(path):
    """解析 WAV（PCM16 / IEEE float32），返回 (samples_mono_float_list, pcm16_bool, sample_rate)。"""
    data = open(path, 'rb').read()
    if len(data) < 44 or data[0:4] != b'RIFF' or data[8:12] != b'WAVE':
        raise ValueError('不是有效的 RIFF/WAVE 文件')
    pos = 12
    fmt = None
    raw = None
    n = len(data)
    while pos + 8 <= n:
        cid = data[pos:pos + 4]
        csz = struct.unpack('<I', data[pos + 4:pos + 8])[0]
        body = data[pos + 8: pos + 8 + csz]
        if cid == b'fmt ':
            fmt = body
        elif cid == b'data':
            raw = body
            break
        pos += 8 + csz + (csz & 1)
    if fmt is None or raw is None:
        raise ValueError('WAV 缺少 fmt/data 块')
    tag, ch, sr, _br, _ba, bits = struct.unpack('<HHIIHH', fmt[:16])
    if ch < 1:
        ch = 1
    if tag == 1 and bits == 16:
        cnt = len(raw) // (2 * ch)
        vals = struct.unpack('<%dh' % (cnt * ch), raw[: cnt * ch * 2])
        mono = [0.0] * cnt
        for i in range(cnt):
            s = 0
            base = i * ch
            for c in range(min(ch, 2)):
                s += vals[base + c]
            mono[i] = (s / min(ch, 2)) / 32768.0
        return mono, True, sr
    if tag == 3 and bits == 32:
        cnt = len(raw) // (4 * ch)
        vals = struct.unpack('<%df' % (cnt * ch), raw[: cnt * ch * 4])
        mono = [0.0] * cnt
        for i in range(cnt):
            s = 0.0
            base = i * ch
            for c in range(min(ch, 2)):
                s += vals[base + c]
            mono[i] = s / min(ch, 2)
        return mono, False, sr
    raise ValueError('暂不支持的 WAV 编码（tag=%d bits=%d），请转用 ffmpeg 路径或转为 PCM16 WAV' % (tag, bits))


def _resample_linear(samples, src_sr, dst_sr):
    if src_sr == dst_sr or not samples:
        return list(samples)
    ratio = float(src_sr) / float(dst_sr)
    out_len = int(len(samples) / ratio)
    out = [0.0] * out_len
    last = len(samples) - 1
    for i in range(out_len):
        pos = i * ratio
        i0 = int(pos)
        i1 = min(last, i0 + 1)
        frac = pos - i0
        out[i] = samples[i0] * (1.0 - frac) + samples[i1] * frac
    return out


def _write_wav16(path, samples, sr):
    pcm = bytearray()
    for v in samples:
        x = int(max(-1.0, min(1.0, v)) * 32767.0)
        pcm += struct.pack('<h', x)
    hdr = b'RIFF' + struct.pack('<I', 36 + len(pcm)) + b'WAVE'
    hdr += b'fmt ' + struct.pack('<IHHIIHH', 16, 1, 1, sr, sr * 2, 2, 16)
    hdr += b'data' + struct.pack('<I', len(pcm))
    with open(path, 'wb') as f:
        f.write(hdr + pcm)


def extract_wav(src, out_wav=None, target_sr=DEFAULT_SR):
    """提取/规整音轨为 16kHz 单声道 PCM16 WAV，返回结果字典（不抛异常）。"""
    target_sr = int(target_sr or DEFAULT_SR)
    if not src or not os.path.isfile(src):
        return {'ok': False, 'tool': 'extract_audio_wav', 'message': '输入文件不存在：%s' % src}
    if out_wav is None:
        fd, out_wav = tempfile.mkstemp(prefix='meeting_audio_', suffix='.wav')
        os.close(fd)
    ext = os.path.splitext(src)[1].lower()
    # 1) WAV 走纯 Python 标准库
    if ext == '.wav':
        try:
            samples, _is16, sr = _read_wav_pcm(src)
            mono = _resample_linear(samples, sr, target_sr)
            _write_wav16(out_wav, mono, target_sr)
            dur = len(mono) / float(target_sr)
            return {
                'ok': True, 'tool': 'extract_audio_wav', 'input': src, 'wav_path': out_wav,
                'sample_rate': target_sr, 'channels': 1, 'bits': 16,
                'source_sample_rate': sr, 'duration_sec': round(dur, 3),
                'size_bytes': os.path.getsize(out_wav), 'engine': 'pure-python-wav',
            }
        except Exception as e:
            # WAV 编码不支持时继续尝试 ffmpeg
            wav_err = str(e)
    else:
        wav_err = ''
    # 2) 其它格式（视频/压缩音频）走 ffmpeg
    ff = find_ffmpeg()
    if not ff:
        return {
            'ok': False, 'tool': 'extract_audio_wav', 'input': src,
            'message': ('未找到 ffmpeg：视频/非 WAV 音轨需要本机 ffmpeg（可设置 FFMPEG_PATH、安装 imageio-ffmpeg 或加入 PATH）。'
                        + (' WAV 解析失败：' + wav_err if wav_err else '')),
        }
    cmd = [ff, '-hide_banner', '-loglevel', 'error', '-y', '-i', src,
           '-vn', '-ac', '1', '-ar', str(target_sr), '-acodec', 'pcm_s16le', out_wav]
    try:
        r = subprocess.run(cmd, capture_output=True, timeout=600)
    except Exception as e:
        return {'ok': False, 'tool': 'extract_audio_wav', 'input': src, 'message': 'ffmpeg 执行失败：%s' % e}
    if r.returncode != 0 or not os.path.isfile(out_wav) or os.path.getsize(out_wav) <= 44:
        msg = (r.stderr or b'').decode('utf-8', 'ignore').strip()[:300]
        return {'ok': False, 'tool': 'extract_audio_wav', 'input': src, 'message': 'ffmpeg 抽轨失败：' + (msg or ('exit %d' % r.returncode))}
    data_bytes = os.path.getsize(out_wav) - 44
    return {
        'ok': True, 'tool': 'extract_audio_wav', 'input': src, 'wav_path': out_wav,
        'sample_rate': target_sr, 'channels': 1, 'bits': 16,
        'duration_sec': round(data_bytes / 2.0 / target_sr, 3),
        'size_bytes': os.path.getsize(out_wav), 'engine': 'ffmpeg',
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='会议/视频音轨提取为 16kHz 单声道 WAV')
    ap.add_argument('--input', required=True, help='输入音频或视频路径')
    ap.add_argument('--output', default=None, help='输出 WAV 路径（可选）')
    ap.add_argument('--sample-rate', type=int, default=DEFAULT_SR, help='目标采样率，默认 16000')
    a = ap.parse_args(argv)
    res = extract_wav(a.input, a.output, a.sample_rate)
    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0 if res.get('ok') else 1


if __name__ == '__main__':
    sys.exit(main())
