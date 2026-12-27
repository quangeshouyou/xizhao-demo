#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""现场还原结构校验 + 中文画面方位 → 归一化坐标映射（与犀照/言景核验方位约定一致）。"""
import argparse
import json
import os
import sys

POSN = {
    '画面左侧前景': [-2.6, 1.4, 1.15], '画面左侧中景': [-2.4, 0.4, 0.95],
    '画面中央前景': [0.0, 1.5, 1.2], '画面中央': [0.0, 0.6, 1.0], '画面中央中景': [0.0, 0.2, 0.88],
    '画面右侧前景': [2.6, 1.4, 1.15], '画面右侧中景': [2.5, 0.4, 0.95],
    '画面远景': [0.0, -1.2, 0.75], '背景左侧': [-2.8, -1.0, 0.8], '背景右侧': [2.8, -1.0, 0.8],
}
POS_NORM = {
    '画面左侧前景': [0.22, 0.77], '画面左侧中景': [0.22, 0.65], '画面中央前景': [0.50, 0.81],
    '画面中央': [0.50, 0.70], '画面中央中景': [0.50, 0.63], '画面右侧前景': [0.78, 0.77],
    '画面右侧中景': [0.78, 0.65], '画面远景': [0.50, 0.52], '背景左侧': [0.18, 0.52], '背景右侧': [0.82, 0.52],
}
KINDS = ('suspect', 'vehicle', 'evidence')
ROLES = ('嫌疑人', '被害人', '目击者', '路人', '民警', '其他')
KIND_SIZE = {'suspect': [0.5, 1.7, 0.4], 'vehicle': [1.9, 1.5, 4.4], 'evidence': [0.6, 0.6, 0.6]}


def norm_entities(scene):
    sc = scene if isinstance(scene, dict) else {}
    ents = sc.get('entities') if isinstance(sc.get('entities'), list) else []
    out = []
    warnings = []
    for i, e in enumerate(ents[:12]):
        if not isinstance(e, dict):
            warnings.append('实体 %d 不是对象，已忽略' % (i + 1))
            continue
        kind = str(e.get('kind') or 'suspect')
        if kind not in KINDS:
            warnings.append('实体 %d kind=%s 非标准，按 suspect 处理' % (i + 1, kind))
            kind = 'suspect'
        role = str(e.get('role') or ('嫌疑人' if kind == 'suspect' else '其他'))
        pos = str(e.get('position') or '画面中央')
        pn = POS_NORM.get(pos)
        if pn is None:
            # 容错匹配
            for k in POS_NORM:
                if k in pos or pos in k:
                    pn = POS_NORM[k]
                    pos = k
                    break
        if pn is None:
            pn = [0.5, 0.7]
            warnings.append('实体 %d 位置「%s」无法识别，按画面中央处理' % (i + 1, pos))
        feats = e.get('features') if isinstance(e.get('features'), dict) else {}
        clean_feats = {}
        for k, v in feats.items():
            if isinstance(v, (str, int, float, bool)):
                clean_feats[str(k)] = str(v)
        out.append({
            'role': role, 'kind': kind, 'name': str(e.get('name') or (role + str(i + 1))),
            'position': pos, 'facing': str(e.get('facing') or '面向镜头'),
            'action': str(e.get('action') or ('驾驶车辆' if kind == 'vehicle' else '站立')),
            'clothing': str(e.get('clothing') or ''),
            'features': clean_feats,
            'norm': {'x': pn[0], 'z': pn[1], 'scale': POSN.get(pos, [0, 0, 1.0])[2]},
            'bbox_m': KIND_SIZE[kind],
            'tune': e.get('tune') if isinstance(e.get('tune'), dict) else {'x': 0, 'y': 0, 'scale': 1, 'rotY': 0},
        })
    env_keys = ('env_type', 'time_of_day', 'weather', 'lighting', 'ground', 'atmosphere')
    env = {k: str(sc.get(k) or '') for k in env_keys if sc.get(k)}
    return {'ok': True, 'title': str(sc.get('title') or ''), 'env': env, 'entity_count': len(out),
            'entities': out, 'warnings': warnings}


def main(argv=None):
    ap = argparse.ArgumentParser(description='现场实体结构校验与方位映射')
    ap.add_argument('--scene', required=True, help='现场结构 JSON 字符串或文件路径')
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    try:
        sc = json.load(open(args.scene, encoding='utf-8')) if os.path.isfile(args.scene) else json.loads(args.scene)
        res = norm_entities(sc)
    except Exception as e:
        res = {'ok': False, 'error': str(e)[:300]}
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        open(args.output_json, 'w', encoding='utf-8').write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
