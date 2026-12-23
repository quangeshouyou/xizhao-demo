#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
parse_scene_command —— 中文现场指令 → 结构化 3D 场景动作计划（scene-semantic-kit）
================================================================================

支持：
- 动作：高亮 / 隐藏 / 显示 / 只显示 / 聚焦 / 透明度 / 标记物证 / 取消标记 / 清除高亮 /
  复位 / 截图 / 量测 / 巡游 / 书签
- 多动作拆分：“先把冰箱高亮，再隐藏沙发”“高亮门并标记为物证”
- 目标：房间（厨房）、对象（冰箱）、类型（家具）、楼层（二楼）、“X的Y”结构
- 否定：“不要高亮冰箱”
- 透明度：“把客厅透明度调到30%”“厨房半透明”“百分之四十”
- 信息不足时 needs_clarify=true 并给出澄清提示

CLI：
    python tools/parse_scene_command.py --text "把厨房的冰箱高亮" [--vocabulary vocab.json] [--output-json out.json]
"""

from __future__ import annotations

import argparse
import json
import re
import sys

from scene_ops import (cn_to_int, extract_targets, has_any_target, load_vocab,
                       normalize_text, split_clauses)

ACTION_WORDS = [
    ('unmark', ['取消物证标记', '取消标记', '取消物证', '撤销标记', '移除标记', '删除标记', '去掉标记', '取消证据标记']),
    ('clear_highlight', ['取消所有高亮', '取消高亮', '清除高亮', '关闭高亮']),
    ('reset', ['恢复默认', '重置场景', '还原场景', '恢复原样', '复位', '重置']),
    ('mark', ['标记为物证', '标记成物证', '设为物证', '标为物证', '标记物证', '物证标记',
              '标记为证据', '标记证据', '作为物证', '标成物证', '标记为', '标记']),
    ('solo', ['单独显示', '只显示', '仅显示', '只保留', '只看']),
    ('focus', ['视角移到', '镜头到', '定位到', '聚焦', '飞到', '飞过去', '前往', '定位', '视角到', '对准', '看一下']),
    ('hide', ['关闭显示', '不显示', '隐藏', '藏起来', '关掉']),
    ('show', ['显示出来', '恢复显示', '取消隐藏', '显示', '打开']),
    ('highlight', ['突出显示', '高亮', '点亮', '闪烁', '标红', '强调']),
    ('opacity', ['不透明度', '透明度', '半透明']),
    ('screenshot', ['保存视图', '截图', '截屏', '拍照']),
    ('measure', ['测尺寸', '测量', '量测', '量一下', '测距']),
    ('orbit', ['自动旋转', '转一圈', '巡游', '环绕']),
    ('bookmark', ['收藏当前视角', '记住视角', '书签']),
]

NEEDS_TARGET = {'highlight', 'hide', 'show', 'solo', 'focus', 'mark', 'unmark', 'opacity'}
NEG_PREFIX = ('不要', '别', '无需', '不用', '不必', '不需要', '请勿')


def _find_action(clause):
    """最长词优先查找动作词，返回 (op, word, start, end) 或 None。"""
    best = None
    for op, words in ACTION_WORDS:
        for w in words:
            i = clause.find(w)
            if i < 0:
                continue
            cand = (op, w, i, i + len(w))
            if best is None or len(w) > len(best[1]) or (len(w) == len(best[1]) and i < best[2]):
                best = cand
    return best


def _parse_opacity(clause):
    """解析透明度参数，返回 0-1 浮点或 None。"""
    m = re.search(r'(\d{1,3})\s*%', clause)
    if m:
        return max(0.0, min(1.0, int(m.group(1)) / 100.0))
    m = re.search(r'百分之\s*([零一二两三四五六七八九十百\d]+)', clause)
    if m:
        v = cn_to_int(m.group(1))
        if v is not None:
            return max(0.0, min(1.0, v / 100.0))
    m = re.search(r'(?:不?透明度|透明)[^\d]{0,6}(\d{1,3})(?!\s*%)', clause)
    if m:
        v = int(m.group(1))
        if v > 1:
            return max(0.0, min(1.0, v / 100.0))
        return max(0.0, min(1.0, v))
    if '半透明' in clause:
        return 0.5
    return None


def parse_clause(clause, vocab):
    clause = normalize_text(clause)
    hit = _find_action(clause)
    if not hit:
        return {
            'op': None, 'target_rooms': [], 'target_objects': [], 'target_types': [],
            'floor': None, 'room_of_object': None, 'params': {}, 'negated': False,
            'raw': clause, 'needs_clarify': True, 'missing': ['action'],
            'confidence': 0.0,
        }
    op, word, a_start, a_end = hit
    # 否定词：动作前 4 个字符内
    prefix = clause[max(0, a_start - 4):a_start]
    negated = any(p in prefix for p in NEG_PREFIX)

    # 目标文本：去掉动作词；mark/unmark 时去掉“物证/证据”字眼避免误判为目标对象
    target_text = clause[:a_start] + ' ' + clause[a_end:]
    if op in ('mark', 'unmark'):
        target_text = target_text.replace('物证', ' ').replace('证据', ' ')
    tg = extract_targets(target_text, vocab)
    params = {}

    if '所有' in clause or '全部' in clause or '一切' in clause:
        params['all'] = True
    if op == 'opacity':
        v = _parse_opacity(clause)
        if v is not None:
            params['opacity'] = round(v, 4)
    if op == 'highlight':
        m = re.search(r'(红|黄|蓝|绿|白|橙|紫)色?', clause)
        if m:
            params['color'] = m.group(1)
    if op == 'mark':
        # 标记名称可在“为/成/当作 X”后提取
        mm = re.search(r'(?:标记为|标记成|设为|标为|标成|作为|当作)\s*([^\s,，。;；]{1,12})', clause)
        if mm and mm.group(1) not in ('物证', '证据'):
            params['label'] = mm.group(1)
        else:
            params['label'] = '物证'

    action = {
        'op': op,
        'action_word': word,
        'negated': negated,
        'target_rooms': tg['rooms'],
        'target_objects': tg['objects'],
        'target_types': tg['types'],
        'floor': tg['floor'],
        'room_of_object': tg['room_of_object'],
        'params': params,
        'raw': clause,
        'needs_clarify': False,
        'missing': [],
        'confidence': 0.9,
    }

    need_target = op in NEEDS_TARGET
    has_target = has_any_target(tg) or params.get('all')
    if need_target and not has_target:
        action['needs_clarify'] = True
        action['missing'].append('target')
        action['confidence'] = 0.4
    if op == 'mark' and not has_target:
        action['needs_clarify'] = True
        action['missing'].append('target')
        action['confidence'] = 0.3
    if op == 'opacity' and 'opacity' not in params:
        action['needs_clarify'] = True
        action['missing'].append('opacity_value')
        action['confidence'] = 0.4
    if has_target:
        action['confidence'] = 0.4 if action['needs_clarify'] else 0.92
    return action


def parse_command(text, vocab=None):
    """解析完整指令，返回 {tool, text, actions, needs_clarify, missing, clarify_hint, confidence}。"""
    vocab = vocab or load_vocab()
    norm = normalize_text(text)
    clauses = split_clauses(norm)
    actions = [parse_clause(c, vocab) for c in clauses]
    actions = [a for a in actions if a['op'] or a['raw']]
    missing = []
    hints = []
    for a in actions:
        for m in a.get('missing') or []:
            if m not in missing:
                missing.append(m)
        if a.get('needs_clarify'):
            if 'action' in a.get('missing', []):
                hints.append('“%s”未识别出动作，可用：高亮/隐藏/显示/只显示/聚焦/透明度/标记物证/取消标记/复位。' % a['raw'])
            elif 'target' in a.get('missing', []):
                hints.append('“%s”需要指定目标，例如“%s 客厅的冰箱”。' % (a['raw'], a.get('action_word', '高亮')))
            elif 'opacity_value' in a.get('missing', []):
                hints.append('“%s”需要给出透明度数值，例如“把客厅透明度调到30%%”。' % a['raw'])
    needs = bool(missing) or not actions
    if not actions:
        hints.append('未识别到可执行动作，请使用明确指令，例如“高亮厨房的冰箱”。')
    conf = min([a['confidence'] for a in actions]) if actions else 0.0
    return {
        'tool': 'parse_scene_command',
        'text': norm,
        'clauses': clauses,
        'actions': actions,
        'needs_clarify': needs,
        'missing': missing,
        'clarify_hint': ' '.join(hints),
        'confidence': round(conf, 2),
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='中文现场指令解析为 3D 场景动作计划')
    ap.add_argument('--text', required=True, help='自然语言指令')
    ap.add_argument('--vocabulary', default='', help='可选：自定义词表 JSON')
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    res = parse_command(args.text, vocab=load_vocab(args.vocabulary or None))
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
