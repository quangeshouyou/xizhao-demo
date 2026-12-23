/* innov_brain.js - 犀照「自主侦查大脑」前端面板（双端同源）
 * 挂载：案件详情「智能研判」Tab 卡片 → window.XzBrain.attachCaseDetail(box, caseId)
 * 后端动作：case.brain.status / tick / plan / brief / briefs / decisions / get / actions /
 *           action.confirm / action.reject / action.rollback / settings / settings.save /
 *           pause / resume / export / delete
 * 展示：运行状态、今日简报（含关键变化）、侦查计划、自主动作（可确认/驳回/回滚）、策略设置、历史决策。
 */
(function () {
  'use strict';
  if (window.XzBrain && window.XzBrain.attachCaseDetail) return;

  var STYLE_ID = 'xzBrainStyle';
  var injected = false;
  var ACT_LABEL = { todo_create: '创建待办', notify: '期限提醒', doc_draft: '起草文书', swarm_trigger: '蜂群研判', link_scan: '跨案扫描', memory_sync: '同步记忆' };
  var ACT_STATUS = { done: '已执行', pending_confirm: '待确认', rejected: '已驳回', reverted: '已回滚', failed: '失败', suggested: '建议', exists: '已存在' };
  var LVL_LABEL = { safe: '安全级（敏感动作需人工确认）', full: '全自动级（已开启开关的动作自动执行）' };

  function injectStyle() {
    if (injected) return;
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.bz-root{margin:6px 0 4px;border:1px solid rgba(124,92,255,.28);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,249,253,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.bz-root *{box-sizing:border-box}',
      '.bz-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.bz-title{font-size:14px;font-weight:700}',
      '.bz-sub{font-size:10.5px;color:#7a879f}',
      '.bz-badge{font-size:9.5px;font-weight:700;padding:2px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.bz-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.bz-badge.warn{background:rgba(255,196,102,.18);border-color:rgba(255,196,102,.45);color:#8a6415}',
      '.bz-badge.err{background:rgba(255,93,162,.12);border-color:rgba(255,93,162,.35);color:#a32857}',
      '.bz-badge.ai{background:rgba(124,92,255,.12);border-color:rgba(124,92,255,.3);color:#4a53c0}',
      '.bz-actions-top{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}',
      '.bz-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.bz-btn:hover{border-color:rgba(124,92,255,.5);color:#4a53c0;background:rgba(124,92,255,.05)}',
      '.bz-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.bz-btn.primary{background:linear-gradient(120deg,#7c5cff,#38bdf8);border-color:transparent;color:#fff;font-weight:700}',
      '.bz-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.bz-btn.danger{color:#a32857;border-color:rgba(255,93,162,.35)}',
      '.bz-chips{display:flex;gap:6px;flex-wrap:wrap}',
      '.bz-chip{font-size:10.5px;padding:2px 8px;border-radius:7px;background:rgba(23,38,74,.05);border:1px solid rgba(23,38,74,.08);color:#44506a;white-space:nowrap}',
      '.bz-chip b{color:#1b2436}',
      '.bz-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.bz-sec-h{display:flex;align-items:center;gap:7px;flex-wrap:wrap}',
      '.bz-sec-h b{font-size:12.5px}',
      '.bz-sec-h .bz-tools{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}',
      '.bz-md{font-size:11.5px;color:#2b3449;line-height:1.7;white-space:pre-wrap;word-break:break-word;max-height:320px;overflow:auto;border-top:1px dashed rgba(23,38,74,.08);padding-top:6px}',
      '.bz-md-h1{font-size:13px;font-weight:700;margin:2px 0}',
      '.bz-md-h2{font-size:12px;font-weight:700;color:#33405c;margin:6px 0 2px}',
      '.bz-md-h3{font-size:11.5px;font-weight:700;color:#4a53c0}',
      '.bz-item{border:1px solid rgba(23,38,74,.08);border-left:3px solid #94a3b8;border-radius:9px;background:#fff;padding:7px 9px;display:flex;flex-direction:column;gap:3px}',
      '.bz-item.p1{border-left-color:#ff5da2}.bz-item.p2{border-left-color:#f5b64b}.bz-item.p3{border-left-color:#38bdf8}',
      '.bz-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.bz-item-title{font-size:11.5px;font-weight:700}',
      '.bz-item-why{font-size:10.5px;color:#51607a;white-space:pre-wrap;word-break:break-word}',
      '.bz-tag{font-size:9.5px;padding:1px 6px;border-radius:6px;background:rgba(23,38,74,.06);border:1px solid rgba(23,38,74,.08);color:#5c6880;white-space:nowrap}',
      '.bz-tag.done{background:rgba(74,222,128,.14);color:#1e7d4f;border-color:rgba(74,222,128,.35)}',
      '.bz-tag.pending_confirm{background:rgba(255,196,102,.18);color:#8a6415;border-color:rgba(255,196,102,.45)}',
      '.bz-tag.rejected,.bz-tag.failed{background:rgba(255,93,162,.12);color:#a32857;border-color:rgba(255,93,162,.35)}',
      '.bz-tag.reverted{background:rgba(148,163,184,.18);color:#4b5563}',
      '.bz-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.bz-status.err{color:#a32857}.bz-status.ok{color:#1e7d4f}',
      '.bz-settings{display:flex;flex-wrap:wrap;gap:8px 14px;font-size:11px;color:#44506a;align-items:center}',
      '.bz-settings label{display:inline-flex;align-items:center;gap:4px;cursor:pointer}',
      '.bz-settings input[type=number],.bz-settings select{height:26px;border:1px solid rgba(23,38,74,.14);border-radius:7px;padding:0 6px;font-family:inherit;font-size:11px;color:#1b2436;background:#fff;outline:none}',
      '.bz-settings input[type=number]{width:72px}',
      '.bz-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.bz-hist{display:flex;flex-direction:column;gap:4px}',
      '.bz-hist-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap;font-size:10.5px;border:1px dashed rgba(23,38,74,.09);border-radius:7px;padding:4px 7px}',
      '.bz-msg{font-size:10.5px;color:#7a879f}'
    ].join('\n');
    (document.head || document.documentElement).appendChild(s);
    injected = true;
  }

  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined && text !== null) e.textContent = String(text);
    return e;
  }
  function clear(n) { while (n && n.firstChild) n.removeChild(n.firstChild); }
  function fmtTime(s) { return s ? String(s).replace('T', ' ').slice(0, 19) : '—'; }
  function clip(s, n) { s = String(s == null ? '' : s); return s.length > n ? s.slice(0, n) + '…' : s; }

  async function callAction(name, args) {
    if (typeof bridge === 'undefined' || !bridge || typeof bridge.call !== 'function') {
      return { ok: false, message: '消息桥不可用（请在犀照客户端内使用）' };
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

  function downloadText(filename, text, mime) {
    try {
      var blob = new Blob([text], { type: mime || 'text/markdown;charset=utf-8' });
      var a = document.createElement('a');
      a.href = URL.createObjectURL(blob);
      a.download = filename || 'report.md';
      document.body.appendChild(a);
      a.click();
      setTimeout(function () { try { URL.revokeObjectURL(a.href); a.remove(); } catch (e) {} }, 1200);
      return true;
    } catch (e) { return false; }
  }

  function renderMd(node, text) {
    clear(node);
    var lines = String(text || '').split(/\r?\n/);
    lines.forEach(function (line) {
      var d;
      if (/^###\s+/.test(line)) d = el('div', 'bz-md-h3', line.replace(/^###\s+/, ''));
      else if (/^##\s+/.test(line)) d = el('div', 'bz-md-h2', line.replace(/^##\s+/, ''));
      else if (/^#\s+/.test(line)) d = el('div', 'bz-md-h1', line.replace(/^#\s+/, ''));
      else d = el('div', '', line);
      node.appendChild(d);
    });
  }

  function attachCaseDetail(box, caseId, detail) {
    if (!box || !caseId) return null;
    injectStyle();
    if (box.querySelector && box.querySelector('.bz-root[data-case="' + caseId + '"]')) return null;
    var root = el('div', 'bz-root');
    root.setAttribute('data-case', caseId);
    var st = { disposed: false, caseId: caseId, status: null, decDetail: null, brief: null, decisions: [], pending: [], busy: false, currentDec: '' };

    /* 头部 */
    var head = el('div', 'bz-head');
    var title = el('b', 'bz-title', '自主侦查大脑');
    var badge = el('span', 'bz-badge', '加载中');
    var sub = el('span', 'bz-sub', '定时/事件触发 · 全景评估 → 计划 → 安全动作 → 简报 → 审计可回滚');
    var topActs = el('div', 'bz-actions-top');
    var btnRun = el('button', 'bz-btn primary', '立即运行一轮');
    var btnPause = el('button', 'bz-btn', '暂停');
    var btnRefresh = el('button', 'bz-btn', '刷新');
    var btnExport = el('button', 'bz-btn', '导出简报');
    topActs.appendChild(btnRun); topActs.appendChild(btnPause); topActs.appendChild(btnRefresh); topActs.appendChild(btnExport);
    head.appendChild(title); head.appendChild(badge); head.appendChild(sub); head.appendChild(topActs);
    root.appendChild(head);

    var chips = el('div', 'bz-chips');
    root.appendChild(chips);
    var statusLine = el('div', 'bz-status', '正在读取自主大脑状态…');
    root.appendChild(statusLine);

    /* 简报区 */
    var secBrief = el('div', 'bz-sec');
    var bHead = el('div', 'bz-sec-h');
    bHead.appendChild(el('b', '', '今日案件简报'));
    var bSub = el('span', 'bz-badge', '');
    bHead.appendChild(bSub);
    var bTools = el('div', 'bz-tools');
    var selBriefs = el('select', 'bz-btn mini');
    selBriefs.title = '历史简报';
    selBriefs.style.maxWidth = '220px';
    bTools.appendChild(selBriefs);
    bHead.appendChild(bTools);
    secBrief.appendChild(bHead);
    var briefMd = el('div', 'bz-md', '加载中…');
    secBrief.appendChild(briefMd);
    root.appendChild(secBrief);

    /* 计划区 */
    var secPlan = el('div', 'bz-sec');
    var pHead = el('div', 'bz-sec-h');
    pHead.appendChild(el('b', '', '自主侦查计划'));
    var pCount = el('span', 'bz-badge', '');
    pHead.appendChild(pCount);
    secPlan.appendChild(pHead);
    var planBox = el('div', 'bz-row');
    planBox.style.flexDirection = 'column';
    planBox.style.alignItems = 'stretch';
    secPlan.appendChild(planBox);
    root.appendChild(secPlan);

    /* 动作区 */
    var secAct = el('div', 'bz-sec');
    var aHead = el('div', 'bz-sec-h');
    aHead.appendChild(el('b', '', '自主动作（可确认/驳回/回滚）'));
    var aCount = el('span', 'bz-badge', '');
    aHead.appendChild(aCount);
    secAct.appendChild(aHead);
    var actBox = el('div', 'bz-row');
    actBox.style.flexDirection = 'column';
    actBox.style.alignItems = 'stretch';
    secAct.appendChild(actBox);
    root.appendChild(secAct);

    /* 设置区 */
    var secSet = el('details', 'bz-sec');
    var sumSet = document.createElement('summary');
    sumSet.className = 'bz-sec-h';
    sumSet.style.cursor = 'pointer';
    sumSet.appendChild(el('b', '', '策略与静默设置'));
    secSet.appendChild(sumSet);
    var setBox = el('div', 'bz-settings');
    secSet.appendChild(setBox);
    root.appendChild(secSet);

    /* 历史决策 */
    var secHist = el('details', 'bz-sec');
    var sumHist = document.createElement('summary');
    sumHist.className = 'bz-sec-h';
    sumHist.style.cursor = 'pointer';
    sumHist.appendChild(el('b', '', '历史决策与自主记录'));
    secHist.appendChild(sumHist);
    var histBox = el('div', 'bz-hist');
    secHist.appendChild(histBox);
    root.appendChild(secHist);

    /* 设置控件 */
    var sEnabled, sLevel, sSwarm, sDoc, sLink, sMem, sTodo, sNotify, sInterval, sQuiet, sHour;
    (function buildSettings() {
      function lab(text, node) { var l = el('label'); l.appendChild(node); l.appendChild(document.createTextNode(text)); return l; }
      sEnabled = document.createElement('input'); sEnabled.type = 'checkbox';
      sSwarm = document.createElement('input'); sSwarm.type = 'checkbox';
      sDoc = document.createElement('input'); sDoc.type = 'checkbox';
      sLink = document.createElement('input'); sLink.type = 'checkbox';
      sMem = document.createElement('input'); sMem.type = 'checkbox';
      sTodo = document.createElement('input'); sTodo.type = 'checkbox';
      sNotify = document.createElement('input'); sNotify.type = 'checkbox';
      sLevel = document.createElement('select');
      [['safe', '安全级'], ['full', '全自动级']].forEach(function (p) { var o = document.createElement('option'); o.value = p[0]; o.textContent = p[1]; sLevel.appendChild(o); });
      sInterval = document.createElement('input'); sInterval.type = 'number'; sInterval.min = '30'; sInterval.max = '3600';
      sQuiet = document.createElement('input'); sQuiet.type = 'number'; sQuiet.min = '0'; sQuiet.max = '1440';
      sHour = document.createElement('input'); sHour.type = 'number'; sHour.min = '0'; sHour.max = '23';
      setBox.appendChild(lab('启用自主巡检', sEnabled));
      setBox.appendChild(lab('自动级别', sLevel));
      setBox.appendChild(lab('允许发起蜂群', sSwarm));
      setBox.appendChild(lab('允许起草文书', sDoc));
      setBox.appendChild(lab('允许跨案扫描', sLink));
      setBox.appendChild(lab('自动同步记忆', sMem));
      setBox.appendChild(lab('自动创建待办', sTodo));
      setBox.appendChild(lab('主动推送简报', sNotify));
      var l1 = el('label'); l1.appendChild(document.createTextNode('间隔(秒)')); l1.appendChild(sInterval); setBox.appendChild(l1);
      var l2 = el('label'); l2.appendChild(document.createTextNode('推送静默(分钟)')); l2.appendChild(sQuiet); setBox.appendChild(l2);
      var l3 = el('label'); l3.appendChild(document.createTextNode('每日简报(时)')); l3.appendChild(sHour); setBox.appendChild(l3);
      var btnSaveSet = el('button', 'bz-btn mini primary', '保存设置');
      btnSaveSet.onclick = saveSettings;
      setBox.appendChild(btnSaveSet);
      var hint = el('div', 'bz-msg', '安全级：转待办/期限提醒/记忆同步自动执行；蜂群/文书草稿/跨案扫描开启对应开关后生成“待确认”动作，需人工确认。全自动级：上述动作自动执行。');
      setBox.appendChild(hint);
    })();

    function setStatus(msg, cls) { statusLine.textContent = msg || ''; statusLine.className = 'bz-status' + (cls ? ' ' + cls : ''); }

    function fillSettings(s) {
      if (!s) return;
      sEnabled.checked = !!s.enabled;
      sLevel.value = s.auto_level === 'full' ? 'full' : 'safe';
      sSwarm.checked = !!s.auto_swarm;
      sDoc.checked = !!s.auto_doc;
      sLink.checked = !!s.auto_link;
      sMem.checked = !!s.auto_memory;
      sTodo.checked = !!s.auto_todos;
      sNotify.checked = !!s.notify;
      sInterval.value = s.interval_sec || 180;
      sQuiet.value = s.quiet_minutes != null ? s.quiet_minutes : 120;
      sHour.value = s.brief_hour != null ? s.brief_hour : 8;
    }

    async function saveSettings() {
      var args = {
        case_id: caseId, enabled: sEnabled.checked, auto_level: sLevel.value,
        auto_swarm: sSwarm.checked, auto_doc: sDoc.checked, auto_link: sLink.checked,
        auto_memory: sMem.checked, auto_todos: sTodo.checked, notify: sNotify.checked,
        interval_sec: parseInt(sInterval.value, 10) || 180, quiet_minutes: parseInt(sQuiet.value, 10) || 0,
        brief_hour: parseInt(sHour.value, 10) || 8
      };
      setStatus('正在保存设置…', '');
      var r = await callAction('case.brain.settings.save', args);
      if (r && r.ok) {
        st.status = r;
        renderHead();
        setStatus('设置已保存', 'ok');
      } else setStatus('保存失败：' + ((r && r.message) || '未知错误'), 'err');
    }

    function renderHead() {
      var s = st.status;
      if (!s) return;
      badge.textContent = !s.enabled ? '未启用' : (s.paused ? '已暂停' : '运行中');
      badge.className = 'bz-badge ' + (!s.enabled ? '' : (s.paused ? 'warn' : 'ok'));
      btnPause.textContent = s.paused ? '恢复' : '暂停';
      btnPause.disabled = !s.enabled;
      clear(chips);
      function chip(label, val) { var c = el('span', 'bz-chip'); c.appendChild(document.createTextNode(label + ' ')); c.appendChild(el('b', '', val)); chips.appendChild(c); }
      chip('健康度', (st.decDetail && st.decDetail.health_score != null ? Number(st.decDetail.health_score).toFixed(1) : (s.latest_decision ? Number(s.latest_decision.health_score).toFixed(1) : '—')) + (st.decDetail && st.decDetail.health_grade ? '（' + st.decDetail.health_grade + '）' : ''));
      chip('待确认动作', String(s.pending_actions || 0));
      chip('未解决缺口', String(s.open_issues || 0));
      chip('决策记录', String(s.decision_count || 0));
      chip('上次运行', fmtTime(s.last_tick_at));
      chip('上次推送', fmtTime(s.last_notified_at));
      fillSettings(s);
    }

    function renderActions() {
      clear(actBox);
      var list = [];
      var act = st.decDetail && Array.isArray(st.decDetail.actions) ? st.decDetail.actions : [];
      act.forEach(function (a) { list.push(a); });
      st.pending.forEach(function (p) {
        if (!act.some(function (x) { return x.id === p.id; })) list.push(p);
      });
      if (!list.length) { actBox.appendChild(el('div', 'bz-empty', '本轮暂无自主动作。')); return; }
      aCount.textContent = '共 ' + list.length + ' 项';
      list.forEach(function (a) {
        var it = el('div', 'bz-item');
        var row = el('div', 'bz-row');
        row.appendChild(el('span', 'bz-tag ' + (a.status || ''), ACT_STATUS[a.status] || a.status || '—'));
        row.appendChild(el('span', 'bz-tag', ACT_LABEL[a.action_type] || a.action_type || '动作'));
        row.appendChild(el('span', 'bz-item-title', clip(a.title || '', 60)));
        it.appendChild(row);
        if (a.detail) it.appendChild(el('div', 'bz-item-why', clip(a.detail, 260)));
        if (a.note) it.appendChild(el('div', 'bz-item-why', '备注：' + a.note));
        var ops = el('div', 'bz-row');
        if (a.status === 'pending_confirm') {
          var bc = el('button', 'bz-btn mini primary', '确认执行');
          bc.onclick = function () { doConfirm(a.id, bc); };
          var br = el('button', 'bz-btn mini danger', '驳回');
          br.onclick = function () { doReject(a.id, br); };
          ops.appendChild(bc); ops.appendChild(br);
        }
        if (a.status === 'done' && a.reversible) {
          var bb = el('button', 'bz-btn mini', '回滚');
          bb.title = '撤销该安全动作（仅删除本模块创建且未流转的对象）';
          bb.onclick = function () { doRollback(a.id, bb); };
          ops.appendChild(bb);
        }
        if (ops.childNodes.length) it.appendChild(ops);
        actBox.appendChild(it);
      });
    }

    async function doConfirm(id, btn) {
      btn.disabled = true;
      setStatus('正在确认执行动作…', '');
      var r = await callAction('case.brain.action.confirm', { action_id: id });
      if (r && r.ok) { setStatus(r.message || '动作已确认', 'ok'); await reload(); }
      else { btn.disabled = false; setStatus('确认失败：' + ((r && r.message) || '未知错误'), 'err'); }
    }
    async function doReject(id, btn) {
      btn.disabled = true;
      var note = '';
      try { note = window.prompt('驳回理由（可选）', '') || ''; } catch (e) {}
      var r = await callAction('case.brain.action.reject', { action_id: id, note: note });
      if (r && r.ok) { setStatus('已驳回该动作', 'ok'); await reload(); }
      else { btn.disabled = false; setStatus('驳回失败：' + ((r && r.message) || '未知错误'), 'err'); }
    }
    async function doRollback(id, btn) {
      var okGo = true;
      try { okGo = window.confirm('确认回滚该安全动作？将删除本模块创建的待办/草稿文书，或删除蜂群任务/撤销推送。'); } catch (e) {}
      if (!okGo) return;
      btn.disabled = true;
      setStatus('正在回滚…', '');
      var r = await callAction('case.brain.action.rollback', { action_id: id });
      if (r && r.ok) { setStatus(r.message || '已回滚', 'ok'); await reload(); }
      else { btn.disabled = false; setStatus('回滚失败：' + ((r && r.message) || '未知错误'), 'err'); }
    }

    function renderPlan() {
      clear(planBox);
      var items = st.decDetail && Array.isArray(st.decDetail.plan) ? st.decDetail.plan : [];
      if (!items.length) { pCount.textContent = ''; planBox.appendChild(el('div', 'bz-empty', '暂无侦查计划，点击「立即运行一轮」生成。')); return; }
      pCount.textContent = '共 ' + items.length + ' 项';
      items.forEach(function (p) {
        var it = el('div', 'bz-item p' + (p.priority || 2));
        var row = el('div', 'bz-row');
        row.appendChild(el('span', 'bz-tag', 'P' + (p.priority || 2)));
        row.appendChild(el('span', 'bz-tag ' + (p.status || ''), ACT_STATUS[p.status] || p.status || '待处理'));
        row.appendChild(el('span', 'bz-item-title', clip(p.title || '', 70)));
        row.appendChild(el('span', 'bz-tag', ACT_LABEL[p.action_type] || p.action_type || ''));
        it.appendChild(row);
        it.appendChild(el('div', 'bz-item-why', clip(p.why || '', 280)));
        if (Array.isArray(p.refs) && p.refs.length) {
          var rr = el('div', 'bz-row');
          p.refs.slice(0, 4).forEach(function (r) { rr.appendChild(el('span', 'bz-tag', '引用 ' + clip(r, 22))); });
          it.appendChild(rr);
        }
        planBox.appendChild(it);
      });
    }

    function renderHistory() {
      clear(histBox);
      if (!st.decisions.length) { histBox.appendChild(el('div', 'bz-empty', '暂无历史决策记录。')); return; }
      st.decisions.forEach(function (d) {
        var row = el('div', 'bz-hist-row');
        row.appendChild(el('span', 'bz-tag ' + (d.id === (st.status && st.status.last_decision_id) ? 'done' : ''), d.trigger || 'auto'));
        row.appendChild(el('span', '', fmtTime(d.created_at)));
        row.appendChild(el('span', 'bz-tag', '健康度 ' + Number(d.health_score || 0).toFixed(1)));
        row.appendChild(el('span', 'bz-tag ' + (d.pushed ? 'ok' : ''), d.pushed ? '已推送' : '未推送'));
        row.appendChild(el('span', 'bz-item-title', clip(d.id, 22)));
        var bv = el('button', 'bz-btn mini', '查看');
        bv.onclick = function () { loadDecision(d.id); };
        var be = el('button', 'bz-btn mini', '导出');
        be.onclick = function () { doExport(d.id); };
        var bd = el('button', 'bz-btn mini danger', '删除');
        bd.onclick = function () { doDelete(d.id); };
        row.appendChild(bv); row.appendChild(be); row.appendChild(bd);
        histBox.appendChild(row);
      });
    }

    async function loadDecision(decId) {
      setStatus('正在读取决策详情…', '');
      var r = await callAction('case.brain.get', { decision_id: decId });
      if (r && r.ok) {
        st.decDetail = r;
        st.currentDec = decId;
        if (r.brief_md) renderMd(briefMd, r.brief_md); else briefMd.textContent = '（该决策无简报文本）';
        bSub.textContent = (r.created_at || '') + ' · ' + (r.trigger || '');
        renderPlan(); renderActions();
        setStatus('已加载决策 ' + decId, 'ok');
      } else setStatus('读取失败：' + ((r && r.message) || '未知错误'), 'err');
    }

    async function doExport(decId) {
      setStatus('正在生成导出文件…', '');
      var r = await callAction('case.brain.export', decId ? { decision_id: decId } : { case_id: caseId });
      if (r && r.ok) {
        downloadText(r.filename || 'brain_brief.md', r.content || '', 'text/markdown;charset=utf-8');
        setStatus('已导出：' + (r.filename || '') + (r.path ? '（' + r.path + '）' : ''), 'ok');
      } else setStatus('导出失败：' + ((r && r.message) || '未知错误'), 'err');
    }

    async function doDelete(decId) {
      var okGo = true;
      try { okGo = window.confirm('确认删除该决策记录及其派生动作/简报？审计日志保留。'); } catch (e) {}
      if (!okGo) return;
      var r = await callAction('case.brain.delete', { decision_id: decId });
      if (r && r.ok) { setStatus('决策已删除', 'ok'); await reload(); }
      else setStatus('删除失败：' + ((r && r.message) || '未知错误'), 'err');
    }

    async function reload() {
      if (st.disposed) return;
      setStatus('正在读取自主大脑状态…', '');
      var s = await callAction('case.brain.status', { case_id: caseId });
      if (st.disposed) return;
      if (!s || !s.ok) { setStatus('读取失败：' + ((s && s.message) || '未知错误'), 'err'); return; }
      st.status = s;
      renderHead();
      /* 决策详情 */
      if (s.last_decision_id) {
        var g = await callAction('case.brain.get', { decision_id: s.last_decision_id });
        st.decDetail = (g && g.ok) ? g : null;
      } else st.decDetail = null;
      var pend = await callAction('case.brain.actions', { case_id: caseId, status: 'pending_confirm', limit: 50 });
      st.pending = (pend && pend.ok && Array.isArray(pend.actions)) ? pend.actions : [];
      var br = await callAction('case.brain.brief', { case_id: caseId });
      if (br && br.ok) {
        st.brief = br;
        renderMd(briefMd, br.content_md || '');
        bSub.textContent = (br.created_at || '') + ' · 已推送 ' + (br.pushed ? '是' : '否');
      } else {
        st.brief = null;
        briefMd.textContent = '暂无简报。点击「立即运行一轮」生成今日案件简报。';
        bSub.textContent = '';
      }
      /* 简报历史下拉 */
      var bl = await callAction('case.brain.briefs', { case_id: caseId, limit: 12 });
      clear(selBriefs);
      var opts = document.createElement('option'); opts.value = ''; opts.textContent = '历史简报…'; selBriefs.appendChild(opts);
      if (bl && bl.ok && Array.isArray(bl.briefs)) {
        bl.briefs.forEach(function (b) {
          var o = document.createElement('option'); o.value = b.id; o.textContent = fmtTime(b.created_at) + ' · ' + clip(b.title || '', 20); selBriefs.appendChild(o);
        });
      }
      selBriefs.onchange = async function () {
        if (!selBriefs.value) return;
        var r = await callAction('case.brain.brief', { brief_id: selBriefs.value });
        if (r && r.ok) { renderMd(briefMd, r.content_md || ''); bSub.textContent = (r.created_at || '') + ' · 历史简报'; }
      };
      var dl = await callAction('case.brain.decisions', { case_id: caseId, limit: 10 });
      st.decisions = (dl && dl.ok && Array.isArray(dl.decisions)) ? dl.decisions : [];
      renderPlan(); renderActions(); renderHistory();
      if (!s.last_decision_id) setStatus('就绪：尚无自主决策，点击「立即运行一轮」开始。', '');
      else setStatus('已加载最新决策 ' + (s.last_decision_id || '') + '（' + fmtTime(s.last_tick_at) + '）', 'ok');
    }

    async function runTick() {
      if (st.busy) return;
      st.busy = true; btnRun.disabled = true;
      setStatus('自主循环运行中：采集全景 → 健康度评估 → 计划 → 安全动作 → 简报…', '');
      try {
        var r = await callAction('case.brain.tick', { case_id: caseId, trigger: 'manual', force: true });
        if (st.disposed) return;
        if (r && r.ok) {
          if (r.skipped) setStatus('已跳过：' + (r.message || r.reason || ''), '');
          else setStatus('自主循环完成：决策 ' + r.decision_id + '，动作 ' + ((r.actions || []).length) + ' 项，待确认 ' + ((r.pending_confirm || []).length) + ' 项' + (r.pushed ? '，已推送' : ''), 'ok');
        } else setStatus('运行失败：' + ((r && r.message) || '未知错误'), 'err');
        await reload();
      } catch (e) {
        setStatus('运行异常：' + (e && e.message ? e.message : String(e)), 'err');
      } finally {
        st.busy = false; btnRun.disabled = false;
      }
    }

    btnRun.onclick = runTick;
    btnRefresh.onclick = function () { reload(); };
    btnPause.onclick = async function () {
      var s = st.status || {};
      var r = await callAction(s.paused ? 'case.brain.resume' : 'case.brain.pause', { case_id: caseId });
      if (r && r.ok) { setStatus(s.paused ? '已恢复自主巡检' : '已暂停自主巡检', 'ok'); await reload(); }
      else setStatus('操作失败：' + ((r && r.message) || '未知错误'), 'err');
    };
    btnExport.onclick = function () { doExport(st.currentDec || (st.status && st.status.last_decision_id) || ''); };

    box.appendChild(root);
    reload().catch(function (e) { setStatus('初始化失败：' + (e && e.message ? e.message : String(e)), 'err'); });
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    return root;
  }

  window.XzBrain = {
    attachCaseDetail: attachCaseDetail,
    state: function () { return { stylesInjected: injected }; }
  };
})();
