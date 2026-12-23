#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""meeting-audio-transcribe-kit 本地自测（纯标准库，含本地 mock ASR 服务）。"""

from __future__ import annotations

import base64
import json
import math
import os
import shutil
import struct
import sys
import tempfile
import threading
import unittest
from http.server import BaseHTTPRequestHandler, HTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(ROOT, 'tools'))

from extract_audio import extract_wav, find_ffmpeg           # noqa: E402
from transcribe_audio import transcribe_wav                  # noqa: E402
from meeting_audio_transcribe import run_pipeline            # noqa: E402

PASS = 0
FAIL = 0


def check(cond, name):
    global PASS, FAIL
    if cond:
        PASS += 1
        print('PASS', name)
    else:
        FAIL += 1
        print('FAIL', name)


def make_wav(path, sr=44100, ch=2, dur=0.25, freq=440.0):
    n = int(sr * dur)
    pcm = bytearray()
    for i in range(n):
        v = int(math.sin(2 * math.pi * freq * i / sr) * 12000)
        for _c in range(ch):
            pcm += struct.pack('<h', v)
    hdr = b'RIFF' + struct.pack('<I', 36 + len(pcm)) + b'WAVE'
    hdr += b'fmt ' + struct.pack('<IHHIIHH', 16, 1, ch, sr, sr * ch * 2, ch * 2, 16)
    hdr += b'data' + struct.pack('<I', len(pcm))
    open(path, 'wb').write(hdr + pcm)


class MockASR(BaseHTTPRequestHandler):
    seen = {}

    def log_message(self, *a):
        pass

    def do_POST(self):
        ln = int(self.headers.get('Content-Length') or 0)
        body = self.rfile.read(ln)
        tok = self.headers.get('X-Sync-Token') or ''
        MockASR.seen = {'path': self.path, 'token': tok}
        if tok != 'tok':
            out = {'ok': False, 'message': '缺少同步令牌 X-Sync-Token'}
            self.send_response(401)
        else:
            try:
                j = json.loads(body.decode('utf-8'))
                raw = base64.b64decode(j.get('audio') or '')
                MockASR.seen['riff'] = raw[:4]
                MockASR.seen['bytes'] = len(raw)
            except Exception:
                raw = b''
            if raw[:4] == b'RIFF':
                out = {'ok': True, 'text': '测试转写：现场勘查开始'}
                self.send_response(200)
            else:
                out = {'ok': False, 'message': '音频无效'}
                self.send_response(503)
        data = json.dumps(out, ensure_ascii=False).encode('utf-8')
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)


def main():
    tmp = tempfile.mkdtemp(prefix='mats_test_')
    srv = HTTPServer(('127.0.0.1', 0), MockASR)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    base = 'http://127.0.0.1:%d' % port
    try:
        # 1) 44.1k 立体声 WAV → 16k 单声道
        src = os.path.join(tmp, 'stereo_44k.wav')
        dst = os.path.join(tmp, 'out16k.wav')
        make_wav(src, 44100, 2, 0.25)
        r = extract_wav(src, dst, 16000)
        check(r.get('ok') is True and r.get('engine') == 'pure-python-wav', 'extract stereo wav ok(pure-python)')
        check(r.get('sample_rate') == 16000 and r.get('channels') == 1 and r.get('bits') == 16, 'extract outputs 16k mono 16bit')
        check(abs(r.get('duration_sec', 0) - 0.25) < 0.02, 'extract duration≈0.25s')
        hdr = open(dst, 'rb').read(44)
        check(hdr[:4] == b'RIFF' and hdr[8:12] == b'WAVE', 'output is RIFF/WAVE')
        tag, ch, sr = struct.unpack('<HHI', hdr[20:28])
        check(tag == 1 and ch == 1 and sr == 16000, 'output fmt PCM16 mono 16000Hz')

        # 2) 16k 单声道不变
        src2 = os.path.join(tmp, 'mono_16k.wav')
        make_wav(src2, 16000, 1, 0.25)
        r2 = extract_wav(src2)
        check(r2.get('ok') is True and abs(r2.get('duration_sec', 0) - 0.25) < 0.01, 'extract mono 16k passthrough')
        try:
            os.remove(r2.get('wav_path'))
        except Exception:
            pass

        # 3) 不存在输入不伪造成功
        r3 = extract_wav(os.path.join(tmp, 'nope.wav'))
        check(r3.get('ok') is False, 'missing input -> ok=false')

        # 4) ffmpeg 定位不抛异常
        ff = find_ffmpeg()
        check(ff is None or os.path.isfile(ff), 'find_ffmpeg returns path or None')

        # 5) 转写：无令牌被拒
        r4 = transcribe_wav(dst, base, '')
        check(r4.get('ok') is False and '令牌' in (r4.get('message') or ''), 'transcribe without token rejected')
        # 6) 转写：带令牌成功，服务端收到 RIFF base64
        r5 = transcribe_wav(dst, base, 'tok')
        check(r5.get('ok') is True and r5.get('text') == '测试转写：现场勘查开始', 'transcribe ok with token')
        check(MockASR.seen.get('path') == '/voice/asr', 'transcribe hits /voice/asr')
        check(MockASR.seen.get('riff') == b'RIFF' and MockASR.seen.get('bytes', 0) > 44, 'server received RIFF wav via base64')
        # 7) 管线：抽轨+转写+清理临时 wav
        kept = os.path.join(tmp, 'keep.wav')
        r6 = run_pipeline(src, base, 'tok', kept)
        check(r6.get('ok') is True and r6.get('text') == '测试转写：现场勘查开始', 'pipeline ok')
        check(r6.get('engine') == 'pure-python-wav' and r6.get('chars') == len(r6.get('text', '')), 'pipeline meta')
        check(os.path.isfile(kept), 'pipeline keeps wav when output given')
        r7 = run_pipeline(src, base, 'tok')
        check(r7.get('ok') is True and not os.path.exists(r7.get('wav_path') or 'x'), 'pipeline cleans temp wav')

        # 8) manifest / plugin.yaml 一致性
        mf = json.load(open(os.path.join(ROOT, 'manifest.json'), encoding='utf-8'))
        py = open(os.path.join(ROOT, '..', 'plugin.yaml'), encoding='utf-8').read()
        check(mf.get('id') == 'meeting-audio-transcribe-kit' and mf.get('package_type') == 'plugin', 'manifest id/type')
        check(len(mf.get('tools', [])) == 3, 'manifest declares 3 tools')
        check('name: "meeting-audio-transcribe-kit"' in py, 'plugin.yaml name matches')
    finally:
        srv.shutdown()
        shutil.rmtree(tmp, ignore_errors=True)

    print('---')
    print('PASS %d FAIL %d' % (PASS, FAIL))
    return 0 if FAIL == 0 else 1


if __name__ == '__main__':
    sys.exit(main())
