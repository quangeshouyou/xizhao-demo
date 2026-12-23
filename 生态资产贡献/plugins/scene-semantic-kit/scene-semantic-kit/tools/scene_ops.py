#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
scene_ops —— 3D 场景语义词表、目标匹配与公共操作（scene-semantic-kit）
=====================================================================

纯 Python 标准库：中文词表、数字解析、实体/房间/类型/楼层抽取、对象匹配。
"""

from __future__ import annotations

import copy
import json
import re

DEFAULT_VOCAB = {
    'rooms': ['主卧', '次卧', '卧室', '客厅', '厨房', '卫生间', '浴室', '书房', '阳台', '走廊',
              '玄关', '餐厅', '车库', '仓库', '办公室', '会议室', '楼梯间', '楼梯', '储物间',
              '儿童房', '老人房', '洗衣房', '门厅', '过道', '大厅', '房间'],
    'objects': ['沙发', '床', '餐桌', '桌子', '椅子', '茶几', '衣柜', '柜子', '橱柜', '书架',
                '书桌', '电视柜', '电视', '冰箱', '洗衣机', '空调', '热水器', '吊灯', '灯具',
                '窗户', '窗', '门', '墙', '墙面', '地板', '地面', '天花板', '吊顶', '马桶',
                '洗手台', '镜子', '地毯', '窗帘', '物证', '锚点'],
    'types': ['家具', '家电', '门窗', '墙体', '软装', '地面', '天花板'],
}

_FLOOR_CN = {'一': 1, '二': 2, '两': 2, '三': 3, '四': 4, '五': 5, '六': 6, '七': 7, '八': 8, '九': 9, '十': 10}
_CN_NUM = {'零': 0, '一': 1, '二': 2, '两': 2, '三': 3, '四': 4, '五': 5, '六': 6, '七': 7, '八': 8, '九': 9, '十': 10}


def load_vocab(path=None):
    v = copy.deepcopy(DEFAULT_VOCAB)
    if path:
        with open(path, encoding='utf-8') as f:
            ext = json.load(f)
        for k in ('rooms', 'objects', 'types'):
            if k in ext and isinstance(ext[k], list):
                v[k] = list(dict.fromkeys(v[k] + ext[k]))
    return v


def cn_to_int(s):
    """解析 0-999 的中文数字或阿拉伯数字。"""
    s = s.strip()
    if s.isdigit():
        return int(s)
    if not s:
        return None
    if s == '十':
        return 10
    total, cur = 0, 0
    for ch in s:
        if ch in _CN_NUM:
            cur = _CN_NUM[ch]
        elif ch == '百':
            total += (cur or 1) * 100
            cur = 0
        elif ch == '十':
            total += (cur or 1) * 10
            cur = 0
        else:
            return None
    return total + cur


def normalize_text(text):
    t = (text or '').strip()
    t = t.replace('，', ',').replace('：', ':').replace('　', ' ')
    t = re.sub(r'\s+', ' ', t)
    return t


def split_clauses(text):
    """按顺序连接词拆分多动作子句（“再/然后/接着/随后/并且/同时/分号”）。"""
    t = re.sub(r'再(?=(?:把|将|高亮|隐藏|显示|标记|聚焦|只|去|截图|复位|恢复))', '###', text)
    parts = re.split(r'(?:###|然后|接着|随后|并且|同时|;|；)', t)
    out = [p.strip(' ,，。###') for p in parts if p and p.strip(' ,，。###')]
    return out or [text]


def extract_targets(text, vocab):
    """从子句中抽取房间/对象/类型/楼层/裸坐标（按最长词优先、不重叠）。

    返回 dict: rooms, objects, types, floor, room_of_object（是否出现“X的Y”结构）
    """
    hits = []
    for kind in ('rooms', 'objects', 'types'):
        for w in sorted(set(vocab.get(kind) or []), key=len, reverse=True):
            if not w:
                continue
            start = 0
            while True:
                i = text.find(w, start)
                if i < 0:
                    break
                hits.append((i, len(w), kind, w))
                start = i + len(w)
    # 最长优先，不重叠
    hits.sort(key=lambda x: (-x[1], x[0]))
    used = [False] * len(text)
    chosen = []
    for i, ln, kind, w in hits:
        if any(used[i:i + ln]):
            continue
        for k in range(i, i + ln):
            used[k] = True
        chosen.append((i, ln, kind, w))
    chosen.sort()

    rooms, objects, types = [], [], []
    room_of_object = None
    prev = None
    for i, ln, kind, w in chosen:
        if kind == 'rooms' and w not in rooms:
            rooms.append(w)
        elif kind == 'objects' and w not in objects:
            objects.append(w)
        elif kind == 'types' and w not in types:
            types.append(w)
        if prev and prev[2] == 'rooms' and kind == 'objects':
            gap = text[prev[0] + prev[1]:i]
            if gap in ('的', '里的', '中的', '上', '里', ''):
                room_of_object = prev[3]
        prev = (i, ln, kind, w)

    floor = None
    m = re.search(r'(\d+|[一二两三四五六七八九十]+)\s*[楼层]', text)
    if m:
        floor = cn_to_int(m.group(1))
    # 常见双字楼层词
    if floor is None:
        fm = re.search(r'([一二三四五六七八九十])层|([一二三四五六七八九十])楼', text)
        if fm:
            floor = _CN_NUM.get(fm.group(1) or fm.group(2))

    return {
        'rooms': rooms,
        'objects': objects,
        'types': types,
        'floor': floor,
        'room_of_object': room_of_object,
    }


def has_any_target(tg):
    return bool(tg['rooms'] or tg['objects'] or tg['types'] or tg['floor'] is not None)


def match_objects(scene, action):
    """根据动作目标匹配场景对象（多条件 AND；楼层可从所属房间继承）。"""
    objs = scene.get('objects') or []
    rooms = scene.get('rooms') or []
    room_name = {r.get('id'): r.get('name') for r in rooms}
    room_floor = {r.get('name'): r.get('floor') for r in rooms}
    room_names = set(action.get('target_rooms') or [])
    obj_names = set(action.get('target_objects') or [])
    types = set(action.get('target_types') or [])
    floor = action.get('floor')
    room_of_obj = action.get('room_of_object')
    target_all = bool((action.get('params') or {}).get('all'))

    if target_all and not (room_names or obj_names or types or floor is not None or room_of_obj):
        return list(objs)

    res = []
    for o in objs:
        oroom = o.get('room') or room_name.get(o.get('room_id'))
        ofloor = o.get('floor') if o.get('floor') is not None else room_floor.get(oroom)
        conds = []
        if room_of_obj:
            conds.append(oroom == room_of_obj)
            if obj_names:
                conds.append(o.get('name') in obj_names or o.get('type') in obj_names)
            if types:
                conds.append(o.get('type') in types)
        else:
            if room_names:
                conds.append(oroom in room_names)
            if obj_names:
                conds.append(o.get('name') in obj_names)
            if types:
                conds.append(o.get('type') in types)
        if floor is not None:
            conds.append(ofloor == floor)
        if conds and all(conds):
            res.append(o)
    seen, out = set(), []
    for o in res:
        oid = o.get('id') or id(o)
        if oid not in seen:
            seen.add(oid)
            out.append(o)
    return out


def resolve_object_filter(scene, action):
    """返回 (匹配对象列表, 未命中说明)。"""
    matched = match_objects(scene, action)
    return matched, ('' if matched else '在场景中未找到匹配的对象')


def scene_object_summary(o):
    return {
        'id': o.get('id'),
        'name': o.get('name'),
        'room': o.get('room'),
        'visible': bool(o.get('visible', True)),
        'highlighted': bool(o.get('highlighted', False)),
        'opacity': round(float(o.get('opacity', 1.0)), 4),
        'marker': o.get('marker'),
    }
