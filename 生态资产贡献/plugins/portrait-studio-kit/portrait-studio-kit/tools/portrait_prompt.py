#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把结构化特征编译为照片级写实提示词（英文正向 + 负向词，兼容 SD1.5 Realistic Vision / 文生图服务）。"""
import argparse
import json
import os
import sys

NEG = ('cartoon, illustration, painting, drawing, sketch, anime, 3d render, cgi, doll, plastic skin, '
       'lowres, blurry, out of focus, deformed, disfigured, bad anatomy, bad proportions, extra limbs, '
       'extra fingers, mutated hands, malformed face, cross-eyed, watermark, text, letters, signs, logo, '
       'border, frame, signature, child, toddler, kid')

EN = {
    '男': 'male', '女': 'female', '圆脸': 'round face', '方脸': 'square face', '长脸': 'long face',
    '瓜子脸': 'oval V-shaped face', '菱形脸': 'diamond face', '鹅蛋脸': 'oval face',
    '白皙': 'fair skin', '偏白': 'light skin', '正常': 'natural skin tone', '偏黑': 'tanned skin', '黝黑': 'dark skin',
    '短发': 'short hair', '长发': 'long hair', '寸头': 'buzz cut', '光头': 'bald', '卷发': 'curly hair',
    '马尾': 'ponytail', '丸子头': 'hair bun', '刘海': 'bangs', '偏分': 'side-parted hair', '背头': 'slicked-back hair',
    '平头': 'flat top hair', '刺猬头': 'spiky hair', '波波头': 'bob haircut', '双马尾': 'twin tails', '脏辫': 'dreadlocks',
    '爆炸头': 'afro hair', '地中海': 'balding crown', '盘发': 'updo',
    '黑色头发': 'black hair', '黑色': 'black', '棕色': 'brown', '黄色': 'blonde', '白色': 'white', '花白': 'graying hair',
    '红色': 'red', '蓝色': 'blue', '绿色': 'green', '紫色': 'purple',
    '浓眉': 'thick eyebrows', '细眉': 'thin eyebrows', '柳叶眉': 'willow-leaf eyebrows', '剑眉': 'sword-shaped eyebrows',
    '一字眉': 'straight eyebrows', '八字眉': 'drooping eyebrows', '弯眉': 'arched eyebrows', '断眉': 'eyebrow slit',
    '大眼': 'large eyes', '小眼': 'small eyes', '双眼皮': 'double eyelids', '单眼皮': 'monolid eyes',
    '三角眼': 'triangular eyes', '丹凤眼': 'phoenix eyes', '下垂眼': 'droopy eyes', '上挑眼': 'upturned eyes',
    '高鼻梁': 'high nose bridge', '塌鼻梁': 'flat nose bridge', '鹰钩鼻': 'hooked nose', '宽鼻': 'wide nose',
    '蒜头鼻': 'bulbous nose', '朝天鼻': 'upturned nose', '直鼻': 'straight nose', '歪鼻': 'crooked nose',
    '薄唇': 'thin lips', '厚唇': 'full lips', '宽嘴': 'wide mouth', '小嘴': 'small mouth', '嘴角上扬': 'slight smile',
    '嘴角下垂': 'downturned mouth', '歪嘴': 'crooked mouth',
    '胡茬': 'stubble', '络腮胡': 'full beard', '山羊胡': 'goatee', '八字胡': 'handlebar mustache', '全须': 'full beard and mustache',
    '黑框眼镜': 'black-framed glasses', '金属框眼镜': 'metal-rimmed glasses', '无框眼镜': 'rimless glasses',
    '墨镜': 'sunglasses', '老花镜': 'reading glasses', '护目镜': 'goggles',
    '鸭舌帽': 'flat cap', '棒球帽': 'baseball cap', '毛线帽': 'knit beanie', '渔夫帽': 'bucket hat',
    '安全帽': 'hard hat', '礼帽': 'fedora hat', '头巾': 'headscarf', '头盔': 'helmet',
    '口罩': 'face mask', '医用口罩': 'surgical mask', '面罩': 'face shield', '围巾遮脸': 'scarf covering face',
    '瘦': 'slim build', '中等': 'medium build', '壮实': 'sturdy build', '偏胖': 'heavy build', '健壮': 'athletic build',
    '自然': 'neutral expression', '平静': 'calm expression', '凶狠': 'fierce expression', '慌张': 'panicked expression',
    '阴沉': 'gloomy expression', '微笑': 'slight smile', '愤怒': 'angry expression', '痛苦': 'painful expression',
    '紧张': 'nervous expression', '惊恐': 'terrified expression', '冷漠': 'cold expression', '得意': 'smug expression',
    '悲伤': 'sad expression', '警惕': 'alert expression',
    'T恤': 't-shirt', '衬衫': 'shirt', '卫衣': 'hoodie', '夹克': 'jacket', '西装外套': 'suit jacket', '风衣': 'trench coat',
    '大衣': 'overcoat', '羽绒服': 'down jacket', '运动服': 'tracksuit', '背心': 'vest', '连衣裙': 'dress', '制服': 'uniform', '工装': 'workwear',
    '条纹': 'striped', '格子': 'plaid', '波点': 'polka dot', '印花': 'printed', '迷彩': 'camouflage', '拼色': 'color-block',
    '轿车': 'sedan car', 'SUV': 'SUV vehicle', 'MPV面包车': 'MPV van', '货车': 'cargo truck', '客车': 'coach bus',
    '摩托车': 'motorcycle', '电动自行车': 'electric scooter', '自行车': 'bicycle', '三轮车': 'tricycle', '船': 'boat',
    '双拼': 'two-tone paint', '贴膜': 'tinted windows', '深色': 'dark windows', '透明': 'clear windows',
    '警灯': 'police light bar', '出租车顶灯': 'taxi roof sign', '行李架': 'roof rack',
    '划痕': 'scratches on body', '凹陷': 'dent on body', '破损': 'damage', '多处破损': 'multiple damages',
    '手机': 'smartphone', '双肩包': 'backpack', '手提包': 'handbag', '斜挎包': 'crossbody bag', '拉杆箱': 'rolling suitcase',
    '行李箱': 'suitcase', '纸袋': 'paper bag', '塑料袋': 'plastic bag', '刀具': 'knife', '箱子': 'box', '鞋': 'shoe',
    '手表': 'wristwatch', '首饰': 'jewelry', '证件': 'ID card', '笔记本电脑': 'laptop', '平板': 'tablet', '钥匙': 'keys',
    '雨伞': 'umbrella', '手套': 'gloves', '水杯': 'water bottle', '瓶子': 'bottle', '工具': 'hand tool', '现金': 'cash',
    '塑料': 'plastic', '金属': 'metal', '皮革': 'leather', '帆布': 'canvas', '玻璃': 'glass', '木质': 'wood', '纸质': 'paper', '织物': 'fabric',
    '街道': 'street', '小巷': 'alley', '室内房间': 'indoor room', '商铺/便利店': 'convenience store front',
    '办公室': 'office', '工地': 'construction site', '公园': 'park', '乡村': 'rural village', '公路': 'road',
    '停车场': 'parking lot', '车站': 'station', '码头': 'dock', '野外': 'wilderness', '娱乐场所': 'nightlife venue', '餐厅/饭店': 'restaurant',
    '清晨': 'early morning', '白天': 'daytime', '正午': 'noon', '傍晚': 'dusk', '夜晚': 'night', '深夜': 'late night',
    '晴': 'sunny', '多云': 'cloudy', '阴': 'overcast', '雨': 'rain', '雪': 'snow', '雾': 'fog', '大风': 'windy',
    '自然光': 'natural light', '路灯': 'streetlights', '室内灯光': 'indoor lighting', '霓虹灯': 'neon lights',
    '昏暗': 'dim light', '强光': 'harsh light', '火光': 'firelight',
    '柏油路': 'asphalt road', '水泥地': 'concrete ground', '地砖': 'tiled floor', '木地板': 'wooden floor',
    '泥土地': 'dirt ground', '草地': 'grass', '地毯': 'carpet', '台阶': 'steps',
    '平静': 'calm', '紧张': 'tense', '混乱': 'chaotic', '拥挤': 'crowded', '空旷': 'empty',
}
COLOR_EN = {'黑色': 'black', '白色': 'white', '银灰': 'silver gray', '灰色': 'gray', '红色': 'red', '蓝色': 'blue',
            '深蓝': 'dark blue', '黄色': 'yellow', '绿色': 'green', '棕色': 'brown', '橙色': 'orange', '紫色': 'purple',
            '粉色': 'pink', '酒红': 'burgundy', '卡其': 'khaki', '米色': 'beige', '透明': 'transparent', '银色': 'silver', '金色': 'gold'}


def tr(v):
    s = str(v or '').strip()
    if not s:
        return ''
    if s in EN:
        return EN[s]
    # 中文衣物短语：深蓝色夹克 -> dark blue jacket
    out = s
    for cn, en in sorted(COLOR_EN.items(), key=lambda kv: -len(kv[0])):
        if cn in out:
            out = out.replace(cn, en)
            break
    for cn, en in sorted(EN.items(), key=lambda kv: -len(kv[0])):
        if len(cn) >= 2 and cn in out and cn not in COLOR_EN:
            out = out.replace(cn, en)
    return out


def compile_prompt(target, features, text=''):
    f = features if isinstance(features, dict) else {}
    t = str(text or '').strip()
    if target == 'suspect':
        parts = []
        if f.get('gender'):
            parts.append(tr(f['gender']))
        if f.get('age_range'):
            parts.append(str(f['age_range']).replace('岁', ' years old'))
        if f.get('skin_tone'):
            parts.append(tr(f['skin_tone']))
        if f.get('face_shape'):
            parts.append(tr(f['face_shape']))
        if f.get('hair_style'):
            parts.append(tr(f['hair_style']))
        if f.get('hair_color'):
            parts.append(tr(f['hair_color']) + ' hair')
        for k in ('eyebrows', 'eyes', 'nose', 'mouth', 'beard', 'glasses', 'hat', 'mask', 'build', 'expression'):
            if f.get(k):
                parts.append(tr(f[k]))
        if f.get('clothing_top'):
            parts.append(tr(f['clothing_top']))
        if f.get('clothing_style') and not f.get('clothing_top'):
            parts.append(tr(f['clothing_style']))
        core = ', '.join([p for p in parts if p])
        prompt = (('RAW photo portrait of a Chinese person: ' + core + '. ') if core else 'RAW photo portrait of a Chinese person. ') + \
                 ('Extra detail from witness description: ' + t[:160] + '. ' if t else '') + \
                 'front-facing head and shoulders portrait, plain neutral grey studio background, soft even lighting, ' \
                 'natural skin texture, detailed face, 85mm lens, sharp focus, RAW photo, photorealistic, high detail'
    elif target == 'vehicle':
        parts = []
        if f.get('color'):
            parts.append(tr(f['color']))
        if f.get('vehicle_type'):
            parts.append(tr(f['vehicle_type']))
        if f.get('pattern'):
            parts.append(tr(f['pattern']))
        if f.get('windows'):
            parts.append(tr(f['windows']))
        if f.get('roof_sign'):
            parts.append(tr(f['roof_sign']))
        if f.get('damage'):
            parts.append(tr(f['damage']))
        if f.get('text_mark'):
            parts.append(str(f['text_mark'])[:60])
        core = ' '.join([p for p in parts if p]) or 'sedan car'
        prompt = ('RAW photo of a real ' + core + ', side three-quarter view, ' + (t[:100] + '. ' if t else '') +
                  'realistic car body reflections, detailed wheels and windows, street background, natural daylight, '
                  '85mm lens, sharp focus, high detail, photorealistic')
    elif target == 'evidence':
        parts = []
        if f.get('color'):
            parts.append(tr(f['color']))
        if f.get('material'):
            parts.append(tr(f['material']))
        if f.get('category'):
            parts.append(tr(f['category']))
        core = ' '.join([p for p in parts if p]) or 'evidence item'
        prompt = ('RAW photo of a real ' + core + ', ' + (t[:100] + '. ' if t else '') +
                  'evidence photograph style, on a clean neutral grey surface, soft studio lighting, natural material texture, '
                  '85mm macro lens, sharp focus, high detail, photorealistic')
    else:
        parts = []
        for k in ('time_of_day', 'weather', 'env_type', 'lighting', 'ground', 'atmosphere'):
            if f.get(k):
                parts.append(tr(f[k]))
        env = ', '.join([p for p in parts if p]) or 'street at night'
        ents = f.get('entities') if isinstance(f.get('entities'), list) else []
        ent_txt = []
        for e in ents[:3]:
            if not isinstance(e, dict):
                continue
            ef = e.get('features') if isinstance(e.get('features'), dict) else {}
            who = str(e.get('name') or e.get('role') or ef.get('gender') or 'person')
            act = tr(e.get('action') or '')
            posi = tr(e.get('position') or '')
            cl = tr(e.get('clothing') or ef.get('clothing_top') or '')
            ent_txt.append(' '.join([x for x in [who, cl, act, posi] if x]))
        prompt = ('RAW photo, ' + env + '. ' + ('; '.join(ent_txt) + '. ' if ent_txt else '') + (t[:140] + '. ' if t else '') +
                  'realistic crime scene photography, natural lighting and shadows, 35mm lens, sharp focus, high detail, photorealistic')
    return {'ok': True, 'target_type': target, 'prompt': prompt, 'negative_prompt': NEG}


def main(argv=None):
    ap = argparse.ArgumentParser(description='画像写实提示词编译')
    ap.add_argument('--target-type', default='suspect', choices=['suspect', 'vehicle', 'evidence', 'scene'])
    ap.add_argument('--features', default='')
    ap.add_argument('--text', default='')
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    try:
        f = {}
        if args.features:
            if os.path.isfile(args.features):
                f = json.load(open(args.features, encoding='utf-8'))
            else:
                f = json.loads(args.features)
        res = compile_prompt(args.target_type, f, args.text)
    except Exception as e:
        res = {'ok': False, 'error': str(e)[:300]}
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        open(args.output_json, 'w', encoding='utf-8').write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
