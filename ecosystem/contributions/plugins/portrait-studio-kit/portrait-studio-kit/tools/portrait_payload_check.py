#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""模拟画像保存载荷预检：字段、PNG 魔数/尺寸、SHA-256 与脱敏提示（纯标准库）。"""
import argparse
import base64
import hashlib
import json
import os
import struct
import sys

TARGETS = ('suspect', 'vehicle', 'evidence', 'scene')
PNG_SIG = b'\x89PNG\r\n\x1a\n'


def check(payload):
    p = payload if isinstance(payload, dict) else {}
    warnings = []
    errors = []
    target = str(p.get('target_type') or '')
    if target not in TARGETS:
        errors.append('target_type 必须为 suspect/vehicle/evidence/scene 之一（当前: %r）' % target)
    if not str(p.get('name') or '').strip():
        warnings.append('name 为空：将使用默认未命名')
    feats = p.get('features')
    if feats is None:
        errors.append('缺少 features（应为对象）')
        feats = {}
    elif not isinstance(feats, dict):
        errors.append('features 必须为 JSON 对象')
        feats = {}
    png_b64 = str(p.get('png_b64') or '')
    sha_given = str(p.get('sha256') or '').lower()
    png_info = {'present': bool(png_b64), 'bytes': 0, 'width': 0, 'height': 0, 'sha256': ''}
    if not png_b64:
        errors.append('缺少 png_b64（画像需由本地拼图/3D 快照或 AI 生成后保存）')
    else:
        raw = None
        try:
            raw = base64.b64decode(png_b64.split(',', 1)[-1], validate=True)
        except Exception:
            try:
                raw = base64.b64decode(png_b64.split(',', 1)[-1])
            except Exception:
                errors.append('png_b64 不是合法 base64')
        if raw is not None:
            png_info['bytes'] = len(raw)
            png_info['sha256'] = hashlib.sha256(raw).hexdigest()
            if not raw.startswith(PNG_SIG):
                errors.append('png_b64 不是 PNG 文件（魔数不匹配）')
            elif len(raw) >= 24:
                w, h = struct.unpack('>II', raw[16:24])
                png_info['width'], png_info['height'] = int(w), int(h)
                if w < 16 or h < 16:
                    warnings.append('图片尺寸较小（%dx%d），可能无法用于辨认' % (w, h))
                if w > 4096 or h > 4096:
                    warnings.append('图片尺寸较大（%dx%d），入库前建议压缩' % (w, h))
            if sha_given and sha_given != png_info['sha256']:
                errors.append('sha256 与 png_b64 实际值不一致')
            if png_info['bytes'] > 8 * 1024 * 1024:
                warnings.append('图片超过 8MB，入库可能超出后端限制')
    as_ev = bool(p.get('as_evidence'))
    if as_ev and not str(p.get('case_id') or '').strip():
        warnings.append('as_evidence=true 但 case_id 为空：无法关联案件证据链')
    # 敏感信息提示（避免把手机号/身份证号写入备注）
    note = str(p.get('note') or '') + ' ' + str(feats.get('other_notes') or '')
    import re
    if re.search(r'1\d{10}', note):
        warnings.append('备注/特征中疑似包含 11 位手机号，建议脱敏')
    if re.search(r'\d{17}[\dXx]', note):
        warnings.append('备注/特征中疑似包含 18 位身份证号，建议脱敏')
    return {'ok': len(errors) == 0, 'target_type': target, 'name': str(p.get('name') or ''),
            'feature_count': len(feats), 'as_evidence': as_ev, 'case_id': str(p.get('case_id') or ''),
            'png': png_info, 'errors': errors, 'warnings': warnings}


def main(argv=None):
    ap = argparse.ArgumentParser(description='画像保存载荷预检')
    ap.add_argument('--payload', required=True, help='保存载荷 JSON 字符串或文件路径')
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    try:
        p = json.load(open(args.payload, encoding='utf-8')) if os.path.isfile(args.payload) else json.loads(args.payload)
        res = check(p)
    except Exception as e:
        res = {'ok': False, 'error': str(e)[:300]}
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        open(args.output_json, 'w', encoding='utf-8').write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
