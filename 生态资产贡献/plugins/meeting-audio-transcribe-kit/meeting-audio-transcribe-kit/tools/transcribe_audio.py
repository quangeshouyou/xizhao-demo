#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
transcribe_audio —— 音轨转写（meeting-audio-transcribe-kit）
===========================================================

把 16kHz 单声道 WAV（base64）提交到犀照桌面后端的语音识别接口
POST {base_url}/voice/asr（后端调用豆包 ASR，与桌面端「会议音轨提取」的
media.begin/chunk/end 及闻简端音轨直喂 ASR 为同一条识别能力），返回转写文本。

CLI：
    python tools/transcribe_audio.py --wav <文件> [--base-url http://127.0.0.1:8766] [--token <X-Sync-Token>]
"""

from __future__ import annotations

import argparse
import base64
import json
import os
import sys
import urllib.error
import urllib.request

DEFAULT_BASE = 'http://127.0.0.1:8766'


def transcribe_wav(wav_path, base_url=DEFAULT_BASE, token='', timeout=120):
    """提交 WAV 到 /voice/asr 获取转写文本，返回结果字典（不抛异常）。"""
    if not wav_path or not os.path.isfile(wav_path):
        return {'ok': False, 'tool': 'transcribe_wav', 'message': 'WAV 文件不存在：%s' % wav_path}
    raw = open(wav_path, 'rb').read()
    if len(raw) < 44:
        return {'ok': False, 'tool': 'transcribe_wav', 'message': 'WAV 文件为空或无效'}
    b64 = base64.b64encode(raw).decode('ascii')
    url = base_url.rstrip('/') + '/voice/asr'
    body = json.dumps({'audio': b64}).encode('utf-8')
    req = urllib.request.Request(url, data=body, method='POST')
    req.add_header('Content-Type', 'application/json')
    if token:
        req.add_header('X-Sync-Token', token)
    try:
        with urllib.request.urlopen(req, timeout=int(timeout or 120)) as resp:
            data = json.loads(resp.read().decode('utf-8', 'ignore'))
    except urllib.error.HTTPError as e:
        try:
            data = json.loads(e.read().decode('utf-8', 'ignore'))
            msg = data.get('message') or data.get('error') or ('HTTP %d' % e.code)
        except Exception:
            msg = 'HTTP %d' % e.code
        return {'ok': False, 'tool': 'transcribe_wav', 'message': msg, 'http_status': e.code}
    except Exception as e:
        return {'ok': False, 'tool': 'transcribe_wav', 'message': '后端不可达或超时：%s' % e}
    if not isinstance(data, dict) or data.get('ok') is not True:
        msg = (data.get('message') if isinstance(data, dict) else '') or '语音识别失败'
        return {'ok': False, 'tool': 'transcribe_wav', 'message': msg}
    text = str(data.get('text') or '')
    return {'ok': True, 'tool': 'transcribe_wav', 'text': text, 'chars': len(text), 'wav_bytes': len(raw)}


def main(argv=None):
    ap = argparse.ArgumentParser(description='WAV 转写（调用犀照后端 /voice/asr）')
    ap.add_argument('--wav', required=True, help='16kHz 单声道 WAV 文件路径')
    ap.add_argument('--base-url', default=os.environ.get('XIZHAO_BASE', DEFAULT_BASE))
    ap.add_argument('--token', default=os.environ.get('XIZHAO_TOKEN', ''))
    ap.add_argument('--timeout', type=int, default=120)
    a = ap.parse_args(argv)
    res = transcribe_wav(a.wav, a.base_url, a.token, a.timeout)
    print(json.dumps(res, ensure_ascii=False, indent=2))
    return 0 if res.get('ok') else 1


if __name__ == '__main__':
    sys.exit(main())
