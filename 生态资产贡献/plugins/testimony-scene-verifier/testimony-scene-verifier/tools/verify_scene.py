#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
verify_scene —— 言景核验：证言 × 3D 现场物理一致性引擎（testimony-scene-verifier）
================================================================================
把证人陈述解析成空间断言（可见性/位置/距离），用 3D 场景 AABB 几何做视线遮挡、
距离与位置推理，并输出中文说明、置信度、补证建议与多证言互核（cross_exam）。

纯 Python 标准库、可离线运行（Python 3.9+）。

坐标约定：场景对象/房间使用米制 AABB（min/max=[x,y,z]）；锚点 anchors 为 [0,1]
归一化坐标，按 dims 缩放为米（如给出 pos 则视为米制直接使用）。

CLI：
    python tools/verify_scene.py --request req.json [--output-json out.json]
    python tools/verify_scene.py --scene scene.json --testimony "我站在门口，看到……"
"""

from __future__ import annotations

import argparse
import json
import math
import os
import re
import sys

# ---------------------------------------------------------------------------
# 基础常量与向量工具
# ---------------------------------------------------------------------------
DEFAULT_DIMS = {"x": 1.0, "y": 1.0, "z": 1.0}
SEVERITY = {"contradicted": 3, "questionable": 2, "unverifiable": 1, "consistent": 0}
STATUS_CN = {
    "consistent": "与现场几何一致",
    "questionable": "存疑",
    "contradicted": "与现场几何矛盾",
    "unverifiable": "无法核验",
}
ANCHOR_SIDE = 0.15          # 锚点小 AABB 边长（米）
LOCATION_MARGIN = 0.6       # 位置断言：place AABB 外扩容差（米）
LOCATION_FAR = 1.5          # 位置断言：中心距超过该值判矛盾（米）
NEG_FAR_LIMIT = 15.0        # 否定可见断言：实际距离超过该值降为存疑（米）
NON_BLOCKER_TYPES = {"floor", "ground", "room", "ceiling"}  # 不作为遮挡物的类型


def _fl(v, d=0.0):
    try:
        x = float(v)
        if math.isnan(x) or math.isinf(x):
            return d
        return x
    except Exception:
        return d


def _v3(v, d=0.0):
    """把 dict({x,y,z}) / list([x,y,z]) 统一为三元 float 列表。"""
    if isinstance(v, dict):
        return [_fl(v.get("x", d), d), _fl(v.get("y", d), d), _fl(v.get("z", d), d)]
    if isinstance(v, (list, tuple)) and len(v) >= 3:
        return [_fl(v[0], d), _fl(v[1], d), _fl(v[2], d)]
    return [d, d, d]


def _box(lo, hi):
    """构造规范化 AABB (min, max)，保证 min <= max。"""
    a = _v3(lo)
    b = _v3(hi)
    return ([min(a[i], b[i]) for i in range(3)], [max(a[i], b[i]) for i in range(3)])


def _center(b):
    return [(b[0][i] + b[1][i]) / 2.0 for i in range(3)]


def _size(b):
    return [b[1][i] - b[0][i] for i in range(3)]


def _dist(a, b):
    return math.sqrt(sum((a[i] - b[i]) ** 2 for i in range(3)))


def _dist_to_box(pt, b):
    """点到 AABB 的最短距离（点在盒内为 0）。"""
    s = 0.0
    for i in range(3):
        if pt[i] < b[0][i]:
            s += (b[0][i] - pt[i]) ** 2
        elif pt[i] > b[1][i]:
            s += (pt[i] - b[1][i]) ** 2
    return math.sqrt(s)


def _inside(pt, b, eps=1e-6):
    return all(b[0][i] - eps <= pt[i] <= b[1][i] + eps for i in range(3))


def _round_pt(p, nd=3):
    if p is None:
        return None
    return [round(float(x), nd) for x in p]


# ---------------------------------------------------------------------------
# 场景规范化（对象/锚点/房间 → 统一米制实体表）
# ---------------------------------------------------------------------------
def normalize_scene(scene):
    """规范化场景：返回含 dims/objects/anchors/rooms/entities 的内部结构。"""
    scene = scene if isinstance(scene, dict) else {}
    dims_in = scene.get("dims") if isinstance(scene.get("dims"), dict) else {}
    dims = {k: (_fl(dims_in.get(k), 1.0) or 1.0) for k in ("x", "y", "z")}
    objects, anchors, rooms, entities = [], [], [], []

    for i, o in enumerate(scene.get("objects") or []):
        if not isinstance(o, dict):
            continue
        oid = str(o.get("id") or ("obj_%d" % (i + 1)))
        name = str(o.get("name") or oid)
        typ = str(o.get("type") or "object")
        lo, hi = _box(o.get("min"), o.get("max"))
        aabb = (lo, hi)
        rec = {"id": oid, "name": name, "type": typ, "aabb": aabb,
               "center": _center(aabb), "size": _size(aabb)}
        objects.append(rec)
        entities.append({"id": oid, "name": name, "kind": "object", "type": typ,
                         "aabb": aabb, "center": rec["center"]})

    for i, a in enumerate(scene.get("anchors") or []):
        if not isinstance(a, dict):
            continue
        aid = str(a.get("id") or ("anchor_%d" % (i + 1)))
        label = str(a.get("label") or a.get("name") or aid)
        kind = str(a.get("kind") or "anchor")
        if isinstance(a.get("pos"), (list, tuple)) and len(a["pos"]) >= 3:
            pos = _v3(a.get("pos"))  # 显式米制
        else:
            # [0,1] 归一化坐标 → 按 dims 缩放为米
            pos = [_fl(a.get("x"), 0.0) * dims["x"],
                   _fl(a.get("y"), 0.0) * dims["y"],
                   _fl(a.get("z"), 0.0) * dims["z"]]
        half = ANCHOR_SIDE / 2.0
        lo = [pos[i] - half for i in range(3)]
        hi = [pos[i] + half for i in range(3)]
        rec = {"id": aid, "label": label, "kind": kind, "pos": pos, "aabb": (lo, hi)}
        anchors.append(rec)
        entities.append({"id": aid, "name": label, "kind": "anchor", "type": kind,
                         "aabb": (lo, hi), "center": list(pos)})

    for i, r in enumerate(scene.get("rooms") or []):
        if not isinstance(r, dict):
            continue
        name = str(r.get("name") or r.get("id") or ("room_%d" % (i + 1)))
        lo, hi = _box(r.get("min"), r.get("max"))
        rec = {"id": str(r.get("id") or name), "name": name, "aabb": (lo, hi),
               "center": _center((lo, hi)), "size": _size((lo, hi))}
        rooms.append(rec)
        entities.append({"id": rec["id"], "name": name, "kind": "room", "type": "room",
                         "aabb": rec["aabb"], "center": rec["center"]})

    return {
        "name": str(scene.get("name") or "案件现场"),
        "dims": dims,
        "objects": objects,
        "anchors": anchors,
        "rooms": rooms,
        "entities": entities,
    }


# ---------------------------------------------------------------------------
# 中文地点/对象名称匹配（含后缀剥离与简单别名）
# ---------------------------------------------------------------------------
_PLACE_SUFFIXES = [
    "旁边", "附近", "边上", "里面", "外面", "上面", "下面", "中间", "前边", "后边",
    "这里", "那里", "一旁", "一侧", "那儿", "这儿", "旁", "边", "里", "中", "上", "下",
    "内", "外", "处", "前", "后", "侧", "面", "的", "着", "了",
]
_GROUP_WORDS = {
    "门": ["门", "门口", "入口", "房门", "大门", "正门", "后门", "门厅"],
    "窗": ["窗", "窗户", "窗边", "窗台", "窗子", "窗前"],
    "墙": ["墙", "墙壁", "墙角", "墙边", "墙面", "墙根"],
}


def _group_members(term):
    for _, words in _GROUP_WORDS.items():
        if term in words:
            return words
    return []


def _variants(term):
    """地点词变体：原文 + 逐层剥离方位后缀 + 同义组词。"""
    term = (term or "").strip()
    out = set()
    cur = term
    guard = 0
    while cur and guard < 6:
        guard += 1
        out.add(cur)
        changed = False
        for s in _PLACE_SUFFIXES:
            if cur.endswith(s) and len(cur) - len(s) >= 1:
                cur = cur[:-len(s)]
                changed = True
                break
        if not changed:
            break
    for v in list(out):
        for w in _group_members(v):
            out.add(w)
    return {v for v in out if v}


def strip_place_suffix(text):
    """剥离“旁边/里/上/内”等方位后缀，返回核心地点名。"""
    t = (text or "").strip().strip("，,。；;！!？?")
    t = t.lstrip("在于的")
    changed, guard = True, 0
    while t and changed and guard < 6:
        changed = False
        guard += 1
        for s in _PLACE_SUFFIXES:
            if t.endswith(s) and len(t) - len(s) >= 1:
                t = t[:-len(s)]
                changed = True
                break
    return t.strip()


def resolve_entity(name, scene, kinds=None):
    """按名称匹配场景实体（对象/锚点/房间），返回 (entity|None, 匹配到的名称)。"""
    q = (name or "").strip().strip("，,。；;！!？?：: ")
    if not q or not scene:
        return None, ""
    qvars = _variants(q)
    best, best_score, best_name = None, 0, ""
    for ent in scene.get("entities") or []:
        if kinds and ent["kind"] not in kinds:
            continue
        evars = _variants(ent["name"])
        score = 0
        for qv in qvars:
            for ev in evars:
                if qv == ev:
                    score = max(score, 100)
                elif len(qv) >= 2 and len(ev) >= 2 and (qv in ev or ev in qv):
                    score = max(score, 80)
        # 同分时实体类型优先级：对象 > 锚点 > 房间
        prio = {"object": 3, "anchor": 2, "room": 1}.get(ent["kind"], 0)
        key = score * 10 + prio
        if score > 0 and key > best_score:
            best, best_score, best_name = ent, key, ent["id"]
    return best, best_name


# ---------------------------------------------------------------------------
# 中文空间语义解析（纯规则）
# ---------------------------------------------------------------------------
_OBS_PATTERNS = [
    re.compile(r"我(?:当时|正|一直|先|就)?(?:站|坐|蹲|位于|待在|呆在|躲在|靠在|立|停|藏)(?:在|于)?(?P<p>[^，,。；;！!？?\n]{1,16})"),
    re.compile(r"我(?:当时|正|一直|先|就)?在(?P<p>[^，,。；;！!？?\n]{1,16})"),
    re.compile(r"从(?P<p>[^，,。；;！!？?\n]{1,12}?)(?:出发|走来|看到|看见|望去|望过去|看|望|往|向|过来|过去|走进|进入|出来)"),
]
_PLACE_CUT_RE = re.compile(
    r"(?:看到|看见|发现|注意到|目击|望着|盯着|蹲|坐|躺|靠|躲|趴|跪|位于|手里|手中|拿着|身穿|穿着|"
    r"并|然后|随后|同时|大约|大概|约|离|距|[，,。；;！!？?\n])"
)
_VIS_RE = re.compile(
    r"(?P<neg>(?:没有|没|未|未能|无法|不能)(?:有)?(?:看到|看见|注意到|发现|目击)|看不到|看不见|看不清|未能看到|未能看见|没看到|没看见|未看到|未看见)"
    r"|(?P<pos>看到|看见|目击|发现|注意到|望着|盯着|瞅见|瞧见|瞥见)"
)
_VIS_TARGET_STOP_RE = re.compile(
    r"(?:在|蹲|站|坐|躺|靠|躲|趴|跪|离|距|正|一直|当时|手里|手中|拿着|身穿|穿着|位于|向|往|把|被|和|与|"
    r"[，,。；;！!？?\n])"
)
_LOC_RE = re.compile(
    r"(?P<t>[一-鿿A-Za-z0-9_]{1,8}?)(?:当时|正|一直|已经|就|原来)?"
    r"(?P<v>蹲在|站在|坐在|躺在|靠在|躲在|趴在|跪在|位于|处在|在)"
    r"(?P<p>[^，,。；;！!？?\n]{1,16})"
)
_LOC_T_PREFIX_RE = re.compile(
    r"^(?:没有看到|没有看见|没看到|没看见|未看到|未看见|未能看到|未能看见|看不到|看不见|看不清|"
    r"看到|看见|目击|发现|注意到|只见|当时|这时|此时|随后|然后|并且|而且|还有|另外|又|还|其中|而|且|但|"
    r"那个|这个|一个|有位|有个)+"
)
_DIST_RE = re.compile(
    r"(?:离|距|距离)(?P<who>[^，,。；;！!？?\n]{0,12}?)"
    r"(?:约|大约|大概|接近|差不多|足有|有)?\s*"
    r"(?P<num>\d+(?:\.\d+)?)\s*(?P<unit>厘米|cm|CM|Cm|米|m|M|步)"
)
_NEAR_RE = re.compile(r"很近|不远处|不远|紧挨着|紧挨|近在咫尺|就在旁边|就在眼前|没多远")
_SELF_WORDS = {"我", "我们", "咱", "自己", "本人", "观察者", "证人"}
_PRONOUN_WORDS = {"他", "她", "它", "其", "那人", "那个人", "对方", "此人"}
_UNIT_FACTOR = {"米": 1.0, "m": 1.0, "M": 1.0, "厘米": 0.01, "cm": 0.01, "CM": 0.01, "Cm": 0.01, "步": 0.7}


def split_sentences(text):
    """按句号/分号/换行/叹问号拆分证言。"""
    parts = re.split(r"[。；;！!？?\n\r]+", text or "")
    return [p.strip() for p in parts if p.strip()]


def _clean_place_chunk(chunk):
    """从地点片段中截取并剥离后缀。"""
    p = (chunk or "").strip()
    p = _PLACE_CUT_RE.split(p)[0] if p else ""
    p = p.strip().strip("，,。；;！!？?")
    p = p.lstrip("在于的")
    return strip_place_suffix(p)


def _clean_target(chunk):
    t = (chunk or "").strip().strip("，,。；;！!？?：: ")
    t = re.sub(r"^(?:了|着|见过|见|到|过|：|:)+", "", t)
    t = t.lstrip("，,在")
    t = t.strip()
    return t.strip("的")


def parse_claims(text, speaker="证人"):
    """
    仅做中文空间语义解析（不依赖场景几何）。
    返回 {"observer_place": str|None, "claims": [草稿], "sentences": [...]}
    """
    sentences = split_sentences(text)
    observer_place = None
    drafts = []
    last_target = None

    for sent in sentences:
        # 1) 观察者位置（全局首次出现优先）
        if observer_place is None:
            for pat in _OBS_PATTERNS:
                m = pat.search(sent)
                if m:
                    pl = _clean_place_chunk(m.group("p"))
                    if pl and pl not in _SELF_WORDS:
                        observer_place = pl
                        break

        # 2) 可见性断言（否定优先）
        for m in _VIS_RE.finditer(sent):
            neg = m.group("neg") is not None
            rest = sent[m.end():]
            tgt_raw = _VIS_TARGET_STOP_RE.split(rest)[0] if rest else ""
            tgt = _clean_target(tgt_raw)
            if not tgt:
                continue
            if tgt in _PRONOUN_WORDS and last_target:
                tgt = last_target
            if tgt in _SELF_WORDS:
                continue
            if tgt not in _PRONOUN_WORDS:
                last_target = tgt
            drafts.append({
                "type": "visibility", "subject": "我", "target": tgt, "place": None,
                "polarity": "not_sees" if neg else "sees", "claimed_m": None,
                "qualitative": None, "raw": m.group(0), "sentence": sent,
            })

        # 3) 目标位置断言
        for m in _LOC_RE.finditer(sent):
            t = m.group("t")
            t = _LOC_T_PREFIX_RE.sub("", t) or t
            t = t.strip("的，, ")
            if not t or t in _SELF_WORDS:
                continue  # “我站在门口”属于观察者位置，不作目标位置断言
            if t in _PRONOUN_WORDS:
                if last_target:
                    t = last_target
                # 无先行词时保留代词本身，后续按未标注对象处理（unverifiable）
            else:
                last_target = t
            pl = _clean_place_chunk(m.group("p"))
            if not pl:
                continue
            drafts.append({
                "type": "location", "subject": "我", "target": t, "place": pl,
                "polarity": "is_at", "claimed_m": None, "qualitative": None,
                "raw": m.group(0), "sentence": sent,
            })

        # 4) 距离断言（数值优先；否则定性）
        found_dist = False
        for m in _DIST_RE.finditer(sent):
            num = _fl(m.group("num"), 0.0)
            unit = m.group("unit")
            claimed = num * _UNIT_FACTOR.get(unit, 1.0)
            who = (m.group("who") or "").strip().strip("的")
            if who in ("离", "距", "距离"):
                who = ""
            if who in _SELF_WORDS or who in ("", "这儿", "这里", "旁边"):
                tgt = last_target
                if not tgt:
                    # “<目标>离我大约N米”：取“离/距”前的紧邻名词作为目标
                    before = sent[:m.start()]
                    mm = re.search(r"([一-鿿A-Za-z0-9_]{1,8})$", before)
                    if mm:
                        cand = _LOC_T_PREFIX_RE.sub("", mm.group(1)) or mm.group(1)
                        cand = cand.strip("的，, ")
                        if cand and cand not in _SELF_WORDS:
                            tgt = cand
            elif who in _PRONOUN_WORDS:
                tgt = last_target or who
            else:
                tgt = who
            if tgt and tgt not in _SELF_WORDS:
                last_target = tgt
            drafts.append({
                "type": "distance", "subject": "我", "target": tgt or "", "place": None,
                "polarity": "distance", "claimed_m": round(claimed, 4),
                "qualitative": None, "raw": m.group(0), "sentence": sent,
            })
            found_dist = True
        if not found_dist:
            m = _NEAR_RE.search(sent)
            if m:
                drafts.append({
                    "type": "distance", "subject": "我", "target": last_target or "",
                    "place": None, "polarity": "distance", "claimed_m": None,
                    "qualitative": "near", "raw": m.group(0), "sentence": sent,
                })

    return {"observer_place": observer_place, "claims": drafts, "sentences": sentences}


# ---------------------------------------------------------------------------
# 几何核验：线段—AABB 遮挡（slab 法）
# ---------------------------------------------------------------------------
def _segment_hits_box(o, p, b):
    """观察者眼点 o 到采样点 p 的线段是否穿过 AABB b（开区间内部相交）。"""
    mn, mx = b
    d = [p[i] - o[i] for i in range(3)]
    t0, t1 = 0.0, 1.0
    for i in range(3):
        if abs(d[i]) < 1e-9:
            if o[i] < mn[i] or o[i] > mx[i]:
                return False
        else:
            ta = (mn[i] - o[i]) / d[i]
            tb = (mx[i] - o[i]) / d[i]
            if ta > tb:
                ta, tb = tb, ta
            if ta > t0:
                t0 = ta
            if tb < t1:
                t1 = tb
            if t0 > t1:
                return False
    return t0 < t1 and t0 < 1.0 - 1e-6 and t1 > 1e-6


def sample_points(aabb):
    """目标采样点：中心 + 8 角点 + 6 面中心（共 15 点）；退化时仅取中心。"""
    mn, mx = aabb
    sz = _size(aabb)
    c = _center(aabb)
    if any(s <= 1e-6 for s in sz):
        return [c]
    pts = [c]
    for x in (mn[0], mx[0]):
        for y in (mn[1], mx[1]):
            for z in (mn[2], mx[2]):
                pts.append([x, y, z])
    pts.extend([
        [c[0], mn[1], c[2]], [c[0], mx[1], c[2]],
        [mn[0], c[1], c[2]], [mx[0], c[1], c[2]],
        [c[0], c[1], mn[2]], [c[0], c[1], mx[2]],
    ])
    return pts


def compute_visibility(scene, eye, target_ent, exclude_ids=None):
    """
    计算观察者眼点对目标实体的可见比例与遮挡物。
    排除：目标自身、观察者所在地点对象、起点(眼点)位于其内部的对象、非遮挡类型。
    返回 (visible_ratio, blockers[names sorted], sample_count)。
    """
    exclude_ids = set(exclude_ids or [])
    target_id = target_ent.get("id")
    pts = sample_points(target_ent["aabb"])
    total = len(pts)
    visible = 0
    blocker_names = set()
    for pt in pts:
        blocked_by = []
        for ent in scene["entities"]:
            if ent["kind"] != "object":
                continue
            if ent["id"] == target_id or ent["id"] in exclude_ids:
                continue
            if ent.get("type") in NON_BLOCKER_TYPES:
                continue
            if _inside(eye, ent["aabb"]):
                continue  # 眼点位于该对象内部（如门洞），不视为遮挡
            if _segment_hits_box(eye, pt, ent["aabb"]):
                blocked_by.append(ent["name"])
        if not blocked_by:
            visible += 1
        else:
            blocker_names.update(blocked_by)
    ratio = visible / float(total) if total else 0.0
    return round(ratio, 4), sorted(blocker_names), total


# ---------------------------------------------------------------------------
# 观察者眼点
# ---------------------------------------------------------------------------
def resolve_observer_eye(scene, observer, observer_place_ent):
    """observer.pos 优先；否则取观察者所在地点 AABB 的 x/z 中心 + y=0.75*dims.y。"""
    if isinstance(observer, dict) and isinstance(observer.get("pos"), (list, tuple)) and len(observer["pos"]) >= 3:
        return _v3(observer["pos"])
    if observer_place_ent and observer_place_ent.get("aabb"):
        c = _center(observer_place_ent["aabb"])
        return [c[0], 0.75 * _fl(scene["dims"].get("y"), 1.0), c[2]]
    return None


# ---------------------------------------------------------------------------
# 断言核验
# ---------------------------------------------------------------------------
def _claim(ctype, subject, target, place, polarity):
    return {
        "type": ctype, "subject": subject or "我", "target": target or "",
        "place": place, "polarity": polarity, "status": "unverifiable",
        "explanation": "", "visible_ratio": None, "blockers": [],
        "observer_pos": None, "target_pos": None, "distance_m": None, "claimed_m": None,
    }


def _vis_confidence(polarity, status, ratio):
    """可见性置信度：几何裕度越大越高（0.55–0.95）。"""
    if status == "unverifiable":
        return 0.2
    if polarity == "sees":
        if status == "consistent":
            return round(min(0.95, 0.6 + 0.35 * min(1.0, (ratio - 0.5) / 0.4)), 2)
        if status == "questionable":
            return round(0.55 + 0.15 * min(1.0, abs(ratio - 0.35) / 0.15), 2)
        return round(min(0.95, 0.6 + 0.3 * min(1.0, (0.2 - ratio) / 0.2)), 2)
    # not_sees 方向相反
    if status == "consistent":
        return round(min(0.95, 0.6 + 0.35 * min(1.0, (0.2 - ratio) / 0.2)), 2)
    if status == "questionable":
        return round(0.55 + 0.15 * min(1.0, abs(ratio - 0.35) / 0.15), 2)
    return round(min(0.95, 0.6 + 0.3 * min(1.0, (ratio - 0.5) / 0.4)), 2)


def _vis_status(polarity, ratio):
    if polarity == "sees":
        if ratio >= 0.5:
            return "consistent"
        if ratio >= 0.2:
            return "questionable"
        return "contradicted"
    if ratio >= 0.5:
        return "contradicted"
    if ratio >= 0.2:
        return "questionable"
    return "consistent"


def _verify_visibility(draft, scene, eye, observer_place_ent, clarifications):
    c = _claim("visibility", draft.get("subject"), draft.get("target"), None, draft.get("polarity") or "sees")
    tgt_name = draft.get("target") or ""
    if eye is not None:
        c["observer_pos"] = _round_pt(eye)
    tgt, _ = resolve_entity(tgt_name, scene, kinds=("object", "anchor"))
    if tgt is None:
        msg = "未在场景中找到‘%s’，无法核验可见性。" % tgt_name
        c["explanation"] = msg + "场景未标注该对象，不代表不存在。"
        clarifications.append("未在场景中找到‘%s’（可见性断言目标）" % tgt_name)
        return c
    c["target_pos"] = _round_pt(tgt["center"])
    if eye is None:
        c["explanation"] = "缺少观察者位置（observer.pos 与可匹配的‘我在某处’均缺失），无法核验可见性。"
        clarifications.append("未确定观察者位置（无法匹配观察者所在地点）")
        return c
    exclude = set()
    if observer_place_ent is not None:
        exclude.add(observer_place_ent["id"])
    ratio, blockers, _ = compute_visibility(scene, eye, tgt, exclude_ids=exclude)
    c["visible_ratio"] = ratio
    c["blockers"] = blockers
    status = _vis_status(c["polarity"], ratio)
    dist = _dist(eye, tgt["center"])
    if c["polarity"] == "not_sees" and status == "contradicted" and dist > NEG_FAR_LIMIT:
        status = "questionable"
        c["status"] = status
        c["confidence"] = 0.6
        c["explanation"] = (
            "按当前场景几何，观察者对‘%s’的可见比例约 %.0f%%，但距离约 %.1f 米（超过 %.0f 米），"
            "远距离未见存在合理可能，降为存疑。" % (tgt["name"], ratio * 100, dist, NEG_FAR_LIMIT)
        )
        return c
    c["status"] = status
    c["confidence"] = _vis_confidence(c["polarity"], status, ratio)
    if c["polarity"] == "sees":
        if status == "consistent":
            c["explanation"] = "按3D场景几何，观察者对‘%s’的可见比例约 %.0f%%，未见有效遮挡，与“看到”一致。" % (
                tgt["name"], ratio * 100)
        elif status == "questionable":
            c["explanation"] = "‘%s’约 %.0f%% 的采样点可见，其余被%s部分遮挡，与“看到”存在一定偏差，建议复核。" % (
                tgt["name"], ratio * 100, "、".join(blockers) or "物体")
        else:
            c["explanation"] = "按3D场景几何，‘%s’几乎完全被%s遮挡（可见比例约 %.0f%%），与“看到”矛盾。" % (
                tgt["name"], "、".join(blockers) or "物体", ratio * 100)
    else:
        if status == "consistent":
            c["explanation"] = "按3D场景几何，‘%s’约 %.0f%% 被%s遮挡（可见比例约 %.0f%%），与“没看到”一致。" % (
                tgt["name"], (1 - ratio) * 100, "、".join(blockers) or "物体", ratio * 100)
        elif status == "questionable":
            c["explanation"] = "‘%s’仍有约 %.0f%% 可见（部分被%s遮挡），与“没看到”不完全吻合，建议复核。" % (
                tgt["name"], ratio * 100, "、".join(blockers) or "物体")
        else:
            c["explanation"] = "按3D场景几何，‘%s’约 %.0f%% 可见且无明显遮挡，与“没看到”矛盾。" % (
                tgt["name"], ratio * 100)
    return c


def _verify_distance(draft, scene, eye, clarifications):
    c = _claim("distance", draft.get("subject"), draft.get("target"), None, "distance")
    c["claimed_m"] = draft.get("claimed_m")
    if eye is not None:
        c["observer_pos"] = _round_pt(eye)
    tgt_name = draft.get("target") or ""
    tgt, _ = resolve_entity(tgt_name, scene, kinds=("object", "anchor"))
    if tgt is None:
        c["explanation"] = "未在场景中找到距离断言的目标‘%s’，无法核验距离。场景未标注该对象，不代表不存在。" % tgt_name
        clarifications.append("未在场景中找到‘%s’（距离断言目标）" % tgt_name)
        return c
    c["target_pos"] = _round_pt(tgt["center"])
    if eye is None:
        c["explanation"] = "缺少观察者位置，无法核验距离。"
        clarifications.append("未确定观察者位置（无法匹配观察者所在地点）")
        return c
    d = _dist(eye, tgt["center"])
    c["distance_m"] = round(d, 3)
    claimed = draft.get("claimed_m")
    if claimed is None:
        # 定性距离（很近/不远处）
        if d <= 2.0:
            c["status"], c["confidence"] = "consistent", round(0.75 + 0.15 * (1.0 - d / 2.0), 2)
            c["explanation"] = "按3D场景几何，‘%s’距观察者约 %.2f 米，与“很近/不远处”的定性描述一致。" % (tgt["name"], d)
        elif d <= 4.0:
            c["status"], c["confidence"] = "questionable", 0.58
            c["explanation"] = "‘%s’距观察者约 %.2f 米，定性描述“很近/不远处”略有偏差，建议复核。" % (tgt["name"], d)
        else:
            c["status"], c["confidence"] = "contradicted", round(min(0.95, 0.65 + 0.2 * min(1.0, (d - 4.0) / 4.0)), 2)
            c["explanation"] = "‘%s’距观察者约 %.2f 米，与“很近/不远处”的定性描述矛盾。" % (tgt["name"], d)
        return c
    tol = max(0.5, 0.3 * claimed)
    err = abs(d - claimed)
    if err <= tol:
        c["status"] = "consistent"
        c["confidence"] = round(0.7 + 0.25 * (1.0 - err / tol), 2)
        c["explanation"] = "按3D场景几何，‘%s’距观察者约 %.2f 米，与声称的 %.1f 米（容差 ±%.2f 米）一致。" % (
            tgt["name"], d, claimed, tol)
    elif err <= 2.0 * tol:
        c["status"] = "questionable"
        c["confidence"] = round(0.55 + 0.15 * (1.0 - (err - tol) / tol), 2)
        c["explanation"] = "‘%s’实测约 %.2f 米，与声称的 %.1f 米偏差 %.2f 米（超出容差 ±%.2f 米但小于两倍），存疑。" % (
            tgt["name"], d, claimed, err, tol)
    else:
        c["status"] = "contradicted"
        c["confidence"] = round(min(0.95, 0.65 + 0.3 * min(1.0, (err - 2.0 * tol) / (2.0 * tol))), 2)
        c["explanation"] = "按3D场景几何，‘%s’距观察者约 %.2f 米，与声称的 %.1f 米偏差 %.2f 米（超过两倍容差 ±%.2f 米），矛盾。" % (
            tgt["name"], d, claimed, err, tol)
    return c


def _verify_location(draft, scene, clarifications):
    c = _claim("location", draft.get("subject"), draft.get("target"), draft.get("place"), "is_at")
    tgt_name = draft.get("target") or ""
    place_name = draft.get("place") or ""
    if tgt_name in _SELF_WORDS:
        c["explanation"] = "该位置断言的主语是观察者本人，未作对象位置核验。"
        return c
    tgt, _ = resolve_entity(tgt_name, scene, kinds=("object", "anchor"))
    if tgt is None:
        c["explanation"] = "场景未标注‘%s’的位置，无法核验其是否在‘%s’。场景未标注该对象，不代表不存在。" % (tgt_name, place_name)
        clarifications.append("未在场景中找到‘%s’（位置断言目标）" % tgt_name)
        return c
    c["target_pos"] = _round_pt(tgt["center"])
    place, _ = resolve_entity(place_name, scene, kinds=("object", "room", "anchor"))
    if place is None:
        c["explanation"] = "未在场景中找到地点‘%s’，无法核验‘%s’是否位于此处。" % (place_name, tgt_name)
        clarifications.append("未在场景中找到‘%s’（位置断言地点）" % place_name)
        return c
    b = place["aabb"]
    tc = tgt["center"]
    expanded = ([b[0][i] - LOCATION_MARGIN for i in range(3)], [b[1][i] + LOCATION_MARGIN for i in range(3)])
    d_box = _dist_to_box(tc, b)
    if _inside(tc, expanded):
        c["status"] = "consistent"
        c["confidence"] = round(0.72 + 0.15 * max(0.0, 1.0 - d_box / LOCATION_MARGIN), 2)
        c["explanation"] = "‘%s’中心位于‘%s’范围（外扩容差 %.1f 米）内，与“在%s”一致。" % (
            tgt["name"], place["name"], LOCATION_MARGIN, place_name)
    elif d_box > LOCATION_FAR:
        c["status"] = "contradicted"
        c["confidence"] = round(min(0.95, 0.65 + 0.3 * min(1.0, (d_box - LOCATION_FAR) / 3.0)), 2)
        c["explanation"] = "按3D场景几何，‘%s’中心距‘%s’约 %.2f 米（超过 %.1f 米），与“在%s”矛盾。" % (
            tgt["name"], place["name"], d_box, LOCATION_FAR, place_name)
    else:
        c["status"] = "questionable"
        c["confidence"] = 0.58
        c["explanation"] = "‘%s’中心距‘%s’约 %.2f 米，处于边界区域（未在外扩 %.1f 米内但不超过 %.1f 米），与“在%s”存疑。" % (
            tgt["name"], place["name"], d_box, LOCATION_MARGIN, LOCATION_FAR, place_name)
    return c


# ---------------------------------------------------------------------------
# 单份证言核验
# ---------------------------------------------------------------------------
def _suggestion_for(claim):
    t = claim.get("type")
    name = claim.get("target") or claim.get("place") or "该对象"
    st = claim.get("status")
    if st == "contradicted":
        if t == "visibility":
            return "‘%s’的可见性断言与3D现场几何矛盾：建议核对遮挡物（%s）位置/补拍该视角/复核证言。" % (
                name, "、".join(claim.get("blockers") or []) or "疑似遮挡物")
        if t == "distance":
            return "‘%s’的距离断言与3D现场几何矛盾：建议实测复核距离、核对场景比例尺/复核证言。" % name
        return "‘%s’位于‘%s’的位置断言与3D现场几何矛盾：建议核对对象标注位置/补拍现场全景/复核证言。" % (
            name, claim.get("place") or "声称地点")
    if st == "questionable":
        return "‘%s’的%s断言存疑：建议补充多角度照片或标注确认。" % (
            name, {"visibility": "可见性", "distance": "距离", "location": "位置"}.get(t, ""))
    if st == "unverifiable":
        if t == "visibility" and not claim.get("observer_pos"):
            return "请在3D现场标注观察者所在位置（或提供 observer.pos）后复核。"
        if t == "distance" and not claim.get("observer_pos"):
            return "请在3D现场标注观察者所在位置（或提供 observer.pos）后复核。"
        if t == "location":
            return "请在3D现场标注‘%s’与‘%s’的位置后复核。" % (claim.get("target") or "?", claim.get("place") or "?")
        return "请在3D现场标注‘%s’的位置后复核。" % name
    return ""


def verify_one(entry, scene_norm, observer, clarifications, observer_place_cache):
    """
    核验单份证言。entry: {"id","speaker","text"}。
    observer_place_cache: dict 用于缓存 observer_place 解析结果。
    """
    text = entry.get("text") or ""
    speaker = entry.get("speaker") or "证人"
    parsed = parse_claims(text, speaker)
    obs_place = parsed["observer_place"]

    # 观察者所在地点实体：优先 observer.place，再成语解析结果
    observer_place_ent = None
    obs_place_label = None
    if isinstance(observer, dict) and observer.get("place"):
        obs_place_label = str(observer.get("place"))
    elif obs_place:
        obs_place_label = obs_place
    if obs_place_label:
        key = (obs_place_label,)
        if key not in observer_place_cache:
            observer_place_cache[key] = resolve_entity(obs_place_label, scene_norm, kinds=("object", "room", "anchor"))
        observer_place_ent = observer_place_cache[key][0]
        if observer_place_ent is None:
            clarifications.append("未在场景中找到观察者所在地点‘%s’" % obs_place_label)
    eye = resolve_observer_eye(scene_norm, observer, observer_place_ent)

    claims = []
    for d in parsed["claims"]:
        if d["type"] == "visibility":
            claims.append(_verify_visibility(d, scene_norm, eye, observer_place_ent, clarifications))
        elif d["type"] == "distance":
            claims.append(_verify_distance(d, scene_norm, eye, clarifications))
        elif d["type"] == "location":
            claims.append(_verify_location(d, scene_norm, clarifications))
        # 附带原文片段便于追溯
        claims[-1]["raw"] = d.get("raw") or ""

    suggestions = []
    for c in claims:
        s = _suggestion_for(c)
        if s and s not in suggestions:
            suggestions.append(s)

    if not claims:
        status, confidence = "unverifiable", 0.2
        explanation = "未识别到可核验的空间断言（可见性/位置/距离），无法核验。"
        suggestions.append("请使用更明确的空间表述（如“我站在X看到Y在Z旁边，距离约N米”）后重试。")
    else:
        status = max((c["status"] for c in claims), key=lambda s: SEVERITY[s])
        confs = [c.get("confidence", 0.2) for c in claims]
        confidence = round(sum(confs) / len(confs), 2)
        explanation = "共识别 %d 条空间断言，最严重结论为：%s。" % (len(claims), STATUS_CN[status])

    evidence = {
        "observer_eye": _round_pt(eye),
        "observer_place": obs_place_label,
        "observer_pos_given": bool(isinstance(observer, dict) and observer.get("pos")),
        "claim_count": len(claims),
        "sentences": parsed.get("sentences") or [],
    }
    return {
        "id": entry.get("id") or "s1",
        "speaker": speaker,
        "text": text,
        "status": status,
        "confidence": confidence,
        "explanation": explanation,
        "claims": claims,
        "suggestions": suggestions,
        "evidence": evidence,
    }


# ---------------------------------------------------------------------------
# 多证言互核
# ---------------------------------------------------------------------------
def cross_examine(scene_norm, results):
    """
    对多份证言互核：
      - 同一目标可见性相反（sees vs not_sees）→ 冲突；
      - 同一目标位置声称不一致（场景匹配位置中心距离 > 2m，或无法定位但地名不同）→ 冲突。
    """
    out = []
    n = len(results)
    for i in range(n):
        for j in range(i + 1, n):
            ra, rb = results[i], results[j]
            ca, cb = ra.get("claims") or [], rb.get("claims") or []
            # 1) 可见性互核
            va = [c for c in ca if c["type"] == "visibility"]
            vb = [c for c in cb if c["type"] == "visibility"]
            for x in va:
                for y in vb:
                    if x.get("target") != y.get("target") or not x.get("target"):
                        continue
                    if {x.get("polarity"), y.get("polarity")} != {"sees", "not_sees"}:
                        continue
                    if "unverifiable" in (x["status"], y["status"]):
                        continue
                    both_ok = x["status"] == "consistent" and y["status"] == "consistent"
                    st = "contradicted" if both_ok else "questionable"
                    conflict = "%s: %s vs %s" % (x["target"], x["polarity"], y["polarity"])
                    exp = (
                        "%s（%s）称%s‘%s’，%s（%s）称%s‘%s’：一人看到、一人没看到。%s"
                        % (ra.get("speaker") or ra.get("id"), ra.get("id"), "看到" if x["polarity"] == "sees" else "没看到",
                           x["target"], rb.get("speaker") or rb.get("id"), rb.get("id"),
                           "看到" if y["polarity"] == "sees" else "没看到", y["target"],
                           "结合3D现场几何两份证言均成立时构成直接矛盾，建议对质核实观察角度与遮挡情况。" if both_ok
                           else "结合3D几何至少一方与现场不完全吻合，建议结合遮挡物与站位复核。")
                    )
                    out.append({
                        "a": ra.get("id"), "b": rb.get("id"), "target": x["target"],
                        "kind": "visibility", "conflict": conflict, "status": st,
                        "explanation": exp, "a_text": ra.get("text"), "b_text": rb.get("text"),
                        "a_status": x["status"], "b_status": y["status"],
                    })
            # 2) 位置互核
            la = [c for c in ca if c["type"] == "location"]
            lb = [c for c in cb if c["type"] == "location"]
            for x in la:
                for y in lb:
                    if x.get("target") != y.get("target") or not x.get("target"):
                        continue
                    pa, pb = x.get("place") or "", y.get("place") or ""
                    if not pa or not pb or pa == pb:
                        continue
                    ea, _ = resolve_entity(pa, scene_norm, kinds=("object", "room", "anchor"))
                    eb, _ = resolve_entity(pb, scene_norm, kinds=("object", "room", "anchor"))
                    same_place = False
                    geom_dist = None
                    if ea is not None and eb is not None:
                        if ea["id"] == eb["id"]:
                            same_place = True
                        else:
                            geom_dist = _dist(ea["center"], eb["center"])
                            if geom_dist <= 2.0:
                                same_place = True
                    else:
                        # 场景未同时标注：按名称变体判断是否等价
                        if _variants(pa) & _variants(pb):
                            same_place = True
                    if same_place:
                        continue
                    if geom_dist is not None and geom_dist <= 2.0:
                        continue
                    both_ok = x["status"] == "consistent" and y["status"] == "consistent"
                    st = "contradicted" if both_ok else "questionable"
                    if geom_dist is not None:
                        conflict = "%s: %s vs %s（相距 %.2f 米）" % (x["target"], pa, pb, geom_dist)
                        exp = ("%s称‘%s’在%s，%s称‘%s’在%s，两处位置相距约 %.2f 米（>2 米），位置声称相互矛盾。"
                               % (ra.get("speaker") or ra.get("id"), x["target"], pa,
                                  rb.get("speaker") or rb.get("id"), y["target"], pb, geom_dist))
                    else:
                        conflict = "%s: %s vs %s" % (x["target"], pa, pb)
                        exp = ("%s称‘%s’在%s，%s称‘%s’在%s，场景未能同时定位两处地点，声称不一致，建议核对并补充标注。"
                               % (ra.get("speaker") or ra.get("id"), x["target"], pa,
                                  rb.get("speaker") or rb.get("id"), y["target"], pb))
                    out.append({
                        "a": ra.get("id"), "b": rb.get("id"), "target": x["target"],
                        "kind": "location", "conflict": conflict, "status": st,
                        "explanation": exp, "a_text": ra.get("text"), "b_text": rb.get("text"),
                        "a_status": x["status"], "b_status": y["status"],
                    })
    return out


# ---------------------------------------------------------------------------
# 顶层入口
# ---------------------------------------------------------------------------
def verify_request(req):
    """按统一请求体契约执行完整核验，返回输出 JSON 结构。"""
    req = req if isinstance(req, dict) else {}
    scene_norm = normalize_scene(req.get("scene"))
    observer = req.get("observer") if isinstance(req.get("observer"), dict) else None
    clarifications = []
    entries = []
    if req.get("testimony"):
        entries.append({"id": "s1", "speaker": req.get("speaker") or "证人", "text": str(req["testimony"])})
    for i, t in enumerate(req.get("testimonies") or []):
        if isinstance(t, dict) and (t.get("text") or "").strip():
            entries.append({
                "id": str(t.get("id") or ("t%d" % (i + 1))),
                "speaker": str(t.get("speaker") or ("证人%d" % (i + 1))),
                "text": str(t.get("text")),
            })
    if entries and not req.get("testimony") and len(entries) == 1:
        # 仅提供单条 testimonies 时也保证 id 稳定
        pass

    cache = {}
    results = []
    for e in entries:
        results.append(verify_one(e, scene_norm, observer, clarifications, cache))

    # 去重澄清
    seen, clar = set(), []
    for c in clarifications:
        if c not in seen:
            seen.add(c)
            clar.append(c)

    cross = cross_examine(scene_norm, results) if len(results) >= 2 else []

    counts = {"consistent": 0, "questionable": 0, "contradicted": 0, "unverifiable": 0}
    for r in results:
        counts[r["status"]] = counts.get(r["status"], 0) + 1
    total = len(results)
    score = round(100.0 * (counts["consistent"] + 0.5 * counts["questionable"]) / max(1, total))
    if total == 0:
        summary_text = "未提供证言，无法核验。"
    else:
        summary_text = (
            "共核验证言 %d 份：一致 %d、存疑 %d、矛盾 %d、无法核验 %d；言景核验得分 %d/100。"
            % (total, counts["consistent"], counts["questionable"], counts["contradicted"], counts["unverifiable"], score)
        )
        if cross:
            summary_text += "多证言互核发现 %d 处冲突（矛盾 %d、存疑 %d）。" % (
                len(cross), sum(1 for x in cross if x["status"] == "contradicted"),
                sum(1 for x in cross if x["status"] == "questionable"))
        if clar:
            summary_text += "另有 %d 项场景缺失需澄清。" % len(clar)

    return {
        "ok": True,
        "tool": "testimony_scene_verify",
        "case_id": req.get("case_id") or "",
        "scene": {
            "name": scene_norm["name"],
            "dims": scene_norm["dims"],
            "object_count": len(scene_norm["objects"]),
            "anchor_count": len(scene_norm["anchors"]),
        },
        "results": results,
        "cross_exam": cross,
        "summary": {
            "total": total,
            "consistent": counts["consistent"],
            "questionable": counts["questionable"],
            "contradicted": counts["contradicted"],
            "unverifiable": counts["unverifiable"],
            "score": score,
            "text": summary_text,
        },
        "clarifications": clar,
    }


def load_json_arg(value):
    """输入参数支持：已有对象、JSON 字符串、文件路径。"""
    if isinstance(value, (dict, list)):
        return value
    v = str(value or "").strip()
    if not v:
        return None
    if v[:1] in "{[":
        return json.loads(v)
    with open(v, encoding="utf-8") as f:
        return json.load(f)


def build_request_from_args(args):
    req = {}
    if getattr(args, "request", None):
        req = load_json_arg(args.request) or {}
        if not isinstance(req, dict):
            raise SystemExit("--request 需要 JSON 对象")
    if getattr(args, "scene", None):
        req["scene"] = load_json_arg(args.scene)
    if getattr(args, "testimony", None):
        req["testimony"] = args.testimony
    if getattr(args, "testimonies", None):
        req["testimonies"] = load_json_arg(args.testimonies)
    if getattr(args, "observer", None):
        req["observer"] = load_json_arg(args.observer)
    return req


def write_output(res, output_json=None):
    txt = json.dumps(res, ensure_ascii=False, indent=2)
    if output_json:
        with open(output_json, "w", encoding="utf-8") as f:
            f.write(txt + "\n")
    print(txt)


def main(argv=None):
    ap = argparse.ArgumentParser(description="言景核验：证言 × 3D 现场物理一致性引擎")
    ap.add_argument("--request", default="", help="请求体 JSON 文件路径或 JSON 字符串")
    ap.add_argument("--scene", default="", help="场景 JSON 文件路径或 JSON 字符串")
    ap.add_argument("--testimony", default="", help="单份证言文本")
    ap.add_argument("--testimonies", default="", help="多份证言 JSON（文件路径或字符串）")
    ap.add_argument("--observer", default="", help="可选：观察者 {pos:[x,y,z], yaw_deg:0} JSON")
    ap.add_argument("--output-json", default="", help="将结果 JSON 写入该文件")
    args = ap.parse_args(argv)
    req = build_request_from_args(args)
    res = verify_request(req)
    write_output(res, args.output_json)
    return 0


if __name__ == "__main__":
    sys.exit(main())
