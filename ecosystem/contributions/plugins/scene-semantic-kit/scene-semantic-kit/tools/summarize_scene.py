#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
summarize_scene —— 3D 场景状态汇总（scene-semantic-kit）
=======================================================

输出场景统计（房间/对象/可见/隐藏/高亮/半透明/物证标记/聚焦选区）、按房间分布与中文摘要。

CLI：
    python tools/summarize_scene.py --scene scene.json [--output-json out.json]
"""

from __future__ import annotations

import argparse
import json
import sys

from scene_ops import scene_object_summary


def summarize_scene(scene):
    rooms = scene.get('rooms') or []
    objs = scene.get('objects') or []
    markers = scene.get('markers') or []
    visible = [o for o in objs if o.get('visible', True)]
    hidden = [o for o in objs if not o.get('visible', True)]
    highlighted = [o for o in objs if o.get('highlighted')]
    translucent = [o for o in objs if float(o.get('opacity', 1.0)) < 0.999]
    by_room = {}
    for o in objs:
        rn = o.get('room') or '未分区'
        by_room.setdefault(rn, {'objects': 0, 'visible': 0})
        by_room[rn]['objects'] += 1
        if o.get('visible', True):
            by_room[rn]['visible'] += 1
    by_type = {}
    for o in objs:
        t = o.get('type') or 'unknown'
        by_type[t] = by_type.get(t, 0) + 1
    sel = scene.get('selection')
    cam = scene.get('camera')
    text = (
        '场景“%s”：%d 个房间、%d 个对象（可见 %d、隐藏 %d、高亮 %d、半透明 %d），物证标记 %d 个。'
        % (scene.get('name') or '未命名场景', len(rooms), len(objs), len(visible), len(hidden),
           len(highlighted), len(translucent), len(markers))
    )
    if sel:
        text += ' 当前聚焦：%s。' % (sel.get('focus_label') if isinstance(sel, dict) else str(sel))
    if markers:
        text += ' 物证标记：' + '、'.join(
            '%s(%s)' % (m.get('label') or '物证', m.get('target_name') or m.get('target_id') or '')
            for m in markers[:8]) + ('…' if len(markers) > 8 else '') + '。'
    return {
        'tool': 'summarize_scene',
        'scene_name': scene.get('name') or '',
        'rooms': len(rooms),
        'objects': len(objs),
        'visible': len(visible),
        'hidden': len(hidden),
        'highlighted': len(highlighted),
        'translucent': len(translucent),
        'markers': len(markers),
        'by_room': by_room,
        'by_type': by_type,
        'highlighted_objects': [scene_object_summary(o) for o in highlighted],
        'hidden_objects': [scene_object_summary(o) for o in hidden],
        'marker_list': markers,
        'selection': sel,
        'camera': cam,
        'summary_text': text,
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='汇总 3D 场景状态')
    ap.add_argument('--scene', default='')
    ap.add_argument('--scene-json', default='')
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    if args.scene_json:
        scene = json.loads(args.scene_json)
    elif args.scene:
        with open(args.scene, encoding='utf-8') as f:
            scene = json.load(f)
    else:
        raise SystemExit('需要 --scene 或 --scene-json')
    res = summarize_scene(scene)
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
