/* innov_sandbox.js - 犀照「智能假设推演 / 时空沙盘」前端面板（双端同源）
 * 挂载：案件详情「智能研判」Tab → window.XzSandbox.attachCaseDetail(box, caseId)
 * 后端动作：case.sandbox.suggest / evaluate / runs / get / compare / export / delete / save / scenarios
 */
(function () {
  'use strict';
  if (window.XzSandbox && window.XzSandbox.attachCaseDetail) return;
  var STYLE_ID = 'xzSandboxStyle';
  var injected = false;
  var VERDICT = { consistent: '高度一致', partial: '部分一致', contradicted: '存在明显矛盾', insufficient: '材料不足' };
  var CHK_ST = { support: '支持', refute: '反对', unknown: '未知' };

  function injectStyle() {
    if (injected) return;
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style'); s.id = STYLE_ID;
    s.textContent = [
      '.sb-root{margin:6px 0 4px;border:1px solid rgba(74,222,128,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,253,250,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.sb-root *{box-sizing:border-box}',
      '.sb-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.sb-title{font-size:14px;font-weight:700}',
      '.sb-sub{font-size:10.5px;color:#7a879f}',
      '.sb-tools{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}',
      '.sb-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.sb-btn:hover{border-color:rgba(52,211,153,.6);color:#1e7d4f;background:rgba(74,222,128,.07)}',
      '.sb-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.sb-btn.primary{background:linear-gradient(120deg,#10b981,#38bdf8);border-color:transparent;color:#fff;font-weight:700}',
      '.sb-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.sb-btn.danger{color:#a32857;border-color:rgba(255,93,162,.35)}',
      '.sb-form{display:grid;grid-template-columns:repeat(auto-fill,minmax(170px,1fr));gap:7px 9px;border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 10px}',
      '.sb-form label{display:flex;flex-direction:column;gap:3px;font-size:10.5px;color:#5c6880}',
      '.sb-form input[type=text],.sb-form input[type=time],.sb-form select,.sb-form textarea{width:100%;height:28px;border:1px solid rgba(23,38,74,.14);border-radius:7px;padding:0 7px;font-family:inherit;font-size:11px;color:#1b2436;background:#fff;outline:none}',
      '.sb-form textarea{height:46px;padding:5px 7px;resize:vertical}',
      '.sb-form input:focus,.sb-form select:focus,.sb-form textarea:focus{border-color:rgba(16,185,129,.55);box-shadow:0 0 0 2px rgba(16,185,129,.1)}',
      '.sb-form .sb-check{flex-direction:row;align-items:center;gap:5px;padding-top:16px;cursor:pointer}',
      '.sb-form .sb-wide{grid-column:1/-1}',
      '.sb-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.sb-status.err{color:#a32857}.sb-status.ok{color:#1e7d4f}',
      '.sb-result{border:1px solid rgba(23,38,74,.08);border-radius:12px;background:#fff;padding:10px 11px;display:flex;flex-direction:column;gap:8px}',
      '.sb-scorehead{display:flex;align-items:center;gap:10px;flex-wrap:wrap}',
      '.sb-score{font-size:30px;font-weight:800;color:#0f766e;line-height:1}',
      '.sb-verdict{font-size:11px;font-weight:700;padding:2px 9px;border-radius:8px;border:1px solid transparent}',
      '.sb-verdict.consistent{background:rgba(74,222,128,.16);border-color:rgba(74,222,128,.45);color:#1e7d4f}',
      '.sb-verdict.partial{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.sb-verdict.contradicted{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.sb-verdict.insufficient{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.sb-formula{font-size:10px;color:#7a879f}',
      '.sb-checks{display:flex;gap:5px;flex-wrap:wrap}',
      '.sb-check-chip{font-size:10px;padding:2px 8px;border-radius:7px;border:1px solid rgba(23,38,74,.1);background:rgba(23,38,74,.04);color:#44506a}',
      '.sb-check-chip.support{background:rgba(74,222,128,.12);border-color:rgba(74,222,128,.35);color:#1e7d4f}',
      '.sb-check-chip.refute{background:rgba(255,93,162,.1);border-color:rgba(255,93,162,.3);color:#a32857}',
      '.sb-check-chip.unknown{background:rgba(255,196,102,.14);border-color:rgba(255,196,102,.4);color:#8a6415}',
      '.sb-grid2{display:grid;grid-template-columns:repeat(auto-fit,minmax(240px,1fr));gap:8px}',
      '.sb-sec{border:1px solid rgba(23,38,74,.08);border-radius:10px;background:rgba(248,250,253,.85);padding:8px 9px;display:flex;flex-direction:column;gap:5px}',
      '.sb-sec h4{margin:0;font-size:11.5px;color:#33405c;display:flex;align-items:center;gap:5px}',
      '.sb-badge{font-size:9.5px;font-weight:700;padding:1px 6px;border-radius:6px;border:1px solid rgba(23,38,74,.1);background:rgba(23,38,74,.05);color:#5c6880}',
      '.sb-badge.support{background:rgba(74,222,128,.14);color:#1e7d4f;border-color:rgba(74,222,128,.35)}',
      '.sb-badge.refute{background:rgba(255,93,162,.12);color:#a32857;border-color:rgba(255,93,162,.35)}',
      '.sb-badge.unknown{background:rgba(255,196,102,.18);color:#8a6415;border-color:rgba(255,196,102,.45)}',
      '.sb-item{font-size:10.5px;color:#44506a;border-left:2px solid rgba(23,38,74,.12);padding-left:7px;word-break:break-word;line-height:1.55}',
      '.sb-item b{color:#1b2436}',
      '.sb-item .ref{font-size:9px;color:#4a53c0;background:rgba(124,92,255,.06);border-radius:5px;padding:0 4px;margin-left:4px}',
      '.sb-list{display:flex;flex-direction:column;gap:5px;max-height:200px;overflow:auto}',
      '.sb-timeline{display:flex;flex-direction:column;gap:3px;max-height:180px;overflow:auto}',
      '.sb-tl{display:flex;gap:6px;align-items:baseline;font-size:10px;color:#5c6880;padding:2px 4px;border-radius:5px}',
      '.sb-tl.relevant{background:rgba(74,222,128,.1);color:#14532d}',
      '.sb-tl .t{font-family:monospace;color:#7a879f;white-space:nowrap}',
      '.sb-tl .k{font-weight:700;white-space:nowrap}',
      '.sb-spatial{display:flex;gap:5px;flex-wrap:wrap}',
      '.sb-hist-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap;font-size:10.5px;border:1px dashed rgba(23,38,74,.1);border-radius:7px;padding:4px 7px}',
      '.sb-cmp-table{width:100%;border-collapse:collapse;font-size:10.5px}',
      '.sb-cmp-table th,.sb-cmp-table td{border:1px solid rgba(23,38,74,.08);padding:3px 6px;text-align:left;vertical-align:top}',
      '.sb-cmp-table th{background:rgba(23,38,74,.04);color:#44506a;font-weight:600}',
      '.sb-cmp-table tr.changed td{background:rgba(255,196,102,.08)}',
      '.sb-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.sb-suggest-edit{font-size:9.5px;color:#7a879f}'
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
      var a = document.createElement('a'); a.href = URL.createObjectURL(blob); a.download = filename || 'sandbox_report.md';
      document.body.appendChild(a); a.click();
      setTimeout(function () { try { URL.revokeObjectURL(a.href); a.remove(); } catch (e) {} }, 1200);
    } catch (e) {}
  }

  function attachCaseDetail(box, caseId) {
    if (!box || !caseId) return null;
    injectStyle();
    if (box.querySelector && box.querySelector('.sb-root[data-case="' + caseId + '"]')) return null;
    var root = el('div', 'sb-root'); root.setAttribute('data-case', caseId);
    var st = { disposed: false, caseId: caseId, run: null, runs: [], busy: false, suggest: { suspects: [], times: [], locations: [] } };

    var head = el('div', 'sb-head');
    head.appendChild(el('b', 'sb-title', '智能假设推演 / 时空沙盘'));
    head.appendChild(el('span', 'sb-sub', '嫌疑人/时间/地点/人数/内外应/交通/工具 → 支持·反对·未知证据 + 一致性评分 + 补查清单'));
    var tools = el('div', 'sb-tools');
    var btnRefresh = el('button', 'sb-btn', '刷新历史');
    tools.appendChild(btnRefresh);
    head.appendChild(tools);
    root.appendChild(head);
    var statusLine = el('div', 'sb-status', '准备就绪：填写假设变量后点击「开始推演」');
    root.appendChild(statusLine);

    /* 表单 */
    var form = el('div', 'sb-form');
    function field(labelText, node, cls) { var l = el('label', cls || ''); l.appendChild(el('span', '', labelText)); l.appendChild(node); form.appendChild(l); return l; }
    var fName = document.createElement('input'); fName.type = 'text'; fName.placeholder = '如：多人内应夜间盗窃';
    field('场景名称', fName);
    var fSuspect = document.createElement('input'); fSuspect.type = 'text'; fSuspect.setAttribute('list', 'sbSuspectList'); fSuspect.placeholder = '选择或输入嫌疑人';
    var dlS = document.createElement('datalist'); dlS.id = 'sbSuspectList'; fSuspect.appendChild(dlS);
    field('嫌疑人', fSuspect);
    var fTime = document.createElement('input'); fTime.type = 'time';
    field('进入时间', fTime);
    var fLoc = document.createElement('input'); fLoc.type = 'text'; fLoc.setAttribute('list', 'sbLocList'); fLoc.placeholder = '如：滨江路88号仓库';
    var dlL = document.createElement('datalist'); dlL.id = 'sbLocList'; fLoc.appendChild(dlL);
    field('地点', fLoc);
    var fTransport = document.createElement('input'); fTransport.type = 'text'; fTransport.placeholder = '如：面包车 / 电动车';
    field('交通工具', fTransport);
    var fTools = document.createElement('input'); fTools.type = 'text'; fTools.placeholder = '如：撬锁 / 翻窗';
    field('工具/手法', fTools);
    var fAcc = document.createElement('select');
    [['1', '单独作案（1人）'], ['2', '两人以上作案'], ['3', '三人以上团伙']].forEach(function (p) { var o = document.createElement('option'); o.value = p[0]; o.textContent = p[1]; fAcc.appendChild(o); });
    field('作案人数假设', fAcc);
    var fInsider = document.createElement('input'); fInsider.type = 'checkbox';
    field('内部人员/内应', fInsider, 'sb-check');
    var fHyp = document.createElement('textarea'); fHyp.placeholder = '用一句话描述假设（可选）'; fHyp.className = '';
    field('假设描述', fHyp, 'sb-wide');
    var btnRow = el('div'); btnRow.className = 'sb-wide'; btnRow.style.display = 'flex'; btnRow.style.gap = '6px'; btnRow.style.flexWrap = 'wrap';
    var btnRun = el('button', 'sb-btn primary', '开始推演（保存方案）');
    var btnReset = el('button', 'sb-btn', '重置');
    btnRow.appendChild(btnRun); btnRow.appendChild(btnReset); form.appendChild(btnRow);
    root.appendChild(form);

    /* 结果区 */
    var resultBox = el('div', 'sb-result'); resultBox.style.display = 'none';
    root.appendChild(resultBox);

    /* 历史/对比 */
    var secHist = el('div', 'sb-sec');
    var hHead = el('h4'); hHead.appendChild(el('span', '', '历史推演 / 方案对比')); var hCount = el('span', 'sb-badge', '0'); hHead.appendChild(hCount); secHist.appendChild(hHead);
    var cmpRow = el('div'); cmpRow.style.display = 'flex'; cmpRow.style.gap = '6px'; cmpRow.style.flexWrap = 'wrap'; cmpRow.style.alignItems = 'center';
    var selA = document.createElement('select'); selA.className = 'sb-btn mini'; selA.style.maxWidth = '190px';
    var selB = document.createElement('select'); selB.className = 'sb-btn mini'; selB.style.maxWidth = '190px';
    var btnCmp = el('button', 'sb-btn mini primary', '对比方案');
    cmpRow.appendChild(document.createTextNode('方案A')); cmpRow.appendChild(selA); cmpRow.appendChild(document.createTextNode('方案B')); cmpRow.appendChild(selB); cmpRow.appendChild(btnCmp);
    secHist.appendChild(cmpRow);
    var cmpBox = el('div'); cmpBox.style.display = 'none'; secHist.appendChild(cmpBox);
    var runsBox = el('div'); runsBox.style.display = 'flex'; runsBox.style.flexDirection = 'column'; runsBox.style.gap = '4px';
    secHist.appendChild(runsBox);
    root.appendChild(secHist);

    function setStatus(m, c) { statusLine.textContent = m || ''; statusLine.className = 'sb-status' + (c ? ' ' + c : ''); }

    function refChips(refs) {
      var w = el('span');
      (refs || []).forEach(function (r) {
        if (!r || !r.id) return;
        var sp = el('span', 'ref', (r.kind || 'ref') + ':' + clip(r.id, 18));
        sp.title = (r.kind || '') + ' / ' + (r.id || '');
        w.appendChild(sp);
      });
      return w;
    }

    function renderRun(r) {
      st.run = r;
      resultBox.style.display = 'flex';
      clear(resultBox);
      var sh = el('div', 'sb-scorehead');
      sh.appendChild(el('div', 'sb-score', Number(r.consistency || 0).toFixed(1)));
      var vb = el('span', 'sb-verdict ' + (r.verdict || 'insufficient'), (VERDICT[r.verdict] || r.verdict_label || '—'));
      sh.appendChild(vb);
      sh.appendChild(el('span', 'sb-badge', r.name || '（未命名场景）'));
      sh.appendChild(el('span', 'sb-sub', (r.created_at ? fmtTime(r.created_at) + ' · ' : '') + 'run ' + clip(r.run_id || r.id || '', 18)));
      var bExp = el('button', 'sb-btn mini', '导出报告'); bExp.style.marginLeft = 'auto';
      bExp.onclick = function () { exportRun(r.run_id || r.id); };
      sh.appendChild(bExp);
      resultBox.appendChild(sh);
      var summary = r.summary || {};
      resultBox.appendChild(el('div', 'sb-formula', '评分公式：支持权重 ' + (summary.support_weight != null ? summary.support_weight : '?') + ' ｜ 反对权重 ' + (summary.refute_weight != null ? summary.refute_weight : '?') + ' ｜ 支持 ' + (summary.support_count || 0) + ' / 反对 ' + (summary.refute_count || 0) + ' / 缺口 ' + (summary.missing_count != null ? summary.missing_count : 0) + '；一致性 = 100×支持权重 / (支持权重 + 反对权重×1.4 + 缺口数×0.5 + 0.5)'));
      /* 检查项 */
      var cw = el('div', 'sb-checks');
      (r.checks || []).forEach(function (c) {
        var sp = el('span', 'sb-check-chip ' + (c.status || 'unknown'), (c.title || c.key) + '：' + (CHK_ST[c.status] || c.status || ''));
        sp.title = c.summary || '';
        cw.appendChild(sp);
      });
      resultBox.appendChild(cw);
      /* 支持/反对/未知/补查 */
      var grid = el('div', 'sb-grid2');
      function itemList(title, arr, cls, emptyText) {
        var sec = el('div', 'sb-sec');
        var h = el('h4'); h.appendChild(el('span', '', title)); h.appendChild(el('span', 'sb-badge ' + cls, String((arr || []).length))); sec.appendChild(h);
        if (!arr || !arr.length) { sec.appendChild(el('div', 'sb-empty', emptyText)); return sec; }
        var list = el('div', 'sb-list');
        arr.forEach(function (it) {
          var d = el('div', 'sb-item');
          var b = el('b', '', it.title || it.check || '');
          d.appendChild(b);
          if (it.weight != null && cls !== 'unknown') d.appendChild(document.createTextNode('（权重 ' + it.weight + '）'));
          d.appendChild(document.createTextNode('：' + clip(it.detail || '', 220)));
          if (it.suggestion) d.appendChild(document.createTextNode(' 建议：' + it.suggestion));
          if (it.refs && it.refs.length) d.appendChild(refChips(it.refs));
          list.appendChild(d);
        });
        sec.appendChild(list);
        return sec;
      }
      grid.appendChild(itemList('支持证据', r.support, 'support', '暂无支持证据'));
      grid.appendChild(itemList('反对/矛盾证据', r.refute, 'refute', '暂无反对或矛盾证据'));
      grid.appendChild(itemList('未知与需要补查项', r.missing && r.missing.length ? r.missing : r.unknown, 'unknown', '暂无缺口'));
      resultBox.appendChild(grid);
      /* 时空可视化数据 */
      var grid2 = el('div', 'sb-grid2');
      var tlSec = el('div', 'sb-sec');
      var th = el('h4'); th.appendChild(el('span', '', '时空时间线（高亮=与假设时间/地点/嫌疑人相关）')); th.appendChild(el('span', 'sb-badge', String((r.timeline || []).length))); tlSec.appendChild(th);
      var tl = el('div', 'sb-timeline');
      if (!r.timeline || !r.timeline.length) tl.appendChild(el('div', 'sb-empty', '暂无时间线数据'));
      else (r.timeline || []).forEach(function (it) {
        var d = el('div', 'sb-tl' + (it.relevant ? ' relevant' : ''));
        d.appendChild(el('span', 't', clip(it.at || '时间未知', 19)));
        d.appendChild(el('span', 'k', clip(it.title || it.kind || '事件', 28)));
        d.appendChild(el('span', '', clip(it.detail || '', 46)));
        tl.appendChild(d);
      });
      tlSec.appendChild(tl);
      grid2.appendChild(tlSec);
      var spSec = el('div', 'sb-sec');
      var sph = el('h4'); sph.appendChild(el('span', '', '现场空间标注')); var sp = r.spatial || {};
      sph.appendChild(el('span', 'sb-badge', '标注 ' + (sp.annotation_total != null ? sp.annotation_total : 0) + ' · 相关 ' + (sp.relevant_count != null ? sp.relevant_count : 0))); spSec.appendChild(sph);
      var spw = el('div', 'sb-spatial');
      var anns = Array.isArray(sp.annotations) ? sp.annotations : [];
      if (!anns.length) spw.appendChild(el('div', 'sb-empty', '本案暂无现场标注'));
      anns.slice(0, 12).forEach(function (a) {
        var spn = el('span', 'sb-check-chip ' + (a.relevant ? 'support' : ''), (a.kind || '标注') + ' · ' + clip(a.label || '', 22));
        spn.title = (a.note || '') + (a.observed_at ? ' / ' + a.observed_at : '') + ' / 坐标 (' + a.x + ',' + a.y + ',' + a.z + ')';
        spw.appendChild(spn);
      });
      spSec.appendChild(spw);
      if (sp.focus_location) spSec.appendChild(el('div', 'sb-formula', '假设地点：' + sp.focus_location + ' ｜ 监控事件 ' + (sp.surveil_events || 0) + ' 条 ｜ 车牌 ' + (sp.plates || 0) + ' 条'));
      grid2.appendChild(spSec);
      resultBox.appendChild(grid2);
    }

    async function exportRun(runId) {
      setStatus('正在导出推演报告…', '');
      var r = await callAction('case.sandbox.export', { run_id: runId });
      if (r && r.ok) { downloadText(r.filename || 'sandbox_report.md', r.content || ''); setStatus('已导出：' + r.filename + (r.path ? '（' + r.path + '）' : ''), 'ok'); }
      else setStatus('导出失败：' + ((r && r.message) || '未知错误'), 'err');
    }

    async function doEvaluate() {
      if (st.busy) return;
      st.busy = true; btnRun.disabled = true;
      setStatus('正在基于真实证据/标注/监控/笔录/矛盾进行推演…', '');
      var args = {
        case_id: caseId, name: fName.value.trim(), suspect: fSuspect.value.trim(),
        entry_time: fTime.value, location: fLoc.value.trim(),
        hypothesis: fHyp.value.trim(),
        variables: {
          accomplices: parseInt(fAcc.value, 10) || 1, insider: !!fInsider.checked,
          transport: fTransport.value.trim(), tools: fTools.value.trim()
        }
      };
      var r = await callAction('case.sandbox.evaluate', args);
      st.busy = false; btnRun.disabled = false;
      if (st.disposed) return;
      if (r && r.ok) {
        renderRun(r);
        setStatus('推演完成：一致性 ' + Number(r.consistency || 0).toFixed(1) + '（' + (r.verdict_label || '') + '），已保存方案与记录', 'ok');
        await loadRuns();
      } else setStatus('推演失败：' + ((r && r.message) || '未知错误'), 'err');
    }

    async function loadRuns() {
      var r = await callAction('case.sandbox.runs', { case_id: caseId, limit: 30 });
      st.runs = (r && r.ok && Array.isArray(r.runs)) ? r.runs : [];
      hCount.textContent = String(st.runs.length);
      clear(runsBox); clear(selA); clear(selB);
      if (!st.runs.length) { runsBox.appendChild(el('div', 'sb-empty', '暂无历史推演记录')); return; }
      function opt(run) { var o = document.createElement('option'); o.value = run.id; o.textContent = clip(run.name || run.id, 20) + ' · ' + Number(run.consistency || 0).toFixed(1) + '分'; return o; }
      var a0 = document.createElement('option'); a0.value = ''; a0.textContent = '选择方案A'; selA.appendChild(a0);
      var b0 = document.createElement('option'); b0.value = ''; b0.textContent = '选择方案B'; selB.appendChild(b0);
      st.runs.forEach(function (run, idx) {
        selA.appendChild(opt(run)); selB.appendChild(opt(run));
        var row = el('div', 'sb-hist-row');
        row.appendChild(el('span', 'sb-badge ' + (run.verdict || ''), VERDICT[run.verdict] || run.verdict || ''));
        row.appendChild(el('span', 'sb-badge', '一致性 ' + Number(run.consistency || 0).toFixed(1)));
        row.appendChild(el('span', '', clip(run.name || '', 28)));
        row.appendChild(el('span', 'sb-sub', fmtTime(run.created_at)));
        var bv = el('button', 'sb-btn mini', '查看');
        bv.onclick = function () { loadRun(run.id); };
        var be = el('button', 'sb-btn mini', '导出');
        be.onclick = function () { exportRun(run.id); };
        var bd = el('button', 'sb-btn mini danger', '删除');
        bd.onclick = function () { delRun(run.id, bd); };
        row.appendChild(bv); row.appendChild(be); row.appendChild(bd);
        runsBox.appendChild(row);
        if (idx === 1) selB.value = run.id;
      });
    }
    async function loadRun(id) {
      var r = await callAction('case.sandbox.get', { run_id: id });
      if (r && r.ok) { r.run_id = r.id; renderRun(r); setStatus('已加载历史推演：' + (r.name || id), 'ok'); }
      else setStatus('读取失败：' + ((r && r.message) || ''), 'err');
    }
    async function delRun(id, btn) {
      if (!window.confirm('删除该推演记录？')) return;
      btn.disabled = true;
      var r = await callAction('case.sandbox.delete', { run_id: id });
      if (r && r.ok) { setStatus('推演记录已删除', 'ok'); await loadRuns(); }
      else { btn.disabled = false; setStatus('删除失败：' + ((r && r.message) || ''), 'err'); }
    }
    async function doCompare() {
      var a = selA.value, b = selB.value;
      if (!a || !b) { setStatus('请选择两个方案进行对比', 'err'); return; }
      if (a === b) { setStatus('请选择两个不同的方案', 'err'); return; }
      setStatus('正在对比两个方案…', '');
      var r = await callAction('case.sandbox.compare', { run_a: a, run_b: b });
      if (!r || !r.ok) { setStatus('对比失败：' + ((r && r.message) || ''), 'err'); return; }
      cmpBox.style.display = 'block'; clear(cmpBox);
      var top = el('div', 'sb-formula');
      top.textContent = '方案A：' + r.run_a.name + '（' + Number(r.run_a.consistency).toFixed(1) + '，' + (VERDICT[r.run_a.verdict] || '') + '）  方案B：' + r.run_b.name + '（' + Number(r.run_b.consistency).toFixed(1) + '，' + (VERDICT[r.run_b.verdict] || '') + '）  差值 ' + (r.delta > 0 ? '+' : '') + Number(r.delta).toFixed(1) + ' → ' + r.conclusion;
      cmpBox.appendChild(top);
      var table = el('table', 'sb-cmp-table');
      table.innerHTML = '<thead><tr><th>检查项</th><th>方案A</th><th>方案B</th><th>变化</th></tr></thead><tbody></tbody>';
      var tb = table.querySelector('tbody');
      (r.rows || []).forEach(function (row) {
        var tr = el('tr', row.changed ? 'changed' : '');
        tr.appendChild(el('td', '', row.title || row.key));
        tr.appendChild(el('td', '', (CHK_ST[row.a_status] || row.a_status || '—') + '：' + clip(row.a_summary || '', 30)));
        tr.appendChild(el('td', '', (CHK_ST[row.b_status] || row.b_status || '—') + '：' + clip(row.b_summary || '', 30)));
        tr.appendChild(el('td', '', row.changed ? '有变化' : '一致'));
        tb.appendChild(tr);
      });
      cmpBox.appendChild(table);
      setStatus('方案对比完成', 'ok');
    }

    async function loadSuggest() {
      var r = await callAction('case.sandbox.suggest', { case_id: caseId });
      if (!r || !r.ok) return;
      st.suggest = r;
      clear(dlS); clear(dlL);
      (r.suspects || []).forEach(function (s) { var o = document.createElement('option'); o.value = s.name; o.label = s.name + (s.role ? '（' + s.role + '）' : ''); dlS.appendChild(o); });
      (r.locations || []).forEach(function (l) { var o = document.createElement('option'); o.value = l; dlL.appendChild(o); });
      if (!fSuspect.value && r.suspects && r.suspects.length) fSuspect.value = r.suspects[0].name;
      if (!fLoc.value && r.locations && r.locations.length) fLoc.value = r.locations[0];
      if (!fTime.value && r.times && r.times.length) fTime.value = r.times[r.times.length - 1];
      var tip = form.querySelector('.sb-suggest-edit');
      if (!tip) { tip = el('div', 'sb-suggest-edit sb-wide', ''); form.appendChild(tip); }
      tip.textContent = '候选来自本案真实数据：嫌疑人 ' + ((r.suspects || []).map(function (s) { return s.name; }).join('、') || '无') + '；时间候选 ' + ((r.times || []).join(' ') || '无');
    }

    btnRun.onclick = doEvaluate;
    btnReset.onclick = function () { fName.value = ''; fHyp.value = ''; fTransport.value = ''; fTools.value = ''; fInsider.checked = false; fAcc.value = '1'; };
    btnCmp.onclick = doCompare;
    btnRefresh.onclick = function () { loadRuns(); loadSuggest(); };
    box.appendChild(root);
    (async function init() {
      await loadSuggest();
      await loadRuns();
    })().catch(function (e) { setStatus('初始化失败：' + (e && e.message ? e.message : String(e)), 'err'); });
    if (typeof xregisterDetailCleanup === 'function') xregisterDetailCleanup(function () { st.disposed = true; });
    return root;
  }

  window.XzSandbox = { attachCaseDetail: attachCaseDetail, state: function () { return { stylesInjected: injected }; } };
})();
