/* 犀照 · 长期记忆 + 全类型案件知识库前端（双端共用 rawfile/ui）
 * 入口：案件详情内“记忆与知识库”面板（workspace.js 钩子 XzInnovMemory.attachCaseDetail），
 *      助手对话中的 [mem:条目ID] 引用自动变为可点击溯源标记，对话区工具条新增“记”全局检索入口。
 * 所有请求走 bridge.call('action','memory.*')（真实后端 xz_memory.c），不伪造数据。
 * 所有后端文本均通过 textContent 渲染；仅后端生成的安全高亮 HTML（已转义 + <mark>）用于片段。 */
(function () {
  'use strict';

  var TYPE_CN = {
    document: '文档/文书', evidence: '证据', image: '图片', video: '视频/监控', audio: '音频',
    transcript: '口供/转写', minutes: '会议纪要', table: '表格', webpage: '网页', annotation: '现场标注',
    scene3d: '三维/重建', operation: '操作记录', chat: '对话', note: '笔记', analysis: '分析',
    forensics: '取证分析', person: '人员', property: '财物'
  };
  var TYPE_OPTS = [
    ['', '全部类型'], ['document', '文档/文书'], ['evidence', '证据'], ['image', '图片'], ['video', '视频/监控'],
    ['audio', '音频'], ['transcript', '口供/转写'], ['minutes', '会议纪要'], ['table', '表格'], ['webpage', '网页'],
    ['annotation', '现场标注'], ['scene3d', '三维/重建'], ['operation', '操作记录'], ['chat', '对话'],
    ['note', '笔记'], ['analysis', '分析'], ['forensics', '取证分析'], ['person', '人员'], ['property', '财物']
  ];
  var DETAIL_MODULE_LABEL = { cases: '案件', evidence: '证据', documents: '文书', meetings: '会议/审讯', persons: '人员' };

  function hasBridge() {
    try { return (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function'); } catch (e) { return false; }
  }
  function $(sel, root) { try { return (root || document).querySelector(sel); } catch (e) { return null; } }
  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined && text !== null) e.textContent = String(text);
    return e;
  }
  function clear(node) { if (node) { while (node.firstChild) node.removeChild(node.firstChild); } }
  function brCall(cmd, a1, a2) { return bridge.call(cmd, a1, a2); }
  async function action(name, args) {
    if (!hasBridge()) throw new Error('消息桥不可用');
    var raw = await brCall('action', name, JSON.stringify(args || {}));
    var d;
    try { d = JSON.parse(raw); } catch (e) { throw new Error('后端返回解析失败：' + String(raw || '').slice(0, 140)); }
    if (!d || typeof d !== 'object') throw new Error('后端无响应');
    return d;
  }
  function toastSafe(msg) { try { if (typeof toast === 'function') toast(String(msg || '')); } catch (e) {} }
  function fmtTime(s) {
    if (!s) return '—';
    var t = String(s).replace('T', ' ');
    return t.length > 16 ? t.slice(0, 16) : t;
  }
  function abbr(s, n) {
    s = String(s == null ? '' : s);
    return s.length > n ? (s.slice(0, Math.max(2, n - 1)) + '…') : s;
  }
  function dateRange(range) {
    if (!range) return { from: '', to: '' };
    var now = new Date();
    function fmt(d) {
      var y = d.getFullYear(), m = ('0' + (d.getMonth() + 1)).slice(-2), dd = ('0' + d.getDate()).slice(-2);
      return y + '-' + m + '-' + dd;
    }
    if (range === '7d') { var a = new Date(now.getTime() - 6 * 86400000); return { from: fmt(a), to: fmt(now) }; }
    if (range === '30d') { var b = new Date(now.getTime() - 29 * 86400000); return { from: fmt(b), to: fmt(now) }; }
    if (range === 'year') { return { from: now.getFullYear() + '-01-01', to: fmt(now) }; }
    return { from: '', to: '' };
  }
  function isViewer() {
    try { return (window.__xzRole === 'viewer') || (window.__xzUserRole === 'viewer'); } catch (e) { return false; }
  }

  /* ================= 样式（只注入一次） ================= */
  function injectStyle() {
    if (document.getElementById('xmStyle')) return;
    var css = [
      '.xm-panel{padding:12px 14px;border-radius:14px;border:1px solid rgba(23,38,74,.08);background:rgba(247,249,253,.94);display:flex;flex-direction:column;gap:9px;margin-top:10px}',
      '.xm-head{display:flex;justify-content:space-between;align-items:center;gap:8px;flex-wrap:wrap}',
      '.xm-title b{font-size:12.5px;color:#1b2436}.xm-sub{font-size:10.5px;color:#8793a8;margin-left:8px}',
      '.xm-head-actions{display:flex;gap:6px;flex-wrap:wrap}',
      '.xm-panel .act,.xm-modal .act{height:28px;font-size:11.5px;padding:0 10px}',
      '.xm-search{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.xm-inp{height:30px;border-radius:9px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;font-size:12px;padding:0 9px;font-family:inherit;outline:none;min-width:0}',
      '.xm-inp:focus{border-color:rgba(124,92,255,.5);box-shadow:0 0 0 3px rgba(100,120,255,.12)}',
      '.xm-inp-q{flex:1 1 260px}',
      'select.xm-inp{padding:0 6px}',
      '.xm-chips{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.xm-chip{font-size:10.5px;padding:3px 8px;border-radius:20px;background:rgba(124,92,255,.08);color:#4a53c0;border:1px solid rgba(124,92,255,.16)}',
      '.xm-chip.warn{background:rgba(255,196,102,.16);color:#a06a12;border-color:rgba(255,196,102,.36)}',
      '.xm-chip.err{background:rgba(255,93,162,.1);color:#a32857;border-color:rgba(255,93,162,.3)}',
      '.xm-chip.ok{background:rgba(74,222,128,.12);color:#15803d;border-color:rgba(74,222,128,.3)}',
      '.xm-recall{border-radius:11px;border:1px solid rgba(124,92,255,.14);background:linear-gradient(160deg,rgba(124,92,255,.06),rgba(255,255,255,.85));padding:8px 10px;font-size:11.5px;color:#2b3449;line-height:1.65}',
      '.xm-recall-head{display:flex;justify-content:space-between;align-items:center;gap:8px;font-weight:600;color:#3b3f8f;font-size:11.5px}',
      '.xm-recall-body{margin-top:5px;white-space:pre-wrap;word-break:break-word;max-height:170px;overflow:auto}',
      '.xm-recall-body.collapsed{max-height:60px;overflow:hidden}',
      '.xm-x{border:none;background:transparent;color:#8793a8;cursor:pointer;font-size:14px;line-height:1;padding:2px 4px}',
      '.xm-x:hover{color:#a32857}',
      '.xm-results{display:flex;flex-direction:column;gap:7px}',
      '.xm-hit{border-radius:11px;border:1px solid rgba(23,38,74,.08);background:#fff;padding:9px 10px;display:flex;flex-direction:column;gap:5px;transition:.15s}',
      '.xm-hit:hover{border-color:rgba(124,92,255,.32);box-shadow:0 4px 14px rgba(70,90,160,.08)}',
      '.xm-hit-head{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.xm-hit-ck{width:14px;height:14px;flex:none;cursor:pointer}',
      '.xm-hit-title{font-size:12.5px;color:#1b2436;font-weight:600;cursor:pointer;background:transparent;border:none;padding:0;text-align:left;font-family:inherit}',
      '.xm-hit-title:hover{color:#4a53c0;text-decoration:underline}',
      '.xm-badge{font-size:10px;padding:2px 6px;border-radius:6px;background:rgba(56,225,255,.12);color:#0e7490;border:1px solid rgba(56,225,255,.25);white-space:nowrap}',
      '.xm-badge.pin{background:rgba(255,196,102,.18);color:#a06a12;border-color:rgba(255,196,102,.4)}',
      '.xm-badge.warn{background:rgba(255,93,162,.1);color:#a32857;border-color:rgba(255,93,162,.3)}',
      '.xm-badge.dim{background:rgba(23,38,74,.05);color:#5c6880;border-color:rgba(23,38,74,.1)}',
      '.xm-snippet{font-size:11.5px;color:#33405c;line-height:1.65;word-break:break-word}',
      '.xm-snippet mark{background:rgba(255,214,102,.55);color:#1b2436;border-radius:3px;padding:0 2px}',
      '.xm-hit-meta{display:flex;gap:8px;flex-wrap:wrap;align-items:center;font-size:10.5px;color:#8793a8}',
      '.xm-hit-actions{display:flex;gap:6px;flex-wrap:wrap;margin-left:auto}',
      '.xm-hit-actions .act{height:24px;font-size:10.5px;padding:0 8px}',
      '.xm-ents{display:flex;gap:4px;flex-wrap:wrap}',
      '.xm-ent{font-size:10px;padding:2px 6px;border-radius:6px;background:rgba(139,92,246,.08);color:#5b3fc4;border:1px solid rgba(139,92,246,.16);cursor:pointer}',
      '.xm-ent:hover{background:rgba(139,92,246,.16)}',
      '.xm-fold{border-radius:11px;border:1px solid rgba(23,38,74,.07);background:#fff;padding:6px 10px}',
      '.xm-fold>summary{cursor:pointer;font-size:11.5px;color:#4a53c0;font-weight:600;outline:none;user-select:none}',
      '.xm-fold-body{margin-top:6px;display:flex;flex-direction:column;gap:5px;max-height:220px;overflow:auto}',
      '.xm-row{display:flex;gap:6px;align-items:center;flex-wrap:wrap;font-size:11.5px;color:#33405c;padding:4px 6px;border-radius:8px;background:rgba(247,249,253,.9);border:1px solid rgba(23,38,74,.05)}',
      '.xm-row .act{height:24px;font-size:10.5px;padding:0 8px}',
      '.xm-time{color:#8793a8;font-size:10.5px;flex:none}',
      '.xm-empty{font-size:11.5px;color:#8793a8;padding:8px 2px;text-align:center}',
      '.xm-err{font-size:11.5px;color:#a32857;padding:6px 2px}',
      '.xm-add{border-radius:11px;border:1px dashed rgba(23,38,74,.14);padding:8px 10px;display:flex;flex-direction:column;gap:6px;background:rgba(255,255,255,.7)}',
      '.xm-add-title{font-size:11px;color:#5c6880;font-weight:600}',
      '.xm-add-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.xm-add-row .xm-inp-title{flex:1 1 180px}.xm-add-row .xm-inp-content{flex:2 1 260px}',
      '.xm-overlay{position:fixed;inset:0;z-index:120;background:rgba(20,30,60,.32);backdrop-filter:blur(4px);display:flex;align-items:center;justify-content:center;padding:20px}',
      '.xm-modal{width:min(860px,94vw);max-height:88vh;display:flex;flex-direction:column;border-radius:18px;background:linear-gradient(165deg,rgba(255,255,255,.99),rgba(247,250,255,.99));border:1px solid rgba(23,38,74,.1);box-shadow:0 30px 80px rgba(40,60,120,.25);overflow:hidden}',
      '.xm-modal-head{display:flex;justify-content:space-between;align-items:center;gap:10px;padding:11px 14px;border-bottom:1px solid rgba(23,38,74,.08)}',
      '.xm-modal-head b{font-size:13px;color:#1b2436}.xm-modal-body{padding:11px 14px;overflow:auto;display:flex;flex-direction:column;gap:9px}',
      '.xm-kv{display:grid;grid-template-columns:76px minmax(0,1fr);gap:4px 8px;font-size:11.5px;color:#33405c}',
      '.xm-kv .k{color:#8793a8}.xm-kv .v{word-break:break-word}',
      '.xm-chunk{border-radius:9px;border:1px solid rgba(23,38,74,.07);background:#fff;padding:7px 9px;font-size:11.5px;color:#33405c;line-height:1.65;white-space:pre-wrap;word-break:break-word;display:flex;gap:7px;align-items:flex-start}',
      '.xm-chunk input{flex:none;margin-top:3px}',
      '.xm-chunk-meta{font-size:10px;color:#8793a8;margin-top:3px}',
      '.xm-modal-actions{display:flex;gap:6px;flex-wrap:wrap}',
      '.xm-cite{display:inline-flex;align-items:center;gap:3px;font-size:10.5px;height:20px;padding:0 6px;margin:0 2px;border-radius:6px;background:rgba(124,92,255,.1);border:1px solid rgba(124,92,255,.24);color:#4a53c0;cursor:pointer;vertical-align:baseline;font-family:inherit}',
      '.xm-cite:hover{background:rgba(124,92,255,.2)}',
      '.xm-src{font-size:10.5px;color:#0e7490;word-break:break-all}',
      '@media(max-width:640px){.xm-kv{grid-template-columns:64px minmax(0,1fr)}.xm-modal{max-height:92vh}.xm-hit-actions{margin-left:0}}'
    ].join('\n');
    var st = document.createElement('style'); st.id = 'xmStyle'; st.textContent = css;
    (document.head || document.documentElement).appendChild(st);
  }

  /* ================= 通用：来源跳转 ================= */
  function openModuleDetail(mod, id) {
    if (!mod || !id) return false;
    try {
      if (typeof window.xloadModule === 'function' && typeof window.xopenDetail === 'function') {
        var label = DETAIL_MODULE_LABEL[mod] || mod;
        var p = window.xloadModule(mod, label);
        if (p && typeof p.then === 'function') {
          p.then(function () { setTimeout(function () { try { window.xopenDetail(id); } catch (e) {} }, 260); });
        } else {
          setTimeout(function () { try { window.xopenDetail(id); } catch (e) {} }, 260);
        }
        return true;
      }
    } catch (e) {}
    return false;
  }
  function jumpToRef(ref) {
    if (!ref) return false;
    var mod = ref.module || '';
    var id = ref.id || '';
    if (mod && id && (mod === 'evidence' || mod === 'documents' || mod === 'meetings' || mod === 'persons' || mod === 'cases')) {
      return openModuleDetail(mod, id);
    }
    if (ref.media_url) {
      try {
        if (typeof window.open === 'function') { window.open(ref.media_url, '_blank'); return true; }
      } catch (e) {}
    }
    return false;
  }

  /* ================= 详情/版本弹窗 ================= */
  var modalOverlay = null;
  function closeModal() {
    if (modalOverlay && modalOverlay.parentNode) modalOverlay.parentNode.removeChild(modalOverlay);
    modalOverlay = null;
  }
  function ensureModal(title) {
    closeModal();
    injectStyle();
    var ov = el('div', 'xm-overlay');
    var modal = el('div', 'xm-modal');
    var head = el('div', 'xm-modal-head');
    var b = el('b', '', title || '记忆详情');
    var close = el('button', 'xm-x', '×'); close.type = 'button'; close.title = '关闭';
    close.onclick = closeModal;
    head.appendChild(b); head.appendChild(close);
    var body = el('div', 'xm-modal-body');
    modal.appendChild(head); modal.appendChild(body);
    ov.appendChild(modal);
    ov.addEventListener('click', function (ev) { if (ev.target === ov) closeModal(); });
    document.body.appendChild(ov);
    modalOverlay = ov;
    return { overlay: ov, body: body, head: b };
  }
  function kvRow(k, v) {
    var row = el('div', 'xm-row');
    row.appendChild(el('span', 'xm-time', k));
    var val = el('span', '', ''); val.style.flex = '1'; val.style.minWidth = '0'; val.style.wordBreak = 'break-word';
    if (v && v.nodeType) val.appendChild(v); else val.textContent = v == null ? '—' : String(v);
    row.appendChild(val);
    return row;
  }
  function openMemoryDetail(itemId, opts) {
    opts = opts || {};
    if (!itemId) return;
    var m = ensureModal('记忆详情');
    var body = m.body;
    body.appendChild(el('div', 'xm-empty', '正在读取记忆条目…'));
    // 暂存用于回调刷新
    async function reload() {
      clear(body);
      body.appendChild(el('div', 'xm-empty', '正在读取记忆条目…'));
      var d;
      try { d = await action('memory.get', { id: itemId, chunk_limit: 120 }); } catch (e) {
        clear(body); body.appendChild(el('div', 'xm-err', '读取记忆失败：' + (e && e.message ? e.message : e))); return;
      }
      if (!d || d.ok === false) { clear(body); body.appendChild(el('div', 'xm-err', (d && d.message) || '读取记忆失败')); return; }
      var item = d.item || {};
      clear(body);
      // 标题与徽标
      var headLine = el('div', 'xm-hit-head');
      headLine.appendChild(el('span', 'xm-badge', TYPE_CN[item.type] || item.type_label || item.type || '记忆'));
      if (item.subtype) headLine.appendChild(el('span', 'xm-badge dim', item.subtype));
      if (item.pinned) headLine.appendChild(el('span', 'xm-badge pin', '已固定'));
      if (item.review_state === 'flagged') headLine.appendChild(el('span', 'xm-badge warn', '待确认'));
      else if (item.review_state === 'confirmed') headLine.appendChild(el('span', 'xm-badge ok', '已确认'));
      if (item.status && item.status !== 'active') headLine.appendChild(el('span', 'xm-badge warn', '状态：' + item.status));
      var titleEl = el('div', '', item.title || '（无标题）'); titleEl.style.fontSize = '14px'; titleEl.style.fontWeight = '600'; titleEl.style.color = '#1b2436';
      body.appendChild(titleEl);
      body.appendChild(headLine);
      // 元信息
      var kv = el('div', 'xm-kv');
      function addKv(k, v) { var kd = el('div', 'k', k); var vd = el('div', 'v', v == null ? '—' : String(v)); kv.appendChild(kd); kv.appendChild(vd); }
      addKv('案情索引', '重要度 ' + Number(item.importance || 0).toFixed(2) + ' · 置信度 ' + Number(item.confidence || 0).toFixed(2) + ' · 版本 v' + (item.version || 1));
      addKv('时间', fmtTime(item.observed_at || item.updated_at));
      addKv('来源', (item.source_table || '—') + (item.source_id ? ' / ' + item.source_id : ''));
      if (item.source_path) addKv('原文件', item.source_path);
      if (d.chunks && d.chunks[0] && d.chunks[0].source_ref) addKv('分块指针', d.chunks[0].source_ref);
      body.appendChild(kv);
      if (item.summary) {
        var sum = el('div', 'xm-recall'); var sh = el('div', 'xm-recall-head', '摘要（可下钻原文分块）'); sum.appendChild(sh);
        var sb = el('div', 'xm-recall-body', item.summary); sum.appendChild(sb); body.appendChild(sum);
      }
      // 原文/分块
      var chunksTitle = el('div', 'xm-add-title', '原文分块（共 ' + (item.chunk_count || (d.chunks ? d.chunks.length : 0)) + ' 段）');
      body.appendChild(chunksTitle);
      var chunkList = el('div', 'xm-results');
      (d.chunks || []).forEach(function (c) {
        var row = el('div', 'xm-chunk');
        var ck = document.createElement('input'); ck.type = 'checkbox'; ck.value = String(c.seq); ck.title = '选择后可拆分';
        var txtWrap = el('div'); txtWrap.style.flex = '1'; txtWrap.style.minWidth = '0';
        var tx = el('div', '', c.text || ''); txtWrap.appendChild(tx);
        var meta = '分块 #' + c.seq + ' · 置信度 ' + Number(c.confidence || 0).toFixed(2) + (c.source_ref ? ' · ' + c.source_ref : '');
        txtWrap.appendChild(el('div', 'xm-chunk-meta', meta));
        if (c.entities && c.entities.length) {
          var ee = el('div', 'xm-ents');
          c.entities.slice(0, 8).forEach(function (e) { var b2 = el('button', 'xm-ent', (e.type_label || e.type || '') + '：' + (e.name || '')); b2.type = 'button'; b2.onclick = function () { closeModal(); openRelatedByName(item.case_id, e.name); }; ee.appendChild(b2); });
          txtWrap.appendChild(ee);
        }
        row.appendChild(ck); row.appendChild(txtWrap);
        chunkList.appendChild(row);
      });
      if (!(d.chunks && d.chunks.length)) chunkList.appendChild(el('div', 'xm-empty', '该条目暂无分块'));
      body.appendChild(chunkList);
      // 事实 / 链接 / 版本
      if (d.facts && d.facts.length) {
        var fdet = document.createElement('details'); fdet.className = 'xm-fold';
        var fsum = document.createElement('summary'); fsum.textContent = '关键事实（' + d.facts.length + '）'; fdet.appendChild(fsum);
        var fbody = el('div', 'xm-fold-body');
        d.facts.forEach(function (f) { fbody.appendChild(kvRow(f.key, f.value + '（' + (f.status || '') + '）')); });
        fdet.appendChild(fbody); body.appendChild(fdet);
      }
      if (d.links && d.links.length) {
        var ldet = document.createElement('details'); ldet.className = 'xm-fold';
        var lsum = document.createElement('summary'); lsum.textContent = '关联链接（' + d.links.length + '）'; ldet.appendChild(lsum);
        var lbody = el('div', 'xm-fold-body');
        d.links.slice(0, 30).forEach(function (l) {
          var line = (l.label || l.relation || '关联') + ' · ' + (l.src_type === 'item' ? '本条目' : l.src_type) + ' → ' + l.dst_type + ':' + abbr(l.dst_id, 18);
          lbody.appendChild(kvRow('', line));
        });
        ldet.appendChild(lbody); body.appendChild(ldet);
      }
      if (d.versions && d.versions.length) {
        var vdet = document.createElement('details'); vdet.className = 'xm-fold';
        var vsum = document.createElement('summary'); vsum.textContent = '历史版本（' + d.versions.length + '）'; vdet.appendChild(vsum);
        var vbody = el('div', 'xm-fold-body');
        d.versions.forEach(function (v) {
          var row = el('div', 'xm-row');
          row.appendChild(el('span', 'xm-time', 'v' + v.version + ' · ' + fmtTime(v.at) + ' · ' + (v.reason || v.actor || '')));
          var rb = el('button', 'act', '恢复此版本'); rb.type = 'button'; rb.onclick = async function () {
            if (!confirm('确认恢复到该历史版本？当前内容会先存为快照。')) return;
            try {
              var rr = await action('memory.restore', { version_id: v.id });
              if (rr && rr.ok) { toastSafe('已恢复历史版本'); reload(); notifyPanelChange(item.case_id); }
              else toastSafe((rr && rr.message) || '恢复失败');
            } catch (e) { toastSafe('恢复失败：' + (e && e.message ? e.message : e)); }
          };
          row.appendChild(rb); vbody.appendChild(row);
        });
        vdet.appendChild(vbody); body.appendChild(vdet);
      }
      // 操作按钮
      var acts = el('div', 'xm-modal-actions');
      function addBtn(label, handler, cls) {
        var b2 = el('button', 'act' + (cls ? ' ' + cls : ''), label); b2.type = 'button'; b2.onclick = handler; acts.appendChild(b2); return b2;
      }
      if (item.ref) {
        addBtn('定位来源/原文件', function () {
          var okjump = jumpToRef(item.ref);
          if (!okjump) toastSafe('该来源暂无可直接打开的详情页；可查看上方原文件路径或分块指针');
        });
      }
      if (item.review_state !== 'confirmed') {
        addBtn('确认无误', async function () {
          try { var rr = await action('memory.review', { item_id: itemId, action: 'confirm' }); if (rr && rr.ok) { toastSafe('已标记为人工确认'); reload(); notifyPanelChange(item.case_id); } else toastSafe((rr && rr.message) || '操作失败'); } catch (e) { toastSafe(String(e)); }
        });
      }
      addBtn(item.pinned ? '取消固定' : '固定（防遗忘）', async function () {
        try { var rr = await action(item.pinned ? 'memory.unpin' : 'memory.pin', { id: itemId }); if (rr && rr.ok) { toastSafe(rr.message || '已更新'); reload(); notifyPanelChange(item.case_id); } else toastSafe((rr && rr.message) || '操作失败'); } catch (e) { toastSafe(String(e)); }
      });
      addBtn('编辑', function () { openMemoryEdit(item, function () { reload(); notifyPanelChange(item.case_id); }); });
      if (item.status === 'archived' || item.status === 'deleted' || item.status === 'merged' || item.status === 'superseded') {
        addBtn('恢复条目', async function () {
          try { var rr = await action('memory.restore', { id: itemId }); if (rr && rr.ok) { toastSafe('已恢复并重建索引'); reload(); notifyPanelChange(item.case_id); } else toastSafe((rr && rr.message) || '恢复失败'); } catch (e) { toastSafe(String(e)); }
        });
      } else {
        addBtn('归档', async function () {
          try { var rr = await action('memory.archive', { id: itemId }); if (rr && rr.ok) { toastSafe(rr.message || '已归档'); reload(); notifyPanelChange(item.case_id); } else toastSafe((rr && rr.message) || '归档失败'); } catch (e) { toastSafe(String(e)); }
        });
        addBtn('删除', async function () {
          if (!confirm('确认删除该记忆条目？软删除会保留历史版本快照，可在恢复/版本中找回。')) return;
          try {
            var rr = await action('memory.delete', { id: itemId });
            if (rr && rr.ok) { toastSafe(rr.message || '已删除'); reload(); notifyPanelChange(item.case_id); }
            else toastSafe((rr && rr.message) || '删除失败');
          } catch (e) { toastSafe('删除失败：' + (e && e.message ? e.message : e)); }
        }, 'danger');
      }
      addBtn('拆分选中分块', async function () {
        var seqs = [];
        var cks = chunkList.querySelectorAll('input[type=checkbox]');
        for (var i = 0; i < cks.length; i++) if (cks[i].checked) seqs.push(parseInt(cks[i].value, 10));
        if (!seqs.length) { toastSafe('请先在分块左侧勾选要拆出的分块序号'); return; }
        try {
          var rr = await action('memory.split', { id: itemId, chunk_seqs: seqs });
          if (rr && rr.ok) { toastSafe(rr.message || '已拆分'); reload(); notifyPanelChange(item.case_id); }
          else toastSafe((rr && rr.message) || '拆分失败');
        } catch (e) { toastSafe('拆分失败：' + (e && e.message ? e.message : e)); }
      });
      addBtn('版本对比', async function () {
        try {
          var dd = await action('memory.diff', { item_id: itemId });
          if (!dd || !dd.ok) { toastSafe((dd && dd.message) || '暂无可对比的历史版本'); return; }
          var oldBox = body.querySelector('.xm-diff-box'); if (oldBox && oldBox.parentNode) oldBox.parentNode.removeChild(oldBox);
          var box = el('div', 'xm-fold xm-diff-box'); box.style.marginTop = '6px';
          var hd = el('div', 'xm-add-title', '版本对比：v' + ((dd.a || {}).version) + ' → ' + (dd.b && dd.b.at === 'current' ? ('当前 v' + (dd.b || {}).version) : ('v' + ((dd.b || {}).version))));
          box.appendChild(hd);
          var lines = [];
          (dd.changed || []).forEach(function (c) {
            if (c.from_preview != null) lines.push('· ' + c.field + '：' + (c.from_preview || '（空）') + '  →  ' + (c.to_preview || '（空）'));
            else lines.push('· ' + c.field + '：' + c.from + '  →  ' + c.to);
          });
          var ch = dd.chunks || {};
          lines.push('· 内容字节变化：' + (dd.content_delta > 0 ? '+' : '') + (dd.content_delta || 0));
          lines.push('· 分块数：' + (ch.a_count != null ? ch.a_count : '—') + ' → ' + (ch.b_count != null ? ch.b_count : '—') + '；新增 [' + (ch.added || []).join(',') + '] 删除 [' + (ch.removed || []).join(',') + '] 修改 [' + (ch.changed || []).join(',') + ']');
          var pre = el('div', 'xm-chunk-meta', lines.join('\n')); pre.style.whiteSpace = 'pre-wrap'; pre.style.lineHeight = '1.6';
          box.appendChild(pre);
          body.insertBefore(box, acts);
        } catch (e) { toastSafe('版本对比失败：' + (e && e.message ? e.message : e)); }
      });
      addBtn('引用校验', async function () {
        try {
          var cv = await action('memory.cite.verify', { ref: 'mem:' + itemId });
          if (cv && cv.ok && cv.found) toastSafe((cv.valid ? '引用有效：' : '引用风险：') + (cv.message || '') + '｜分块哈希 校验' + ((cv.hashes || {}).checked || 0) + ' 通过' + ((cv.hashes || {}).ok || 0) + ' 异常' + ((cv.hashes || {}).bad || 0));
          else toastSafe('引用校验：' + ((cv && cv.message) || '目标不存在'));
        } catch (e) { toastSafe('引用校验失败：' + (e && e.message ? e.message : e)); }
      });
      addBtn('关闭', closeModal);
      body.appendChild(acts);
      // 显示内容 hash / 内部字段（脱敏只展示非密钥）
      if (item.prev_id) body.appendChild(el('div', 'xm-chunk-meta', '上一版本条目：' + item.prev_id));
    }
    reload();
  }

  function openMemoryEdit(item, onDone) {
    var m = ensureModal('编辑记忆条目');
    var body = m.body;
    var titleInp = el('input', 'xm-inp'); titleInp.placeholder = '标题'; titleInp.value = item.title || '';
    var contentTa = document.createElement('textarea'); contentTa.className = 'xm-inp'; contentTa.style.cssText = 'min-height:180px;padding:8px;line-height:1.6;resize:vertical';
    contentTa.value = item.content || item.summary || '';
    var tagsInp = el('input', 'xm-inp'); tagsInp.placeholder = '标签（逗号分隔）'; tagsInp.value = item.tags || '';
    var impInp = el('input', 'xm-inp'); impInp.type = 'number'; impInp.step = '0.05'; impInp.min = '0'; impInp.max = '1'; impInp.style.width = '90px'; impInp.value = String(item.importance != null ? item.importance : 0.7);
    var obsInp = el('input', 'xm-inp'); obsInp.placeholder = '时间 YYYY-MM-DD HH:MM:SS'; obsInp.value = item.observed_at || '';
    body.appendChild(kvRow('标题', titleInp));
    body.appendChild(contentTa);
    body.appendChild(kvRow('标签', tagsInp));
    body.appendChild(kvRow('重要度', impInp));
    body.appendChild(kvRow('时间', obsInp));
    var acts = el('div', 'xm-modal-actions');
    var save = el('button', 'act', '保存（生成新版本）'); save.type = 'button';
    var cancel = el('button', 'act', '取消'); cancel.type = 'button'; cancel.onclick = function () { closeModal(); };
    var st = el('div', 'xm-chunk-meta', '');
    save.onclick = async function () {
      if (!contentTa.value.trim()) { toastSafe('内容不能为空'); return; }
      save.disabled = true; st.textContent = '正在保存…';
      try {
        var r = await action('memory.update', {
          id: item.id, title: titleInp.value.trim(), content: contentTa.value,
          tags: tagsInp.value.trim(), importance: parseFloat(impInp.value || '0.7'),
          observed_at: obsInp.value.trim()
        });
        if (r && r.ok) { toastSafe(r.message || '已保存'); closeModal(); if (onDone) onDone(); }
        else { st.textContent = (r && r.message) || '保存失败'; save.disabled = false; }
      } catch (e) { st.textContent = '保存失败：' + (e && e.message ? e.message : e); save.disabled = false; }
    };
    acts.appendChild(save); acts.appendChild(cancel); body.appendChild(st); body.appendChild(acts);
  }

  function openEntityMerge(caseId, onDone) {
    if (!caseId) return;
    var m = ensureModal('实体别名合并');
    var body = m.body;
    body.appendChild(el('div', 'xm-empty', '正在读取案件实体…'));
    action('memory.entities', { case_id: caseId, limit: 100 }).then(function (r) {
      clear(body);
      if (!r || r.ok === false) { body.appendChild(el('div', 'xm-err', (r && r.message) || '读取实体失败')); return; }
      var ents = r.entities || [];
      if (ents.length < 2) { body.appendChild(el('div', 'xm-empty', '实体数量不足，暂无可合并的别名')); return; }
      body.appendChild(el('div', 'xm-chunk-meta', '选择“别名（将被合并）”与“标准名（保留）”，仅同类型实体可合并；合并后链接迁移、别名记入标准实体 meta，可追溯。'));
      function mkSel() { var s = document.createElement('select'); s.className = 'xm-inp'; return s; }
      var selA = mkSel(), selB = mkSel();
      ents.forEach(function (e, i) {
        var label = (e.type_label || e.type || '') + '：' + e.name + '（' + (e.item_count || 0) + '）';
        var oa = document.createElement('option'); oa.value = String(i); oa.textContent = label; selA.appendChild(oa);
        var ob = document.createElement('option'); ob.value = String(i); ob.textContent = label; selB.appendChild(ob);
      });
      if (ents.length > 1) selB.value = '1';
      body.appendChild(kvRow('别名（合并掉）', selA));
      body.appendChild(kvRow('标准名（保留）', selB));
      var st = el('div', 'xm-chunk-meta', ''); body.appendChild(st);
      var acts = el('div', 'xm-modal-actions');
      var ok = el('button', 'act', '确认合并'); ok.type = 'button';
      ok.onclick = async function () {
        var ea = ents[parseInt(selA.value, 10)], eb = ents[parseInt(selB.value, 10)];
        if (!ea || !eb || ea.id === eb.id) { st.textContent = '请选择两个不同的实体'; return; }
        ok.disabled = true; st.textContent = '正在合并…';
        try {
          var rr = await action('memory.entity.merge', { case_id: caseId, from_id: ea.id, to_id: eb.id, type: ea.type });
          if (rr && rr.ok) { toastSafe(rr.message || '已合并'); closeModal(); if (onDone) onDone(); }
          else { st.textContent = (rr && rr.message) || '合并失败'; ok.disabled = false; }
        } catch (e) { st.textContent = '合并失败：' + (e && e.message ? e.message : e); ok.disabled = false; }
      };
      var cancel = el('button', 'act', '取消'); cancel.type = 'button'; cancel.onclick = closeModal;
      acts.appendChild(ok); acts.appendChild(cancel); body.appendChild(acts);
    }).catch(function (e) { clear(body); body.appendChild(el('div', 'xm-err', '读取实体失败：' + (e && e.message ? e.message : e))); });
  }

  function openRelatedByName(caseId, name) {
    if (!name) return;
    var m = ensureModal('跨素材关联：' + name);
    var body = m.body;
    body.appendChild(el('div', 'xm-empty', '正在关联同一实体在不同素材中的出现…'));
    action('memory.related', { case_id: caseId || '', q: name, depth: 2, limit: 20 }).then(function (r) {
      clear(body);
      if (!r || r.ok === false) { body.appendChild(el('div', 'xm-err', (r && r.message) || '关联查询失败')); return; }
      var occ = r.occurrences || [];
      body.appendChild(el('div', 'xm-add-title', '出现位置（' + occ.length + ' 份素材）'));
      var list = el('div', 'xm-results');
      occ.forEach(function (h) {
        var card = el('div', 'xm-hit');
        var hd = el('div', 'xm-hit-head');
        hd.appendChild(el('span', 'xm-badge', TYPE_CN[h.type] || h.type_label || h.type || ''));
        var tb = el('button', 'xm-hit-title', h.title || '（无标题）'); tb.type = 'button'; tb.onclick = function () { openMemoryDetail(h.item_id); };
        hd.appendChild(tb);
        hd.appendChild(el('span', 'xm-badge dim', fmtTime(h.observed_at)));
        card.appendChild(hd);
        card.appendChild(el('div', 'xm-snippet', h.summary || ''));
        var meta = el('div', 'xm-hit-meta');
        meta.appendChild(el('span', '', '来源 ' + (h.source_table || '—') + (h.source_id ? ' / ' + abbr(h.source_id, 16) : '')));
        var btns = el('div', 'xm-hit-actions');
        var db = el('button', 'act', '查看详情'); db.type = 'button'; db.onclick = function () { openMemoryDetail(h.item_id); }; btns.appendChild(db);
        meta.appendChild(btns); card.appendChild(meta); list.appendChild(card);
      });
      if (!occ.length) list.appendChild(el('div', 'xm-empty', '未找到该实体的跨素材出现记录'));
      body.appendChild(list);
      var rels = r.related_entities || [];
      if (rels.length) {
        body.appendChild(el('div', 'xm-add-title', '共现实体（二跳关联）'));
        var entBox = el('div', 'xm-ents');
        rels.forEach(function (e) {
          var b = el('button', 'xm-ent', (e.type_label || e.type || '') + '：' + e.name + '（' + e.count + '）'); b.type = 'button';
          b.onclick = function () { openRelatedByName(caseId, e.name); };
          entBox.appendChild(b);
        });
        body.appendChild(entBox);
      }
      if (r.paths && r.paths.length) {
        var pd = document.createElement('details'); pd.className = 'xm-fold';
        var ps = document.createElement('summary'); ps.textContent = '多跳路径（' + r.paths.length + '）'; pd.appendChild(ps);
        var pb = el('div', 'xm-fold-body');
        r.paths.forEach(function (p) { pb.appendChild(kvRow('', (p.from_entity || '') + ' → 《' + (p.via_item_title || p.via_item_id || '') + '》 → ' + (p.to_entity || ''))); });
        pd.appendChild(pb); body.appendChild(pd);
      }
      if (r.kg_search) {
        var kd = document.createElement('details'); kd.className = 'xm-fold';
        var ks = document.createElement('summary'); ks.textContent = '知识图谱联动（kg）'; kd.appendChild(ks);
        var kb = el('div', 'xm-fold-body');
        var txt = JSON.stringify(r.kg_search).slice(0, 600);
        kb.appendChild(el('div', 'xm-chunk-meta', txt));
        kd.appendChild(kb); body.appendChild(kd);
      }
    }).catch(function (e) { clear(body); body.appendChild(el('div', 'xm-err', '关联查询失败：' + (e && e.message ? e.message : e))); });
  }

  /* ================= 结果卡片渲染（面板与全局弹窗共用） ================= */
  function renderHitCard(h, opts) {
    opts = opts || {};
    var card = el('div', 'xm-hit'); card.setAttribute('data-item-id', h.item_id || '');
    var head = el('div', 'xm-hit-head');
    if (opts.mergeBox) {
      var ck = document.createElement('input'); ck.type = 'checkbox'; ck.className = 'xm-hit-ck'; ck.title = '勾选后可合并所选记忆';
      ck.checked = opts.mergeBox.has(h.item_id);
      ck.onchange = function () { if (ck.checked) opts.mergeBox.set(h.item_id, true); else opts.mergeBox.delete(h.item_id); if (opts.onMergeChange) opts.onMergeChange(); };
      head.appendChild(ck);
    }
    head.appendChild(el('span', 'xm-badge', TYPE_CN[h.type] || h.type_label || h.type || '记忆'));
    if (h.subtype) head.appendChild(el('span', 'xm-badge dim', h.subtype));
    var tb = el('button', 'xm-hit-title', h.title || '（无标题）'); tb.type = 'button'; tb.title = '点击查看记忆详情';
    tb.onclick = function () { openMemoryDetail(h.item_id, { onChanged: opts.onChanged }); };
    head.appendChild(tb);
    if (h.pinned) head.appendChild(el('span', 'xm-badge pin', '已固定'));
    if (h.review_state === 'flagged') head.appendChild(el('span', 'xm-badge warn', '待确认'));
    if (h.observed_at) head.appendChild(el('span', 'xm-badge dim', fmtTime(h.observed_at)));
    card.appendChild(head);
    var sn = el('div', 'xm-snippet');
    if (h.snippet_html) sn.innerHTML = h.snippet_html; else sn.textContent = h.snippet || h.summary || '';
    card.appendChild(sn);
    if (h.entities && h.entities.length) {
      var eb = el('div', 'xm-ents');
      h.entities.slice(0, 8).forEach(function (e) {
        var b = el('button', 'xm-ent', (e.type_label || e.type || '') + '：' + (e.name || '')); b.type = 'button'; b.title = '查看该实体在不同素材中的出现';
        b.onclick = function () { openRelatedByName(h.case_id, e.name); };
        eb.appendChild(b);
      });
      card.appendChild(eb);
    }
    var meta = el('div', 'xm-hit-meta');
    var srcTxt = '来源 ' + (h.source_table || '—');
    if (h.source_id) srcTxt += ' / ' + abbr(h.source_id, 18);
    meta.appendChild(el('span', '', srcTxt));
    if (h.score != null) meta.appendChild(el('span', '', '相关度 ' + Number(h.score || 0).toFixed(2)));
    meta.appendChild(el('span', '', '置信 ' + Number(h.confidence || 0).toFixed(2)));
    if (h.retrieval) meta.appendChild(el('span', '', h.retrieval === 'browse' ? '最近' : (h.retrieval === 'fallback_like' ? '精确匹配' : (h.retrieval === 'hybrid_local' || h.retrieval === 'semantic_local' ? '语义混合' : 'BM25F混合'))));
    if (h.score_detail) {
      var sd = h.score_detail;
      var parts = [];
      if (sd.bm25) parts.push('BM25 ' + Number(sd.bm25).toFixed(2));
      if (sd.field) parts.push('字段 +' + Number(sd.field).toFixed(2));
      if (sd.entity) parts.push('实体 +' + Number(sd.entity).toFixed(2));
      if (sd.phrase) parts.push('短语 +' + Number(sd.phrase).toFixed(2));
      if (sd.semantic_cos) parts.push('语义 ' + Number(sd.semantic_cos).toFixed(2));
      if (sd.decay_factor && Math.abs(sd.decay_factor - 1) > 0.005) parts.push('时效 ×' + Number(sd.decay_factor).toFixed(2));
      if (parts.length) {
        var sds = el('span', '', '分项：' + parts.join(' · '));
        sds.title = '可解释打分明细：BM25 / 字段加权 / 实体 / 短语 / 本地语义余弦 / 时效衰减'; meta.appendChild(sds);
      }
    }
    if (opts.showCase && h.case_id) meta.appendChild(el('span', 'xm-badge dim', abbr(h.case_id, 16)));
    var btns = el('div', 'xm-hit-actions');
    var db = el('button', 'act', '详情'); db.type = 'button'; db.onclick = function () { openMemoryDetail(h.item_id, { onChanged: opts.onChanged }); };
    btns.appendChild(db);
    if (h.ref) {
      var sb = el('button', 'act', '定位来源'); sb.type = 'button';
      sb.onclick = function () {
        if (!jumpToRef(h.ref)) {
          toastSafe('来源详情入口不可用，已打开记忆详情查看原文件路径与分块指针');
          openMemoryDetail(h.item_id, { onChanged: opts.onChanged });
        }
      };
      btns.appendChild(sb);
    }
    meta.appendChild(btns);
    card.appendChild(meta);
    return card;
  }

  /* ================= 案件详情内面板 ================= */
  var panelRefreshMap = new WeakMap();
  function notifyPanelChange(caseId) {
    // 找到同案件面板并刷新回忆/统计（轻量）
    try {
      var panels = document.querySelectorAll('.xm-panel[data-xm-case]');
      for (var i = 0; i < panels.length; i++) {
        if (panels[i].getAttribute('data-xm-case') === String(caseId)) {
          var fn = panelRefreshMap.get(panels[i]);
          if (typeof fn === 'function') fn();
        }
      }
    } catch (e) {}
  }

  function attachCaseDetail(box, caseId, detail) {
    if (!box || !caseId) return;
    injectStyle();
    // 避免重复注入
    var existing = box.querySelector('.xm-panel[data-xm-case="' + String(caseId).replace(/"/g, '\\"') + '"]');
    if (existing) return;
    var wrap = el('div', 'xm-panel');
    wrap.setAttribute('data-xm-case', String(caseId));
    wrap.innerHTML =
      '<div class="xm-head">' +
        '<div class="xm-title"><b>记忆与知识库</b><span class="xm-sub">长期记忆 · 多级摘要 · 跨素材关联 · 可溯源</span></div>' +
        '<div class="xm-head-actions">' +
          '<button class="act" data-xm="recall" type="button" title="刷新案件摘要与主动召回">摘要/召回</button>' +
          '<button class="act" data-xm="consolidate" type="button" title="合并重复、补链、更新摘要与冲突检测">巩固记忆</button>' +
          '<button class="act" data-xm="rebuild" type="button" title="从原始素材与人工笔记重建分块/倒排/实体/摘要">重建索引</button>' +
          '<button class="act" data-xm="embed-local" type="button" title="构建本地离线语义向量（local_ngram_v1，无外部依赖，双端可用）">构建向量</button>' +
          '<button class="act" data-xm="embed-ext" type="button" title="用「设置 → 长期记忆 · 向量检索」配置的 OpenAI 兼容嵌入服务生成外部语义向量（未配置时如实提示）">外部嵌入</button>' +
        '</div>' +
      '</div>' +
      '<div class="xm-recall" data-xm-recall hidden></div>' +
      '<div class="xm-search">' +
        '<input class="xm-inp xm-inp-q" data-xm-q type="text" placeholder="检索本案件记忆：人名 / 车牌 / 金额 / 证据号 / 自然语言问题" maxlength="180">' +
        '<select class="xm-inp" data-xm-type aria-label="类型过滤"></select>' +
        '<select class="xm-inp" data-xm-range aria-label="时间范围">' +
          '<option value="">全部时间</option><option value="7d">近 7 天</option><option value="30d">近 30 天</option><option value="year">今年</option>' +
        '</select>' +
        '<label class="xm-chunk-meta" style="display:flex;align-items:center;gap:4px;white-space:nowrap"><input type="checkbox" data-xm-sem>语义</label>' +
        '<button class="act" data-xm="search" type="button">搜索</button>' +
        '<button class="act" data-xm="search-clear" type="button" title="清空条件">清空</button>' +
      '</div>' +
      '<div class="xm-chips" data-xm-chips></div>' +
      '<div class="xm-results" data-xm-results></div>' +
      '<div class="xm-more" data-xm-more hidden><button class="act" data-xm="more" type="button">加载更多</button><span class="xm-chunk-meta" data-xm-more-info></span></div>' +
      '<details class="xm-fold" data-xm-fold="pinned"><summary>已固定 / 待确认 / 信息冲突</summary><div class="xm-fold-body" data-xm-warn></div></details>' +
      '<details class="xm-fold" data-xm-fold="timeline"><summary>案件记忆时间线（之前做过什么）</summary><div class="xm-fold-body" data-xm-timeline></div></details>' +
      '<details class="xm-fold" data-xm-fold="entities"><summary>关键实体（点击查看跨素材出现）</summary><div class="xm-fold-body" data-xm-entities></div></details>' +
      '<div class="xm-add">' +
        '<div class="xm-add-title">添加人工笔记（双写案件记忆，可固定防遗忘）</div>' +
        '<div class="xm-add-row">' +
          '<input class="xm-inp xm-inp-title" data-xm-note-title type="text" placeholder="标题（可选）" maxlength="120">' +
          '<input class="xm-inp xm-inp-content" data-xm-note-content type="text" placeholder="笔记内容（必填）" maxlength="3800">' +
        '</div>' +
        '<div class="xm-add-row">' +
          '<input class="xm-inp" data-xm-note-tags type="text" placeholder="标签（逗号分隔）" style="flex:1 1 140px" maxlength="80">' +
          '<input class="xm-inp" data-xm-note-imp type="number" min="0" max="1" step="0.05" value="0.75" title="重要度 0-1" style="width:76px">' +
          '<label class="xm-chunk-meta" style="display:flex;align-items:center;gap:4px"><input type="checkbox" data-xm-note-pin>固定</label>' +
          '<button class="act" data-xm="add-note" type="button">添加笔记</button>' +
        '</div>' +
      '</div>';
    // type options
    var typeSel = wrap.querySelector('[data-xm-type]');
    TYPE_OPTS.forEach(function (o) { var op = document.createElement('option'); op.value = o[0]; op.textContent = o[1]; typeSel.appendChild(op); });
    box.appendChild(wrap);

    var qInp = wrap.querySelector('[data-xm-q]');
    var rangeSel = wrap.querySelector('[data-xm-range]');
    var recallBox = wrap.querySelector('[data-xm-recall]');
    var chipsBox = wrap.querySelector('[data-xm-chips]');
    var resultsBox = wrap.querySelector('[data-xm-results]');
    var moreBox = wrap.querySelector('[data-xm-more]');
    var moreInfo = wrap.querySelector('[data-xm-more-info]');
    var warnBox = wrap.querySelector('[data-xm-warn]');
    var tlBox = wrap.querySelector('[data-xm-timeline]');
    var entBox = wrap.querySelector('[data-xm-entities]');
    var titleInp = wrap.querySelector('[data-xm-note-title]');
    var contentInp = wrap.querySelector('[data-xm-note-content]');
    var tagsInp = wrap.querySelector('[data-xm-note-tags]');
    var impInp = wrap.querySelector('[data-xm-note-imp]');
    var pinCk = wrap.querySelector('[data-xm-note-pin]');
    var semCk = wrap.querySelector('[data-xm-sem]');

    var state = {
      caseId: String(caseId), q: '', type: '', range: '', offset: 0, limit: 10, session: '',
      hits: [], hasMore: false, busy: false, recall: null, mergeSel: new Map(), semantic: false
    };
    var disposed = false;

    function setBusy(v) {
      state.busy = !!v;
      wrap.querySelectorAll('button[data-xm]').forEach(function (b) { if (b.getAttribute('data-xm') !== 'more') b.disabled = state.busy; });
      moreInfo.textContent = state.busy ? '正在处理…' : '';
    }
    function errText(e) { return (e && e.message) ? e.message : String(e || '未知错误'); }

    function renderChips() {
      clear(chipsBox);
      var r = state.recall || {};
      var s = r.stats || {};
      if (s.items == null) return;
      var chips = [
        ['材料 ' + (s.items || 0) + ' 条', ''],
        ['分块 ' + (s.chunks || 0) + ' 段', ''],
        ['实体 ' + (s.entities || 0) + ' 个', ''],
        ['已固定 ' + (s.pinned || 0), s.pinned ? 'ok' : ''],
        ['待确认 ' + (s.pending || 0), s.pending ? 'warn' : ''],
        ['冲突 ' + (s.conflicts_open || 0), s.conflicts_open ? 'err' : '']
      ];
      chips.forEach(function (c) { chipsBox.appendChild(el('span', 'xm-chip ' + c[1], c[0])); });
      if (state.mergeSel && state.mergeSel.size >= 2) {
        var mb = el('button', 'act', '合并所选（' + state.mergeSel.size + '）'); mb.type = 'button';
        mb.onclick = async function () {
          if (!confirm('确认将选中的 ' + state.mergeSel.size + ' 条记忆合并为一条？原条目保留历史版本。')) return;
          setBusy(true);
          try {
            var rr = await action('memory.merge', { item_ids: Array.from(state.mergeSel.keys()) });
            if (rr && rr.ok) { toastSafe(rr.message || '已合并'); state.mergeSel.clear(); await loadRecall(false); await doSearch(true); }
            else toastSafe((rr && rr.message) || '合并失败');
          } catch (e) { toastSafe('合并失败：' + errText(e)); }
          setBusy(false);
        };
        chipsBox.appendChild(mb);
      }
    }

    function renderRecall() {
      var r = state.recall;
      clear(recallBox);
      if (!r || r.ok === false) { recallBox.hidden = true; return; }
      var key = 'xm_recall_dismiss_' + state.caseId;
      var dismissed = false;
      try { dismissed = localStorage.getItem(key) === '1'; } catch (e) {}
      recallBox.hidden = false;
      var head = el('div', 'xm-recall-head');
      head.appendChild(el('span', '', '案件记忆摘要 · 主动召回'));
      var tools = el('span', '');
      var tog = el('button', 'xm-x', '收起'); tog.type = 'button'; tog.style.fontSize = '10.5px';
      var dis = el('button', 'xm-x', '×'); dis.type = 'button'; dis.title = '关闭主动召回提示（摘要仍可在下方查看）';
      tools.appendChild(tog); tools.appendChild(dis); head.appendChild(tools);
      recallBox.appendChild(head);
      var body = el('div', 'xm-recall-body' + (dismissed ? ' collapsed' : ''), (r.summary && r.summary.content) || '暂无案件摘要，点击“摘要/召回”或“巩固记忆”生成。');
      recallBox.appendChild(body);
      tog.onclick = function () { body.classList.toggle('collapsed'); tog.textContent = body.classList.contains('collapsed') ? '展开' : '收起'; };
      dis.onclick = function () { try { localStorage.setItem(key, '1'); } catch (e) {} recallBox.hidden = true; };
      // 固定/待确认/冲突
      clear(warnBox);
      var pinned = r.pinned || [], pending = r.pending || [], conflicts = r.conflicts || [];
      if (!pinned.length && !pending.length && !conflicts.length) warnBox.appendChild(el('div', 'xm-empty', '暂无已固定、待确认或冲突信息'));
      pinned.forEach(function (it) {
        var row = el('div', 'xm-row');
        row.appendChild(el('span', 'xm-badge pin', '固定'));
        var tb = el('button', 'xm-hit-title', it.title || ''); tb.type = 'button'; tb.style.fontSize = '11.5px'; tb.onclick = function () { openMemoryDetail(it.id); };
        row.appendChild(tb);
        var ub = el('button', 'act', '取消固定'); ub.type = 'button'; ub.onclick = async function () { try { var rr = await action('memory.unpin', { id: it.id }); if (rr && rr.ok) { toastSafe(rr.message || '已取消固定'); loadRecall(false); } } catch (e) { toastSafe(errText(e)); } };
        row.appendChild(ub); warnBox.appendChild(row);
      });
      pending.forEach(function (it) {
        var row = el('div', 'xm-row');
        row.appendChild(el('span', 'xm-badge warn', '待确认'));
        var tb = el('button', 'xm-hit-title', it.title || ''); tb.type = 'button'; tb.style.fontSize = '11.5px'; tb.onclick = function () { openMemoryDetail(it.id); };
        row.appendChild(tb);
        row.appendChild(el('span', 'xm-chunk-meta', '置信 ' + Number(it.confidence || 0).toFixed(2)));
        var cb = el('button', 'act', '确认无误'); cb.type = 'button'; cb.onclick = async function () { try { var rr = await action('memory.review', { item_id: it.id, action: 'confirm' }); if (rr && rr.ok) { toastSafe('已确认'); loadRecall(false); } } catch (e) { toastSafe(errText(e)); } };
        row.appendChild(cb); warnBox.appendChild(row);
      });
      conflicts.forEach(function (c) {
        var row = el('div', 'xm-row');
        row.appendChild(el('span', 'xm-badge err', '冲突'));
        row.appendChild(el('span', '', (c.key || '') + '：' + (c.value_a || '') + ' ≠ ' + (c.value_b || '')));
        function mk(label, choice) {
          var b = el('button', 'act', label); b.type = 'button';
          b.onclick = async function () {
            try {
              var rr = await action('memory.conflict.resolve', { conflict_id: c.id, choice: choice });
              if (rr && rr.ok) { toastSafe('已处理冲突'); loadRecall(false); } else toastSafe((rr && rr.message) || '处理失败');
            } catch (e) { toastSafe(errText(e)); }
          };
          row.appendChild(b);
        }
        mk('保留A', 'a'); mk('保留B', 'b'); mk('均保留', 'keep_both');
        warnBox.appendChild(row);
      });
      // 时间线
      clear(tlBox);
      var tl = r.timeline || [];
      if (!tl.length) tlBox.appendChild(el('div', 'xm-empty', '暂无时间线记录'));
      tl.forEach(function (it) {
        var row = el('div', 'xm-row');
        row.appendChild(el('span', 'xm-time', fmtTime(it.observed_at || it.updated_at)));
        row.appendChild(el('span', 'xm-badge dim', TYPE_CN[it.type] || it.type_label || it.type || ''));
        var tb = el('button', 'xm-hit-title', it.title || ''); tb.type = 'button'; tb.style.fontSize = '11.5px'; tb.style.fontWeight = '500'; tb.onclick = function () { openMemoryDetail(it.id); };
        row.appendChild(tb); tlBox.appendChild(row);
      });
      // 实体
      clear(entBox);
      var ents = r.entities || [];
      if (!ents.length) entBox.appendChild(el('div', 'xm-empty', '暂无实体'));
      var echip = el('div', 'xm-ents');
      ents.forEach(function (e) {
        var b = el('button', 'xm-ent', (e.type_label || e.type || '') + '：' + e.name + '（' + (e.item_count || 0) + '）'); b.type = 'button';
        b.onclick = function () { openRelatedByName(state.caseId, e.name); };
        echip.appendChild(b);
      });
      entBox.appendChild(echip);
      var mergeBtn = el('button', 'act', '别名合并…'); mergeBtn.type = 'button'; mergeBtn.style.marginTop = '6px';
      mergeBtn.title = '将同一实体的不同称呼（如“老张”与“张伟”）合并，保留别名记录与全部关联';
      mergeBtn.onclick = function () { openEntityMerge(state.caseId, function () { loadRecall(false); }); };
      entBox.appendChild(mergeBtn);
    }

    async function loadRecall(force) {
      if (disposed) return;
      try {
        var r = await action('memory.recall', { case_id: state.caseId, sync: 1, force: force ? 1 : 0 });
        if (disposed) return;
        if (!r || r.ok === false) {
          recallBox.hidden = false; clear(recallBox);
          recallBox.appendChild(el('div', 'xm-err', '读取记忆摘要失败：' + ((r && r.message) || '未知错误')));
          return;
        }
        state.recall = r; renderChips(); renderRecall();
      } catch (e) {
        if (disposed) return;
        recallBox.hidden = false; clear(recallBox);
        recallBox.appendChild(el('div', 'xm-err', '读取记忆摘要失败：' + errText(e)));
      }
    }

    function renderResults(append) {
      if (!append) { clear(resultsBox); state.hits = []; }
      var r = state.recall || {};
      var list = resultsBox;
      if (!state.hits.length) {
        if (!append) list.appendChild(el('div', 'xm-empty', state.q ? ('未找到与「' + state.q + '」匹配的记忆片段，可尝试更换关键词或点击“重建索引”。') : '输入关键词开始检索；留空搜索可浏览最近记忆。'));
      } else {
        if (!append) list.appendChild(el('div', 'xm-add-title', state.q ? ('检索结果（' + state.hits.length + ' 条，按相关度重排）') : '最近记忆（按重要度/固定/时间排序）'));
        state.hits.forEach(function (h) {
          list.appendChild(renderHitCard(h, {
            mergeBox: state.mergeSel,
            onMergeChange: function () { renderChips(); },
            onChanged: function () { loadRecall(false); },
            showCase: false
          }));
        });
      }
      moreBox.hidden = !state.hasMore;
    }

    async function doSearch(reset) {
      if (state.busy) return;
      setBusy(true);
      if (reset) { state.offset = 0; state.hits = []; state.hasMore = false; }
      var dr = dateRange(state.range);
      var args = {
        case_id: state.caseId, q: state.q, limit: state.limit, offset: state.offset,
        types: state.type || undefined, from: dr.from || undefined, to: dr.to || undefined,
        session_id: state.session || undefined, semantic: state.semantic ? 1 : 0
      };
      try {
        var r = await action('memory.search', args);
        if (disposed) { setBusy(false); return; }
        setBusy(false);
        if (!r || r.ok === false) {
          if (reset) { clear(resultsBox); resultsBox.appendChild(el('div', 'xm-err', '检索失败：' + ((r && r.message) || '未知错误'))); moreBox.hidden = true; }
          else toastSafe((r && r.message) || '检索失败');
          return;
        }
        if (r.session_id) state.session = r.session_id;
        var hits = r.hits || [];
        if (reset) { state.hits = hits; state.offset = hits.length; } else { state.hits = state.hits.concat(hits); state.offset = state.hits.length; }
        state.hasMore = !!r.has_more;
        state.lastMeta = { took: r.took_ms, mode: r.mode, semantic: r.semantic, chunks: r.chunks_indexed };
        var modeTxt = r.mode === 'browse' ? '浏览模式' : (r.mode === 'fallback_like' ? '精确匹配兜底' : (r.mode === 'hybrid_local' || r.mode === 'semantic_local' ? 'BM25F + 本地语义混合' : 'BM25F + 同义词扩展 + 实体/时效/MMR'));
        var expTxt = (r.expanded_terms && r.expanded_terms.length) ? (' · 扩展词：' + r.expanded_terms.slice(0, 6).join('/')) : '';
        moreInfo.textContent = (r.took_ms != null ? ('耗时 ' + r.took_ms + 'ms · ') : '') + modeTxt + expTxt;
        // 重建结果 DOM（追加时保留旧卡片会重复标题，简单重绘全部更稳）
        clear(resultsBox);
        if (!state.hits.length) {
          resultsBox.appendChild(el('div', 'xm-empty', state.q ? ('未找到与「' + state.q + '」匹配的记忆片段。') : '当前案件暂无记忆，可点击“摘要/召回”同步素材或手动添加笔记。'));
        } else {
          resultsBox.appendChild(el('div', 'xm-add-title', state.q ? ('检索结果（' + state.hits.length + ' 条，按相关度重排，可勾选多条合并）') : '最近记忆（按固定/重要度/时间排序，可勾选多条合并）'));
          state.hits.forEach(function (h) {
            resultsBox.appendChild(renderHitCard(h, {
              mergeBox: state.mergeSel,
              onMergeChange: function () { renderChips(); },
              onChanged: function () { loadRecall(false); },
              showCase: false
            }));
          });
          if (r.semantic_note && r.mode !== 'browse') resultsBox.appendChild(el('div', 'xm-chunk-meta', r.semantic_note));
        }
        moreBox.hidden = !state.hasMore;
        renderChips();
      } catch (e) {
        if (disposed) { setBusy(false); return; }
        setBusy(false);
        if (reset) { clear(resultsBox); resultsBox.appendChild(el('div', 'xm-err', '检索失败：' + errText(e))); }
        else toastSafe('检索失败：' + errText(e));
      }
    }

    // events
    if (semCk) semCk.onchange = function () { state.semantic = !!semCk.checked; state.session = ''; doSearch(true); };
    var searchBtn = wrap.querySelector('[data-xm="search"]');
    searchBtn.onclick = function () { state.q = qInp.value.trim(); state.type = typeSel.value; state.range = rangeSel.value; state.session = ''; doSearch(true); };
    qInp.addEventListener('keydown', function (ev) { if (ev.key === 'Enter' && !ev.isComposing && ev.keyCode !== 229) { ev.preventDefault(); searchBtn.click(); } });
    typeSel.onchange = function () { searchBtn.click(); };
    rangeSel.onchange = function () { searchBtn.click(); };
    wrap.querySelector('[data-xm="search-clear"]').onclick = function () { qInp.value = ''; typeSel.value = ''; rangeSel.value = ''; state.q = ''; state.type = ''; state.range = ''; state.session = ''; doSearch(true); };
    moreBox.querySelector('[data-xm="more"]').onclick = function () { if (state.hasMore && !state.busy) doSearch(false); };
    wrap.querySelector('[data-xm="recall"]').onclick = function () { loadRecall(true); };
    wrap.querySelector('[data-xm="consolidate"]').onclick = async function () {
      if (state.busy) return; setBusy(true);
      try {
        var r = await action('memory.consolidate', { case_id: state.caseId });
        if (r && r.ok) {
          var rr = (r.results && r.results[0]) || {};
          toastSafe('已巩固记忆：合并重复 ' + (r.merged_total || 0) + '，未解决冲突 ' + (r.conflicts_open_total || 0) + '，待确认 ' + (r.pending_total || 0));
          await loadRecall(false); await doSearch(true);
        } else toastSafe((r && r.message) || '巩固失败');
      } catch (e) { toastSafe('巩固失败：' + errText(e)); }
      setBusy(false);
    };
    wrap.querySelector('[data-xm="embed-local"]').onclick = async function () {
      if (state.busy) return; setBusy(true);
      try {
        var total = 0, remain = 0, ms = 0, round = 0;
        do {
          var r = await action('memory.embed_local', { case_id: state.caseId, limit: 5000 });
          if (!r || r.ok === false) { toastSafe((r && r.message) || '构建向量失败'); break; }
          total += r.processed || 0; remain = r.remaining || 0; ms += r.elapsed_ms || 0; round++;
        } while (remain > 0 && round < 20 && !disposed);
        toastSafe(remain > 0 ? ('已构建本地向量 ' + total + ' 块，剩余 ' + remain + ' 块（可再次点击继续）· ' + ms + 'ms') : ('本地向量构建完成：' + total + ' 块 · ' + ms + 'ms，后续可勾选“语义”混合检索'));
        await loadRecall(false);
      } catch (e) { toastSafe('构建向量失败：' + errText(e)); }
      setBusy(false);
    };
    wrap.querySelector('[data-xm="embed-ext"]').onclick = async function () {
      if (state.busy) return; setBusy(true);
      try {
        var r = await action('memory.embed', { case_id: state.caseId, limit: 64 });
        if (r && r.ok !== false) {
          var msg = r.message || ('已处理 ' + (r.processed || 0) + ' 块');
          toastSafe(msg + (r.degraded ? '（已降级为 ' + r.degraded + '）' : ''));
          await loadRecall(false);
        } else toastSafe((r && r.message) || '外部嵌入失败');
      } catch (e) { toastSafe('外部嵌入失败：' + errText(e)); }
      setBusy(false);
    };
    wrap.querySelector('[data-xm="rebuild"]').onclick = async function () {
      if (state.busy) return;
      if (!confirm('确认从原始素材与人工笔记重建该案件的分块、倒排索引、实体链接与摘要？人工笔记会保留。')) return;
      setBusy(true);
      try {
        var r = await action('memory.rebuild', { case_id: state.caseId, mode: 'full' });
        if (r && r.ok) { toastSafe('重建完成：' + (r.message || '')); await loadRecall(false); await doSearch(true); }
        else toastSafe((r && r.message) || '重建失败');
      } catch (e) { toastSafe('重建失败：' + errText(e)); }
      setBusy(false);
    };
    wrap.querySelector('[data-xm="add-note"]').onclick = async function () {
      if (state.busy) return;
      var content = contentInp.value.trim();
      if (!content) { toastSafe('请填写笔记内容'); return; }
      setBusy(true);
      try {
        var r = await action('memory.add', {
          case_id: state.caseId, title: titleInp.value.trim(), content: content,
          tags: tagsInp.value.trim(), importance: parseFloat(impInp.value || '0.75'), pinned: pinCk.checked
        });
        if (r && r.ok) {
          toastSafe('笔记已保存并抽取入记忆');
          titleInp.value = ''; contentInp.value = ''; tagsInp.value = ''; pinCk.checked = false;
          await loadRecall(false);
          state.q = (content.slice(0, 12)); qInp.value = ''; // 不清空搜索条件，直接刷新
          await doSearch(true);
        } else toastSafe((r && r.message) || '保存失败');
      } catch (e) { toastSafe('保存失败：' + errText(e)); }
      setBusy(false);
    };

    panelRefreshMap.set(wrap, function () { if (!disposed) loadRecall(false); });
    // 首次加载：主动召回（触发增量同步）+ 最近记忆
    (async function init() {
      qInp.value = ''; state.q = ''; state.type = ''; state.range = '';
      await loadRecall(false);
      await doSearch(true);
    })();
  }

  /* ================= 全局记忆检索弹窗 ================= */
  function openGlobalMemoryModal(initialQuery) {
    injectStyle();
    var m = ensureModal('记忆与知识库 · 全局检索');
    var body = m.body;
    var row = el('div', 'xm-search');
    var qInp = el('input', 'xm-inp xm-inp-q'); qInp.placeholder = '跨案件检索图片/视频/文档/口供/标注/3D/笔记…（留空浏览最近记忆）'; qInp.value = initialQuery || '';
    var typeSel = document.createElement('select'); typeSel.className = 'xm-inp';
    TYPE_OPTS.forEach(function (o) { var op = document.createElement('option'); op.value = o[0]; op.textContent = o[1]; typeSel.appendChild(op); });
    var rangeSel = document.createElement('select'); rangeSel.className = 'xm-inp';
    [['', '全部时间'], ['7d', '近 7 天'], ['30d', '近 30 天'], ['year', '今年']].forEach(function (o) { var op = document.createElement('option'); op.value = o[0]; op.textContent = o[1]; rangeSel.appendChild(op); });
    var sbtn = el('button', 'act', '搜索'); sbtn.type = 'button';
    var gsSemLbl = el('label', 'xm-chunk-meta', ''); gsSemLbl.style.cssText = 'display:flex;align-items:center;gap:4px;white-space:nowrap';
    var gsSem = document.createElement('input'); gsSem.type = 'checkbox'; gsSemLbl.appendChild(gsSem); gsSemLbl.appendChild(document.createTextNode('语义'));
    row.appendChild(qInp); row.appendChild(typeSel); row.appendChild(rangeSel); row.appendChild(gsSemLbl); row.appendChild(sbtn);
    body.appendChild(row);
    var info = el('div', 'xm-chunk-meta', ''); body.appendChild(info);
    var list = el('div', 'xm-results'); body.appendChild(list);
    var moreWrap = el('div', 'xm-more'); moreWrap.hidden = true;
    var moreBtn = el('button', 'act', '加载更多'); moreBtn.type = 'button'; moreWrap.appendChild(moreBtn); body.appendChild(moreWrap);
    var state = { q: initialQuery || '', type: '', range: '', offset: 0, limit: 10, hits: [], session: '', hasMore: false, busy: false, semantic: false };
    async function run(reset) {
      if (state.busy) return; state.busy = true;
      if (reset) { state.offset = 0; state.hits = []; }
      info.textContent = '正在检索…';
      var dr = dateRange(state.range);
      try {
        var r = await action('memory.search', { q: state.q, limit: state.limit, offset: state.offset, types: state.type || undefined, from: dr.from || undefined, to: dr.to || undefined, session_id: state.session || undefined, semantic: state.semantic ? 1 : 0 });
        state.busy = false;
        if (!r || r.ok === false) { info.textContent = '检索失败：' + ((r && r.message) || '未知错误'); return; }
        if (r.session_id) state.session = r.session_id;
        var hits = r.hits || [];
        if (reset) { state.hits = hits; state.offset = hits.length; } else { state.hits = state.hits.concat(hits); state.offset = state.hits.length; }
        state.hasMore = !!r.has_more;
        clear(list);
        if (!state.hits.length) list.appendChild(el('div', 'xm-empty', state.q ? '未找到匹配记忆，可换关键词或先打开对应案件同步记忆。' : '暂无记忆数据，请先在案件详情中同步/添加记忆。'));
        state.hits.forEach(function (h) { list.appendChild(renderHitCard(h, { showCase: true, onChanged: function () { run(true); } })); });
        info.textContent = '命中 ' + state.hits.length + ' 条' + (r.took_ms != null ? (' · 耗时 ' + r.took_ms + 'ms') : '') + ' · ' + (r.mode === 'browse' ? '浏览' : (r.mode === 'fallback_like' ? '精确匹配兜底' : (r.mode === 'hybrid_local' || r.mode === 'semantic_local' ? 'BM25F+本地语义混合' : 'BM25F 混合检索'))) + ((r.expanded_terms && r.expanded_terms.length) ? (' · 扩展：' + r.expanded_terms.slice(0, 5).join('/')) : '') + (r.semantic_note ? ' · ' + r.semantic_note : '');
        moreWrap.hidden = !state.hasMore;
      } catch (e) { state.busy = false; info.textContent = '检索失败：' + errText(e); }
    }
    gsSem.onchange = function () { state.semantic = !!gsSem.checked; state.session = ''; run(true); };
    sbtn.onclick = function () { state.q = qInp.value.trim(); state.type = typeSel.value; state.range = rangeSel.value; state.session = ''; run(true); };
    qInp.addEventListener('keydown', function (ev) { if (ev.key === 'Enter' && !ev.isComposing && ev.keyCode !== 229) { ev.preventDefault(); sbtn.click(); } });
    typeSel.onchange = function () { sbtn.click(); };
    rangeSel.onchange = function () { sbtn.click(); };
    moreBtn.onclick = function () { if (state.hasMore && !state.busy) run(false); };
    run(true);
  }

  /* ================= 助手引用增强 + 上传后自动同步 ================= */
  var lastSyncAll = 0;
  function syncAllThrottled() {
    var now = Date.now();
    if (now - lastSyncAll < 5000) return;
    lastSyncAll = now;
    try {
      action('memory.sync', {}).then(function (r) {
        if (r && r.ok) {
          // 静默同步：若用户正打开案件详情记忆面板，刷新摘要
          try {
            var dl = document.getElementById('detailFields');
            var panel = dl && dl.querySelector('.xm-panel[data-xm-case]');
            if (panel) { var fn = panelRefreshMap.get(panel); if (typeof fn === 'function') fn(); }
          } catch (e) {}
        }
      }).catch(function () {});
    } catch (e) {}
  }
  function enhanceCitations(root) {
    var scroll = root || document.getElementById('chatScroll');
    if (!scroll) return;
    var bubbles = scroll.querySelectorAll('.bubble');
    for (var bi = 0; bi < bubbles.length; bi++) {
      var b = bubbles[bi];
      if (b.getAttribute('data-xm-scan') === '1') continue;
      b.setAttribute('data-xm-scan', '1');
      var fullText = b.textContent || '';
      if (fullText.indexOf('已智能入库') >= 0 || fullText.indexOf('文件已智能入库') >= 0) syncAllThrottled();
      var ps = b.querySelectorAll('p');
      for (var pi = 0; pi < ps.length; pi++) {
        var p = ps[pi];
        var txt = p.textContent || '';
        if (!/\[mem:[A-Za-z0-9_:.\-]+\]/.test(txt)) continue;
        // 重建该段：纯文本 + 可点击引用标记
        clear(p);
        var re = /\[mem:([A-Za-z0-9_:.\-]+)\]/g;
        var last = 0, m;
        while ((m = re.exec(txt)) !== null) {
          if (m.index > last) p.appendChild(document.createTextNode(txt.slice(last, m.index)));
          (function (itemId) {
            var chip = el('button', 'xm-cite', '记忆 ' + itemId.slice(-6));
            chip.type = 'button'; chip.title = '查看记忆引用：' + itemId + '（点击定位原素材）';
            chip.setAttribute('data-mem-ref', itemId);
            chip.onclick = function (ev) { ev.preventDefault(); ev.stopPropagation(); openMemoryDetail(itemId); };
            p.appendChild(chip);
          })(m[1]);
          last = m.index + m[0].length;
        }
        if (last < txt.length) p.appendChild(document.createTextNode(txt.slice(last)));
      }
    }
  }
  function installAssistantObserver() {
    var scroll = document.getElementById('chatScroll');
    if (!scroll) return false;
    enhanceCitations(scroll);
    if (scroll.getAttribute('data-xm-obs') === '1') return true;
    scroll.setAttribute('data-xm-obs', '1');
    try {
      var mo = new MutationObserver(function () { enhanceCitations(scroll); });
      mo.observe(scroll, { childList: true, subtree: true, characterData: true });
    } catch (e) {}
    return true;
  }
  function installGlobalEntry() {
    if (document.getElementById('xmGlobalBtn')) return true;
    var comp = document.querySelector('.composer');
    if (!comp) return false;
    var btn = el('button', 'mic', '记');
    btn.id = 'xmGlobalBtn'; btn.type = 'button'; btn.title = '记忆与知识库：跨案件检索长期记忆';
    btn.style.fontSize = '14px'; btn.style.fontWeight = '600';
    btn.onclick = function () { openGlobalMemoryModal(''); };
    comp.insertBefore(btn, comp.firstChild);
    return true;
  }

  // 暴露接口
  window.XzInnovMemory = {
    __installed: true,
    attachCaseDetail: attachCaseDetail,
    openDetail: openMemoryDetail,
    openGlobal: openGlobalMemoryModal,
    search: function (q) { return action('memory.search', q || {}); },
    get: function (id) { return action('memory.get', { id: id }); },
    context: function (args) { return action('memory.context', args || {}); },
    recall: function (args) { return action('memory.recall', args || {}); }
  };

  var tries = 0;
  function boot() {
    var ok1 = installAssistantObserver();
    var ok2 = installGlobalEntry();
    if ((!ok1 || !ok2) && tries < 60) { tries++; setTimeout(boot, 250); }
  }
  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', boot);
  else boot();
  // 助手区可能在登录后才渲染，周期性确保监听（低成本）
  setTimeout(function () { try { installAssistantObserver(); installGlobalEntry(); } catch (e) {} }, 1800);
})();
