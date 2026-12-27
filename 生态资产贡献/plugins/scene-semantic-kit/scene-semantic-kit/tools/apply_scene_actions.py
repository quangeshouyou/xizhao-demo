#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
apply_scene_actions —— 在 3D 场景对象 JSON 上执行语义动作并审计（scene-semantic-kit）
================================================================================

输入场景 JSON（rooms/objects/markers/camera/selection）与动作计划（或自然语言指令），
真实修改场景状态：高亮/隐藏/显示/只显示/透明度/聚焦/标记物证/取消标记/清除高亮/复位；
截图/量测/巡游/书签记录为待查看器执行的动作。输出修改后的场景、命中/未命中列表与
逐步审计记录（含时间戳、前后状态）。

CLI：
    python tools/apply_scene_actions.py --scene scene.json --command "把厨房的冰箱高亮" \
        [--evidence-id EV-001] [--label 鞋印] [--note 备注] \
        [--output scene_out.json] [--output-json result.json]
    python tools/apply_scene_actions.py --scene scene.json --actions-json actions.json
"""

from __future__ import annotations

import argparse
import copy
import datetime
import json
import os
import sys

from parse_scene_command import parse_command
from scene_ops import load_vocab, match_objects, scene_object_summary


def _now():
    return datetime.datetime.now(datetime.timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')


def _ensure_scene(scene):
    if not isinstance(scene, dict):
        raise ValueError('场景必须是 JSON 对象')
    scene.setdefault('rooms', [])
    scene.setdefault('objects', [])
    scene.setdefault('markers', [])
    scene.setdefault('camera', {})
    scene.setdefault('selection', None)
    for o in scene['objects']:
        o.setdefault('visible', True)
        o.setdefault('highlighted', False)
        o.setdefault('opacity', 1.0)
        o.setdefault('marker', None)
    return scene


def _next_marker_id(scene):
    used = {m.get('id') for m in scene['markers']}
    i = len(scene['markers']) + 1
    while ('mk_%03d' % i) in used:
        i += 1
    return 'mk_%03d' % i


def _target_label(action):
    parts = []
    if action.get('floor') is not None:
        parts.append('%d楼' % action['floor'])
    if action.get('room_of_object'):
        parts.append(action['room_of_object'])
    parts += list(action.get('target_rooms') or []) if not action.get('room_of_object') else []
    parts += list(action.get('target_objects') or [])
    parts += list(action.get('target_types') or [])
    if (action.get('params') or {}).get('all'):
        parts.append('全部')
    return ' '.join(parts) or '未指定目标'


def apply_action(scene, action, seq, evidence_id='', label='', note=''):
    """执行单个动作，修改 scene（就地），返回审计记录 dict。"""
    op = action.get('op')
    neg = bool(action.get('negated'))
    matched = match_objects(scene, action)
    before = [scene_object_summary(o) for o in matched]
    params = action.get('params') or {}
    entry = {
        'seq': seq,
        'ts': _now(),
        'op': op,
        'negated': neg,
        'raw': action.get('raw'),
        'target': _target_label(action),
        'matched_ids': [o.get('id') for o in matched],
        'unmatched': '',
        'before': before,
        'after': [],
        'note': '',
    }

    if op == 'reset':
        for o in scene['objects']:
            o['visible'] = True
            o['highlighted'] = False
            o['opacity'] = 1.0
        scene['selection'] = None
        scene['camera'] = {}
        entry['after'] = [scene_object_summary(o) for o in scene['objects']]
        entry['note'] = '已恢复全部对象的显示/高亮/透明度（保留物证标记）'
        return entry

    if op == 'clear_highlight':
        targets = matched if (action.get('target_objects') or action.get('target_rooms') or action.get('target_types')) else scene['objects']
        for o in targets:
            o['highlighted'] = False
        entry['matched_ids'] = [o.get('id') for o in targets]
        entry['after'] = [scene_object_summary(o) for o in targets]
        entry['note'] = '已清除高亮'
        return entry

    if op in ('screenshot', 'measure', 'orbit', 'bookmark'):
        entry['note'] = '交由 3D 查看器执行（action_required=%s），不修改场景状态' % op
        entry['action_required'] = op
        return entry

    if op == 'focus':
        if not matched and not action.get('target_rooms') and action.get('floor') is None:
            entry['unmatched'] = '聚焦目标在场景中未找到'
            return entry
        sel = {
            'focus_label': _target_label(action),
            'focus_objects': [o.get('id') for o in matched],
            'focus_rooms': list(action.get('target_rooms') or []),
            'floor': action.get('floor'),
        }
        scene['selection'] = sel
        scene['camera'] = {'focus': sel['focus_label'], 'targets': [o.get('id') for o in matched],
                           'floor': action.get('floor')}
        entry['after'] = [scene_object_summary(o) for o in matched]
        entry['note'] = '已聚焦：' + sel['focus_label']
        return entry

    if op == 'mark' or (op == 'unmark' and not neg):
        if op == 'mark' and not neg:
            if not matched and action.get('target_rooms'):
                # 区域标记（房间本身没有对象时）
                for rname in action['target_rooms']:
                    room = next((r for r in scene['rooms'] if r.get('name') == rname), None)
                    mid = _next_marker_id(scene)
                    mk = {
                        'id': mid,
                        'label': label or params.get('label') or '物证',
                        'evidence_id': evidence_id,
                        'note': note,
                        'target_type': 'room',
                        'target_id': (room or {}).get('id') or rname,
                        'target_name': rname,
                        'created_at': entry['ts'],
                    }
                    scene['markers'].append(mk)
                    entry['note'] += '已标记区域 %s 为物证(%s)；' % (rname, mid)
                    entry['matched_ids'].append(mk['target_id'])
                return entry
            if not matched:
                entry['unmatched'] = '标记目标在场景中未找到'
                return entry
            for o in matched:
                mid = _next_marker_id(scene)
                mk = {
                    'id': mid,
                    'label': label or params.get('label') or '物证',
                    'evidence_id': evidence_id,
                    'note': note,
                    'target_type': 'object',
                    'target_id': o.get('id'),
                    'target_name': o.get('name'),
                    'room': o.get('room'),
                    'created_at': entry['ts'],
                }
                scene['markers'].append(mk)
                o['marker'] = mid
            entry['after'] = [scene_object_summary(o) for o in matched]
            entry['note'] = '已标记 %d 个对象为物证' % len(matched)
            return entry
        # unmark
        if not matched and not action.get('target_rooms') and not params.get('all'):
            entry['unmatched'] = '取消标记目标在场景中未找到'
            return entry
        removed = []
        if params.get('all') or (not matched and not action.get('target_rooms')):
            removed = [m.get('id') for m in scene['markers']]
            for o in scene['objects']:
                o['marker'] = None
            scene['markers'] = []
        else:
            mids = {o.get('marker') for o in matched if o.get('marker')}
            tnames = set(action.get('target_rooms') or []) | set(action.get('target_objects') or [])
            keep = []
            for m in scene['markers']:
                hit = (m.get('id') in mids) or (m.get('target_type') == 'room' and m.get('target_name') in tnames) \
                    or (m.get('target_name') in tnames)
                if hit:
                    removed.append(m.get('id'))
                else:
                    keep.append(m)
            scene['markers'] = keep
            for o in matched:
                o['marker'] = None
        entry['after'] = [scene_object_summary(o) for o in matched]
        entry['note'] = '已取消 %d 个物证标记' % len(removed)
        entry['removed_markers'] = removed
        return entry

    # 以下动作都需要对象匹配
    if not matched:
        entry['unmatched'] = '目标在场景中未找到'
        return entry

    if op == 'highlight':
        val = not neg
        for o in matched:
            o['highlighted'] = val
        entry['note'] = '已%s %d 个对象' % ('取消高亮' if neg else '高亮', len(matched))
    elif op == 'hide':
        val = neg  # 否定隐藏 = 显示
        for o in matched:
            o['visible'] = val
        entry['note'] = '已%s %d 个对象' % ('显示' if neg else '隐藏', len(matched))
    elif op == 'show':
        val = not neg
        for o in matched:
            o['visible'] = val
        entry['note'] = '已%s %d 个对象' % ('显示' if val else '隐藏', len(matched))
    elif op == 'solo':
        ids = {o.get('id') for o in matched}
        for o in scene['objects']:
            o['visible'] = (o.get('id') in ids) if not neg else True
        entry['after'] = [scene_object_summary(o) for o in matched]
        entry['note'] = '已只显示 %d 个对象' % len(matched)
        return entry
    elif op == 'opacity':
        v = 1.0 if neg else float(params.get('opacity', 1.0))
        v = max(0.0, min(1.0, v))
        for o in matched:
            o['opacity'] = v
        entry['note'] = '已设置 %d 个对象透明度为 %.2f' % (len(matched), v)
    else:
        entry['unmatched'] = '未知动作: %s' % op

    entry['after'] = [scene_object_summary(o) for o in matched]
    return entry


def apply_scene(scene, actions, evidence_id='', label='', note='', clarify_hint=''):
    sc = _ensure_scene(copy.deepcopy(scene))
    audit = []
    for i, a in enumerate(actions, 1):
        if a.get('op'):
            audit.append(apply_action(sc, a, i, evidence_id=evidence_id, label=label, note=note))
    return {
        'tool': 'apply_scene_actions',
        'action_count': len(audit),
        'audit': audit,
        'scene': sc,
        'clarify_hint': clarify_hint or '',
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='执行 3D 场景语义动作并审计')
    ap.add_argument('--scene', default='', help='场景 JSON 文件路径')
    ap.add_argument('--scene-json', default='', help='直接传入场景 JSON 字符串')
    ap.add_argument('--command', default='', help='自然语言指令（与 --actions-json 二选一）')
    ap.add_argument('--actions-json', default='', help='动作计划 JSON 文件路径或 JSON 字符串')
    ap.add_argument('--evidence-id', default='')
    ap.add_argument('--label', default='')
    ap.add_argument('--note', default='')
    ap.add_argument('--vocabulary', default='')
    ap.add_argument('--output', default='', help='修改后的场景写入路径')
    ap.add_argument('--output-json', default='', help='完整结果写入路径')
    args = ap.parse_args(argv)

    if args.scene_json:
        scene = json.loads(args.scene_json)
    elif args.scene:
        with open(args.scene, encoding='utf-8') as f:
            scene = json.load(f)
    else:
        raise SystemExit('需要 --scene 或 --scene-json')

    if args.actions_json:
        raw = args.actions_json
        if os.path.isfile(raw):
            with open(raw, encoding='utf-8') as f:
                obj = json.load(f)
        else:
            obj = json.loads(raw)
        actions = obj.get('actions') if isinstance(obj, dict) else obj
        hint = obj.get('clarify_hint', '') if isinstance(obj, dict) else ''
    elif args.command:
        parsed = parse_command(args.command, vocab=load_vocab(args.vocabulary or None))
        actions = parsed['actions']
        hint = parsed.get('clarify_hint', '')
    else:
        raise SystemExit('需要 --command 或 --actions-json')

    res = apply_scene(scene, actions, evidence_id=args.evidence_id,
                      label=args.label, note=args.note, clarify_hint=hint)
    if args.output:
        with open(args.output, 'w', encoding='utf-8') as f:
            json.dump(res['scene'], f, ensure_ascii=False, indent=2)
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
