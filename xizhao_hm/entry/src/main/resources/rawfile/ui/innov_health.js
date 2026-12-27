/* innov_health.js - 犀照「案件健康度体检」前端面板（双端同源）
 * 挂载：案件详情「智能研判」Tab → window.XzHealth.attachCaseDetail(box, caseId)
 * 后端动作：case.health.get / compute / todo / ignore / reopen / export / history / delete
 * 展示：总分与等级、风险雷达（SVG）、10 维真实公式明细、问题清单（可转待办/忽略/恢复）、
 *       历史快照、导出 Markdown 体检报告。
 */
(function () {
  'use strict';
  if (window.XzHealth && window.XzHealth.attachCaseDetail) return;
  var STYLE_ID = 'xzHealthStyle';
  var injected = false;
  var SEV = { critical: '严重', high: '高', medium: '中', low: '低' };
  var ISSUE_ST = { open: '待整改', converted: '已转待办', ignored: '已忽略', resolved: '已消除' };
  var DIM_SHORT = { evidence: '证据', custody: '保管链', timeline: '时间线', deadline: '期限', documents: '文书', scene: '现场', persons: '人员', property: '财物', contradiction: '矛盾', todo: '待办' };

  function injectStyle() {
    if (injected) return;
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.ah-root{margin:6px 0 4px;border:1px solid rgba(56,189,248,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,250,253,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.ah-root *{box-sizing:border-box}',
      '.ah-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.ah-title{font-size:14px;font-weight:700}',
      '.ah-sub{font-size:10.5px;color:#7a879f}',
      '.ah-tools{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}',
      '.ah-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.ah-btn:hover{border-color:rgba(56,189,248,.6);color:#0b6a8a;background:rgba(56,189,248,.06)}',
      '.ah-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.ah-btn.primary{background:linear-gradient(120deg,#0ea5e9,#38bdf8);border-color:transparent;color:#fff;font-weight:700}',
      '.ah-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.ah-btn.danger{color:#a32857;border-color:rgba(255,93,162,.35)}',
      '.ah-top{display:grid;grid-template-columns:minmax(180px,220px) minmax(0,1fr);gap:12px;align-items:center}',
      '.ah-scorecard{border:1px solid rgba(23,38,74,.08);border-radius:12px;background:#fff;padding:10px;display:flex;flex-direction:column;align-items:center;gap:4px}',
      '.ah-score{font-size:34px;font-weight:800;letter-spacing:.5px;line-height:1.1}',
      '.ah-score.a{color:#1e7d4f}.ah-score.b{color:#0b6a8a}.ah-score.c{color:#8a6415}.ah-score.d{color:#a32857}',
      '.ah-grade{font-size:11px;color:#5c6880}',
      '.ah-radar{display:flex;justify-content:center}',
      '.ah-dims{display:grid;grid-template-columns:repeat(auto-fill,minmax(210px,1fr));gap:6px}',
      '.ah-dim{border:1px solid rgba(23,38,74,.08);border-radius:9px;background:#fff;padding:6px 8px;display:flex;flex-direction:column;gap:3px}',
      '.ah-dim-top{display:flex;align-items:center;gap:5px;font-size:11px;font-weight:600}',
      '.ah-dim-top span.w{margin-left:auto;font-size:9.5px;color:#8b96ab;font-weight:400}',
      '.ah-bar{height:5px;border-radius:4px;background:rgba(23,38,74,.08);overflow:hidden}',
      '.ah-bar i{display:block;height:100%;border-radius:4px;background:linear-gradient(90deg,#0ea5e9,#38bdf8)}',
      '.ah-dim.risk .ah-bar i{background:linear-gradient(90deg,#ff5da2,#f5b64b)}',
      '.ah-dim.warn .ah-bar i{background:linear-gradient(90deg,#f5b64b,#38bdf8)}',
      '.ah-dim-detail{font-size:9.5px;color:#7a879f;line-height:1.5;word-break:break-word}',
      '.ah-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.ah-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.ah-sec-h b{font-size:12.5px}',
      '.ah-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a}',
      '.ah-badge.critical{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.ah-badge.high{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.ah-badge.medium{background:rgba(56,189,248,.14);border-color:rgba(56,189,248,.4);color:#0b6a8a}',
      '.ah-badge.low{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.ah-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.ah-badge.warn{background:rgba(255,196,102,.18);border-color:rgba(255,196,102,.45);color:#8a6415}',
      '.ah-issue{border:1px solid rgba(23,38,74,.08);border-left:3px solid #94a3b8;border-radius:9px;background:#fff;padding:7px 9px;display:flex;flex-direction:column;gap:3px}',
      '.ah-issue.critical{border-left-color:#ff5da2}.ah-issue.high{border-left-color:#f5b64b}.ah-issue.medium{border-left-color:#38bdf8}',
      '.ah-issue.done{opacity:.62;background:rgba(23,38,74,.02)}',
      '.ah-row{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.ah-issue-title{font-size:11.5px;font-weight:700}',
      '.ah-issue-detail{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.ah-issue-sug{font-size:10.5px;color:#0b6a8a;background:rgba(56,189,248,.06);border-radius:7px;padding:3px 7px;word-break:break-word}',
      '.ah-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.ah-status.err{color:#a32857}.ah-status.ok{color:#1e7d4f}',
      '.ah-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.ah-hist-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap;font-size:10.5px;border:1px dashed rgba(23,38,74,.09);border-radius:7px;padding:4px 7px}',
      '.ah-ref{font-size:9.5px;padding:1px 6px;border-radius:6px;border:1px solid rgba(56,189,248,.3);background:rgba(56,189,248,.06);color:#0b6a8a;max-width:220px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}',
      '@media(max-width:760px){.ah-top{grid-template-columns:1fr}}'
    ].join('\n');
    (document.head || document.documentElement).appendChild(s);
    injected = true;
  }

  function el(tag, cls, text) { var e = document.createElement(tag); if (cls) e.className = cls; if (text != null) e.textContent = String(text); return e; }
  function clear(n) { while (n && n.firstChild) n.removeChild(n.firstChild); }
  function fmtTime(s) { return s ? String(s).replace('T', ' ').slice(0, 19) : '—'; }
  function clip(s, n) { s = String(s == null ? '' : s); return s.length > n ? s.slice(0, n) + '…' : s; }

  async function callAction(name, args) {
    if (typeof bridge === 'undefined' || !bridge || typeof bridge.call !== 'function') return { ok: false, message: '消息桥不可用' };
    var raw;
    try { raw = await bridge.call('action', name, JSON.stringify(args || {})); }
    catch (e) { return { ok: false, message: '调用失败：' + (e && e.message ? e.message : String(e)) }; }
    if (!raw) return { ok: false, message: '后端未返回内容' };
    try { var o = JSON.parse(raw); return (o && typeof o === 'object') ? o : { ok: false, message: String(raw) }; }
    catch (e) { return { ok: false, message: String(raw).slice(0, 300) }; }
  }
  function downloadText(filename, text) {
    try {
      var blob = new Blob([text], { type: 'text/markdown;charset=utf-8' });
      var a = document.createElement('a'); a.href = URL.createObjectURL(blob); a.download = filename || 'health.md';
      document.body.appendChild(a); a.click();
      setTimeout(function () { try { URL.revokeObjectURL(a.href); a.remove(); } catch (e) {} }, 1200);
    } catch (e) {}
  }

  function radarSvg(dims) {
    var size = 218, cx = 109, cy = 104, R = 76;
    var n = dims.length || 1;
    var ns = 'http://www.w3.org/2000/svg';
    var svg = document.createElementNS(ns, 'svg');
    svg.setAttribute('width', size); svg.setAttribute('height', size); svg.setAttribute('viewBox', '0 0 ' + size + ' ' + size);
    function pt(i, r) {
      var ang = -Math.PI / 2 + i * 2 * Math.PI / n;
      return [cx + r * Math.cos(ang), cy + r * Math.sin(ang)];
    }
    function poly(rs, cls) {
      var p = document.createElementNS(ns, 'polygon');
      p.setAttribute('points', rs.join(' '));
      p.setAttribute('class', cls);
      return p;
    }
    /* 背景环 */
    [0.25, 0.5, 0.75, 1].forEach(function (f) {
      var pts = [];
      for (var i = 0; i < n; i++) { var q = pt(i, R * f); pts.push(q[0].toFixed(1) + ',' + q[1].toFixed(1)); }
      var p = poly(pts, 'ah-radar-grid');
      p.setAttribute('fill', 'none'); p.setAttribute('stroke', 'rgba(23,38,74,.10)'); p.setAttribute('stroke-width', '1');
      svg.appendChild(p);
    });
    for (var i = 0; i < n; i++) {
      var q = pt(i, R);
      var line = document.createElementNS(ns, 'line');
      line.setAttribute('x1', cx); line.setAttribute('y1', cy); line.setAttribute('x2', q[0].toFixed(1)); line.setAttribute('y2', q[1].toFixed(1));
      line.setAttribute('stroke', 'rgba(23,38,74,.08)'); line.setAttribute('stroke-width', '1');
      svg.appendChild(line);
    }
    var pts = [];
    for (var j = 0; j < n; j++) {
      var sc = Math.max(0, Math.min(100, Number(dims[j].score) || 0)) / 100;
      var q2 = pt(j, R * sc);
      pts.push(q2[0].toFixed(1) + ',' + q2[1].toFixed(1));
    }
    var shape = poly(pts, 'ah-radar-shape');
    shape.setAttribute('fill', 'rgba(56,189,248,.20)'); shape.setAttribute('stroke', '#0ea5e9'); shape.setAttribute('stroke-width', '2');
    svg.appendChild(shape);
    for (var k = 0; k < n; k++) {
      var lab = document.createElementNS(ns, 'text');
      var q3 = pt(k, R + 15);
      lab.setAttribute('x', q3[0].toFixed(1)); lab.setAttribute('y', (q3[1] + 3).toFixed(1));
      lab.setAttribute('text-anchor', 'middle'); lab.setAttribute('font-size', '9'); lab.setAttribute('fill', '#5c6880');
      lab.textContent = DIM_SHORT[dims[k].key] || dims[k].key;
      svg.appendChild(lab);
    }
    return svg;
  }

  function attachCaseDetail(box, caseId) {
    if (!box || !caseId) return null;
    injectStyle();
    if (box.querySelector && box.querySelector('.ah-root[data-case="' + caseId + '"]')) return null;
    var root = el('div', 'ah-root');
    root.setAttribute('data-case', caseId);
    var st = { disposed: false, caseId: caseId, data: null, issues: [], history: [], busy: false };

    var head = el('div', 'ah-head');
    head.appendChild(el('b', 'ah-title', '案件健康度体检'));
    head.appendChild(el('span', 'ah-sub', '10 维可解释评分 · 风险雷达 · 整改建议可转待办'));
    var tools = el('div', 'ah-tools');
    var btnCompute = el('button', 'ah-btn primary', '重新体检');
    var btnExport = el('button', 'ah-btn', '导出体检报告');
    var btnRefresh = el('button', 'ah-btn', '刷新');
    tools.appendChild(btnCompute); tools.appendChild(btnExport); tools.appendChild(btnRefresh);
    head.appendChild(tools);
    root.appendChild(head);
    var statusLine = el('div', 'ah-status', '正在加载体检结果…');
    root.appendChild(statusLine);

    var top = el('div', 'ah-top');
    var scoreCard = el('div', 'ah-scorecard');
    var scoreEl = el('div', 'ah-score', '—');
    var gradeEl = el('div', 'ah-grade', '');
    var metaEl = el('div', 'ah-empty', '');
    scoreCard.appendChild(scoreEl); scoreCard.appendChild(gradeEl); scoreCard.appendChild(metaEl);
    top.appendChild(scoreCard);
    var radarWrap = el('div', 'ah-radar');
    top.appendChild(radarWrap);
    root.appendChild(top);
    var formulaEl = el('div', 'ah-empty', '');
    root.appendChild(formulaEl);

    var dimsBox = el('div', 'ah-dims');
    root.appendChild(dimsBox);

    var secIssues = el('div', 'ah-sec');
    var isHead = el('div', 'ah-sec-h');
    isHead.appendChild(el('b', '', '问题清单与整改建议'));
    var issueBadge = el('span', 'ah-badge', '');
    isHead.appendChild(issueBadge);
    var btnAllTodo = el('button', 'ah-btn mini', '待整改项全部转待办');
    btnAllTodo.style.marginLeft = 'auto';
    isHead.appendChild(btnAllTodo);
    secIssues.appendChild(isHead);
    var issuesBox = el('div');
    issuesBox.style.display = 'flex'; issuesBox.style.flexDirection = 'column'; issuesBox.style.gap = '6px';
    secIssues.appendChild(issuesBox);
    root.appendChild(secIssues);

    var secHist = el('details', 'ah-sec');
    var sumHist = document.createElement('summary');
    sumHist.className = 'ah-sec-h'; sumHist.style.cursor = 'pointer';
    sumHist.appendChild(el('b', '', '历史体检快照'));
    secHist.appendChild(sumHist);
    var histBox = el('div'); histBox.style.display = 'flex'; histBox.style.flexDirection = 'column'; histBox.style.gap = '4px';
    secHist.appendChild(histBox);
    root.appendChild(secHist);

    function setStatus(m, c) { statusLine.textContent = m || ''; statusLine.className = 'ah-status' + (c ? ' ' + c : ''); }

    function render() {
      var d = st.data;
      if (!d) return;
      var g = String(d.grade || 'D').toLowerCase();
      scoreEl.textContent = Number(d.score || 0).toFixed(1);
      scoreEl.className = 'ah-score ' + g;
      gradeEl.textContent = '等级 ' + (d.grade || '—') + ' · ' + (d.grade_label || '') + '（满分 100）';
      metaEl.textContent = d.snapshot_id ? ('快照 ' + clip(d.snapshot_id, 16) + ' · ' + fmtTime(d.created_at || d.generated_at)) : ('计算于 ' + fmtTime(d.generated_at));
      clear(radarWrap);
      radarWrap.appendChild(radarSvg(Array.isArray(d.dims) ? d.dims : []));
      formulaEl.textContent = d.formula || '';
      clear(dimsBox);
      (d.dims || []).forEach(function (dim) {
        var box2 = el('div', 'ah-dim ' + (dim.status || ''));
        var r = el('div', 'ah-dim-top');
        r.appendChild(el('span', '', dim.name || dim.key));
        r.appendChild(el('span', 'w', '权重 ' + dim.weight + ' · ' + Number(dim.score).toFixed(1)));
        box2.appendChild(r);
        var bar = el('div', 'ah-bar'); var fill = el('i'); fill.style.width = Math.max(0, Math.min(100, Number(dim.score) || 0)) + '%'; bar.appendChild(fill); box2.appendChild(bar);
        box2.appendChild(el('div', 'ah-dim-detail', dim.detail || ''));
        dimsBox.appendChild(box2);
      });
      renderIssues();
    }

    function renderIssues() {
      clear(issuesBox);
      var arr = st.issues || [];
      var open = arr.filter(function (i) { return i.status === 'open'; }).length;
      issueBadge.textContent = '共 ' + arr.length + ' 项 · 待整改 ' + open;
      issueBadge.className = 'ah-badge ' + (open ? 'warn' : 'ok');
      if (!arr.length) { issuesBox.appendChild(el('div', 'ah-empty', '暂无问题项。')); return; }
      arr.forEach(function (it) {
        var card = el('div', 'ah-issue ' + (it.severity || '') + (it.status !== 'open' ? ' done' : ''));
        var row = el('div', 'ah-row');
        row.appendChild(el('span', 'ah-badge ' + (it.severity || 'low'), SEV[it.severity] || it.severity || ''));
        row.appendChild(el('span', 'ah-badge ' + (it.status === 'open' ? 'warn' : (it.status === 'converted' ? 'ok' : ''))), ISSUE_ST[it.status] || it.status);
        row.appendChild(el('span', 'ah-issue-title', it.title || ''));
        if (it.code) row.appendChild(el('span', 'ah-badge', it.code));
        card.appendChild(row);
        if (it.detail) card.appendChild(el('div', 'ah-issue-detail', it.detail));
        if (it.suggestion) card.appendChild(el('div', 'ah-issue-sug', '建议：' + it.suggestion));
        var ops = el('div', 'ah-row');
        if (it.status === 'open') {
          var bt = el('button', 'ah-btn mini primary', '转待办');
          bt.onclick = function () { doTodo(it.id, bt); };
          var bi = el('button', 'ah-btn mini', '忽略');
          bi.onclick = function () { doIgnore(it.id, bi); };
          ops.appendChild(bt); ops.appendChild(bi);
        } else if (it.status === 'converted') {
          ops.appendChild(el('span', 'ah-badge ok', '待办：' + clip(it.todo_id || '', 24)));
        } else if (it.status === 'ignored') {
          var br = el('button', 'ah-btn mini', '恢复');
          br.onclick = function () { doReopen(it.id, br); };
          ops.appendChild(br);
        }
        if (Array.isArray(it.refs) && it.refs.length) {
          it.refs.slice(0, 3).forEach(function (r) { ops.appendChild(el('span', 'ah-ref', clip(r, 34))); });
        }
        if (ops.childNodes.length) card.appendChild(ops);
        issuesBox.appendChild(card);
      });
    }

    function renderHistory() {
      clear(histBox);
      if (!st.history.length) { histBox.appendChild(el('div', 'ah-empty', '暂无历史快照')); return; }
      st.history.forEach(function (h) {
        var row = el('div', 'ah-hist-row');
        row.appendChild(el('span', 'ah-badge', '得分 ' + Number(h.score || 0).toFixed(1) + '（' + (h.grade || '') + '）'));
        row.appendChild(el('span', '', fmtTime(h.created_at)));
        row.appendChild(el('span', 'ah-empty', clip(h.id, 22)));
        var bv = el('button', 'ah-btn mini', '查看');
        bv.onclick = async function () {
          var r = await callAction('case.health.get', { case_id: caseId, snapshot_id: h.id });
          if (r && r.ok) { st.data = r; if (Array.isArray(r.issues)) st.issues = r.issues; render(); setStatus('已加载历史快照 ' + h.id, 'ok'); }
          else setStatus('读取失败：' + ((r && r.message) || ''), 'err');
        };
        var bd = el('button', 'ah-btn mini danger', '删除');
        bd.onclick = async function () {
          if (!window.confirm('删除该体检快照？（不影响当前实时数据）')) return;
          var r = await callAction('case.health.delete', { snapshot_id: h.id });
          if (r && r.ok) { setStatus('快照已删除', 'ok'); loadHistory(); } else setStatus('删除失败：' + ((r && r.message) || ''), 'err');
        };
        row.appendChild(bv); row.appendChild(bd);
        histBox.appendChild(row);
      });
    }

    async function doTodo(issueId, btn) {
      if (btn) btn.disabled = true;
      var r = await callAction('case.health.todo', { issue_id: issueId });
      if (r && r.ok) {
        var items = Array.isArray(r.items) ? r.items : [];
        var tid = items.length ? items[0].todo_id : r.todo_id;
        setStatus('已转为待办：' + (tid || ''), 'ok');
        await load(true);
      } else { if (btn) btn.disabled = false; setStatus('转待办失败：' + ((r && r.message) || '未知错误'), 'err'); }
    }
    async function doTodoAll() {
      btnAllTodo.disabled = true;
      var r = await callAction('case.health.todo', { case_id: caseId, all: true });
      btnAllTodo.disabled = false;
      if (r && r.ok) { setStatus('已创建 ' + (r.created || 0) + ' 条整改待办', 'ok'); await load(true); }
      else setStatus('批量转待办失败：' + ((r && r.message) || '未知错误'), 'err');
    }
    async function doIgnore(id, btn) {
      btn.disabled = true;
      var r = await callAction('case.health.ignore', { issue_id: id, note: '人工忽略' });
      if (r && r.ok) { setStatus('已忽略该问题项', 'ok'); await load(true); }
      else { btn.disabled = false; setStatus('操作失败：' + ((r && r.message) || ''), 'err'); }
    }
    async function doReopen(id, btn) {
      btn.disabled = true;
      var r = await callAction('case.health.reopen', { issue_id: id });
      if (r && r.ok) { setStatus('已恢复为待整改', 'ok'); await load(true); }
      else { btn.disabled = false; setStatus('操作失败：' + ((r && r.message) || ''), 'err'); }
    }
    async function loadHistory() {
      var h = await callAction('case.health.history', { case_id: caseId, limit: 12 });
      st.history = (h && h.ok && Array.isArray(h.history)) ? h.history : [];
      renderHistory();
    }
    async function load(keepMsg) {
      if (st.disposed) return;
      if (!keepMsg) setStatus('正在计算/读取体检结果…', '');
      var r = await callAction('case.health.get', { case_id: caseId });
      if (st.disposed) return;
      if (!r || !r.ok) { setStatus('加载失败：' + ((r && r.message) || '未知错误'), 'err'); return; }
      st.data = r;
      st.issues = Array.isArray(r.issues) ? r.issues : [];
      render();
      loadHistory();
      if (!keepMsg) setStatus('已加载体检结果（' + (r.from_snapshot ? '最近快照' : '实时计算') + '）', 'ok');
    }
    async function compute() {
      if (st.busy) return;
      st.busy = true; btnCompute.disabled = true;
      setStatus('正在体检并持久化快照…', '');
      var r = await callAction('case.health.compute', { case_id: caseId });
      if (st.disposed) return;
      st.busy = false; btnCompute.disabled = false;
      if (r && r.ok) { st.data = r; st.issues = r.issues || []; render(); loadHistory(); setStatus('体检完成：得分 ' + Number(r.score).toFixed(1) + '（' + r.grade + ' · ' + r.grade_label + '）', 'ok'); }
      else setStatus('体检失败：' + ((r && r.message) || '未知错误'), 'err');
    }
    async function exportReport() {
      setStatus('正在生成体检报告…', '');
      var r = await callAction('case.health.export', { case_id: caseId });
      if (r && r.ok) {
        downloadText(r.filename || 'health_report.md', r.content || '');
        setStatus('已导出：' + r.filename + (r.path ? '（' + r.path + '）' : ''), 'ok');
        if (st.data) { st.data.score = st.data.score; }
        load(true);
      } else setStatus('导出失败：' + ((r && r.message) || '未知错误'), 'err');
    }

    btnCompute.onclick = compute;
    btnRefresh.onclick = function () { load(false); };
    btnExport.onclick = exportReport;
    btnAllTodo.onclick = doTodoAll;
    box.appendChild(root);
    load(false).catch(function (e) { setStatus('初始化失败：' + (e && e.message ? e.message : String(e)), 'err'); });
    if (typeof xregisterDetailCleanup === 'function') xregisterDetailCleanup(function () { st.disposed = true; });
    return root;
  }

  window.XzHealth = { attachCaseDetail: attachCaseDetail, state: function () { return { stylesInjected: injected }; } };
})();
