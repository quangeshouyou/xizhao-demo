# -*- coding: utf-8 -*-
"""build_defense.py - 生成「犀照 · 刑侦全流程 AI 办案中枢」DEMO 答辩演示文稿（22 页 16:9 深空科技风）。

复用 介绍PPT/tools 下的 deck_lib / deck_ext 设计系统与真实截图资源（只读引用，不修改原文件）。
运行：python build_defense.py
输出：../defense.pptx
"""
import os
import sys
import math
from pptx.util import Inches, Pt
from pptx.enum.shapes import MSO_SHAPE
from pptx.enum.dml import MSO_LINE_DASH_STYLE

INTRO_TOOLS = r'E:\yixiang\犀照_完整交付\介绍PPT\tools'
if INTRO_TOOLS not in sys.path:
    sys.path.insert(0, INTRO_TOOLS)
import deck_lib as L
import deck_ext as E
from deck_lib import (add_rect, add_card, add_text, add_line, add_pill, add_icon, add_picture,
                      CYAN, BLUE, VIOLET, AMBER, GREEN, ROSE, PINK, WHITE, TEXT, SEC, MUTED, DIM,
                      CARD, CARD2, LINE, BG, SW, SH, ML, MR, CW, ASSETS)

HERE = os.path.dirname(os.path.abspath(__file__))
PRES_DIR = os.path.dirname(HERE)
OUT_PPTX = os.path.join(PRES_DIR, 'defense.pptx')

# 页脚总页数（运行时覆盖 deck_ext 的默认值，不改动原文件）
E.PAGE_TOTAL = 22

SOFT = (224, 236, 252)   # 浅色正文
CHIP_BG = 0.10


# ===========================================================================
# 本地辅助
# ===========================================================================
def foot(slide, page):
    """答辩册统一页脚：左品牌 / 中口号 / 右页码 NN / 22。"""
    add_text(slide, ML, 7.16, 4.2, 0.2, '犀照 XIZHAO · DEMO 答辩 2026', size=7.8, color=(100, 124, 160), anchor='m')
    add_text(slide, SW / 2 - 2.4, 7.16, 4.8, 0.2, '一次采集 · 三级增强 · 智体共生 · 创新无限', size=7.8,
             color=(100, 124, 160), align='c', anchor='m')
    add_text(slide, SW - MR - 1.6, 7.14, 1.6, 0.22,
             [{'runs': [{'text': f'{page:02d}', 'size': 9.5, 'bold': True, 'color': CYAN},
                        {'text': f' / {E.PAGE_TOTAL:02d}', 'size': 8.2, 'color': (110, 136, 174)}]}],
             align='r', anchor='m')


def content(prs, section, page, overline, title, subtitle=None, bg='bg_content.png', title_size=25.5):
    """统一内容页：背景 + 页眉 + 页脚（NN / 22）+ 标题区。"""
    s = L.new_slide(prs, bg)
    E.header(s, section)
    foot(s, page)
    L.add_title(s, overline, title, subtitle, title_size=title_size, subtitle_size=10.6, y=0.80)
    return s


def chip(slide, x, y, w, h, text, color=CYAN, size=8.1, fill_alpha=0.10, line_alpha=0.30,
         text_color=None, bold=False, radius=0.22):
    add_rect(slide, x, y, w, h, fill=color, fill_alpha=fill_alpha, line=color, line_alpha=line_alpha,
             line_w=0.6, radius=radius)
    add_text(slide, x + 0.04, y, w - 0.08, h, text, size=size, color=text_color or WHITE, bold=bold,
             align='c', anchor='m', line_spacing=1.0)


def cap_real(slide, x, y, w, text, size=8.2):
    """「▲ 真实界面 · 」截图说明。"""
    E.caption(slide, x, y, w,
              [{'runs': [{'text': '▲ 真实界面 · ', 'size': size, 'bold': True, 'color': CYAN},
                         {'text': text, 'size': size, 'color': MUTED}]}])


def label(slide, x, y, w, text, color=CYAN, size=8.6):
    add_text(slide, x, y, w, 0.24, text, size=size, color=color, bold=True, anchor='m', spc=30)


# ===========================================================================
# 01 封面
# ===========================================================================
def s01_cover(prs, page):
    s = L.new_slide(prs, 'bg_cover.png')
    s.shapes.add_picture(E.LOGO, Inches(0.85), Inches(0.56), Inches(0.58), Inches(0.58))
    add_text(s, 0.85 + 0.70, 0.60, 3.4, 0.34,
             [{'runs': [{'text': '犀照 ', 'size': 19, 'bold': True, 'color': WHITE},
                        {'text': 'XIZHAO', 'size': 12, 'bold': True, 'color': CYAN, 'spc': 120}]}], anchor='m')
    add_text(s, 0.85 + 0.70, 0.92, 3.6, 0.22, '刑侦全流程 AI 办案中枢 · DEMO 答辩', size=8.2, color=MUTED, anchor='m')

    add_text(s, 0.85, 1.42, 4.6, 0.24, 'DEMO DEFENSE  ·  首届 openJiuwen 智能体创新大赛', size=8.6, color=CYAN,
             bold=True, spc=90, anchor='m')
    add_text(s, 0.85, 1.70, 4.7, 1.02,
             [{'runs': [{'text': '犀照', 'size': 60, 'bold': True, 'color': WHITE},
                        {'text': '  7.0.2', 'size': 25, 'bold': True, 'color': CYAN}]}],
             anchor='b', line_spacing=1.0)
    add_text(s, 0.85, 2.80, 4.7, 0.44, '刑侦全流程 AI 办案中枢', size=25, color=WHITE, bold=True, anchor='m')
    add_text(s, 0.85, 3.32, 4.6, 0.66,
             [{'runs': [{'text': '一次采集，三级增强。', 'size': 16, 'bold': True, 'color': (198, 230, 255)}]},
              {'runs': [{'text': '让每一份证据被看见，让每一次研判有据可依。', 'size': 16, 'bold': True,
                         'color': (198, 230, 255)}]}],
             line_spacing=1.22)
    E.pill_row(s, 0.85, 4.14, [('设备互联赛道', CYAN), ('Windows + 鸿蒙电脑双后端', BLUE),
                               ('闻简 · HarmonyOS', VIOLET), ('openJiuwen 生态适配', AMBER)],
               size=8.2, h=0.28, gap=0.09, max_w=4.55)
    stats = [('18', '', '业务 Agent', CYAN), ('17', '', '现场采集工具', VIOLET),
             ('161', '', '本地 API 路由', BLUE), ('1202', '', '自动化断言', GREEN)]
    for i, (n, u, lb, col) in enumerate(stats):
        E.stat_card(s, 0.85 + i * 1.105, 5.00, 1.02, 0.92, n, u, lb, color=col, num_size=21, label_size=7.0)
    add_text(s, 0.85, 6.12, 4.65, 0.24, '参赛团队：犀照_刑侦全流程AI办案中枢　·　2026.12', size=9.4, color=WHITE, bold=True, anchor='m')
    add_text(s, 0.85, 6.40, 4.65, 0.24, '数据支持：威海市临港经济技术开发区分局', size=8.0, color=MUTED, anchor='m')
    add_text(s, 0.85, 6.66, 4.65, 0.22, 'GitHub 仓库：https://github.com/quangeshouyou/xizhao-demo', size=7.6,
             color=(140, 190, 240), anchor='m')

    E.img(s, 'hero_cover.png', 5.40, 1.36, w=7.68)
    add_text(s, 5.40, 5.96, 7.68, 0.24,
             [{'runs': [{'text': '真实界面：', 'size': 8.0, 'bold': True, 'color': CYAN},
                        {'text': '桌面端 · 智能助手工作台（左）  ×  闻简 · 会议首页（右）', 'size': 8.0, 'color': MUTED}]}],
             align='r', anchor='m')
    add_text(s, 5.40, 6.32, 7.68, 0.24, '一次采集 三级增强　·　本地优先 · 可审计 · 可回滚 · 人工复核', size=8.4,
             color=MUTED, align='r', anchor='m')
    foot(s, page)
    E.notes(s, '各位评委老师好，我们是 犀照_刑侦全流程AI办案中枢，作品是「犀照 · 刑侦全流程 AI 办案中枢」，参加设备互联赛道。'
               '一句话概括我们的复赛作品：一次采集，三级增强——闻简负责第一视角的现场采集与端侧重建，犀照桌面端负责多 Agent 集群推理、审查与文书产出。'
               '本次 DEMO 是真实可运行的 v7.0.2：Windows 与鸿蒙电脑双后端、161 条本地 API 路由、86 张业务表、18 个业务 Agent，并已完成 openJiuwen 生态适配桥；并提供现场 3D 户型图与区域匹配、统一语义智能层、主动建议与动态现场还原。')


# ===========================================================================
# 02 内容导览
# ===========================================================================
def s02_agenda(prs, page):
    s = content(prs, '内容导览 · AGENDA', page, 'AGENDA · 内容导览',
                '内容导览：二十二页，四大板块讲完「一次采集、三级增强」的完整闭环',
                '从真实痛点与创意出发 → 系统与能力 → openJiuwen 生态使用与贡献 → 演示路径、部署稳定性、创新边界与成效')
    cards = [
        ('01', '痛点与创意', 'CYAN', 'spark', 'v',
         '「一次采集，三级增强」的核心创意；来自基层一线的真实痛点；DEMO 可复现路径、可量化指标与如实的工程边界。',
         'P03–04 · P18'),
        ('02', '系统与能力', 'BLUE', 'server', 'b',
         '闻简 HarmonyOS + 犀照双后端；4 端口 161 路由 · 86 表；18 Agent 蜂群与治理；户型匹配 / 语义智能层 / 主动建议 / 动态还原；20 项测试 1202 断言。',
         'P05–13 · P19'),
        ('03', 'openJiuwen 生态使用', 'VIOLET', 'network', 'b',
         '双运行时真实运行：openJiuwen agent-core 0.1.23 ReActAgent（2.3s / 100.5s）+ JiuwenSwarm（workswarm 0.2.10）集群模式 7 成员 / 7 任务 → 67.4 KB 六维审查报告；适配桥把 4 端口能力封装为工具与 Skill。',
         'P15'),
        ('04', '生态贡献与成效', 'GREEN', 'cube', 'g',
         'Agentic Hub 六类资产 8 项已发布上线；社区 5 Issue + 3 PR（GitHub + GitCode 双平台）；创新边界与量化成效。',
         'P16–17 · P20–21'),
    ]
    cmap = {'CYAN': CYAN, 'BLUE': BLUE, 'VIOLET': VIOLET, 'GREEN': GREEN}
    cw, chh = 5.90, 1.62
    for i, (num, title, colname, ic, sfx, desc, pages) in enumerate(cards):
        col = cmap[colname]
        ci, ri = i % 2, i // 2
        x = ML + ci * (cw + 0.29)
        y = 1.92 + ri * (chh + 0.16)
        add_card(s, x, y, cw, chh, fill=CARD, fill_alpha=0.62, line=col, line_alpha=0.25, radius=0.10, line_w=0.7)
        add_rect(s, x, y, 0.055, chh, fill=col, fill_alpha=0.9, line=None, radius=0.5)
        add_text(s, x + 0.20, y + 0.20, 1.30, 0.64,
                 [{'runs': [{'text': num, 'size': 36, 'bold': True, 'color': col}]}], anchor='m', line_spacing=1.0)
        add_text(s, x + 0.22, y + 0.92, 1.25, 0.22, '板块 / PART', size=7.4, color=MUTED, anchor='m', spc=30)
        E.vline(s, x + 1.60, y + 0.22, y + chh - 0.22, color=LINE, alpha=0.22)
        add_text(s, x + 1.76, y + 0.16, 3.55, 0.34, title, size=14.5, color=WHITE, bold=True, anchor='m')
        add_text(s, x + cw - 2.00, y + 0.18, 1.90, 0.26, pages, size=8.4, color=col, bold=True, align='r', anchor='m')
        add_text(s, x + 1.76, y + 0.54, cw - 1.90, 0.98, desc, size=8.7, color=SEC, line_spacing=1.24)
        E.icon_tile(s, x + cw - 0.74, y + chh - 0.74, 0.56, ic, sfx, color=col)

    by = 5.50
    add_card(s, ML, by, CW, 0.56, fill=CYAN, fill_alpha=0.07, line=CYAN, line_alpha=0.28, radius=0.14, line_w=0.7)
    add_rect(s, ML + 0.02, by + 0.08, 0.06, 0.40, fill=CYAN, fill_alpha=0.95, line=None, radius=0.5)
    add_text(s, ML + 0.24, by, CW - 0.42, 0.56, [
        {'runs': [{'text': '答辩主线　', 'size': 9.0, 'bold': True, 'color': CYAN},
                  {'text': 'P01 封面 → P03–04 痛点与创意 → P05–13 系统与十二项能力 → P15 openJiuwen 使用 → '
                           'P16–17 生态贡献 → P18–21 DEMO · 稳定性 · 创新边界 · 成效 → P22 结束',
                   'size': 8.8, 'color': SOFT}]}], anchor='m')
    E.pill_row(s, ML, 6.24, [('全册 22 页', CYAN), ('建议答辩 12 分钟', BLUE), ('界面截图均来自真实环境', GREEN),
                             ('示例数据仅用于演示', AMBER)], size=8.4, h=0.30, gap=0.10, max_w=CW)
    add_text(s, ML, 6.68, CW, 0.24,
             '讲解可关注：真实可运行的 DEMO · 真机截图 · 可量化测试（20 项 / 1202 断言）· 如实的工程边界 · openJiuwen 工具与 Skill 封装',
             size=8.2, color=MUTED, align='c', anchor='m')
    E.notes(s, '先浏览全册结构：P03–04 讲痛点与「一次采集、三级增强」的创意，P18 是 DEMO 演示路径；'
               'P05–13 讲双后端架构与十二项能力，P19 讲部署与稳定性；P15 讲 openJiuwen 生态使用，'
               'P16–17 讲生态贡献；P20–21 讲创新边界与量化成效。全册 22 页，建议 12 分钟讲完。')


# ===========================================================================
# 03 背景与真实痛点
# ===========================================================================
def s03_pain(prs, page):
    s = content(prs, '背景 · REAL PAIN POINTS', page, 'BACKGROUND · 背景与真实痛点',
                '背景与真实痛点：基层刑侦的六个卡点',
                '案件多、环节长、规范严 —— 与威海市临港经济技术开发区分局一线民警共同梳理的真实痛点')
    pains = [
        ('layers', 'b', BLUE, '信息孤岛',
         '现场照片、笔录、监控、电子数据分散在各处，线索难汇聚、难关联，串并案靠手工比对。'),
        ('mic', 'v', VIOLET, '笔录与会议耗时',
         '会议审讯靠人工记录，漏项多、整理慢；纪要与待办要二次誊抄，无法回溯原话。'),
        ('doc', 'a', AMBER, '卷宗瑕疵',
         '程序、证据、期限、文书、一致性、七何要素六大维度靠人眼复核，瑕疵常到移送才暴露。'),
        ('clock', 'r', ROSE, '期限风险',
         '拘留、传唤、法定期限节点多，节假日与调休叠加，超期风险全靠人盯、靠表记。'),
        ('seal', 'c', CYAN, '证据链与合规',
         '哈希、封签、时间戳、OFD / PDF-A 归档要求高，逐项留痕难，证据链校验费时费力。'),
        ('scan', 'g', GREEN, '现场与研判脱节',
         '现场照片、草图、测量数据回传慢；现场空间与讯问供述、物证位置对不上，研判滞后于现场。'),
    ]
    cw, chh, gx, gy = 3.90, 1.97, 0.195, 0.20
    for i, (ic, sfx, col, title, desc) in enumerate(pains):
        ci, ri = i % 3, i // 3
        x = ML + ci * (cw + gx)
        y = 1.94 + ri * (chh + gy)
        add_card(s, x, y, cw, chh, fill=CARD, fill_alpha=0.62, line=col, line_alpha=0.24, radius=0.10, line_w=0.7)
        E.icon_tile(s, x + 0.22, y + 0.20, 0.56, ic, sfx, color=col)
        add_text(s, x + 0.92, y + 0.18, cw - 1.9, 0.32, title, size=13.5, color=WHITE, bold=True, anchor='m')
        add_text(s, x + 0.92, y + 0.50, cw - 1.15, 0.22, f'PAIN  {i + 1:02d}', size=7.4, color=col, bold=True,
                 anchor='m', spc=60)
        add_pill(s, x + cw - 0.80, y + 0.22, 0.60, 0.24, '痛点', color=ROSE, size=7.4, fill_alpha=0.12)
        add_text(s, x + 0.24, y + 0.92, cw - 0.48, chh - 1.02, desc, size=9.2, color=SEC, line_spacing=1.28)
    y = 6.14
    add_card(s, ML, y, CW, 0.74, fill=CYAN, fill_alpha=0.07, line=CYAN, line_alpha=0.28, radius=0.14, line_w=0.7)
    add_rect(s, ML + 0.02, y + 0.10, 0.06, 0.54, fill=CYAN, fill_alpha=0.95, line=None, radius=0.5)
    add_text(s, ML + 0.26, y, CW - 0.4, 0.74,
             [{'runs': [{'text': '六个卡点指向同一个答案：', 'size': 11.0, 'bold': True, 'color': CYAN},
                        {'text': '让 AI 接手搬运、誊抄与初筛，把判断与责任留给办案人 —— 数据支持：威海市临港经济技术开发区分局。',
                         'size': 10.2, 'color': SOFT}]}],
             anchor='m', line_spacing=1.1)
    E.notes(s, '我们的痛点不是坐在办公室里想出来的，而是与威海市临港经济技术开发区分局一线民警一起梳理的六个真实卡点：'
               '信息孤岛、笔录与会议耗时、卷宗瑕疵、期限风险、证据链合规，以及现场与研判脱节。'
               '它们共同说明一件事：办案人把大量时间花在搬运、誊抄和肉眼初筛上。所以我们坚持 AI 只做辅助，把判断留给办案人。')


# ===========================================================================
# 04 核心创意：一次采集，三级增强
# ===========================================================================
def s04_idea(prs, page):
    s = content(prs, '核心创意 · CORE IDEA', page, 'CORE IDEA · 一次采集，三级增强',
                '核心创意：一次采集，三级增强',
                '第一视角感知 → 端侧 3DGS 重建 → 桌面 · 多 Agent 推理：一次现场采集，三级能力增强', title_size=26)
    stages = [
        ('01', '第一视角感知', 'FIRST-PERSON SENSING', 'phone', 'c', CYAN,
         ['现场照相 · 组照引导（方位 / 概貌 / 中心 / 细目）',
          '手绘草图 · 标尺测量 · 现场任务卡',
          '语义语音 / 手势 / 摄像头主动能力'],
         '采集端 · 闻简 HarmonyOS'),
        ('02', '端侧 3DGS 重建', 'ON-DEVICE 3DGS', 'cube', 'v', VIOLET,
         ['SpatialReconKit 端侧 3DGS 扫描，本地重建',
          '空间标注 X/Y 坐标 + 类别 + 关联证据',
          '协同扫描 · 加密离线队列，回连即上报'],
         '端侧 · HarmonyOS'),
        ('03', '多 Agent 集群推理', 'MULTI-AGENT SWARM', 'network', 'b', BLUE,
         ['18 个业务 Agent · 编排 DAG · 共享黑板',
          '知识图谱 · 卷宗六维审查 · 串并案',
          '取证 / OCR / 声纹 / 入库解析 · 提案确认'],
         '推理端 · 犀照双后端'),
    ]
    cw = 3.83
    for i, (num, title, en, ic, sfx, col, bullets, tag) in enumerate(stages):
        x = ML + i * (cw + 0.30)
        y, h = 1.94, 2.62
        add_card(s, x, y, cw, h, fill=CARD, fill_alpha=0.66, line=col, line_alpha=0.30, radius=0.10, line_w=0.8)
        add_rect(s, x, y, cw, 0.035, fill=col, fill_alpha=0.85, line=None, radius=0.5)
        E.num_badge(s, x + 0.16, y + 0.16, 0.42, num, color=col, size=9.5)
        E.icon_tile(s, x + cw - 0.66, y + 0.14, 0.50, ic, sfx, color=col)
        add_text(s, x + 0.16, y + 0.68, cw - 0.3, 0.36, title, size=14.5, color=WHITE, bold=True, anchor='m')
        add_text(s, x + 0.16, y + 1.04, cw - 0.3, 0.2, en, size=7.2, color=col, bold=True, anchor='m', spc=60)
        add_text(s, x + 0.18, y + 1.30, cw - 0.34, 0.86,
                 '\n'.join('· ' + b for b in bullets), size=8.2, color=SEC, line_spacing=1.28)
        add_pill(s, x + 0.16, y + h - 0.40, E.text_w(tag, 7.4) + 0.30, 0.26, tag, color=col, size=7.4,
                 fill_alpha=0.10, outline_alpha=0.40)
        if i < 2:
            add_line(s, x + cw + 0.03, y + h / 2, x + cw + 0.27, y + h / 2, color=CYAN, width=1.6, alpha=0.85,
                     arrow=True, arrow_size='sm')

    # 左下：开发边界如实说明
    lx, lw, by, bh = ML, 6.00, 4.74, 2.12
    add_card(s, lx, by, lw, bh, fill=AMBER, fill_alpha=0.06, line=AMBER, line_alpha=0.32, radius=0.10, line_w=0.8)
    add_rect(s, lx, by, 0.055, bh, fill=AMBER, fill_alpha=0.9, line=None, radius=0.5)
    E.icon_tile(s, lx + 0.20, by + 0.14, 0.40, 'alert', 'a', color=AMBER)
    add_text(s, lx + 0.72, by + 0.14, lw - 0.9, 0.40, '开发边界 · 如实说明', size=12.5, color=AMBER, bold=True, anchor='m')
    add_text(s, lx + 0.24, by + 0.62, lw - 0.44, 0.98,
             '华为 AI 眼镜 SDK 尚未公开：开发期以闻简手机相机 + FirstPersonSource 抽象接口等价替代「第一视角感知」。'
             '采集层与重建 / 推理层解耦 —— SDK 就绪后，只需在采集层切换数据源，无需改动后端与 Agent。',
             size=8.7, color=SOFT, line_spacing=1.28)
    E.pill_row(s, lx + 0.24, by + 1.66, [('FirstPersonSource 抽象', CYAN), ('手机相机（开发期）', AMBER),
                                         ('华为 AI 眼镜 SDK（公开后接入）', GREEN)],
               size=7.8, h=0.28, gap=0.08, max_w=lw - 0.44)

    # 右下：为什么是三级
    rx, rw = 6.86, 5.85
    add_card(s, rx, by, rw, bh, fill=CARD, fill_alpha=0.58, line=LINE, line_alpha=0.22, radius=0.10, line_w=0.7)
    label(s, rx + 0.20, by + 0.08, rw - 0.4, '为什么是三级 · WHY THREE STAGES')
    rows = [
        ('phone', 'c', CYAN, '采集更轻', '手机即第一视角采集器，不增硬件、不挑现场'),
        ('cube', 'v', VIOLET, '重建在端', '端侧 3DGS 本地重建，现场不联网也能扫'),
        ('server', 'b', BLUE, '推理在桌面', '18 Agent + 86 表本地汇聚，数据不出本机'),
    ]
    for i, (ic, sfx, col, t, d) in enumerate(rows):
        E.inline_row(s, rx + 0.14, by + 0.38 + i * 0.56, rw - 0.28, 0.48, ic, sfx, col, t, d,
                     tsize=9.6, dsize=8.4, isize=0.32)
    E.notes(s, '核心创意就是六个字：一次采集，三级增强。第一级，第一视角感知——闻简把现场照相、组照引导、手绘草图、标尺测量、语音手势都收进手机；'
               '第二级，在手机端用 3DGS 做本地重建与空间标注；第三级，回传桌面后由 18 个业务 Agent 集群推理。'
               '这里我们如实说明一个边界：华为 AI 眼镜的 SDK 尚未公开，开发期我们用手机相机加 FirstPersonSource 抽象接口等价替代，'
               '采集层与后端解耦，SDK 公开后即可切换。')


# ===========================================================================
# 05 总体架构
# ===========================================================================
def s05_arch(prs, page):
    s = content(prs, '架构 · ARCHITECTURE', page, 'ARCHITECTURE · 总体架构',
                '总体架构：闻简 ↔ 犀照双后端 ↔ 4 端口本地服务',
                '本地优先：同一台主机承载 4 个回环 HTTP 服务 · 161 条路由 · 86 张业务表 · 数据不出本机')
    HY, HH = 1.90, 1.04
    # 闻简
    ax, aw = ML, 3.62
    add_card(s, ax, HY, aw, HH, fill=CARD, fill_alpha=0.66, line=AMBER, line_alpha=0.3, radius=0.10, line_w=0.8)
    E.icon_tile(s, ax + 0.14, HY + 0.16, 0.50, 'phone', 'a', color=AMBER)
    add_text(s, ax + 0.74, HY + 0.12, aw - 0.84, 0.30, '闻简 · HarmonyOS App', size=10.6, color=WHITE, bold=True, anchor='m')
    add_text(s, ax + 0.74, HY + 0.42, aw - 0.84, 0.54, '实时会议 · 17 采集工具 · 端侧 3DGS · 加密离线队列 · AI 深度复核',
             size=7.8, color=SEC, line_spacing=1.15)
    # 链路
    bx, bw = 4.38, 4.60
    add_card(s, bx, HY, bw, HH, fill=CYAN, fill_alpha=0.07, line=CYAN, line_alpha=0.3, radius=0.10, line_w=0.7)
    add_text(s, bx + 0.1, HY + 0.10, bw - 0.2, 0.28, '局域网直连 · X-Sync-Token 统一鉴权', size=9.6, color=CYAN,
             bold=True, align='c', anchor='m')
    add_text(s, bx + 0.1, HY + 0.42, bw - 0.2, 0.46, '1 秒增量轮询 /agent/events · 失败退避 1.5s→15s\n离线队列 ≤ 500 条 · 回连自动重试上报',
             size=7.8, color=SEC, align='c', line_spacing=1.2)
    add_line(s, ax + aw + 0.03, HY + HH / 2, bx - 0.03, HY + HH / 2, color=CYAN, width=1.6, alpha=0.85, arrow=True, arrow_size='sm')
    add_line(s, bx + bw + 0.03, HY + HH / 2, 9.07, HY + HH / 2, color=CYAN, width=1.6, alpha=0.85, arrow=True, arrow_size='sm')
    # 犀照双后端
    cx, cww = 9.10, 3.61
    add_card(s, cx, HY, cww, HH, fill=CARD, fill_alpha=0.66, line=BLUE, line_alpha=0.3, radius=0.10, line_w=0.8)
    E.icon_tile(s, cx + 0.14, HY + 0.16, 0.50, 'monitor', 'b', color=BLUE)
    add_text(s, cx + 0.74, HY + 0.12, cww - 0.84, 0.30, '犀照 · 双后端', size=10.6, color=WHITE, bold=True, anchor='m')
    add_text(s, cx + 0.74, HY + 0.42, cww - 0.84, 0.56, 'Windows 10/11（WebView2）\n鸿蒙电脑 2in1（ArkTS + ArkWeb + libxizhao.so）',
             size=7.5, color=SEC, line_spacing=1.15)

    # 分层行
    LX = 1.74
    WID = SW - MR - LX

    def layer_row(y, h, name, en, col):
        add_rect(s, ML, y, 0.055, h, fill=col, fill_alpha=0.9, line=None, radius=0.5)
        add_text(s, ML + 0.12, y + h / 2 - 0.22, 0.98, 0.26, name, size=10.5, color=col, bold=True, anchor='m')
        add_text(s, ML + 0.12, y + h / 2 + 0.03, 0.98, 0.18, en, size=5.8, color=MUTED, bold=True, anchor='m', spc=30)
        add_card(s, LX, y, WID, h, fill=CARD, fill_alpha=0.62, line=col, line_alpha=0.24, radius=0.10, line_w=0.7)

    # 服务层：4 端口
    y, h = 3.04, 0.72
    layer_row(y, h, '服务层', 'SERVICES', CYAN)
    ports = [('8765', '同步服务', '2 条路由'), ('8766', '主 API', '134 条路由'),
             ('8767', '入库 / 取证 / 扫描', '19 条路由'), ('8768', '语音身份', '6 条路由')]
    pw = (WID - 0.24 * 2 - 0.12 * 3) / 4
    for i, (pn, nm, cnt) in enumerate(ports):
        px = LX + 0.24 + i * (pw + 0.12)
        add_rect(s, px, y + 0.11, pw, h - 0.22, fill=CYAN, fill_alpha=0.09, line=CYAN, line_alpha=0.35, radius=0.16, line_w=0.7)
        add_text(s, px + 0.12, y + 0.11, 0.70, h - 0.22,
                 [{'runs': [{'text': pn, 'size': 14.5, 'bold': True, 'color': CYAN}]}], anchor='m')
        add_text(s, px + 0.82, y + 0.13, pw - 0.88, 0.24, nm, size=8.8, bold=True, color=WHITE, anchor='m')
        add_text(s, px + 0.82, y + 0.37, pw - 0.88, 0.2, cnt, size=7.2, color=MUTED, anchor='m')

    # 能力层
    y, h = 3.84, 1.10
    layer_row(y, h, '能力层', 'CAPABILITY', VIOLET)
    caps = ['18 Agent 蜂群 · 编排 DAG · 提案 · 回滚', '知识图谱：节点 / 关系 / 事实 / 冲突', '卷宗六维审查 · 假设空间 · 引用校验',
            '户型图 · 区域匹配 · 动态现场还原', '3DGS 现场重建 · 协同扫描 · 装备网关', '取证插件 APK / PCAP / EVTX / UFDR / 移动取证',
            '合规导出：OFD / PDF-A / 时间戳 / 卷宗包', '语义智能层 83 能力 · 主动建议 · 质控']
    cw4 = (WID - 0.24 * 2 - 0.12 * 3) / 4
    for i, t in enumerate(caps):
        ci, ri = i % 4, i // 4
        chip(s, LX + 0.24 + ci * (cw4 + 0.12), y + 0.13 + ri * 0.44, cw4, 0.38, t, color=VIOLET, size=7.8,
             fill_alpha=0.10, line_alpha=0.32)

    # 治理层
    y, h = 5.02, 0.56
    layer_row(y, h, '治理层', 'HARNESS', AMBER)
    gv = ['RBAC 三角色', 'HMAC 签名', '令牌轮换', '失败限流', '用量预算', '审计哈希链 · 护栏']
    gw = (WID - 0.24 * 2 - 0.09 * 5) / 6
    for i, t in enumerate(gv):
        chip(s, LX + 0.24 + i * (gw + 0.09), y + 0.13, gw, h - 0.26, t, color=AMBER, size=8.0, fill_alpha=0.09, line_alpha=0.32)

    # 数据层
    y, h = 5.66, 0.56
    layer_row(y, h, '数据层', 'DATA', GREEN)
    dw = (WID - 0.24 * 2 - 0.12) / 2
    chip(s, LX + 0.24, y + 0.11, dw, h - 0.22, 'SQLite · 86 张业务表（案件 / 证据 / 文书 / 期限 / 财物 / 审计 / 户型匹配 …）',
         color=GREEN, size=8.4, fill_alpha=0.10)
    chip(s, LX + 0.24 + dw + 0.12, y + 0.11, dw, h - 0.22, 'data\\ 目录：数据库 · 采集文件 · 模型 · 备份（本地优先，不出本机）',
         color=GREEN, size=8.4, fill_alpha=0.10)

    add_text(s, ML, 6.40, CW, 0.34,
             [{'runs': [{'text': '双后端同源：', 'size': 8.6, 'bold': True, 'color': CYAN},
                        {'text': '同一套 C 后端 · 同端口 8765–8768 · 同 API · 同令牌　|　4 个服务 · 161 条 API 路由 · 86 张业务表 · 18 Agent · 17 采集工具',
                         'size': 8.6, 'color': SEC}]}], align='c', anchor='m')
    E.notes(s, '总体架构分四层看。接入层是闻简 HarmonyOS App 与犀照双后端，经 X-Sync-Token 统一鉴权、局域网直连；'
               '服务层是四个本地端口——8765 同步、8766 主 API 134 条路由、8767 入库取证扫描 19 条、8768 语音身份 6 条，合计 161 条；'
               '能力层覆盖 18 Agent 蜂群、图谱、六维审查、3DGS+户型匹配、统一语义层与 83 条能力目录、取证、合规导出与会议审讯；治理层是 RBAC、HMAC、令牌轮换、限流与审计哈希链；底层是 86 张表的 SQLite 与本地 data 目录。'
               'Windows 版与鸿蒙电脑版运行同一套 C 后端，同端口、同 API、同令牌。')


# ===========================================================================
# 06 闻简现场链路
# ===========================================================================
def s06_wenjian_field(prs, page):
    s = content(prs, '闻简 · 现场链路', page, 'WENJIAN · FIELD CAPTURE PIPELINE',
                '闻简现场链路：17 个工具 + 端侧 3DGS + 加密离线队列',
                '4 组 17 个现场采集工具 · SpatialReconKit 端侧重建 · 离线加密队列 · 协同扫描 · 语义语音 / 手势 / 摄像头主动能力',
                bg='bg_right.png')
    ph = 4.62
    phones = [('p_04.png', '现场顶部 · 当前案件与组照引导'),
              ('p_03.png', '现场采集中心 · 工具网格（上）'),
              ('p_05.png', '三维重建 · 端侧 3DGS 扫描入口')]
    for i, (fn, cap) in enumerate(phones):
        x = 0.64 + i * 2.58
        E.img(s, fn, x, 1.86, h=ph)
        E.caption(s, x - 0.1, 1.86 + ph + 0.02, 2.70, cap, size=8.0, align='c')
    add_text(s, ML, 6.78, 8.0, 0.22,
             '组照引导：方位照 / 概貌照 / 中心照 / 细目照，缺项即提示　·　采集件上传前做 SHA-256 与 EXIF / GPS 脱敏',
             size=7.8, color=MUTED, anchor='m')
    rx, rw = 8.56, 4.15
    rows = [
        ('layers', 'c', CYAN, '现场采集中心 · 4 组 17 工具',
         '影像与三维 5 · 识别与文档 3 · 笔录与测量 5 · 录音与辅助 4；组照引导缺项即提示'),
        ('cube', 'v', VIOLET, '端侧 3DGS 重建',
         'SpatialReconKit 本地重建，不联网也能扫；扫描与空间标注（X/Y）同步桌面'),
        ('lock', 'g', GREEN, '加密离线队列',
         '端侧加密存储；离线队列最多 500 条，回连自动重试上报，按 step_id 去重'),
        ('network', 'b', BLUE, '协同扫描',
         '会话 / 加入码 · 多人分片上传后合并融合；空间标注可关联证据与类别'),
        ('gesture', 'a', AMBER, '语义语音 / 手势 / 摄像头',
         '主动触发采集与识别；闻简 Agent 页直连配置，对接犀照 8766 / 8767 端口'),
    ]
    for i, (ic, sfx, col, t, d) in enumerate(rows):
        E.feat_row(s, rx, 1.92 + i * 0.94, rw, 0.86, ic, sfx, col, t, d, tsize=10.2, dsize=7.9, isize=0.44)
    E.notes(s, '这是闻简的现场链路。左边三张是真机截图：现场顶部有当前案件与组照引导，采集中心按 4 组组织 17 个工具，顶部是端侧 3DGS 扫描入口。'
               '右侧五点是关键设计：17 个工具不漏项；3DGS 在端侧本地重建、不联网也能扫；采集件端侧加密、离线队列最多 500 条，回连自动重试；'
               '多人可凭加入码协同扫描、分片融合；还有语义语音、手势与摄像头的主动采集能力。')


# ===========================================================================
# 07 Agent 蜂群
# ===========================================================================
def s07_swarm(prs, page):
    s = content(prs, '犀照 · Agent 蜂群', page, 'XIZHAO · AGENT SWARM',
                '犀照 Agent 蜂群：18 个业务 Agent，像团队一样协同办案',
                '编排器 DAG 调度 · 共享黑板 · 提案确认 · 检查点回滚 · 反思双环（Reflexion）· 智能主动研判 · 护栏（Guardrails）')
    add_text(s, ML, 1.88, 5.9, 0.24, '18 个业务 Agent · 环形协同（示意）', size=8.6, color=CYAN, bold=True,
             anchor='m', spc=30)
    cx, cy, rx, ry = 3.58, 4.42, 2.50, 1.92
    for k, (ex, ey) in enumerate([(0.42, 0.34), (0.0, 0.0), (-0.80, -0.62)]):
        add_rect(s, cx - rx - ex, cy - ry - ey, 2 * (rx + ex), 2 * (ry + ey), fill=None, line=LINE,
                 line_alpha=0.20 if k == 0 else 0.13, line_w=0.8, shape=MSO_SHAPE.OVAL)
    add_rect(s, cx - 0.84, cy - 0.84, 1.68, 1.68, fill=VIOLET, fill_alpha=0.10, line=VIOLET, line_alpha=0.35,
             line_w=0.9, shape=MSO_SHAPE.OVAL)
    add_rect(s, cx - 0.66, cy - 0.66, 1.32, 1.32, fill=CARD2, fill_alpha=0.92, line=CYAN, line_alpha=0.6,
             line_w=1.1, shape=MSO_SHAPE.OVAL)
    add_text(s, cx - 0.66, cy - 0.42, 1.32, 0.34, 'Agent 编排器', size=10.2, color=WHITE, bold=True, align='c', anchor='m')
    add_text(s, cx - 0.66, cy - 0.08, 1.32, 0.22, 'DAG · 主动研判', size=7.6, color=CYAN, bold=True, align='c', anchor='m')
    add_text(s, cx - 0.66, cy + 0.14, 1.32, 0.22, '共享黑板 · 提案', size=7.4, color=SEC, align='c', anchor='m')
    agents = ['接处警', '受立案', '画像', '勘查', '重建', '情报', '视频', '电子数据', '审讯',
              '证据', '资金', '财物', '期限', '文书', '组卷', '监督', '指挥', '培训']
    cols = [CYAN, BLUE, VIOLET]
    for i, nm in enumerate(agents):
        ang = math.radians(-90 + i * 20)
        nx = cx + rx * math.cos(ang)
        ny = cy + ry * math.sin(ang)
        col = cols[i % 3]
        nw, nh = 0.86, 0.30
        add_rect(s, nx - nw / 2, ny - nh / 2, nw, nh, fill=CARD, fill_alpha=0.92, line=col, line_alpha=0.55,
                 line_w=0.8, radius=0.5)
        add_text(s, nx - nw / 2, ny - nh / 2, nw, nh, nm, size=7.8, color=WHITE, bold=True, align='c', anchor='m')
    add_text(s, ML, 6.55, 5.92, 0.34,
             '接处警 · 受立案 · 画像 · 勘查 · 重建 · 情报 · 视频 · 电子数据 · 审讯 · 证据 · 资金 · 财物 · 期限 · 文书 · 组卷 · 监督 · 指挥 · 培训',
             size=7.2, color=MUTED, align='c', anchor='m')

    rx0, rw = 6.86, 5.85
    feats = [
        ('network', 'b', VIOLET, '黑盒与共享黑板', '每个 Agent 的结论摘要写入共享黑板，后继 Agent 自动带入最近 8 条结论，协同不重复推理'),
        ('shield', 'c', CYAN, '提案 · 检查点 · 回滚', '写操作不直接执行：先产出提案，人工确认前保存检查点，可按 run 一键回滚'),
        ('spark', 'v', VIOLET, '反思双环 · Reflexion', '执行环 + 反思环：对关键问题多轮「起草—评审—修订」，迭代与最终稿落库可追责'),
        ('flow', 'b', BLUE, 'DAG 调度 · 主动研判 · 断点续跑', '约 2 分钟按态势快照指纹去重，由 DeepSeek 决策提醒/推送/触发编排；步骤级状态机与检查点，中断可续跑'),
        ('list', 'a', AMBER, '护栏 · 用量与预算', 'Guardrails 规则可开关、按严重级提示不阻断；token 记账与预算熔断，评测回放可查'),
    ]
    for i, (ic, sfx, col, t, d) in enumerate(feats):
        E.feat_row(s, rx0, 1.94 + i * 0.94, rw, 0.86, ic, sfx, col, t, d, tsize=10.8, dsize=8.3, isize=0.46)
    E.notes(s, 'Agent 蜂群是犀照的「大脑团队」：18 个业务 Agent 由编排器用 DAG 调度，结论写入共享黑板。'
               '最关键的是写操作不静默：先出提案，人工确认前存检查点，可按 run 回滚。'
               '反思双环让关键问题多轮起草、评审、修订；智能主动研判大脑约 2 分钟一次：态势无变化不调用大模型，带安静时段、冷却与每小时上限闸门；并提供节点级主动建议；护栏与用量预算在关键步骤缺失、长时间无进展时提示但不阻断。')


# ===========================================================================
# 08 智能会议与审讯
# ===========================================================================
def s08_meeting(prs, page):
    s = content(prs, '犀照 · 智能会议与审讯', page, 'XIZHAO · MEETING & INTERROGATION',
                '智能会议与审讯：豆包流式转写，14 项质控规则守住笔录底线',
                '会议音轨一键提取转写 → 纪要 v1 实时生成 → 多格式导出 → 审讯质控告警 → AI 深度复核')
    E.img(s, 'd_22.png', ML, 1.95, w=6.36)
    E.caption(s, ML, 5.88, 6.36,
              [{'runs': [{'text': '▲ 真实界面 · ', 'size': 8.2, 'bold': True, 'color': CYAN},
                         {'text': '会议 / 审讯详情：转写摘录 · 会议音轨提取 · 审讯质控告警', 'size': 8.2, 'color': MUTED}]}])
    E.pill_row(s, ML, 6.24, [('AI 深度复核 /agent/reflect', VIOLET), ('转写摘录 3 条（示例）', CYAN),
                             ('质控告警 0 条（示例）', GREEN), ('音轨提取 支持音视频', BLUE)],
               size=8.2, h=0.30, gap=0.09, max_w=6.36)
    rx, rw = 7.26, 5.45
    E.img(s, 'd_15.png', rx, 1.95, w=rw)
    h = rw * 1048.0 / 1712.0
    E.caption(s, rx, 1.95 + h + 0.03, rw,
              [{'runs': [{'text': '▲ 真实界面 · ', 'size': 8.2, 'bold': True, 'color': CYAN},
                         {'text': '会议 / 审讯列表：6 条会议（讯问、审讯、案情分析会）', 'size': 8.2, 'color': MUTED}]}])
    rows = [
        ('wave', 'c', CYAN, '豆包流式转写', '豆包实时转写 / DeepSeek 分段 / 端侧三引擎 · VAD 切句 · 纠错 · 去重'),
        ('shield', 'g', GREEN, '14 条质控规则', '总计 / 严重 / 警告 / 提示 / 需人工复核 · 只提示不阻断'),
        ('folder', 'v', VIOLET, '纪要与导出', '纪要 v1 实时生成 · 可回溯原话 · Word / PPT / PDF / MD / 视频导出'),
    ]
    y0 = 1.95 + h + 0.36
    for i, (ic, sfx, col, t, d) in enumerate(rows):
        E.inline_row(s, rx, y0 + i * 0.42, rw, 0.37, ic, sfx, col, t, d, tsize=9.2, dsize=8.2, isize=0.28)
    E.notes(s, '会议与审讯模块把「听」变成结构化数据。左侧详情页既能看转写摘录，也能从音频或视频一键提取转写，还能重跑审讯质控。'
               '质控共 14 条规则，按严重级别统计告警，只提示不阻断。闻简端用豆包流式转写做实时会议，点「AI 深度复核」调用 /agent/reflect 多轮修订；'
               '纪要支持 Word、PPT、PDF、Markdown 与讲解视频导出。')


# ===========================================================================
# 09 知识图谱与卷宗六维审查 + 串并案
# ===========================================================================
def s09_graph_review(prs, page):
    s = content(prs, '犀照 · 知识图谱与卷宗审查', page, 'XIZHAO · KNOWLEDGE GRAPH & CASE REVIEW',
                '知识图谱与卷宗六维审查 + 串并案：证据「连得上」，瑕疵「藏不住」',
                '从案件数据自动重建节点与关系；六维审查 + 假设空间 + 引用校验；跨案串并线索放到同一张图上', title_size=24)
    E.img(s, 'd_05.png', ML, 1.95, w=6.00)
    h = 6.00 * 1048.0 / 1712.0
    cap_real(s, ML, 1.95 + h + 0.03, 6.00, '案件全景知识图谱 + 三维现场重建（示例案件：49 节点 · 59 关系边 · 9 类实体）')
    E.feat_row(s, ML, 6.04, 6.00, 0.82, 'graph', 'g', GREEN, '图谱与串并案',
               '搜索 / 重新构建 · 事实带时间有效区间与置信度 · 串并案 / 时空 / 资金 / 通信异常一键分析并生成简报',
               tsize=10.2, dsize=8.0, isize=0.46)
    rx, rw = 6.90, 5.81
    E.img(s, 'd_09.png', rx, 1.95, w=rw)
    h2 = rw * 1048.0 / 1712.0
    cap_real(s, rx, 1.95 + h2 + 0.03, rw, '卷宗工作台 · 六维审查 · 假设空间 · 合规导出（滚动至底部）')
    label(s, rx, 5.80, rw, '卷宗六维审查 · 六个维度逐项过筛')
    dims = ['程序规范', '证据审查', '期限审查', '文书审查', '一致性审查', '七何要素']
    dw = (rw - 2 * 0.10) / 3
    for i, d in enumerate(dims):
        ci, ri = i % 3, i // 3
        chip(s, rx + ci * (dw + 0.10), 6.04 + ri * 0.36, dw, 0.30, d, color=CYAN, size=8.3, fill_alpha=0.11,
             line_alpha=0.38, bold=True, text_color=WHITE)
    add_text(s, rx, 6.74, rw, 0.18,
             '另有：假设空间与反证分析 · AI 结论引用校验 · 串并案线索 · 合规导出（OFD / PDF-A）',
             size=7.2, color=MUTED, anchor='m')
    add_text(s, rx, 6.93, rw, 0.18,
             [{'runs': [{'text': 'AI 智能补正闭环：', 'size': 7.2, 'bold': True, 'color': GREEN},
                        {'text': '问题 → 一键生成补正草稿 / 待办 → 人工确认落库 → 自动复审对比（评分 / 已解决 / 仍存在 / 新增）',
                         'size': 7.2, 'color': SOFT}]}], anchor='m')
    E.notes(s, '左边是案件全景知识图谱：节点与关系从案件数据自动重建，事实带时间有效区间与置信度，冲突交由人工消解；'
               '同一张图上还可以做串并案、时空、资金与通信异常分析，一键生成简报。'
               '右边是卷宗六维审查：程序、证据、期限、文书、一致性、七何要素，再叠加假设空间、引用校验与合规导出，把瑕疵提前暴露在移送之前。'
               '六维审查发现问题后可以一键生成补正文书草稿、补采清单与待办，办案人编辑勾选并确认落库，系统随后自动复审，'
               '给出前后评分对比以及已解决、仍存在、新增问题三类结果，形成发现问题到补正复审的闭环。')


# ===========================================================================
# 10 取证 · OCR · 声纹 · 入库解析
# ===========================================================================
def s10_forensics(prs, page):
    s = content(prs, '犀照 · 取证与解析', page, 'XIZHAO · FORENSICS · OCR · VOICEPRINT · INGEST',
                '取证 · OCR · 声纹 · 入库解析：把多源材料变成结构化证据',
                '5 类电子取证插件 · 逐页 OCR · 卷宗 / 笔录 / 文书全格式入库解析 · 声纹 MFCC 分析与比对')
    E.img(s, 'd_23.png', ML, 1.95, w=6.05)
    h = 6.05 * 1048.0 / 1712.0
    cap_real(s, ML, 1.95 + h + 0.03, 6.05, '电子取证与入库解析工作台：插件选择 · 解析任务 · 结果入库')
    E.pill_row(s, ML, 6.06, [('APK 应用解析', CYAN), ('EVTX 事件日志', BLUE), ('PCAP 流量', VIOLET), ('UFDR 备份', AMBER),
                             ('移动取证', GREEN), ('OCR 逐页识别', CYAN), ('入库解析', BLUE), ('自动场景', VIOLET)],
               size=8.0, h=0.28, gap=0.08, max_w=6.05)
    rx, rw = 6.92, 5.79
    rows = [
        ('cube', 'v', VIOLET, '电子取证 5 类插件',
         'APK 应用解析 · EVTX 事件日志 · PCAP 流量 · UFDR 备份 · 移动取证，提取结果入证据库'),
        ('scan', 'c', CYAN, 'OCR 逐页识别',
         '版面分析 · 表格识别 · 多引擎回退，扫描件与现场照片转可检索文本'),
        ('doc', 'b', BLUE, '入库解析 · 自动场景',
         '卷宗 / 笔录 / 文书全格式结构化；自动识别案件场景并生成目录与线索'),
        ('wave', 'a', AMBER, '声纹分析',
         'MFCC 特征 · 聚类 · 比对报告；语音身份服务 8768 独立端口（6 条路由）'),
    ]
    for i, (ic, sfx, col, t, d) in enumerate(rows):
        E.feat_row(s, rx, 1.94 + i * 1.10, rw, 1.00, ic, sfx, col, t, d, tsize=10.8, dsize=8.4, isize=0.48)
    add_card(s, rx, 6.36, rw, 0.52, fill=GREEN, fill_alpha=0.07, line=GREEN, line_alpha=0.28, radius=0.14, line_w=0.7)
    add_text(s, rx + 0.16, 6.36, rw - 0.3, 0.52,
             [{'runs': [{'text': '原生重写：', 'size': 9.0, 'bold': True, 'color': GREEN},
                        {'text': 'OCR / 入库解析 / 5 类取证插件 / 声纹分析在鸿蒙电脑版全部以原生 C 重写，不依赖 Python',
                         'size': 8.6, 'color': SOFT}]}], anchor='m', line_spacing=1.08)
    E.notes(s, '这一页是取证与解析：5 类电子取证插件——APK、EVTX、PCAP、UFDR 与移动取证；OCR 逐页识别支持版面分析和表格识别；'
               '入库解析把卷宗、笔录、文书全格式结构化，并自动识别案件场景；声纹分析做 MFCC 特征、聚类与比对报告，跑在 8768 语音身份端口。'
               '这些能力在鸿蒙电脑版里全部用原生 C 重写，不依赖 Python。')


# ===========================================================================
# 11 双版本交付
# ===========================================================================
def s11_delivery(prs, page):
    s = content(prs, '交付 · DUAL DELIVERY', page, 'DELIVERY · 双版本交付 7.0.2（Windows + 鸿蒙电脑）',
                '双版本交付：Windows 自包含安装包 + 鸿蒙电脑 HAP',
                '同源 C 后端 · 同端口 8765–8768 · 同 API · 同令牌 —— 闻简可连接任一版本')
    lx, lw = ML, 3.34
    box = os.path.join(ASSETS, 'setup_box.png')
    if os.path.exists(box):
        E.pic(s, box, lx + 0.22, 1.98, w=2.90)
    add_text(s, lx, 4.94, lw, 0.24, '内置运行时 · 离线可装', size=8.6, color=CYAN, bold=True, anchor='m', spc=30)
    E.pill_row(s, lx, 5.24, [('WebView2 Runtime', CYAN), ('鸿蒙 HAP（2in1）', BLUE), ('裁剪 Python', VIOLET),
                             ('pdftotext', BLUE), ('字体 / 脚本', GREEN), ('取证插件', AMBER)],
               size=7.8, h=0.27, gap=0.08, max_w=lw, fill_alpha=0.10, outline_alpha=0.40)
    add_text(s, lx, 6.42, lw, 0.36, 'Windows：犀照Setup-7.0.2-x64.exe\n鸿蒙电脑：7.0.2 signed HAP ≈ 70MB（2in1）', size=7.8,
             color=MUTED, line_spacing=1.2)

    mx, mw = 4.28, 4.36
    vers = [
        ('monitor', 'b', BLUE, 'Windows 10 / 11 64 位', '自包含安装包', '犀照Setup-7.0.2-x64.exe',
         ['WebView2 界面 + 本地 4 服务（8765–8768）',
          '内置裁剪 Python · pdftotext · 字体与取证插件',
          '默认安装到 Program Files\\Xizhao，创建桌面快捷方式',
          'AI 密钥本机 DPAPI 加密，不明文回显']),
        ('cube', 'v', VIOLET, '鸿蒙电脑 2in1', 'HAP ≈ 70MB', '7.0.2 signed · ArkTS + ArkWeb + NDK',
         ['ArkTS Stage + ArkWeb 界面 + libxizhao.so',
          'OCR / 入库解析 / 5 类取证 / 声纹全原生 C 重写',
          '与 Windows 版同一套 C 后端源码',
          '启动即拉起 8765–8768 四个本地服务']),
    ]
    for i, (ic, sfx, col, title, pill, pill2, bullets) in enumerate(vers):
        y, h = 1.94 + i * 2.44, 2.30
        add_card(s, mx, y, mw, h, fill=CARD, fill_alpha=0.64, line=col, line_alpha=0.28, radius=0.10, line_w=0.8)
        add_rect(s, mx, y, mw, 0.035, fill=col, fill_alpha=0.85, line=None, radius=0.5)
        E.icon_tile(s, mx + 0.18, y + 0.16, 0.46, ic, sfx, color=col)
        add_text(s, mx + 0.74, y + 0.13, mw - 0.86, 0.30, title, size=12.6, color=WHITE, bold=True, anchor='m')
        add_text(s, mx + 0.74, y + 0.43, mw - 0.86, 0.22, pill2, size=7.8, color=col, bold=True, anchor='m')
        add_pill(s, mx + mw - 1.52, y + 0.20, 1.38, 0.26, pill, color=col, size=7.2, fill_alpha=0.12, outline_alpha=0.42)
        add_text(s, mx + 0.20, y + 0.78, mw - 0.36, 1.42,
                 '\n'.join('· ' + b for b in bullets), size=8.4, color=SOFT, line_spacing=1.34)
    add_card(s, ML, 6.72, CW, 0.36, fill=CARD, fill_alpha=0.5, line=LINE, line_alpha=0.18, radius=0.14)
    add_text(s, ML + 0.18, 6.72, CW - 0.36, 0.36,
             [{'runs': [{'text': '运维：', 'size': 8.4, 'bold': True, 'color': CYAN},
                        {'text': '备份 / 恢复 · 自诊断 · 检查点回滚 · 审计链修复 · 令牌轮换（仅 admin）', 'size': 8.4, 'color': SEC}]}],
             align='c', anchor='m')

    rx, rw = 8.86, 3.85
    E.img(s, 'd_17c.png', rx, 1.95, w=rw)
    h = rw * 1048.0 / 1712.0
    cap_real(s, rx, 1.95 + h + 0.03, rw, '系统维护：备份恢复 · 自诊断 · 服务端口 8765–8768', size=7.9)
    stats = [('同源', '', '同一套 C 后端源码', VIOLET), ('同端口', '', '8765–8768', CYAN),
             ('同 API', '', '161 条本地路由', BLUE), ('同令牌', '', '闻简可连任一版本', GREEN)]
    sy = 1.95 + h + 0.36
    for i, (n, u, lb, col) in enumerate(stats):
        ci, ri = i % 2, i // 2
        E.stat_card(s, rx + ci * 1.97, sy + ri * 1.02, 1.86, 0.94, n, u, lb, color=col, num_size=19, unit_size=8.5,
                    label_size=7.4)
    E.notes(s, '交付是双版本：Windows 10/11 上是自包含安装包 犀照Setup-7.0.2-x64.exe，内置 WebView2 运行时和依赖，离线可装；'
               '鸿蒙电脑 2in1 上是约 70MB 的 7.0.2 signed HAP，ArkTS 壳 + ArkWeb 界面 + NDK 编译的 libxizhao.so，OCR、入库解析、五类取证、声纹全部原生 C 重写。'
               '两个版本同源、同端口、同 API、同令牌，四端口合计 161 条路由、86 张业务表，闻简只需切换犀照 IP 就能连接任一版本。')


# ===========================================================================
# 12 现场 3D 户型图与区域匹配
# ===========================================================================
def s12_floorplan_702(prs, page):
    s = content(prs, '现场 3D · 户型图 FLOORPLAN', page, 'FLOORPLAN & REGION MATCH',
                '现场 3D 户型图与区域匹配：把户型白模贴合到 3DGS 扫描',
                '底图上传压缩入库 · 两点标定比例尺 · 画墙 / 矩形房间 / DXF / 平面图导入 · WebGL 白模叠加 · PCA 自动对齐 + 手动微调 · 房间面积 / 覆盖率 / 标注与照片归属',
                title_size=23.0)
    iw = 5.82
    E.img(s, 'fp_3dmodel.png', ML, 1.90, w=iw)
    h = iw * 1018.0 / 1906.0
    cap_real(s, ML, 1.90 + h + 0.02, iw, '户型图 · 图纸编辑：米制户型 9 段墙 / 5 房间 · 标定比例 · 3D 白模与透明度', size=7.8)
    rx = ML + iw + 0.28
    E.img(s, 'fp_match.png', rx, 1.90, w=iw)
    cap_real(s, rx, 1.90 + h + 0.02, iw, '区域匹配：户型 ↔ 3DGS 俯视叠加 · 自动对齐 + 手动微调 · 房间覆盖率与归属', size=7.8)

    cards = [
        ('grid', 'c', CYAN, '户型图编辑',
         '底图最长边 1400px 压缩为 JPEG dataURL 入库；两点标定比例尺；画墙（0.24m×2.8m）/ 矩形房间 / 改名删除；DXF 与自动制图平面图导入'),
        ('target', 'v', VIOLET, '区域匹配',
         'PCA 主轴 + 四向 90° + ±40°（5° 步长）细搜 + 占据栅格贴合度；拖拽 / 滚轮 / 滑杆手动微调；每房间面积、覆盖率、标注与照片归属'),
        ('cube', 'b', BLUE, 'WebGL 白模',
         '原生 WebGL 1.0 绘制墙体盒体与房间地板，按匹配变换叠加 3DGS；墙体 / 地板透明度滑杆（默认约 62% / 26%）；聚焦房间'),
        ('seal', 'g', GREEN, '保存与复用',
         '按 案件 + 户型 + 模型 存入 scene_floorplan_matches，可重新载入继续微调；说“把客厅墙体调透明”“只显示主卧”由语义工具直接驱动'),
    ]
    cw = (CW - 0.16 * 3) / 4
    cy, chh = 5.28, 1.14
    for i, (ic, sfx, col, t, d) in enumerate(cards):
        x = ML + i * (cw + 0.16)
        add_card(s, x, cy, cw, chh, fill=CARD, fill_alpha=0.62, line=col, line_alpha=0.26, radius=0.10, line_w=0.7)
        E.icon_tile(s, x + 0.10, cy + 0.08, 0.32, ic, sfx, color=col)
        add_text(s, x + 0.48, cy + 0.07, cw - 0.56, 0.34, t, size=9.4, color=WHITE, bold=True, anchor='m')
        add_text(s, x + 0.10, cy + 0.44, cw - 0.20, 0.68, d, size=6.6, color=SEC, line_spacing=1.14)
    by = 6.48
    add_card(s, ML, by, CW, 0.54, fill=CYAN, fill_alpha=0.07, line=CYAN, line_alpha=0.28, radius=0.14, line_w=0.7)
    add_text(s, ML + 0.18, by, CW - 0.32, 0.54,
             [{'runs': [{'text': '3D 现场 ↔ 卷宗：', 'size': 7.6, 'bold': True, 'color': CYAN},
                        {'text': '卷宗 / 证据 / 口供 / 现场标注由 AI 自动还原为 3D 时空推演脚本（支持假设分支、对话改脚本、无密钥规则降级）'
                                 '　·　物证与 3D 坐标双向锚定：点物证镜头飞抵高亮，点 3D 锚点弹出证据卡，AI 按证据描述推荐落位并留痕',
                         'size': 7.6, 'color': SOFT}]}], anchor='m', line_spacing=1.12)
    E.notes(s, '这是现场 3D 户型图与区域匹配。左边是户型图面板的「图纸编辑」页签：米制户型画布、墙厚层高、DXF 与平面图导入、房间列表和 3D 显示开关，'
               '打开已保存户型后会以原生 WebGL 白模叠加在 3DGS 扫描上；右边是「区域匹配」页签的俯视叠加视图。'
               '户型图面板支持上传底图并压缩入库、两点标定比例尺、画墙、画矩形房间、拖动改名删除、导入 DXF、从自动制图平面图导入封闭房间。'
               '自动对齐用 PCA 主轴加四向 90 度，再在最优朝向附近正负 40 度、5 度步长细搜，用占据栅格贴合度；之后可以拖拽、滚轮和滑杆手动微调。'
               '每个房间显示面积、扫描点覆盖率、自动归属的标注，还能勾选案件照片归属；匹配结果按案件、户型、模型入库，可重新载入。'
               '底部是 3D 现场与卷宗证据的联动：AI 读取卷宗、证据、口供和现场标注，自动还原 3D 时空推演脚本，支持假设分支和对话改脚本，没有密钥时降级规则推演；'
               '物证与 3D 坐标双向绑定，点卷宗物证镜头飞抵现场并高亮，点 3D 锚点弹出证据卡，AI 还会按证据描述推荐落位候选并留痕。')


# ===========================================================================
# 13 语义智能层、主动建议与动态还原
# ===========================================================================
def s13_semantic_702(prs, page):
    s = content(prs, '语义智能 · SEMANTIC', page, 'SEMANTIC LAYER & DYNAMIC REENACT',
                '语义智能层与主动建议：语音、文字、手势、界面同源',
                'xzSemanticAsk 统一入口 · 83 条能力目录 · DeepSeek 工具调用（业务 CRUD / KG / data_action / ui_scene_action）· 写操作提案确认 · 节点级主动建议 · 动态现场还原',
                title_size=22.0)
    lx, lw = ML, 6.32
    rows = [
        ('bolt', 'c', CYAN, '统一入口 xzSemanticAsk',
         '豆包全双工语音 · 聊天框文字 · 现场 3D 语音/文字 · 手势同源；先走 intent.resolve 83 条能力目录（导航/设置/3D/户型/透明/还原/标注/会议/期限/合规/KG/抓捕/装备/系统/智能体/取证/导出/扫描），未命中交 DeepSeek 工具调用'),
        ('cpu', 'v', VIOLET, '记录级全量语义工具',
         'update / delete 案件、证据、人员、财物、文书、会议、期限 · delete_utterance · kg_add_fact / kg_rebuild / kg_resolve_conflict · data_action（capture.* / presence.* / push.* / wenjian.* / forensics.* / compliance.* / system.* / agent.*）· get_settings / set_setting'),
        ('shield', 'a', AMBER, '安全边界：写操作先提案',
         '新建 / 更新 / 删除 / 状态流转先生成待确认提案，说“确认 / 批准”后才落库；只读与界面动作直接生效；对话历史自动清洗非法 UTF-8，避免 DeepSeek 整包被拒；intent.c 参数校验支持 object / array'),
        ('target', 'g', GREEN, '主动建议与界面指令队列',
         '/agent/assist/context 在打开 3D / 户型 / 保存 / 对齐 / 匹配 / 标注节点给出下一步建议（规则兜底 + DeepSeek 增强），顶部建议条点击播报；ui_scene_action → agent_ui_commands → 前端轮询执行并回执'),
    ]
    ry = 1.92
    for i, (ic, sfx, col, t, d) in enumerate(rows):
        h = 1.08
        add_card(s, lx, ry, lw, h, fill=CARD, fill_alpha=0.62, line=col, line_alpha=0.26, radius=0.10, line_w=0.7)
        E.icon_tile(s, lx + 0.14, ry + 0.14, 0.40, ic, sfx, color=col)
        add_text(s, lx + 0.64, ry + 0.07, lw - 0.74, 0.28, t, size=10.0, color=WHITE, bold=True, anchor='m')
        add_text(s, lx + 0.64, ry + 0.37, lw - 0.76, 0.66, d, size=6.85, color=SEC, line_spacing=1.17)
        ry += h + 0.10
    by = 6.62
    add_card(s, lx, by, lw, 0.44, fill=VIOLET, fill_alpha=0.07, line=VIOLET, line_alpha=0.28, radius=0.14, line_w=0.7)
    add_text(s, lx + 0.14, by, lw - 0.24, 0.44,
             [{'runs': [{'text': '空间证据链：', 'size': 7.4, 'bold': True, 'color': VIOLET},
                        {'text': '证据详情 / 现场 3D 新增悬浮卡片 —— 查看 3D 位置 · AI 推荐落位 · 点选画面落位 · 点击锚点弹出证据卡',
                         'size': 7.4, 'color': SOFT}]}], anchor='m')

    rx, rw = 7.24, 5.42
    E.img(s, 'fp_dyn.png', rx, 1.92, w=rw)
    h = rw * 1018.0 / 1906.0
    cap_real(s, rx, 1.92 + h + 0.02, rw, '动态现场还原：回放嫌疑人轨迹与碰撞 / 袭击 / 血迹 / 证物掉落事件', size=7.6)
    cy = 1.92 + h + 0.30
    ch = 6.94 - cy
    cw2 = 2.46
    add_card(s, rx, cy, cw2, ch, fill=CARD, fill_alpha=0.62, line=ROSE, line_alpha=0.28, radius=0.10, line_w=0.7)
    add_text(s, rx + 0.12, cy + 0.05, cw2 - 0.22, 0.24, '动态现场还原', size=9.0, color=ROSE, bold=True, anchor='m')
    add_text(s, rx + 0.12, cy + 0.30, cw2 - 0.22, ch - 0.36,
             [{'runs': [{'text': '推演脚本：', 'size': 6.2, 'bold': True, 'color': ROSE},
                        {'text': 'duration、actors[name,color,path]、events[t,type,pos,label]（0~1 场景坐标）', 'size': 6.2, 'color': SEC}]},
              {'runs': [{'text': 'AI 自动还原：', 'size': 6.2, 'bold': True, 'color': ROSE},
                        {'text': '卷宗 / 证据 / 口供 / 现场标注 → 生成推演脚本；假设分支、对话改脚本；无密钥时规则降级', 'size': 6.2, 'color': SEC}]},
              {'runs': [{'text': '交互：', 'size': 6.2, 'bold': True, 'color': ROSE},
                        {'text': '播放 / 暂停 · 时间轴前后拖动 / 事件跳转 · 清除 · 保存为案件标注；语音“回放动态还原”经 reenact_play 触发', 'size': 6.2, 'color': SEC}]},
              {'runs': [{'text': '事件：', 'size': 6.2, 'bold': True, 'color': ROSE},
                        {'text': 'collision 碰撞 / strike 袭击 / blood 血迹 / drop 证物掉落 / trace 痕迹', 'size': 6.2, 'color': SEC}]}],
             line_spacing=1.05, space_after=0.8)
    ix, iw2 = rx + cw2 + 0.12, rw - cw2 - 0.12
    E.img(s, 'fp_hint.png', ix, cy + 0.02, w=iw2)
    h2 = iw2 * 1018.0 / 1906.0
    cap_real(s, ix, cy + 0.02 + h2 + 0.01, iw2, '智能建议条 + 语音 / 文字语义指令', size=7.2)
    E.notes(s, '这一页介绍语义智能层、主动建议与动态现场还原。统一语义入口 xzSemanticAsk 让豆包全双工语音、聊天框文字、现场 3D 输入和手势走同一套能力：先在 83 条能力目录里做语义判定，未命中再交给 DeepSeek 调用工具，'
               '工具覆盖案件、证据等记录的查改删、知识图谱、通用 data_action 和界面操控 ui_scene_action。所有写操作仍然先出提案、人工确认后执行。'
               '界面指令写入 agent_ui_commands 队列，由前端轮询执行并回执；打开户型、对齐、保存匹配等节点会主动给出下一步建议，顶部智能建议条点击即可语音播报。'
               '右上是动态现场还原：按推演脚本回放嫌疑人轨迹以及碰撞、袭击、血迹、证物掉落事件，坐标是 0 到 1 的场景归一化坐标，支持播放暂停与时间轴事件跳转，并可保存为案件标注；'
               '还原脚本既可以由 AI 根据卷宗、证据、口供与现场标注自动生成，也支持假设分支与对话式改脚本，没有密钥时降级为规则推演。'
               '左下补充空间证据链：证据详情与现场 3D 新增悬浮卡片，可查看 3D 位置、AI 推荐落位、点选画面落位，点击锚点弹出证据卡；'
               '右下是现场 3D 里的智能建议条与语音控制面板，语音和文字指令都走同一语义入口。')


# ===========================================================================
# 14 安全合规与 AI 治理
# ===========================================================================
def s12_security(prs, page):
    s = content(prs, '安全 · SECURITY & GOVERNANCE', page, 'SECURITY & AI GOVERNANCE',
                '安全合规与 AI 治理：本地优先、最小权限、全程可审计',
                'RBAC 三角色 · HMAC 请求签名 · 令牌轮换 · 失败限流退避 · SHA-256 审计哈希链 · AI 仅辅助')
    E.img(s, 'd_18.png', ML, 1.95, w=5.75)
    h = 5.75 * 1048.0 / 1712.0
    cap_real(s, ML, 1.95 + h + 0.03, 5.75, 'AI 引擎设置：密钥仅存本机 DPAPI 加密 · 语音与文字共享同一套工具与权限', size=8.0)
    principles = [
        ('ai', 'c', CYAN, 'AI 仅辅助', 'Agent 建议 / 复核 / OCR / 视觉与语音结果标注来源与置信度，须人工复核'),
        ('shield', 'v', VIOLET, '写操作不静默', '提案 → 人工确认 → 执行；确认前存检查点，可按 run 回滚'),
        ('alert', 'r', ROSE, '不越界', '不输出定罪 / 测谎 / 情绪识别结论；不强制云端依赖'),
    ]
    py = 5.74
    for i, (ic, sfx, col, t, d) in enumerate(principles):
        E.inline_row(s, ML, py + i * 0.39, 5.75, 0.35, ic, sfx, col, t, d, tsize=9.0, dsize=8.0, isize=0.26)
    rx, rw = 6.76, 5.95
    roles = [
        ('admin', '管理员', '全部功能 + 系统管理：令牌轮换 / HMAC / 备份恢复 / 回滚 / 用户', ROSE),
        ('operator', '办案员', '全部业务读写与审批；禁止系统级管理接口', CYAN),
        ('viewer', '只读员', '仅 GET 查询；写操作 403 并写审计 RBAC_DENIED', GREEN),
    ]
    cw = (rw - 2 * 0.14) / 3
    for i, (key, name, d, col) in enumerate(roles):
        x = rx + i * (cw + 0.14)
        add_card(s, x, 1.94, cw, 1.12, fill=CARD, fill_alpha=0.64, line=col, line_alpha=0.3, radius=0.10, line_w=0.7)
        add_text(s, x + 0.14, 2.00, cw - 0.24, 0.28,
                 [{'runs': [{'text': name, 'size': 11.6, 'bold': True, 'color': col},
                            {'text': '  ' + key, 'size': 7.6, 'bold': True, 'color': MUTED}]}], anchor='m')
        add_text(s, x + 0.14, 2.32, cw - 0.24, 0.68, d, size=7.9, color=SEC, line_spacing=1.18)
    items = [
        ('key', 'c', CYAN, '令牌与轮换', 'X-Sync-Token 32 位随机 · 恒定时间比较 · 轮换后旧令牌立即失效（回环不豁免）'),
        ('seal', 'b', BLUE, 'HMAC 请求签名', 'X-Xz-Timestamp + X-Xz-Signature（HMAC-SHA256），校验失败返回 401'),
        ('alert', 'a', AMBER, '失败限流与退避', '连续认证失败 5 次返回 429；闻简轮询失败退避 1.5s→15s；/ping 保持可用'),
        ('link', 'v', VIOLET, 'SHA-256 审计哈希链', 'audit_events / case_events / evidence_custody 逐条串联，可校验、可修复、可回滚'),
        ('lock', 'g', GREEN, '边界防护与数据本地', '密钥 DPAPI 加密 · Origin / Host 守卫 · 路径穿越防护 · 数据默认仅存本机'),
    ]
    for i, (ic, sfx, col, t, d) in enumerate(items):
        y = 3.20 + i * 0.74
        add_card(s, rx, y, rw, 0.68, fill=CARD, fill_alpha=0.55, line=col, line_alpha=0.20, radius=0.10, line_w=0.6)
        E.icon_tile(s, rx + 0.12, y + 0.15, 0.38, ic, sfx, color=col)
        add_text(s, rx + 0.60, y + 0.05, rw - 0.70, 0.24, t, size=9.8, color=WHITE, bold=True, anchor='m')
        add_text(s, rx + 0.60, y + 0.30, rw - 0.70, 0.34, d, size=8.0, color=SEC, anchor='t', line_spacing=1.1)
    E.notes(s, '安全与合规是底线。权限上是 RBAC 三角色：管理员、办案员、只读员，越权返回 403 并写审计；'
               '接口默认校验同步令牌，支持一键轮换、HMAC 请求签名与失败限流退避；所有关键写操作进入 SHA-256 哈希链审计，可校验、可修复。'
               'AI 治理三条原则：AI 仅辅助、写操作不静默、不越界输出定罪或测谎结论；密钥经 DPAPI 加密，只存本机。')


# ===========================================================================
# 13 openJiuwen 生态使用
# ===========================================================================
def s13_openjiuwen_use(prs, page):
    s = content(prs, '生态使用 · OPENJIUWEN INTEGRATION', page, 'OPENJIUWEN · AGENT-CORE / JIUWENSWARM',
                'openJiuwen 生态使用：双运行时真实接入（agent-core ReActAgent + JiuwenSwarm 集群模式）',
                'openjiuwen_xizhao_demo.py（openjiuwen 0.1.23）+ workswarm 0.2.10 Web UI 集群模式（MCP 挂载 xizhao-case-api），连真实犀照 8766 实测', title_size=21.5)
    nodes = [
        ('network', 'c', CYAN, 'openJiuwen agent-core · ReActAgent（真实运行）', 'Runner.run_agent：规划 → 工具调用 → 观察 → 答复（实测 2.3s / 100.5s）'),
        ('users', 'v', VIOLET, '工具 / 角色（多角色分工）', '7 个犀照工具 + xizhao_six_dim_review（Leader + 6 角色：程序/证据/期限/文书/一致性/七何）'),
        ('bolt', 'b', BLUE, '工具 / Skill 调用', 'LocalFunction + ToolCard 注册进 ability_manager；tools_schema.json · dossier-six-dim-review'),
        ('link', 'a', AMBER, '犀照适配桥 xizhao_bridge.py', 'XizhaoClient（X-Sync-Token / X-Auth-Token）· XizhaoToolkit · run_six_dim_review'),
        ('server', 'g', GREEN, '犀照本地服务 8766 / 8767', '/cases · /case/overview · /agent/chat 等（161 条路由，本地回环）'),
    ]
    nw, nh, gap = 6.35, 0.74, 0.16
    for i, (ic, sfx, col, t, d) in enumerate(nodes):
        y = 1.94 + i * (nh + gap)
        add_card(s, ML, y, nw, nh, fill=CARD, fill_alpha=0.66, line=col, line_alpha=0.30, radius=0.10, line_w=0.8)
        add_rect(s, ML, y, 0.05, nh, fill=col, fill_alpha=0.9, line=None, radius=0.5)
        E.icon_tile(s, ML + 0.16, y + 0.14, 0.46, ic, sfx, color=col)
        add_text(s, ML + 0.74, y + 0.07, nw - 0.86, 0.28, t, size=10.4, color=WHITE, bold=True, anchor='m')
        add_text(s, ML + 0.74, y + 0.36, nw - 0.86, 0.32, d, size=7.9, color=SEC, anchor='t', line_spacing=1.1)
        if i < len(nodes) - 1:
            add_line(s, ML + 0.39, y + nh + 0.015, ML + 0.39, y + nh + gap - 0.015, color=CYAN, width=1.5, alpha=0.85,
                     arrow=True, arrow_size='sm')
    by = 1.94 + 5 * nh + 4 * gap + 0.10
    add_card(s, ML, by, nw, 0.52, fill=AMBER, fill_alpha=0.06, line=AMBER, line_alpha=0.28, radius=0.12, line_w=0.7)
    add_text(s, ML + 0.18, by, nw - 0.34, 0.52,
             [{'runs': [{'text': '一句话链路：', 'size': 8.4, 'bold': True, 'color': AMBER},
                        {'text': 'Leader 规划 → 角色 Agent → 工具 / Skill → 适配桥 → 犀照本地服务 → 结果回传汇总。',
                         'size': 8.4, 'color': SOFT}]}], anchor='m', line_spacing=1.05)

    rx, rw = 6.86, 5.85
    feats = [
        ('link', 'a', AMBER, '工具封装（真实注册运行）', '7 个犀照工具 + xizhao_six_dim_review 经 LocalFunction/ToolCard 注册进 ReActAgent，openjiuwen 0.1.23 真实调用 8766'),
        ('cube', 'v', VIOLET, 'Skill / 资产复用', '法定期限计算、哈希链审计、卷宗六维审查等 Skill 与工具跨案件复用；角色定义与 Hub SwarmSkill 一致'),
        ('network', 'b', BLUE, '真实运行证据（2026-12-20）', 'agent-core：总览 2.3s、六维 ReAct 3 轮 100.5s；JiuwenSwarm 集群模式：7 成员 / 7 任务 100%（约 8 分钟）/ MCP 19 次调用 → 67.4 KB 报告'),
    ]
    for i, (ic, sfx, col, t, d) in enumerate(feats):
        E.feat_row(s, rx, 1.94 + i * 0.94, rw, 0.86, ic, sfx, col, t, d, tsize=10.4, dsize=8.0, isize=0.46)

    cy0 = 4.84
    cmp_cards = [
        ('接入前', ROSE, '人工在犀照界面逐项操作，或由单一脚本按固定顺序调用 8766 接口；角色与步骤写死，Skill 无法复用。'),
        ('接入后', GREEN, 'openJiuwen ReActAgent 真实驱动：自动规划 → 并发工具调用 → 观察 → 汇总；六维审查工具一次调用产出 6 角色报告。'),
    ]
    cw2 = (rw - 0.15) / 2
    for i, (t, col, d) in enumerate(cmp_cards):
        x = rx + i * (cw2 + 0.15)
        add_card(s, x, cy0, cw2, 1.10, fill=CARD, fill_alpha=0.62, line=col, line_alpha=0.28, radius=0.10, line_w=0.7)
        add_text(s, x + 0.14, cy0 + 0.08, cw2 - 0.24, 0.26, t, size=10.4, color=col, bold=True, anchor='m')
        add_text(s, x + 0.14, cy0 + 0.38, cw2 - 0.26, 0.68, d, size=7.9, color=SEC, line_spacing=1.22)

    by2 = 6.06
    add_card(s, rx, by2, rw, 0.80, fill=CARD, fill_alpha=0.55, line=LINE, line_alpha=0.22, radius=0.10, line_w=0.6)
    add_text(s, rx + 0.16, by2, rw - 0.30, 0.80, [
        {'runs': [{'text': '如实说明　', 'size': 8.4, 'bold': True, 'color': AMBER},
                  {'text': 'agent-core（openjiuwen 0.1.23）真实运行 2.3s / 100.5s；JiuwenSwarm（workswarm 0.2.10）集群模式真实运行：7 成员 / 7 任务 7/7 完成（约 8 分钟）、真实 MCP 调用 19 次 → 67.4 KB 报告（evidence/jiuwenswarm_*）；'
                           '规模化对比数据待补充。',
                   'size': 8.2, 'color': SOFT}]}], anchor='m', line_spacing=1.16)
    E.notes(s, '这是 openJiuwen 生态使用。我们不是只写适配桥：用 openJiuwen 官方 PyPI 包 openjiuwen 0.1.23（agent-core）的 ReActAgent，'
               '通过 LocalFunction 和 ToolCard 把 7 个犀照工具以及卷宗六维审查工具注册进 openJiuwen 运行时，由 Runner.run_agent 驱动，连真实犀照 8766 后端实测。'
               '第一个任务：案件总览，ReAct 两步 2.3 秒，第一步自动并发调用 xizhao_list_cases 和 xizhao_case_overview，第二步给出结构化汇报。'
               '第二个任务：卷宗六维审查，ReAct 三轮 100.5 秒，调用 xizhao_six_dim_review 走 Leader 加 6 个角色真实审查，再自动调案件总览复核，最终汇总 6 条最高风险发现。'
               '日志、结果文本、输出图和六维报告都在 ecosystem/integration/openjiuwen/evidence/ 目录，可复现。'
               '此外还用 JiuwenSwarm 官方运行时 workswarm 0.2.10（官方代码仓 github.com/openJiuwen-ai/jiuwenswarm）跑通了 Web UI 集群模式：config.yaml 里以 stdio MCP 挂载 xizhao-case-api，TeamLeader 自动组建 7 名成员、拆 7 个任务，7/7 完成只用了约 8 分钟，真实 MCP 调用 19 次，最后由汇总专家写出 67.4 KB、534 行的卷宗六维审查报告，截图为 jiuwenswarm_ui_running 和 jiuwenswarm_ui_done。'
               '另外，我们还把同一套审查流程按 JiuwenSwarm 官方 SwarmSkill 规范做成了团队技能 dossier-six-dim-review-swarm，官方校验脚本零错误零告警通过；安装后在 Web UI 集群模式再跑了一次：7 个任务全部完成，skill_tool 被调用 16 次，MCP 调用 39 次，产出 55.5 KB、349 行的卷宗六维审查报告，证据在 evidence 目录的 jiuwenswarm_swarmskill 系列文件里。')


# ===========================================================================
# 14 Agentic Hub 生态贡献
# ===========================================================================
def s14_hub_contribution(prs, page):
    s = content(prs, '生态贡献 · AGENTIC HUB', page, 'CONTRIBUTION · AGENTIC HUB ASSETS',
                'Agentic Hub 生态贡献：覆盖官方六类资产（8 项，已发布上线）',
                '把刑侦办案中沉淀的通用能力回馈 openJiuwen 生态 —— 2 Skill + SwarmSkill + 2 Plugin + Connector + Expert + Expert Team，已全部发布上线 Agentic Hub',
                title_size=22.5)
    HUB = 'agentichub.openjiuwen.com'
    assets = [
        ('Skill', 'legal-deadline-cn', '法定期限计算', 'clock', 'c', CYAN,
         '传唤 / 拘留 / 审查批捕 / 羁押等期限计算，内置节假日与调休口径，输出剩余时限与到期预警。',
         HUB + '/skills/822e827f573349c19a216465acc08d25'),
        ('Skill', 'hash-chain-audit', '哈希链审计', 'seal', 'b', BLUE,
         '对审计事件逐条做 SHA-256 串联校验，定位断链 / 篡改位置并输出校验报告。',
         HUB + '/skills/3c4ae8a51ec74f209108ca4a5dc420f4'),
        ('SwarmSkill', 'dossier-six-dim-review', '卷宗六维审查', 'doc', 'v', VIOLET,
         '程序 / 证据 / 期限 / 文书 / 一致性 / 七何要素 6 角色并行审查、汇总与补正建议。',
         HUB + '/skills/dfaa97958fe248efb76cdd0bc0356368'),
        ('Plugin', 'digital-forensics-kit', '数字取证基础工具包', 'cube', 'g', GREEN,
         '4 个纯 Python 工具：file_hash / pcap_summary / archive_inventory / timestamp_convert。',
         HUB + '/assets/4fc1bd245107453587b57c5e2d4f08bc'),
        ('Plugin', 'meeting-audio-transcribe-kit', '会议音轨提取与转写', 'mic', 'v', VIOLET,
         '3 工具：WAV / 音视频抽轨为 16kHz 单声道、豆包 ASR 转写、会议转写管线；源自桌面端与闻简音轨提取。',
         HUB + '/assets/1f6d15a648c649a99080174d7d756453'),
        ('Connector', 'xizhao-case-api', '刑侦办案 API 连接器', 'link', 'a', AMBER,
         '9 个标准动作 + 通用 request，双令牌鉴权与错误归一；mock 自测 14 项通过。',
         HUB + '/assets/9667120640f14d18b1a7b4d569c67af1'),
        ('Expert', 'legal-case-reviewer', '法制审核专家', 'users', 'b', BLUE,
         '六维审阅卷宗摘要，输出结构化问题清单与摘要，带 human_review_required 护栏。',
         HUB + '/assets/b537c1a80edf497187b7a13917921b29'),
        ('Expert Team', 'case-six-dim-team', '六维审查专家团', 'users', 'v', VIOLET,
         '法制科长 Lead + 6 名领域专家并行审查、统一交接 Schema、合并去重与置信度校准。',
         HUB + '/assets/fc6c1c28f6ba4fdb83479f28c792bb38'),
    ]
    cw = (CW - 3 * 0.12) / 4
    for i, (kind, name, zh, ic, sfx, col, desc, link) in enumerate(assets):
        ci, ri = i % 4, i // 4
        x = ML + ci * (cw + 0.12)
        y, h = 1.84 + ri * 1.80, 1.70
        add_card(s, x, y, cw, h, fill=CARD, fill_alpha=0.66, line=col, line_alpha=0.30, radius=0.10, line_w=0.8)
        add_rect(s, x, y, cw, 0.03, fill=col, fill_alpha=0.85, line=None, radius=0.5)
        E.icon_tile(s, x + 0.10, y + 0.12, 0.36, ic, sfx, color=col)
        pw = E.text_w(kind, 6.0) + 0.20
        add_pill(s, x + 0.52, y + 0.10, pw, 0.22, kind, color=col, size=6.0, fill_alpha=0.14, outline_alpha=0.5)
        add_text(s, x + 0.52 + pw + 0.05, y + 0.10, cw - 0.62 - pw - 0.05, 0.22, name, size=5.6, color=col, bold=True,
                 anchor='m', font='Consolas')
        add_text(s, x + 0.52, y + 0.34, cw - 0.58, 0.26, zh, size=10.2, color=WHITE, bold=True, anchor='m')
        add_text(s, x + 0.12, y + 0.63, cw - 0.22, 0.66, desc, size=6.6, color=SEC, line_spacing=1.16)
        add_pill(s, x + 0.12, y + 1.34, cw - 0.24, 0.25, 'Hub 资产页：' + link.replace(HUB, ''), color=AMBER, size=5.9,
                 fill_alpha=0.09, outline_alpha=0.38)

    by = 5.46
    add_card(s, ML, by, CW, 0.50, fill=GREEN, fill_alpha=0.06, line=GREEN, line_alpha=0.28, radius=0.12, line_w=0.7)
    add_text(s, ML + 0.20, by, CW - 0.36, 0.50,
             [{'runs': [{'text': '贡献状态　', 'size': 8.6, 'bold': True, 'color': GREEN},
                        {'text': '六类资产均来自犀照的真实生产代码与规则库，已于 2026-12-21 全部通过审核并发布上线 Agentic Hub（8 项已发布，资产页 agentichub.openjiuwen.com 路径见上方卡片）；'
                                 '本地自测 97 项 + 适配桥 11 项通过；源码见 GitHub 仓库 github.com/quangeshouyou/xizhao-demo。',
                         'size': 8.2, 'color': SOFT}]}], anchor='m', line_spacing=1.05)
    E.pill_row(s, ML, 6.02, [('2 × Skill', CYAN), ('1 × SwarmSkill', VIOLET), ('2 × Plugin', GREEN),
                             ('1 × Connector', AMBER), ('1 × Expert + 1 × Expert Team', BLUE),
                             ('8 项全部发布上线 Agentic Hub', GREEN)],
               size=7.4, h=0.26, gap=0.08, max_w=CW)
    add_text(s, ML, 6.40, CW, 0.34,
             '社区贡献：skillhub 4 Issue（#366–#369）+ 2 文档 PR（#370 / #371）；jiuwenswarm 1 Issue（#16396）+ 1 示例/文档 PR（#16397）；GitHub 与 GitCode 主仓双平台（CLA 已通过，评审中）。',
             size=8.0, color=MUTED, align='c', anchor='m')
    E.notes(s, '贡献方面，我们覆盖了 Agentic Hub 官方六类资产、共 8 项，目前均已通过审核并发布上线 Agentic Hub：'
               '两个 Skill——法定期限计算 legal-deadline-cn（' + HUB + '/skills/822e827f573349c19a216465acc08d25）、'
               '哈希链审计 hash-chain-audit（' + HUB + '/skills/3c4ae8a51ec74f209108ca4a5dc420f4）；'
               '一个 SwarmSkill——卷宗六维审查 dossier-six-dim-review（' + HUB + '/skills/dfaa97958fe248efb76cdd0bc0356368）；'
               '两个 Plugin——数字取证基础工具包 digital-forensics-kit（' + HUB + '/assets/4fc1bd245107453587b57c5e2d4f08bc）与会议音轨提取与转写 meeting-audio-transcribe-kit（' + HUB + '/assets/1f6d15a648c649a99080174d7d756453）；'
               '一个 Connector——刑侦办案 API 连接器 xizhao-case-api（' + HUB + '/assets/9667120640f14d18b1a7b4d569c67af1）；'
               '一个 Expert——法制审核专家 legal-case-reviewer（' + HUB + '/assets/b537c1a80edf497187b7a13917921b29）；'
               '一个 Expert Team——六维审查专家团 case-six-dim-team（' + HUB + '/assets/fc6c1c28f6ba4fdb83479f28c792bb38）。'
               '它们都来自犀照的真实生产代码与规则库，本地自测 97 项、适配桥 11 项通过，源码在 GitHub 仓库 github.com/quangeshouyou/xizhao-demo。')


# ===========================================================================
# 15 社区 issue / PR 贡献
# ===========================================================================
def s15_community(prs, page):
    s = content(prs, '生态贡献 · COMMUNITY ISSUE / PR', page, 'CONTRIBUTION · COMMUNITY ISSUE / PR',
                '社区 issue / PR 贡献：skillhub 4 Issue + 2 PR、JiuwenSwarm 1 Issue + 1 PR',
                '已提交 skillhub #366–#369 / PR #370–#371 与 JiuwenSwarm #16396 / PR #16397（Windows UTF-8 编码说明 + 纯标准库 MCP 示例，CLA 已通过）',
                title_size=21.5)
    GH = 'https://github.com/openJiuwen-ai/skillhub'
    rows = [
        ('ISSUE', VIOLET, 'skillhub/agentichub CLI：Windows 路径写法、版本号约束与发布前预检说明',
         '补 Windows PowerShell / Git Bash 示例、x.y.z 规则、非法版本号本地报错', 'skillhub', '已提交 #366', 'issues/366'),
        ('ISSUE', CYAN, 'SKILL.md / plugin.yaml 模板与预检增加 YAML 字符串加引号提醒与校验',
         'author/version/description 等按 YAML 1.1 被解析为非字符串的坑与修复提示', 'templates', '已提交 #367', 'issues/367'),
        ('ISSUE', VIOLET, '资产发布校验提示：SwarmSkill roles[].id 必填、外层/内层版本一致、网页端选目录',
         '失败报错附正确示例，减少 8 项资产发布时的重复试错', 'skillhub', '已提交 #369', 'issues/369'),
        ('ISSUE', GREEN, 'Connector 资产标准化 manifest actions 表与 --self-test 离线自测约定',
         'action 清单自动生成工具定义 + 离线 mock 自测；参考 xizhao-case-api', 'connectors', '已提交 #368', 'issues/368'),
        ('PR', CYAN, 'docs(zh): YAML 字符串引号规范、Windows 发布示例与发布前自检清单',
         '修改 docs/zh/5. 开发指南/Agent资产.md：引号规范 + Windows + 自检清单 + 校验问题表', 'docs · PR', '已提交 #370', 'pull/370'),
        ('PR', AMBER, 'docs(zh): Expert / Expert Team 资产模板与统一交接 Schema 约定',
         '新增开发指南文档并在 SUMMARY 加入口：handoff JSON + human_review_required 护栏', 'experts · PR', '已提交 #371', 'pull/371'),
    ]
    for i, (kind, col, title, desc, area, status, link) in enumerate(rows):
        y = 1.86 + i * 0.74
        add_card(s, ML, y, CW, 0.66, fill=CARD, fill_alpha=0.62, line=col, line_alpha=0.24, radius=0.10, line_w=0.7)
        add_rect(s, ML, y, 0.05, 0.66, fill=col, fill_alpha=0.9, line=None, radius=0.5)
        add_pill(s, ML + 0.16, y + 0.17, 0.74 if kind == 'ISSUE' else 0.58, 0.30, kind, color=col, size=7.8)
        add_text(s, ML + 1.02, y + 0.04, 5.45, 0.28, title, size=9.4, color=WHITE, bold=True, anchor='m')
        add_text(s, ML + 1.02, y + 0.32, 5.45, 0.26, desc, size=7.5, color=SEC, anchor='m')
        chip(s, ML + 6.58, y + 0.17, 1.42, 0.30, area, color=col, size=7.6)
        chip(s, ML + 8.10, y + 0.17, 1.78, 0.30, status, color=GREEN, size=7.4)
        chip(s, ML + 9.98, y + 0.17, 1.90, 0.30, 'openJiuwen-ai/skillhub #' + link.split('/')[-1], color=CYAN, size=6.8)
    by = 6.42
    add_card(s, ML, by, CW, 0.48, fill=GREEN, fill_alpha=0.07, line=GREEN, line_alpha=0.28, radius=0.14, line_w=0.7)
    add_text(s, ML + 0.22, by, CW - 0.4, 0.48,
             [{'runs': [{'text': '状态：', 'size': 8.6, 'bold': True, 'color': GREEN},
                        {'text': 'GitHub：skillhub 4 Issue（#366–#369）+ 2 PR（#370/#371）、jiuwenswarm 1 Issue（#16396）+ 1 PR（#16397）；已同步 GitCode 主仓：skillhub #336–#339 / !383 !384、jiuwenswarm #8672 / !12900（CLA 通过，待评审）。',
                         'size': 7.8, 'color': SOFT}]}], anchor='m')
    E.notes(s, '除了生态资产，我们还向 openJiuwen-ai/skillhub 提交了 4 条 Issue 和 2 条文档 PR，全部是真实提交、有编号的：'
               'Issue 366 是 CLI 的 Windows 路径和版本号约束说明；367 是 SKILL.md 和 plugin.yaml 的 YAML 字符串加引号提醒与校验；'
               '369 是发布校验提示，SwarmSkill roles 的 id 必填、外层内层版本一致、网页端要选整个资产目录；368 是 Connector 的 actions 标准清单和离线自测约定。'
               'PR 370 修改 Agent资产.md，补充 YAML 引号规范、Windows 发布示例和发布前自检清单；PR 371 新增专家与专家团交接 Schema 与模板文档并在 SUMMARY 加入口。'
               '链接：' + GH + '/issues/366 到 369，PR 370 和 371；等待维护者评审，不声称已合入。'
               '此外，我们向 JiuwenSwarm 官方仓库 openJiuwen-ai/jiuwenswarm 提交了 Issue 16396 和 PR 16397：基于 Windows 上真实踩到的 stdio MCP 子进程 GBK 编码坑，补充了中英文文档的 UTF-8 编码说明，并新增一个纯标准库 MCP 示例 examples/mcp_xizhao_case_api，CLA 检查已通过。'
               '同一批贡献也已同步到 GitCode 主仓原子化：skillhub 是 Issue 336 到 339、PR 385 和 386；jiuwenswarm 是 Issue 8672、PR 12902，均为 open 且可合并。')


# ===========================================================================
# 16 DEMO 体验路径与预置示例输入
# ===========================================================================
def s16_demo_path(prs, page):
    s = content(prs, 'DEMO · 体验路径', page, 'DEMO · 三步复现与预置示例输入',
                'DEMO 体验路径：三步跑通「威海港口仓库盗窃案」',
                '预置示例案件与示例输入 —— 10 分钟内可复现：启动犀照 → 闻简连接 → 跑完整流程')
    steps = [
        ('1', '启动犀照', CYAN,
         '运行 犀照Setup-7.0.2-x64.exe 完成安装并启动（或仅启动本机 8765–8768 服务，由 openJiuwen 适配桥调用）；'
         '登录后载入预置示例案件「威海港口仓库盗窃案」。'),
        ('2', '闻简连接', VIOLET,
         '闻简「设置 · 同步与令牌」填入桌面 IP:8766 与同步令牌，Agent 页显示「已连接」；'
         '或由 openJiuwen WorkSwarm Leader 携带令牌经适配桥调用。'),
        ('3', '跑完整流程', GREEN,
         '会议转写与纪要 → 现场采集 17 工具 → 端侧 3DGS 扫描与空间标注 → 户型图 / 区域匹配 / 动态还原 → 入库解析 / OCR → '
         '卷宗六维审查与期限计算 → 语义层语音操控 → 合规导出 OFD / PDF-A / 卷宗包。'),
    ]
    for i, (num, title, col, desc) in enumerate(steps):
        y, h = 1.94 + i * 1.54, 1.42
        add_card(s, ML, y, 6.05, h, fill=CARD, fill_alpha=0.64, line=col, line_alpha=0.28, radius=0.10, line_w=0.8)
        add_rect(s, ML, y, 0.05, h, fill=col, fill_alpha=0.9, line=None, radius=0.5)
        E.num_badge(s, ML + 0.18, y + 0.20, 0.48, num, color=col, size=13)
        add_text(s, ML + 0.82, y + 0.12, 5.0, 0.34, title, size=12.6, color=WHITE, bold=True, anchor='m')
        add_text(s, ML + 0.82, y + 0.48, 5.05, 0.86, desc, size=8.6, color=SEC, line_spacing=1.26)
    E.pill_row(s, ML, 6.56, [('预置账号 admin', CYAN), ('示例案件：威海港口仓库盗窃案', AMBER), ('示例数据仅用于演示', MUTED)],
               size=8.2, h=0.30, gap=0.10, max_w=6.05)

    rx, rw = 6.95, 5.76
    E.img(s, 'd_02.png', rx, 1.94, w=rw)
    h = rw * 1048.0 / 1712.0
    cap_real(s, rx, 1.94 + h + 0.03, rw, '智能助手工作台：一句话调度 18 个业务 Agent，可载入示例案件开始演示', size=8.0)
    label(s, rx, 5.74, rw, '预置示例输入 · SAMPLE PROMPTS（可复制）', color=AMBER)
    add_card(s, rx, 5.98, rw, 0.92, fill=CARD2, fill_alpha=0.86, line=LINE, line_alpha=0.24, radius=0.08, line_w=0.6)
    prompts = [
        '对「威海港口仓库盗窃案」执行卷宗六维审查，列出程序与期限方面的瑕疵',
        '计算当前节点剩余法定期限，并给出到期预警',
        '把客厅墙体调透明，只显示主卧；回放动态还原中的袭击与血迹事件',
        '汇总现场 3D 标注与讯问供述，标出位置 / 时间矛盾点（仅辅助，不构成结论）',
    ]
    add_text(s, rx + 0.14, 6.03, rw - 0.24, 0.84,
             [{'runs': [{'text': '› ', 'size': 8.4, 'bold': True, 'color': CYAN},
                        {'text': p, 'size': 8.4, 'color': SOFT}]} for p in prompts],
             anchor='m', line_spacing=1.22)
    E.notes(s, 'DEMO 三步就能复现。第一步启动犀照：运行 7.0.2 自包含安装包，四个本地服务就绪，载入预置案件「威海港口仓库盗窃案」。'
               '第二步闻简连接：填桌面 IP 与令牌即显示已连接；也可以用 openJiuwen WorkSwarm Leader 经适配桥调用。'
               '第三步按屏幕上的示例输入，让六维审查、期限计算、户型匹配与动态还原、语义语音操控与供述对照一路跑到合规导出。')


# ===========================================================================
# 17 运行部署与稳定性
# ===========================================================================
def s17_deploy_stability(prs, page):
    s = content(prs, '交付 · DEPLOY & STABILITY', page, 'DEPLOY & STABILITY · 运行部署与稳定性',
                '运行部署与稳定性：离线可装、开机即用、连续 30 分钟稳定运行',
                'Windows 10/11 与鸿蒙电脑 2in1 双端部署 · 一键 / 自动拉起 4 个本地服务 · 20 项统一测试 1202 条断言全部通过')
    stats = [('20', '项', '统一测试 20 / 20 PASS', CYAN), ('1202', '条', '功能断言全部通过', GREEN),
             ('30', '分钟', '连续运行稳定（演示环境）', BLUE), ('4', '个', '本地服务自动拉起', VIOLET)]
    for i, (n, u, lb, col) in enumerate(stats):
        E.stat_card(s, ML + i * 3.064, 1.88, 2.90, 0.94, n, u, lb, color=col, num_size=22, unit_size=8.5,
                    label_size=7.8)

    lx, lw = ML, 5.95
    label(s, lx, 2.98, lw, '运行环境 · 双端部署')
    envs = [
        ('monitor', 'b', BLUE, 'Windows 10 / 11 64 位 · 自包含安装包',
         '犀照Setup-7.0.2-x64.exe · 内置 WebView2 运行时与依赖 · 离线可装 · 启动即拉起 8765–8768'),
        ('cube', 'v', VIOLET, '鸿蒙电脑 2in1 · 7.0.2 signed HAP ≈ 70MB',
         'ArkTS + ArkWeb + NDK libxizhao.so · 同端口 / 同 API / 同令牌（161 路由）· OCR / 解析 / 取证 / 声纹原生 C'),
    ]
    for i, (ic, sfx, col, t, d) in enumerate(envs):
        E.feat_row(s, lx, 3.22 + i * 0.88, lw, 0.82, ic, sfx, col, t, d, tsize=10.4, dsize=8.1, isize=0.46)
    label(s, lx, 5.04, lw, '启动 · 容错 · 运维')
    ops = [
        ('bolt', 'c', CYAN, '一键启动', '桌面端启动即拉起四个本地服务，/ping 自检；鸿蒙电脑 HAP 同样启动即服务'),
        ('network', 'v', VIOLET, '自动容错', '闻简轮询失败退避 1.5s→15s，离线加密队列最多 500 条，回连自动重试上报'),
        ('lock', 'g', GREEN, '运维恢复', '备份 / 恢复 · 自诊断 · 检查点回滚 · 审计链修复 · 令牌轮换（仅 admin）'),
    ]
    for i, (ic, sfx, col, t, d) in enumerate(ops):
        E.inline_row(s, lx, 5.26 + i * 0.46, lw, 0.42, ic, sfx, col, t, d, tsize=9.2, dsize=8.1, isize=0.30)

    rx, rw = 6.88, 5.83
    rows = [
        ('check', 'g', GREEN, '20 项统一测试 · 1202 条断言',
         '四端口 161 路由 · 86 张业务表 · Agent 编排 · 哈希链审计 · 权限与入库等核心链路全部 PASS；全部能力在对应端完成编译'),
        ('clock', 'c', CYAN, '连续 30 分钟运行',
         '演示环境连续运行 30 分钟：4 个服务无中断，事件轮询与队列重试按预期工作'),
        ('shield', 'v', VIOLET, '稳定与恢复机制',
         '检查点回滚 · 审计链校验 / 修复 · 备份恢复 · 用量预算与熔断拦截'),
        ('cube', 'b', BLUE, '可移植交付',
         'Windows 自包含安装包 + 鸿蒙电脑 HAP：离线可装、可用、可验收'),
    ]
    for i, (ic, sfx, col, t, d) in enumerate(rows):
        E.feat_row(s, rx, 2.98 + i * 0.98, rw, 0.90, ic, sfx, col, t, d, tsize=10.6, dsize=8.2, isize=0.46)
    E.notes(s, '部署与稳定性方面：Windows 和鸿蒙电脑双端都能离线安装；桌面端启动即自动拉起 8765–8768 四个本地服务，/ping 自检；'
               '闻简轮询失败自动退避，离线队列最多 500 条回连重试。质量侧，20 项统一测试、1202 条断言全部通过，全部能力已在对应端编译并部分实测，未真机验证环节如实标注；'
               '演示环境连续运行 30 分钟，四个服务无中断。')


# ===========================================================================
# 20 关键创新点与工程边界
# ===========================================================================
def s18_innovation_boundary(prs, page):
    s = content(prs, '创新 · INNOVATION & BOUNDARIES', page, 'INNOVATION & BOUNDARIES · 关键创新与工程边界',
                '关键创新点与工程边界：敢想，也敢把边界写清楚',
                '三项创新：一次采集三级增强 · 供述 × 3D 空间 × 生理信号交叉印证（思路）· 可控的多 Agent 协作', title_size=25)
    innos = [
        ('spark', 'c', CYAN, '一次采集，三级增强',
         '「第一视角感知 → 端侧 3DGS 重建 → 桌面多 Agent 推理」三级接力；同一份现场采集，同时服务会议、现场与卷宗审查三个环节。'),
        ('target', 'v', VIOLET, '交叉印证：空间 · 时间 · 多模态对齐',
         '把讯问供述时间线、现场 3D 空间标注、户型白模与区域匹配、动态还原轨迹、语音 / 声纹线索放到同一案件时间线对齐，辅助发现位置与时间矛盾（仅作辅助线索）；'
         '卷宗 → 3D 现场 AI 自动还原、3D 现场 ↔ 卷宗证据双向锚定让空间与证据链相互印证。'),
        ('shield', 'g', GREEN, '可控的多 Agent 协作',
         '18 Agent + 编排 DAG + 共享黑板 + 提案确认 + 检查点回滚 + 反思双环 + 护栏；写操作不静默，每一步可回放、可回滚；'
         '卷宗六维审查后 AI 生成补正草稿 / 待办，人工确认落库后自动复审对比。'),
    ]
    cw = 3.90
    for i, (ic, sfx, col, t, d) in enumerate(innos):
        x, y, h = ML + i * (cw + 0.195), 1.94, 2.30
        add_card(s, x, y, cw, h, fill=CARD, fill_alpha=0.66, line=col, line_alpha=0.30, radius=0.10, line_w=0.8)
        add_rect(s, x, y, cw, 0.035, fill=col, fill_alpha=0.85, line=None, radius=0.5)
        E.icon_tile(s, x + 0.18, y + 0.16, 0.50, ic, sfx, color=col)
        add_text(s, x + 0.80, y + 0.16, cw - 1.72, 0.34, t, size=12.4, color=WHITE, bold=True, anchor='m')
        add_text(s, x + cw - 1.02, y + 0.20, 0.88, 0.22, f'INNO {i + 1:02d}', size=7.0, color=col, bold=True,
                 align='r', anchor='m', spc=40)
        add_text(s, x + 0.18, y + 0.74, cw - 0.36, 1.48, d, size=8.7, color=SEC, line_spacing=1.30)

    label(s, ML, 4.38, 7.0, '工程边界 · 如实说明（BOUNDARIES）', color=AMBER)
    bounds = [
        ('alert', 'a', AMBER, '感知硬件边界',
         '华为 AI 眼镜 SDK 尚未公开：开发期以闻简手机相机 + FirstPersonSource 抽象等价替代，SDK 就绪后切换采集层。'),
        ('cube', 'b', BLUE, '重建精度边界',
         '端侧 3DGS 重建精度以参考区间标注（受扫描距离、光照与遮挡影响），仅作现场空间态势参考，不作为测量鉴定结论。'),
        ('shield', 'r', ROSE, '结论边界',
         'AI 不输出定罪意见、测谎结论或情绪识别结论；所有 Agent 建议、复核意见、OCR、视觉与语音结果须经人工复核。'),
        ('lock', 'g', GREEN, '数据与演示边界',
         '数据默认仅存本机；界面截图来自真实测试环境，示例案件与人员均为演示用途，不关联真实个人信息。'),
    ]
    bw = 2.91
    for i, (ic, sfx, col, t, d) in enumerate(bounds):
        x, y, h = ML + i * (bw + 0.15), 4.68, 1.72
        add_card(s, x, y, bw, h, fill=CARD, fill_alpha=0.60, line=col, line_alpha=0.26, radius=0.10, line_w=0.7)
        E.icon_tile(s, x + 0.14, y + 0.14, 0.42, ic, sfx, color=col)
        add_text(s, x + 0.64, y + 0.14, bw - 0.74, 0.42, t, size=10.6, color=WHITE, bold=True, anchor='m')
        add_text(s, x + 0.16, y + 0.62, bw - 0.30, 1.02, d, size=8.2, color=SEC, line_spacing=1.24)

    by = 6.50
    add_card(s, ML, by, CW, 0.44, fill=CYAN, fill_alpha=0.07, line=CYAN, line_alpha=0.28, radius=0.14, line_w=0.7)
    add_text(s, ML + 0.2, by, CW - 0.4, 0.44,
             [{'runs': [{'text': '原则：', 'size': 8.8, 'bold': True, 'color': CYAN},
                        {'text': 'AI 仅辅助 · 人工复核；不输出定罪 / 测谎 / 情绪识别结论；数据默认仅存本机，过程可审计、可回滚。',
                         'size': 8.8, 'color': SOFT}]}], align='c', anchor='m')
    E.notes(s, '创新点有三：一是「一次采集三级增强」的三级接力；二是供述时间线、3D 空间坐标与语音声纹等生理线索的交叉印证思路——注意这只是辅助线索，不是结论；'
               '其中卷宗可以经 AI 自动还原为 3D 时空推演，现场 3D 与卷宗证据双向锚定。'
               '三是可控的多 Agent 协作——六维审查发现问题后生成补正草稿与待办，人工确认落库后自动复审并对比前后结果，每一步可回放、可回滚。'
               '同时我们如实写出四条边界：眼镜 SDK 未公开、重建精度只是参考区间、AI 不做定罪或测谎结论、数据与演示边界。')


# ===========================================================================
# 21 应用成效与路线图
# ===========================================================================
def s19_outcomes(prs, page):
    s = content(prs, '成效与路线图 · OUTCOMES', page, 'OUTCOMES & ROADMAP · 应用成效与路线图',
                '应用成效与可量化指标 + 路线图',
                '从「接警」到「组卷」，每个环节都有可量化、可测试、可复核的支撑；并覆盖 openJiuwen 生态能力')
    stats = [('18', '个', '业务 Agent', CYAN), ('17', '个', '现场采集工具', BLUE), ('14', '条', '质控规则', VIOLET),
             ('4', '端口', '本地服务 8765–8768', GREEN), ('86', '张', '业务数据表', AMBER), ('1202', '条', '自动化断言通过', ROSE)]
    w = 1.885
    for i, (n, u, lb, col) in enumerate(stats):
        E.stat_card(s, 0.635 + i * 2.035, 1.86, w, 1.06, n, u, lb, color=col, num_size=23, unit_size=8.5, label_size=7.6)
    outs = [
        ('bolt', 'a', AMBER, '效率提升',
         '期限预警、Agent 巡检与待办清单自动串起关键节点；会议纪要与现场采集即采即传，减少重复录入。'),
        ('shield', 'g', GREEN, '质量前移',
         '六维卷宗审查 + 14 条审讯质控 + 文书校验，把常见瑕疵暴露在提交与移送之前。'),
        ('network', 'v', VIOLET, '生态复用',
         'openJiuwen 适配桥把 4 端口能力变为工具与 Skill；多角色编排与 Skill 复用替代重复开发。'),
    ]
    for i, (ic, sfx, col, t, d) in enumerate(outs):
        x = 0.635 + i * (3.90 + 0.195)
        add_card(s, x, 3.06, 3.90, 1.36, fill=CARD, fill_alpha=0.64, line=col, line_alpha=0.26, radius=0.10, line_w=0.7)
        E.icon_tile(s, x + 0.18, 3.20, 0.48, ic, sfx, color=col)
        add_text(s, x + 0.78, 3.20, 3.90 - 0.90, 0.48, t, size=13.2, color=WHITE, bold=True, anchor='m')
        add_text(s, x + 0.20, 3.74, 3.90 - 0.38, 0.64, d, size=8.4, color=SEC, line_spacing=1.22)
    label(s, 0.635, 4.52, 6.0, '路线图 · ROADMAP')
    roads = [
        ('已交付', GREEN, 'v7.0.2',
         '双端互通闭环 · 鸿蒙电脑 2in1 · 18 Agent 蜂群 · 3DGS 重建 · 户型图/区域匹配/语义层/主动建议/动态还原 · '
         '卷宗六维审查与 AI 补正闭环 · 卷宗→3D 现场 AI 自动还原 · 3D 现场↔卷宗证据双向锚定 · 合规导出 · '
         'openJiuwen 双运行时真实运行（agent-core 2.3s/100.5s + JiuwenSwarm 集群模式 7 成员 7 任务 67.4KB 报告）· '
         '8 项生态资产已发布上线 Hub + 5 Issue/3 PR 已提交 · GitHub 公开仓库'),
        ('持续演进', CYAN, 'NEXT',
         'Agentic Hub 8 项资产持续迭代 · 社区 Issue / PR 评审合入 · 更多 Skill / SwarmSkill · 评测回放与黄金集 · 规模化运行后的前后对比数据'),
        ('探索规划', VIOLET, 'EXPLORE',
         '华为 AI 眼镜 SDK 公开后接入 FirstPersonSource · 更多取证插件与卷宗模板 · 多机协同（保持本地优先与人工复核）'),
    ]
    for i, (title, col, tag, d) in enumerate(roads):
        x, y, h = 0.635 + i * (3.90 + 0.195), 4.78, 2.18
        add_card(s, x, y, 3.90, h, fill=CARD, fill_alpha=0.60, line=col, line_alpha=0.26, radius=0.10, line_w=0.7)
        add_rect(s, x, y, 3.90, 0.035, fill=col, fill_alpha=0.85, line=None, radius=0.5)
        add_text(s, x + 0.20, y + 0.12, 2.6, 0.32, title, size=13.0, color=col, bold=True, anchor='m')
        add_pill(s, x + 3.90 - 1.00, y + 0.16, 0.82, 0.24, tag, color=col, size=7.2, fill_alpha=0.10, outline_alpha=0.40)
        add_text(s, x + 0.20, y + 0.54, 3.90 - 0.40, 1.56,
                 d, size=8.2 if i == 0 else 8.8, color=SEC, line_spacing=1.24 if i == 0 else 1.32)
    E.notes(s, '最后用可验证的指标说话：18 个业务 Agent、17 个采集工具、14 条质控规则、4 个本地端口、86 张业务表、1202 条断言全部通过。'
               '成效体现在效率提升、质量前移、生态复用三点：六维审查后能直接生成补正草稿与待办并自动复审，卷宗可自动还原为 3D 时空推演，现场 3D 与卷宗证据双向锚定。'
               '路线图上，已交付双端闭环、自包含安装包、户型图与区域匹配、语义智能层、动态还原、卷宗↔3D 现场双向联动、AI 补正闭环与 openJiuwen 适配桥；'
               '下一步是回填 Hub 链接与社区 PR、补充规模化对比数据，并在眼镜 SDK 公开后接入 FirstPersonSource。')


# ===========================================================================
# 22 结束页
# ===========================================================================
def s20_end(prs, page):
    s = L.new_slide(prs, 'bg_end.png')
    s.shapes.add_picture(E.LOGO, Inches(6.22), Inches(0.90), Inches(0.90), Inches(0.90))
    add_text(s, ML, 1.86, CW, 0.36, '谢 谢 聆 听', size=15, color=CYAN, bold=True, align='c', anchor='m', spc=300)
    add_text(s, ML, 2.28, CW, 0.72, '智体共生 · 创新无限', size=31, color=WHITE, bold=True, align='c', anchor='m')
    add_text(s, ML, 3.06, CW, 0.30, '首届 openJiuwen 智能体创新大赛 · 复赛 DEMO 答辩　|　设备互联赛道',
             size=10.8, color=(182, 204, 236), align='c', anchor='m')
    add_text(s, ML, 3.42, CW, 0.30,
             '犀照 XIZHAO 7.0.2 · 刑侦全流程 AI 办案中枢　|　参赛团队：犀照_刑侦全流程AI办案中枢　|　2026.12　|　一次采集，三级增强',
             size=10.2, color=(182, 204, 236), align='c', anchor='m')
    dx, dw = 1.32, 10.69
    add_card(s, dx, 4.14, dw, 1.54, fill=CARD, fill_alpha=0.68, line=AMBER, line_alpha=0.34, radius=0.08, line_w=0.8)
    E.icon_tile(s, dx + 0.24, 4.30, 0.46, 'alert', 'a', color=AMBER)
    add_text(s, dx + 0.86, 4.28, 2.4, 0.30, '免责声明', size=11.5, color=AMBER, bold=True, anchor='m')
    add_text(s, dx + 0.86, 4.60, dw - 1.08, 0.96,
             '本演示中的 AI 输出（含 Agent 建议、复核意见、OCR、视觉与语音分析结果）仅作办案辅助，须经办案人员人工复核后方可使用，'
             '不构成鉴定意见、测谎结论或情绪识别结论；系统数据默认存储于本机，界面截图均采自真实测试环境，示例数据仅用于演示。',
             size=9.3, color=(214, 226, 244), line_spacing=1.32)
    E.pill_row(s, dx, 5.88, [('AI 仅辅助 · 人工复核', CYAN), ('本地优先 · 数据不出本机', GREEN), ('可审计 · 可回滚', VIOLET),
                             ('openJiuwen 生态适配', AMBER), ('参赛团队：犀照_刑侦全流程AI办案中枢', BLUE)],
               size=8.4, h=0.30, gap=0.10, max_w=dw)
    add_text(s, ML, 6.62, CW, 0.24, '犀照 XIZHAO · DEMO 答辩 2026　·　GitHub：github.com/quangeshouyou/xizhao-demo　·　' + f'{page:02d} / {E.PAGE_TOTAL:02d}', size=8.0,
             color=(100, 124, 160), align='c', anchor='m')
    E.notes(s, '智体共生，创新无限。犀照 7.0.2 是一次采集、三级增强的完整闭环：闻简在现场采，端侧重建，犀照用 18 个 Agent 推理与审查，'
               '并户型匹配、统一语义层与动态还原把现场空间和办案动作连起来；同时通过 openJiuwen 适配桥把能力变成生态里可复用的工具与 Skill。'
               '最后重申：AI 仅辅助、人工复核，不构成鉴定、测谎或情绪识别结论。感谢各位评委老师，欢迎批评指正。')


SLIDES = [s01_cover, s02_agenda, s03_pain, s04_idea, s05_arch, s06_wenjian_field, s07_swarm, s08_meeting,
          s09_graph_review, s10_forensics, s11_delivery, s12_floorplan_702, s13_semantic_702, s12_security,
          s13_openjiuwen_use, s14_hub_contribution, s15_community, s16_demo_path, s17_deploy_stability,
          s18_innovation_boundary, s19_outcomes, s20_end]


def main():
    E.PAGE_TOTAL = len(SLIDES)
    prs = L.new_presentation()
    for i, fn in enumerate(SLIDES, 1):
        fn(prs, i)
    prs.save(OUT_PPTX)
    print('saved', OUT_PPTX, os.path.getsize(OUT_PPTX), 'slides', len(SLIDES))


if __name__ == '__main__':
    main()
