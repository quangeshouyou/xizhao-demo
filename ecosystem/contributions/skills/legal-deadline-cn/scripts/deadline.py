#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
中国刑事办案期限计算（legal-deadline-cn）
=========================================

规则依据（以现行有效法律法规为准；本脚本仅作办案期限辅助参考，不构成法律意见）：
  - 传唤 / 拘传：《中华人民共和国刑事诉讼法》第 119 条
      传唤、拘传持续的时间不得超过 12 小时；案情特别重大、复杂，需要采取拘留、逮捕措施的，
      传唤、拘传持续的时间不得超过 24 小时。
  - 继续盘问：《中华人民共和国人民警察法》第 9 条
      对被盘问人的留置时间自带至公安机关之时起不超过 24 小时；在特殊情况下，经县级以上
      公安机关批准，可以延长至 48 小时。
  - 刑事拘留：《刑事诉讼法》第 91 条
      公安机关对被拘留的人，认为需要逮捕的，应当在拘留后的 3 日以内提请人民检察院审查批准；
      在特殊情况下，提请审查批准的时间可以延长 1 日至 4 日；
      对于流窜作案、多次作案、结伙作案的重大嫌疑分子，提请审查批准的时间可以延长至 30 日。
  - 审查批捕：《刑事诉讼法》第 91 条
      人民检察院应当自接到公安机关提请批准逮捕书后的 7 日以内，作出批准逮捕或者不批准逮捕的决定。
  - 逮捕后侦查羁押：《刑事诉讼法》第 156 条、第 158 条、第 159 条
      对犯罪嫌疑人逮捕后的侦查羁押期限不得超过 2 个月；案情复杂、期限届满不能终结的案件，
      可以经上一级人民检察院批准延长 1 个月（第 156 条）；
      交通十分不便的边远地区重大复杂案件、重大的犯罪集团案件、流窜作案的重大复杂案件、
      犯罪涉及面广取证困难的重大复杂案件，经省级人民检察院批准或者决定，可以延长 2 个月（第 158 条）；
      对犯罪嫌疑人可能判处十年有期徒刑以上刑罚，依照第 158 条延长期限届满仍不能侦查终结的，
      经省级人民检察院批准或者决定，可以再延长 2 个月（第 159 条）。
      （另见第 157 条：因特殊原因在较长时间内不宜交付审判的特别重大复杂案件，由最高人民检察院
       报请全国人民代表大会常务委员会批准延期审理——不属于固定期限，本脚本不自动计算。）
  - 取保候审、监视居住：《刑事诉讼法》第 79 条
      取保候审最长不得超过 12 个月，监视居住最长不得超过 6 个月。
  - 行政拘留：《中华人民共和国治安管理处罚法》
      通常情形按 10 日以内估算，数行为合并执行的最长期限不超过 20 日（简化口径，以现行法为准）。
  - 期间计算：《刑事诉讼法》第 105 条
      期间以时、日、月计算；期间开始的时和日不算在期间以内。
      本脚本按“次日起算”处理日/月期限：例如 12 月 10 日拘留、3 日期限，
      12 月 11、12、13 日为 3 日，届满日为 12 月 13 日 24:00（记为 23:59:59）。
      期间以月计算的，自起算日的对应日至下月同日为一个月；下月无同日的，
      以该月最后一日为届满日（实务口径）。
      本脚本按自然日计算，不因节假日顺延；如需工作日口径，可在后续版本中启用 holidays 扩展点。

命令行示例：
  python scripts/deadline.py --measure criminal_detention --start 2026-12-10T09:00:00 \
      --extend 4 --now 2026-12-19T10:00:00
  python scripts/deadline.py --measure investigation_custody --start 2026-12-10T09:00:00 \
      --stage max --format table
"""

from __future__ import annotations

import argparse
import calendar
import json
import sys
from datetime import date, datetime, time, timedelta

# ---------------------------------------------------------------------------
# 常量定义
# ---------------------------------------------------------------------------

DISCLAIMER = "本结果仅作办案期限辅助参考，不构成法律意见；一切以现行有效法律法规及有权机关认定为准。"

# 措施中文名
MEASURE_NAMES = {
    "summons": "传唤/拘传",
    "continued_interrogation": "继续盘问",
    "criminal_detention": "刑事拘留",
    "arrest_review": "审查批捕",
    "investigation_custody": "逮捕后侦查羁押",
    "bail_pending_trial": "取保候审",
    "residential_surveillance": "监视居住",
    "administrative_detention": "行政拘留",
}

# 中英文别名
ALIASES = {
    # 传唤 / 拘传
    "summons": "summons", "chuancall": "summons", "chuancuan": "summons",
    "传唤": "summons", "拘传": "summons", "传唤/拘传": "summons",
    # 继续盘问
    "continued_interrogation": "continued_interrogation", "panwen": "continued_interrogation",
    "继续盘问": "continued_interrogation", "盘问": "continued_interrogation",
    # 刑事拘留
    "criminal_detention": "criminal_detention", "detention": "criminal_detention",
    "刑事拘留": "criminal_detention", "拘留": "criminal_detention",
    # 审查批捕
    "arrest_review": "arrest_review", "pichu": "arrest_review",
    "审查批捕": "arrest_review", "审查批准逮捕": "arrest_review", "批捕": "arrest_review",
    # 逮捕后侦查羁押
    "investigation_custody": "investigation_custody", "custody": "investigation_custody",
    "侦查羁押": "investigation_custody", "逮捕后侦查羁押": "investigation_custody",
    # 取保候审
    "bail_pending_trial": "bail_pending_trial", "bail": "bail_pending_trial",
    "取保候审": "bail_pending_trial",
    # 监视居住
    "residential_surveillance": "residential_surveillance",
    "监视居住": "residential_surveillance",
    # 行政拘留
    "administrative_detention": "administrative_detention",
    "行政拘留": "administrative_detention",
}

# 刑事拘留“重大嫌疑分子”三类情形
MAJOR_CASE_TYPES = {
    "liucuan": "流窜作案", "流窜作案": "流窜作案", "流窜": "流窜作案",
    "duoci": "多次作案", "多次作案": "多次作案", "多次": "多次作案",
    "jiehuo": "结伙作案", "结伙作案": "结伙作案", "结伙": "结伙作案",
}

# 逮捕后侦查羁押阶次表：(阶次, 累计月数, 节点名称, 法条依据)
CUSTODY_STAGES = [
    (1, 2, "逮捕后侦查羁押基本期限（2 个月）", "刑事诉讼法第156条第1款"),
    (2, 3, "案情复杂、期限届满不能终结：经上一级人民检察院批准延长 1 个月（累计 3 个月）",
     "刑事诉讼法第156条第2款"),
    (3, 5, "四类重大复杂案件：经省级人民检察院批准或决定延长 2 个月（累计 5 个月）",
     "刑事诉讼法第158条"),
    (4, 7, "可能判处十年有期徒刑以上刑罚：经省级人民检察院批准或决定再延长 2 个月（累计 7 个月）",
     "刑事诉讼法第159条"),
]

# 分级预警阈值（剩余小时数，闭区间）
ALERT_TABLE = [
    ("T-4H", "T-4h 紧急", 4),
    ("T-12H", "T-12h 预警", 12),
    ("T-24H", "T-24h 预警", 24),
    ("T-72H", "T-72h 关注", 72),
]


# ---------------------------------------------------------------------------
# 基础工具函数
# ---------------------------------------------------------------------------

def parse_datetime(value, name="datetime"):
    """解析 ISO 8601 日期时间字符串（也接受 datetime/date 对象）。

    允许格式：YYYY-MM-DDTHH:MM:SS、YYYY-MM-DD HH:MM:SS、YYYY-MM-DD HH:MM、YYYY-MM-DD，
    以及带 Z 或 ±HH:MM 偏移的 ISO 字符串（带时区时转换为本机本地时间后去掉时区信息）。
    """
    if isinstance(value, datetime):
        dt = value
    elif isinstance(value, date):
        dt = datetime.combine(value, time(0, 0, 0))
    elif isinstance(value, str):
        text = value.strip()
        if not text:
            raise ValueError("%s 不能为空" % name)
        dt = None
        try:
            dt = datetime.fromisoformat(text.replace("Z", "+00:00").replace("z", "+00:00"))
        except ValueError:
            for fmt in ("%Y-%m-%d %H:%M:%S", "%Y-%m-%d %H:%M", "%Y/%m/%d %H:%M:%S", "%Y-%m-%d"):
                try:
                    dt = datetime.strptime(text, fmt)
                    break
                except ValueError:
                    continue
        if dt is None:
            raise ValueError("无法解析 %s: %r，请使用 ISO 格式，如 2026-12-19T10:00:00" % (name, value))
    else:
        raise ValueError("%s 类型不支持: %r" % (name, type(value).__name__))
    if dt.tzinfo is not None:
        dt = dt.astimezone().replace(tzinfo=None)
    return dt.replace(microsecond=0)


def fmt_dt(dt):
    """格式化为 YYYY-MM-DDTHH:MM:SS。"""
    return dt.strftime("%Y-%m-%dT%H:%M:%S")


def add_months(d, months):
    """日期加 N 个月；目标月份无对应日时取该月最后一日。"""
    total = (d.month - 1) + months
    year = d.year + total // 12
    month = total % 12 + 1
    day = min(d.day, calendar.monthrange(year, month)[1])
    return date(year, month, day)


def end_of_day(d):
    """取某日 24:00（以 23:59:59 表示）。"""
    return datetime.combine(d, time(23, 59, 59))


def hours_deadline(start, hours):
    """按小时计算截止时间（期间开始的时不算，直接顺延 N 小时）。"""
    return start + timedelta(hours=hours)


def days_deadline(start, days):
    """按日计算截止时间：期间开始的日不算，自次日起算，第 N 日 24:00 届满。"""
    return end_of_day(start.date() + timedelta(days=days))


def months_deadline(start, months):
    """按月计算截止时间：自起算日对应日至目标月同日（无同日取月末）24:00 届满。"""
    return end_of_day(add_months(start.date(), months))


def alert_for(remaining_hours):
    """根据剩余小时数返回分级预警 (code, label)。

    规则：<=0 已超期；<=4 T-4H；<=12 T-12H；<=24 T-24H；<=72 T-72H；其余 NORMAL。
    """
    if remaining_hours <= 0:
        return "OVERDUE", "已超期"
    for code, label, threshold in ALERT_TABLE:
        if remaining_hours <= threshold:
            return code, label
    return "NORMAL", "正常"


def build_node(name, basis, deadline, now, **extra):
    """构造单个期限节点（含截止时间、剩余小时、是否超期、预警等级）。"""
    remaining = (deadline - now).total_seconds() / 3600.0
    code, label = alert_for(remaining)
    node = {
        "node": name,
        "basis": basis,
        "deadline": fmt_dt(deadline),
        "remaining_hours": round(remaining, 2),
        "overdue": remaining <= 0,
        "alert": code,
        "alert_label": label,
    }
    node.update(extra)
    return node


def normalize_measure(measure):
    """将 measure 中英文别名归一化为标准 key。"""
    if not isinstance(measure, str):
        raise ValueError("measure 必须为字符串")
    key = measure.strip().lower()
    if key in ALIASES:
        return ALIASES[key]
    if measure.strip() in ALIASES:
        return ALIASES[measure.strip()]
    raise ValueError(
        "不支持的强制措施 measure=%r，可选值：%s" % (measure, ", ".join(MEASURE_NAMES.keys()))
    )


def _to_int(value, name):
    try:
        return int(value)
    except (TypeError, ValueError):
        raise ValueError("%s 必须为整数，收到 %r" % (name, value))


# ---------------------------------------------------------------------------
# 各措施计算
# ---------------------------------------------------------------------------

def _compute_summons(start, now, opts, nodes, notes):
    """传唤 / 拘传：12 小时；特别重大复杂需拘留逮捕的 24 小时（刑诉法第 119 条）。"""
    severe = bool(opts.get("severe") or opts.get("major_complex"))
    hours = 24 if severe else 12
    if severe:
        name = "传唤/拘传持续时间（案情特别重大、复杂，需采取拘留、逮捕措施：24 小时）"
    else:
        name = "传唤/拘传持续时间（12 小时）"
    nodes.append(build_node(name, "刑事诉讼法第119条", hours_deadline(start, hours), now, hours=hours))
    notes.append("传唤、拘传持续的时间从被传唤人到达指定地点、被拘传人到案之时起算。")


def _compute_continued_interrogation(start, now, opts, nodes, notes):
    """继续盘问：24 小时；特殊情况经县级以上公安机关批准延长至 48 小时（人民警察法第 9 条）。"""
    approved = bool(opts.get("approved"))
    hours = 48 if approved else 24
    if approved:
        name = "继续盘问留置时间（经县级以上公安机关批准延长至 48 小时）"
    else:
        name = "继续盘问留置时间（24 小时）"
    nodes.append(build_node(name, "人民警察法第9条", hours_deadline(start, hours), now, hours=hours))
    notes.append("继续盘问时限自带至公安机关之时起计算；延长至 48 小时须经县级以上公安机关批准。")


def _compute_criminal_detention(start, now, opts, nodes, notes):
    """刑事拘留后提请审查批准逮捕期限（刑诉法第 91 条）。"""
    case_type = opts.get("case_type")
    extend = _to_int(opts.get("extend") or 0, "extend")
    if extend < 0 or extend > 4:
        raise ValueError("extend 取值范围为 0-4（日）")

    major_label = None
    if case_type:
        key = str(case_type).strip().lower()
        major_label = MAJOR_CASE_TYPES.get(key) or MAJOR_CASE_TYPES.get(str(case_type).strip())

    # 基础 3 日节点
    nodes.append(build_node(
        "拘留后提请审查批准逮捕（基础 3 日）",
        "刑事诉讼法第91条第1款",
        days_deadline(start, 3),
        now,
        days=3,
    ))

    if major_label:
        nodes.append(build_node(
            "%s重大嫌疑分子：提请审查批准逮捕可延长至 30 日" % major_label,
            "刑事诉讼法第91条第1款",
            days_deadline(start, 30),
            now,
            days=30,
        ))
        notes.append("已按流窜作案、多次作案、结伙作案重大嫌疑分子口径计算至 30 日；是否属于该类情形须由办案机关依法认定。")
    elif extend > 0:
        total = 3 + extend
        nodes.append(build_node(
            "特殊情况延长后提请审查批准逮捕期限（3+%d=%d 日）" % (extend, total),
            "刑事诉讼法第91条第1款",
            days_deadline(start, total),
            now,
            days=total,
        ))
        notes.append("特殊情况延长 1 日至 4 日须有相应依据并在案卷中体现。")
    notes.append("期间开始的日不算在内，自拘留次日起算；届满日 24:00 截止（刑事诉讼法第105条）。")


def _compute_arrest_review(start, now, opts, nodes, notes):
    """检察院审查批准逮捕：接到提请批准逮捕书后 7 日以内（刑诉法第 91 条）。"""
    nodes.append(build_node(
        "审查批准逮捕决定期限（接到提请批准逮捕书后 7 日）",
        "刑事诉讼法第91条",
        days_deadline(start, 7),
        now,
        days=7,
    ))
    notes.append("起算点为人民检察院收到（接到）提请批准逮捕书之日，起算当日不计入。")


def _compute_investigation_custody(start, now, opts, nodes, notes):
    """逮捕后侦查羁押期限（刑诉法第 156、158、159 条），按阶次逐级累加。"""
    stage_raw = opts.get("stage", 1)
    if isinstance(stage_raw, str) and stage_raw.strip().lower() in ("max", "all"):
        stage = 4
    else:
        stage = _to_int(stage_raw if stage_raw is not None else 1, "stage")
    if stage < 1 or stage > 4:
        raise ValueError("stage 取值范围为 1-4（或 max）")

    for st, months, name, basis in CUSTODY_STAGES[:stage]:
        nodes.append(build_node(
            name,
            basis,
            months_deadline(start, months),
            now,
            stage=st,
            cumulative_months=months,
        ))
    notes.append("各延长阶次均以前一阶次期限届满且仍不能侦查终结为前提，并须经相应检察院批准或决定。")
    notes.append("期间以月计算，自起算日对应日至下月同日为一个月；下月无同日的以该月最后一日为届满日。")


def _compute_bail(start, now, opts, nodes, notes):
    """取保候审最长 12 个月（刑诉法第 79 条）。"""
    nodes.append(build_node(
        "取保候审最长期限（12 个月）",
        "刑事诉讼法第79条",
        months_deadline(start, 12),
        now,
        months=12,
    ))
    notes.append("取保候审最长不得超过 12 个月，期限届满应当及时解除并退还保证金或解除保证义务。")


def _compute_residential(start, now, opts, nodes, notes):
    """监视居住最长 6 个月（刑诉法第 79 条）。"""
    nodes.append(build_node(
        "监视居住最长期限（6 个月）",
        "刑事诉讼法第79条",
        months_deadline(start, 6),
        now,
        months=6,
    ))
    notes.append("监视居住最长不得超过 6 个月，期限届满应当及时解除。")


def _compute_administrative_detention(start, now, opts, nodes, notes):
    """行政拘留（简化口径）：一般 10 日以内，合并执行不超过 20 日。"""
    days = _to_int(opts.get("days") if opts.get("days") is not None else 10, "days")
    if days < 1:
        raise ValueError("days 必须为正整数")
    nodes.append(build_node(
        "行政拘留期限（%d 日）" % days,
        "治安管理处罚法",
        days_deadline(start, days),
        now,
        days=days,
    ))
    if days > 10:
        notes.append("单次行政拘留超过 10 日（一般口径），请核对现行《治安管理处罚法》对应条款与裁量基准。")

    combined = opts.get("combined_days")
    if combined is not None:
        combined_days = _to_int(combined, "combined_days")
        if combined_days < 1:
            raise ValueError("combined_days 必须为正整数")
        exceeds = combined_days > 20
        nodes.append(build_node(
            "合并执行期限（%d 日，法定上限 20 日）" % combined_days,
            "治安管理处罚法（合并执行不超过20日）",
            days_deadline(start, combined_days),
            now,
            days=combined_days,
            exceeds_limit=exceeds,
        ))
        if exceeds:
            notes.append("警告：合并执行期限 %d 日已超过 20 日法定上限。" % combined_days)
    notes.append("行政拘留期限以处罚决定书载明的起止日期为准；本脚本按“次日起算”口径估算。")


_HANDLERS = {
    "summons": _compute_summons,
    "continued_interrogation": _compute_continued_interrogation,
    "criminal_detention": _compute_criminal_detention,
    "arrest_review": _compute_arrest_review,
    "investigation_custody": _compute_investigation_custody,
    "bail_pending_trial": _compute_bail,
    "residential_surveillance": _compute_residential,
    "administrative_detention": _compute_administrative_detention,
}


# ---------------------------------------------------------------------------
# 对外接口
# ---------------------------------------------------------------------------

def compute(measure, start_datetime, **opts):
    """计算指定强制措施/办案环节的期限。

    参数：
        measure: 措施名称（英文 key 或中文别名），如 criminal_detention / 刑事拘留。
        start_datetime: 起算时间，ISO 字符串或 datetime。
        opts:
            now: 当前时间（ISO 字符串或 datetime），缺省为本机当前时间。
            extend: 刑事拘留延长日数（0-4）。
            case_type: 刑事拘留重大嫌疑分子类型 liucuan/duoci/jiehuo。
            severe: 传唤拘传是否存在特别重大复杂、需拘留逮捕情形。
            approved: 继续盘问是否经批准延长。
            stage: 侦查羁押阶次 1-4 或 "max"。
            days / combined_days: 行政拘留单次 / 合并执行天数。
            holidays: 扩展预留参数（当前不参与计算，仅给出提示）。

    返回：dict（结构见模块文档与 SKILL.md）。
    """
    key = normalize_measure(measure)
    start = parse_datetime(start_datetime, "start_datetime")
    opts = dict(opts)
    now_raw = opts.get("now")
    now = parse_datetime(now_raw, "now") if now_raw is not None else datetime.now().replace(microsecond=0)

    nodes = []
    notes = []
    _HANDLERS[key](start, now, opts, nodes, notes)

    if opts.get("holidays"):
        notes.append("本版本按自然日计算，holidays 参数已预留但未参与计算（节假日顺延需另行确认）。")

    final = nodes[-1]
    return {
        "measure": key,
        "measure_name": MEASURE_NAMES[key],
        "start": fmt_dt(start),
        "now": fmt_dt(now),
        "nodes": nodes,
        "final_deadline": final["deadline"],
        "remaining_hours": final["remaining_hours"],
        "overdue": final["overdue"],
        "alert": final["alert"],
        "alert_label": final["alert_label"],
        "notes": notes,
        "disclaimer": DISCLAIMER,
    }


# ---------------------------------------------------------------------------
# 文本表格渲染
# ---------------------------------------------------------------------------

def _display_width(text):
    """计算字符串在等宽终端中的显示宽度（中文/全角按 2 计）。"""
    width = 0
    for ch in text:
        width += 2 if ord(ch) > 0x2E7F else 1
    return width


def _pad(text, width):
    """按显示宽度右侧补空格。"""
    text = str(text)
    pad = width - _display_width(text)
    return text + (" " * pad if pad > 0 else "")


def _wrap_cjk(text, width):
    """按显示宽度折行，返回行列表。"""
    lines, cur, cur_w = [], "", 0
    for ch in str(text):
        w = 2 if ord(ch) > 0x2E7F else 1
        if cur_w + w > width and cur:
            lines.append(cur)
            cur, cur_w = "", 0
        cur += ch
        cur_w += w
    if cur:
        lines.append(cur)
    return lines or [""]


def format_table(result):
    """将 compute() 结果渲染为人类可读表格文本。"""
    headers = ["节点", "法条依据", "截止时间", "剩余(小时)", "状态/预警"]
    col_widths = [38, 26, 20, 12, 18]

    def status_text(node):
        if node["overdue"]:
            return "已超期(%.2fh)" % abs(node["remaining_hours"])
        return node["alert_label"]

    rows = []
    for n in result["nodes"]:
        row = [
            n["node"],
            n["basis"],
            n["deadline"],
            "%.2f" % n["remaining_hours"],
            status_text(n),
        ]
        rows.append(row)

    out = []
    line_width = sum(col_widths) + 4 * 3
    border = "+" + "+".join("-" * (w + 2) for w in col_widths) + "+"

    def emit_row(cells):
        wrapped = [_wrap_cjk(c, w) for c, w in zip(cells, col_widths)]
        height = max(len(x) for x in wrapped)
        for i in range(height):
            parts = []
            for j, w in enumerate(col_widths):
                content = wrapped[j][i] if i < len(wrapped[j]) else ""
                parts.append(" " + _pad(content, w) + " ")
            out.append("|" + "|".join(parts) + "|")

    out.append("办案期限计算结果：" + result["measure_name"])
    out.append("起算时间：%s    当前时间：%s" % (result["start"], result["now"]))
    out.append(border)
    emit_row(headers)
    out.append("+" + "+".join("=" * (w + 2) for w in col_widths) + "+")
    for row in rows:
        emit_row(row)
        out.append(border)
    out.append("最终截止：%s    剩余：%.2f 小时    是否超期：%s    预警：%s (%s)" % (
        result["final_deadline"], result["remaining_hours"],
        "是" if result["overdue"] else "否", result["alert_label"], result["alert"]))
    if result.get("notes"):
        out.append("说明：")
        for note in result["notes"]:
            for ln in _wrap_cjk("- " + note, line_width):
                out.append(ln)
    out.append("免责声明：" + result["disclaimer"])
    return "\n".join(out)


# ---------------------------------------------------------------------------
# 命令行入口
# ---------------------------------------------------------------------------

def build_parser():
    parser = argparse.ArgumentParser(
        prog="deadline.py",
        description="中国刑事办案期限计算（仅作辅助参考，不构成法律意见；以现行法律法规为准）",
    )
    parser.add_argument("--measure", required=True,
                        help="措施类型：summons / continued_interrogation / criminal_detention / "
                             "arrest_review / investigation_custody / bail_pending_trial / "
                             "residential_surveillance / administrative_detention（也支持中文名）")
    parser.add_argument("--start", required=True, help="起算时间，ISO 格式如 2026-12-10T09:00:00")
    parser.add_argument("--now", default=None, help="当前时间（默认本机时间），ISO 格式")
    parser.add_argument("--extend", type=int, default=0, help="刑事拘留延长日数（0-4，仅 criminal_detention）")
    parser.add_argument("--case-type", default=None,
                        help="刑事拘留重大嫌疑分子类型：liucuan（流窜作案）/duoci（多次作案）/jiehuo（结伙作案）")
    parser.add_argument("--severe", action="store_true", help="传唤/拘传：案情特别重大复杂，需拘留、逮捕（24 小时）")
    parser.add_argument("--approved", action="store_true", help="继续盘问：经县级以上公安机关批准延长至 48 小时")
    parser.add_argument("--stage", default="1", help="逮捕后侦查羁押阶次 1-4 或 max（默认 1）")
    parser.add_argument("--days", type=int, default=None, help="行政拘留单次天数（默认 10）")
    parser.add_argument("--combined-days", type=int, default=None, help="行政拘留合并执行天数（上限 20）")
    parser.add_argument("--holidays", default=None, help="扩展预留：节假日列表（当前不参与计算）")
    parser.add_argument("--format", choices=["json", "table", "both"], default="both",
                        help="输出格式：json / table / both（默认 both）")
    return parser


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)

    opts = {
        "now": args.now,
        "extend": args.extend,
        "case_type": args.case_type,
        "severe": args.severe,
        "approved": args.approved,
        "stage": args.stage,
    }
    if args.days is not None:
        opts["days"] = args.days
    if args.combined_days is not None:
        opts["combined_days"] = args.combined_days
    if args.holidays:
        opts["holidays"] = args.holidays

    try:
        result = compute(args.measure, args.start, **opts)
    except ValueError as exc:
        print(json.dumps({"error": str(exc)}, ensure_ascii=False), file=sys.stderr)
        return 2

    if args.format in ("json", "both"):
        print(json.dumps(result, ensure_ascii=False, indent=2))
    if args.format == "both":
        print()
    if args.format in ("table", "both"):
        print(format_table(result))
    return 0


if __name__ == "__main__":
    sys.exit(main())
