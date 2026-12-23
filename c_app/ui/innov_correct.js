/* innov_correct.js - 犀照创新功能③：AI 智能补正闭环（发现 → 补正 → 复审）
 *
 * 以原生 JS 注入到卷宗六维审查面板（workspace.js 的 xappendCaseReviewPanel 末尾调用
 * window.XzInnovCorrect.attachPanel(wrap, caseId)）。
 *
 * 后端动作：
 *   case.review.correct.plan    {case_id}              生成补正方案（文书草稿/待办/证据补采/期限提醒）
 *   case.review.correct.list    {case_id?, limit?}     历史补正记录
 *   case.review.correct.confirm {id, actions?, actor?} 人工确认后写库
 *   case.review.correct.verify  {id}                   自动复审并对比前后风险
 *
 * 无外部依赖；不修改页面其他模块；所有 DOM 操作均容错。
 */
(function () {
  'use strict';

  if (window.XzInnovCorrect && window.XzInnovCorrect.attachPanel) return;

  var STYLE_ID = 'innoCorrectStyle';
  var KIND_LABEL = {
    document_draft: '文书草稿',
    todo: '待办',
    evidence_check: '证据补采',
    deadline_todo: '期限提醒',
    checklist_item: '待办'
  };
  var SEV_LABEL = { critical: '严重', warning: '警告', info: '提示' };
  var STATUS_LABEL = { proposed: '待确认', confirmed: '已写库', verified: '已复审' };

  var stateObj = {
    stylesInjected: false,
    panels: 0,
    lastCaseId: '',
    lastPlanId: '',
    lastStatus: ''
  };

  var CSS_TEXT = [
    '.inno-corr-root{margin-top:12px;border:1px solid rgba(124,92,255,.3);border-radius:12px;background:linear-gradient(180deg,rgba(255,255,255,.97),rgba(247,249,253,.95));padding:10px 12px;display:flex;flex-direction:column;gap:8px;color:#1b2436;font-size:11.5px;line-height:1.55;box-sizing:border-box}',
    '.inno-corr-root *{box-sizing:border-box}',
    '.inno-corr-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
    '.inno-corr-title{font-size:12.5px;font-weight:700;color:#1b2436;letter-spacing:.2px}',
    '.inno-corr-btns{margin-left:auto;display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
    '.inno-corr-btns .act{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;transition:.15s;white-space:nowrap}',
    '.inno-corr-btns .act:hover{border-color:rgba(124,92,255,.5);color:#4a53c0;background:rgba(124,92,255,.05)}',
    '.inno-corr-btns .act:disabled{opacity:.55;cursor:not-allowed}',
    '.inno-corr-btns .act.inno-primary{background:linear-gradient(120deg,#7c5cff,#38bdf8);border-color:transparent;color:#fff;font-weight:700}',
    '.inno-corr-btns .act.inno-primary:hover{filter:brightness(1.05);color:#fff}',
    '.inno-corr-status{font-size:11px;color:#4a5670;white-space:pre-wrap;word-break:break-all}',
    '.inno-corr-status.err{color:#a32857}',
    '.inno-corr-status.ok{color:#1e7d4f}',
    '.inno-corr-empty{font-size:10.5px;color:#8b96ab;padding:2px 0}',
    '.inno-corr-hist{display:flex;flex-direction:column;gap:4px}',
    '.inno-corr-subhead{font-size:10.5px;color:#7a879f;font-weight:600;letter-spacing:.3px}',
    '.inno-hist{border:1px solid rgba(23,38,74,.09);border-radius:9px;background:#fff;overflow:hidden}',
    '.inno-hist-head{width:100%;display:flex;align-items:center;gap:7px;flex-wrap:wrap;padding:6px 9px;background:transparent;border:0;font-family:inherit;font-size:10.5px;color:#33405c;text-align:left;cursor:pointer}',
    '.inno-hist-head:hover{background:rgba(124,92,255,.04)}',
    '.inno-hist-caret{font-size:8px;color:#7a879f;transition:transform .15s}',
    '.inno-hist.open .inno-hist-caret{transform:rotate(90deg)}',
    '.inno-hist-time{color:#7a879f;font-variant-numeric:tabular-nums;white-space:nowrap}',
    '.inno-hist-meta{color:#5c6880;font-size:10.5px}',
    '.inno-hist-body{display:none;flex-direction:column;gap:6px;padding:7px 9px;border-top:1px dashed rgba(23,38,74,.1);background:rgba(247,249,253,.75)}',
    '.inno-hist.open .inno-hist-body{display:flex}',
    '.inno-pill{font-size:9.5px;font-weight:700;padding:1px 6px;border-radius:6px;border:1px solid transparent;white-space:nowrap}',
    '.inno-pill-proposed{background:rgba(124,92,255,.1);border-color:rgba(124,92,255,.28);color:#4a53c0}',
    '.inno-pill-confirmed{background:rgba(255,196,102,.18);border-color:rgba(255,196,102,.42);color:#8a6415}',
    '.inno-pill-verified{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.38);color:#1e7d4f}',
    '.inno-tag{font-size:9.5px;padding:1px 6px;border-radius:6px;background:rgba(23,38,74,.06);color:#5c6880;border:1px solid rgba(23,38,74,.08);white-space:nowrap}',
    '.inno-tag.ai{background:rgba(124,92,255,.12);border-color:rgba(124,92,255,.3);color:#4a53c0}',
    '.inno-tag.tpl{background:rgba(255,196,102,.16);border-color:rgba(255,196,102,.4);color:#8a6415}',
    '.inno-plan-info{display:flex;flex-direction:column;gap:5px;border:1px solid rgba(124,92,255,.18);background:rgba(124,92,255,.04);border-radius:10px;padding:8px 10px}',
    '.inno-plan-line{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
    '.inno-score-big{font-size:20px;font-weight:700;line-height:1;font-variant-numeric:tabular-nums;color:#1b2436}',
    '.inno-plan-summary{font-size:11px;color:#38445e;line-height:1.6;white-space:pre-wrap;word-break:break-all}',
    '.inno-cards{display:flex;flex-direction:column;gap:7px}',
    '.inno-card{border:1px solid rgba(23,38,74,.09);border-left:3px solid #94a3b8;border-radius:9px;background:#fff;padding:8px 9px;display:flex;flex-direction:column;gap:5px}',
    '.inno-card.critical{border-left-color:#ff5da2;background:rgba(255,93,162,.035)}',
    '.inno-card.warning{border-left-color:#f5b64b;background:rgba(255,196,102,.05)}',
    '.inno-card.info{border-left-color:#38bdf8}',
    '.inno-card-top{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
    '.inno-cb{width:14px;height:14px;accent-color:#7c5cff;cursor:pointer;margin:0;flex:none}',
    '.inno-kind{font-size:9.5px;font-weight:700;padding:1px 6px;border-radius:5px;border:1px solid rgba(23,38,74,.1);background:rgba(23,38,74,.05);color:#33405c;white-space:nowrap}',
    '.inno-kind-document_draft{background:rgba(74,222,128,.12);border-color:rgba(74,222,128,.35);color:#1e7d4f}',
    '.inno-kind-evidence_check{background:rgba(56,189,248,.1);border-color:rgba(56,189,248,.3);color:#0369a1}',
    '.inno-kind-deadline_todo{background:rgba(255,196,102,.16);border-color:rgba(255,196,102,.4);color:#8a6415}',
    '.inno-kind-todo{background:rgba(124,92,255,.08);border-color:rgba(124,92,255,.22);color:#4a53c0}',
    '.inno-sev{font-size:9.5px;font-weight:700;padding:1px 6px;border-radius:5px;white-space:nowrap}',
    '.inno-sev-critical{background:rgba(255,93,162,.14);color:#a32857}',
    '.inno-sev-warning{background:rgba(255,196,102,.2);color:#8a6415}',
    '.inno-sev-info{background:rgba(56,189,248,.14);color:#0369a1}',
    '.inno-dtype{font-size:9.5px;color:#5c6880;background:rgba(23,38,74,.04);border-radius:5px;padding:1px 5px}',
    '.inno-rule{font-size:9.5px;color:#8b96ab;font-family:Consolas,monospace;word-break:break-all}',
    '.inno-card-top .inno-rule{margin-left:auto}',
    '.inno-title-input{width:100%;height:28px;border:1px solid rgba(23,38,74,.12);border-radius:7px;background:#fff;color:#1b2436;font-family:inherit;font-size:11.5px;font-weight:600;padding:0 8px;outline:none}',
    '.inno-content-input{width:100%;min-height:56px;border:1px solid rgba(23,38,74,.12);border-radius:7px;background:#fff;color:#33405c;font-family:inherit;font-size:11px;line-height:1.6;padding:6px 8px;resize:vertical;outline:none;white-space:pre-wrap}',
    '.inno-title-input:focus,.inno-content-input:focus{border-color:rgba(124,92,255,.55);box-shadow:0 0 0 3px rgba(100,120,255,.1)}',
    '.inno-title-input:disabled,.inno-content-input:disabled,.inno-title-input[readonly],.inno-content-input[readonly]{background:#f5f7fc;color:#5c6880}',
    '.inno-orig{font-size:10px;color:#6b7890;background:rgba(247,249,253,.9);border:1px solid rgba(23,38,74,.06);border-radius:6px;padding:4px 6px;max-height:56px;overflow:auto;white-space:pre-wrap;word-break:break-all}',
    '.inno-confirm-row{display:flex;align-items:center;gap:8px;flex-wrap:wrap;margin-top:2px}',
    '.inno-confirm-row .act{height:30px;font-size:11.5px;padding:0 14px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit}',
    '.inno-confirm-row .act.inno-primary{background:linear-gradient(120deg,#7c5cff,#38bdf8);border-color:transparent;color:#fff;font-weight:700}',
    '.inno-confirm-row .act:disabled{opacity:.55;cursor:not-allowed}',
    '.inno-confirm-hint{font-size:10px;color:#7a879f}',
    '.inno-cmp{border:1px solid rgba(23,38,74,.1);border-radius:11px;background:#fff;padding:9px 10px;display:flex;flex-direction:column;gap:8px}',
    '.inno-cmp-title{font-size:11.5px;font-weight:700;color:#1b2436}',
    '.inno-cmp-score{display:flex;align-items:center;gap:10px;flex-wrap:wrap}',
    '.inno-cmp-score .arrow{color:#8b96ab;font-size:12px}',
    '.inno-delta{font-size:11px;font-weight:700;padding:2px 8px;border-radius:7px;white-space:nowrap}',
    '.inno-delta.pos{background:rgba(74,222,128,.14);color:#1e7d4f;border:1px solid rgba(74,222,128,.35)}',
    '.inno-delta.neg{background:rgba(255,93,162,.14);color:#a32857;border:1px solid rgba(255,93,162,.3)}',
    '.inno-delta.zero{background:rgba(23,38,74,.06);color:#5c6880;border:1px solid rgba(23,38,74,.1)}',
    '.inno-bars{display:flex;flex-direction:column;gap:4px}',
    '.inno-bar-row{display:flex;align-items:center;gap:7px;font-size:10px;color:#5c6880}',
    '.inno-bar-label{width:54px;flex:none}',
    '.inno-bar-track{flex:1;height:9px;border-radius:5px;background:rgba(23,38,74,.08);overflow:hidden}',
    '.inno-bar-fill{height:100%;border-radius:5px;width:0;transition:width .4s ease}',
    '.inno-bar-before{background:#94a3b8}',
    '.inno-bar-after.up{background:linear-gradient(90deg,#4ade80,#22c55e)}',
    '.inno-bar-after.down{background:linear-gradient(90deg,#ff8fbe,#ff5da2)}',
    '.inno-bar-after.flat{background:#7c5cff}',
    '.inno-bar-num{width:30px;text-align:right;font-variant-numeric:tabular-nums;color:#33405c}',
    '.inno-cmp-summary{font-size:11px;color:#38445e;line-height:1.6;white-space:pre-wrap;word-break:break-all}',
    '.inno-cmp-group{border:1px solid rgba(23,38,74,.08);border-radius:9px;padding:6px 8px;display:flex;flex-direction:column;gap:4px}',
    '.inno-cmp-group.resolved{border-color:rgba(74,222,128,.35);background:rgba(74,222,128,.05)}',
    '.inno-cmp-group.persisting{border-color:rgba(255,196,102,.42);background:rgba(255,196,102,.06)}',
    '.inno-cmp-group.new_issue{border-color:rgba(255,93,162,.32);background:rgba(255,93,162,.05)}',
    '.inno-cmp-group-head{display:flex;align-items:center;gap:6px;font-size:11px;font-weight:700;color:#1b2436}',
    '.inno-cmp-group.resolved .inno-cmp-group-head{color:#1e7d4f}',
    '.inno-cmp-group.persisting .inno-cmp-group-head{color:#8a6415}',
    '.inno-cmp-group.new_issue .inno-cmp-group-head{color:#a32857}',
    '.inno-cmp-item{display:flex;align-items:flex-start;gap:6px;flex-wrap:wrap;font-size:10.5px;color:#33405c;padding:2px 0}',
    '.inno-cmp-item .inno-item-title{font-weight:600;color:#1b2436;word-break:break-all}',
    '.inno-cmp-empty{font-size:10px;color:#9aa6ba}',
    '.inno-hist-actions{display:flex;flex-direction:column;gap:5px}',
    '.inno-hist-act{border:1px solid rgba(23,38,74,.07);border-radius:7px;background:#fff;padding:5px 7px;display:flex;flex-direction:column;gap:3px}',
    '.inno-hist-act-top{display:flex;align-items:center;gap:6px;flex-wrap:wrap;font-size:10.5px;color:#33405c}',
    '.inno-hist-act-title{font-weight:600;color:#1b2436;word-break:break-all}',
    '.inno-hist-act-content{font-size:10px;color:#5c6880;white-space:pre-wrap;word-break:break-all;max-height:110px;overflow:auto;line-height:1.55}'
  ].join('\n');

  /* ---------------- 通用小工具 ---------------- */

  function safeText(v) {
    return (v === null || v === undefined) ? '' : String(v);
  }

  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined && text !== null) e.textContent = String(text);
    return e;
  }

  function clipText(s, max) {
    s = safeText(s);
    if (s.length <= max) return s;
    return s.slice(0, Math.max(1, max - 1)) + '…';
  }

  function sevKey(s) {
    s = safeText(s).toLowerCase();
    return (s === 'critical' || s === 'warning' || s === 'info') ? s : 'info';
  }

  function kindKey(k) {
    k = safeText(k);
    return KIND_LABEL[k] ? k : 'todo';
  }

  function kindLabel(k) {
    return KIND_LABEL[k] || KIND_LABEL.todo;
  }

  function fmtTime(s) {
    var t = safeText(s).replace('T', ' ').trim();
    if (!t) return '—';
    return t.length > 19 ? t.slice(0, 19) : t;
  }

  function injectStyle() {
    try {
      if (document.getElementById(STYLE_ID)) {
        stateObj.stylesInjected = true;
        return true;
      }
      var s = document.createElement('style');
      s.id = STYLE_ID;
      s.type = 'text/css';
      if (s.styleSheet) s.styleSheet.cssText = CSS_TEXT;
      else s.appendChild(document.createTextNode(CSS_TEXT));
      (document.head || document.documentElement).appendChild(s);
      stateObj.stylesInjected = true;
      return true;
    } catch (e) {
      return false;
    }
  }

  async function callAction(name, args) {
    if (typeof bridge === 'undefined' || !bridge || typeof bridge.call !== 'function') {
      return { ok: false, message: '消息桥不可用' };
    }
    var raw;
    try {
      raw = await bridge.call('action', name, JSON.stringify(args || {}));
    } catch (e) {
      return { ok: false, message: '调用失败：' + (e && e.message ? e.message : String(e)) };
    }
    if (raw === null || raw === undefined || raw === '') return { ok: false, message: '后端未返回内容' };
    try {
      var o = JSON.parse(raw);
      return (o && typeof o === 'object') ? o : { ok: false, message: String(raw) };
    } catch (e) {
      return { ok: false, message: String(raw) };
    }
  }

  /* ---------------- 对比 / finding 只读列表 ---------------- */

  function makeSevBadge(sev) {
    var sk = sevKey(sev);
    return el('span', 'inno-sev inno-sev-' + sk, SEV_LABEL[sk] || sk);
  }

  function makeFindingRow(f) {
    var row = el('div', 'inno-cmp-item');
    row.appendChild(makeSevBadge(f && f.severity));
    row.appendChild(el('span', 'inno-item-title', clipText(f && f.title, 80)));
    if (f && f.rule_id) row.appendChild(el('span', 'inno-rule', safeText(f.rule_id)));
    if (f && f.detail) row.setAttribute('title', safeText(f.detail));
    return row;
  }

  function appendFindingGroup(parent, cls, title, items, emptyText) {
    var list = Array.isArray(items) ? items : [];
    var g = el('div', 'inno-cmp-group ' + cls);
    var head = el('div', 'inno-cmp-group-head');
    head.appendChild(el('span', '', title));
    head.appendChild(el('span', 'inno-tag', list.length + ' 项'));
    g.appendChild(head);
    if (!list.length) {
      g.appendChild(el('div', 'inno-cmp-empty', emptyText || '无'));
    } else {
      list.forEach(function (f) { g.appendChild(makeFindingRow(f || {})); });
    }
    parent.appendChild(g);
  }

  function buildDiffBlock(v) {
    var box = el('div', 'inno-cmp');
    box.appendChild(el('div', 'inno-cmp-title', '补正复审对比（自动重新审查）'));

    var before = Number(v && v.before_score); if (!isFinite(before)) before = 0;
    var after = Number(v && v.after_score); if (!isFinite(after)) after = 0;
    var delta = Number(v && v.score_delta);
    if (!isFinite(delta)) delta = after - before;

    var scoreRow = el('div', 'inno-cmp-score');
    scoreRow.appendChild(el('span', 'inno-tag', '补正前'));
    scoreRow.appendChild(el('span', 'inno-score-big', String(before)));
    scoreRow.appendChild(el('span', 'arrow', '→'));
    scoreRow.appendChild(el('span', 'inno-tag', '补正后'));
    scoreRow.appendChild(el('span', 'inno-score-big', String(after)));
    var dcls = delta > 0 ? 'pos' : (delta < 0 ? 'neg' : 'zero');
    var dtxt = (delta > 0 ? '+' : '') + delta + ' 分 · ' + (delta > 0 ? '改善' : (delta < 0 ? '下降' : '持平'));
    scoreRow.appendChild(el('span', 'inno-delta ' + dcls, dtxt));
    box.appendChild(scoreRow);

    var bars = el('div', 'inno-bars');
    function addBar(label, val, cls) {
      var row = el('div', 'inno-bar-row');
      row.appendChild(el('span', 'inno-bar-label', label));
      var track = el('div', 'inno-bar-track');
      var fill = el('div', 'inno-bar-fill ' + cls);
      var pct = Math.max(0, Math.min(100, val));
      fill.style.width = pct + '%';
      track.appendChild(fill);
      row.appendChild(track);
      row.appendChild(el('span', 'inno-bar-num', String(val)));
      bars.appendChild(row);
    }
    addBar('补正前', Math.round(before), 'inno-bar-before');
    addBar('补正后', Math.round(after), 'inno-bar-after ' + (delta > 0 ? 'up' : (delta < 0 ? 'down' : 'flat')));
    box.appendChild(bars);

    var summaryTxt = safeText(v && v.summary);
    if (!summaryTxt) {
      summaryTxt = '已解决 ' + ((v && v.resolved) || []).length + ' 项，仍存在 ' + ((v && v.persisting) || []).length +
        ' 项，新增 ' + ((v && v.new_issue) || []).length + ' 项。';
    }
    box.appendChild(el('div', 'inno-cmp-summary', summaryTxt));
    appendFindingGroup(box, 'resolved', '已解决', v && v.resolved, '无已解决问题');
    appendFindingGroup(box, 'persisting', '仍存在', v && v.persisting, '无遗留问题');
    appendFindingGroup(box, 'new_issue', '新增问题', v && v.new_issue, '无新增问题');
    return box;
  }

  /* ---------------- 面板 ---------------- */

  function attachPanel(wrap, caseId) {
    var root = null;
    try {
      if (!wrap || typeof wrap.appendChild !== 'function') return null;
      injectStyle();
      var existing = null;
      try { existing = wrap.querySelector('.inno-corr-root'); } catch (e) { existing = null; }
      if (existing) {
        stateObj.lastCaseId = safeText(caseId);
        return existing;
      }

      var cid = safeText(caseId).trim();
      stateObj.lastCaseId = cid;
      stateObj.panels++;

      root = el('div', 'inno-corr-root');
      root.setAttribute('data-case-id', cid);

      var head = el('div', 'inno-corr-head');
      head.appendChild(el('div', 'inno-corr-title', 'AI 智能补正闭环（发现 → 补正 → 复审）'));
      var btns = el('div', 'inno-corr-btns');
      var planBtn = el('button', 'act inno-primary inno-corr-plan', '生成 AI 补正方案');
      planBtn.type = 'button';
      planBtn.title = '调用 case.review.correct.plan：执行六维审查并生成可编辑的补正文书草稿/待办/证据补采/期限提醒';
      var refreshBtn = el('button', 'act inno-corr-refresh', '刷新历史');
      refreshBtn.type = 'button';
      btns.appendChild(planBtn);
      btns.appendChild(refreshBtn);
      head.appendChild(btns);
      root.appendChild(head);

      var statusEl = el('div', 'mm-status inno-corr-status', cid ? '尚未生成补正方案。' : '请先打开案件后再使用 AI 智能补正闭环。');
      if (!cid) statusEl.className += ' err';
      root.appendChild(statusEl);

      var historyWrap = el('div', 'inno-corr-history');
      var historyHead = el('div', 'inno-corr-subhead', '补正历史记录');
      historyWrap.appendChild(historyHead);
      var historyList = el('div', 'inno-corr-hist');
      historyWrap.appendChild(historyList);
      root.appendChild(historyWrap);

      var resultEl = el('div', 'inno-corr-result');
      root.appendChild(resultEl);

      var compareWrap = el('div', 'inno-corr-compare');
      root.appendChild(compareWrap);

      var anchor = null;
      try { anchor = wrap.querySelector('.cr-result'); } catch (e) { anchor = null; }
      if (anchor && anchor.parentNode === wrap && anchor.nextSibling) wrap.insertBefore(root, anchor.nextSibling);
      else wrap.appendChild(root);

      var busy = false;
      var cards = [];
      var currentPlan = null;
      var confirmBtn = null;

      function setStatus(text, kind) {
        try {
          var t = safeText(text);
          statusEl.textContent = t;
          statusEl.className = 'mm-status inno-corr-status' + (kind === 'err' || kind === true ? ' err' : (kind === 'ok' ? ' ok' : ''));
          stateObj.lastStatus = t;
        } catch (e) {}
      }

      function setBusy(b) {
        busy = !!b;
        planBtn.disabled = !!b || !cid;
        refreshBtn.disabled = !!b;
        if (confirmBtn) confirmBtn.disabled = !!b || !cards.some(function (c) { return c.cb.checked; });
      }

      function updateConfirmState() {
        if (!confirmBtn) return;
        confirmBtn.disabled = busy || !cards.some(function (c) { return c.cb.checked; });
      }

      /* ---------- 历史记录 ---------- */

      function renderHistoryItem(it) {
        var row = el('div', 'inno-hist');
        var btn = el('button', 'inno-hist-head');
        btn.type = 'button';
        btn.appendChild(el('span', 'inno-hist-caret', '▶'));
        btn.appendChild(el('span', 'inno-hist-time', fmtTime(it.created_at)));
        var st = safeText(it.status) || 'proposed';
        btn.appendChild(el('span', 'inno-pill inno-pill-' + st, STATUS_LABEL[st] || st));
        var scoreTxt = '评分 ' + safeText(it.before_score);
        if (st === 'verified' && it.after_score !== null && it.after_score !== undefined) {
          scoreTxt = '评分 ' + safeText(it.before_score) + ' → ' + safeText(it.after_score);
        }
        btn.appendChild(el('span', 'inno-hist-meta', scoreTxt));
        btn.appendChild(el('span', 'inno-hist-meta', '动作 ' + safeText(it.actions_count || (Array.isArray(it.actions) ? it.actions.length : 0)) + ' 项'));
        if (st === 'verified' && it.resolved_count !== undefined && it.resolved_count !== null) {
          btn.appendChild(el('span', 'inno-hist-meta', '已解决 ' + safeText(it.resolved_count) + ' 项'));
        }
        if (it.ai_used) btn.appendChild(el('span', 'inno-tag ai', 'AI'));
        row.appendChild(btn);

        var body = el('div', 'inno-hist-body');
        if (it.summary) body.appendChild(el('div', 'inno-plan-summary', safeText(it.summary)));
        var acts = Array.isArray(it.actions) ? it.actions : [];
        if (acts.length) {
          body.appendChild(el('div', 'inno-corr-subhead', '补正动作（只读）'));
          var actBox = el('div', 'inno-hist-actions');
          acts.forEach(function (a) {
            var card = el('div', 'inno-hist-act');
            var top = el('div', 'inno-hist-act-top');
            top.appendChild(el('span', 'inno-kind inno-kind-' + kindKey(a.kind), kindLabel(a.kind)));
            top.appendChild(makeSevBadge(a.severity));
            top.appendChild(el('span', 'inno-hist-act-title', safeText(a.title)));
            if (a.doc_id) top.appendChild(el('span', 'inno-tag', '文书 ' + safeText(a.doc_id)));
            if (a.todo_id) top.appendChild(el('span', 'inno-tag', '待办 ' + safeText(a.todo_id)));
            if (a.skipped) top.appendChild(el('span', 'inno-tag tpl', '已跳过'));
            card.appendChild(top);
            if (a.content) card.appendChild(el('div', 'inno-hist-act-content', safeText(a.content)));
            if (a.rule_id) card.appendChild(el('span', 'inno-rule', safeText(a.rule_id)));
            actBox.appendChild(card);
          });
          body.appendChild(actBox);
        }
        if (it.diff && typeof it.diff === 'object') {
          body.appendChild(buildDiffBlock({
            before_score: it.before_score,
            after_score: it.after_score,
            score_delta: it.diff.score_delta,
            summary: it.diff.summary || it.summary,
            resolved: it.diff.resolved || [],
            persisting: it.diff.persisting || [],
            new_issue: it.diff.new_issue || []
          }));
        }
        if (!body.firstChild) body.appendChild(el('div', 'inno-corr-empty', '暂无更多详情'));
        row.appendChild(body);

        btn.addEventListener('click', function () {
          try { row.classList.toggle('open'); } catch (e) {}
        });
        return row;
      }

      function renderHistory(items) {
        try { historyList.innerHTML = ''; } catch (e) {}
        if (!items || !items.length) {
          historyList.appendChild(el('div', 'inno-corr-empty', '暂无补正记录。点击「生成 AI 补正方案」开始闭环。'));
          return;
        }
        items.forEach(function (it) {
          try { historyList.appendChild(renderHistoryItem(it || {})); } catch (e) {}
        });
      }

      async function loadHistory() {
        try {
          var args = { limit: 20 };
          if (cid) args.case_id = cid;
          var r = await callAction('case.review.correct.list', args);
          if (!r || !r.ok) {
            renderHistory([]);
            try {
              historyList.innerHTML = '';
              historyList.appendChild(el('div', 'inno-corr-empty', '历史记录读取失败：' + safeText(r && r.message ? r.message : '未知错误')));
            } catch (e) {}
            return;
          }
          renderHistory(Array.isArray(r.items) ? r.items : []);
        } catch (e) {}
      }

      /* ---------- 方案渲染 ---------- */

      function renderPlan(r) {
        try { resultEl.innerHTML = ''; } catch (e) {}
        try { compareWrap.innerHTML = ''; } catch (e) {}
        cards = [];
        confirmBtn = null;
        var acts = Array.isArray(r.actions) ? r.actions : [];

        var info = el('div', 'inno-plan-info');
        var line = el('div', 'inno-plan-line');
        line.appendChild(el('span', 'inno-tag', '审查前评分'));
        line.appendChild(el('span', 'inno-score-big', safeText(r.before_score)));
        line.appendChild(el('span', 'inno-tag ' + (r.ai_used ? 'ai' : 'tpl'), r.ai_used ? 'AI 润色' : '模板生成'));
        line.appendChild(el('span', 'inno-tag', '风险 ' + safeText(r.before_findings_count !== undefined ? r.before_findings_count : acts.length) + ' 项'));
        line.appendChild(el('span', 'inno-tag', '补正动作 ' + acts.length + ' 项'));
        info.appendChild(line);
        if (r.summary) info.appendChild(el('div', 'inno-plan-summary', safeText(r.summary)));
        resultEl.appendChild(info);

        if (!acts.length) {
          resultEl.appendChild(el('div', 'inno-corr-empty', safeText(r.message || '当前未发现问题，无需补正。')));
          return;
        }

        var cardsBox = el('div', 'inno-cards');
        resultEl.appendChild(cardsBox);

        acts.forEach(function (a) {
          var sk = sevKey(a.severity);
          var kk = kindKey(a.kind);
          var card = el('div', 'inno-card ' + sk);
          var top = el('div', 'inno-card-top');

          var cb = document.createElement('input');
          cb.type = 'checkbox';
          cb.className = 'inno-cb';
          cb.checked = (a.enabled === false || a.enabled === 0 || a.enabled === 'false') ? false : true;
          cb.title = '取消勾选则确认时不写入该动作';
          top.appendChild(cb);

          top.appendChild(el('span', 'inno-kind inno-kind-' + kk, kindLabel(kk)));
          top.appendChild(makeSevBadge(a.severity));
          if (kk === 'document_draft') top.appendChild(el('span', 'inno-dtype', '文书类型：' + safeText(a.draft_type || '补正文书')));
          top.appendChild(el('span', 'inno-rule', safeText(a.rule_id)));
          card.appendChild(top);

          var titleInput = document.createElement('input');
          titleInput.type = 'text';
          titleInput.className = 'inno-title-input';
          titleInput.value = safeText(a.title);
          titleInput.placeholder = '补正任务标题';
          card.appendChild(titleInput);

          var contentInput = document.createElement('textarea');
          contentInput.className = 'inno-content-input';
          contentInput.value = safeText(a.content);
          contentInput.rows = (kk === 'document_draft') ? 9 : 3;
          contentInput.placeholder = '补正草案正文（可直接编辑）';
          card.appendChild(contentInput);

          var sf = a.source_finding;
          if (sf && (sf.detail || sf.suggestion)) {
            var origTxt = '审查依据：' + safeText(sf.detail) + (sf.suggestion ? '\n建议：' + safeText(sf.suggestion) : '');
            var orig = el('div', 'inno-orig', origTxt);
            card.appendChild(orig);
          }

          cb.addEventListener('change', function () { try { updateConfirmState(); } catch (e) {} });
          cards.push({ action: a || {}, cb: cb, title: titleInput, content: contentInput });
          cardsBox.appendChild(card);
        });

        var row = el('div', 'inno-confirm-row');
        confirmBtn = el('button', 'act inno-primary inno-btn-confirm', '确认写库并复审');
        confirmBtn.type = 'button';
        confirmBtn.title = '把勾选动作写入卷宗（文书草稿 / 待办），随后自动重新审查并对比前后风险';
        row.appendChild(confirmBtn);
        row.appendChild(el('span', 'inno-confirm-hint', '取消勾选的动作不会写库；确认后自动复审并展示前后对比（已解决 / 仍存在 / 新增）。'));
        resultEl.appendChild(row);

        confirmBtn.addEventListener('click', function () {
          onConfirm().catch(function (e) {
            busy = false;
            try { setBusy(false); } catch (x) {}
            setStatus('确认过程异常：' + (e && e.message ? e.message : String(e)), 'err');
          });
        });
        updateConfirmState();
      }

      function lockCardsDone() {
        cards.forEach(function (c) {
          try { c.cb.disabled = true; } catch (e) {}
          try { c.title.readOnly = true; } catch (e) {}
          try { c.content.readOnly = true; } catch (e) {}
        });
        if (confirmBtn) {
          confirmBtn.disabled = true;
          confirmBtn.textContent = '已确认并完成复审';
        }
      }

      function collectActions() {
        return cards.map(function (c) {
          var src = c.action || {};
          var out = {};
          try {
            Object.keys(src).forEach(function (k) {
              if (k === 'title' || k === 'content' || k === 'enabled' || k === 'doc_id' || k === 'todo_id' || k === 'skipped' || k === 'source_finding') return;
              out[k] = src[k];
            });
          } catch (e) {}
          out.title = safeText(c.title.value);
          out.content = safeText(c.content.value);
          out.enabled = !!c.cb.checked;
          return out;
        });
      }

      async function onPlan() {
        if (busy) return;
        if (!cid) { setStatus('请先打开案件后再生成 AI 补正方案。', 'err'); return; }
        busy = true;
        planBtn.disabled = true;
        refreshBtn.disabled = true;
        var oldTxt = planBtn.textContent;
        planBtn.textContent = 'AI 正在分析卷宗问题并草拟补正…';
        try { resultEl.innerHTML = ''; } catch (e) {}
        try { compareWrap.innerHTML = ''; } catch (e) {}
        cards = [];
        confirmBtn = null;
        currentPlan = null;
        setStatus('正在执行六维审查并生成补正方案（发现 → 补正 → 复审）…');
        var r = null;
        try {
          r = await callAction('case.review.correct.plan', { case_id: cid });
        } finally {
          busy = false;
          try { planBtn.textContent = oldTxt || '生成 AI 补正方案'; } catch (e) {}
          try { planBtn.disabled = !cid; refreshBtn.disabled = false; } catch (e) {}
        }
        if (!root.isConnected) return;
        if (!r || !r.ok) {
          setStatus('生成补正方案失败：' + safeText(r && r.message ? r.message : '未知错误'), 'err');
          return;
        }
        currentPlan = r;
        stateObj.lastPlanId = safeText(r.id);
        renderPlan(r);
        if (Array.isArray(r.actions) && r.actions.length) {
          setStatus('已生成 ' + r.actions.length + ' 项补正动作（' + (r.ai_used ? 'AI 润色' : '模板生成') +
            '），请核对编辑并勾选后点击「确认写库并复审」。', 'ok');
        } else {
          setStatus(safeText(r.message || '当前未发现问题，无需补正。'), 'ok');
        }
        loadHistory();
      }

      async function onConfirm() {
        if (busy || !currentPlan || !currentPlan.id) return;
        var selected = cards.filter(function (c) { return c.cb.checked; });
        if (!selected.length) {
          setStatus('请至少勾选一项补正动作后再确认写库。', 'err');
          return;
        }
        busy = true;
        try { setBusy(true); } catch (e) {}
        var payloadActions = collectActions();
        setStatus('正在写入补正动作到卷宗（确认写库）…');
        var cr = await callAction('case.review.correct.confirm', {
          id: currentPlan.id,
          actions: payloadActions
        });
        if (!cr || !cr.ok) {
          busy = false;
          try { setBusy(false); } catch (e) {}
          setStatus('确认写库失败：' + safeText(cr && cr.message ? cr.message : '未知错误'), 'err');
          return;
        }
        var created = cr.created || {};
        var dn = Number(created.documents); if (!isFinite(dn)) dn = 0;
        var tn = Number(created.todos); if (!isFinite(tn)) tn = 0;
        lockCardsDone();
        setStatus('已写入 ' + dn + ' 份文书草稿、' + tn + ' 条待办；复审中…', 'ok');

        var vr = await callAction('case.review.correct.verify', { id: currentPlan.id });
        busy = false;
        try { planBtn.disabled = !cid; refreshBtn.disabled = false; } catch (e) {}
        if (!vr || !vr.ok) {
          setStatus('已写入 ' + dn + ' 份文书草稿、' + tn + ' 条待办，但自动复审失败：' +
            safeText(vr && vr.message ? vr.message : '未知错误'), 'err');
          loadHistory();
          return;
        }
        try { compareWrap.innerHTML = ''; } catch (e) {}
        compareWrap.appendChild(buildDiffBlock(vr));
        setStatus('补正闭环完成：已写入 ' + dn + ' 份文书草稿、' + tn + ' 条待办；' + safeText(vr.summary), 'ok');
        loadHistory();
      }

      try {
        planBtn.addEventListener('click', function () {
          onPlan().catch(function (e) {
            busy = false;
            try { planBtn.textContent = '生成 AI 补正方案'; planBtn.disabled = !cid; refreshBtn.disabled = false; } catch (x) {}
            setStatus('生成补正方案异常：' + (e && e.message ? e.message : String(e)), 'err');
          });
        });
        refreshBtn.addEventListener('click', function () {
          if (busy) return;
          setStatus('正在刷新补正历史…');
          loadHistory().then(function () {
            try { if (!busy) setStatus('补正历史已刷新。'); } catch (e) {}
          }).catch(function () {});
        });
      } catch (e) {}

      if (!cid) {
        try { planBtn.disabled = true; } catch (e) {}
        try { historyList.appendChild(el('div', 'inno-corr-empty', '请先打开案件后查看本案件补正历史。')); } catch (e) {}
      } else {
        loadHistory();
      }

      return root;
    } catch (e) {
      try { if (root && root.parentNode) root.parentNode.removeChild(root); } catch (x) {}
      return null;
    }
  }

  /* ---------------- 对外接口 ---------------- */

  function state() {
    var styleOk = false;
    try { styleOk = !!document.getElementById(STYLE_ID); } catch (e) {}
    return {
      stylesInjected: styleOk,
      panels: stateObj.panels,
      lastCaseId: stateObj.lastCaseId,
      lastPlanId: stateObj.lastPlanId,
      lastStatus: stateObj.lastStatus
    };
  }

  function runSelfTest() {
    var styleOk = false;
    var panelCount = 0;
    try { styleOk = !!document.getElementById(STYLE_ID); } catch (e) {}
    try { panelCount = document.querySelectorAll('.inno-corr-root').length; } catch (e) {}
    var hasBridge = false;
    try { hasBridge = (typeof bridge !== 'undefined' && !!bridge && typeof bridge.call === 'function'); } catch (e) {}
    var actions = [
      'case.review.correct.plan',
      'case.review.correct.list',
      'case.review.correct.confirm',
      'case.review.correct.verify'
    ];
    return {
      ok: typeof attachPanel === 'function' && typeof callAction === 'function',
      version: '1.0',
      styleInjected: styleOk,
      panelCount: panelCount,
      hasBridge: hasBridge,
      actions: actions,
      lastCaseId: stateObj.lastCaseId,
      lastPlanId: stateObj.lastPlanId
    };
  }

  window.XzInnovCorrect = {
    attachPanel: attachPanel,
    state: state,
    runSelfTest: runSelfTest
  };
})();
