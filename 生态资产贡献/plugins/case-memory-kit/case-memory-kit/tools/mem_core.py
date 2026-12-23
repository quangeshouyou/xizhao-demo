#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
mem_core —— 案件记忆检索公共库（case-memory-kit）
================================================

分词（中文单字+二元组、英文/数字词）、同义词表、BM25F 打分、时间衰减、
MMR 多样性去重、字符二元组相似度。纯 Python 标准库。
"""

from __future__ import annotations

import datetime
import math
import re

DEFAULT_SYNONYMS = {
    '被盗': ['失窃', '盗窃'],
    '盗窃': ['失窃', '被盗'],
    '嫌疑人': ['犯罪嫌疑人', '嫌犯'],
    '监控': ['视频监控', '摄像头', '探头'],
    '物证': ['证据', '检材'],
    '笔录': ['询问笔录', '讯问笔录'],
    '手机': ['移动电话'],
    '车辆': ['汽车', '轿车'],
    '凶器': ['刀具', '刀'],
    '指纹': ['手印'],
    '鞋印': ['足迹'],
    '转账': ['汇款', '打款'],
}

FIELD_WEIGHTS = {'title': 3.0, 'entities': 2.0, 'tags': 2.0, 'content': 1.0}
K1 = 1.5
B = 0.75

RE_EN = re.compile(r'[a-z0-9_]+')
RE_ZH = re.compile(r'[一-鿿]+')


def tokenize(text):
    """中文单字 + 二元组，英文/数字按词（长度>=2 或纯数字）。"""
    s = (text or '').lower()
    tokens = []
    for m in RE_EN.finditer(s):
        w = m.group(0)
        if len(w) >= 2 or w.isdigit():
            tokens.append(w)
    for m in RE_ZH.finditer(s):
        seg = m.group(0)
        for ch in seg:
            tokens.append(ch)
        for i in range(len(seg) - 1):
            tokens.append(seg[i:i + 2])
    return tokens


def term_freq(tokens):
    tf = {}
    for t in tokens:
        tf[t] = tf.get(t, 0) + 1
    return tf


def parse_time(s):
    """解析 ISO 日期/时间，返回 datetime（naive UTC）或 None。"""
    if not s:
        return None
    s = str(s).strip().replace('/', '-')
    for fmt in ('%Y-%m-%dT%H:%M:%S', '%Y-%m-%d %H:%M:%S', '%Y-%m-%d', '%Y-%m', '%Y'):
        try:
            return datetime.datetime.strptime(s[:len(datetime.datetime.now().strftime(fmt))], fmt)
        except ValueError:
            continue
    try:
        return datetime.datetime.fromisoformat(s)
    except Exception:
        return None


def recency_decay(doc_time, now, half_life_days):
    if not half_life_days or half_life_days <= 0:
        return 1.0
    dt = parse_time(doc_time)
    if not dt or not now:
        return 1.0
    days = (now - dt).total_seconds() / 86400.0
    if days <= 0:
        return 1.0
    return 0.5 ** (days / float(half_life_days))


def bigrams(text):
    s = re.sub(r'\s+', '', (text or '').lower())
    if len(s) <= 1:
        return {s} if s else set()
    return {s[i:i + 2] for i in range(len(s) - 1)}


def jaccard(a_set, b_set):
    if not a_set or not b_set:
        return 0.0
    inter = len(a_set & b_set)
    union = len(a_set | b_set)
    return inter / float(union) if union else 0.0


def bm25f_score(query_terms, doc, idf, avg_len, synonyms):
    """计算文档的 BM25F 分数（各字段独立 BM25 后按字段权重求和）。

    query_terms: [(term, q_weight)]；idf: token -> idf；avg_len: field -> avg_len。
    返回 (score, matched_terms)。
    """
    score = 0.0
    matched = []
    for term, qw in query_terms:
        best_hit = False
        for field, fw in FIELD_WEIGHTS.items():
            tf = (doc.get('tf') or {}).get(field, {}).get(term, 0)
            if not tf:
                continue
            dl = (doc.get('lengths') or {}).get(field, 0)
            al = avg_len.get(field) or 1.0
            denom = tf + K1 * (1.0 - B + B * dl / al)
            score += qw * fw * idf.get(term, 0.0) * (tf * (K1 + 1.0)) / denom
            best_hit = True
        if best_hit:
            matched.append(term)
    return score, matched


def entity_bonus(query, doc_entities):
    """查询中直接出现文档实体（长度>=2）时给予精确加权。"""
    if not doc_entities:
        return 0.0, []
    q = (query or '').lower()
    hits = []
    for e in doc_entities:
        es = str(e).strip().lower()
        if len(es) >= 2 and es in q:
            hits.append(str(e))
    if not hits:
        return 0.0, []
    return 0.5 * min(1.0, 0.4 + 0.2 * len(hits)), hits


def mmr_select(candidates, top_k, lam=0.75):
    """Maximal Marginal Relevance 选择：候选含 id/score/sim_text。"""
    if top_k <= 0:
        return []
    pool = list(candidates)
    selected = []
    while pool and len(selected) < top_k:
        best_idx, best_val = None, None
        for i, c in enumerate(pool):
            if not selected:
                val = c['score']
            else:
                max_sim = max(jaccard(c['sim_text'], s['sim_text']) for s in selected)
                val = lam * c['score'] - (1.0 - lam) * max_sim
            if best_val is None or val > best_val:
                best_val, best_idx = val, i
        selected.append(pool.pop(best_idx))
    return selected
