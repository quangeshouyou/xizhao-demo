/* innov_link.js - 犀照「跨案件串并 / 并案发现」前端面板（双端同源）
 * 挂载：案件详情「智能研判」Tab → window.XzLink.attachCaseDetail(box, caseId)
 * 后端动作：case.link.scan / candidates / get / confirm / reject / reopen / merge_task / report / delete / scans
 */
(function () {
  'use strict';
  if (window.XzLink && window.XzLink.attachCaseDetail) return;
  var STYLE_ID = 'xzLinkStyle';
  var injected = false;
  var ST_LABEL = { pending: '待审核', confirmed: '已确认并案线索', rejected: '已驳回' };
  var TYPE_LABEL = { id_no: '身份证号', phone: '电话', bank: '银行卡', account: '资金账户', plate: '车牌', person: '人员', place: '地点', evhash: '证据哈希', method: '手法', amount: '金额', vehicle: '车辆', entity: '实体' };

  function injectStyle() {
    if (injected) return;
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.lk-root{margin:6px 0 4px;border:1px solid rgba(255,127,178,.32);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(253,248,251,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.lk-root *{box-sizing:border-box}',
      '.lk-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.lk-title{font-size:14px;font-weight:700}',
      '.lk-sub{font-size:10.5px;color:#7a879f}',
      '.lk-tools{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}',
      '.lk-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.lk-btn:hover{border-color:rgba(255,93,162,.55);color:#a32857;background:rgba(255,93,162,.05)}',
      '.lk-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.lk-btn.primary{background:linear-gradient(120deg,#ff5da2,#7c5cff);border-color:transparent;color:#fff;font-weight:700}',
      '.lk-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.lk-btn.danger{color:#a32857;border-color:rgba(255,93,162,.35)}',
      '.lk-tabs{display:flex;gap:5px;flex-wrap:wrap}',
      '.lk-tab{height:25px;font-size:10.5px;padding:0 9px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#5c6880;cursor:pointer;font-family:inherit}',
      '.lk-tab.on{background:rgba(255,93,162,.12);border-color:rgba(255,93,162,.4);color:#a32857;font-weight:700}',
      '.lk-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.lk-status.err{color:#a32857}.lk-status.ok{color:#1e7d4f}',
      '.lk-list{display:flex;flex-direction:column;gap:8px}',
      '.lk-card{border:1px solid rgba(23,38,74,.09);border-left:3px solid #f5b64b;border-radius:10px;background:#fff;padding:9px 10px;display:flex;flex-direction:column;gap:6px}',
      '.lk-card.confirmed{border-left-color:#34d399;background:rgba(74,222,128,.025)}',
      '.lk-card.rejected{border-left-color:#94a3b8;opacity:.72}',
      '.lk-pair{display:flex;align-items:center;gap:6px;flex-wrap:wrap;font-size:11.5px;font-weight:700}',
      '.lk-pair span.vs{color:#ff5da2;font-weight:800}',
      '.lk-meta{display:flex;align-items:center;gap:6px;flex-wrap:wrap;font-size:10.5px;color:#5c6880}',
      '.lk-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.lk-badge.pending{background:rgba(255,196,102,.18);border-color:rgba(255,196,102,.45);color:#8a6415}',
      '.lk-badge.confirmed{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.lk-badge.rejected{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.lk-scorebar{flex:1;min-width:80px;height:6px;border-radius:4px;background:rgba(23,38,74,.08);overflow:hidden;max-width:200px}',
      '.lk-scorebar i{display:block;height:100%;background:linear-gradient(90deg,#ff5da2,#7c5cff,#38bdf8)}',
      '.lk-reasons{display:flex;gap:5px;flex-wrap:wrap}',
      '.lk-reason{font-size:10px;padding:2px 7px;border-radius:6px;background:rgba(255,93,162,.07);border:1px solid rgba(255,93,162,.2);color:#8a3f62}',
      '.lk-shared{display:flex;gap:5px;flex-wrap:wrap}',
      '.lk-shared span{font-size:9.5px;padding:1px 6px;border-radius:6px;background:rgba(23,38,74,.045);border:1px solid rgba(23,38,74,.08);color:#51607a}',
      '.lk-refs{display:flex;gap:4px;flex-wrap:wrap}',
      '.lk-ref{font-size:9.5px;padding:1px 6px;border-radius:6px;border:1px solid rgba(124,92,255,.22);background:rgba(124,92,255,.05);color:#4a53c0;max-width:220px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}',
      '.lk-summary{font-size:10.5px;color:#44506a;background:rgba(247,249,253,.9);border-radius:7px;padding:5px 8px;word-break:break-word}',
      '.lk-ops{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.lk-empty{font-size:11px;color:#8b96ab;padding:6px 2px}',
      '.lk-note{font-size:10px;color:#8a6415;background:rgba(255,196,102,.12);border-radius:6px;padding:2px 6px}'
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
      var a = document.createElement('a'); a.href = URL.createObjectURL(blob); a.download = filename || 'link_report.md';
      document.body.appendChild(a); a.click();
      setTimeout(function () { try { URL.revokeObjectURL(a.href); a.remove(); } catch (e) {} }, 1200);
    } catch (e) {}
  }

  function attachCaseDetail(box, caseId) {
    if (!box || !caseId) return null;
    injectStyle();
    if (box.querySelector && box.querySelector('.lk-root[data-case="' + caseId + '"]')) return null;
    var root = el('div', 'lk-root');
    root.setAttribute('data-case', caseId);
    var st = { disposed: false, caseId: caseId, filter: 'pending', candidates: [], busy: false };

    var head = el('div', 'lk-head');
    head.appendChild(el('b', 'lk-title', '跨案件串并 / 并案发现'));
    head.appendChild(el('span', 'lk-sub', '人员/电话/证件/账户/车牌/地点/证据哈希/手法 跨案比对 · 置信度与真实引用'));
    var tools = el('div', 'lk-tools');
    var btnScan = el('button', 'lk-btn primary', '扫描并案（本案 ↔ 其他案件）');
    var btnScanAll = el('button', 'lk-btn', '全库扫描');
    var btnExport = el('button', 'lk-btn', '导出本案报告');
    var btnRefresh = el('button', 'lk-btn', '刷新');
    tools.appendChild(btnScan); tools.appendChild(btnScanAll); tools.appendChild(btnExport); tools.appendChild(btnRefresh);
    head.appendChild(tools);
    root.appendChild(head);
    var statusLine = el('div', 'lk-status', '正在读取并案候选…');
    root.appendChild(statusLine);
    var tabs = el('div', 'lk-tabs');
    [['pending', '待审核'], ['confirmed', '已确认'], ['rejected', '已驳回'], ['', '全部']].forEach(function (p) {
      var b = el('button', 'lk-tab' + (p[0] === st.filter ? ' on' : ''), p[1]);
      b.onclick = function () { st.filter = p[0]; tabs.querySelectorAll('.lk-tab').forEach(function (x) { x.classList.remove('on'); }); b.classList.add('on'); loadList(); };
      tabs.appendChild(b);
    });
    root.appendChild(tabs);
    var listBox = el('div', 'lk-list');
    root.appendChild(listBox);

    function setStatus(m, c) { statusLine.textContent = m || ''; statusLine.className = 'lk-status' + (c ? ' ' + c : ''); }

    function renderList() {
      clear(listBox);
      if (!st.candidates.length) {
        listBox.appendChild(el('div', 'lk-empty', st.filter === 'pending' ? '暂无待审核并案候选。点击「扫描并案」开始跨案件比对。' : '该状态下暂无候选。'));
        return;
      }
      st.candidates.forEach(function (c) {
        var card = el('div', 'lk-card ' + (c.status || 'pending'));
        var pair = el('div', 'lk-pair');
        pair.appendChild(el('span', '', '【' + (c.case_a_title || clip(c.case_a, 14)) + '】'));
        pair.appendChild(el('span', 'vs', '↔'));
        pair.appendChild(el('span', '', '【' + (c.case_b_title || clip(c.case_b, 14)) + '】'));
        card.appendChild(pair);
        var meta = el('div', 'lk-meta');
        meta.appendChild(el('span', 'lk-badge ' + (c.status || 'pending'), ST_LABEL[c.status] || c.status));
        meta.appendChild(el('span', '', '得分 ' + Number(c.score || 0).toFixed(1) + ' · 置信度 ' + Math.round((Number(c.confidence) || 0) * 100) + '%'));
        var bar = el('div', 'lk-scorebar'); var fill = el('i'); fill.style.width = Math.max(4, Math.min(100, Number(c.score) || 0)) + '%'; bar.appendChild(fill); meta.appendChild(bar);
        meta.appendChild(el('span', '', fmtTime(c.updated_at || c.created_at)));
        card.appendChild(meta);
        if (c.summary) card.appendChild(el('div', 'lk-summary', c.summary));
        if (Array.isArray(c.reasons) && c.reasons.length) {
          var rw = el('div', 'lk-reasons');
          c.reasons.forEach(function (r) { rw.appendChild(el('span', 'lk-reason', r)); });
          card.appendChild(rw);
        }
        if (Array.isArray(c.shared) && c.shared.length) {
          var sw = el('div', 'lk-shared');
          c.shared.slice(0, 14).forEach(function (sh) {
            sw.appendChild(el('span', '', (TYPE_LABEL[sh.type] || sh.label || sh.type) + '：' + clip(sh.value, 24)));
          });
          card.appendChild(sw);
        }
        if (Array.isArray(c.refs) && c.refs.length) {
          var rfw = el('div', 'lk-refs');
          c.refs.slice(0, 10).forEach(function (rf) {
            var sp = el('span', 'lk-ref', (rf.kind || '记录') + ' ' + clip(rf.id, 20) + ' · ' + clip(rf.value || '', 14));
            sp.title = '案件 ' + (rf.case_id || '') + ' / ' + (rf.kind || '') + ' / ' + (rf.id || '');
            rfw.appendChild(sp);
          });
          if (c.refs.length > 10) rfw.appendChild(el('span', 'lk-empty', '等 ' + c.refs.length + ' 项引用'));
          card.appendChild(rfw);
        }
        if (c.note) card.appendChild(el('div', 'lk-note', '人工备注：' + c.note));
        if (c.task_id) card.appendChild(el('div', 'lk-note', '已发起并案分析任务：' + c.task_id));
        var ops = el('div', 'lk-ops');
        if (c.status === 'pending') {
          var bc = el('button', 'lk-btn mini primary', '确认并案线索');
          bc.onclick = function () { review(c.id, 'confirm', bc); };
          var br = el('button', 'lk-btn mini danger', '驳回');
          br.onclick = function () { review(c.id, 'reject', br); };
          ops.appendChild(bc); ops.appendChild(br);
        } else if (c.status === 'rejected') {
          var bo = el('button', 'lk-btn mini', '恢复待审核');
          bo.onclick = function () { review(c.id, 'reopen', bo); };
          ops.appendChild(bo);
        } else if (c.status === 'confirmed') {
          var bo2 = el('button', 'lk-btn mini', '恢复待审核');
          bo2.onclick = function () { review(c.id, 'reopen', bo2); };
          ops.appendChild(bo2);
        }
        var bt = el('button', 'lk-btn mini', '发起并案分析任务');
        bt.onclick = function () { mergeTask(c.id, bt); };
        var be = el('button', 'lk-btn mini', '导出');
        be.onclick = function () { exportOne(c.id); };
        var bd = el('button', 'lk-btn mini danger', '删除');
        bd.onclick = function () { delCand(c.id, bd); };
        ops.appendChild(bt); ops.appendChild(be); ops.appendChild(bd);
        card.appendChild(ops);
        listBox.appendChild(card);
      });
    }

    async function review(id, kind, btn) {
      if (btn) btn.disabled = true;
      var note = '';
      if (kind !== 'reopen') { try { note = window.prompt(kind === 'confirm' ? '确认说明（可选）' : '驳回理由（可选）', '') || ''; } catch (e) {} }
      var r = await callAction('case.link.' + kind, { candidate_id: id, note: note });
      if (r && r.ok) { setStatus(r.message || '操作成功', 'ok'); await loadList(); }
      else { if (btn) btn.disabled = false; setStatus('操作失败：' + ((r && r.message) || '未知错误'), 'err'); }
    }
    async function mergeTask(id, btn) {
      btn.disabled = true;
      var r = await callAction('case.link.merge_task', { candidate_id: id });
      if (r && r.ok) { setStatus('已发起并案分析任务：' + (r.task_id || '') + (r.message === '该候选已发起过并案分析任务' ? '（已存在）' : ''), 'ok'); await loadList(); }
      else { btn.disabled = false; setStatus('发起失败：' + ((r && r.message) || '未知错误'), 'err'); }
    }
    async function exportOne(id) {
      setStatus('正在生成报告…', '');
      var r = await callAction('case.link.report', { candidate_id: id });
      if (r && r.ok) { downloadText(r.filename || 'link_report.md', r.content || ''); setStatus('已导出：' + r.filename + (r.path ? '（' + r.path + '）' : ''), 'ok'); }
      else setStatus('导出失败：' + ((r && r.message) || '未知错误'), 'err');
    }
    async function delCand(id, btn) {
      if (!window.confirm('删除该并案候选？（可重新扫描生成）')) return;
      btn.disabled = true;
      var r = await callAction('case.link.delete', { candidate_id: id });
      if (r && r.ok) { setStatus('候选已删除', 'ok'); await loadList(); }
      else { btn.disabled = false; setStatus('删除失败：' + ((r && r.message) || '未知错误'), 'err'); }
    }

    async function loadList(keep) {
      if (st.disposed) return;
      if (!keep) setStatus('正在读取并案候选…', '');
      var args = { case_id: caseId, limit: 80 };
      if (st.filter) args.status = st.filter;
      var r = await callAction('case.link.candidates', args);
      if (st.disposed) return;
      if (!r || !r.ok) { setStatus('读取失败：' + ((r && r.message) || '未知错误'), 'err'); return; }
      st.candidates = Array.isArray(r.candidates) ? r.candidates : [];
      renderList();
      if (!keep) setStatus(st.candidates.length ? ('当前显示 ' + st.candidates.length + ' 条候选（阈值 score≥18，真实引用可溯源）') : '暂无候选，可点击扫描并案', '');
    }

    async function doScan(scopeAll) {
      if (st.busy) return;
      st.busy = true; btnScan.disabled = true; btnScanAll.disabled = true;
      setStatus(scopeAll ? '正在全库扫描跨案件关联（真实库表特征抽取与两两比对）…' : '正在扫描本案与其他案件的关联…', '');
      var args = { trigger: 'manual' };
      if (!scopeAll) args.case_id = caseId;
      var r = await callAction('case.link.scan', args);
      st.busy = false; btnScan.disabled = false; btnScanAll.disabled = false;
      if (st.disposed) return;
      if (r && r.ok) {
        setStatus('扫描完成：比对 ' + r.cases_scanned + ' 起案件 / ' + r.pairs_checked + ' 对，发现 ' + r.candidates_count + ' 条并案候选（扫描 ' + r.scan_id + '）', 'ok');
        if (r.candidates_count > 0 && st.filter && !r.candidates.some(function (c) { return c.status === st.filter; })) {
          st.filter = ''; tabs.querySelectorAll('.lk-tab').forEach(function (x, i) { x.classList.toggle('on', i === 3); });
        }
        await loadList(true);
      } else setStatus('扫描失败：' + ((r && r.message) || '未知错误'), 'err');
    }
    async function exportCase() {
      setStatus('正在生成本案并案报告…', '');
      var r = await callAction('case.link.report', { case_id: caseId });
      if (r && r.ok) { downloadText(r.filename || 'link_case_report.md', r.content || ''); setStatus('已导出：' + r.filename + (r.path ? '（' + r.path + '）' : ''), 'ok'); }
      else setStatus('导出失败：' + ((r && r.message) || '未知错误'), 'err');
    }

    btnScan.onclick = function () { doScan(false); };
    btnScanAll.onclick = function () { doScan(true); };
    btnExport.onclick = exportCase;
    btnRefresh.onclick = function () { loadList(false); };
    box.appendChild(root);
    loadList(false).catch(function (e) { setStatus('初始化失败：' + (e && e.message ? e.message : String(e)), 'err'); });
    if (typeof xregisterDetailCleanup === 'function') xregisterDetailCleanup(function () { st.disposed = true; });
    return root;
  }

  window.XzLink = { attachCaseDetail: attachCaseDetail, state: function () { return { stylesInjected: injected }; } };
})();
