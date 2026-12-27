/* 犀照 · 案件详情 2.0（案件详情信息架构重构）
 * 目标：默认「精简模式」只显示案件头部 + 分区 Tab + 摘要卡/一键入口；完整面板按需懒渲染，
 * 所有原有面板（含 innov_swarm / innov_memory / innov_surveil / innov_correct / 3D / 实景世界 / 采集 / 审查 / 合规等）
 * 仍挂载在 #detailFields 内、保留原有 DOM 结构与事件逻辑，不改动各模块内部实现。
 * 对外：window.XZCaseDetailV2 = { version, build, getController, ensureSelector, showTab, setMode, closeDetail }
 */
(function () {
  'use strict';
  if (window.XZCaseDetailV2 && window.XZCaseDetailV2.version) return;

  var VERSION = '2.0.0';
  var MODE_KEY = 'xzCaseDetailMode';

  var CASE_TYPE_CN = { THEFT: '盗窃', FRAUD: '诈骗', ROBBERY: '抢劫', ASSAULT: '故意伤害', HOMICIDE: '故意杀人', DRUG: '毒品', TRAFFIC: '交通肇事', OTHER: '其他' };
  var CASE_STATUS = { ACCEPTED: '受案', FILED: '已立案', NOT_FILED: '不予立案', INVESTIGATING: '侦查中', TRANSFERRED: '已移送', SUPPLEMENT: '补充侦查', CLOSED: '已结案', ARCHIVED: '已归档' };
  var SEVERITY = { NORMAL: '一般', HIGH: '重大', CRITICAL: '特别重大' };
  var SWARM_STATUS = { queued: '排队中', running: '运行中', done: '已完成', failed: '失败', cancelled: '已取消', 'done-ai': 'AI完成', 'done-local': '本地完成', 'ai-failed-local': 'AI失败·本地降级', 'ai-failed': 'AI失败' };

  var TABS = [
    { id: 'overview', label: '概览' },
    { id: 'scene', label: '证据与现场' },
    { id: 'review', label: '文书与审查' },
    { id: 'related', label: '期限财物' },
    { id: 'people', label: '人员时间线' },
    { id: 'intel', label: '智能研判' },
    { id: 'audit', label: '审计' }
  ];

  var REL_META = {
    evidence: { label: '证据', rail: '证据', keyList: 'code', kindLabel: '证据' },
    documents: { label: '文书', rail: '文书', keyList: 'title', kindLabel: '文书' },
    deadlines: { label: '期限', rail: '期限', keyList: 'node_type', kindLabel: '期限' },
    properties: { label: '财物', rail: '财物', keyList: 'name', kindLabel: '财物' }
  };

  /* 卡片 → 所属 Tab（用于 ensureSelector 在卡片尚未创建时定位） */
  var CARD_TAB = {
    evidenceList: 'scene', recon: 'scene', cap: 'scene', cp: 'scene', wjs: 'scene', scan: 'scene', push: 'scene',
    review: 'review', docsList: 'review', hy: 'review', cite: 'review', compliance: 'review',
    deadlinesList: 'related', propertiesList: 'related',
    kg: 'intel', swarm: 'intel', surveil: 'intel', memory: 'intel', todos: 'intel', caremem: 'intel', usage: 'intel', reflect: 'intel',
    brain: 'intel', health: 'intel', link: 'intel', sandbox: 'intel', omni: 'intel', testimony: 'intel', nlu: 'intel', multimodal: 'intel', gesture: 'intel', face: 'intel', clues: 'intel', interview: 'intel', smartsearch: 'intel', accessibility: 'intel', caseqa: 'intel', auditpilot: 'intel', docgen: 'intel', autoclue: 'intel', timeline: 'intel', custody: 'intel', qtree: 'intel', transcript: 'intel', fileroute: 'intel', patternlink: 'intel', actionsuggest: 'intel', voiceask: 'intel', reconreg: 'intel', avatar_guide: 'intel', spacetime: 'intel', deadlinewatch: 'intel', eventingest: 'intel', casebrief: 'intel', swarmpanel: 'intel', interroguard: 'intel', contradict: 'intel', evidgaps: 'intel', edata: 'intel', crosscam: 'intel', graphreason: 'intel', mocktrial: 'intel', signdict: 'intel', syncconflict: 'intel', casefile: 'intel', caseaudit: 'intel', proactive: 'intel', reconqa: 'intel', memkg: 'intel', autopilot: 'intel', doccheck: 'intel', graphview: 'intel', voiceauto: 'intel', sigloc: 'intel', equip: 'intel', portrait: 'intel', portraitLink: 'intel'
  };

  var CARD_SPECS = {
    omni: {
      title: '全能中枢 · 统一入口与自主协同',
      sub: '今日简报 / 我该做什么 / 一键联动 / 全案问答 / 案件全景上下文 / 专家状态 / 主动推送 / 历史恢复',
      build: function (ctl, body) {
        if (window.XZOmni && typeof window.XZOmni.attachCaseDetail === 'function') window.XZOmni.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '全能中枢');
      },
      summary: function () { return '统一事件总线 · 全景上下文 · 语义路由 · 蜂群协同'; }
    },
    evidenceList: {
      title: '本案关联证据',
      sub: '按案号筛选本机证据 · 点击条目查看证据详情',
      build: function (ctl, body, card) { if (ctl._buildRelatedList) ctl._buildRelatedList(ctl, body, card, 'evidence'); },
      summary: function (ctl) { var n = ctl.relatedCounts.evidence; return n == null ? '' : ('关联 ' + n + ' 项'); }
    },
    recon: {
      title: '三维现场重建（3DGS 服务）',
      sub: '上传现场照片或视频抽帧 → 提交重建任务并自动轮询进度',
      build: function (ctl, body) {
        if (typeof xappendReconPanel === 'function') xappendReconPanel(body, ctl.caseId);
        else panelMissing(body, '三维现场重建');
      }
    },
    cap: {
      title: '移动采集（闻简回传）',
      sub: '鸿蒙端上传的现场照片 / 文档 / 标尺测量 / 视频等采集成果',
      build: function (ctl, body) {
        if (typeof xappendCapturePanel === 'function') xappendCapturePanel(body, ctl.caseId);
        else panelMissing(body, '移动采集');
      }
    },
    cp: {
      title: '采集会话与卷宗工作台',
      sub: '会话与时间线 · 检查表模板 · OCR 人工复核 · 封签核对 · 卷宗与证据链包',
      build: function (ctl, body) {
        if (typeof xappendCapturePlatformPanel === 'function') xappendCapturePlatformPanel(body, ctl.caseId);
        else panelMissing(body, '采集会话与卷宗工作台');
      }
    },
    wjs: {
      title: '闻简动态',
      sub: '鸿蒙端同步步骤 · 摘要 · 整理动态 · 关联到本案',
      build: function (ctl, body) {
        if (typeof xappendWenjianStepsPanel === 'function') xappendWenjianStepsPanel(body, ctl.caseId);
        else panelMissing(body, '闻简动态');
      }
    },
    scan: {
      title: '多设备协同扫描',
      sub: '鸿蒙设备加入同一会话，上传片段后按公共锚点配准融合',
      build: function (ctl, body) {
        if (typeof xappendScanPanel === 'function') xappendScanPanel(body, ctl.caseId);
        else panelMissing(body, '多设备协同扫描');
      }
    },
    push: {
      title: '闻简主动推送',
      sub: '该案件的设备推送记录与送达确认',
      build: function (ctl, body) {
        if (typeof xappendCasePushPanel === 'function') xappendCasePushPanel(body, ctl.caseId);
        else panelMissing(body, '闻简主动推送');
      }
    },
    review: {
      title: '卷宗六维审查 · AI 智能补正闭环',
      sub: '程序 / 证据 / 期限 / 文书 / 一致性 / 七何要素 · 发现 → 补正 → 复审',
      primary: { label: '快速审查', sel: '.cr-btn-fast', title: '基于当前案件数据快速同步审查（case.review）' },
      build: function (ctl, body) {
        if (typeof xappendCaseReviewPanel === 'function') xappendCaseReviewPanel(body, ctl.caseId);
        else panelMissing(body, '卷宗六维审查');
      }
    },
    docsList: {
      title: '本案关联文书',
      sub: '按案号筛选本机文书 · 点击条目查看文书详情与版本',
      build: function (ctl, body, card) { if (ctl._buildRelatedList) ctl._buildRelatedList(ctl, body, card, 'documents'); },
      summary: function (ctl) { var n = ctl.relatedCounts.documents; return n == null ? '' : ('关联 ' + n + ' 份'); }
    },
    deadlinesList: {
      title: '本案关联期限 / 强制措施',
      sub: '按案号筛选 · 到期时间 / 预警级别 / 法条依据 · 点击条目查看详情',
      build: function (ctl, body, card) { if (ctl._buildRelatedList) ctl._buildRelatedList(ctl, body, card, 'deadlines'); },
      summary: function (ctl) { var n = ctl.relatedCounts.deadlines; return n == null ? '' : ('关联 ' + n + ' 项'); }
    },
    propertiesList: {
      title: '本案涉案财物',
      sub: '按案号筛选 · 扣押 / 保管 / 估价 / 处置状态 · 点击条目查看详情',
      build: function (ctl, body, card) { if (ctl._buildRelatedList) ctl._buildRelatedList(ctl, body, card, 'properties'); },
      summary: function (ctl) { return ctl.relatedCounts.properties == null ? '' : ('关联 ' + ctl.relatedCounts.properties + ' 项'); }
    },
    hy: {
      title: '假设空间与反证分析',
      sub: '竞争假设 · 支持/反驳评分 · 反证质疑与待核实问题',
      build: function (ctl, body) {
        if (typeof xappendHypothesisPanel === 'function') xappendHypothesisPanel(body, ctl.caseId);
        else panelMissing(body, '假设空间与反证分析');
      }
    },
    cite: {
      title: 'AI 结论引用校验',
      sub: '结论文本必须可回链证据；无引用自动降级/拒答',
      build: function (ctl, body) {
        if (typeof xappendCiteVerifyPanel === 'function') xappendCiteVerifyPanel(body, ctl.caseId);
        else panelMissing(body, 'AI 结论引用校验');
      }
    },
    compliance: {
      title: '合规导出 · 哈希清单 / OFD / PDF/A / 卷宗打包 / 推理链',
      sub: 'SHA-256 / SM3 哈希清单 · OFD · PDF/A · 卷宗打包 · 推理链导出',
      build: function (ctl, body) {
        if (typeof xappendCompliancePanel === 'function') xappendCompliancePanel(body, ctl.caseId, ctl.detail);
        else panelMissing(body, '合规导出');
      }
    },
    kg: {
      title: '案件全景知识图谱',
      sub: '节点 / 关系边 / 未解决冲突 · 搜索、重建、治理重验、导出 PNG',
      build: function (ctl, body) {
        var ov = null;
        if (typeof xappendCaseOverview === 'function') ov = xappendCaseOverview(body, ctl.caseId, ctl.detail);
        if (typeof xappendKgPanel === 'function') xappendKgPanel(body, ctl.caseId, ov);
        else panelMissing(body, '知识图谱');
      },
      summary: function (ctl) {
        return ctl.kgPromise.then(function (k) {
          if (!k || !k.ok) return '知识图谱读取失败';
          return '节点 ' + k.nodes + ' · 边 ' + k.edges + ' · 冲突 ' + k.conflicts + (k.persons.length ? (' · 人员 ' + k.persons.length) : '');
        });
      }
    },
    swarm: {
      title: '蜂群智能研判',
      sub: '现场 / 证据 / 人员 / 时间线 / 资金财物 / 监控 / 文书 / 期限多专家并行推演',
      primary: { label: '发起研判', sel: '.sw-btn.primary', title: '展开并直接发起蜂群研判（默认标准模式）' },
      build: function (ctl, body) {
        if (window.XzSwarm && typeof window.XzSwarm.attachPanel === 'function') window.XzSwarm.attachPanel(body, ctl.caseId);
        else panelMissing(body, '蜂群研判');
      },
      summary: function (ctl) {
        return ctl.action('case.swarm.list', { case_id: ctl.caseId, limit: 10 }).then(function (r) {
          if (!r || r.ok === false) return '';
          var runs = Array.isArray(r.runs) ? r.runs : [];
          if (!runs.length) return '尚未发起研判';
          var latest = runs[0] || {};
          return '历史研判 ' + runs.length + ' 次 · 最近：' + (SWARM_STATUS[latest.status] || latest.status || '—');
        });
      }
    },
    brain: {
      title: '自主侦查大脑',
      sub: '定时/事件触发自主循环 · 全景评估 → 侦查计划 → 安全动作 → 今日简报（可确认/回滚/审计）',
      build: function (ctl, body) {
        if (window.XzBrain && typeof window.XzBrain.attachCaseDetail === 'function') window.XzBrain.attachCaseDetail(body, ctl.caseId, ctl.detail);
        else panelMissing(body, '自主侦查大脑');
      },
      summary: function (ctl) {
        return ctl.action('case.brain.status', { case_id: ctl.caseId }).then(function (r) {
          if (!r || r.ok === false) return '';
          if (!r.decision_count) return '尚未运行自主循环';
          return '决策 ' + r.decision_count + ' 次 · ' + (r.paused ? '已暂停' : (r.enabled ? '运行中' : '未启用')) + ' · 待确认 ' + (r.pending_actions || 0);
        });
      }
    },
    health: {
      title: '案件健康度体检',
      sub: '10 维可解释评分 · 风险雷达 · 整改建议一键转待办 / 导出体检报告',
      primary: { label: '重新体检', sel: '.ah-btn.primary', title: '展开并重新计算案件健康度（写入快照）' },
      build: function (ctl, body) {
        if (window.XzHealth && typeof window.XzHealth.attachCaseDetail === 'function') window.XzHealth.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '案件健康度体检');
      },
      summary: function (ctl) {
        return ctl.action('case.health.get', { case_id: ctl.caseId }).then(function (r) {
          if (!r || r.ok === false) return '';
          return '健康度 ' + Number(r.score || 0).toFixed(1) + '（' + (r.grade || '') + ' · ' + (r.grade_label || '') + '）· 问题 ' + ((r.issues || []).filter(function (i) { return i.status === 'open'; }).length) + ' 项';
        });
      }
    },
    testimony: {
      title: '言景核验 · 证言 × 3D 现场',
      sub: '陈述空间语义 × 视线遮挡/距离/位置物理核查（逐条一致性 · 跨证言冲突）',
      build: function (ctl, body) {
        if (window.XzTestimony && typeof window.XzTestimony.attachCaseDetail === 'function') window.XzTestimony.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '言景核验');
      },
      summary: function () { return '证言 × 3D 现场物理一致性核验'; }
    },

    nlu: {
      title: '全流程语义理解（自研 NLU）',
      sub: '中文意图 / 槽位 / 多意图 / 指代 / 否定 / 澄清 · 离线规则引擎（覆盖全流程）',
      build: function (ctl, body) {
        if (window.XzNlu && typeof window.XzNlu.attachCaseDetail === 'function') window.XzNlu.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '全流程语义理解');
      },
      summary: function () { return '自然语言 → 意图/槽位/动作计划（全流程，含确认与澄清）'; }
    },
    multimodal: {
      title: '多模态语义融合中心',
      sub: '文字 / 语音转写 / 手势 / 手语 / 唇语 / 表情线索 → 统一时间线与跨模态冲突',
      build: function (ctl, body) {
        if (window.XzMultimodal && typeof window.XzMultimodal.attachCaseDetail === 'function') window.XzMultimodal.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '多模态语义融合中心');
      },
      summary: function () { return '跨模态融合 · 一致/冲突检测 · 无障碍应答（仅辅助，须人工复核）'; }
    },
    gesture: {
      title: '手势 / 动作 / 手语识别（本地 · 可校准）',
      sub: '21 关键点静态手势 + 动态动作 + 手语词形 + DTW 本地模板校准（浏览器摄像头）',
      build: function (ctl, body) {
        if (window.XZMultimodalGesture && typeof window.XZMultimodalGesture.attachPanel === 'function') window.XZMultimodalGesture.attachPanel(body);
        else panelMissing(body, '手势/手语识别');
      },
      summary: function () { return '手势/动作/手语识别（本地模型 + 模板校准）'; }
    },
    face: {
      title: '微表情 / 唇动 / 唇语线索（本地自研）',
      sub: '人脸分区运动/帧差 · 微表情候选 · 唇动与静音说话 · 唇语模板校准（仅辅助线索）',
      build: function (ctl, body) {
        if (window.XZMultimodalFace && typeof window.XZMultimodalFace.attachPanel === 'function') window.XZMultimodalFace.attachPanel(body);
        else panelMissing(body, '微表情/唇语线索');
      },
      summary: function () { return '微表情候选 · 唇动/静音说话 · 唇语线索（不构成情绪/测谎结论）'; }
    },
    clues: {
      title: '询问线索时间线（多模态落库）',
      sub: '语音/手语/手势/唇语/表情线索按案件落库、排序、筛选与导出（哈希链审计）',
      build: function (ctl, body) {
        if (window.XzClues && typeof window.XzClues.attachCaseDetail === 'function') window.XzClues.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '询问线索时间线');
      },
      summary: function () { return '多模态询问线索时间线（持久化·可导出）'; }
    },
    interview: {
      title: '询问 / 讯问提纲（大模型辅助）',
      sub: '按目标与证言/矛盾/线索由大模型生成结构化问题、依据、追问与合法性提醒（须人工审核）',
      build: function (ctl, body) {
        if (window.XzInterview && typeof window.XzInterview.attachCaseDetail === 'function') window.XzInterview.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '询问提纲');
      },
      summary: function () { return '大模型生成询问提纲（问题/目的/依据/追问/人工审核）'; }
    },
    smartsearch: {
      title: '全流程智能检索 · 相似案推荐',
      sub: '自然语言查询 → 大模型理解与库内候选重排（只选真实库内条目并回填元信息）',
      build: function (ctl, body) {
        if (window.XzSmartSearch && typeof window.XzSmartSearch.attachCaseDetail === 'function') window.XzSmartSearch.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '全流程智能检索');
      },
      summary: function () { return '大模型语义检索案件/证据/文书/记忆 + 相似案推荐'; }
    },
    accessibility: {
      title: '无障碍双向询问（手语·3D数字人·全双工语音）',
      sub: '办案人员文字/全双工语音 → 3D 数字人手语；听障者手语/文字 → 大模型整理 → 全双工语音回复',
      build: function (ctl, body) {
        if (window.XZAccessibilityLoop && typeof window.XZAccessibilityLoop.attach === 'function') window.XZAccessibilityLoop.attach(body, { caseId: ctl.caseId });
        else panelMissing(body, '无障碍双向询问');
      },
      summary: function () { return '手语 ↔ 3D数字人 ↔ 全双工实时语音 双向询问闭环'; }
    },
    caseqa: {
      title: '案件全知问答（真实数据·可核对引用）',
      sub: '只读汇总本案真实数据交大模型回答，引用必须是库内真实记录（无依据明说不知道）',
      build: function (ctl, body) {
        if (window.XzCaseQa && typeof window.XzCaseQa.attachCaseDetail === 'function') window.XzCaseQa.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '案件全知问答');
      },
      summary: function () { return '大模型基于本案真实数据问答（带引用/数据不足提示）'; }
    },
    auditpilot: {
      title: '案卷矛盾与缺口巡检（大模型）',
      sub: '只读扫描本案证据/文书/期限/现场/线索 → 问题清单、缺失项、优先级与建议待办（须人工复核）',
      build: function (ctl, body) {
        if (window.XzAuditPilot && typeof window.XzAuditPilot.attachCaseDetail === 'function') window.XzAuditPilot.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '案卷巡检');
      },
      summary: function () { return '大模型案卷矛盾/缺口巡检与整改建议'; }
    },
    docgen: {
      title: '文书草稿生成（大模型·须人工核对）',
      sub: '询问笔录/讯问笔录/案件小结/工作汇报等规范草稿；未提供信息标“待补充”，不编造事实签名',
      build: function (ctl, body) {
        if (window.XzDocGen && typeof window.XzDocGen.attachCaseDetail === 'function') window.XzDocGen.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '文书草稿生成');
      },
      summary: function () { return '大模型文书草稿（占位符/合规提醒/人工核对）'; }
    },
    autoclue: {
      title: '多模态线索自动采集器',
      sub: '从言景核验/多模态融合/手势·手语·表情·唇语结果自动抽取线索并幂等写入询问线索时间线',
      build: function (ctl, body) {
        if (window.XZAutoClue && typeof window.XZAutoClue.attachCaseDetail === 'function') window.XZAutoClue.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '线索自动采集');
      },
      summary: function () { return '言景/多模态结果 → 线索自动抽取与幂等入库'; }
    },
    timeline: {
      title: '案件时间线自动重建',
      sub: '只读汇总本案证据/文书/期限/线索/事件/记忆等时间记录，统一排序并可选大模型阶段与异常标注',
      build: function (ctl, body) {
        if (window.XzTimeline && typeof window.XzTimeline.attachCaseDetail === 'function') window.XzTimeline.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '案件时间线');
      },
      summary: function () { return '真实数据时间线（可选大模型增强，须人工复核）'; }
    },
    custody: {
      title: '证据保管链 / 哈希链审计',
      sub: '按证据列出哈希/来源/时间/保管记录与审计哈希链事件，定位缺失与链异常',
      build: function (ctl, body) {
        if (window.XzCustody && typeof window.XzCustody.attachCaseDetail === 'function') window.XzCustody.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '证据保管链审计');
      },
      summary: function () { return '证据哈希/保管链与审计链可视审计'; }
    },
    qtree: {
      title: '案件追问树（大模型）',
      sub: '围绕主题由大模型生成层级追问树（目的/依据/相关证据），可折叠查看与导出（须人工审核）',
      build: function (ctl, body) {
        if (window.XzQTree && typeof window.XzQTree.attachCaseDetail === 'function') window.XzQTree.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '案件追问树');
      },
      summary: function () { return '大模型层级追问树（问题/目的/依据/证据）'; }
    },
    transcript: {
      title: '询问实时同传记录',
      sub: '语音转文字分段字幕 / 手动追加 / 会话持久化 + 大模型摘要与待核实问题',
      build: function (ctl, body) {
        if (window.XzTranscript && typeof window.XzTranscript.attachCaseDetail === 'function') window.XzTranscript.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '询问实时同传记录');
      },
      summary: function () { return '询问会话转写字幕（ASR/手动）+ 大模型摘要'; }
    },
    fileroute: {
      title: '证据文件智能分拣与规范命名',
      sub: '大模型建议归档分类/规范文件名/标签/类型/置信度与理由（仅建议，不改文件）',
      build: function (ctl, body) {
        if (window.XzFileRoute && typeof window.XzFileRoute.attachCaseDetail === 'function') window.XzFileRoute.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '文件智能分拣');
      },
      summary: function () { return '大模型文件分类/规范命名建议（可导出改名计划）'; }
    },
    patternlink: {
      title: '跨案手法 / 特征碰撞',
      sub: '只读汇总多个真实案件，大模型找出相似手法案件对、共享特征、差异与依据（须人工复核）',
      build: function (ctl, body) {
        if (window.XzPatternLink && typeof window.XzPatternLink.attachCaseDetail === 'function') window.XzPatternLink.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '跨案手法碰撞');
      },
      summary: function () { return '大模型跨案相似手法研判（真实案件候选·反幻觉）'; }
    },
    actionsuggest: {
      title: '今日行动建议（大模型 · 全流程工作台）',
      sub: '汇总真实期限/待办/巡检问题/线索 → 大模型按紧急度给出今日优先行动与依据',
      build: function (ctl, body) {
        if (window.XzActionSuggest && typeof window.XzActionSuggest.attachCaseDetail === 'function') window.XzActionSuggest.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '今日行动建议');
      },
      summary: function () { return '大模型今日行动建议（真实依据 refs）'; }
    },
    voiceask: {
      title: '语音查案 · 全双工',
      sub: '说话提问→ASR→/ask/case真实案件问答→全双工实时语音回答（非 TTS）+ 引用',
      build: function (ctl, body) {
        if (window.XZVoiceAsk && typeof window.XZVoiceAsk.attachCaseDetail === 'function') window.XZVoiceAsk.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '语音查案');
      },
      summary: function () { return '语音提问+全双工实时语音回答（禁止 TTS）'; }
    },
    reconreg: {
      title: '重建结果登记为证据（SHA-256 · 审计链）',
      sub: '照片/视频重建产物自动计算 SHA-256、写入证据表（去重）并记入哈希链审计',
      build: function (ctl, body) {
        if (window.XzReconReg && typeof window.XzReconReg.attachCaseDetail === 'function') window.XzReconReg.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '重建证据登记');
      },
      summary: function () { return '重建结果→证据+哈希+审计链（写操作，须人工确认）'; }
    },
    avatar_guide: {
      title: '现场 3D 数字人讲解（语音 / 手语）',
      sub: '大模型生成讲解稿→3D 二次元数字人 + 全双工实时语音/3D 手语逐句讲解与字幕',
      build: function (ctl, body) {
        if (window.XZAvatarGuide && typeof window.XZAvatarGuide.attachCaseDetail === 'function') window.XZAvatarGuide.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '3D 数字人讲解');
      },
      summary: function () { return '3D 数字人讲解（全双工语音 + 手语，非 TTS）'; }
    },
    spacetime: {
      title: '时空轨迹可达性核验',
      sub: '按现场地图/事件时间地点与步行/驾车速度推算可行性，标出不可能、紧张与同现巧合（须以真实勘查为准）',
      build: function (ctl, body) {
        if (window.XzSpacetime && typeof window.XzSpacetime.attachCaseDetail === 'function') window.XzSpacetime.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '时空可达性核验');
      },
      summary: function () { return '时空可达性/同现可能性推算（纯计算，可追溯）'; }
    },
    deadlinewatch: {
      title: '法定期限督办看板',
      sub: '真实期限表分级（逾期/4h 紧急/12h 高/24h 中/72h 低）+ 大模型整改建议，逾期优先',
      build: function (ctl, body) {
        if (window.XzDeadlineWatch && typeof window.XzDeadlineWatch.attachCaseDetail === 'function') window.XzDeadlineWatch.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '期限督办');
      },
      summary: function () { return '期限分级督办 + 大模型建议（确定性清单兜底）'; }
    },
    eventingest: {
      title: '多源事件归集（写入哈希链）',
      sub: '文本行/JSON/监控分析结果宽松解析 → 写入本案事件表与哈希链并记审计（写操作，须人工确认）',
      build: function (ctl, body) {
        if (window.XzEventIngest && typeof window.XzEventIngest.attachCaseDetail === 'function') window.XzEventIngest.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '事件归集');
      },
      summary: function () { return '多源事件→案件事件哈希链（写操作，须确认）'; }
    },
    casebrief: {
      title: '案件一页纸简报（大模型）',
      sub: '只读汇总真实案件数据→大模型生成要点/进展/风险/下一步，引用逐条过滤为库内真实记录',
      build: function (ctl, body) {
        if (window.XzCaseBrief && typeof window.XzCaseBrief.attachCaseDetail === 'function') window.XzCaseBrief.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '一页纸简报');
      },
      summary: function () { return '大模型一页纸简报（反幻觉真实引用）'; }
    },
    swarmpanel: {
      title: '蜂群专案组（多角色协同研判裁决）',
      sub: '侦查/法医/痕检/法制/检察/辩护多视角基于真实案件数据独立研判，再主持裁决争议、共识与下一步（反幻觉引用）',
      build: function (ctl, body) {
        if (window.XzSwarmPanel && typeof window.XzSwarmPanel.attachCaseDetail === 'function') window.XzSwarmPanel.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '蜂群专案组');
      },
      summary: function () { return '多角色协同研判+裁决（真实数据引用，须人工复核）'; }
    },
    interroguard: {
      title: '讯问合规实时护航',
      sub: '真实时长/侦查人数/权利告知/未成年人程序检查 + 大模型语义识别威胁、引诱、诱供、疲劳审讯等风险并给原文引语与建议',
      build: function (ctl, body) {
        if (window.XzInterroGuard && typeof window.XzInterroGuard.attachCaseDetail === 'function') window.XzInterroGuard.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '讯问合规护航');
      },
      summary: function () { return '讯问合规规则+大模型语义护航（辅助，不替代法制审核）'; }
    },
    contradict: {
      title: '口供/陈述矛盾矩阵',
      sub: '只读汇总询问/转写/文书/线索等陈述并按事实点对齐，大模型识别矛盾与一致点（逐条原文引用，反幻觉）',
      build: function (ctl, body) {
        if (window.XzContradict && typeof window.XzContradict.attachCaseDetail === 'function') window.XzContradict.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '口供矛盾矩阵');
      },
      summary: function () { return '多源陈述事实点对齐与矛盾发现（quote 原文可核对）'; }
    },
    evidgaps: {
      title: '待补证据清单',
      sub: '基于案件类型与现有真实证据，大模型给出应取未取证据、理由、优先级与取证建议（真实引用，须人工复核）',
      build: function (ctl, body) {
        if (window.XzEvidGaps && typeof window.XzEvidGaps.attachCaseDetail === 'function') window.XzEvidGaps.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '待补证据清单');
      },
      summary: function () { return '应取未取证据清单与取证建议（反幻觉引用）'; }
    },
    edata: {
      title: '多源电子数据解析（话单/流水/聊天记录）',
      sub: '纯 C 宽松解析 CSV/JSON/文本→归一记录与确定性统计，大模型分析可疑点与人物（记录 id 反幻觉校验）',
      build: function (ctl, body) {
        if (window.XzEdata && typeof window.XzEdata.attachCaseDetail === 'function') window.XzEdata.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '电子数据解析');
      },
      summary: function () { return '话单/流水/聊天记录解析+统计+大模型可疑点'; }
    },
    crosscam: {
      title: '跨镜轨迹串联',
      sub: '多路监控/事件同主体跨镜串联：位置/时间/速度可达判定 + 大模型关联依据与缺口（反幻觉引用）',
      build: function (ctl, body) {
        if (window.XzCrosscam && typeof window.XzCrosscam.attachCaseDetail === 'function') window.XzCrosscam.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '跨镜轨迹串联');
      },
      summary: function () { return '跨摄像头轨迹串联与可达性判定（线索辅助）'; }
    },
    graphreason: {
      title: '关系 / 资金图谱推理',
      sub: '基于真实人员/财物/证据/事件等构图，大模型找团伙聚类、中心节点、关系路径与异常闭环（反幻觉）',
      build: function (ctl, body) {
        if (window.XzGraphReason && typeof window.XzGraphReason.attachCaseDetail === 'function') window.XzGraphReason.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '关系/资金图谱推理');
      },
      summary: function () { return '真实关系图谱 + 大模型团伙/中心/异常推理'; }
    },
    mocktrial: {
      title: '审查预演 / 质证沙盘',
      sub: '大模型模拟检方举证、辩方质证、法官归纳，定位证据薄弱点与补强建议（模拟演练·非结论·须人工复核）',
      build: function (ctl, body) {
        if (window.XzMockTrial && typeof window.XzMockTrial.attachCaseDetail === 'function') window.XzMockTrial.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '审查预演/质证沙盘');
      },
      summary: function () { return '检/辩/审视角质证预演与补强建议（非定罪量刑结论）'; }
    },
    signdict: {
      title: '手语词典管理与校验（8202 词 + 自定义导入）',
      sub: '导入 8214 授权/自定义手语词表、去重合并与持久化；校验拼音/重复/格式并导出 JSON/CSV 与校验报告',
      build: function (ctl, body) {
        if (window.XzSignDictAdmin && typeof window.XzSignDictAdmin.attachCaseDetail === 'function') window.XzSignDictAdmin.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '手语词典管理');
      },
      summary: function () { return '手语词典导入/校验/导出（8202 基础词 + 自定义）'; }
    },
    syncconflict: {
      title: '跨端同步冲突中心',
      sub: '真实检测多端同步冲突/重复/状态不一致 → 人工选择保留本地/远端/合并/忽略并写入解决记录与审计',
      build: function (ctl, body) {
        if (window.XzSyncConflict && typeof window.XzSyncConflict.attachCaseDetail === 'function') window.XzSyncConflict.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '同步冲突中心');
      },
      summary: function () { return '同步冲突检测与人工解决（写操作须确认并审计）'; }
    },
    casefile: {
      title: '卷宗一键组卷 / 归档体检',
      sub: '按真实文书/证据/报告生成规范三卷目录、封面、卷内目录、页码估算与缺项体检，可导出 Markdown',
      build: function (ctl, body) {
        if (window.XzCaseFile && typeof window.XzCaseFile.attachCaseDetail === 'function') window.XzCaseFile.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '卷宗组卷');
      },
      summary: function () { return '真实案件材料组卷 + 缺项体检 + Markdown 导出'; }
    },
    caseaudit: {
      title: '案件终检报告',
      sub: '综合证据完整性/保管链/期限/冲突/文书/时间线/讯问/线索/重建的确定性终检 + 大模型总结与整改建议（反幻觉）',
      build: function (ctl, body) {
        if (window.XzCaseAudit && typeof window.XzCaseAudit.attachCaseDetail === 'function') window.XzCaseAudit.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '案件终检');
      },
      summary: function () { return '全维度终检清单 + 大模型风险/建议（反幻觉引用）'; }
    },
    proactive: {
      title: '案件主动助手（期限/待办/冲突/证据/文书）',
      sub: '只读扫描真实库生成主动提醒 → 分级展示并可逐条已读确认（写确认记录与审计）',
      build: function (ctl, body) {
        if (window.XzProactive && typeof window.XzProactive.attachCaseDetail === 'function') window.XzProactive.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '主动助手');
      },
      summary: function () { return '主动提醒扫描与已读确认（审计）'; }
    },
    reconqa: {
      title: '现场重建质检 / 补拍建议',
      sub: '读取真实重建任务/模型/扫描会话与 meta，评估尺寸比例尺、锚点、质量指标并给出对应补拍补录清单',
      build: function (ctl, body) {
        if (window.XzReconQa && typeof window.XzReconQa.attachCaseDetail === 'function') window.XzReconQa.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '重建质检');
      },
      summary: function () { return '三维重建成果质检 + 补拍建议（真实指标，不编造）'; }
    },
    memkg: {
      title: '长期记忆 / 知识库沉淀',
      sub: '从办案经验沉淀带来源引用可追溯的条目到 case_memory（去重/更新/删除写审计），并真实检索',
      build: function (ctl, body) {
        if (window.XzMemKg && typeof window.XzMemKg.attachCaseDetail === 'function') window.XzMemKg.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '记忆知识库');
      },
      summary: function () { return '记忆知识库沉淀/检索/删除（写操作写审计）'; }
    },
    sigloc: {
      title: '应急信号定位（星闪/蓝牙/Wi-Fi 多机交叉 · 生命探测 · ARPA 预测）',
      sub: '闻简扫描星闪/Bluetooth/Wi-Fi/GNSS 上报 → 两台交叉/锚点自校准/指纹 kNN/生命探测融合 → 方位·距离·高度·速度矢量·CPA/TCPA·雷达图；支持自然语言/语音语义定位',
      build: function (ctl, body) {
        if (window.XzSigLoc && typeof window.XzSigLoc.attachCaseDetail === 'function') window.XzSigLoc.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '应急信号定位');
      },
      summary: function () { return '星闪/蓝牙/Wi-Fi 多机交叉定位 + 生命探测/矢量 ARPA + 语义指令'; }
    },
    equip: {
      title: '警用装备智能中枢（全类别装备 · 语义调度 · 蜂群任务 · 装备联动）',
      sub: '无人机/机器狗/无人船/执法记录仪/布控球/生命探测/热成像/AR眼镜/电子脚环/PDT/警车/检测/取证/PDA/UWB/网关 登记与遥测；自然语言语义调度、蜂群任务、健康巡检、生命探测/热成像自动联动信号定位',
      build: function (ctl, body) {
        if (window.XzEquip && typeof window.XzEquip.attachCaseDetail === 'function') window.XzEquip.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '警用装备智能中枢');
      },
      summary: function () { return '21 类警用装备统一接入 + 大模型语义调度 + 蜂群任务 + 装备联动 + 健康巡检'; }
    },
    portrait: {
      title: '模拟画像室（嫌疑人 / 物证物体 / 车辆交通工具 / 现场瞬间还原）',
      sub: '全量细节分层拼图（离线可用）→ 口述/群众描述 AI 抽取特征 → AI 精修（拼图图生图）→ 多人/多物/多车/现场环境还原图（可结合现场事后补拍照片）→ 保存入库并入证据链（SHA-256 + 保管链 + 审计 + 时间线）',
      build: function (ctl, body) {
        if (window.XzPortrait && typeof window.XzPortrait.attachCaseDetail === 'function') window.XzPortrait.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '模拟画像室');
      },
      summary: function () { return '口述描述→分层拼图画像/现场还原拼图→AI 精修/写实→存入证据链'; }
    },
    portraitLink: {
      title: '模拟画像联动（画像成果 → 言景核验 / 动态还原 / 推演沙盘）',
      sub: '读取本案已保存的模拟画像/现场还原图（真实数据，含缩略图/类型/特征摘要），一键联动言景核验、动态还原、推演沙盘或继续编辑画像',
      build: function (ctl, body) {
        var TYPE_CN = { suspect: '嫌疑人', vehicle: '车辆', evidence: '物证', object: '物证', scene: '现场还原' };
        function scrollToCard(id) {
          try {
            var n = document.querySelector('.cd2-card[data-cd2-card="' + id + '"]');
            if (n && n.scrollIntoView) n.scrollIntoView({ block: 'start', behavior: 'smooth' });
          } catch (e) {}
        }
        function mkBtn(label, title, fn) {
          var b = el('button', 'cd2-btn', label);
          b.type = 'button';
          if (title) b.title = title;
          b.onclick = function () { try { fn(); } catch (e) { try { toastSafe('操作失败：' + (e && e.message ? e.message : e)); } catch (e2) {} } };
          return b;
        }
        function featsummary(f) {
          if (!f || typeof f !== 'object') return '';
          var parts = [];
          Object.keys(f).forEach(function (k) {
            if (parts.length >= 4) return;
            var v = f[k];
            if (v === undefined || v === null || v === '') return;
            if (typeof v === 'object') return;
            parts.push(String(v));
          });
          return parts.join(' / ').slice(0, 90);
        }
        var wrap = el('div');
        wrap.style.cssText = 'display:flex;flex-direction:column;gap:10px';
        var bar = el('div');
        bar.style.cssText = 'display:flex;gap:8px;flex-wrap:wrap;align-items:center';
        bar.appendChild(mkBtn('言景核验', '携带画像打开言景核验（证言×3D现场）', function () { ctl.showTab('intel'); ctl.expandCard('testimony', true); scrollToCard('testimony'); }));
        bar.appendChild(mkBtn('动态还原', '打开本案现场3D并进入动态还原面板', function () {
          ctl.openScene3D();
          setTimeout(function () { try { var b = document.getElementById('s3DynBtn'); if (b) b.click(); } catch (e) {} }, 900);
        }));
        bar.appendChild(mkBtn('推演沙盘', '打开本案智能假设推演/时空沙盘', function () { ctl.showTab('intel'); ctl.expandCard('sandbox', true); scrollToCard('sandbox'); }));
        bar.appendChild(mkBtn('现场3D', '打开本案现场3D', function () { ctl.openScene3D(); }));
        bar.appendChild(mkBtn('继续编辑画像', '打开模拟画像室（带入本案）', function () {
          if (window.XzPortrait && typeof window.XzPortrait.open === 'function') window.XzPortrait.open(ctl.caseId);
          else { ctl.showTab('intel'); ctl.expandCard('portrait', true); scrollToCard('portrait'); }
        }));
        wrap.appendChild(bar);
        var listBox = el('div');
        listBox.style.cssText = 'display:flex;flex-wrap:wrap;gap:8px';
        listBox.appendChild(el('div', 'cd2-loading', '正在读取本案模拟画像成果…'));
        wrap.appendChild(listBox);
        body.appendChild(wrap);
        var apiBase = (window.__xzApiBase || 'http://127.0.0.1:8766').replace(/\/+$/, '');
        fetch(apiBase + '/portrait/list?case_id=' + encodeURIComponent(ctl.caseId) + '&limit=8&with_png=1', { cache: 'no-store' }).then(function (r) { return r.json(); }).then(function (res) {
          var arr = (res && res.portraits) || [];
          listBox.innerHTML = '';
          if (!arr.length) {
            listBox.appendChild(el('div', 'cd2-empty', '本案暂无已保存的模拟画像/现场还原图。可点「继续编辑画像」在模拟画像室创作并保存入库。'));
          } else {
            arr.forEach(function (it) {
              if (!it || typeof it !== 'object') return;
              var cardEl = el('div');
              cardEl.style.cssText = 'flex:1 1 220px;max-width:260px;border:1px solid rgba(23,38,74,.12);border-radius:12px;background:#fff;padding:8px;display:flex;flex-direction:column;gap:6px';
              var img = document.createElement('img');
              img.alt = it.name || '模拟画像';
              img.style.cssText = 'width:100%;height:120px;object-fit:cover;border-radius:8px;background:#f1f5f9;cursor:pointer';
              if (it.png_b64) img.src = 'data:image/png;base64,' + it.png_b64;
              img.onclick = function () { if (window.XzPortrait && typeof window.XzPortrait.open === 'function') window.XzPortrait.open(ctl.caseId); };
              cardEl.appendChild(img);
              var title = el('div');
              title.style.cssText = 'font-size:12.5px;font-weight:700;color:#16203a;white-space:nowrap;overflow:hidden;text-overflow:ellipsis';
              title.textContent = it.name || '未命名';
              title.title = it.name || '';
              cardEl.appendChild(title);
              var meta = el('div');
              meta.style.cssText = 'font-size:11px;color:#475569';
              meta.textContent = (TYPE_CN[it.target_type] || it.target_type || '画像') + (it.ai_generated ? ' · AI 辅助' : '') + (it.created_at ? ' · ' + String(it.created_at).slice(0, 16) : '');
              cardEl.appendChild(meta);
              var fs = featsummary(it.features);
              if (fs) {
                var fe = el('div');
                fe.style.cssText = 'font-size:11px;color:#334155;line-height:1.45;max-height:48px;overflow:hidden';
                fe.textContent = '特征：' + fs;
                fe.title = fs;
                cardEl.appendChild(fe);
              }
              if (it.note) {
                var ne = el('div');
                ne.style.cssText = 'font-size:11px;color:#64748b;white-space:nowrap;overflow:hidden;text-overflow:ellipsis';
                ne.textContent = '备注：' + it.note;
                ne.title = it.note;
                cardEl.appendChild(ne);
              }
              listBox.appendChild(cardEl);
            });
          }
          var scenes = arr.filter(function (x) { return x && x.target_type === 'scene'; }).length;
          if (typeof ctl.updateCardSummary === 'function') ctl.updateCardSummary('portraitLink', '本案已保存画像/还原图 ' + arr.length + ' 张' + (scenes ? ('（含现场还原 ' + scenes + ' 张）') : '（尚无现场还原图）'));
        }).catch(function () {
          listBox.innerHTML = '';
          listBox.appendChild(el('div', 'cd2-empty', '读取本案画像成果失败（后端不可达或画像室数据未初始化）；可点「继续编辑画像」直接进入模拟画像室。'));
        });
      },
      summary: function (ctl) {
        var apiBase = (window.__xzApiBase || 'http://127.0.0.1:8766').replace(/\/+$/, '');
        return fetch(apiBase + '/portrait/list?case_id=' + encodeURIComponent(ctl.caseId) + '&limit=20', { cache: 'no-store' }).then(function (r) { return r.json(); }).then(function (res) {
          var arr = (res && res.portraits) || [];
          if (!arr.length) return '本案暂无画像成果';
          var scenes = arr.filter(function (x) { return x && x.target_type === 'scene'; }).length;
          return '已保存画像/还原图 ' + arr.length + ' 张' + (scenes ? ('（现场还原 ' + scenes + ' 张）') : '（尚无现场还原图）');
        }).catch(function () { return ''; });
      }
    },
    autopilot: {
      title: 'Auto-Pilot 跨模块编排',
      sub: '一句话→大模型规划多步只读能力→真实执行→汇总报告并写审计（白名单能力，不执行写库操作）',
      build: function (ctl, body) {
        if (window.XzAutopilot && typeof window.XzAutopilot.attachCaseDetail === 'function') window.XzAutopilot.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, 'Auto-Pilot 编排');
      },
      summary: function () { return '句子→规划→真实多步执行→报告（审计）'; }
    },
    doccheck: {
      title: '文书合规校验',
      sub: '占位符/必备要素/日期/格式/用语确定性检查 + 大模型审核建议（逐字引用原文，反幻觉）',
      build: function (ctl, body) {
        if (window.XzDocCheck && typeof window.XzDocCheck.attachCaseDetail === 'function') window.XzDocCheck.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '文书合规校验');
      },
      summary: function () { return '文书要素/格式/占位符/用语检查（规则+大模型）'; }
    },
    graphview: {
      title: '案情知识图谱可视化',
      sub: '真实案件关系数据交互式 SVG 图谱：力导向布局、类型着色/筛选、点击节点/边/聚类/路径/异常高亮溯源、导出 SVG/Markdown',
      build: function (ctl, body) {
        if (window.XzGraphView && typeof window.XzGraphView.attachCaseDetail === 'function') window.XzGraphView.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '知识图谱可视化');
      },
      summary: function () { return '真实图谱 SVG 可视化 + 高亮溯源 + 导出'; }
    },
    voiceauto: {
      title: '全局语音助手（全双工语音 → Auto-Pilot）',
      sub: '全双工实时语音提问→自动规划执行→全双工语音播报报告（无 TTS）；与闻简语音助手页联动',
      build: function (ctl, body) {
        if (window.XZVoiceAuto && typeof window.XZVoiceAuto.attachCaseDetail === 'function') window.XZVoiceAuto.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '全局语音助手');
      },
      summary: function () { return '全双工语音提问+Auto-Pilot 执行+语音播报（非 TTS）'; }
    },
    link: {
      title: '跨案件串并 / 并案发现',
      sub: '人员 / 电话 / 证件 / 账户 / 车牌 / 地点 / 证据哈希 / 手法 跨案比对 · 置信度与真实引用',
      primary: { label: '扫描并案', sel: '.lk-btn.primary', title: '展开并与其它案件比对生成并案候选' },
      build: function (ctl, body) {
        if (window.XzLink && typeof window.XzLink.attachCaseDetail === 'function') window.XzLink.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '跨案件串并');
      },
      summary: function (ctl) {
        return ctl.action('case.link.candidates', { case_id: ctl.caseId, status: 'pending', limit: 10 }).then(function (r) {
          if (!r || r.ok === false) return '';
          var n = Array.isArray(r.candidates) ? r.candidates.length : 0;
          return n ? ('待审核并案候选 ' + n + ' 条') : '暂无待审核并案候选';
        });
      }
    },
    sandbox: {
      title: '智能假设推演 / 时空沙盘',
      sub: '嫌疑人/时间/地点/人数/内外应/交通/工具 假设 → 支持·反对·未知证据 + 一致性评分 + 补查清单',
      build: function (ctl, body) {
        if (window.XzSandbox && typeof window.XzSandbox.attachCaseDetail === 'function') window.XzSandbox.attachCaseDetail(body, ctl.caseId);
        else panelMissing(body, '智能假设推演');
      },
      summary: function (ctl) {
        return ctl.action('case.sandbox.runs', { case_id: ctl.caseId, limit: 5 }).then(function (r) {
          if (!r || r.ok === false) return '';
          var n = Array.isArray(r.runs) ? r.runs.length : 0;
          if (!n) return '尚未推演';
          return '历史推演 ' + n + ' 次 · 最近一致性 ' + Number(r.runs[0].consistency || 0).toFixed(1);
        });
      }
    },
    surveil: {
      title: '监控视频智能分析',
      sub: '导入 → 抽帧视觉 AI → 事件聚合 → 关联案件时间线 / 证据 / 待办 / 跨视频碰撞',
      build: function (ctl, body) {
        var panel = null;
        if (window.XzInnovSurveil && typeof window.XzInnovSurveil.attachCaseDetail === 'function') {
          panel = window.XzInnovSurveil.attachCaseDetail(body, ctl.caseId, ctl.detail);
        }
        if (!panel) panelMissing(body, '监控视频智能分析');
        else if (typeof panel.__svDispose === 'function') ctl.addCleanup(function () { try { panel.__svDispose(); } catch (e) {} });
      },
      summary: function (ctl) {
        return ctl.action('surveil.list', { case_id: ctl.caseId }).then(function (r) {
          if (!r || r.ok === false) return '';
          var vs = Array.isArray(r.videos) ? r.videos.length : 0;
          var as = Array.isArray(r.analyses) ? r.analyses.length : 0;
          if (!vs && !as) return '暂未导入监控视频';
          return '视频 ' + vs + ' 段 · 分析 ' + as + ' 个';
        });
      }
    },
    memory: {
      title: '记忆与知识库',
      sub: '长期记忆 · 多级摘要 · 跨素材关联 · 可溯源 [mem:条目ID]',
      build: function (ctl, body) {
        if (window.XzInnovMemory && typeof window.XzInnovMemory.attachCaseDetail === 'function') window.XzInnovMemory.attachCaseDetail(body, ctl.caseId, ctl.detail);
        else panelMissing(body, '记忆与知识库');
      },
      summary: function (ctl) {
        return ctl.action('memory.recall', { case_id: ctl.caseId }).then(function (r) {
          if (!r || r.ok === false) return '';
          var s = r.stats || {};
          return '材料 ' + (Number(s.items) || 0) + ' 条 · 分块 ' + (Number(s.chunks) || 0) + ' 段 · 实体 ' + (Number(s.entities) || 0) + ' 个';
        });
      }
    },
    todos: {
      title: 'Agent 任务清单',
      sub: '本案待办任务 · 状态流转 · 优先级 · 新增/删除',
      build: function (ctl, body) {
        if (typeof xappendAgentTodosPanel === 'function') xappendAgentTodosPanel(body, ctl.caseId);
        else panelMissing(body, 'Agent 任务清单');
      },
      summary: function (ctl) {
        return ctl.xwj('/agent/todos?case_id=' + encodeURIComponent(ctl.caseId) + '&limit=100', { method: 'GET' }, 8000).then(function (d) {
          var arr = Array.isArray(d && d.todos) ? d.todos : [];
          if (!arr.length) return '暂无任务';
          var open = arr.filter(function (t) { return !/^(done|completed|cancelled|canceled)$/i.test(String(t && t.status || '')); }).length;
          return '任务 ' + arr.length + ' 条 · 未完成 ' + open;
        }).catch(function () { return ''; });
      }
    },
    caremem: {
      title: '案件记忆（Agent）',
      sub: '案件事实记忆 · 手动/自动沉淀 · 搜索与删除',
      build: function (ctl, body) {
        if (typeof xappendCaseMemoryPanel === 'function') xappendCaseMemoryPanel(body, ctl.caseId);
        else panelMissing(body, '案件记忆');
      },
      summary: function (ctl) {
        return ctl.xwj('/agent/memory?case_id=' + encodeURIComponent(ctl.caseId) + '&limit=100', { method: 'GET' }, 8000).then(function (d) {
          var arr = Array.isArray(d && d.memory) ? d.memory : [];
          return arr.length ? ('已有记忆 ' + arr.length + ' 条') : '暂无记忆';
        }).catch(function () { return ''; });
      }
    },
    usage: {
      title: 'Agent 用量与预算',
      sub: '最近调用次数 / tokens / 预算上限（仅统计真实调用）',
      build: function (ctl, body) {
        if (typeof xappendAgentUsagePanel === 'function') xappendAgentUsagePanel(body, ctl.caseId);
        else panelMissing(body, 'Agent 用量');
      }
    },
    reflect: {
      title: 'AI 复核记录',
      sub: '起草 → 复核 → 修订的迭代记录与最终文本',
      build: function (ctl, body) {
        if (typeof xappendAgentReflectPanel === 'function') xappendAgentReflectPanel(body, ctl.caseId);
        else panelMissing(body, 'AI 复核记录');
      },
      summary: function (ctl) {
        return ctl.xwj('/agent/reflections?case_id=' + encodeURIComponent(ctl.caseId) + '&limit=20', { method: 'GET' }, 8000).then(function (d) {
          var arr = Array.isArray(d && d.reflections) ? d.reflections : [];
          return arr.length ? ('复核记录 ' + arr.length + ' 条') : '暂无复核记录';
        }).catch(function () { return ''; });
      }
    }
  };

  var activeCtl = null;

  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined && text !== null) e.textContent = String(text);
    return e;
  }
  function toastSafe(msg) {
    try { if (typeof toast === 'function') toast(msg); } catch (e) {}
  }
  function panelMissing(body, name) {
    body.appendChild(el('div', 'cd2-error', name + ' 面板未加载（对应模块脚本未就绪），请刷新或检查依赖脚本。'));
  }
  function readMode() {
    try { return localStorage.getItem(MODE_KEY) === 'full' ? 'full' : 'compact'; } catch (e) { return 'compact'; }
  }
  function saveMode(m) {
    try { localStorage.setItem(MODE_KEY, m === 'full' ? 'full' : 'compact'); } catch (e) {}
  }
  function parseRelated(str) {
    var s = String(str || '');
    var out = { evidence: null, documents: null, deadlines: null };
    function num(label) { var m = s.match(new RegExp(label + '\\s*(\\d+)')); return m ? Number(m[1]) : null; }
    out.evidence = num('证据');
    out.documents = num('文书');
    out.deadlines = num('期限');
    return out;
  }
  function parseTimeline(str) {
    var lines = String(str || '').split(/\r?\n/).map(function (x) { return x.trim(); }).filter(Boolean);
    return lines.map(function (line) {
      var m = line.match(/^(\d{4}-\d{2}-\d{2}[ T]\d{2}:\d{2}(?::\d{2})?)\s+(.+)$/);
      if (m) return { time: m[1].replace('T', ' '), text: m[2] };
      return { time: '', text: line };
    });
  }
  function shortTime(s) {
    var v = String(s || '').trim();
    if (!v) return '';
    var m = v.match(/^(\d{4}-\d{2}-\d{2})[ T](\d{2}:\d{2})/);
    return m ? (m[1].slice(5) + ' ' + m[2]) : v;
  }

  function build(box, caseId, detail, opts) {
    if (activeCtl && !activeCtl.disposed) { try { activeCtl.dispose(); } catch (e) {} }
    if (!box || !caseId) return null;
    var d = (detail && typeof detail === 'object') ? detail : {};
    var pairs = Array.isArray(d.fields) ? d.fields.filter(function (p) { return Array.isArray(p); }) : [];
    var map = {};
    pairs.forEach(function (p) { map[String(p[0] || '')] = p[1] == null ? '' : String(p[1]); });
    var fields = {
      caseNo: map['案号'] || '',
      title: map['标题'] || d.title || '案件',
      typeRaw: map['类型'] || '',
      statusRaw: map['状态'] || '',
      severityRaw: map['等级'] || '',
      owner: map['承办人'] || '',
      summary: map['摘要'] || '',
      createdAt: map['创建时间'] || '',
      related: map['关联'] || '',
      timeline: map['时间线'] || ''
    };
    var actions = Array.isArray(d.actions) ? d.actions.filter(function (a) { return a && a.label; }) : [];

    var st = {
      disposed: false, seq: 0, tab: 'overview', mode: readMode(),
      caseId: String(caseId), detail: d, fields: fields,
      relatedCounts: parseRelated(fields.related), kg: null, kgPromise: null,
      tabState: {}, cardsById: {}, tabBtns: [], panes: [], modeBtns: [], cleanups: [],
      overviewRefs: null, personSlot: null, auditTimer: null
    };

    var root = el('div', 'cd2');
    root.setAttribute('data-case-id', String(caseId));
    root.setAttribute('data-cd2-mode', st.mode);

    var ctl = {
      version: VERSION,
      caseId: st.caseId,
      detail: d,
      fields: fields,
      relatedCounts: st.relatedCounts,
      get kgPromise() { return st.kgPromise; },
      addCleanup: function (fn) { if (typeof fn === 'function') st.cleanups.push(fn); },
      dispose: dispose,
      showTab: showTab,
      expandCard: function (id, open) { var c = st.cardsById[id]; if (c) expandCard(c, open === undefined ? true : open); return !!c; },
      setMode: setMode,
      ensureSelector: ensureSelector,
      closeDetail: closeDetailModal,
      action: function (name, args) {
        if (typeof xcomplianceAction === 'function') return xcomplianceAction(name, args || {});
        return Promise.resolve({ ok: false, message: '后端桥不可用' });
      },
      xwj: function (path, opts2, timeout) {
        if (typeof xwjApiJson === 'function') return xwjApiJson(path, opts2 || { method: 'GET' }, timeout || 8000);
        return Promise.reject(new Error('HTTP 辅助未加载'));
      },
      openScene3D: function () { launchScene3D(st.caseId); },
      openWorld: function () { launchWorld(st.caseId); },
      openWorldGen: function () { launchWorldGen(st.caseId); },
      pickRecon: function () { pickReconFile(); },
      openAssistant: function () { closeDetailModal(); setTimeout(function () { var b = document.querySelector('.rail-btn[data-mod="助手"]'); if (b) b.click(); }, 0); },
      navModule: function (label) { navModule(label); },
      openRelated: function (kind, id) { openRelated(kind, id); },
      quickReview: function () { quickReview(); },
      updateCardSummary: function (id, text) { var c = st.cardsById[id]; if (c && text) c.subEl.textContent = text; },
      _buildRelatedList: buildRelatedList,
      _mode: function () { return st.mode; },
      _getCard: function (id) { return st.cardsById[id] || null; }
    };

    /* ---------- 顶部案件头 ---------- */
    var head = el('header', 'cd2-head');
    var headMain = el('div', 'cd2-head-main');
    var metaRow = el('div', 'cd2-case-meta');
    metaRow.appendChild(el('span', 'cd2-case-no', fields.caseNo ? ('案号 ' + fields.caseNo) : ('案件 ' + st.caseId)));
    var loadChip = el('span', 'cd2-state-chip', '已载入 · 本地数据');
    loadChip.title = '数据来自本机 SQLite；按需加载各功能面板';
    metaRow.appendChild(loadChip);
    var readOnlyChip = el('span', 'cd2-state-chip', '只读视图 · 修改请点「编辑案件」');
    readOnlyChip.title = '编辑保存后写入审计链与案件时间线；未保存离开会提示';
    metaRow.appendChild(readOnlyChip);
    headMain.appendChild(metaRow);
    headMain.appendChild(el('h3', 'cd2-case-title', fields.title));
    var badges = el('div', 'cd2-badges');
    if (fields.typeRaw) badges.appendChild(el('span', 'cd2-badge', CASE_TYPE_CN[fields.typeRaw] || fields.typeRaw));
    if (fields.statusRaw) {
      var stCn = CASE_STATUS[fields.statusRaw] || fields.statusRaw;
      var stCls = /DONE|ARCHIVED|CLOSED|FILED/.test(fields.statusRaw) ? ' ok' : (/REJECTED|NOT_FILED/.test(fields.statusRaw) ? ' warn' : ' violet');
      var stBadge = el('span', 'cd2-badge' + stCls);
      stBadge.appendChild(document.createTextNode('状态 '));
      stBadge.appendChild(el('b', '', stCn));
      badges.appendChild(stBadge);
    }
    if (fields.severityRaw) badges.appendChild(el('span', 'cd2-badge', SEVERITY[fields.severityRaw] || fields.severityRaw));
    if (fields.owner) badges.appendChild(el('span', 'cd2-badge', '承办人 ' + fields.owner));
    headMain.appendChild(badges);
    head.appendChild(headMain);

    var headActs = el('div', 'cd2-head-actions');
    var editBtn = el('button', 'cd2-btn primary', '编辑案件');
    editBtn.type = 'button';
    editBtn.title = '修改并保存案件信息（写入审计链与时间线）';
    editBtn.onclick = function () {
      if (typeof xopenEditForm === 'function') xopenEditForm('cases', st.caseId);
      else toastSafe('编辑模块未加载');
    };
    headActs.appendChild(editBtn);

    function makeActionBtn(a, cls) {
      var b = el('button', 'cd2-btn' + (cls ? ' ' + cls : ''), a.label);
      b.type = 'button';
      if (/驳回|作废|不予/.test(a.label)) b.classList.add('danger');
      b.onclick = function () {
        if (typeof xrunAction === 'function') xrunAction(a.k, a.args || {}, a.label);
        else toastSafe('操作模块未加载');
      };
      return b;
    }
    if (actions.length) {
      headActs.appendChild(makeActionBtn(actions[0], ''));
    }
    var moreWrap = null, moreBtn = null, moreMenu = null;
    if (actions.length > 1) {
      moreWrap = el('div', 'cd2-more-wrap');
      moreBtn = el('button', 'cd2-btn', '更多操作 ▾');
      moreBtn.type = 'button';
      moreBtn.setAttribute('aria-haspopup', 'menu');
      moreBtn.setAttribute('aria-expanded', 'false');
      moreMenu = el('div', 'cd2-more-menu');
      moreMenu.hidden = true;
      moreMenu.setAttribute('role', 'menu');
      actions.slice(1).forEach(function (a) {
        var b = makeActionBtn(a);
        b.classList.remove('cd2-btn'); b.classList.add('cd2-more-item');
        b.setAttribute('role', 'menuitem');
        b.onclick = function () {
          closeMore();
          if (typeof xrunAction === 'function') xrunAction(a.k, a.args || {}, a.label);
          else toastSafe('操作模块未加载');
        };
        moreMenu.appendChild(b);
      });
      moreWrap.appendChild(moreBtn);
      moreWrap.appendChild(moreMenu);
      headActs.appendChild(moreWrap);
      function closeMore() {
        if (!moreMenu) return;
        moreMenu.hidden = true;
        moreBtn.setAttribute('aria-expanded', 'false');
      }
      moreBtn.onclick = function (ev) {
        ev.stopPropagation();
        moreMenu.hidden = !moreMenu.hidden;
        moreBtn.setAttribute('aria-expanded', moreMenu.hidden ? 'false' : 'true');
      };
      st.closeMore = closeMore;
    }
    var modeWrap = el('div', 'cd2-mode');
    modeWrap.setAttribute('role', 'group');
    modeWrap.setAttribute('aria-label', '详情显示模式');
    [['compact', '精简', '默认：只显示摘要卡与一键入口，按需展开完整面板'], ['full', '完整', '切到分区时自动展开全部面板']].forEach(function (m) {
      var mb = el('button', '', m[1]);
      mb.type = 'button';
      mb.title = m[2];
      mb.setAttribute('data-cd2-mode', m[0]);
      mb.classList.toggle('on', st.mode === m[0]);
      mb.onclick = function () { setMode(m[0]); };
      st.modeBtns.push(mb);
      modeWrap.appendChild(mb);
    });
    headActs.appendChild(modeWrap);
    head.appendChild(headActs);
    root.appendChild(head);

    /* ---------- 分区 Tab ---------- */
    var tabNav = el('nav', 'cd2-tabs');
    tabNav.setAttribute('role', 'tablist');
    tabNav.setAttribute('aria-label', '案件详情分区');
    var panesWrap = el('div', 'cd2-panes');
    TABS.forEach(function (t) {
      var tb = el('button', 'cd2-tab' + (t.id === st.tab ? ' on' : ''), t.label);
      tb.type = 'button';
      tb.setAttribute('role', 'tab');
      tb.setAttribute('data-cd2-tab', t.id);
      tb.setAttribute('aria-selected', t.id === st.tab ? 'true' : 'false');
      tb.onclick = function () { showTab(t.id); };
      tabNav.appendChild(tb);
      st.tabBtns.push(tb);
      var pane = el('section', 'cd2-pane');
      pane.setAttribute('role', 'tabpanel');
      pane.setAttribute('data-cd2-pane', t.id);
      pane.hidden = t.id !== st.tab;
      panesWrap.appendChild(pane);
      st.panes.push(pane);
      st.tabState[t.id] = { rendered: false, pane: pane, cards: [] };
    });
    root.appendChild(tabNav);
    root.appendChild(panesWrap);
    root.appendChild(el('div', 'cd2-foot', '本地 SQLite · SHA-256 审计链 · 修改经「编辑案件」留痕 · Ctrl+K 可搜索全部功能与分区'));

    box.appendChild(root);

    /* ---------- Tab 渲染钩子 ---------- */
    st.tabState.overview.hook = function () { renderOverview(st.tabState.overview.pane); };
    st.tabState.scene.hook = function () { createSceneTab(st.tabState.scene.pane); };
    st.tabState.review.hook = function () { createReviewTab(st.tabState.review.pane); };
    st.tabState.related.hook = function () { createRelatedTab(st.tabState.related.pane); };
    st.tabState.people.hook = function () { renderPeopleTab(st.tabState.people.pane); };
    st.tabState.intel.hook = function () { createIntelTab(st.tabState.intel.pane); };
    st.tabState.audit.hook = function () { renderAuditTab(st.tabState.audit.pane); };

    /* 事件监听（保存在 ctl 内以便 dispose 移除） */
    function onDocDown(ev) {
      if (!moreWrap || moreMenu.hidden) return;
      if (moreWrap.contains(ev.target)) return;
      st.closeMore && st.closeMore();
    }
    function onDocKey(ev) {
      if (ev.key === 'Escape' && moreMenu && !moreMenu.hidden) { st.closeMore && st.closeMore(); ev.stopPropagation(); }
    }
    document.addEventListener('mousedown', onDocDown, true);
    document.addEventListener('keydown', onDocKey, true);
    st.extraDocCleanup = function () {
      document.removeEventListener('mousedown', onDocDown, true);
      document.removeEventListener('keydown', onDocKey, true);
    };

    /* KG 统计（概览统计 + 图谱卡摘要 + 人员节点共用一次请求） */
    st.kgPromise = fetchKg().then(function (k) {
      if (st.disposed) return k;
      applyKgData();
      return k;
    });
    if (typeof xregisterDetailCleanup === 'function') xregisterDetailCleanup(function () { dispose(); });
    activeCtl = ctl;
    showTab(st.tab);
    return ctl;

    /* ================= 内部函数 ================= */
    function dispose() {
      if (st.disposed) return;
      st.disposed = true;
      st.seq++;
      if (st.extraDocCleanup) { try { st.extraDocCleanup(); } catch (e) {} }
      if (st.auditTimer) { clearTimeout(st.auditTimer); st.auditTimer = null; }
      st.cleanups.forEach(function (fn) { try { fn(); } catch (e) {} });
      st.cleanups = [];
      if (activeCtl === ctl) activeCtl = null;
    }

    function fetchKg() {
      var pG = ctl.action('kg.graph', { case_id: st.caseId });
      var pC = ctl.action('kg.conflicts', { case_id: st.caseId });
      return Promise.all([pG, pC]).then(function (arr) {
        var g = arr[0], c = arr[1];
        var nodes = (g && g.ok && Array.isArray(g.nodes)) ? g.nodes : [];
        var edges = (g && g.ok && Array.isArray(g.edges)) ? g.edges : [];
        var conflicts = (c && c.ok && Array.isArray(c.conflicts)) ? c.conflicts : [];
        var openConf = conflicts.filter(function (x) { return !/^(resolved|ignored|adopted|dismissed)$/i.test(String(x && x.status || '')); }).length;
        var persons = [];
        nodes.forEach(function (n) {
          if (n && /^person$/i.test(String(n.type || ''))) {
            var lb = String(n.label || '').trim();
            if (lb && persons.indexOf(lb) < 0) persons.push(lb);
          }
        });
        st.kg = {
          ok: !!(g && g.ok),
          nodes: nodes.length,
          edges: edges.length,
          conflicts: openConf,
          conflictsTotal: conflicts.length,
          persons: persons,
          error: (g && g.ok === false) ? String(g.message || g.error || '读取失败') : ''
        };
        return st.kg;
      }).catch(function (e) {
        st.kg = { ok: false, nodes: 0, edges: 0, conflicts: 0, conflictsTotal: 0, persons: [], error: (e && e.message) || String(e) };
        return st.kg;
      });
    }

    function applyKgData() {
      if (st.disposed || !st.kg) return;
      var refs = st.overviewRefs;
      if (refs) {
        if (st.kg.ok) {
          refs.nodesEl.textContent = String(st.kg.nodes);
          refs.edgesEl.textContent = String(st.kg.edges);
          refs.conflictsEl.textContent = String(st.kg.conflicts);
          refs.noteEl.className = 'cd2-statbox-note';
          refs.noteEl.textContent = '知识图谱实时统计（kg.graph / kg.conflicts）· 未解决冲突 ' + st.kg.conflicts + ' / 共 ' + st.kg.conflictsTotal + (st.kg.persons.length ? (' · 已关联人员 ' + st.kg.persons.length) : '');
        } else {
          refs.nodesEl.textContent = '—';
          refs.edgesEl.textContent = '—';
          refs.conflictsEl.textContent = '—';
          refs.noteEl.className = 'cd2-statbox-note err';
          refs.noteEl.textContent = '知识图谱统计读取失败：' + (st.kg.error || '未知错误') + '（不影响其他面板）';
        }
      }
      var card = st.cardsById.kg;
      if (card && st.kg.ok) card.subEl.textContent = '节点 ' + st.kg.nodes + ' · 边 ' + st.kg.edges + ' · 冲突 ' + st.kg.conflicts + (st.kg.persons.length ? (' · 人员 ' + st.kg.persons.length) : '');
      if (st.cardsById.kg && !st.kg.ok) st.cardsById.kg.subEl.textContent = '知识图谱读取失败：' + (st.kg.error || '未知错误');
      if (st.personSlot) renderPersons();
    }

    function showTab(id) {
      if (st.disposed) return false;
      var exists = false;
      TABS.forEach(function (t) { if (t.id === id) exists = true; });
      if (!exists) return false;
      st.tab = id;
      st.tabBtns.forEach(function (b) {
        var on = b.getAttribute('data-cd2-tab') === id;
        b.classList.toggle('on', on);
        b.setAttribute('aria-selected', on ? 'true' : 'false');
      });
      st.panes.forEach(function (p) { p.hidden = p.getAttribute('data-cd2-pane') !== id; });
      var ts = st.tabState[id];
      if (!ts.rendered) {
        ts.rendered = true;
        try {
          if (typeof ts.hook === 'function') ts.hook();
        } catch (e) {
          ts.pane.appendChild(el('div', 'cd2-error', '分区渲染失败：' + ((e && e.message) ? e.message : e)));
        }
      }
      st.seq++;
      ts.cards.forEach(function (c) { runSummary(c); });
      if (st.mode === 'full') ts.cards.forEach(function (c) { expandCard(c, true); });
      try {
        var scroller = box.closest ? box.closest('.modal-body') : null;
        if (scroller && scroller.scrollTop > 0) scroller.scrollTop = 0;
      } catch (e) {}
      return true;
    }

    function setMode(m) {
      m = (m === 'full') ? 'full' : 'compact';
      saveMode(m);
      if (st.disposed) return m;
      st.mode = m;
      root.setAttribute('data-cd2-mode', m);
      st.modeBtns.forEach(function (b) { b.classList.toggle('on', b.getAttribute('data-cd2-mode') === m); });
      if (m === 'full') {
        var ts = st.tabState[st.tab];
        if (ts && ts.rendered) ts.cards.forEach(function (c) { expandCard(c, true); });
      } else {
        Object.keys(st.tabState).forEach(function (tid) {
          st.tabState[tid].cards.forEach(function (c) { if (c.open) expandCard(c, false); });
        });
      }
      return m;
    }

    function addCard(pane, tabId, id) {
      var spec = CARD_SPECS[id];
      if (!spec) return null;
      var card = { id: id, tabId: tabId, spec: spec, open: false, rendered: false, summaryDone: false };
      var section = el('section', 'cd2-card');
      section.setAttribute('data-cd2-card', id);
      var cardHead = el('header', 'cd2-card-head');
      var t = el('div', 'cd2-card-t');
      t.appendChild(el('b', '', spec.title));
      var sub = el('span', 'cd2-card-sub', spec.sub || '');
      t.appendChild(sub);
      cardHead.appendChild(t);
      var acts = el('div', 'cd2-card-acts');
      if (spec.primary) {
        var pbtn = el('button', 'cd2-btn', spec.primary.label);
        pbtn.type = 'button';
        if (spec.primary.title) pbtn.title = spec.primary.title;
        pbtn.onclick = function (ev) {
          ev.preventDefault(); ev.stopPropagation();
          expandCard(card, true);
          var target = null;
          try { target = card.bodyEl.querySelector(spec.primary.sel); } catch (e) {}
          if (target && !target.disabled) {
            try { target.click(); } catch (e2) { toastSafe('触发失败：' + ((e2 && e2.message) ? e2.message : e2)); }
            if (spec.primary.sel === '.cr-btn-fast' || spec.primary.sel === '.sw-btn.primary') card.subEl.textContent = '已发起，请展开查看进度与结果';
          } else {
            toastSafe('面板已展开，请使用面板内按钮操作');
          }
        };
        acts.appendChild(pbtn);
      }
      var toggle = el('button', 'cd2-card-toggle', '展开');
      toggle.type = 'button';
      toggle.setAttribute('aria-expanded', 'false');
      toggle.title = '按需加载并展开完整面板';
      toggle.setAttribute('aria-label', '展开' + (spec.title || '面板'));
      toggle.onclick = function () { expandCard(card, !card.open); };
      acts.appendChild(toggle);
      cardHead.appendChild(acts);
      var body = el('div', 'cd2-card-body');
      body.hidden = true;
      section.appendChild(cardHead);
      section.appendChild(body);
      pane.appendChild(section);
      card.root = section; card.bodyEl = body; card.toggle = toggle; card.subEl = sub; card.actsEl = acts;
      st.cardsById[id] = card;
      var ts = st.tabState[tabId];
      if (ts) ts.cards.push(card);
      return card;
    }

    function expandCard(card, open) {
      if (!card || st.disposed) return;
      if (!open) {
        card.open = false;
        card.bodyEl.hidden = true;
        card.root.classList.remove('open');
        card.toggle.textContent = '展开';
        card.toggle.setAttribute('aria-expanded', 'false');
        return;
      }
      if (card.open && card.rendered) return;
      card.open = true;
      card.root.classList.add('open');
      card.bodyEl.hidden = false;
      card.toggle.textContent = '收起';
      card.toggle.setAttribute('aria-expanded', 'true');
      if (!card.rendered) renderCard(card);
    }

    function renderCard(card) {
      if (card.rendered) return;
      card.rendered = true;
      var body = card.bodyEl;
      var before = body.childNodes.length;
      try {
        if (typeof card.spec.build === 'function') card.spec.build(ctl, body, card);
        else body.appendChild(el('div', 'cd2-empty', '该面板暂无内容'));
      } catch (e) {
        body.appendChild(el('div', 'cd2-error', '面板加载失败：' + ((e && e.message) ? e.message : e)));
      }
      if (body.childNodes.length === before) {
        body.appendChild(el('div', 'cd2-empty', '面板未返回内容（可能模块尚未就绪）。'));
      }
      if (card.spec.primary) {
        try {
          var target = body.querySelector(card.spec.primary.sel);
          if (target && target.style) target.title = card.spec.primary.title || target.title || '';
        } catch (e) {}
      }
    }

    function runSummary(card) {
      if (!card || card.summaryDone || !card.spec.summary || st.disposed) return;
      card.summaryDone = true;
      Promise.resolve().then(function () { return card.spec.summary(ctl, card); }).then(function (txt) {
        if (st.disposed || !txt) return;
        if (!card.subEl) return;
        card.subEl.textContent = String(txt);
      }).catch(function () {});
    }

    function cardIdForSelector(sel) {
      var s = String(sel || '');
      if (!s) return '';
      if (s.indexOf('data-cmp') >= 0) return 'compliance';
      if (/\.cr-|\.inno-corr|case\.review/.test(s)) return 'review';
      if (/\.kg-|#kg/.test(s)) return 'kg';
      if (/\.sw-/.test(s)) return 'swarm';
      if (/\.bz-/.test(s)) return 'brain';
      if (/\.ah-/.test(s)) return 'health';
      if (/\.at-/.test(s)) return 'testimony';
      if (/\.an-/.test(s)) return 'nlu';
      if (/\.am-/.test(s)) return 'multimodal';
      if (/\.lk-/.test(s)) return 'link';
      if (/\.sb-/.test(s)) return 'sandbox';
      if (/\.sv-/.test(s)) return 'surveil';
      if (/\.xm-|data-xm/.test(s)) return 'memory';
      if (/\.hy-/.test(s)) return 'hy';
      if (/\.cite-/.test(s)) return 'cite';
      if (/\.wjs|data-wjs/.test(s)) return 'wjs';
      if (/\.scan-/.test(s)) return 'scan';
      if (/\.wp-case-push|\.wp-cpr/.test(s)) return 'push';
      if (/\.cp-panel|\.cp-tabs|\.cp-pane|\.cp-row/.test(s)) return 'cp';
      if (/\.cap-|\.capcard|\.cap-panel/.test(s)) return 'cap';
      if (/data-agt-panel="usage"/.test(s) || /data-agt-panel=usage/.test(s)) return 'usage';
      if (/data-agt-panel="todos"/.test(s) || /data-agt-panel=todos/.test(s)) return 'todos';
      if (/\.agt-/.test(s)) return 'todos';
      if (/data-care-panel="memory"/.test(s) || /data-care-panel=memory/.test(s)) return 'caremem';
      if (/data-care-panel="reflect"/.test(s) || /data-care-panel=reflect/.test(s)) return 'reflect';
      if (/\.care-/.test(s)) return 'caremem';
      return '';
    }

    function ensureSelector(sel) {
      if (st.disposed) return false;
      if (!sel) return true;
      try { if (document.querySelector(sel)) return true; } catch (e) {}
      var cardId = cardIdForSelector(sel);
      if (cardId && CARD_SPECS[cardId]) {
        var tabId = CARD_TAB[cardId] || 'intel';
        showTab(tabId);
        var card = st.cardsById[cardId];
        if (card) {
          expandCard(card, true);
          try { return !!card.bodyEl.querySelector(sel); } catch (e2) { return false; }
        }
      }
      /* 兜底：依次展开各分区卡片查找 */
      var order = ['scene', 'review', 'related', 'people', 'intel', 'audit', 'overview'];
      for (var i = 0; i < order.length; i++) {
        showTab(order[i]);
        var ts = st.tabState[order[i]];
        if (!ts) continue;
        var cards = ts.cards || [];
        for (var j = 0; j < cards.length; j++) {
          expandCard(cards[j], true);
        }
        try { if (document.querySelector(sel)) return true; } catch (e3) {}
      }
      return false;
    }

    /* ---------- 概览 ---------- */
    function renderOverview(pane) {
      var info = el('div', 'cd2-info');
      function kv(label, value, cls, full) {
        var box2 = el('div', 'cd2-kv' + (full ? ' full' : '') + (cls ? ' ' + cls : ''));
        box2.appendChild(el('span', 'k', label));
        var v = el('div', 'v');
        if (value instanceof Node) v.appendChild(value);
        else v.textContent = value == null || value === '' ? '—' : String(value);
        box2.appendChild(v);
        info.appendChild(box2);
        return box2;
      }
      kv('案号', fields.caseNo, 'mono');
      kv('类型', CASE_TYPE_CN[fields.typeRaw] || fields.typeRaw || '—');
      kv('状态', CASE_STATUS[fields.statusRaw] || fields.statusRaw || '—');
      kv('等级', SEVERITY[fields.severityRaw] || fields.severityRaw || '—');
      kv('承办人', fields.owner || '—');
      kv('创建时间', fields.createdAt || '—');
      if (fields.summary) kv('摘要', fields.summary, 'summary-box', true);
      if (fields.related) {
        var chips = el('div', 'cd2-inline-chips');
        String(fields.related).split(/[·,，;；]/).map(function (s) { return s.trim(); }).filter(Boolean).forEach(function (part) {
          var p = part.split(/\s+/);
          var chip = el('span', 'cd2-chip');
          if (p.length >= 2) {
            chip.appendChild(document.createTextNode(p[0] + ' '));
            chip.appendChild(el('b', '', p.slice(1).join(' ')));
          } else chip.textContent = part;
          chips.appendChild(chip);
        });
        kv('关联办理', chips, '', true);
      }
      pane.appendChild(info);

      /* 全部字段（可折叠，保留原始完整信息） */
      if (pairs.length) {
        var det = document.createElement('details');
        det.className = 'cd2-allfields';
        var sum = document.createElement('summary');
        sum.textContent = '查看全部案件字段（' + pairs.length + ' 项，含原始时间线等）';
        det.appendChild(sum);
        var grid = el('div', 'detail-grid');
        pairs.forEach(function (p) {
          var k = el('div', 'k', String(p[0] || ''));
          var v = el('div', 'v', p[1] == null ? '' : String(p[1]));
          grid.appendChild(k); grid.appendChild(v);
        });
        det.appendChild(grid);
        pane.appendChild(det);
      }

      /* 快捷入口（一键直达，均为真实功能） */
      var quick = el('div', 'cd2-quick');
      quick.appendChild(el('span', 'cd2-quick-label', '快捷入口'));
      var b3d = el('button', 'cd2-btn primary', '打开现场3D'); b3d.type = 'button';
      b3d.title = '打开案件现场三维点云（自动定位到本案）';
      b3d.onclick = function () { launchScene3D(st.caseId); };
      quick.appendChild(b3d);
      var bw = el('button', 'cd2-btn', '实景世界'); bw.type = 'button';
      bw.title = '3DGS + 房间照片/视频 + 场景结构，自由探索真实现场';
      bw.onclick = function () { launchWorld(st.caseId); };
      quick.appendChild(bw);
      var br = el('button', 'cd2-btn', '快速审查'); br.type = 'button';
      br.title = '跳转到「文书与审查」并基于当前数据快速审查（case.review）';
      br.onclick = function () { quickReview(); };
      quick.appendChild(br);
      var ba = el('button', 'cd2-btn', '智能助手对话'); ba.type = 'button';
      ba.title = '关闭详情并回到智能助手（对话/语音统一入口）';
      ba.onclick = function () { ctl.openAssistant(); };
      quick.appendChild(ba);
      var bpl = el('button', 'cd2-btn', '画像联动'); bpl.type = 'button';
      bpl.title = '查看本案模拟画像成果（缩略图/类型/特征）并联动言景核验/动态还原/推演沙盘';
      bpl.onclick = function () {
        showTab('intel');
        var c = st.cardsById.portraitLink;
        if (c) expandCard(c, true);
      };
      quick.appendChild(bpl);
      pane.appendChild(quick);

      /* 工作台概览统计 */
      var sb = el('section', 'cd2-statbox');
      var sbHead = el('div', 'cd2-statbox-head');
      var t = el('div', 't');
      t.appendChild(el('b', '', '案件工作台概览'));
      t.appendChild(el('span', '', '知识图谱与最近事件 · 自动读取本机数据'));
      sbHead.appendChild(t);
      var kgBtn = el('button', 'cd2-btn sm', '打开知识图谱'); kgBtn.type = 'button';
      kgBtn.onclick = function () {
        showTab('intel');
        var c = st.cardsById.kg;
        if (c) expandCard(c, true);
      };
      sbHead.appendChild(kgBtn);
      sb.appendChild(sbHead);
      var statsGrid = el('div', 'cd2-stats');
      function statCell(label, valCls) {
        var c = el('div', 'cd2-stat');
        c.appendChild(el('span', '', label));
        var b = el('b', valCls || '', '读取中…');
        c.appendChild(b);
        statsGrid.appendChild(c);
        return b;
      }
      var nodesEl = statCell('图谱节点');
      var edgesEl = statCell('关系边');
      var conflictsEl = statCell('未解决冲突');
      var eventsEl = statCell('最近事件', 'small');
      var tl = parseTimeline(fields.timeline);
      if (tl.length) {
        var last = tl[tl.length - 1];
        eventsEl.textContent = last.text;
        eventsEl.title = (last.time ? (last.time + '  ') : '') + last.text;
      } else {
        eventsEl.textContent = '暂无业务事件记录';
      }
      sb.appendChild(statsGrid);
      var note = el('div', 'cd2-statbox-note', '正在读取知识图谱统计…');
      sb.appendChild(note);
      pane.appendChild(sb);
      st.overviewRefs = { nodesEl: nodesEl, edgesEl: edgesEl, conflictsEl: conflictsEl, noteEl: note };
      if (st.kg) applyKgData();
    }

    /* ---------- 证据与现场 ---------- */
    function createSceneTab(pane) {
      var hero = el('div', 'cd2-hero');
      var hh = el('div', 'cd2-hero-head');
      hh.appendChild(el('b', '', '现场三维 · 实景世界 · 照片重建'));
      hh.appendChild(el('span', '', '直达现场 3DGS 点云、实景世界探索与 AI 场景生成；照片/视频重建任务在下方「三维现场重建」面板中提交。'));
      hero.appendChild(hh);
      var ha = el('div', 'cd2-hero-acts');
      var b1 = el('button', 'cd2-btn primary', '打开现场3D'); b1.type = 'button'; b1.onclick = function () { launchScene3D(st.caseId); };
      var b2 = el('button', 'cd2-btn', '打开实景世界'); b2.type = 'button'; b2.onclick = function () { launchWorld(st.caseId); };
      var b3 = el('button', 'cd2-btn', 'AI 生成世界'); b3.type = 'button'; b3.onclick = function () { launchWorldGen(st.caseId); };
      var b4 = el('button', 'cd2-btn', '照片重建（选择文件）'); b4.type = 'button'; b4.title = '展开三维现场重建并选择现场照片/视频';
      b4.onclick = function () { pickReconFile(); };
      [b1, b2, b3, b4].forEach(function (b) { ha.appendChild(b); });
      hero.appendChild(ha);
      pane.appendChild(hero);

      addCard(pane, 'scene', 'evidenceList');
      addCard(pane, 'scene', 'recon');
      addCard(pane, 'scene', 'cap');
      addCard(pane, 'scene', 'cp');
      addCard(pane, 'scene', 'wjs');
      addCard(pane, 'scene', 'scan');
      addCard(pane, 'scene', 'push');
    }

    /* ---------- 文书与审查 ---------- */
    function createReviewTab(pane) {
      addCard(pane, 'review', 'review');
      addCard(pane, 'review', 'docsList');
      addCard(pane, 'review', 'hy');
      addCard(pane, 'review', 'cite');
      addCard(pane, 'review', 'compliance');
    }

    /* ---------- 期限财物 ---------- */
    function createRelatedTab(pane) {
      var note = el('div', 'cd2-block');
      var nh = el('div', 'cd2-block-head');
      var nt = el('div', 't');
      nt.appendChild(el('b', '', '关联办理摘要'));
      nt.appendChild(el('span', '', '以下列表按案号从本机 SQLite 真实筛选；点击条目可直接打开对应详情，或前往对应模块办理。'));
      nh.appendChild(nt);
      note.appendChild(nh);
      var chips = el('div', 'cd2-chips');
      function chip(label, n) {
        var c = el('span', 'cd2-chip');
        c.appendChild(document.createTextNode(label + ' '));
        c.appendChild(el('b', '', n == null ? '—' : String(n)));
        chips.appendChild(c);
      }
      chip('证据', st.relatedCounts.evidence);
      chip('文书', st.relatedCounts.documents);
      chip('期限', st.relatedCounts.deadlines);
      note.appendChild(chips);
      pane.appendChild(note);
      addCard(pane, 'related', 'deadlinesList');
      addCard(pane, 'related', 'propertiesList');
      CARD_TAB.deadlinesList = 'related';
      CARD_TAB.propertiesList = 'related';
    }

    /* ---------- 人员时间线 ---------- */
    function renderPeopleTab(pane) {
      /* 时间线（交互升级：分类筛选 / 关键词搜索 / 时间窗口缩放 / 时间轴点选 / 详情溯源 / 导出图片） */
      var tlBlock = el('section', 'cd2-block');
      var tlHead = el('div', 'cd2-block-head');
      var tlT = el('div', 't');
      tlT.appendChild(el('b', '', '案件时间线'));
      tlT.appendChild(el('span', '', '来自案件业务事件与操作留痕 · 可筛选/缩放/点击溯源'));
      tlHead.appendChild(tlT);
      var tlActs = el('div', 'acts');
      tlHead.appendChild(tlActs);
      tlBlock.appendChild(tlHead);
      var tlData = parseTimeline(fields.timeline);
      var tlWrap = el('div', 'cd2-tl');
      tlBlock.appendChild(tlWrap);
      var TL_COLORS = { '证据': '#38bdf8', '人员': '#ff5fb0', '文书': '#4ade80', '期限': '#ffc466', '操作': '#a78bfa', '其他': '#94a3b8' };
      function tlCat(t) {
        var s = String(t || '');
        if (/期限|到期|超期|届满/.test(s)) return '期限';
        if (/证据|物证|检材|鉴定|提取|封存|扣押|勘验|指认/.test(s)) return '证据';
        if (/嫌疑人|被害人|证人|传唤|讯问|审讯|到案|拘留|逮捕|询问/.test(s)) return '人员';
        if (/文书|卷宗|报告|决定书|通知书|起诉|立案|归档|审批|鉴定书/.test(s)) return '文书';
        if (/保存|更新|修改|删除|创建|导入|导出|登录|录入|上传|写入|新增/.test(s)) return '操作';
        return '其他';
      }
      function tlFmtLocal(ts) {
        var d = new Date(ts);
        function p(n) { return n < 10 ? '0' + n : '' + n; }
        return (d.getMonth() + 1) + '-' + p(d.getDate()) + ' ' + p(d.getHours()) + ':' + p(d.getMinutes());
      }
      var tlItems = tlData.map(function (it, idx) {
        var ts = NaN;
        if (it.time) ts = Date.parse(String(it.time).replace(' ', 'T'));
        var text = String(it.text || '');
        var refs = text.match(/A\d{4}-\d{5}|[A-Z]{1,4}[-_]?[A-Za-z0-9]{3,}/g) || [];
        var seen = {};
        refs = refs.filter(function (r) { if (seen[r]) return false; seen[r] = true; return true; }).slice(0, 6);
        return { i: idx, time: it.time || '', ts: ts, text: text, cat: tlCat(text), refs: refs };
      });
      var tlCats = ['证据', '人员', '文书', '期限', '操作', '其他'].filter(function (c) {
        return tlItems.some(function (x) { return x.cat === c; });
      });
      var tlState = { cat: '', q: '', pct: 100, sel: -1, expanded: false };
      var tlTimed = tlItems.filter(function (x) { return isFinite(x.ts); });
      var tlMin = tlTimed.length ? Math.min.apply(null, tlTimed.map(function (x) { return x.ts; })) : 0;
      var tlMax = tlTimed.length ? Math.max.apply(null, tlTimed.map(function (x) { return x.ts; })) : 0;
      var tlCountEl = el('span', 'cd2-tl-count', '共 ' + tlItems.length + ' 条');
      tlActs.appendChild(tlCountEl);
      var tlExportBtn = el('button', 'cd2-btn sm', '导出图片'); tlExportBtn.type = 'button';
      tlExportBtn.title = '把当前筛选后的时间线导出为 PNG 图片（含分类、时间、引用标注）';
      tlActs.appendChild(tlExportBtn);
      var tlCtl = el('div', 'cd2-tl-tools');
      var tlSearch = el('input', 'cd2-tl-search');
      tlSearch.type = 'search'; tlSearch.placeholder = '搜索事件关键词 / 案号 / 证据编号'; tlSearch.setAttribute('aria-label', '搜索时间线事件');
      tlCtl.appendChild(tlSearch);
      var tlChips = el('div', 'cd2-tl-chips');
      tlCtl.appendChild(tlChips);
      var tlRangeRow = el('div', 'cd2-tl-range');
      var tlRangeLabel = el('span', '', '时间窗口：全部');
      var tlRange = el('input', 'cd2-tl-slider');
      tlRange.type = 'range'; tlRange.min = '10'; tlRange.max = '100'; tlRange.step = '5'; tlRange.value = '100';
      tlRange.setAttribute('aria-label', '时间线时间窗口缩放');
      tlRangeRow.appendChild(tlRangeLabel); tlRangeRow.appendChild(tlRange);
      tlCtl.appendChild(tlRangeRow);
      var tlAxis = el('canvas', 'cd2-tl-axis');
      tlAxis.width = 900; tlAxis.height = 76;
      tlAxis.title = '时间轴：圆点按时间排列并分类着色，点击圆点可定位该事件';
      tlCtl.appendChild(tlAxis);
      tlWrap.appendChild(tlCtl);
      var tlDetail = el('div', 'cd2-tl-detail');
      tlDetail.style.display = 'none';
      tlWrap.appendChild(tlDetail);
      var tlList = el('div', 'cd2-tl-list');
      tlWrap.appendChild(tlList);

      function tlFiltered() {
        var q = String(tlState.q || '').trim().toLowerCase();
        var arr = tlItems.filter(function (x) {
          if (tlState.cat && x.cat !== tlState.cat) return false;
          if (q && x.text.toLowerCase().indexOf(q) < 0 && String(x.time).indexOf(q) < 0) return false;
          return true;
        });
        if (tlState.pct < 100 && isFinite(tlMin) && tlMax > tlMin) {
          var cutoff = tlMax - (tlMax - tlMin) * (tlState.pct / 100);
          var timed = arr.filter(function (x) { return isFinite(x.ts) && x.ts >= cutoff; });
          var untimed = arr.filter(function (x) { return !isFinite(x.ts); });
          arr = timed.concat(untimed);
        }
        return arr;
      }
      function tlCutoff() {
        if (tlState.pct >= 100 || !(tlMax > tlMin)) return tlMin;
        return tlMax - (tlMax - tlMin) * (tlState.pct / 100);
      }
      function bindTlChips() {
        tlChips.innerHTML = '';
        var all = el('button', 'cd2-tl-chip' + (tlState.cat === '' ? ' on' : ''), '全部 ' + tlItems.length);
        all.type = 'button'; all.onclick = function () { tlState.cat = ''; tlRender(); };
        tlChips.appendChild(all);
        tlCats.forEach(function (c) {
          var n = tlItems.filter(function (x) { return x.cat === c; }).length;
          var b = el('button', 'cd2-tl-chip' + (tlState.cat === c ? ' on' : ''), c + ' ' + n);
          b.type = 'button';
          b.style.setProperty('--c', TL_COLORS[c] || '#94a3b8');
          b.onclick = function () { tlState.cat = (tlState.cat === c) ? '' : c; tlRender(); };
          tlChips.appendChild(b);
        });
      }
      function tlDrawAxis(list) {
        var cv = tlAxis; if (!cv || !cv.getContext) return;
        var ctx = cv.getContext('2d');
        var W = cv.width, H = cv.height;
        ctx.clearRect(0, 0, W, H);
        ctx.fillStyle = '#f4f7fc'; ctx.fillRect(0, 0, W, H);
        var pad = 16, span = (tlMax - tlMin) || 1;
        var lanes = ['证据', '人员', '文书', '期限', '操作', '其他'];
        lanes.forEach(function (c, li) {
          var y = 12 + li * 9;
          ctx.strokeStyle = 'rgba(23,38,74,.05)'; ctx.lineWidth = 1;
          ctx.beginPath(); ctx.moveTo(pad, y + 3); ctx.lineTo(W - pad, y + 3); ctx.stroke();
        });
        // 时间窗口遮罩
        if (isFinite(tlMin) && tlMax > tlMin) {
          var cx0 = pad + ((tlCutoff() - tlMin) / span) * (W - pad * 2);
          ctx.fillStyle = 'rgba(124,92,255,.10)';
          ctx.fillRect(cx0, 0, W - pad - cx0, H);
          ctx.strokeStyle = 'rgba(124,92,255,.55)';
          ctx.beginPath(); ctx.moveTo(cx0, 4); ctx.lineTo(cx0, H - 4); ctx.stroke();
        }
        list.forEach(function (it) {
          if (!isFinite(it.ts) || !(tlMax > tlMin)) return;
          var x = pad + ((it.ts - tlMin) / span) * (W - pad * 2);
          var y = 15 + Math.max(0, lanes.indexOf(it.cat)) * 9;
          ctx.fillStyle = TL_COLORS[it.cat] || '#94a3b8';
          ctx.beginPath(); ctx.arc(x, y, it.i === tlState.sel ? 4.2 : 2.6, 0, Math.PI * 2); ctx.fill();
          if (it.i === tlState.sel) { ctx.strokeStyle = '#7c5cff'; ctx.lineWidth = 1.5; ctx.beginPath(); ctx.arc(x, y, 6.5, 0, Math.PI * 2); ctx.stroke(); }
        });
        ctx.fillStyle = '#8793a8'; ctx.font = '10px system-ui,sans-serif'; ctx.textBaseline = 'top';
        ctx.textAlign = 'left';
        if (isFinite(tlMin) && tlMax > tlMin) ctx.fillText(tlFmtLocal(tlMin), pad, H - 13);
        ctx.textAlign = 'right';
        if (isFinite(tlMin) && tlMax > tlMin) ctx.fillText(tlFmtLocal(tlMax), W - pad, H - 13);
      }
      function tlShowDetail(it) {
        if (!it) { tlDetail.style.display = 'none'; tlDetail.innerHTML = ''; return; }
        tlDetail.style.display = 'block';
        tlDetail.innerHTML = '';
        var head = el('div', 'cd2-tl-d-head');
        var dot = el('i', 'cd2-tl-dot'); dot.style.background = TL_COLORS[it.cat] || '#94a3b8';
        var badge = el('span', 'cd2-tl-badge', it.cat);
        badge.style.setProperty('--c', TL_COLORS[it.cat] || '#94a3b8');
        head.appendChild(dot); head.appendChild(badge);
        head.appendChild(el('b', '', it.time || '时间未记录'));
        var closeB = el('button', 'cd2-btn sm cd2-tl-d-close', '关闭'); closeB.type = 'button';
        closeB.onclick = function () { tlState.sel = -1; tlShowDetail(null); tlRender(); };
        head.appendChild(closeB);
        tlDetail.appendChild(head);
        tlDetail.appendChild(el('div', 'cd2-tl-d-text', it.text));
        if (it.refs && it.refs.length) {
          var refRow = el('div', 'cd2-tl-refs');
          refRow.appendChild(el('span', '', '关联标识（点击筛选）：'));
          it.refs.forEach(function (r) {
            var rb = el('button', 'cd2-tl-ref', r); rb.type = 'button';
            rb.onclick = function () { tlState.q = r; tlSearch.value = r; tlRender(); };
            refRow.appendChild(rb);
          });
          tlDetail.appendChild(refRow);
        }
        var foot = el('div', 'cd2-tl-d-foot');
        var copyB = el('button', 'cd2-btn sm', '复制原文'); copyB.type = 'button';
        copyB.onclick = function () {
          var txt = (it.time ? it.time + ' ' : '') + it.text;
          try {
            if (navigator.clipboard && navigator.clipboard.writeText) navigator.clipboard.writeText(txt);
            else { var ta = document.createElement('textarea'); ta.value = txt; document.body.appendChild(ta); ta.select(); document.execCommand('copy'); document.body.removeChild(ta); }
            toastSafe('已复制时间线原文');
          } catch (e) {}
        };
        foot.appendChild(copyB);
        foot.appendChild(el('span', 'cd2-tl-d-src', '来源：案件字段「时间线」原始记录，按原文展示未改写'));
        tlDetail.appendChild(foot);
      }
      function tlExportPNG() {
        var list = tlFiltered();
        var W = 1080, pad = 40, lineH = 22, fs = 14.5;
        var cv = document.createElement('canvas');
        var ctx = cv.getContext('2d');
        if (!ctx) return null;
        ctx.font = fs + 'px "Microsoft YaHei",system-ui,sans-serif';
        function wrap(text, maxW) {
          var out = [], line = '';
          for (var i = 0; i < text.length; i++) {
            var ch = text[i];
            if (ctx.measureText(line + ch).width > maxW) { out.push(line); line = ch; }
            else line += ch;
          }
          if (line) out.push(line);
          return out.length ? out : [''];
        }
        var rows = [];
        var y = 108;
        list.forEach(function (it) {
          var lines = wrap(it.text, W - pad * 2 - 92);
          rows.push({ it: it, lines: lines, y: y, h: Math.max(44, lines.length * lineH + 18) });
          y += Math.max(44, lines.length * lineH + 18) + 10;
        });
        var H = Math.min(8000, y + 46);
        cv.width = W; cv.height = H;
        ctx = cv.getContext('2d');
        ctx.fillStyle = '#ffffff'; ctx.fillRect(0, 0, W, H);
        var grad = ctx.createLinearGradient(0, 0, W, 0);
        grad.addColorStop(0, '#7c5cff'); grad.addColorStop(0.62, '#42c6ff'); grad.addColorStop(1, '#ff7fb2');
        ctx.fillStyle = grad; ctx.fillRect(0, 0, W, 6);
        ctx.fillStyle = '#1b2436'; ctx.font = '600 24px "Microsoft YaHei",system-ui,sans-serif';
        ctx.fillText('案件时间线 · ' + (fields.caseNo || '') + ' ' + (fields.title || ''), pad, 52);
        ctx.fillStyle = '#67738b'; ctx.font = '13px "Microsoft YaHei",system-ui,sans-serif';
        var filterTxt = '筛选：' + (tlState.cat || '全部类型') + (tlState.q ? (' · 关键词“' + tlState.q + '”') : '') + ' · 时间窗口 ' + tlState.pct + '% · 共 ' + list.length + ' / ' + tlItems.length + ' 条';
        ctx.fillText(filterTxt, pad, 78);
        ctx.font = fs + 'px "Microsoft YaHei",system-ui,sans-serif';
        rows.forEach(function (r) {
          if (r.y + r.h > H) return;
          var c = TL_COLORS[r.it.cat] || '#94a3b8';
          ctx.fillStyle = 'rgba(247,249,253,1)';
          ctx.fillRect(pad - 12, r.y - 14, W - (pad - 12) * 2, r.h);
          ctx.fillStyle = c; ctx.fillRect(pad - 12, r.y - 14, 4, r.h);
          ctx.fillStyle = '#33405c'; ctx.font = '600 12px "Microsoft YaHei",system-ui,sans-serif';
          ctx.fillText(r.it.time || '—', pad + 2, r.y + 4);
          ctx.fillStyle = c; ctx.fillText('[' + r.it.cat + ']', pad + 2, r.y + 20);
          ctx.fillStyle = '#1b2436'; ctx.font = fs + 'px "Microsoft YaHei",system-ui,sans-serif';
          r.lines.forEach(function (ln, li) { ctx.fillText(ln, pad + 80, r.y + 4 + li * lineH); });
        });
        ctx.fillStyle = '#8793a8'; ctx.font = '11px "Microsoft YaHei",system-ui,sans-serif';
        ctx.fillText('犀照 · 案件时间线导出 · 生成于 ' + new Date().toLocaleString('zh-CN') + ' · 原文来自案件字段「时间线」', pad, H - 18);
        var url = cv.toDataURL('image/png');
        try { window.__cd2TlExport = { w: W, h: H, count: list.length, len: url.length }; } catch (e0) {}
        try {
          var a = document.createElement('a');
          a.href = url;
          a.download = '案件时间线_' + (fields.caseNo || 'case').replace(/[^\w\-]/g, '_') + '.png';
          document.body.appendChild(a); a.click(); document.body.removeChild(a);
          toastSafe('已导出时间线图片（' + list.length + ' 条）');
        } catch (e1) { toastSafe('导出图片失败：' + (e1 && e1.message ? e1.message : e1)); }
        return url;
      }
      tlExportBtn.onclick = tlExportPNG;
      tlRange.oninput = function () { tlState.pct = parseInt(tlRange.value, 10) || 100; tlRender(); };
      tlSearch.addEventListener('input', function () { tlState.q = tlSearch.value || ''; tlRender(); });
      tlAxis.addEventListener('click', function (ev) {
        var rect = tlAxis.getBoundingClientRect();
        var W = tlAxis.width, pad = 16, span = (tlMax - tlMin) || 1;
        var x = (ev.clientX - rect.left) / Math.max(1, rect.width) * W;
        var best = null, bd = 1e9;
        tlFiltered().forEach(function (it) {
          if (!isFinite(it.ts) || !(tlMax > tlMin)) return;
          var ix = pad + ((it.ts - tlMin) / span) * (W - pad * 2);
          var d = Math.abs(ix - x);
          if (d < bd) { bd = d; best = it; }
        });
        if (best) { tlState.sel = best.i; tlShowDetail(best); tlRender(); }
      });

      function tlRender() {
        bindTlChips();
        var list = tlFiltered();
        tlCountEl.textContent = (list.length === tlItems.length) ? ('共 ' + tlItems.length + ' 条') : ('筛选 ' + list.length + ' / ' + tlItems.length + ' 条');
        tlRangeLabel.textContent = tlState.pct >= 100 ? '时间窗口：全部' : ('时间窗口：最近 ' + tlState.pct + '%' + (isFinite(tlMin) ? '（' + tlFmtLocal(tlCutoff()) + ' 起）' : ''));
        tlAxis.style.display = (tlTimed.length >= 2) ? 'block' : 'none';
        tlDrawAxis(list);
        tlList.innerHTML = '';
        try { tlList.dataset.count = String(tlItems.length); tlList.dataset.filtered = String(list.length); } catch (e) {}
        if (!tlItems.length) { tlList.appendChild(el('div', 'cd2-empty', '暂无时间线事件记录')); return; }
        if (!list.length) { tlList.appendChild(el('div', 'cd2-empty', '没有符合筛选条件的事件：可清空关键词或选择「全部」')); return; }
        var cap = 150;
        var show = list.length > cap ? list.slice(-cap) : list;
        if (list.length > cap) tlList.appendChild(el('div', 'cd2-tl-note', '共 ' + list.length + ' 条，当前显示最近 ' + cap + ' 条；可用分类/关键词/时间窗口缩小范围，或导出完整筛选结果。'));
        show.forEach(function (it) {
          var row = el('div', 'cd2-tl-item' + (tlState.sel === it.i ? ' on' : ''));
          row.style.setProperty('--c', TL_COLORS[it.cat] || '#94a3b8');
          row.setAttribute('data-idx', String(it.i));
          row.setAttribute('role', 'button');
          row.tabIndex = 0;
          var dot = el('i', 'cd2-tl-dot'); dot.style.background = TL_COLORS[it.cat] || '#94a3b8';
          row.appendChild(dot);
          var timeEl = el('div', 'cd2-tl-time', it.time || '—');
          timeEl.title = it.time || '';
          row.appendChild(timeEl);
          var textEl = el('div', 'cd2-tl-text');
          if (tlState.q) {
            var q = tlState.q, lower = it.text.toLowerCase(), lq = q.toLowerCase(), pos = 0, m;
            while ((m = lower.indexOf(lq, pos)) >= 0) {
              textEl.appendChild(document.createTextNode(it.text.slice(pos, m)));
              var mark = document.createElement('mark'); mark.textContent = it.text.slice(m, m + q.length); textEl.appendChild(mark);
              pos = m + q.length;
            }
            textEl.appendChild(document.createTextNode(it.text.slice(pos)));
          } else textEl.textContent = it.text;
          row.appendChild(textEl);
          row.appendChild(el('div', 'cd2-tl-cat', it.cat));
          row.onclick = function () { tlState.sel = it.i; tlShowDetail(it); tlRender(); };
          row.onkeydown = function (e) { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); tlState.sel = it.i; tlShowDetail(it); tlRender(); } };
          tlList.appendChild(row);
        });
      }
      if (tlItems.length) tlRender(); else tlList.appendChild(el('div', 'cd2-empty', '暂无时间线事件记录'));
      if (tlState.sel >= 0 && tlItems[tlState.sel]) tlShowDetail(tlItems[tlState.sel]);
      pane.appendChild(tlBlock);

      /* 涉案人员 */
      var pBlock = el('section', 'cd2-block');
      var pHead = el('div', 'cd2-block-head');
      var pT = el('div', 't');
      pT.appendChild(el('b', '', '涉案人员'));
      pT.appendChild(el('span', '', '人员节点来自案件知识图谱（case_persons 关联）'));
      pHead.appendChild(pT);
      var pActs = el('div', 'acts');
      var pGo = el('button', 'cd2-btn sm', '打开人员模块'); pGo.type = 'button';
      pGo.onclick = function () { navModule('人员'); };
      pActs.appendChild(pGo);
      var pKg = el('button', 'cd2-btn sm', '查看知识图谱'); pKg.type = 'button';
      pKg.onclick = function () { showTab('intel'); var c = st.cardsById.kg; if (c) expandCard(c, true); };
      pActs.appendChild(pKg);
      pHead.appendChild(pActs);
      pBlock.appendChild(pHead);
      var pBody = el('div');
      pBlock.appendChild(pBody);
      st.personSlot = pBody;
      renderPersons();
      pane.appendChild(pBlock);

      function renderPersons() {
        if (!st.personSlot || st.disposed) return;
        pBody.innerHTML = '';
        if (!st.kg) {
          pBody.appendChild(el('div', 'cd2-loading', '正在读取关联人员…'));
          return;
        }
        if (!st.kg.ok) {
          pBody.appendChild(el('div', 'cd2-empty', '读取关联人员失败（' + (st.kg.error || '知识图谱不可用') + '）；可点击「打开人员模块」查看全部人员。'));
          return;
        }
        if (!st.kg.persons.length) {
          pBody.appendChild(el('div', 'cd2-empty', '暂未关联涉案人员。可在「人员」模块登记人员并关联到本案。'));
          return;
        }
        var chipsWrap = el('div', 'cd2-chips');
        st.kg.persons.forEach(function (name) {
          var c = el('span', 'cd2-chip');
          c.appendChild(el('b', '', name));
          c.appendChild(document.createTextNode(' · 人员'));
          chipsWrap.appendChild(c);
        });
        pBody.appendChild(chipsWrap);
      }
    }

    /* ---------- 智能研判 ---------- */
    function createIntelTab(pane) {
      pane.appendChild(el('div', 'cd2-group', '创新研判'));
      addCard(pane, 'intel', 'omni');
      addCard(pane, 'intel', 'kg');
      addCard(pane, 'intel', 'swarm');
      addCard(pane, 'intel', 'brain');
      addCard(pane, 'intel', 'health');
      addCard(pane, 'intel', 'testimony');
      addCard(pane, 'intel', 'nlu');
      addCard(pane, 'intel', 'multimodal');
      addCard(pane, 'intel', 'gesture');
      addCard(pane, 'intel', 'face');
      addCard(pane, 'intel', 'clues');
      addCard(pane, 'intel', 'interview');
      addCard(pane, 'intel', 'smartsearch');
      addCard(pane, 'intel', 'accessibility');
      addCard(pane, 'intel', 'caseqa');
      addCard(pane, 'intel', 'auditpilot');
      addCard(pane, 'intel', 'docgen');
      addCard(pane, 'intel', 'autoclue');
      addCard(pane, 'intel', 'timeline');
      addCard(pane, 'intel', 'custody');
      addCard(pane, 'intel', 'qtree');
      addCard(pane, 'intel', 'transcript');
      addCard(pane, 'intel', 'fileroute');
      addCard(pane, 'intel', 'patternlink');
      addCard(pane, 'intel', 'actionsuggest');
      addCard(pane, 'intel', 'voiceask');
      addCard(pane, 'intel', 'reconreg');
      addCard(pane, 'intel', 'avatar_guide');
      addCard(pane, 'intel', 'spacetime');
      addCard(pane, 'intel', 'deadlinewatch');
      addCard(pane, 'intel', 'eventingest');
      addCard(pane, 'intel', 'casebrief');
      addCard(pane, 'intel', 'swarmpanel');
      addCard(pane, 'intel', 'interroguard');
      addCard(pane, 'intel', 'contradict');
      addCard(pane, 'intel', 'evidgaps');
      addCard(pane, 'intel', 'edata');
      addCard(pane, 'intel', 'crosscam');
      addCard(pane, 'intel', 'graphreason');
      addCard(pane, 'intel', 'mocktrial');
      addCard(pane, 'intel', 'signdict');
      addCard(pane, 'intel', 'syncconflict');
      addCard(pane, 'intel', 'casefile');
      addCard(pane, 'intel', 'caseaudit');
      addCard(pane, 'intel', 'proactive');
      addCard(pane, 'intel', 'reconqa');
      addCard(pane, 'intel', 'memkg');
      addCard(pane, 'intel', 'sigloc');
      addCard(pane, 'intel', 'equip');
      addCard(pane, 'intel', 'portrait');
      addCard(pane, 'intel', 'portraitLink');
      addCard(pane, 'intel', 'autopilot');
      addCard(pane, 'intel', 'doccheck');
      addCard(pane, 'intel', 'graphview');
      addCard(pane, 'intel', 'voiceauto');
      addCard(pane, 'intel', 'link');
      addCard(pane, 'intel', 'sandbox');
      addCard(pane, 'intel', 'surveil');
      addCard(pane, 'intel', 'memory');
      pane.appendChild(el('div', 'cd2-group', 'Agent 运行与记忆'));
      addCard(pane, 'intel', 'todos');
      addCard(pane, 'intel', 'caremem');
      addCard(pane, 'intel', 'usage');
      addCard(pane, 'intel', 'reflect');
      if (window.XZIntelOrganizer && typeof window.XZIntelOrganizer.organize === 'function') {
        try { window.XZIntelOrganizer.organize(pane); } catch (eOrg) {}
      }
    }

    /* ---------- 审计 ---------- */
    function renderAuditTab(pane) {
      var block = el('section', 'cd2-block');
      var bh = el('div', 'cd2-block-head');
      var bt = el('div', 't');
      bt.appendChild(el('b', '', '案件相关审计记录'));
      bt.appendChild(el('span', '', 'SHA-256 哈希链 · 追加写审计日志 · 按案号查询'));
      bh.appendChild(bt);
      var acts = el('div', 'acts');
      var ref = el('button', 'cd2-btn sm', '刷新'); ref.type = 'button';
      var go = el('button', 'cd2-btn sm', '打开审计模块'); go.type = 'button';
      go.onclick = function () { navModule('审计'); };
      acts.appendChild(ref); acts.appendChild(go);
      bh.appendChild(acts);
      block.appendChild(bh);
      var statusEl = el('div', 'cd2-audit-status', '准备读取…');
      var wrap = el('div', 'cd2-table-wrap');
      wrap.hidden = true;
      var table = el('table', 'cd2-mini-table');
      table.innerHTML = '<thead><tr><th>#</th><th>时间</th><th>操作人</th><th>动作</th><th>对象</th><th>哈希</th></tr></thead><tbody></tbody>';
      wrap.appendChild(table);
      var pager = el('div', 'cd2-rel-pager');
      block.appendChild(statusEl);
      block.appendChild(wrap);
      block.appendChild(pager);
      pane.appendChild(block);

      var LIMIT = 20, offset = 0, total = 0, busy = false, reqSeq = 0;
      async function load() {
        if (st.disposed || busy) return;
        if (!fields.caseNo) {
          statusEl.textContent = '案件缺少案号，无法按案号查询相关审计记录。';
          wrap.hidden = true;
          pager.innerHTML = '';
          return;
        }
        busy = true; var my = ++reqSeq;
        statusEl.textContent = '正在读取案件相关审计记录…';
        var r = null;
        try { r = await ctl.action('audit.query', { q: fields.caseNo, limit: LIMIT, offset: offset }); }
        catch (e) { r = { ok: false, message: (e && e.message) || String(e) }; }
        if (st.disposed || my !== reqSeq) return;
        busy = false;
        if (!r || r.ok === false) {
          statusEl.textContent = '审计记录读取失败：' + ((r && (r.message || r.error)) || '后端无响应') + '（可点击「刷新」重试）';
          wrap.hidden = true;
          pager.innerHTML = '';
          return;
        }
        var rows = Array.isArray(r.rows) ? r.rows : [];
        total = Number(r.matched != null ? r.matched : (r.count != null ? r.count : rows.length)) || rows.length;
        var tbody = table.querySelector('tbody');
        tbody.innerHTML = '';
        if (!rows.length) {
          wrap.hidden = true;
          statusEl.textContent = '未找到与案号 ' + fields.caseNo + ' 相关的审计记录。';
          pager.innerHTML = '';
          return;
        }
        wrap.hidden = false;
        rows.forEach(function (row) {
          var tr = document.createElement('tr');
          var tdSeq = el('td', 'nowrap', row.seq != null ? ('#' + row.seq) : (row.id || '—'));
          var tdAt = el('td', 'nowrap', shortTime(row.at) || '—');
          var tdActor = el('td', '', row.actor || '—');
          var tdAct = el('td', '', row.action || '—');
          var tdRes = el('td', '', row.resource || '—');
          var tdHash = el('td', 'mono', String(row.hash || '').slice(0, 16) + (String(row.hash || '').length > 16 ? '…' : ''));
          if (row.hash) tdHash.title = String(row.hash);
          tr.appendChild(tdSeq); tr.appendChild(tdAt); tr.appendChild(tdActor); tr.appendChild(tdAct); tr.appendChild(tdRes); tr.appendChild(tdHash);
          tbody.appendChild(tr);
        });
        statusEl.textContent = '已加载 ' + (offset + 1) + '–' + (offset + rows.length) + ' / 共 ' + total + ' 条（按案号 ' + fields.caseNo + ' 匹配）';
        renderPager(rows.length);
      }
      function renderPager(count) {
        pager.innerHTML = '';
        var prev = el('button', 'cd2-btn sm', '上一页'); prev.type = 'button';
        prev.disabled = offset <= 0;
        prev.onclick = function () { offset = Math.max(0, offset - LIMIT); load(); };
        var info = el('span', '', '第 ' + (Math.floor(offset / LIMIT) + 1) + ' 页');
        var next = el('button', 'cd2-btn sm', '下一页'); next.type = 'button';
        next.disabled = offset + count >= total;
        next.onclick = function () { if (offset + LIMIT < total) { offset += LIMIT; load(); } };
        pager.appendChild(prev); pager.appendChild(info); pager.appendChild(next);
      }
      ref.onclick = function () { offset = 0; load(); };
      load();
    }

    /* ---------- 关联列表卡构建 ---------- */
    function buildRelatedList(ctx, body, card, kind) {
      var meta = REL_META[kind];
      var wrap = el('div', 'cd2-rel');
      var top = el('div', 'cd2-rel-top');
      top.appendChild(el('span', 'cd2-rel-note', '本地 SQLite · 案号 ' + (fields.caseNo || '—') + ' · 点击条目查看详情'));
      var refresh = el('button', 'cd2-btn sm', '刷新'); refresh.type = 'button';
      var go = el('button', 'cd2-btn sm', '打开' + meta.label + '模块'); go.type = 'button';
      go.onclick = function () { navModule(meta.rail); };
      top.appendChild(refresh); top.appendChild(go);
      var listEl = el('div', 'cd2-rel-list');
      var pager = el('div', 'cd2-rel-pager');
      wrap.appendChild(top); wrap.appendChild(listEl); wrap.appendChild(pager);
      body.appendChild(wrap);

      var rows = [], page = 0, PAGE = 5, busy = false, disposed = false, reqSeq = 0;
      ctx.addCleanup(function () { disposed = true; reqSeq++; });

      function labelOf(row) {
        if (kind === 'evidence') return (row.code || row.id || '证据') + (row.type ? (' · ' + row.type) : '');
        if (kind === 'documents') return row.title || ('文书 ' + (row.id || ''));
        if (kind === 'deadlines') return row.node_type || ('期限 ' + (row.id || ''));
        if (kind === 'properties') return (row.name || '财物') + (row.code ? (' · ' + row.code) : '');
        return row.id || '—';
      }
      function metaOf(row) {
        var parts = [];
        if (kind === 'evidence') {
          if (row.status) parts.push(STATUS_TEXT(row.status));
          if (row.collected_at) parts.push(shortTime(row.collected_at));
          if (row.source) parts.push(row.source);
        } else if (kind === 'documents') {
          if (row.status) parts.push(STATUS_TEXT(row.status));
          if (row.version) parts.push('v' + row.version);
          if (row.created_at) parts.push(shortTime(row.created_at));
        } else if (kind === 'deadlines') {
          if (row.status) parts.push(STATUS_TEXT(row.status));
          if (row.due_at) parts.push('到期 ' + row.due_at);
          if (row.level) parts.push(row.level);
        } else if (kind === 'properties') {
          if (row.status) parts.push(STATUS_TEXT(row.status));
          if (row.category) parts.push(row.category);
          if (row.value) parts.push('价值 ' + row.value);
        }
        return parts;
      }
      function renderList() {
        listEl.innerHTML = '';
        if (!rows.length) {
          listEl.appendChild(el('div', 'cd2-empty', '暂无关联' + meta.label + '（按案号 ' + (fields.caseNo || '—') + ' 筛选）'));
          pager.innerHTML = '';
          return;
        }
        var total = rows.length;
        var start = page * PAGE;
        var slice = rows.slice(start, start + PAGE);
        slice.forEach(function (row) {
          var btn = el('button', 'cd2-rel-row');
          btn.type = 'button';
          btn.title = '打开该' + meta.label + '详情';
          btn.appendChild(el('b', '', labelOf(row)));
          var metaEl = el('span', 'meta');
          metaOf(row).forEach(function (part) { metaEl.appendChild(el('span', 'cd2-chip', part)); });
          btn.appendChild(metaEl);
          btn.onclick = function () { openRelated(kind, row.id); };
          listEl.appendChild(btn);
        });
        pager.innerHTML = '';
        if (total > PAGE) {
          var prev = el('button', 'cd2-btn sm', '上一页'); prev.type = 'button';
          prev.disabled = page <= 0;
          prev.onclick = function () { if (page > 0) { page--; renderList(); } };
          var info = el('span', '', (start + 1) + '–' + Math.min(total, start + PAGE) + ' / ' + total);
          var next = el('button', 'cd2-btn sm', '下一页'); next.type = 'button';
          next.disabled = start + PAGE >= total;
          next.onclick = function () { if (start + PAGE < total) { page++; renderList(); } };
          pager.appendChild(prev); pager.appendChild(info); pager.appendChild(next);
        }
      }
      async function load(showToast) {
        if (disposed || busy) return;
        if (!fields.caseNo) {
          listEl.innerHTML = '';
          listEl.appendChild(el('div', 'cd2-empty', '案件缺少案号，无法筛选关联' + meta.label + '。'));
          pager.innerHTML = '';
          return;
        }
        busy = true; var my = ++reqSeq;
        listEl.innerHTML = '';
        listEl.appendChild(el('div', 'cd2-loading', '正在读取关联' + meta.label + '…'));
        pager.innerHTML = '';
        var res = null;
        try {
          var raw = await bridge.call('list', kind);
          res = typeof raw === 'string' ? JSON.parse(raw) : raw;
        } catch (e) { res = null; }
        if (disposed || my !== reqSeq) return;
        busy = false;
        if (!res || !Array.isArray(res.rows)) {
          listEl.innerHTML = '';
          listEl.appendChild(el('div', 'cd2-error', '读取关联' + meta.label + '失败，请点击「刷新」重试。'));
          return;
        }
        rows = res.rows.filter(function (r) { return r && String(r.case_no || '').trim() === fields.caseNo; });
        page = 0;
        ctx.relatedCounts[kind] = rows.length;
        if (card && card.subEl) card.subEl.textContent = '关联 ' + rows.length + ' ' + (kind === 'documents' ? '份' : (kind === 'properties' ? '项' : '项')) + ' · 案号 ' + fields.caseNo;
        renderList();
        if (showToast) toastSafe('关联' + meta.label + '已刷新（' + rows.length + ' 条）');
      }
      refresh.onclick = function () { load(true); };
      load(false);
    }
  }

  function STATUS_TEXT(v) {
    var s = String(v || '');
    var M = {
      DISCOVERED: '发现', EXTRACTED: '提取', SEALED: '封存', SUBMITTED: '送检', TESTED: '鉴定', NOTIFIED: '告知', TRANSFERRED: '移送', ARCHIVED: '归档', REJECTED: '驳回',
      DRAFT: '草稿', REVIEW: '审核中', APPROVED: '已批准', RETURNED: '已退回', SERVED: '已送达', CANCELLED: '已作废',
      PENDING: '待办', DONE: '已完成', OPEN: '办理中', CLOSED: '已关闭',
      SEIZED: '扣押', IN_CUSTODY: '保管', APPRAISED: '已估价', DISPOSED: '已处置'
    };
    return M[s] || s || '—';
  }

  /* ---------- 全局启动/跳转辅助 ---------- */
  function closeDetailModal() {
    var btn = document.getElementById('detailClose');
    if (btn) { try { btn.click(); return; } catch (e) {} }
    var dl = document.getElementById('detailLayer');
    if (dl) dl.classList.remove('show');
    if (typeof xzClearDetailCtx === 'function') { try { xzClearDetailCtx(); } catch (e) {} }
    if (typeof xrunDetailCleanups === 'function') { try { xrunDetailCleanups(); } catch (e) {} }
  }
  function navModule(railLabel) {
    closeDetailModal();
    setTimeout(function () {
      var b = document.querySelector('.rail-btn[data-mod="' + railLabel + '"]');
      if (b) { try { b.click(); } catch (e) {} }
    }, 0);
  }
  function openRelated(kind, id) {
    var meta = REL_META[kind];
    if (!meta || !id) return;
    var b = document.querySelector('.rail-btn[data-mod="' + meta.rail + '"]');
    if (!b) { toastSafe('未找到「' + meta.rail + '」模块入口'); return; }
    try { b.click(); } catch (e) {}
    setTimeout(function () {
      try { if (typeof xopenDetail === 'function') xopenDetail(id); else if (window.xopenDetail) window.xopenDetail(id); } catch (e2) {}
    }, 240);
  }
  function launchScene3D(caseId) {
    var api = window.__XZScene3D;
    if (!api || typeof api.open !== 'function') { toastSafe('现场3D模块未加载'); return; }
    var sel = document.getElementById('s3Case');
    var cid = String(caseId || '');
    if (sel) {
      try {
        var has = Array.prototype.some.call(sel.options || [], function (o) { return o.value === cid; });
        if (has) sel.value = cid;
      } catch (e) {}
    }
    try { api.open(); } catch (e2) { toastSafe('打开现场3D失败：' + ((e2 && e2.message) ? e2.message : e2)); return; }
    setTimeout(function () {
      try {
        var s = document.getElementById('s3Case');
        if (!s || !cid) return;
        var ok = Array.prototype.some.call(s.options || [], function (o) { return o.value === cid; });
        if (ok && s.value !== cid) {
          s.value = cid;
          s.dispatchEvent(new Event('change'));
        }
      } catch (e3) {}
    }, 700);
  }
  function launchWorld(caseId) {
    if (window.XZWorld && typeof window.XZWorld.open === 'function') {
      try { window.XZWorld.open(String(caseId || '')); } catch (e) { toastSafe('打开实景世界失败：' + ((e && e.message) ? e.message : e)); }
    } else toastSafe('实景世界模块未加载');
  }
  function launchWorldGen(caseId) {
    if (window.XZWorldGen && typeof window.XZWorldGen.openPanel === 'function') {
      try { window.XZWorldGen.openPanel(String(caseId || '')); } catch (e) { toastSafe('打开世界生成器失败：' + ((e && e.message) ? e.message : e)); }
    } else toastSafe('世界生成器模块未加载');
  }
  function pickReconFile() {
    var ctl = activeCtl;
    if (!ctl) return;
    ctl.showTab('scene');
    var sel = document.querySelector('#detailFields [data-cd2-card="recon"]');
    if (!sel) { toastSafe('未找到三维重建面板'); return; }
    var toggle = sel.querySelector('.cd2-card-toggle');
    var body = sel.querySelector('.cd2-card-body');
    if (!body) return;
    if (body.hidden && toggle) { try { toggle.click(); } catch (e) {} }
    var inp = body.querySelector('input[type="file"]');
    if (inp) {
      try { inp.click(); return; } catch (e2) {}
    }
    toastSafe('请点击「三维现场重建」面板中的选择文件按钮');
  }
  function quickReview() {
    var ctl = activeCtl;
    if (!ctl) return;
    ctl.showTab('review');
    var c = document.querySelector('#detailFields [data-cd2-card="review"]');
    if (!c) { toastSafe('审查面板未就绪'); return; }
    var body = c.querySelector('.cd2-card-body');
    var toggle = c.querySelector('.cd2-card-toggle');
    if (body && body.hidden && toggle) { try { toggle.click(); } catch (e) {} }
    setTimeout(function () {
      var btn = document.querySelector('#detailFields [data-cd2-card="review"] .cr-btn-fast');
      if (btn) {
        if (!btn.disabled) { try { btn.click(); } catch (e) {} }
      } else {
        toastSafe('审查面板已展开，请点击「快速审查（当前数据）」');
      }
    }, 30);
  }

  window.XZCaseDetailV2 = {
    version: VERSION,
    build: build,
    getController: function () { return activeCtl; },
    ensureSelector: function (sel) {
      if (activeCtl && !activeCtl.disposed) return activeCtl.ensureSelector(sel);
      return false;
    },
    showTab: function (id) {
      if (activeCtl && !activeCtl.disposed) return activeCtl.showTab(id);
      return false;
    },
    setMode: function (m) {
      m = (m === 'full') ? 'full' : 'compact';
      saveMode(m);
      if (activeCtl && !activeCtl.disposed) return activeCtl.setMode(m);
      return m;
    },
    getMode: function () { return activeCtl && !activeCtl.disposed && activeCtl._mode ? activeCtl._mode() : readMode(); },
    closeDetail: closeDetailModal
  };
})();
