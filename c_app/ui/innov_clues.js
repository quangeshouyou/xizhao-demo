/* innov_clues.js - 犀照「多模态询问线索时间线」前端面板（双端同源）
 * 挂载：案件详情 → window.XzClues.attachCaseDetail(box, caseId)
 * 后端接口（基址 window.__xzApiBase || 'http://127.0.0.1:8766'）：
 *   POST /clues/add    {case_id, modality, kind, label, confidence?, source?, payload?, ...}
 *   POST /clues/list   {case_id, limit?, modality?, kind?, since?, until?, q?}
 *   POST /clues/clear  {case_id, id?|clue_uid?|session_id?|modality?|kind?}（无过滤会被后端拒绝）
 * 功能：按案件展示多模态理解/手势/表情/唇语/语音产生的线索时间线；顶部各模态统计；
 *       模态/关键词过滤；添加线索（表单或粘贴 JSON）；逐条删除；清空本会话 / 按筛选清空；
 *       导出 JSON / Markdown（下载，失败回退剪贴板复制）；真实显示后端 ok:false 的 message。
 *
 * 供其它面板（多模态/手势/表情/唇语/语音）调用：
 *   window.XzClues.addClue({ modality:'gesture', kind:'gesture', label:'指向门口', confidence:0.8, source:'gesture_engine', payload:{...} })
 *   → 自动带上当前案件 case_id（或 clue.case_id），POST /clues/add，成功后刷新本面板。
 *   window.XzClues.listClues({case_id?, limit?, modality?, kind?, q?}) / clearClue({case_id, id?|session_id?|modality?})
 */
(function () {
  'use strict';
  if (typeof window !== 'undefined' && window.XzClues && window.XzClues.attachCaseDetail) return;
  var STYLE_ID = 'xzCluesStyle';
  var injected = false;

  /* 合法模态集（与后端 xz_clues.c 保持一致）与中文标签 */
  var MODALITIES = ['speech', 'sign', 'gesture', 'lip', 'face', 'text', 'manual'];
  var MODALITY_LABEL = {
    speech: '语音', sign: '手语', gesture: '手势', lip: '唇语',
    face: '表情', text: '文本', manual: '人工'
  };
  var KIND_HINT = 'micro_expression_candidate|silent_speech_candidate|sign_word|gesture|speech_text|nlu_intent|note';

  function injectStyle() {
    if (injected) return;
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.ac-root{margin:6px 0 4px;border:1px solid rgba(56,189,248,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,250,253,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.ac-root *{box-sizing:border-box}',
      '.ac-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.ac-title{font-size:14px;font-weight:700}',
      '.ac-sub{font-size:10.5px;color:#7a879f}',
      '.ac-tools{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}',
      '.ac-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.ac-btn:hover{border-color:rgba(56,189,248,.6);color:#0b6a8a;background:rgba(56,189,248,.06)}',
      '.ac-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.ac-btn.primary{background:linear-gradient(120deg,#0ea5e9,#38bdf8);border-color:transparent;color:#fff;font-weight:700}',
      '.ac-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.ac-btn.danger{color:#a32857;border-color:rgba(255,93,162,.35)}',
      '.ac-btn.danger:hover{background:rgba(255,93,162,.08)}',
      '.ac-hint{font-size:10px;color:#7a879f;line-height:1.5;border:1px dashed rgba(56,189,248,.35);border-radius:8px;padding:4px 8px;background:rgba(56,189,248,.04)}',
      '.ac-stats{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.ac-stat{font-size:10px;padding:1px 8px;border-radius:8px;border:1px solid rgba(23,38,74,.1);background:#fff;color:#44506a}',
      '.ac-stat b{font-weight:700;color:#0b6a8a;margin-left:3px}',
      '.ac-stat.total{background:rgba(56,189,248,.08);border-color:rgba(56,189,248,.35)}',
      '.ac-filters{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.ac-select,.ac-input{border:1px solid rgba(23,38,74,.14);border-radius:8px;padding:4px 8px;font-size:11px;font-family:inherit;color:#1b2436;background:#fff;outline:none}',
      '.ac-select:focus,.ac-input:focus{border-color:rgba(56,189,248,.7);box-shadow:0 0 0 2px rgba(56,189,248,.12)}',
      '.ac-fcount{font-size:10px;color:#7a879f;margin-left:auto}',
      '.ac-form{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:7px}',
      '.ac-form-h{display:flex;align-items:center;gap:6px;font-size:11.5px;font-weight:700}',
      '.ac-grid{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:7px}',
      '.ac-field{display:flex;flex-direction:column;gap:2px;min-width:0}',
      '.ac-field span{font-size:10px;color:#5c6880}',
      '.ac-field.wide{grid-column:1/-1}',
      '.ac-textarea{width:100%;min-height:46px;resize:vertical;border:1px solid rgba(23,38,74,.14);border-radius:8px;padding:6px 8px;font-size:11px;font-family:inherit;color:#1b2436;background:#fff;outline:none;line-height:1.5}',
      '.ac-textarea:focus{border-color:rgba(56,189,248,.7);box-shadow:0 0 0 2px rgba(56,189,248,.12)}',
      '.ac-actions{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.ac-status{font-size:11px;color:#4a5670;white-space:pre-wrap}',
      '.ac-status.err{color:#a32857}.ac-status.ok{color:#1e7d4f}',
      '.ac-errbox{font-size:11px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:5px 8px;word-break:break-word;white-space:pre-wrap}',
      '.ac-list{display:flex;flex-direction:column;gap:6px}',
      '.ac-item{border:1px solid rgba(23,38,74,.08);border-left:3px solid #94a3b8;border-radius:9px;background:#fff;padding:7px 9px;display:flex;flex-direction:column;gap:3px}',
      '.ac-item.mod-speech{border-left-color:#0ea5e9}',
      '.ac-item.mod-sign{border-left-color:#8b5cf6}',
      '.ac-item.mod-gesture{border-left-color:#f59e0b}',
      '.ac-item.mod-lip{border-left-color:#ec4899}',
      '.ac-item.mod-face{border-left-color:#ef4444}',
      '.ac-item.mod-text{border-left-color:#14b8a6}',
      '.ac-item.mod-manual{border-left-color:#64748b}',
      '.ac-item-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.ac-time{font-size:10px;color:#5c6880;font-family:Consolas,monospace}',
      '.ac-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a}',
      '.ac-badge.speech{background:rgba(56,189,248,.14);border-color:rgba(56,189,248,.4);color:#0b6a8a}',
      '.ac-badge.sign{background:rgba(139,92,246,.14);border-color:rgba(139,92,246,.4);color:#5b21b6}',
      '.ac-badge.gesture{background:rgba(245,158,11,.16);border-color:rgba(245,158,11,.45);color:#8a6415}',
      '.ac-badge.lip{background:rgba(236,72,153,.13);border-color:rgba(236,72,153,.4);color:#a32857}',
      '.ac-badge.face{background:rgba(239,68,68,.12);border-color:rgba(239,68,68,.4);color:#b91c1c}',
      '.ac-badge.text{background:rgba(20,184,166,.13);border-color:rgba(20,184,166,.4);color:#0f766e}',
      '.ac-badge.manual{background:rgba(100,116,139,.14);border-color:rgba(100,116,139,.4);color:#475569}',
      '.ac-kind{font-size:10px;color:#5c6880;font-family:Consolas,monospace}',
      '.ac-conf{font-size:10px;color:#0b6a8a}',
      '.ac-del{margin-left:auto}',
      '.ac-label{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.ac-meta{font-size:10px;color:#7a879f;word-break:break-word}',
      '.ac-payload{font-size:10px;color:#51607a;background:rgba(23,38,74,.03);border-radius:6px;padding:3px 6px;word-break:break-all;white-space:pre-wrap}',
      '.ac-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '@media(max-width:760px){.ac-grid{grid-template-columns:repeat(2,minmax(0,1fr))}}'
    ].join('\n');
    (document.head || document.documentElement).appendChild(s);
    injected = true;
  }

  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text != null) e.textContent = String(text);
    return e;
  }
  function clear(n) { while (n && n.firstChild) n.removeChild(n.firstChild); }
  function str(v) { return v == null ? '' : String(v); }
  function clip(s, n) { s = String(s == null ? '' : s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function cloneShallow(o) {
    var r = {}, k;
    for (k in o) { if (Object.prototype.hasOwnProperty.call(o, k)) r[k] = o[k]; }
    return r;
  }

  /* ================= 纯逻辑（供 Node 自测与其他脚本复用） ================= */

  function modalityLabel(m) {
    var k = str(m).toLowerCase();
    return MODALITY_LABEL[k] || (k || '未知');
  }

  function normalizeClue(c) {
    c = (c && typeof c === 'object') ? c : {};
    var conf = Number(c.confidence);
    if (!isFinite(conf)) conf = 0;
    if (conf < 0) conf = 0;
    if (conf > 1) conf = 1;
    var payload;
    if (typeof c.payload === 'string') payload = c.payload;
    else if (c.payload == null) payload = 'null';
    else { try { payload = JSON.stringify(c.payload); } catch (e) { payload = 'null'; } }
    return {
      id: c.id != null ? c.id : null,
      clue_uid: str(c.clue_uid),
      case_id: str(c.case_id),
      session_id: str(c.session_id),
      ts: str(c.ts),
      modality: str(c.modality).toLowerCase(),
      kind: str(c.kind),
      label: str(c.label),
      confidence: conf,
      source: str(c.source),
      payload: payload,
      created_at: str(c.created_at)
    };
  }

  /* 按 ts 升序（同 ts 按 id 升序）；order='desc' 时反转 */
  function sortClues(list, order) {
    var arr = (Array.isArray(list) ? list.slice() : []);
    arr.sort(function (a, b) {
      var ta = str(a && a.ts), tb = str(b && b.ts);
      if (ta < tb) return -1;
      if (ta > tb) return 1;
      var ia = Number(a && a.id) || 0, ib = Number(b && b.id) || 0;
      return ia - ib;
    });
    if (str(order).toLowerCase() === 'desc') arr.reverse();
    return arr;
  }

  /* 本地过滤：modality 精确匹配；q 关键词在 label/kind/source/payload 中不区分大小写子串匹配 */
  function filterClues(list, opts) {
    opts = opts || {};
    var mod = str(opts.modality).toLowerCase();
    var q = str(opts.q).trim().toLowerCase();
    var arr = Array.isArray(list) ? list : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var c = normalizeClue(arr[i]);
      if (mod && c.modality !== mod) continue;
      if (q) {
        var hay = (c.label + '\n' + c.kind + '\n' + c.source + '\n' + c.payload).toLowerCase();
        if (hay.indexOf(q) < 0) continue;
      }
      out.push(c);
    }
    return out;
  }

  function countByModality(list) {
    var arr = Array.isArray(list) ? list : [];
    var counts = {}, i, m;
    for (i = 0; i < MODALITIES.length; i++) counts[MODALITIES[i]] = 0;
    for (i = 0; i < arr.length; i++) {
      m = str(arr[i] && arr[i].modality).toLowerCase();
      if (!m) m = 'unknown';
      counts[m] = (counts[m] || 0) + 1;
    }
    return counts;
  }

  function formatConfidence(v) {
    var n = Number(v);
    if (!isFinite(n)) return '';
    if (n < 0) n = 0;
    if (n > 1) n = 1;
    return Math.round(n * 100) + '%';
  }

  function formatTime(s) {
    s = str(s);
    if (!s) return '—';
    return s.replace('T', ' ').replace(/Z$/, '').slice(0, 19);
  }

  /* 表单 -> 线索请求对象；返回 {ok:true, clue} 或 {ok:false, message} */
  function buildCluePayload(form) {
    form = form || {};
    var modality = str(form.modality).trim().toLowerCase();
    if (!MODALITY_LABEL[modality]) {
      return { ok: false, message: 'modality 非法（允许：' + MODALITIES.join('|') + '）' };
    }
    var label = str(form.label).trim();
    if (!label) return { ok: false, message: '标签（label）不能为空' };
    var kind = str(form.kind).trim() || 'note';
    var source = str(form.source).trim();
    var out = { modality: modality, kind: kind, label: label };
    if (form.confidence !== '' && form.confidence != null) {
      var conf = Number(form.confidence);
      if (!isFinite(conf)) return { ok: false, message: '置信度必须为 0-1 的数字' };
      if (conf < 0) conf = 0;
      if (conf > 1) conf = 1;
      out.confidence = conf;
    }
    if (source) out.source = source;
    var note = str(form.note).trim();
    if (note) out.payload = { note: note };
    var sid = str(form.session_id).trim();
    if (sid) out.session_id = sid;
    return { ok: true, clue: out };
  }

  /* 粘贴 JSON -> 线索对象；必须是对象且包含 modality/label */
  function parseClueJson(text) {
    var s = str(text).trim();
    if (!s) return { ok: false, message: '请粘贴线索 JSON 对象' };
    var obj;
    try { obj = JSON.parse(s); }
    catch (e) { return { ok: false, message: 'JSON 解析失败：' + (e && e.message ? e.message : String(e)) }; }
    if (!obj || typeof obj !== 'object' || Object.prototype.toString.call(obj) === '[object Array]') {
      return { ok: false, message: '粘贴内容必须是 JSON 对象（{...}）' };
    }
    if (!obj.modality) return { ok: false, message: '粘贴的 JSON 缺少 modality' };
    if (!obj.label) return { ok: false, message: '粘贴的 JSON 缺少 label' };
    return { ok: true, clue: obj };
  }

  function escapeMdCell(s) {
    return str(s).replace(/\\/g, '\\\\').replace(/\|/g, '\\|').replace(/\r?\n/g, ' ').trim();
  }

  function formatExportJson(caseId, clues, nowIso) {
    var arr = sortClues(clues && clues.clues ? clues.clues : clues, 'asc');
    var norm = [];
    for (var i = 0; i < arr.length; i++) norm.push(normalizeClue(arr[i]));
    var payload = {
      case_id: str(caseId),
      exported_at: str(nowIso) || new Date().toISOString(),
      count: norm.length,
      stats: countByModality(norm),
      clues: norm
    };
    return JSON.stringify(payload, null, 2);
  }

  function formatExportMarkdown(caseId, clues, nowIso) {
    var arr = sortClues(clues && clues.clues ? clues.clues : clues, 'asc');
    var norm = [];
    var i, c;
    for (i = 0; i < arr.length; i++) norm.push(normalizeClue(arr[i]));
    var counts = countByModality(norm);
    var statParts = [];
    for (i = 0; i < MODALITIES.length; i++) {
      var m = MODALITIES[i];
      if (counts[m]) statParts.push(MODALITY_LABEL[m] + ' ' + counts[m]);
    }
    var lines = [];
    lines.push('# 询问线索时间线 - ' + escapeMdCell(caseId));
    lines.push('');
    lines.push('- 导出时间：' + escapeMdCell(nowIso || new Date().toISOString()));
    lines.push('- 线索总数：' + norm.length);
    lines.push('- 模态统计：' + (statParts.length ? statParts.join(' / ') : '无'));
    lines.push('');
    lines.push('| 时间 | 模态 | 类型 | 标签 | 置信度 | 来源 | 会话 | 负载 |');
    lines.push('| --- | --- | --- | --- | --- | --- | --- | --- |');
    for (i = 0; i < norm.length; i++) {
      c = norm[i];
      lines.push('| ' + escapeMdCell(formatTime(c.ts)) +
        ' | ' + escapeMdCell(modalityLabel(c.modality)) +
        ' | ' + escapeMdCell(c.kind) +
        ' | ' + escapeMdCell(c.label) +
        ' | ' + escapeMdCell(formatConfidence(c.confidence)) +
        ' | ' + escapeMdCell(c.source || '—') +
        ' | ' + escapeMdCell(c.session_id || '—') +
        ' | ' + escapeMdCell(clip(c.payload, 300)) + ' |');
    }
    lines.push('');
    return lines.join('\n');
  }

  /* ================= HTTP 调用 ================= */

  var panels = [];
  var lastCaseId = '';

  function apiBase() {
    return (typeof window !== 'undefined' && window.__xzApiBase) || 'http://127.0.0.1:8766';
  }

  /* 统一 POST JSON；返回 {ok:true, data, status} 或 {ok:false, message, status, notFound, network} */
  async function postJson(path, payload) {
    var resp;
    try {
      resp = await fetch(apiBase() + path, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload || {})
      });
    } catch (e) {
      return { ok: false, network: true, message: '网络请求失败：' + (e && e.message ? e.message : String(e)) };
    }
    var text = '';
    try { text = await resp.text(); } catch (e2) { text = ''; }
    var data = null;
    if (text) { try { data = JSON.parse(text); } catch (e3) { data = null; } }
    if (!resp.ok) {
      var m1 = (data && (data.message || data.error || data.msg)) || '';
      return {
        ok: false, status: resp.status,
        notFound: resp.status === 404 || resp.status === 405,
        message: m1 || ('HTTP ' + resp.status)
      };
    }
    if (!data || typeof data !== 'object') {
      return { ok: false, status: resp.status, message: '后端返回内容不是有效 JSON：' + clip(text, 120) };
    }
    if (data.ok === false) {
      return { ok: false, status: resp.status, data: data, message: (data.message || data.error || data.msg || '后端返回 ok=false') };
    }
    return { ok: true, status: resp.status, data: data };
  }

  function explainError(path, res) {
    res = res || {};
    var msg = str(res.message || res.error || '未知错误');
    if (res.notFound) {
      return '接口 ' + path + ' 不可用（HTTP ' + (res.status || 404) + '）：后端可能尚未接入「询问线索」路由（POST /clues/add|list|clear），请确认 agent_api.c 已添加并重启后端。';
    }
    if (res.network) {
      return msg + '（请确认后端服务已启动：' + apiBase() + '）';
    }
    return msg;
  }

  function refreshPanels(cid) {
    for (var i = 0; i < panels.length; i++) {
      var p = panels[i];
      if (p && !p.disposed && String(p.caseId) === String(cid) && typeof p.reload === 'function') {
        try { p.reload(); } catch (e) {}
      }
    }
  }

  /* 外部 API：新增线索（自动带当前 caseId，成功后刷新对应面板） */
  async function addClue(clue, caseId) {
    if (!clue || typeof clue !== 'object' || Object.prototype.toString.call(clue) === '[object Array]') {
      return { ok: false, message: 'addClue 需要线索对象，例如 {modality:"gesture", kind:"gesture", label:"指向门口"}' };
    }
    var c = cloneShallow(clue);
    var cid = str(c.case_id || caseId || lastCaseId).trim();
    if (!cid) return { ok: false, message: '尚未绑定案件：请先 attachCaseDetail(box, caseId) 或传入 case_id' };
    c.case_id = cid;
    var res = await postJson('/clues/add', c);
    if (res.ok) refreshPanels(cid);
    return res;
  }

  /* 外部 API：列出线索 */
  async function listClues(opts) {
    var o = cloneShallow(opts && typeof opts === 'object' ? opts : {});
    var cid = str(o.case_id || lastCaseId).trim();
    if (!cid) return { ok: false, message: '缺少 case_id（可先 attachCaseDetail 或传入 case_id）' };
    o.case_id = cid;
    return await postJson('/clues/list', o);
  }

  /* 外部 API：清理线索（精确条件；无过滤会被后端拒绝） */
  async function clearClue(opts) {
    var o = cloneShallow(opts && typeof opts === 'object' ? opts : {});
    var cid = str(o.case_id || lastCaseId).trim();
    if (!cid) return { ok: false, message: '缺少 case_id（可先 attachCaseDetail 或传入 case_id）' };
    o.case_id = cid;
    var res = await postJson('/clues/clear', o);
    if (res.ok) refreshPanels(cid);
    return res;
  }

  function downloadText(filename, text, mime) {
    try {
      var blob = new Blob([text], { type: (mime || 'text/plain') + ';charset=utf-8' });
      var a = document.createElement('a');
      a.href = URL.createObjectURL(blob);
      a.download = filename;
      document.body.appendChild(a);
      a.click();
      setTimeout(function () { try { URL.revokeObjectURL(a.href); a.remove(); } catch (e) {} }, 1200);
      return true;
    } catch (e) {
      /* 回退：textarea 复制 */
      try {
        var ta = document.createElement('textarea');
        ta.value = text;
        ta.style.position = 'fixed';
        ta.style.left = '-9999px';
        document.body.appendChild(ta);
        ta.select();
        var ok = false;
        try { ok = document.execCommand('copy'); } catch (e2) { ok = false; }
        ta.remove();
        return ok;
      } catch (e3) { return false; }
    }
  }

  /* ================= 面板 ================= */

  function attachCaseDetail(box, caseId) {
    if (!box || !caseId) return null;
    injectStyle();
    var cid = String(caseId);
    lastCaseId = cid;

    /* 幂等：已挂载则复用；切换案件时更新 caseId 并重新加载 */
    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.ac-root') : null;
    if (existing && existing.__xzClues && existing.__xzClues.st) {
      var old = existing.__xzClues;
      if (String(old.st.caseId) !== cid) {
        old.st.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        old.resetForCase();
      }
      return existing;
    }

    var root = el('div', 'ac-root');
    root.setAttribute('data-case', cid);
    var st = {
      disposed: false, caseId: cid, loading: false, clues: [],
      filter: { modality: '', q: '' }, lastSession: ''
    };
    var panelEntry = { caseId: cid, disposed: false, reload: function () { return reload(true); } };
    panels.push(panelEntry);

    /* 头部 */
    var head = el('div', 'ac-head');
    head.appendChild(el('b', 'ac-title', '询问线索时间线'));
    head.appendChild(el('span', 'ac-sub', '多模态理解 / 手势 / 表情 / 唇语 / 语音线索按案件落库 · 按时间线展示'));
    var tools = el('div', 'ac-tools');
    var btnAddToggle = el('button', 'ac-btn primary', '添加线索');
    btnAddToggle.type = 'button';
    var btnRefresh = el('button', 'ac-btn', '刷新');
    btnRefresh.type = 'button';
    tools.appendChild(btnAddToggle);
    tools.appendChild(btnRefresh);
    head.appendChild(tools);
    root.appendChild(head);

    root.appendChild(el('div', 'ac-hint',
      '外部面板可调用 window.XzClues.addClue({modality,kind,label,confidence,source,payload}) 写入线索：自动带上当前案件并刷新本时间线。'));

    /* 顶部统计（各模态计数） */
    var statsBox = el('div', 'ac-stats');
    root.appendChild(statsBox);

    /* 过滤区 */
    var filters = el('div', 'ac-filters');
    var selMod = document.createElement('select');
    selMod.className = 'ac-select';
    var optAll = document.createElement('option');
    optAll.value = ''; optAll.textContent = '全部模态';
    selMod.appendChild(optAll);
    for (var mi = 0; mi < MODALITIES.length; mi++) {
      var op = document.createElement('option');
      op.value = MODALITIES[mi];
      op.textContent = MODALITY_LABEL[MODALITIES[mi]] + '（' + MODALITIES[mi] + '）';
      selMod.appendChild(op);
    }
    var kwInput = document.createElement('input');
    kwInput.className = 'ac-input';
    kwInput.type = 'text';
    kwInput.placeholder = '关键词（标签 / 类型 / 来源 / 负载）';
    kwInput.style.minWidth = '200px';
    var fcount = el('span', 'ac-fcount', '');
    filters.appendChild(el('span', 'ac-sub', '筛选'));
    filters.appendChild(selMod);
    filters.appendChild(kwInput);
    filters.appendChild(fcount);
    root.appendChild(filters);

    /* 添加线索表单（默认隐藏） */
    var formBox = el('div', 'ac-form');
    formBox.hidden = true;
    var formHead = el('div', 'ac-form-h', '添加线索');
    formHead.appendChild(el('span', 'ac-sub', '模态必选、标签必填；备注写入 payload.note'));
    formBox.appendChild(formHead);

    var grid = el('div', 'ac-grid');
    function field(labelText, ctrl, wide) {
      var f = el('div', 'ac-field' + (wide ? ' wide' : ''));
      f.appendChild(el('span', '', labelText));
      f.appendChild(ctrl);
      return f;
    }
    var fMod = document.createElement('select');
    fMod.className = 'ac-select';
    for (var fi = 0; fi < MODALITIES.length; fi++) {
      var fo = document.createElement('option');
      fo.value = MODALITIES[fi];
      fo.textContent = MODALITY_LABEL[MODALITIES[fi]] + '（' + MODALITIES[fi] + '）';
      fMod.appendChild(fo);
    }
    fMod.value = 'manual';
    var fKind = document.createElement('input');
    fKind.className = 'ac-input'; fKind.type = 'text'; fKind.value = 'note';
    fKind.placeholder = 'note / speech_text / gesture / ...';
    var fLabel = document.createElement('input');
    fLabel.className = 'ac-input'; fLabel.type = 'text';
    fLabel.placeholder = '线索标签（必填，最长 256 字节）';
    var fConf = document.createElement('input');
    fConf.className = 'ac-input'; fConf.type = 'number'; fConf.min = '0'; fConf.max = '1'; fConf.step = '0.05'; fConf.value = '0.8';
    var fSource = document.createElement('input');
    fSource.className = 'ac-input'; fSource.type = 'text';
    fSource.placeholder = '来源，如 gesture_engine / asr / manual';
    var fNote = document.createElement('input');
    fNote.className = 'ac-input'; fNote.type = 'text';
    fNote.placeholder = '备注（写入 payload.note，可留空）';
    grid.appendChild(field('模态 modality', fMod));
    grid.appendChild(field('类型 kind', fKind));
    grid.appendChild(field('标签 label', fLabel));
    grid.appendChild(field('置信度 confidence（0-1）', fConf));
    grid.appendChild(field('来源 source', fSource));
    grid.appendChild(field('备注 note', fNote));
    formBox.appendChild(grid);

    var formActions = el('div', 'ac-actions');
    var btnSave = el('button', 'ac-btn primary', '保存线索');
    btnSave.type = 'button';
    var btnCancel = el('button', 'ac-btn', '取消');
    btnCancel.type = 'button';
    formActions.appendChild(btnSave);
    formActions.appendChild(btnCancel);
    formBox.appendChild(formActions);

    /* 从粘贴的 JSON 添加 */
    var pasteHead = el('div', 'ac-form-h', '或从粘贴的 JSON 添加');
    formBox.appendChild(pasteHead);
    var pasteArea = document.createElement('textarea');
    pasteArea.className = 'ac-textarea';
    pasteArea.rows = 3;
    pasteArea.spellcheck = false;
    pasteArea.placeholder = '{"modality":"gesture","kind":"gesture","label":"指向门口","confidence":0.8,"source":"gesture_engine","payload":{"x":1}}';
    formBox.appendChild(pasteArea);
    var pasteActions = el('div', 'ac-actions');
    var btnPasteAdd = el('button', 'ac-btn', '从 JSON 添加');
    btnPasteAdd.type = 'button';
    pasteActions.appendChild(btnPasteAdd);
    formBox.appendChild(pasteActions);
    root.appendChild(formBox);

    /* 状态与错误 */
    var statusLine = el('div', 'ac-status', '就绪：正在加载线索…');
    var errBox = el('div', 'ac-errbox');
    errBox.hidden = true;
    root.appendChild(statusLine);
    root.appendChild(errBox);

    /* 时间线列表 */
    var listBox = el('div', 'ac-list');
    listBox.appendChild(el('div', 'ac-empty', '尚未加载。'));
    root.appendChild(listBox);

    /* 底部操作：导出 / 清理 */
    var actions = el('div', 'ac-actions');
    var btnExportJson = el('button', 'ac-btn', '导出 JSON');
    btnExportJson.type = 'button';
    var btnExportMd = el('button', 'ac-btn', '导出 Markdown');
    btnExportMd.type = 'button';
    var btnClearFiltered = el('button', 'ac-btn danger', '按筛选清空');
    btnClearFiltered.type = 'button';
    btnClearFiltered.title = '按当前模态/关键词筛选结果逐条精确删除（会二次确认）';
    var btnClearSession = el('button', 'ac-btn danger', '清空本会话');
    btnClearSession.type = 'button';
    btnClearSession.title = '删除最近一次询问会话（session_id）的全部线索（会二次确认）';
    actions.appendChild(btnExportJson);
    actions.appendChild(btnExportMd);
    actions.appendChild(btnClearFiltered);
    actions.appendChild(btnClearSession);
    root.appendChild(actions);

    function setStatus(msg, cls) {
      statusLine.textContent = msg || '';
      statusLine.className = 'ac-status' + (cls ? ' ' + cls : '');
    }
    function showError(msg) {
      if (!msg) { errBox.hidden = true; errBox.textContent = ''; return; }
      errBox.hidden = false;
      errBox.textContent = msg;
    }

    function currentFiltered() {
      return filterClues(st.clues, { modality: selMod.value, q: kwInput.value });
    }

    function updateStats() {
      clear(statsBox);
      var counts = countByModality(st.clues);
      var total = st.clues.length;
      var totalBadge = el('span', 'ac-stat total');
      totalBadge.appendChild(document.createTextNode('全部'));
      totalBadge.appendChild(el('b', '', String(total)));
      statsBox.appendChild(totalBadge);
      for (var i = 0; i < MODALITIES.length; i++) {
        var m = MODALITIES[i];
        var b = el('span', 'ac-stat mod-' + m);
        b.appendChild(document.createTextNode(MODALITY_LABEL[m]));
        b.appendChild(el('b', '', String(counts[m] || 0)));
        statsBox.appendChild(b);
      }
      if (counts.unknown) {
        var ub = el('span', 'ac-stat');
        ub.appendChild(document.createTextNode('其他'));
        ub.appendChild(el('b', '', String(counts.unknown)));
        statsBox.appendChild(ub);
      }
    }

    function renderTimeline() {
      var filtered = sortClues(currentFiltered(), 'asc');
      clear(listBox);
      fcount.textContent = '显示 ' + filtered.length + ' / ' + st.clues.length + ' 条';
      if (!filtered.length) {
        listBox.appendChild(el('div', 'ac-empty',
          st.clues.length ? '当前筛选条件下没有线索。' : '本案件暂无线索；可点击「添加线索」或由多模态面板调用 window.XzClues.addClue 写入。'));
        return;
      }
      for (var i = 0; i < filtered.length; i++) listBox.appendChild(renderItem(filtered[i]));
    }

    function renderItem(c) {
      var mod = str(c.modality).toLowerCase();
      var item = el('div', 'ac-item mod-' + (MODALITY_LABEL[mod] ? mod : 'manual'));
      var top = el('div', 'ac-item-top');
      top.appendChild(el('span', 'ac-time', formatTime(c.ts)));
      top.appendChild(el('span', 'ac-badge ' + (MODALITY_LABEL[mod] ? mod : 'manual'), modalityLabel(mod)));
      top.appendChild(el('span', 'ac-kind', c.kind || 'note'));
      top.appendChild(el('span', 'ac-conf', '置信度 ' + formatConfidence(c.confidence)));
      var del = el('button', 'ac-btn mini danger ac-del', '删除');
      del.type = 'button';
      del.onclick = function () { doDelete(c); };
      top.appendChild(del);
      item.appendChild(top);
      item.appendChild(el('div', 'ac-label', c.label || '（无标签）'));
      var metaParts = [];
      if (c.source) metaParts.push('来源：' + c.source);
      if (c.session_id) metaParts.push('会话：' + c.session_id);
      if (c.id != null) metaParts.push('#' + c.id);
      if (metaParts.length) item.appendChild(el('div', 'ac-meta', metaParts.join(' · ')));
      if (c.payload && c.payload !== 'null') {
        item.appendChild(el('div', 'ac-payload', clip(c.payload, 240)));
      }
      return item;
    }

    function rememberLastSession() {
      for (var i = st.clues.length - 1; i >= 0; i--) {
        if (st.clues[i] && st.clues[i].session_id) { st.lastSession = str(st.clues[i].session_id); return; }
      }
      st.lastSession = '';
    }

    async function reload(keepStatus) {
      if (st.disposed || st.loading) return;
      st.loading = true;
      btnRefresh.disabled = true;
      if (!keepStatus) setStatus('正在加载线索…', '');
      showError('');
      var reqCase = String(st.caseId);
      var res = await listClues({ case_id: st.caseId, limit: 500 });
      if (st.disposed) return;
      st.loading = false;
      btnRefresh.disabled = false;
      if (String(st.caseId) !== reqCase) return;
      if (!res || !res.ok) {
        var em = explainError('/clues/list', res);
        showError('加载线索失败：' + em);
        setStatus('加载线索失败：' + em, 'err');
        return;
      }
      var data = (res.data && typeof res.data === 'object') ? res.data : {};
      var raw = Array.isArray(data.clues) ? data.clues : [];
      var norm = [];
      for (var i = 0; i < raw.length; i++) norm.push(normalizeClue(raw[i]));
      st.clues = sortClues(norm, 'asc');
      rememberLastSession();
      updateStats();
      renderTimeline();
      if (keepStatus || !statusLine.textContent || /正在加载/.test(statusLine.textContent)) {
        setStatus('已加载 ' + st.clues.length + ' 条线索。', 'ok');
      }
    }

    function resetForCase() {
      st.clues = [];
      st.lastSession = '';
      selMod.value = '';
      kwInput.value = '';
      updateStats();
      clear(listBox);
      listBox.appendChild(el('div', 'ac-empty', '已切换案件，正在加载线索…'));
      showError('');
      setStatus('已切换案件（' + clip(st.caseId, 24) + '），正在加载线索…', '');
      reload(true);
    }

    async function submitClue(cluePayload) {
      var reqCase = String(st.caseId);
      setStatus('正在保存线索…', '');
      showError('');
      var res = await addClue(cluePayload, st.caseId);
      if (st.disposed) return false;
      if (String(st.caseId) !== reqCase) return false;
      if (!res || !res.ok) {
        var em = explainError('/clues/add', res);
        showError('保存线索失败：' + em);
        setStatus('保存线索失败：' + em, 'err');
        return false;
      }
      var d = (res.data && typeof res.data === 'object') ? res.data : {};
      var c = d.clue || {};
      setStatus(d.dedup ? '重复 clue_uid，已返回已有线索（#' + str(c.id) + '，未重复写入）。' : '线索已保存（#' + str(c.id) + '）。', 'ok');
      return true;
    }

    async function doSaveForm() {
      var built = buildCluePayload({
        modality: fMod.value,
        kind: fKind.value,
        label: fLabel.value,
        confidence: fConf.value,
        source: fSource.value,
        note: fNote.value
      });
      if (!built.ok) {
        showError('保存线索失败：' + built.message);
        setStatus('保存线索失败：' + built.message, 'err');
        return;
      }
      var ok = await submitClue(built.clue);
      if (ok) {
        fLabel.value = ''; fNote.value = '';
        formBox.hidden = true;
      }
    }

    async function doAddFromJson() {
      var parsed = parseClueJson(pasteArea.value);
      if (!parsed.ok) {
        showError('从 JSON 添加失败：' + parsed.message);
        setStatus('从 JSON 添加失败：' + parsed.message, 'err');
        return;
      }
      var clue = cloneShallow(parsed.clue);
      clue.case_id = String(st.caseId); /* 强制归属当前案件，避免误写入其它案件 */
      var ok = await submitClue(clue);
      if (ok) pasteArea.value = '';
    }

    async function doDelete(c) {
      if (st.disposed || c.id == null) return;
      var msg = '确认删除该条线索？\n[' + modalityLabel(c.modality) + '] ' + clip(c.label, 60) + '\n时间：' + formatTime(c.ts) + '（#' + c.id + '）';
      var yes = true;
      try { if (typeof window.confirm === 'function') yes = window.confirm(msg); } catch (e) {}
      if (!yes) return;
      var reqCase = String(st.caseId);
      setStatus('正在删除线索…', '');
      showError('');
      var res = await clearClue({ case_id: st.caseId, id: c.id });
      if (st.disposed || String(st.caseId) !== reqCase) return;
      if (!res || !res.ok) {
        var em = explainError('/clues/clear', res);
        showError('删除线索失败：' + em);
        setStatus('删除线索失败：' + em, 'err');
        return;
      }
      var d = (res.data && typeof res.data === 'object') ? res.data : {};
      setStatus('已删除 ' + str(d.deleted != null ? d.deleted : 1) + ' 条线索。', 'ok');
    }

    async function doClearFiltered() {
      var mod = selMod.value;
      var q = str(kwInput.value).trim();
      if (!mod && !q) {
        var m0 = '请先选择模态或输入关键词筛选，再点击「按筛选清空」（防止误删全部线索）。';
        showError(m0);
        setStatus(m0, 'err');
        return;
      }
      var matched = currentFiltered();
      if (!matched.length) {
        setStatus('当前筛选条件下没有可清理的线索。', '');
        return;
      }
      var scope = [];
      if (mod) scope.push('模态=' + modalityLabel(mod));
      if (q) scope.push('关键词="' + clip(q, 40) + '"');
      var yes = true;
      try {
        if (typeof window.confirm === 'function') {
          yes = window.confirm('确认按当前筛选清理线索？\n范围：' + scope.join('，') + '\n将被删除：' + matched.length + ' 条（不可恢复）');
        }
      } catch (e) {}
      if (!yes) return;
      var reqCase = String(st.caseId);
      setStatus('正在按筛选清理 ' + matched.length + ' 条线索…', '');
      showError('');
      var deleted = 0, errMsg = '';
      if (mod && !q) {
        /* 纯模态筛选：一次精确按 modality 清理 */
        var res = await clearClue({ case_id: st.caseId, modality: mod });
        if (st.disposed || String(st.caseId) !== reqCase) return;
        if (!res || !res.ok) {
          errMsg = explainError('/clues/clear', res);
        } else {
          deleted = Number((res.data && res.data.deleted) || 0);
        }
      } else {
        /* 含关键词：对匹配线索逐条按 id 精确删除 */
        for (var i = 0; i < matched.length; i++) {
          var r2 = await clearClue({ case_id: st.caseId, id: matched[i].id });
          if (st.disposed || String(st.caseId) !== reqCase) return;
          if (!r2 || !r2.ok) { errMsg = explainError('/clues/clear', r2); break; }
          deleted += Number((r2.data && r2.data.deleted) || 0);
        }
      }
      if (errMsg) {
        showError('按筛选清空失败：' + errMsg + (deleted ? '（已删除 ' + deleted + ' 条）' : ''));
        setStatus('按筛选清空失败：' + errMsg, 'err');
        return;
      }
      setStatus('已按筛选清理 ' + deleted + ' 条线索。', 'ok');
    }

    async function doClearSession() {
      var sid = st.lastSession;
      if (!sid) {
        var m0 = '当前案件线索没有会话标识（session_id），无法按会话清理；可使用「按筛选清空」或逐条删除。';
        showError(m0);
        setStatus(m0, 'err');
        return;
      }
      var cnt = 0, i;
      for (i = 0; i < st.clues.length; i++) if (str(st.clues[i].session_id) === sid) cnt++;
      var yes = true;
      try {
        if (typeof window.confirm === 'function') {
          yes = window.confirm('确认清空本会话线索？\n会话 session_id：' + sid + '\n将被删除：' + cnt + ' 条（不可恢复）');
        }
      } catch (e) {}
      if (!yes) return;
      var reqCase = String(st.caseId);
      setStatus('正在清空会话 ' + sid + ' 的线索…', '');
      showError('');
      var res = await clearClue({ case_id: st.caseId, session_id: sid });
      if (st.disposed || String(st.caseId) !== reqCase) return;
      if (!res || !res.ok) {
        var em = explainError('/clues/clear', res);
        showError('清空本会话失败：' + em);
        setStatus('清空本会话失败：' + em, 'err');
        return;
      }
      var d = (res.data && typeof res.data === 'object') ? res.data : {};
      setStatus('已清空会话 ' + sid + '：删除 ' + str(d.deleted != null ? d.deleted : 0) + ' 条线索。', 'ok');
    }

    function safeName(s) { return str(s).replace(/[^A-Za-z0-9._-]/g, '_').slice(0, 48) || 'case'; }
    function stamp() {
      var d = new Date();
      function p2(n) { return n < 10 ? '0' + n : String(n); }
      return '' + d.getFullYear() + p2(d.getMonth() + 1) + p2(d.getDate()) + '_' + p2(d.getHours()) + p2(d.getMinutes()) + p2(d.getSeconds());
    }

    function doExport(kind) {
      var filtered = sortClues(currentFiltered(), 'asc');
      if (!filtered.length) {
        var m0 = '当前没有可导出的线索（请确认已加载且筛选结果非空）。';
        showError(m0);
        setStatus(m0, 'err');
        return;
      }
      showError('');
      var nowIso = new Date().toISOString();
      if (kind === 'json') {
        var js = formatExportJson(st.caseId, filtered, nowIso);
        var fn = 'clues_' + safeName(st.caseId) + '_' + stamp() + '.json';
        var ok = downloadText(fn, js, 'application/json');
        setStatus(ok ? ('已导出 JSON：' + fn + '（' + filtered.length + ' 条）') : '导出 JSON 失败：浏览器不支持下载。', ok ? 'ok' : 'err');
      } else {
        var md = formatExportMarkdown(st.caseId, filtered, nowIso);
        var fn2 = 'clues_' + safeName(st.caseId) + '_' + stamp() + '.md';
        var ok2 = downloadText(fn2, md, 'text/markdown');
        setStatus(ok2 ? ('已导出 Markdown：' + fn2 + '（' + filtered.length + ' 条）') : '导出 Markdown 失败：浏览器不支持下载。', ok2 ? 'ok' : 'err');
      }
    }

    /* 事件绑定 */
    btnAddToggle.onclick = function () { formBox.hidden = !formBox.hidden; if (!formBox.hidden) { try { fLabel.focus(); } catch (e) {} } };
    btnCancel.onclick = function () { formBox.hidden = true; };
    btnSave.onclick = function () { doSaveForm(); };
    btnPasteAdd.onclick = function () { doAddFromJson(); };
    btnRefresh.onclick = function () { reload(false); };
    selMod.onchange = function () { renderTimeline(); };
    kwInput.oninput = function () { renderTimeline(); };
    btnExportJson.onclick = function () { doExport('json'); };
    btnExportMd.onclick = function () { doExport('md'); };
    btnClearFiltered.onclick = function () { doClearFiltered(); };
    btnClearSession.onclick = function () { doClearSession(); };

    root.__xzClues = { st: st, reload: reload, resetForCase: resetForCase };
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () {
        st.disposed = true;
        panelEntry.disposed = true;
      });
    }
    reload(false);
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    addClue: addClue,
    listClues: listClues,
    clearClue: clearClue,
    state: function () { return { stylesInjected: injected, panels: panels.length, lastCaseId: lastCaseId }; },
    /* 纯逻辑（供 Node 自测与其它脚本复用） */
    _core: {
      MODALITIES: MODALITIES,
      MODALITY_LABEL: MODALITY_LABEL,
      modalityLabel: modalityLabel,
      normalizeClue: normalizeClue,
      sortClues: sortClues,
      filterClues: filterClues,
      countByModality: countByModality,
      formatConfidence: formatConfidence,
      formatTime: formatTime,
      buildCluePayload: buildCluePayload,
      parseClueJson: parseClueJson,
      escapeMdCell: escapeMdCell,
      formatExportJson: formatExportJson,
      formatExportMarkdown: formatExportMarkdown,
      explainError: explainError,
      _setLastCaseForTest: function (cid) { lastCaseId = str(cid); }
    }
  };
  if (typeof window !== 'undefined') window.XzClues = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
