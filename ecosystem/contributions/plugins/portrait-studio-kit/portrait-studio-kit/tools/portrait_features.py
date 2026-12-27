#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""模拟画像特征校验、归一与口述确定性关键词抽取（纯标准库）。

用法:
  python portrait_features.py --target-type suspect --text "男，三十多岁，圆脸，短发偏分，浓眉，黑框眼镜，深蓝色夹克"
  python portrait_features.py --target-type vehicle --features '{"color":"白色","vehicle_type":"SUV"}'
"""
import argparse
import json
import os
import re
import sys

TARGETS = ('suspect', 'vehicle', 'evidence', 'scene')

SCHEMA = {
    'suspect': {
        'gender': ['男', '女', '不确定'],
        'age_range': ['10-20岁', '20-30岁', '30-40岁', '40-50岁', '50-60岁', '60岁以上'],
        'face_shape': ['圆脸', '方脸', '长脸', '瓜子脸', '菱形脸', '鹅蛋脸'],
        'skin_tone': ['白皙', '偏白', '正常', '偏黑', '黝黑'],
        'hair_style': ['短发', '长发', '寸头', '光头', '卷发', '马尾', '丸子头', '刘海', '偏分', '背头', '平头', '刺猬头', '波波头', '双马尾', '脏辫', '爆炸头', '地中海', '盘发'],
        'hair_color': ['黑色', '棕色', '黄色', '白色', '花白', '红色', '蓝色', '绿色', '紫色', '染发'],
        'eyebrows': ['浓眉', '细眉', '柳叶眉', '剑眉', '一字眉', '八字眉', '弯眉', '断眉'],
        'eyes': ['大眼', '小眼', '双眼皮', '单眼皮', '三角眼', '丹凤眼', '下垂眼', '上挑眼', '独眼'],
        'eye_color': ['黑色', '棕色', '蓝色', '灰色', '其他'],
        'nose': ['高鼻梁', '塌鼻梁', '鹰钩鼻', '宽鼻', '蒜头鼻', '朝天鼻', '直鼻', '歪鼻'],
        'mouth': ['薄唇', '厚唇', '宽嘴', '小嘴', '嘴角上扬', '嘴角下垂', '歪嘴'],
        'beard': ['无', '胡茬', '络腮胡', '山羊胡', '八字胡', '全须'],
        'glasses': ['无', '黑框眼镜', '金属框眼镜', '无框眼镜', '墨镜', '老花镜', '护目镜'],
        'hat': ['无', '鸭舌帽', '棒球帽', '毛线帽', '渔夫帽', '安全帽', '礼帽', '头巾', '头盔'],
        'mask': ['无', '口罩', '医用口罩', '面罩', '围巾遮脸'],
        'build': ['瘦', '中等', '壮实', '偏胖', '健壮'],
        'expression': ['自然', '平静', '凶狠', '慌张', '阴沉', '微笑', '愤怒', '痛苦', '紧张', '惊恐', '冷漠', '得意', '悲伤', '警惕'],
        'clothing_style': ['T恤', '衬衫', '卫衣', '夹克', '西装外套', '风衣', '大衣', '羽绒服', '运动服', '背心', '连衣裙', '制服', '工装', '其他'],
        'clothing_pattern': ['纯色', '条纹', '格子', '波点', '印花', '字母', '迷彩', '拼色', '其他'],
    },
    'vehicle': {
        'vehicle_type': ['轿车', 'SUV', 'MPV面包车', '货车', '客车', '摩托车', '电动自行车', '自行车', '三轮车', '船', '其他', '不确定'],
        'color': ['黑色', '白色', '银灰', '灰色', '红色', '蓝色', '黄色', '绿色', '棕色', '橙色', '紫色', '其他'],
        'pattern': ['纯色', '双拼', '条纹', '迷彩', '贴膜', '警用涂装', '其他'],
        'windows': ['透明', '深色', '贴膜', '部分遮挡', '无窗'],
        'roof_sign': ['无', '警灯', '出租车顶灯', '行李架', '广告牌', '大喇叭'],
        'damage': ['无', '划痕', '凹陷', '破损', '多处破损', '泥渍'],
        'direction': ['由东向西', '由西向东', '由南向北', '由北向南', '向左侧', '向右侧', '背向镜头', '面向镜头'],
        'size': ['小型', '中型', '大型', '不确定'],
    },
    'evidence': {
        'category': ['手机', '双肩包', '手提包', '斜挎包', '拉杆箱', '行李箱', '纸袋', '塑料袋', '刀具', '箱子', '鞋', '手表', '首饰', '证件', '笔记本电脑', '平板', '电子设备', '钥匙', '雨伞', '口罩', '手套', '帽子', '水杯', '瓶子', '工具', '现金', '其他'],
        'shape': ['圆形', '方形', '长条形', '椭圆形', '不规则'],
        'color': ['黑色', '白色', '灰色', '红色', '蓝色', '黄色', '绿色', '棕色', '银色', '金色', '橙色', '紫色', '透明', '其他'],
        'material': ['塑料', '金属', '皮革', '帆布', '玻璃', '木质', '纸质', '织物', '其他'],
        'damage': ['无', '划痕', '污渍', '破损', '缺失部件'],
    },
    'scene': {
        'env_type': ['街道', '小巷', '室内房间', '商铺/便利店', '办公室', '工地', '公园', '乡村', '公路', '停车场', '车站', '码头', '野外', '娱乐场所', '餐厅/饭店', '其他'],
        'time_of_day': ['清晨', '白天', '正午', '傍晚', '夜晚', '深夜', '不明'],
        'weather': ['晴', '多云', '阴', '雨', '雪', '雾', '大风', '不明'],
        'lighting': ['自然光', '路灯', '室内灯光', '霓虹灯', '昏暗', '强光', '火光', '不明'],
        'ground': ['柏油路', '水泥地', '地砖', '木地板', '泥土地', '草地', '地毯', '台阶', '不明'],
        'atmosphere': ['平静', '紧张', '混乱', '昏暗', '拥挤', '空旷'],
    },
}
TEXT_KEYS = {
    'suspect': ['height', 'posture', 'clothing_top', 'clothing_outer', 'clothing_bottom', 'shoes', 'bag', 'accessories', 'scar_mark', 'voice', 'other_notes', 'summary'],
    'vehicle': ['color2', 'plate', 'brand_mark', 'text_mark', 'cargo', 'modification', 'occupants', 'other_notes', 'summary'],
    'evidence': ['color2', 'size', 'brand', 'text_mark', 'features', 'quantity', 'stains', 'other_notes', 'summary'],
    'scene': ['moment', 'environment', 'other_notes', 'summary'],
}

# 口述关键词规则（确定性，不依赖大模型）
K = [
    ('gender', [('男', '男'), ('女', '女')]),
    ('age_range', [('十多', '10-20岁'), ('十几', '10-20岁'), ('二十', '20-30岁'), ('三十', '30-40岁'), ('四十', '40-50岁'), ('五十', '50-60岁'), ('六十', '60岁以上'), ('老年', '60岁以上'), ('中年', '40-50岁'), ('青年', '20-30岁')]),
    ('face_shape', [('瓜子', '瓜子脸'), ('圆脸', '圆脸'), ('方脸', '方脸'), ('长脸', '长脸'), ('菱形', '菱形脸'), ('鹅蛋', '鹅蛋脸')]),
    ('skin_tone', [('白皙', '白皙'), ('偏白', '偏白'), ('偏黑', '偏黑'), ('黝黑', '黝黑')]),
    ('hair_style', [('短发', '短发'), ('长发', '长发'), ('寸头', '寸头'), ('光头', '光头'), ('卷发', '卷发'), ('马尾', '马尾'), ('丸子头', '丸子头'), ('刘海', '刘海'), ('偏分', '偏分'), ('背头', '背头'), ('平头', '平头'), ('刺猬头', '刺猬头'), ('波波头', '波波头'), ('双马尾', '双马尾'), ('脏辫', '脏辫'), ('爆炸头', '爆炸头'), ('地中海', '地中海'), ('盘发', '盘发')]),
    ('hair_color', [('黑色头发', '黑色'), ('黑发', '黑色'), ('棕色头发', '棕色'), ('黄发', '黄色'), ('白发', '白色'), ('花白', '花白'), ('红发', '红色'), ('蓝发', '蓝色'), ('绿发', '绿色')]),
    ('eyebrows', [('浓眉', '浓眉'), ('细眉', '细眉'), ('柳叶眉', '柳叶眉'), ('剑眉', '剑眉'), ('一字眉', '一字眉'), ('八字眉', '八字眉'), ('弯眉', '弯眉'), ('断眉', '断眉')]),
    ('eyes', [('大眼', '大眼'), ('小眼', '小眼'), ('双眼皮', '双眼皮'), ('单眼皮', '单眼皮'), ('三角眼', '三角眼'), ('丹凤眼', '丹凤眼'), ('下垂眼', '下垂眼'), ('上挑眼', '上挑眼')]),
    ('nose', [('高鼻梁', '高鼻梁'), ('塌鼻梁', '塌鼻梁'), ('鹰钩鼻', '鹰钩鼻'), ('宽鼻', '宽鼻'), ('蒜头鼻', '蒜头鼻'), ('朝天鼻', '朝天鼻'), ('直鼻', '直鼻'), ('歪鼻', '歪鼻')]),
    ('mouth', [('薄唇', '薄唇'), ('厚唇', '厚唇'), ('宽嘴', '宽嘴'), ('小嘴', '小嘴'), ('嘴角上扬', '嘴角上扬'), ('嘴角下垂', '嘴角下垂'), ('歪嘴', '歪嘴')]),
    ('beard', [('络腮胡', '络腮胡'), ('山羊胡', '山羊胡'), ('八字胡', '八字胡'), ('胡茬', '胡茬'), ('胡须', '胡茬'), ('全须', '全须')]),
    ('glasses', [('黑框眼镜', '黑框眼镜'), ('金属框眼镜', '金属框眼镜'), ('无框眼镜', '无框眼镜'), ('墨镜', '墨镜'), ('老花镜', '老花镜'), ('护目镜', '护目镜'), ('眼镜', '黑框眼镜')]),
    ('hat', [('鸭舌帽', '鸭舌帽'), ('棒球帽', '棒球帽'), ('毛线帽', '毛线帽'), ('渔夫帽', '渔夫帽'), ('安全帽', '安全帽'), ('礼帽', '礼帽'), ('头巾', '头巾'), ('头盔', '头盔')]),
    ('mask', [('医用口罩', '医用口罩'), ('口罩', '口罩'), ('面罩', '面罩'), ('围巾遮脸', '围巾遮脸')]),
    ('build', [('偏胖', '偏胖'), ('肥胖', '偏胖'), ('壮实', '壮实'), ('健壮', '健壮'), ('瘦', '瘦'), ('中等', '中等')]),
    ('expression', [('凶狠', '凶狠'), ('慌张', '慌张'), ('阴沉', '阴沉'), ('微笑', '微笑'), ('愤怒', '愤怒'), ('痛苦', '痛苦'), ('紧张', '紧张'), ('惊恐', '惊恐'), ('冷漠', '冷漠'), ('得意', '得意'), ('悲伤', '悲伤'), ('警惕', '警惕')]),
    ('clothing_style', [('T恤', 'T恤'), ('衬衫', '衬衫'), ('卫衣', '卫衣'), ('夹克', '夹克'), ('西装', '西装外套'), ('风衣', '风衣'), ('大衣', '大衣'), ('羽绒服', '羽绒服'), ('运动服', '运动服'), ('背心', '背心'), ('连衣裙', '连衣裙'), ('制服', '制服'), ('工装', '工装')]),
    ('clothing_pattern', [('条纹', '条纹'), ('格子', '格子'), ('波点', '波点'), ('印花', '印花'), ('迷彩', '迷彩'), ('拼色', '拼色')]),
    ('vehicle_type', [('SUV', 'SUV'), ('suv', 'SUV'), ('轿车', '轿车'), ('面包车', 'MPV面包车'), ('MPV', 'MPV面包车'), ('货车', '货车'), ('卡车', '货车'), ('客车', '客车'), ('公交', '客车'), ('摩托', '摩托车'), ('电动自行车', '电动自行车'), ('电动车', '电动自行车'), ('自行车', '自行车'), ('三轮', '三轮车'), ('船', '船')]),
    ('color', [('黑色', '黑色'), ('白色', '白色'), ('银灰', '银灰'), ('灰色', '灰色'), ('红色', '红色'), ('蓝色', '蓝色'), ('黄色', '黄色'), ('绿色', '绿色'), ('棕色', '棕色'), ('橙色', '橙色'), ('紫色', '紫色')]),
    ('category', [('双肩包', '双肩包'), ('背包', '双肩包'), ('手提包', '手提包'), ('斜挎包', '斜挎包'), ('拉杆箱', '拉杆箱'), ('行李箱', '行李箱'), ('纸袋', '纸袋'), ('塑料袋', '塑料袋'), ('手机', '手机'), ('刀', '刀具'), ('箱子', '箱子'), ('鞋', '鞋'), ('手表', '手表'), ('首饰', '首饰'), ('证件', '证件'), ('笔记本', '笔记本电脑'), ('平板', '平板'), ('钥匙', '钥匙'), ('雨伞', '雨伞'), ('口罩', '口罩'), ('手套', '手套'), ('帽子', '帽子'), ('水杯', '水杯'), ('瓶子', '瓶子'), ('工具', '工具'), ('现金', '现金')]),
    ('material', [('塑料', '塑料'), ('金属', '金属'), ('皮革', '皮革'), ('帆布', '帆布'), ('玻璃', '玻璃'), ('木质', '木质'), ('木头', '木质'), ('纸质', '纸质'), ('织物', '织物')]),
    ('env_type', [('便利店', '商铺/便利店'), ('商铺', '商铺/便利店'), ('超市', '商铺/便利店'), ('餐厅', '餐厅/饭店'), ('饭店', '餐厅/饭店'), ('办公室', '办公室'), ('工地', '工地'), ('公园', '公园'), ('乡村', '乡村'), ('公路', '公路'), ('停车', '停车场'), ('车站', '车站'), ('码头', '码头'), ('野外', '野外'), ('小巷', '小巷'), ('街道', '街道'), ('室内', '室内房间'), ('房间', '室内房间'), ('KTV', '娱乐场所'), ('酒吧', '娱乐场所'), ('网吧', '娱乐场所')]),
    ('time_of_day', [('清晨', '清晨'), ('早上', '清晨'), ('白天', '白天'), ('正午', '正午'), ('中午', '正午'), ('傍晚', '傍晚'), ('晚上', '夜晚'), ('夜晚', '夜晚'), ('夜里', '夜晚'), ('深夜', '深夜'), ('凌晨', '深夜')]),
    ('weather', [('小雨', '雨'), ('大雨', '雨'), ('下雨', '雨'), ('雨', '雨'), ('大雪', '雪'), ('下雪', '雪'), ('雪', '雪'), ('大雾', '雾'), ('雾', '雾'), ('大风', '大风'), ('多云', '多云'), ('阴天', '阴'), ('晴', '晴')]),
    ('lighting', [('路灯', '路灯'), ('霓虹', '霓虹灯'), ('室内灯', '室内灯光'), ('昏暗', '昏暗'), ('火光', '火光'), ('强光', '强光')]),
    ('ground', [('柏油', '柏油路'), ('沥青', '柏油路'), ('水泥', '水泥地'), ('地砖', '地砖'), ('木地板', '木地板'), ('泥土', '泥土地'), ('草地', '草地'), ('地毯', '地毯'), ('台阶', '台阶')]),
    ('atmosphere', [('紧张', '紧张'), ('混乱', '混乱'), ('拥挤', '拥挤'), ('空旷', '空旷'), ('平静', '平静')]),
]
COLOR_WORDS = ['黑色', '白色', '银灰', '灰色', '红色', '蓝色', '深蓝', '黄色', '绿色', '棕色', '橙色', '紫色', '粉色', '酒红', '卡其', '米色']


def _load_json_arg(v):
    if v is None:
        return {}
    v = v.strip()
    if not v:
        return {}
    if os.path.isfile(v):
        with open(v, encoding='utf-8') as f:
            return json.load(f)
    if v[0] in '{[':
        return json.loads(v)
    return {'_raw': v}


def extract_from_text(target, text):
    out = {}
    t = str(text or '')
    # 顺序敏感：先匹配长词，避免“黑框眼镜”被“黑色”误判
    pairs = K
    consumed = []
    for key, rules in pairs:
        if key == 'color' and target != 'vehicle' and target != 'evidence':
            continue
        if key in ('vehicle_type', 'category', 'material', 'env_type', 'weather', 'lighting', 'ground', 'time_of_day') and target not in ('vehicle', 'evidence', 'scene'):
            continue
        # 目标相关性裁剪
        if target == 'scene' and key not in ('env_type', 'time_of_day', 'weather', 'lighting', 'ground', 'atmosphere'):
            continue
        if target == 'vehicle' and key in ('face_shape', 'skin_tone', 'hair_style', 'hair_color', 'eyebrows', 'eyes', 'nose', 'mouth', 'beard', 'hat', 'mask', 'build', 'expression', 'clothing_style', 'clothing_pattern', 'glasses'):
            continue
        if target == 'evidence' and key not in ('category', 'color', 'material', 'damage'):
            continue
        if target == 'suspect' and key in ('vehicle_type', 'category', 'material', 'env_type', 'time_of_day', 'weather', 'lighting', 'ground', 'atmosphere', 'color', 'damage'):
            continue
        if target == 'suspect' and key == 'glasses' and '黑框眼镜' in t:
            out['glasses'] = '黑框眼镜'
            continue
        for kw, val in rules:
            if kw in t:
                out[key] = val
                break
    # 服装颜色：上衣/外套文本
    if target == 'suspect':
        m = re.search(r'([一-龥]{1,3}色)(?:的)?(夹克|外套|T恤|衬衫|卫衣|毛衣|大衣|风衣|羽绒服|制服|工装)', t)
        if m:
            c = m.group(1)
            if c == '深蓝色':
                out['clothing_top'] = '深蓝色' + m.group(2)
            else:
                out['clothing_top'] = c + m.group(2)
        else:
            # 仅提取“穿/身穿”后的颜色衣物片段
            m2 = re.search(r'(?:穿|身穿|上身穿)[^，。；,;]{0,20}', t)
            if m2:
                out['clothing_top'] = m2.group(0).replace('身穿', '').replace('穿', '').replace('上身穿', '').strip()
    return out


def normalize_features(target, features, text=''):
    out = {}
    warnings = []
    schema = SCHEMA.get(target, {})
    raw = {}
    if isinstance(features, dict):
        raw.update(features)
    if text:
        ext = extract_from_text(target, text)
        for k, v in ext.items():
            if k not in raw or not str(raw.get(k, '')).strip():
                raw[k] = v
    for k, v in raw.items():
        if v is None or isinstance(v, (dict, list)):
            continue
        s = str(v).strip()
        if not s:
            continue
        if k in schema:
            opts = schema[k]
            if s in opts:
                out[k] = s
            else:
                low = s.lower()
                exact_ci = [o for o in opts if o.lower() == low]
                if exact_ci:
                    out[k] = exact_ci[0]
                    continue
                # 容错：包含匹配（取最长命中）
                cand = [o for o in opts if o and (o in s or s in o or o.lower() in low)]
                if cand:
                    out[k] = max(cand, key=len)
                else:
                    out[k] = s
                    warnings.append('字段 %s 取值「%s」不在标准选项内（已保留原值）' % (k, s))
        elif k in TEXT_KEYS.get(target, []) or (target == 'scene' and k in ('title', 'entities')):
            out[k] = s
        else:
            out[k] = s
            if len(warnings) < 20:
                warnings.append('未登记字段 %s（已保留）' % k)
    # 完整度
    keys = list(schema.keys())
    filled = sum(1 for k in keys if str(out.get(k, '')).strip())
    completeness = round(filled / len(keys), 3) if keys else 0.0
    summary_parts = []
    for k in keys:
        if out.get(k):
            summary_parts.append('%s:%s' % (k, out[k]))
    if out.get('clothing_top'):
        summary_parts.append('clothing_top:%s' % out['clothing_top'])
    return {
        'ok': True,
        'target_type': target,
        'features': out,
        'completeness': completeness,
        'missing_schema_keys': [k for k in keys if not str(out.get(k, '')).strip()],
        'warnings': warnings,
        'summary': '；'.join(summary_parts),
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='模拟画像特征校验/归一/口述抽取')
    ap.add_argument('--target-type', default='suspect', choices=TARGETS)
    ap.add_argument('--features', default='', help='结构化特征 JSON 字符串或文件路径')
    ap.add_argument('--text', default='', help='群众/目击者口述文本')
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    try:
        feat = _load_json_arg(args.features)
        if '_raw' in feat and len(feat) == 1:
            args.text = args.text or feat['_raw']
            feat = {}
        res = normalize_features(args.target_type, feat, args.text)
    except Exception as e:
        res = {'ok': False, 'error': str(e)[:300]}
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
