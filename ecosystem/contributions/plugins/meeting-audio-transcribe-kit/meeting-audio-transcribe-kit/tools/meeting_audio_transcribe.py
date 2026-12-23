#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
meeting_audio_transcribe —— 会议音轨提取+转写一键管线（meeting-audio-transcribe-kit）
====================================================================================

对应犀照桌面端「会议/审讯 → 会议音轨提取（支持音频/视频）→ 选择音视频并提取转写」
与闻简 HarmonyOS 端 VideoImportPanel 原生音轨直喂 ASR 的完整链路：
    输入文件 → 16kHz 单声道 PCM WAV（extract_wav）→ 语音识别（transcribe_wav）
             → 输出 {ok, text, chars, duration_sec, engine}
供智能体把 text 写入会议/审讯转写（meeting.addUtterance）。

CLI：
    python tools/meeting_audio_transcribe.py --input <音频或视频> [--base-url ...] [--token ...] [--output kept.wav]
"""

from __future__ import annotations

import argparse
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

from extract_audio import extract_wav, DEFAULT_SR  # noqa: E402
from transcribe_audio import transcribe_wav, DEFAULT_BASE  # noqa: E402


def run_pipeline(input_path, base_url=DEFAULT_BASE, token='', output_wav=None,
                 sample_rate=DEFAULT_SR, timeout=120):
    """抽轨 + 转写；未指定 output_wav 时自动清理临时 WAV。"""
    ex = extract_wav(input_path, output_wav, sample_rate)
    if not ex.get('ok'):
        return {'ok': False, 'tool': 'meeting_audio_transcribe', 'stage': 'extract',
                'message': ex.get('message', '音轨提取失败')}
    wav = ex['wav_path']
    temp = (output_wav is None)
    try:
        tr = transcribe_wav(wav, base_url, token, timeout)
    finally:
        if temp:
            try:
                os.remove(wav)
            except Exception:
                pass
    if not tr.get('ok'):
        return {'ok': False, 'tool': 'meeting_audio_transcribe', 'stage': 'transcribe',
                'message': tr.get('message', '语音识别失败'), 'engine': ex.get('engine'),
                'duration_sec': ex.get('duration_sec')}
    return {
        'ok': True, 'tool': 'meeting_audio_transcribe', 'input': input_path,
        'text': tr.get('text', ''), 'chars': tr.get('chars', 0),
        'duration_sec': ex.get('duration_sec'), 'sample_rate': ex.get('sample_rate'),
        'engine': ex.get('engine'), 'wav_path': output_wav or '',
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='会议音轨提取 + 语音识别转写')
    ap.add_argument('--input', required=True, help='会议录音或现场视频文件路径')
    ap.add_argument('--base-url', default=os.environ.get('XIZHAO_BASE', DEFAULT_BASE))
    ap.add_argument('--token', default=os.environ.get('XIZHAO_TOKEN', ''))
    ap.add_argument('--output', default=None, help='可选：保留提取出的 WAV 路径')
    ap.add_argument('--sample-rate', type=int, default=DEFAULT_SR)
    ap.add_argument('--timeout', type=int, default=120)
    a = ap.parse_args(argv)
    res = run_pipeline(a.input, a.base_url, a.token, a.output, a.sample_rate, a.timeout)
    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0 if res.get('ok') else 1


if __name__ == '__main__':
    sys.exit(main())
