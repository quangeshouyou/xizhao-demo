#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
evidence_health —— 案卷健康度评估（case-insight-kit）
===================================================

按四个维度（百分制）评估案卷 JSON：
- 证据完整性（40）：每项证据的哈希、来源、提取时间、保管记录
- 证据链连续性（20）：保管记录非空且时间非递减
- 文书规范（20）：编号、日期、签章
- 期限合规（20）：期限是否已办结或未过期

输出分数、等级、维度分、问题清单（严重度/对象/说明/建议）与中文摘要。

CLI：
    python tools/evidence_health.py --case-json case.json [--output-json out.json]
"""

from __future__ import annotations

import argparse
import datetime
import json
import os
import sys


def _parse_date(s):
    if not s:
        return None
    s = str(s).strip().replace('/', '-')
    for fmt in ('%Y-%m-%dT%H:%M:%S', '%Y-%m-%d %H:%M:%S', '%Y-%m-%d'):
        try:
            return datetime.datetime.strptime(s[:len(fmt) + 2 if fmt == '%Y-%m-%d' else 19], fmt)
        except ValueError:
            pass
    try:
        return datetime.datetime.fromisoformat(s)
    except Exception:
        return None


def _custody_ok(custody):
    if not custody:
        return False, '无保管记录'
    prev = None
    times = []
    for c in custody:
        t = (c or {}).get('time') if isinstance(c, dict) else None
        dt = _parse_date(t)
        times.append(dt)
        if dt is not None:
            if prev is not None and dt < prev:
                return False, '保管时间倒序'
            prev = dt
    return True, ''


def assess(case, as_of=None):
    if not isinstance(case, dict):
        raise ValueError('案卷必须是 JSON 对象')
    as_of = as_of or datetime.datetime.now()
    evidence = case.get('evidence') or []
    documents = case.get('documents') or []
    deadlines = case.get('deadlines') or []
    issues = []

    # 1) 证据完整性 40
    ev_scores = []
    for e in evidence:
        eid = e.get('id') or e.get('name') or '未命名证据'
        checks = {
            'hash': bool(e.get('hash')),
            'source': bool(e.get('source')),
            'collected_at': bool(e.get('collected_at')),
            'custody': bool(e.get('custody')),
        }
        ev_scores.append(sum(1 for v in checks.values() if v) / 4.0)
        if not checks['hash']:
            issues.append({'severity': 'high', 'dimension': 'evidence_integrity', 'target': eid,
                           'message': '证据缺少哈希值，无法固定同一性', 'suggestion': '补算 SHA-256 并写入证据记录'})
        if not checks['source']:
            issues.append({'severity': 'medium', 'dimension': 'evidence_integrity', 'target': eid,
                           'message': '证据缺少来源/提取位置','suggestion': '补充来源与提取人信息'})
        if not checks['collected_at']:
            issues.append({'severity': 'medium', 'dimension': 'evidence_integrity', 'target': eid,
                           'message': '证据缺少提取时间', 'suggestion': '补充提取时间'})
        if not checks['custody']:
            issues.append({'severity': 'high', 'dimension': 'evidence_integrity', 'target': eid,
                           'message': '证据缺少保管/流转记录', 'suggestion': '建立物证保管链记录'})
    if not evidence:
        integrity_ratio = 0.0
        issues.append({'severity': 'high', 'dimension': 'evidence_integrity', 'target': '案卷',
                       'message': '未录入任何证据', 'suggestion': '录入证据并填写哈希/来源/时间/保管记录'})
    else:
        integrity_ratio = sum(ev_scores) / len(ev_scores)

    # 2) 证据链连续性 20
    chain_ok = 0
    for e in evidence:
        ok, why = _custody_ok(e.get('custody'))
        if ok:
            chain_ok += 1
        else:
            issues.append({'severity': 'high', 'dimension': 'chain_continuity',
                           'target': e.get('id') or e.get('name') or '未命名证据',
                           'message': '保管链' + why, 'suggestion': '补充或修正保管链时间顺序'})
    chain_ratio = (chain_ok / float(len(evidence))) if evidence else 0.0
    if not evidence:
        issues.append({'severity': 'medium', 'dimension': 'chain_continuity', 'target': '案卷',
                       'message': '无证据可校验保管链', 'suggestion': '录入证据保管链'})

    # 3) 文书规范 20
    if documents:
        doc_ok = 0
        for d in documents:
            did = d.get('id') or d.get('name') or '未命名文书'
            score = 0
            if d.get('number'):
                score += 1
            else:
                issues.append({'severity': 'medium', 'dimension': 'document', 'target': did,
                               'message': '文书缺少编号', 'suggestion': '补编文书编号'})
            if d.get('date'):
                score += 1
            else:
                issues.append({'severity': 'medium', 'dimension': 'document', 'target': did,
                               'message': '文书缺少日期', 'suggestion': '补填文书日期'})
            if d.get('signed'):
                score += 1
            else:
                issues.append({'severity': 'medium', 'dimension': 'document', 'target': did,
                               'message': '文书缺少签章/签名', 'suggestion': '补齐签章'})
            doc_ok += score / 3.0
        doc_ratio = doc_ok / len(documents)
    else:
        doc_ratio = 1.0
        issues.append({'severity': 'low', 'dimension': 'document', 'target': '案卷',
                       'message': '未提供文书数据，按满分计', 'suggestion': '如需评估文书规范请补充 documents'})

    # 4) 期限合规 20
    if deadlines:
        ok_dead = 0
        for dl in deadlines:
            did = dl.get('id') or dl.get('name') or '未命名期限'
            if dl.get('done'):
                ok_dead += 1
                continue
            due = _parse_date(dl.get('due'))
            if due is None:
                issues.append({'severity': 'medium', 'dimension': 'deadline', 'target': did,
                               'message': '期限缺少可解析的截止时间', 'suggestion': '填写截止时间或标注已办结'})
                continue
            if due < as_of:
                issues.append({'severity': 'high', 'dimension': 'deadline', 'target': did,
                               'message': '期限已逾期（截止 %s）' % dl.get('due'),
                               'suggestion': '立即核查是否已办理延期/办结手续'})
            else:
                ok_dead += 1
        dead_ratio = ok_dead / float(len(deadlines))
    else:
        dead_ratio = 1.0
        issues.append({'severity': 'low', 'dimension': 'deadline', 'target': '案卷',
                       'message': '未提供期限数据，按满分计', 'suggestion': '如需评估期限合规请补充 deadlines'})

    dims = {
        'evidence_integrity': round(integrity_ratio * 40.0, 1),
        'chain_continuity': round(chain_ratio * 20.0, 1),
        'document': round(doc_ratio * 20.0, 1),
        'deadline': round(dead_ratio * 20.0, 1),
    }
    total = round(sum(dims.values()), 1)
    if total >= 85:
        level = '优'
    elif total >= 70:
        level = '良'
    elif total >= 55:
        level = '一般'
    else:
        level = '风险'
    summary = (
        '案卷%s健康度 %.1f 分（%s）：证据完整性 %.1f/40、证据链连续性 %.1f/20、文书规范 %.1f/20、期限合规 %.1f/20；'
        '共 %d 项问题（高 %d、中 %d、低 %d）。'
        % (case.get('case_no') or case.get('case_id') or '', total, level,
           dims['evidence_integrity'], dims['chain_continuity'], dims['document'], dims['deadline'],
           len(issues),
           sum(1 for i in issues if i['severity'] == 'high'),
           sum(1 for i in issues if i['severity'] == 'medium'),
           sum(1 for i in issues if i['severity'] == 'low'))
    )
    return {
        'tool': 'evidence_health',
        'case_id': case.get('case_id') or case.get('case_no') or '',
        'score': total,
        'level': level,
        'dimension_scores': dims,
        'counts': {'evidence': len(evidence), 'documents': len(documents), 'deadlines': len(deadlines)},
        'issues': issues,
        'issue_count': len(issues),
        'summary': summary,
        'disclaimer': '健康度仅作办案辅助与自查提示，不构成法律意见或证据效力认定，需人工复核。',
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description='案卷健康度评估')
    ap.add_argument('--case-json', required=True, help='案卷 JSON 文件路径或 JSON 字符串')
    ap.add_argument('--as-of', default='', help='可选：评估基准时间（ISO，默认当前时间）')
    ap.add_argument('--output-json', default='')
    args = ap.parse_args(argv)
    raw = args.case_json
    if os.path.isfile(raw):
        with open(raw, encoding='utf-8') as f:
            case = json.load(f)
    else:
        case = json.loads(raw)
    as_of = _parse_date(args.as_of) if args.as_of else None
    res = assess(case, as_of=as_of)
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if args.output_json:
        with open(args.output_json, 'w', encoding='utf-8') as f:
            f.write(txt + '\n')
    print(txt)
    return 0


if __name__ == '__main__':
    sys.exit(main())
