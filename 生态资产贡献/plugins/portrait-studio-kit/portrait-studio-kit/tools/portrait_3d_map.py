#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""特征 → 真实 3D 人像资产映射（MakeHuman CC0 资产包 + 犀照 Three.js 引擎 XzPortrait3D.update 载荷）。"""
import argparse
import json
import sys

HAIR = [('光头', ''), ('地中海', ''), ('寸头', 'short03'), ('平头', 'short03'), ('刺猬', 'short04'),
        ('爆炸', 'afro01'), ('卷发', 'bob01'), ('波波', 'bob02'), ('双马尾', 'braid01'), ('辫', 'braid01'),
        ('马尾', 'ponytail01'), ('丸子', 'ponytail01'), ('盘发', 'ponytail01'), ('长发', 'long01'),
        ('刘海', 'short02'), ('偏分', 'short02'), ('背头', 'short02'), ('短发', 'short02')]
BROW = [('浓', 'eyebrow005'), ('细', 'eyebrow006'), ('柳叶', 'eyebrow001'), ('剑', 'eyebrow002'),
        ('一字', 'eyebrow004'), ('八字', 'eyebrow011'), ('弯', 'eyebrow012'), ('断', 'eyebrow008')]
EXPR = {'自然': '', '平静': '', '凶狠': 'angry', '愤怒': 'angry', '慌张': 'shock', '惊恐': 'shock',
        '阴沉': 'gloomy', '微笑': 'smile', '得意': 'smug', '痛苦': 'pain', '悲伤': 'sad',
        '紧张': 'nervous', '警惕': 'alert', '冷漠': 'gloomy', '疲惫': 'sad'}
CLOTH_DEF = {'male_casualsuit01': '#35639e', 'male_casualsuit02': '#6b86ab', 'male_casualsuit03': '#56647a',
             'male_casualsuit04': '#3e6ea8', 'male_casualsuit05': '#2c3442', 'male_casualsuit06': '#d9dee6',
             'male_elegantsuit01': '#1d222c', 'male_worksuit01': '#2f5f9e', 'female_casualsuit01': '#3a5f9e',
             'female_casualsuit02': '#3c6aa6', 'female_elegantsuit01': '#5a3a4a', 'female_sportsuit01': '#3a6ea8'}
HAIR_COLOR = {'黑色': '#17130f', '棕色': '#3a2416', '黄色': '#b0823a', '白色': '#dedede', '花白': '#a8a8ac',
              '红色': '#7a2f24', '蓝色': '#2f3f77', '绿色': '#2f5a44', '紫色': '#50336a', '灰色': '#8a8a8e', '染发': '#6a3a5a'}


def has(s, k):
    return str(s or '').find(k) >= 0


def pick(tbl, text, default=''):
    for k, v in tbl:
        if has(text, k):
            return v
    return default


def map_3d(f, tune=None):
    f = f if isinstance(f, dict) else {}
    tune = tune if isinstance(tune, dict) else {}
    female = has(f.get('gender'), '女')
    age = str(f.get('age_range') or '')
    young, old = 0.85, 0.15
    if has(age, '10-20') or has(age, '20-30'):
        young, old = 1.0, 0.0
    elif has(age, '30-40'):
        young, old = 0.75, 0.25
    elif has(age, '40-50'):
        young, old = 0.45, 0.55
    elif has(age, '50-60'):
        young, old = 0.22, 0.78
    elif has(age, '60'):
        young, old = 0.0, 1.0
    demo = {'male_young': 0 if female else young, 'male_old': 0 if female else old,
            'female_young': young if female else 0, 'female_old': old if female else 0}
    skin_code = ('y' if young > 0.85 else ('o' if old > 0.62 else 'm')) + ('_female' if female else '_male')
    expr = EXPR.get(str(f.get('expression') or '').strip(), '')
    if not expr:
        for k, v in EXPR.items():
            if has(f.get('expression'), k):
                expr = v
                break
    hair_asset = pick(HAIR, f.get('hair_style'), 'short02')
    if has(f.get('hair_style'), '光头') or has(f.get('hair_style'), '地中海'):
        hair_asset = ''
    brow_asset = 'eyebrow001' if female else 'eyebrow004'
    if f.get('eyebrows') and not has(f.get('eyebrows'), '无'):
        brow_asset = pick(BROW, f.get('eyebrows'), brow_asset)
    style = ' '.join([str(f.get(k) or '') for k in ('clothing_style', 'clothing_outer', 'clothing_top', 'clothing')])
    if female:
        if any(has(style, x) for x in ('西装', '礼服', '大衣', '风衣', '外套', '夹克')):
            cloth = 'female_elegantsuit01'
        elif any(has(style, x) for x in ('运动', '卫衣', '冲锋')):
            cloth = 'female_sportsuit01'
        elif any(has(style, x) for x in ('衬衫', '衬衣', 'T恤', '毛衣')):
            cloth = 'female_casualsuit02'
        else:
            cloth = 'female_casualsuit01'
    else:
        if any(has(style, x) for x in ('西装', '礼服')):
            cloth = 'male_elegantsuit01'
        elif any(has(style, x) for x in ('制服', '工装', '背带')):
            cloth = 'male_worksuit01'
        elif any(has(style, x) for x in ('衬衫', '衬衣')):
            cloth = 'male_casualsuit02'
        elif any(has(style, x) for x in ('卫衣', '毛衣', 'T恤')):
            cloth = 'male_casualsuit01' if has(style, 'T恤') else 'male_casualsuit06'
        elif any(has(style, x) for x in ('夹克', '皮', '风衣', '大衣', '外套', '冲锋')):
            cloth = 'male_casualsuit03' if (has(style, '风衣') or has(style, '大衣')) else 'male_casualsuit05'
        else:
            cloth = 'male_casualsuit05'
    hair_color = '#1a1512'
    for k, v in HAIR_COLOR.items():
        if has(f.get('hair_color'), k):
            hair_color = v
            break
    eye_file = 'eye_brown.jpg'
    ec = str(f.get('eye_color') or '')
    if has(ec, '蓝'):
        eye_file = 'eye_blue.jpg'
    elif has(ec, '灰'):
        eye_file = 'eye_grey.jpg'
    elif has(ec, '其他') or has(ec, '绿'):
        eye_file = 'eye_green.jpg'
    tune_out = {'x': float(tune.get('x', 0) or 0), 'y': float(tune.get('y', 0) or 0),
                'scale': float(tune.get('scale', 1) or 1), 'rotY': float(tune.get('rotY', 0) or 0),
                'rotX': float(tune.get('rotX', 0) or 0),
                'faceW': float(tune.get('faceW', 1) or 1), 'faceH': float(tune.get('faceH', 1) or 1)}
    mapping = {
        'demo_morph': demo, 'skin_texture': 'skin_%s.jpg' % skin_code,
        'skin_normal': 'skin_%s_n.jpg' % skin_code,
        'hair_mesh': ('hair_' + hair_asset) if hair_asset else None,
        'hair_color': hair_color, 'brow_mesh': 'brow_' + brow_asset,
        'eye_texture': eye_file, 'expression_morph': expr or None,
        'cloth_mesh': 'cloth_' + cloth, 'cloth_color': CLOTH_DEF.get(cloth, '#2c3442'),
        'accessories': [k for k in ('glasses', 'hat', 'mask', 'beard', 'mustache', 'scar_mark') if f.get(k) and not has(f.get(k), '无')],
        'face_scale': {'sx': round(tune_out['faceW'], 3), 'sy': round(tune_out['faceH'], 3), 'sz': 1.0},
    }
    engine_payload = {'features': f, 'opts': {'type': 'suspect', 'scene': {}, 'tune': tune_out}}
    return {'ok': True, 'mapping': mapping, 'engine_payload': engine_payload,
            'note': '真实人体网格/贴图/形变目标来自 MakeHuman CC0 资产；accessories 由犀照引擎程序化贴合（眼镜/帽子/口罩/胡须/疤痕）。'}


def main(argv=None):
    ap = argparse.ArgumentParser(description='特征→真实3D人像映射')
    ap.add_argument('--features', required=True)
    ap.add_argument('--tune', default='')
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    try:
        import os
        f = json.load(open(args.features, encoding='utf-8')) if os.path.isfile(args.features) else json.loads(args.features)
        t = {}
        if args.tune:
            t = json.load(open(args.tune, encoding='utf-8')) if os.path.isfile(args.tune) else json.loads(args.tune)
        res = map_3d(f, t)
    except Exception as e:
        res = {'ok': False, 'error': str(e)[:300]}
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        open(args.output_json, 'w', encoding='utf-8').write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
