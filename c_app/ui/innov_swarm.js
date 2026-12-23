/* innov_swarm.js - 犀照「蜂群智能主动全路径案件分析推演」前端面板
 *
 * 由 workspace.js 的案件详情在总览后调用 window.XzSwarm.attachPanel(box, caseId) 挂载。
 * 后端动作（data_cmds.inc → xz_swarm.c，双端同源）：
 *   case.swarm.analyze/status/get/list/update/delete/apply_actions/feedback/cancel/settings/settings.save/proactive
 *
 * 特点：异步轮询进度、专家蜂群卡片、发现/突破口/假设/矛盾缺口/行动清单/推理路径分区、
 * 引用溯源（ref_index 真实记录详情）、编辑/确认/驳回/备注/转待办、历史对比/重跑/删除、
 * 聚焦问题重跑、设置主动提醒、无 AI 降级如实标注。无外部依赖。
 */
(function () {
  'use strict';
  if (window.XzSwarm && window.XzSwarm.attachPanel) return;

  var STYLE_ID = 'xzSwarmStyle';
  var stylesInjected = false;
  var MODE_LABEL = { fast: '快速(本地)', local: '快速(本地)', standard: '标准(本地+AI)', deep: '深度(本地+AI+复核)' };
  var STATUS_LABEL = {
    queued: '排队中', running: '运行中', done: '已完成', failed: '失败', cancelled: '已取消',
    'done-ai': 'AI完成', 'done-local': '本地完成', 'ai-failed-local': 'AI失败·本地降级', 'ai-failed': 'AI失败'
  };
  var SEV_LABEL = { critical: '严重', high: '高', medium: '中', low: '低' };
  var FIND_STATUS = { active: '待确认', confirmed: '已采纳', rejected: '已驳回' };
  var ACT_STATUS = { pending: '待办', doing: '进行中', done: '已完成', blocked: '阻塞', selected: '已选', skipped: '已跳过', converted: '已转待办' };
  var KIND_LABEL = {
    case: '案件', evidence: '证据', custody: '保管链', analysis: '分析', document: '文书', deadline: '期限',
    measure: '措施', property: '财物', finance: '资金', event: '时间线', annotation: '现场标注', scene_model: '现场模型',
    ingest: '入库', meeting: '会议', minutes: '纪要', utterance: '笔录', kg_node: '图谱节点', kg_edge: '图谱关系',
    kg_fact: '图谱事实', agent_task: 'Agent任务', suggestion: '建议', todo: '待办', hypothesis: '假设', audit: '审计',
    surveillance: '监控分析', person: '人员'
  };

  function injectStyle() {
    if (stylesInjected) return;
    var old = document.getElementById(STYLE_ID);
    if (old) { stylesInjected = true; return; }
    var css = [
      '.sw-root{margin-top:12px;border:1px solid rgba(124,92,255,.28);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,249,253,.96));padding:12px 14px;display:flex;flex-direction:column;gap:10px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.sw-root *{box-sizing:border-box}',
      '.sw-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.sw-title{font-size:14px;font-weight:700;letter-spacing:.2px}',
      '.sw-sub{font-size:10.5px;color:#7a879f}',
      '.sw-badge{font-size:9.5px;font-weight:700;padding:2px 7px;border-radius:7px;border:1px solid transparent;white-space:nowrap}',
      '.sw-badge.ai{background:rgba(124,92,255,.12);border-color:rgba(124,92,255,.3);color:#4a53c0}',
      '.sw-badge.local{background:rgba(56,189,248,.12);border-color:rgba(56,189,248,.32);color:#0b6a8a}',
      '.sw-badge.warn{background:rgba(255,196,102,.18);border-color:rgba(255,196,102,.45);color:#8a6415}',
      '.sw-badge.err{background:rgba(255,93,162,.12);border-color:rgba(255,93,162,.35);color:#a32857}',
      '.sw-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.sw-controls{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.sw-select,.sw-input{height:30px;border:1px solid rgba(23,38,74,.14);border-radius:8px;padding:0 8px;font-family:inherit;font-size:11.5px;background:#fff;color:#1b2436;outline:none}',
      '.sw-input{flex:1;min-width:180px}',
      '.sw-input:focus,.sw-select:focus{border-color:rgba(124,92,255,.55);box-shadow:0 0 0 2px rgba(124,92,255,.1)}',
      '.sw-btn{height:30px;font-size:11px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap;transition:.15s}',
      '.sw-btn:hover{border-color:rgba(124,92,255,.5);color:#4a53c0;background:rgba(124,92,255,.05)}',
      '.sw-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.sw-btn.primary{background:linear-gradient(120deg,#7c5cff,#38bdf8);border-color:transparent;color:#fff;font-weight:700}',
      '.sw-btn.primary:hover{filter:brightness(1.05);color:#fff}',
      '.sw-btn.danger{color:#a32857;border-color:rgba(255,93,162,.35)}',
      '.sw-btn.mini{height:24px;font-size:10px;padding:0 8px;border-radius:6px}',
      '.sw-settings{display:flex;align-items:center;gap:10px;flex-wrap:wrap;font-size:10.5px;color:#5c6880;border:1px dashed rgba(23,38,74,.12);border-radius:9px;padding:6px 9px;background:rgba(247,249,253,.7)}',
      '.sw-settings label{display:inline-flex;align-items:center;gap:4px;cursor:pointer}',
      '.sw-status{font-size:11px;color:#4a5670;white-space:pre-wrap;word-break:break-all}',
      '.sw-status.err{color:#a32857}.sw-status.ok{color:#1e7d4f}',
      '.sw-progress{height:6px;border-radius:4px;background:rgba(23,38,74,.08);overflow:hidden;display:none}',
      '.sw-progress.on{display:block}',
      '.sw-progress > i{display:block;height:100%;width:0%;background:linear-gradient(90deg,#7c5cff,#38bdf8);transition:width .35s ease}',
      '.sw-experts{display:grid;grid-template-columns:repeat(auto-fill,minmax(190px,1fr));gap:7px}',
      '.sw-exp{border:1px solid rgba(23,38,74,.09);border-radius:10px;background:#fff;padding:8px 9px;display:flex;flex-direction:column;gap:4px;min-width:0}',
      '.sw-exp.failed{border-color:rgba(255,93,162,.35);background:rgba(255,93,162,.03)}',
      '.sw-exp.running{border-color:rgba(124,92,255,.35);background:rgba(124,92,255,.035)}',
      '.sw-exp-head{display:flex;align-items:center;gap:5px;flex-wrap:wrap;font-weight:600;font-size:11.5px}',
      '.sw-exp-meta{font-size:10px;color:#7a879f;display:flex;gap:6px;flex-wrap:wrap}',
      '.sw-exp-body{font-size:10.5px;color:#33405c;display:none;flex-direction:column;gap:4px;border-top:1px dashed rgba(23,38,74,.1);padding-top:5px;margin-top:2px}',
      '.sw-exp.open .sw-exp-body{display:flex}',
      '.sw-think{font-size:10px;color:#5c6880;padding-left:8px;border-left:2px solid rgba(124,92,255,.25);margin:1px 0;word-break:break-word}',
      '.sw-section{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:10px 11px;display:flex;flex-direction:column;gap:8px}',
      '.sw-sec-head{display:flex;align-items:center;gap:7px;flex-wrap:wrap}',
      '.sw-sec-title{font-size:12.5px;font-weight:700;color:#1b2436}',
      '.sw-sec-count{font-size:10px;color:#7a879f}',
      '.sw-sec-tools{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}',
      '.sw-summary-text{font-size:11.5px;color:#2b3449;line-height:1.7;white-space:pre-wrap;word-break:break-word}',
      '.sw-chips{display:flex;gap:5px;flex-wrap:wrap}',
      '.sw-chip{font-size:10px;padding:1px 7px;border-radius:7px;background:rgba(23,38,74,.055);border:1px solid rgba(23,38,74,.09);color:#44506a;white-space:nowrap}',
      '.sw-chip b{color:#1b2436}',
      '.sw-empty{font-size:11px;color:#8b96ab;padding:6px 2px}',
      '.sw-card{border:1px solid rgba(23,38,74,.09);border-left:3px solid #94a3b8;border-radius:9px;background:#fff;padding:8px 10px;display:flex;flex-direction:column;gap:5px}',
      '.sw-card.critical{border-left-color:#ff5da2;background:rgba(255,93,162,.03)}',
      '.sw-card.high{border-left-color:#f5b64b;background:rgba(255,196,102,.04)}',
      '.sw-card.medium{border-left-color:#38bdf8}',
      '.sw-card.low{border-left-color:#94a3b8}',
      '.sw-card.rejected{opacity:.6;background:rgba(23,38,74,.03)}',
      '.sw-card.confirmed{border-left-color:#34d399;background:rgba(74,222,128,.035)}',
      '.sw-card-top{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.sw-card-title{font-size:12px;font-weight:700;color:#1b2436;word-break:break-word}',
      '.sw-card-detail{font-size:11px;color:#3a465e;line-height:1.65;white-space:pre-wrap;word-break:break-word}',
      '.sw-card-sug{font-size:10.5px;color:#4a53c0;background:rgba(124,92,255,.06);border-radius:7px;padding:4px 7px;word-break:break-word}',
      '.sw-card-actions{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.sw-sev{font-size:9.5px;font-weight:700;padding:1px 6px;border-radius:6px;border:1px solid transparent;white-space:nowrap}',
      '.sw-sev-critical{background:rgba(255,93,162,.15);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.sw-sev-high{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.sw-sev-medium{background:rgba(56,189,248,.14);border-color:rgba(56,189,242,.4);color:#0b6a8a}',
      '.sw-sev-low{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.sw-tag{font-size:9.5px;padding:1px 6px;border-radius:6px;background:rgba(23,38,74,.06);color:#5c6880;border:1px solid rgba(23,38,74,.08);white-space:nowrap}',
      '.sw-tag.ai{background:rgba(124,92,255,.12);border-color:rgba(124,92,255,.3);color:#4a53c0}',
      '.sw-tag.local{background:rgba(56,189,248,.1);border-color:rgba(56,189,248,.3);color:#0b6a8a}',
      '.sw-tag.both{background:rgba(74,222,128,.12);border-color:rgba(74,222,128,.35);color:#1e7d4f}',
      '.sw-tag.inferred{background:rgba(255,196,102,.16);border-color:rgba(255,196,102,.4);color:#8a6415}',
      '.sw-refs{display:flex;gap:4px;flex-wrap:wrap;align-items:center}',
      '.sw-ref{font-size:9.5px;padding:1px 6px;border-radius:6px;border:1px solid rgba(124,92,255,.22);background:rgba(124,92,255,.05);color:#4a53c0;cursor:pointer;white-space:nowrap;max-width:240px;overflow:hidden;text-overflow:ellipsis}',
      '.sw-ref:hover{background:rgba(124,92,255,.12)}',
      '.sw-ref-detail{font-size:10.5px;color:#33405c;background:rgba(247,249,253,.95);border:1px solid rgba(23,38,74,.09);border-radius:7px;padding:5px 8px;white-space:pre-wrap;word-break:break-word}',
      '.sw-edit{display:flex;flex-direction:column;gap:5px}',
      '.sw-edit input,.sw-edit textarea{width:100%;border:1px solid rgba(23,38,74,.14);border-radius:7px;padding:5px 7px;font-family:inherit;font-size:11px;color:#1b2436;outline:none;background:#fff}',
      '.sw-edit textarea{min-height:60px;resize:vertical}',
      '.sw-note{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.1);border-radius:7px;padding:3px 7px;word-break:break-word}',
      '.sw-scorebar{height:5px;border-radius:4px;background:rgba(23,38,74,.08);overflow:hidden;min-width:80px;flex:1}',
      '.sw-scorebar > i{display:block;height:100%;background:linear-gradient(90deg,#7c5cff,#38bdf8)}',
      '.sw-card ul{margin:2px 0 0;padding-left:16px}',
      '.sw-card li{font-size:10.5px;color:#44506a;line-height:1.55}',
      '.sw-hyp-top{display:flex;align-items:center;gap:7px;flex-wrap:wrap}',
      '.sw-hyp-rank{font-weight:700;color:#4a53c0;min-width:22px}',
      '.sw-hyp-text{font-size:11.5px;font-weight:600;color:#1b2436;flex:1;min-width:140px}',
      '.sw-col2{display:grid;grid-template-columns:1fr 1fr;gap:8px}',
      '@media (max-width:640px){.sw-col2{grid-template-columns:1fr}}',
      '.sw-act{display:flex;align-items:flex-start;gap:7px;border:1px solid rgba(23,38,74,.08);border-radius:8px;padding:6px 8px;background:#fff;flex-wrap:wrap}',
      '.sw-act.converted{background:rgba(74,222,128,.05);border-color:rgba(74,222,128,.3)}',
      '.sw-act input[type=checkbox]{margin-top:3px}',
      '.sw-act-main{flex:1;min-width:180px;display:flex;flex-direction:column;gap:3px}',
      '.sw-act-title{font-size:11.5px;color:#1b2436;font-weight:600;word-break:break-word}',
      '.sw-act-reason{font-size:10.5px;color:#5c6880;word-break:break-word}',
      '.sw-pri{font-size:9.5px;font-weight:700;padding:1px 6px;border-radius:6px;background:rgba(124,92,255,.1);color:#4a53c0;white-space:nowrap}',
      '.sw-pri.p5{background:rgba(255,93,162,.15);color:#a32857}.sw-pri.p4{background:rgba(255,196,102,.2);color:#8a6415}',
      '.sw-toggle{font-size:10.5px;color:#4a53c0;background:none;border:0;padding:0;cursor:pointer;font-family:inherit}',
      '.sw-hist{border:1px solid rgba(23,38,74,.09);border-radius:9px;background:#fff;padding:7px 9px;display:flex;flex-direction:column;gap:4px}',
      '.sw-hist-top{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.sw-hist-time{font-size:10px;color:#7a879f;font-variant-numeric:tabular-nums}',
      '.sw-hist-msg{font-size:11px;color:#33405c;word-break:break-word}',
      '.sw-hist-tools{display:flex;gap:5px;flex-wrap:wrap;margin-left:auto}',
      '.sw-cmp{border:1px solid rgba(124,92,255,.25);background:rgba(124,92,255,.04);border-radius:9px;padding:8px 10px;font-size:11px;color:#33405c;display:flex;flex-direction:column;gap:4px;white-space:pre-wrap;word-break:break-word}',
      '.sw-viz{width:100%;overflow:auto;border:1px solid rgba(23,38,74,.08);border-radius:8px;background:#fbfcff}',
      '.sw-tl{display:flex;flex-direction:column;gap:4px;max-height:240px;overflow:auto;padding:6px 8px}',
      '.sw-tl-item{display:flex;gap:7px;font-size:10.5px;color:#33405c;line-height:1.5}',
      '.sw-tl-at{color:#7a879f;min-width:120px;font-variant-numeric:tabular-nums;flex:none}',
      '.sw-stage{border-left:2px solid rgba(124,92,255,.35);padding-left:8px;margin-left:3px;display:flex;flex-direction:column;gap:3px}',
      '.sw-stage-title{font-size:11px;font-weight:600;color:#1b2436}',
      '.sw-stage-detail{font-size:10.5px;color:#5c6880;word-break:break-word}',
      '.sw-muted{color:#8b96ab;font-size:10px}'
    ].join('\n');
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = css;
    (document.head || document.documentElement).appendChild(s);
    stylesInjected = true;
  }

  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined && text !== null) e.textContent = String(text);
    return e;
  }
  function clear(node) { while (node && node.firstChild) node.removeChild(node.firstChild); }
  function clip(s, n) { s = String(s == null ? '' : s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function fmtTime(s) { return s ? String(s).replace('T', ' ').slice(0, 19) : ''; }

  async function callAction(name, args) {
    if (typeof bridge === 'undefined' || !bridge || typeof bridge.call !== 'function') {
      return { ok: false, message: '消息桥不可用（请确认在犀照客户端内打开）' };
    }
    var raw;
    try { raw = await bridge.call('action', name, JSON.stringify(args || {})); }
    catch (e) { return { ok: false, message: '调用失败：' + (e && e.message ? e.message : String(e)) }; }
    if (raw === null || raw === undefined || raw === '') return { ok: false, message: '后端未返回内容' };
    try {
      var o = JSON.parse(raw);
      return (o && typeof o === 'object') ? o : { ok: false, message: String(raw) };
    } catch (e) { return { ok: false, message: String(raw).slice(0, 300) }; }
  }

  function sevKey(s) { s = String(s || '').toLowerCase(); return SEV_LABEL[s] ? s : 'low'; }
  function makeSev(sev) { return el('span', 'sw-sev sw-sev-' + sevKey(sev), SEV_LABEL[sevKey(sev)] || sevKey(sev)); }
  function makeTag(text, cls) { return el('span', 'sw-tag' + (cls ? ' ' + cls : ''), text); }
  function makeSourceTag(src) {
    if (src === 'both') return makeTag('多专家一致', 'both');
    if (src === 'ai') return makeTag('AI补充', 'ai');
    return makeTag('本地规则', 'local');
  }
  function makeBadge(text, cls) { return el('span', 'sw-badge' + (cls ? ' ' + cls : ''), text); }
  function expertStatusCls(st) {
    if (st === 'done-ai') return 'ok';
    if (st === 'done-local') return 'local';
    if (st === 'running' || st === 'queued') return 'warn';
    if (st && st.indexOf('failed') >= 0) return 'err';
    return '';
  }

  /* 引用 chip + 详情弹层 */
  function makeRefChips(refs, refIndex, compact) {
    var wrap = el('div', 'sw-refs');
    var ids = Array.isArray(refs) ? refs.filter(Boolean) : [];
    if (!ids.length) return wrap;
    var detail = el('div', 'sw-ref-detail');
    detail.style.display = 'none';
    ids.slice(0, compact ? 6 : 14).forEach(function (rid) {
      var info = refIndex && refIndex[rid] ? refIndex[rid] : null;
      var label = info ? ((KIND_LABEL[info.kind] || info.kind || '记录') + ' · ' + clip(info.title || rid, 26)) : rid;
      var chip = el('button', 'sw-ref', label);
      chip.title = rid;
      chip.onclick = function (ev) {
        ev.stopPropagation();
        var show = detail.style.display === 'none' || detail.getAttribute('data-ref') !== rid;
        if (!info) {
          detail.textContent = '引用编号：' + rid + '（未在引用索引中，可能已失效）';
        } else {
          detail.textContent = '引用编号：' + rid + '\n类型：' + (KIND_LABEL[info.kind] || info.kind || '-') +
            '\n标题：' + (info.title || '-') + (info.subtitle ? '\n摘要：' + info.subtitle : '') +
            (info.at ? '\n时间：' + info.at : '') + (info.status ? '\n状态：' + info.status : '') +
            (info.source ? '\n来源：' + info.source : '');
        }
        detail.setAttribute('data-ref', rid);
        detail.style.display = show ? 'block' : 'none';
      };
      wrap.appendChild(chip);
    });
    if (ids.length > (compact ? 6 : 14)) wrap.appendChild(el('span', 'sw-muted', '等 ' + ids.length + ' 项'));
    var box = el('div');
    box.appendChild(wrap);
    box.appendChild(detail);
    return box;
  }

  function attachPanel(box, caseId) {
    if (!box || !caseId) return;
    injectStyle();
    if (box.querySelector && box.querySelector('.sw-root[data-case="' + caseId + '"]')) return;

    var st = {
      disposed: false, caseId: caseId, runId: '', data: null, status: null, runs: [],
      pollTimer: null, pollSeq: 0, busy: false, openExperts: {}, openSections: { findings: true, breaks: true, hyps: true, cg: true, actions: true, path: false, viz: false, hist: true },
      expandedFindings: false, expandedGaps: false, expandedActions: false, dirtySel: {}, compare: null,
      settings: null, editFindingId: '', editActionId: '', stage: 'idle'
    };

    var root = el('div', 'sw-root');
    root.setAttribute('data-case', caseId);
    box.appendChild(root);
    var head = el('div', 'sw-head');
    var title = el('div', 'sw-title', '蜂群智能研判 · 全路径推演');
    var sub = el('div', 'sw-sub', '现场/证据/人员/时间线/资金财物/监控/文书/期限/会议/关系网多专家并行');
    var headBadges = el('div', 'sw-chips');
    head.appendChild(title); head.appendChild(sub); head.appendChild(headBadges);
    root.appendChild(head);

    /* 控制区 */
    var controls = el('div', 'sw-controls');
    var modeSel = el('select', 'sw-select');
    [['fast', '快速 · 本地规则'], ['standard', '标准 · 本地+AI'], ['deep', '深度 · 本地+AI+复核']].forEach(function (p) {
      var o = el('option', '', p[1]); o.value = p[0]; modeSel.appendChild(o);
    });
    modeSel.value = 'standard';
    var focusInp = el('input', 'sw-input');
    focusInp.placeholder = '聚焦问题（可选）：如 谁最可能进入仓库？缺少什么证据？';
    var btnRun = el('button', 'sw-btn primary', '发起蜂群研判');
    var btnRefresh = el('button', 'sw-btn', '刷新');
    var btnCancel = el('button', 'sw-btn danger', '取消任务');
    btnCancel.style.display = 'none';
    controls.appendChild(modeSel); controls.appendChild(focusInp); controls.appendChild(btnRun); controls.appendChild(btnRefresh); controls.appendChild(btnCancel);
    root.appendChild(controls);

    /* 设置区 */
    var settingsRow = el('div', 'sw-settings');
    var cbEnabled = document.createElement('input'); cbEnabled.type = 'checkbox'; cbEnabled.checked = true;
    var lbEnabled = el('label'); lbEnabled.appendChild(cbEnabled); lbEnabled.appendChild(document.createTextNode(' 主动提醒（有新证据/入库/监控/标注变化时生成建议）'));
    var cbAuto = document.createElement('input'); cbAuto.type = 'checkbox';
    var lbAuto = el('label'); lbAuto.appendChild(cbAuto); lbAuto.appendChild(document.createTextNode(' 自动发起研判'));
    var ivInp = el('input', 'sw-input');
    ivInp.type = 'number'; ivInp.min = '30'; ivInp.max = '3600'; ivInp.style.width = '72px'; ivInp.style.flex = 'none'; ivInp.value = '120';
    var lbIv = el('label', '', '巡检间隔(秒)');
    var settingsNote = el('span', 'sw-muted', '');
    settingsRow.appendChild(lbEnabled); settingsRow.appendChild(lbAuto); settingsRow.appendChild(lbIv); settingsRow.appendChild(ivInp); settingsRow.appendChild(settingsNote);
    root.appendChild(settingsRow);

    /* 进度 */
    var statusLine = el('div', 'sw-status', '');
    var progress = el('div', 'sw-progress'); var progressBar = el('i'); progress.appendChild(progressBar);
    root.appendChild(statusLine); root.appendChild(progress);

    var expertsWrap = el('div', 'sw-experts');
    root.appendChild(expertsWrap);
    var resultWrap = el('div'); resultWrap.style.display = 'flex'; resultWrap.style.flexDirection = 'column'; resultWrap.style.gap = '10px';
    root.appendChild(resultWrap);
    var historyWrap = el('div', 'sw-section');
    root.appendChild(historyWrap);

    function setStatus(text, kind) {
      statusLine.textContent = text || '';
      statusLine.className = 'sw-status' + (kind ? ' ' + kind : '');
    }
    function setBusy(b) {
      st.busy = !!b;
      btnRun.disabled = !!b; btnRefresh.disabled = !!b;
      btnCancel.style.display = (b && st.runId) ? '' : 'none';
    }
    function setProgress(show, pct) {
      if (show) { progress.classList.add('on'); progressBar.style.width = Math.max(0, Math.min(100, pct || 0)) + '%'; }
      else { progress.classList.remove('on'); progressBar.style.width = '0%'; }
    }
    function clearPoll() {
      if (st.pollTimer) { clearTimeout(st.pollTimer); st.pollTimer = null; }
    }

    /* ---------- 设置 ---------- */
    async function loadSettings() {
      var r = await callAction('case.swarm.settings', {});
      if (st.disposed || !r || !r.ok) return;
      st.settings = r;
      cbEnabled.checked = !!r.enabled;
      cbAuto.checked = !!r.auto_run;
      ivInp.value = r.interval_sec || 120;
      settingsNote.textContent = r.ai_available ? ('AI 模型可用：' + (r.model || '')) : '未配置 DeepSeek API Key：AI 专家将如实降级为本地规则';
    }
    async function saveSettings() {
      var r = await callAction('case.swarm.settings.save', {
        enabled: cbEnabled.checked, auto_run: cbAuto.checked, notify: cbEnabled.checked,
        interval_sec: parseInt(ivInp.value, 10) || 120
      });
      if (r && r.ok) { st.settings = r; setStatus('主动研判设置已保存（巡检间隔 ' + r.interval_sec + ' 秒' + (r.auto_run ? '，自动研判开' : '') + '）', 'ok'); }
      else setStatus('保存设置失败：' + ((r && r.message) || '未知错误'), 'err');
    }
    cbEnabled.onchange = saveSettings;
    cbAuto.onchange = saveSettings;
    ivInp.onchange = saveSettings;

    /* ---------- 专家卡片 ---------- */
    function renderExperts() {
      clear(expertsWrap);
      var list = [];
      if (st.data && Array.isArray(st.data.experts)) list = st.data.experts;
      else if (st.status && Array.isArray(st.status.experts)) list = st.status.experts;
      if (!list.length) return;
      list.forEach(function (e) {
        var key = e.expert_key || e.key || '';
        var status = e.status || '';
        var card = el('div', 'sw-exp' + (st.openExperts[key] ? ' open' : '') + (' ' + (status.indexOf('failed') >= 0 ? 'failed' : (status === 'running' || status === 'queued' ? 'running' : ''))));
        var hd = el('div', 'sw-exp-head');
        hd.appendChild(el('span', '', e.expert_name || key));
        var sb = el('span', 'sw-badge ' + expertStatusCls(status), STATUS_LABEL[status] || status || '等待');
        hd.appendChild(sb);
        if (e.ai_used) hd.appendChild(makeTag('AI', 'ai'));
        else if (status === 'done-local') hd.appendChild(makeTag('本地', 'local'));
        card.appendChild(hd);
        var meta = el('div', 'sw-exp-meta');
        meta.appendChild(el('span', '', '耗时 ' + (e.elapsed_ms != null ? e.elapsed_ms + ' ms' : '-')));
        if (e.model) meta.appendChild(el('span', '', e.model));
        if (e.error) meta.appendChild(el('span', '', '错误：' + clip(e.error, 40)));
        card.appendChild(meta);
        var body = el('div', 'sw-exp-body');
        if (e.summary) {
          var sm = el('div', '', '规则摘要：' + e.summary); sm.style.fontSize = '10.5px'; body.appendChild(sm);
        }
        if (e.ai_summary) {
          var asm = el('div', '', 'AI 补充：' + e.ai_summary); asm.style.fontSize = '10.5px'; asm.style.color = '#4a53c0'; body.appendChild(asm);
        }
        if (e.ai_note) {
          var note = el('div', '', e.ai_note); note.style.fontSize = '10px'; note.style.color = '#8a6415'; body.appendChild(note);
        }
        if (e.input_summary && e.input_summary.counts) {
          var c = e.input_summary.counts;
          var cs = el('div', 'sw-muted', '输入快照：证据' + (c.evidence || 0) + ' 文书' + (c.documents || 0) + ' 事件' + (c.events || 0) +
            ' 标注' + (c.annotations || 0) + ' 监控' + (c.surveillance || 0) + ' 会议' + (c.meetings || 0));
          body.appendChild(cs);
        }
        if (Array.isArray(e.thinking) && e.thinking.length) {
          e.thinking.forEach(function (t) {
            body.appendChild(el('div', 'sw-think', (t.step ? ('[' + t.step + '] ') : '') + (t.detail || '')));
          });
        }
        if (Array.isArray(e.findings) && e.findings.length) {
          var fl = el('div', 'sw-muted', '产出：发现 ' + e.findings.length + ' / 缺口 ' + ((e.gaps || []).length) + ' / 行动 ' + ((e.next_actions || []).length) + ' / 假设 ' + ((e.hypotheses || []).length));
          body.appendChild(fl);
        }
        card.appendChild(body);
        var tog = el('button', 'sw-toggle', st.openExperts[key] ? '收起推理路径' : '展开推理路径/输入摘要');
        tog.onclick = function () {
          st.openExperts[key] = !st.openExperts[key];
          card.classList.toggle('open', !!st.openExperts[key]);
          tog.textContent = st.openExperts[key] ? '收起推理路径' : '展开推理路径/输入摘要';
        };
        card.appendChild(tog);
        expertsWrap.appendChild(card);
      });
    }

    /* ---------- 引用与发现卡片 ---------- */
    function refIndex() {
      return (st.data && st.data.ref_index && typeof st.data.ref_index === 'object') ? st.data.ref_index : {};
    }

    function findingCard(f, opts) {
      opts = opts || {};
      var idx = refIndex();
      var sev = sevKey(f.severity);
      var card = el('div', 'sw-card ' + sev + (f.status === 'rejected' ? ' rejected' : (f.status === 'confirmed' ? ' confirmed' : '')));
      var top = el('div', 'sw-card-top');
      top.appendChild(makeSev(f.severity));
      if (f.category) top.appendChild(makeTag(({ contradiction: '矛盾', evidence: '证据', timeline: '时间线', people: '人员', finance: '资金', scene: '现场', video: '监控', legal: '程序', gap: '缺口', hypothesis: '假设', other: '其他' }[f.category] || f.category)));
      if (f.source) top.appendChild(makeSourceTag(f.source));
      if (f.inferred) top.appendChild(makeTag('推断/待核实', 'inferred'));
      if (f.status && f.status !== 'active') top.appendChild(makeBadge(FIND_STATUS[f.status] || f.status, f.status === 'confirmed' ? 'ok' : 'err'));
      top.appendChild(el('div', 'sw-card-title', f.title || ''));
      card.appendChild(top);
      if (st.editFindingId === f.id) {
        var ed = el('div', 'sw-edit');
        var ti = el('input'); ti.value = f.edited_title || f.original_title || f.title || '';
        var de = el('textarea'); de.value = f.edited_detail || f.detail || '';
        ed.appendChild(ti); ed.appendChild(de);
        var row = el('div', 'sw-card-actions');
        var bs = el('button', 'sw-btn mini primary', '保存');
        var bc = el('button', 'sw-btn mini', '取消');
        bs.onclick = async function () {
          bs.disabled = true;
          var r = await callAction('case.swarm.update', { run_id: st.runId, target_type: 'finding', id: f.id, title: ti.value, detail: de.value });
          bs.disabled = false;
          if (r && r.ok) { st.editFindingId = ''; await reloadCurrent(); } else setStatus('保存失败：' + ((r && r.message) || '未知错误'), 'err');
        };
        bc.onclick = function () { st.editFindingId = ''; renderAll(); };
        row.appendChild(bs); row.appendChild(bc);
        ed.appendChild(row); card.appendChild(ed);
        return card;
      }
      if (f.detail) card.appendChild(el('div', 'sw-card-detail', f.detail));
      if (f.suggestion) card.appendChild(el('div', 'sw-card-sug', '建议：' + f.suggestion));
      if (f.user_note) card.appendChild(el('div', 'sw-note', '用户记录：' + f.user_note));
      var refBox = makeRefChips(opts.refsField === 'refs' ? (f.refs || f.evidence_refs) : f.evidence_refs, idx, opts.compact);
      if ((f.evidence_refs || []).length || (f.refs || []).length) card.appendChild(refBox);
      if (Array.isArray(f.invalid_refs) && f.invalid_refs.length) {
        card.appendChild(el('div', 'sw-muted', '无效引用已过滤：' + f.invalid_refs.join('、')));
      }
      var metaRow = el('div', 'sw-card-actions');
      metaRow.appendChild(el('span', 'sw-muted', '置信 ' + (Number(f.confidence || 0).toFixed(2)) + ' · 评分 ' + (Number(f.score || 0).toFixed(2)) + (f.experts && f.experts.length ? ' · ' + f.experts.join('/') : '')));
      if (!opts.readonly) {
        var bAdopt = el('button', 'sw-btn mini', f.status === 'confirmed' ? '已采纳' : '采纳');
        var bReject = el('button', 'sw-btn mini danger', f.status === 'rejected' ? '已驳回' : '驳回');
        var bNote = el('button', 'sw-btn mini', '备注');
        var bEdit = el('button', 'sw-btn mini', '编辑');
        bAdopt.disabled = f.status === 'confirmed';
        bReject.disabled = f.status === 'rejected';
        bAdopt.onclick = async function () { await feedback(f, 'adopt', ''); };
        bReject.onclick = async function () { await feedback(f, 'reject', ''); };
        bNote.onclick = async function () {
          var note = window.prompt('添加备注（将留痕并影响后续研判优先级）', '');
          if (note === null) return;
          await feedback(f, 'note', note);
        };
        bEdit.onclick = function () { st.editFindingId = f.id; renderAll(); };
        metaRow.appendChild(bAdopt); metaRow.appendChild(bReject); metaRow.appendChild(bNote); metaRow.appendChild(bEdit);
      }
      card.appendChild(metaRow);
      return card;
    }

    async function feedback(f, verdict, note) {
      setStatus('正在保存反馈…', '');
      var r = await callAction('case.swarm.feedback', { run_id: st.runId, target_type: 'finding', target_id: f.id, verdict: verdict, note: note || '', actor: 'ui' });
      if (r && r.ok) { await reloadCurrent(); setStatus('反馈已保存（' + (verdict === 'adopt' ? '采纳' : verdict === 'reject' ? '驳回' : '备注') + '）', 'ok'); }
      else setStatus('反馈失败：' + ((r && r.message) || '未知错误'), 'err');
    }

    /* ---------- 行动清单 ---------- */
    function actionRow(a) {
      var idx = refIndex();
      var row = el('div', 'sw-act' + (a.status === 'converted' ? ' converted' : ''));
      var cb = document.createElement('input'); cb.type = 'checkbox'; cb.checked = !!a.selected;
      cb.onchange = function () { st.dirtySel[a.id] = cb.checked ? 1 : 0; };
      row.appendChild(cb);
      var main = el('div', 'sw-act-main');
      if (st.editActionId === a.id) {
        var ta = el('textarea'); ta.value = a.action || ''; ta.style.width = '100%'; ta.style.minHeight = '46px'; ta.style.fontFamily = 'inherit'; ta.style.fontSize = '11px';
        var ri = el('input'); ri.value = a.reason || ''; ri.style.width = '100%'; ri.style.fontSize = '10.5px'; ri.style.marginTop = '3px';
        var prSel = el('select', 'sw-select'); prSel.style.height = '24px'; prSel.style.fontSize = '10px';
        [5, 4, 3, 2, 1].forEach(function (p) { var o = el('option', '', '优先级 ' + p); o.value = String(p); prSel.appendChild(o); });
        prSel.value = String(a.priority || 3);
        var er = el('div', 'sw-card-actions');
        var bs = el('button', 'sw-btn mini primary', '保存');
        var bc = el('button', 'sw-btn mini', '取消');
        bs.onclick = async function () {
          bs.disabled = true;
          var r = await callAction('case.swarm.update', { run_id: st.runId, target_type: 'action', id: a.id, action: ta.value, reason: ri.value, priority: parseInt(prSel.value, 10) || 3 });
          bs.disabled = false;
          if (r && r.ok) { st.editActionId = ''; await reloadCurrent(); } else setStatus('保存行动失败：' + ((r && r.message) || '未知错误'), 'err');
        };
        bc.onclick = function () { st.editActionId = ''; renderAll(); };
        box_append: {
          main.appendChild(ta); main.appendChild(ri);
          var prRow = el('div', 'sw-card-actions'); prRow.appendChild(prSel); prRow.appendChild(bs); prRow.appendChild(bc);
          main.appendChild(prRow);
        }
      } else {
        var t = el('div', 'sw-act-title', a.action || '');
        main.appendChild(t);
        if (a.reason) main.appendChild(el('div', 'sw-act-reason', '理由：' + a.reason));
        if (Array.isArray(a.verify_steps) && a.verify_steps.length) {
          var ul = el('ul'); a.verify_steps.forEach(function (s) { ul.appendChild(el('li', '', s)); });
          main.appendChild(ul);
        }
        if ((a.related_ids || []).length) main.appendChild(makeRefChips(a.related_ids, idx, true));
        if (a.user_note) main.appendChild(el('div', 'sw-note', '备注：' + a.user_note));
        var meta = el('div', 'sw-card-actions');
        meta.appendChild(el('span', 'sw-pri p' + (a.priority || 3), 'P' + (a.priority || 3)));
        var stTag = el('span', 'sw-tag', ACT_STATUS[a.status] || a.status || '待办');
        meta.appendChild(stTag);
        if (a.todo_id) meta.appendChild(makeBadge('已转待办', 'ok'));
        var bEdit = el('button', 'sw-btn mini', '编辑');
        var bTodo = el('button', 'sw-btn mini primary', a.todo_id ? '已在待办' : '转待办');
        bEdit.onclick = function () { st.editActionId = a.id; renderAll(); };
        bTodo.disabled = !!a.todo_id;
        bTodo.onclick = function () { applyActions([a.id], bTodo); };
        meta.appendChild(bEdit); meta.appendChild(bTodo);
        main.appendChild(meta);
      }
      row.appendChild(main);
      return row;
    }

    async function applyActions(ids, btn) {
      if (!ids || !ids.length) { setStatus('请先勾选要转为待办的行动项', 'err'); return; }
      if (btn) btn.disabled = true;
      setStatus('正在将 ' + ids.length + ' 项行动转为 agent_todos 待办…', '');
      var r = await callAction('case.swarm.apply_actions', { run_id: st.runId, ids: ids, actor: 'ui' });
      if (btn) btn.disabled = false;
      if (r && r.ok) {
        st.dirtySel = {};
        await reloadCurrent();
        setStatus('已转为待办 ' + (r.count || 0) + ' 项' + ((r.skipped && r.skipped.length) ? '（跳过 ' + r.skipped.length + ' 项）' : ''), 'ok');
      } else setStatus('转待办失败：' + ((r && r.message) || '未知错误'), 'err');
    }

    async function saveSelection() {
      var keys = Object.keys(st.dirtySel);
      if (!keys.length) { setStatus('勾选没有变化', ''); return; }
      setStatus('正在保存勾选状态…', '');
      var okN = 0, fail = 0;
      for (var i = 0; i < keys.length; i++) {
        var r = await callAction('case.swarm.update', { run_id: st.runId, target_type: 'action', id: keys[i], selected: !!st.dirtySel[keys[i]] });
        if (r && r.ok) okN++; else fail++;
      }
      st.dirtySel = {};
      await reloadCurrent();
      setStatus('勾选状态已保存（成功 ' + okN + (fail ? '，失败 ' + fail : '') + '）', fail ? 'err' : 'ok');
    }

    /* ---------- 可视化 ---------- */
    function escHtml(s) { return String(s == null ? '' : s).replace(/[&<>"']/g, function (c) { return ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[c]; }); }

    function buildRelationSvg(rv) {
      var nodes = (rv && Array.isArray(rv.nodes)) ? rv.nodes.slice(0, 26) : [];
      var edges = (rv && Array.isArray(rv.edges)) ? rv.edges.slice(0, 80) : [];
      if (!nodes.length) return null;
      var W = 620, H = 340, cx = W / 2, cy = H / 2, R = 130;
      var pos = {};
      nodes.forEach(function (n, i) {
        var ang = (Math.PI * 2 * i) / Math.max(1, nodes.length) - Math.PI / 2;
        var rr = n.kind === 'case' ? 0 : R;
        pos[n.id || n.label] = { x: cx + Math.cos(ang) * rr, y: cy + Math.sin(ang) * rr };
      });
      var esc = escHtml;
      var parts = ['<svg xmlns="http://www.w3.org/2000/svg" width="' + W + '" height="' + H + '" viewBox="0 0 ' + W + ' ' + H + '">'];
      edges.forEach(function (e) {
        var a = pos[e.src], b = pos[e.dst]; if (!a || !b) return;
        parts.push('<line x1="' + a.x.toFixed(1) + '" y1="' + a.y.toFixed(1) + '" x2="' + b.x.toFixed(1) + '" y2="' + b.y.toFixed(1) + '" stroke="rgba(124,92,255,.25)" stroke-width="1"/>');
      });
      var colors = { case: '#7c5cff', person: '#f59e0b', evidence: '#38bdf8', document: '#34d399', property: '#fb7185' };
      nodes.forEach(function (n) {
        var p = pos[n.id || n.label]; if (!p) return;
        var col = colors[n.kind] || '#94a3b8';
        parts.push('<circle cx="' + p.x.toFixed(1) + '" cy="' + p.y.toFixed(1) + '" r="' + (n.kind === 'case' ? 14 : 8) + '" fill="' + col + '" opacity="0.85"/>');
        parts.push('<text x="' + (p.x + 10).toFixed(1) + '" y="' + (p.y + 4).toFixed(1) + '" font-size="9" fill="#33405c">' + esc(clip(n.label || n.id, 14)) + '</text>');
      });
      parts.push('</svg>');
      var div = el('div', 'sw-viz');
      div.innerHTML = parts.join('');
      return div;
    }

    function buildTimelineViz(tv) {
      var events = Array.isArray(tv) ? tv : [];
      if (!events.length) return null;
      var wrap = el('div', 'sw-tl');
      events.slice(0, st.openSections.vizMore ? 200 : 30).forEach(function (e) {
        var row = el('div', 'sw-tl-item');
        row.appendChild(el('span', 'sw-tl-at', fmtTime(e.at)));
        row.appendChild(el('span', '', clip(e.label || e.kind || '', 120)));
        wrap.appendChild(row);
      });
      return wrap;
    }

    /* ---------- 结果渲染 ---------- */
    function renderResult() {
      clear(resultWrap);
      var d = st.data;
      if (!d || !d.run_id) {
        var empty = el('div', 'sw-section');
        empty.appendChild(el('div', 'sw-sec-title', '尚未选择研判结果'));
        empty.appendChild(el('div', 'sw-empty', '点击「发起蜂群研判」开始：系统将采集案件全景快照，8 位专家并行分析（本地规则 + 可选 DeepSeek），协调器汇聚矛盾、缺口、假设与突破口。无 API 时如实降级为本地规则。'));
        resultWrap.appendChild(empty);
        return;
      }
      var sm = d.summary || {};
      var counts = sm.counts || {};
      var idx = refIndex();

      /* 摘要 */
      var secSum = el('div', 'sw-section');
      var sh = el('div', 'sw-sec-head');
      sh.appendChild(el('div', 'sw-sec-title', '案件全景摘要'));
      if (sm.risk_level) sh.appendChild(makeBadge(sm.risk_level, /高/.test(sm.risk_level) ? 'err' : (/中/.test(sm.risk_level) ? 'warn' : 'ok')));
      sh.appendChild(makeBadge(d.ai_used ? 'AI 已参与' : 'AI未参与（本地规则）', d.ai_used ? 'ai' : 'local'));
      sh.appendChild(makeBadge(MODE_LABEL[d.mode] || d.mode || '', 'local'));
      if (sm.focus) sh.appendChild(makeTag('聚焦：' + clip(sm.focus, 30), 'both'));
      secSum.appendChild(sh);
      secSum.appendChild(el('div', 'sw-summary-text', sm.overview || d.ai_note || ''));
      if (sm.ai_note) secSum.appendChild(el('div', 'sw-muted', sm.ai_note));
      var chips = el('div', 'sw-chips');
      [['发现', counts.findings], ['矛盾', counts.contradictions], ['缺口', counts.gaps], ['假设', counts.hypotheses], ['行动', counts.actions], ['突破口', counts.breakthroughs], ['严重', counts.critical], ['高', counts.high], ['无效引用过滤', counts.invalid_refs_filtered]].forEach(function (p) {
        if (p[1] != null) chips.appendChild(el('span', 'sw-chip', p[0] + ' ')).appendChild(el('b', '', p[1]));
      });
      secSum.appendChild(chips);
      if (Array.isArray(d.disclaimers) && d.disclaimers.length) {
        var dc = el('div', 'sw-muted', '声明：' + d.disclaimers.join('；'));
        secSum.appendChild(dc);
      }
      resultWrap.appendChild(secSum);

      /* 突破口 */
      var breaks = Array.isArray(d.breakthroughs) ? d.breakthroughs : [];
      var secBreak = el('div', 'sw-section');
      var bh = el('div', 'sw-sec-head');
      bh.appendChild(el('div', 'sw-sec-title', '突破口排序'));
      bh.appendChild(el('div', 'sw-sec-count', breaks.length + ' 个 · 按置信度×严重度×可验证性排序'));
      secBreak.appendChild(bh);
      if (!breaks.length) secBreak.appendChild(el('div', 'sw-empty', '暂无突破口（可补充证据后重跑）'));
      breaks.forEach(function (b) {
        var card = el('div', 'sw-card ' + sevKey(b.severity));
        var top = el('div', 'sw-card-top');
        top.appendChild(el('span', 'sw-hyp-rank', '#' + (b.rank || '')));
        top.appendChild(makeSev(b.severity));
        top.appendChild(el('div', 'sw-card-title', b.title || ''));
        card.appendChild(top);
        if (b.basis) card.appendChild(el('div', 'sw-card-detail', b.basis));
        if ((b.refs || []).length) card.appendChild(makeRefChips(b.refs, idx, true));
        if (Array.isArray(b.verify_steps) && b.verify_steps.length) {
          var ul = el('ul'); b.verify_steps.forEach(function (s) { ul.appendChild(el('li', '', s)); });
          card.appendChild(ul);
        }
        if (b.action) card.appendChild(el('div', 'sw-card-sug', '建议行动：' + b.action));
        secBreak.appendChild(card);
      });
      resultWrap.appendChild(secBreak);

      /* 关键发现 */
      var findings = Array.isArray(d.findings) ? d.findings : [];
      var secF = el('div', 'sw-section');
      var fh = el('div', 'sw-sec-head');
      fh.appendChild(el('div', 'sw-sec-title', '关键发现'));
      fh.appendChild(el('div', 'sw-sec-count', findings.length + ' 条'));
      if (findings.length > 8) {
        var bFMore = el('button', 'sw-btn mini', st.expandedFindings ? '收起' : '展开全部');
        bFMore.onclick = function () { st.expandedFindings = !st.expandedFindings; renderAll(); };
        fh.appendChild(bFMore);
      }
      secF.appendChild(fh);
      if (!findings.length) secF.appendChild(el('div', 'sw-empty', '未发现明确问题；可能材料较少或需补充证据后复跑。'));
      findings.slice(0, st.expandedFindings ? findings.length : 8).forEach(function (f) { secF.appendChild(findingCard(f, {})); });
      resultWrap.appendChild(secF);

      /* 假设排行榜 */
      var hyps = Array.isArray(d.hypotheses) ? d.hypotheses : [];
      var secH = el('div', 'sw-section');
      var hh = el('div', 'sw-sec-head');
      hh.appendChild(el('div', 'sw-sec-title', '假设排行榜'));
      hh.appendChild(el('div', 'sw-sec-count', hyps.length + ' 个 · 支持/反驳证据与验证方法'));
      secH.appendChild(hh);
      if (!hyps.length) secH.appendChild(el('div', 'sw-empty', '暂无假设（可重跑或检查假设引擎数据）'));
      hyps.slice(0, 12).forEach(function (h, i) {
        var card = el('div', 'sw-card');
        var top = el('div', 'sw-hyp-top');
        top.appendChild(el('span', 'sw-hyp-rank', '#' + (h.rank || i + 1)));
        top.appendChild(el('span', 'sw-hyp-text', h.text || ''));
        if (h.kind) top.appendChild(makeTag(h.kind));
        if (h.score != null) {
          var bar = el('div', 'sw-scorebar'); var fill = el('i'); fill.style.width = Math.max(0, Math.min(100, Number(h.score) * 100)) + '%'; bar.appendChild(fill); bar.style.maxWidth = '110px';
          top.appendChild(bar);
          top.appendChild(el('span', 'sw-muted', '评分 ' + Number(h.score).toFixed(2)));
        }
        card.appendChild(top);
        var meta = el('div', 'sw-card-actions');
        meta.appendChild(el('span', 'sw-muted', '支持度 ' + Number(h.support_score || 0).toFixed(2) + ' · 反驳度 ' + Number(h.refute_score || 0).toFixed(2) + (h.experts && h.experts.length ? ' · ' + h.experts.join('/') : '')));
        card.appendChild(meta);
        if ((h.support_refs || []).length) {
          var sr = el('div', 'sw-refs'); sr.appendChild(el('span', 'sw-muted', '支持证据：')); sr.appendChild(makeRefChips(h.support_refs, idx, true));
          card.appendChild(sr);
        }
        if ((h.refute_refs || []).length) {
          var rr = el('div', 'sw-refs'); rr.appendChild(el('span', 'sw-muted', '反驳证据：')); rr.appendChild(makeRefChips(h.refute_refs, idx, true));
          card.appendChild(rr);
        }
        if (Array.isArray(h.verify) && h.verify.length) {
          var vu = el('ul'); h.verify.forEach(function (v) { vu.appendChild(el('li', '', v)); });
          card.appendChild(vu);
        }
        secH.appendChild(card);
      });
      resultWrap.appendChild(secH);

      /* 矛盾与缺口 */
      var conts = Array.isArray(d.contradictions) ? d.contradictions : [];
      var gaps = Array.isArray(d.gaps) ? d.gaps : [];
      var secCG = el('div', 'sw-section');
      var ch = el('div', 'sw-sec-head');
      ch.appendChild(el('div', 'sw-sec-title', '矛盾与缺口'));
      ch.appendChild(el('div', 'sw-sec-count', '矛盾 ' + conts.length + ' · 缺口 ' + gaps.length));
      secCG.appendChild(ch);
      var col2 = el('div', 'sw-col2');
      var cbox = el('div'); cbox.style.display = 'flex'; cbox.style.flexDirection = 'column'; cbox.style.gap = '6px';
      cbox.appendChild(el('div', 'sw-muted', '矛盾清单（需优先核实）'));
      if (!conts.length) cbox.appendChild(el('div', 'sw-empty', '未检出明确事实矛盾'));
      conts.forEach(function (f) { cbox.appendChild(findingCard(f, { compact: true })); });
      var gbox = el('div'); gbox.style.display = 'flex'; gbox.style.flexDirection = 'column'; gbox.style.gap = '6px';
      gbox.appendChild(el('div', 'sw-muted', '证据/程序缺口'));
      if (!gaps.length) gbox.appendChild(el('div', 'sw-empty', '未检出明显缺口'));
      gaps.slice(0, st.expandedGaps ? gaps.length : 6).forEach(function (g) { gbox.appendChild(findingCard(g, { compact: true, refsField: 'refs' })); });
      if (gaps.length > 6 && !st.expandedGaps) {
        var bMoreG = el('button', 'sw-btn mini', '展开其余 ' + (gaps.length - 6) + ' 项缺口');
        bMoreG.onclick = function () { st.expandedGaps = true; renderAll(); };
        gbox.appendChild(bMoreG);
      }
      col2.appendChild(cbox); col2.appendChild(gbox);
      secCG.appendChild(col2);
      resultWrap.appendChild(secCG);

      /* 下一步行动清单 */
      var acts = Array.isArray(d.next_actions) ? d.next_actions : [];
      var secA = el('div', 'sw-section');
      var ah = el('div', 'sw-sec-head');
      ah.appendChild(el('div', 'sw-sec-title', '下一步行动清单'));
      ah.appendChild(el('div', 'sw-sec-count', acts.length + ' 项 · 可勾选/编辑/转待办'));
      var tools = el('div', 'sw-sec-tools');
      var bSaveSel = el('button', 'sw-btn mini', '保存勾选');
      var bApply = el('button', 'sw-btn mini primary', '勾选项转待办');
      var bMoreA = el('button', 'sw-btn mini', st.expandedActions ? '收起' : '展开全部');
      bSaveSel.onclick = saveSelection;
      bApply.onclick = function () {
        var sel = acts.filter(function (a) { return (st.dirtySel.hasOwnProperty(a.id) ? st.dirtySel[a.id] : !!a.selected) && !a.todo_id && a.status !== 'converted' && a.status !== 'skipped'; }).map(function (a) { return a.id; });
        if (!sel.length) { setStatus('没有可转待办的已勾选行动（可能已转为待办）', ''); return; }
        applyActions(sel, bApply);
      };
      bMoreA.onclick = function () { st.expandedActions = !st.expandedActions; renderAll(); };
      tools.appendChild(bSaveSel); tools.appendChild(bApply); tools.appendChild(bMoreA);
      ah.appendChild(tools);
      secA.appendChild(ah);
      if (!acts.length) secA.appendChild(el('div', 'sw-empty', '暂无行动建议'));
      acts.slice(0, st.expandedActions ? acts.length : 6).forEach(function (a) { secA.appendChild(actionRow(a)); });
      resultWrap.appendChild(secA);

      /* 待核实问题 */
      var qs = Array.isArray(d.questions) ? d.questions : [];
      if (qs.length) {
        var secQ = el('div', 'sw-section');
        secQ.appendChild(el('div', 'sw-sec-title', '待核实问题清单'));
        var ulq = el('ul'); qs.slice(0, 20).forEach(function (q) { ulq.appendChild(el('li', '', String(q))); });
        secQ.appendChild(ulq);
        resultWrap.appendChild(secQ);
      }

      /* 推理路径（阶段日志 + 专家） */
      var secP = el('div', 'sw-section');
      var ph = el('div', 'sw-sec-head');
      ph.appendChild(el('div', 'sw-sec-title', '推理路径 / 阶段日志'));
      ph.appendChild(el('div', 'sw-sec-count', '可追溯每一步输入摘要、思考步骤与引用来源'));
      var bP = el('button', 'sw-btn mini', st.openSections.path ? '收起' : '展开');
      bP.onclick = function () { st.openSections.path = !st.openSections.path; renderAll(); };
      ph.appendChild(bP);
      secP.appendChild(ph);
      if (st.openSections.path) {
        var pl = Array.isArray(d.path_log) ? d.path_log : [];
        pl.forEach(function (s) {
          var stg = el('div', 'sw-stage');
          stg.appendChild(el('div', 'sw-stage-title', (s.title || s.stage || '') + ' · ' + (s.status || '')));
          if (s.detail) stg.appendChild(el('div', 'sw-stage-detail', s.detail));
          if (Array.isArray(s.experts)) {
            s.experts.forEach(function (e) {
              stg.appendChild(el('div', 'sw-stage-detail', '· ' + (e.expert_name || e.expert_key) + '：' + (STATUS_LABEL[e.status] || e.status) + (e.ai_used ? '（AI，' + (e.model || '') + '，' + (e.elapsed_ms || 0) + 'ms）' : '（本地规则，' + (e.elapsed_ms || 0) + 'ms）')));
            });
          }
          secP.appendChild(stg);
        });
        secP.appendChild(el('div', 'sw-muted', '提示：上方专家蜂群卡片可分别展开查看每位专家的输入快照摘要、思考步骤与引用来源。'));
        var tv = d.timeline_viz || [];
        if (tv.length) {
          secP.appendChild(el('div', 'sw-stage-title', '时间线推演（' + tv.length + ' 个节点）'));
          var tlBox = buildTimelineViz(tv);
          if (tlBox) {
            secP.appendChild(tlBox);
            if (tv.length > 30) {
              var bTv = el('button', 'sw-btn mini', st.openSections.vizMore ? '收起时间线' : '展开全部时间线');
              bTv.onclick = function () { st.openSections.vizMore = !st.openSections.vizMore; renderAll(); };
              secP.appendChild(bTv);
            }
          }
        }
        var rv = d.relation_viz || {};
        if (rv.nodes && rv.nodes.length) {
          secP.appendChild(el('div', 'sw-stage-title', '关系推演可视化（案件/人员/证据/文书/财物 + 知识图谱关系）'));
          var svg = buildRelationSvg(rv);
          if (svg) secP.appendChild(svg);
        }
      }
      resultWrap.appendChild(secP);
    }

    function renderHistory() {
      clear(historyWrap);
      var hh = el('div', 'sw-sec-head');
      hh.appendChild(el('div', 'sw-sec-title', '历史研判记录'));
      hh.appendChild(el('div', 'sw-sec-count', st.runs.length + ' 条 · 可查看/对比/重跑/删除'));
      var bRefresh = el('button', 'sw-btn mini', '刷新历史');
      bRefresh.onclick = function () { loadHistory().catch(function () {}); };
      hh.appendChild(bRefresh);
      historyWrap.appendChild(hh);
      if (st.compare) {
        var cmp = el('div', 'sw-cmp');
        cmp.appendChild(el('div', '', st.compare.text));
        var bClose = el('button', 'sw-btn mini', '关闭对比');
        bClose.onclick = function () { st.compare = null; renderHistory(); };
        cmp.appendChild(bClose);
        historyWrap.appendChild(cmp);
      }
      if (!st.runs.length) {
        historyWrap.appendChild(el('div', 'sw-empty', '暂无历史研判记录。每次研判的快照、专家原始输出、用户编辑与反馈均会持久化，重启后仍可继续查看。'));
        return;
      }
      st.runs.forEach(function (r) {
        var row = el('div', 'sw-hist');
        var top = el('div', 'sw-hist-top');
        top.appendChild(el('span', 'sw-hist-time', fmtTime(r.created_at)));
        top.appendChild(makeBadge(MODE_LABEL[r.mode] || r.mode || '', 'local'));
        top.appendChild(makeBadge(STATUS_LABEL[r.status] || r.status, r.status === 'done' ? 'ok' : (r.status === 'failed' ? 'err' : 'warn')));
        if (r.ai_used) top.appendChild(makeTag('AI', 'ai'));
        if (r.id === st.runId) top.appendChild(makeBadge('当前查看', 'ai'));
        if (r.focus) top.appendChild(makeTag('聚焦：' + clip(r.focus, 24), 'both'));
        var tools = el('div', 'sw-hist-tools');
        var bView = el('button', 'sw-btn mini', '查看');
        var bRerun = el('button', 'sw-btn mini', '重跑');
        var bCmp = el('button', 'sw-btn mini', '对比当前');
        var bDel = el('button', 'sw-btn mini danger', '删除');
        bView.onclick = function () { loadRun(r.id).catch(function () {}); };
        bRerun.onclick = function () { startAnalyze({ mode: r.mode || 'standard', focus: r.focus || '', trigger: 'rerun' }); };
        bCmp.disabled = !st.data || r.id === st.runId;
        bCmp.onclick = function () { compareRun(r.id); };
        bDel.onclick = function () { deleteRun(r.id); };
        tools.appendChild(bView); tools.appendChild(bRerun); tools.appendChild(bCmp); tools.appendChild(bDel);
        top.appendChild(tools);
        row.appendChild(top);
        var cnt = r.counts || {};
        var line = '发现 ' + (cnt.findings || 0) + ' · 矛盾 ' + (cnt.contradictions || 0) + ' · 缺口 ' + (cnt.gaps || 0) +
          ' · 假设 ' + (cnt.hypotheses || 0) + ' · 行动 ' + (cnt.actions || 0) +
          (r.elapsed_ms ? ' · ' + r.elapsed_ms + 'ms' : '') + (r.created_by ? ' · ' + r.created_by : '') + ' · ' + r.id;
        row.appendChild(el('div', 'sw-muted', line));
        if (r.headline || r.overview) row.appendChild(el('div', 'sw-hist-msg', clip(r.headline || r.overview, 120)));
        historyWrap.appendChild(row);
      });
    }

    async function compareRun(otherId) {
      if (!st.data || !st.data.run_id) return;
      setStatus('正在加载对比记录…', '');
      var g = await callAction('case.swarm.get', { run_id: otherId }, 60);
      if (!g || !g.ok) { setStatus('对比加载失败：' + ((g && g.message) || '未知错误'), 'err'); return; }
      function titles(d) { return (d.findings || []).map(function (f) { return (f.title || '').replace(/\s+/g, ''); }); }
      var a = titles(st.data), b = titles(g);
      var onlyA = a.filter(function (x) { return b.indexOf(x) < 0; });
      var onlyB = b.filter(function (x) { return a.indexOf(x) < 0; });
      var ca = (st.data.summary && st.data.summary.counts) || {};
      var cb = (g.summary && g.summary.counts) || {};
      var lines = [];
      lines.push('对比：当前 ' + st.runId + '  ↔  历史 ' + otherId);
      lines.push('计数差异（当前/历史）：发现 ' + (ca.findings || 0) + '/' + (cb.findings || 0) + '，矛盾 ' + (ca.contradictions || 0) + '/' + (cb.contradictions || 0) +
        '，缺口 ' + (ca.gaps || 0) + '/' + (cb.gaps || 0) + '，假设 ' + (ca.hypotheses || 0) + '/' + (cb.hypotheses || 0) + '，行动 ' + (ca.actions || 0) + '/' + (cb.actions || 0));
      lines.push('仅在当前（' + onlyA.length + '）：' + (onlyA.slice(0, 6).join('；') || '无'));
      lines.push('仅在历史（' + onlyB.length + '）：' + (onlyB.slice(0, 6).join('；') || '无'));
      st.compare = { text: lines.join('\n') };
      renderHistory();
      setStatus('对比完成', 'ok');
    }

    async function deleteRun(id) {
      if (!window.confirm('确认删除该条研判记录（含专家输出、发现、行动与反馈）？已转为待办的 agent_todos 不会被删除。')) return;
      setStatus('正在删除研判记录…', '');
      var r = await callAction('case.swarm.delete', { run_id: id });
      if (r && r.ok) {
        if (st.runId === id) { st.runId = ''; st.data = null; }
        await loadHistory();
        renderAll();
        setStatus('已删除研判记录 ' + id, 'ok');
      } else setStatus('删除失败：' + ((r && r.message) || '未知错误'), 'err');
    }

    /* ---------- 数据加载与轮询 ---------- */
    function renderAll() {
      if (st.disposed) return;
      renderExperts();
      renderResult();
      renderHistory();
    }

    async function loadRun(runId) {
      var g = await callAction('case.swarm.get', { run_id: runId }, 60);
      if (st.disposed) return;
      if (!g || !g.ok) { setStatus('加载研判结果失败：' + ((g && g.message) || '未知错误'), 'err'); return; }
      st.runId = g.run_id || runId;
      st.data = g;
      st.status = null;
      st.compare = null;
      setProgress(false, 0);
      setBusy(false);
      var hm = g.summary && g.summary.headline ? (' · 首要发现：' + clip(g.summary.headline, 40)) : '';
      setStatus('已加载研判 ' + st.runId + '（' + (STATUS_LABEL[g.status] || g.status) + '，' + (MODE_LABEL[g.mode] || g.mode) + '）' + (g.ai_used ? ' · AI 参与' : ' · AI未参与/本地规则') + hm, g.status === 'failed' ? 'err' : 'ok');
      renderAll();
    }

    async function reloadCurrent() {
      if (st.runId) { await loadRun(st.runId); await loadHistory(); }
    }

    async function loadHistory() {
      var r = await callAction('case.swarm.list', { case_id: caseId, limit: 30 });
      if (st.disposed) return;
      if (r && r.ok) { st.runs = r.runs || []; renderHistory(); }
      else if (r) setStatus('读取历史失败：' + (r.message || '未知错误'), 'err');
    }

    function stopPoll() { clearPoll(); st.pollSeq++; }

    async function pollOnce(runId, seq) {
      if (st.disposed || seq !== st.pollSeq) return;
      var s = await callAction('case.swarm.status', { run_id: runId });
      if (st.disposed || seq !== st.pollSeq) return;
      if (!s || s.ok === false) {
        if (s && s.message && /不存在/.test(s.message)) { setStatus('研判任务不存在', 'err'); setBusy(false); setProgress(false); return; }
        st.pollTimer = setTimeout(function () { pollOnce(runId, seq); }, 1500);
        return;
      }
      st.status = s;
      var stt = s.status || '';
      var pct = Number(s.progress || 0);
      setStatus('研判 ' + runId + '：' + (STATUS_LABEL[stt] || stt) + ' · 阶段 ' + (s.stage || '-') + ' · ' + pct + '%' + (s.error ? ' · ' + s.error : ''), stt === 'failed' ? 'err' : (stt === 'done' ? 'ok' : ''));
      setProgress(true, pct);
      renderExperts();
      if (stt === 'done') {
        await loadRun(runId);
        await loadHistory();
        setStatus('研判完成：' + runId + '（' + (s.elapsed_ms || 0) + ' ms）' +
          (st.data && st.data.summary && st.data.summary.ai_note ? ' · ' + st.data.summary.ai_note : ''), 'ok');
        setBusy(false); setProgress(false);
        return;
      }
      if (stt === 'failed') {
        setStatus('研判失败：' + (s.error || '未知错误'), 'err');
        setBusy(false); setProgress(false);
        await loadRun(runId);
        await loadHistory();
        return;
      }
      if (stt === 'cancelled') {
        setStatus('研判已取消', 'err');
        setBusy(false); setProgress(false);
        await loadHistory();
        return;
      }
      st.pollTimer = setTimeout(function () { pollOnce(runId, seq); }, 1000);
    }

    async function startAnalyze(opts) {
      if (st.busy) return;
      var mode = opts.mode || modeSel.value || 'standard';
      var focus = (opts.focus !== undefined) ? opts.focus : (focusInp.value || '').trim();
      var trigger = opts.trigger || 'manual';
      stopPoll();
      setBusy(true);
      setStatus('正在创建蜂群研判任务（模式：' + (MODE_LABEL[mode] || mode) + (focus ? '，聚焦：' + clip(focus, 30) : '') + '）…', '');
      setProgress(true, 3);
      var r = await callAction('case.swarm.analyze', { case_id: caseId, mode: mode, focus: focus, trigger: trigger });
      if (st.disposed) return;
      if (!r || !r.ok) {
        setBusy(false); setProgress(false);
        setStatus('发起失败：' + ((r && r.message) || '未知错误'), 'err');
        return;
      }
      st.runId = r.run_id;
      st.data = null;
      st.status = { status: 'queued', progress: 3, experts: [] };
      st.openExperts = {};
      st.dirtySel = {};
      st.compare = null;
      setStatus('蜂群研判任务已创建：' + st.runId + '（后台并行执行，轮询进度中…）', '');
      setProgress(true, 5);
      renderResult(); renderExperts();
      var seq = ++st.pollSeq;
      st.pollTimer = setTimeout(function () { pollOnce(st.runId, seq); }, 500);
    }

    btnRun.onclick = function () { startAnalyze({}); };
    btnRefresh.onclick = async function () {
      setStatus('正在刷新…', '');
      await loadSettings();
      await loadHistory();
      if (st.runId) await loadRun(st.runId);
      else setStatus('已刷新', 'ok');
    };
    btnCancel.onclick = async function () {
      if (!st.runId) return;
      btnCancel.disabled = true;
      var r = await callAction('case.swarm.cancel', { run_id: st.runId });
      btnCancel.disabled = false;
      if (r && r.ok) setStatus('已请求取消任务 ' + st.runId, '');
      else setStatus('取消失败：' + ((r && r.message) || '未知错误'), 'err');
    };

    /* 初始化：加载设置/历史/最近一次结果（持久化恢复） */
    (async function init() {
      await loadSettings();
      await loadHistory();
      if (st.disposed) return;
      if (st.runs.length) {
        var latest = st.runs[0];
        if (latest.status === 'running' || latest.status === 'queued') {
          st.runId = latest.id;
          setBusy(true);
          var seq = ++st.pollSeq;
          st.pollTimer = setTimeout(function () { pollOnce(latest.id, seq); }, 400);
        } else {
          await loadRun(latest.id);
        }
      } else {
        renderAll();
        setStatus('就绪：点击「发起蜂群研判」开始全路径分析', '');
      }
    })().catch(function (e) {
      if (!st.disposed) setStatus('初始化失败：' + (e && e.message ? e.message : String(e)), 'err');
    });

    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () {
        st.disposed = true;
        stopPoll();
      });
    }
  }

  window.XzSwarm = {
    attachPanel: attachPanel,
    state: function () { return { stylesInjected: stylesInjected }; },
    runSelfTest: function () { return { ok: typeof bridge !== 'undefined', stylesInjected: stylesInjected }; }
  };
})();
