/* innov_memkg.js - 犀照「长期记忆 / 知识库沉淀」前端面板（真实 case_memory 写库 + 检索）
 * 挂载：案件详情 → window.XzMemKg.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/memory/ingest'  （写：add/update/delete）
 *       POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/memory/search'  （只读检索）
 *       建议后端路由（主线程 agent_api.c 挂载）：
 *         POST /memory/ingest -> XzMemIngest（★写操作：仅 operator/admin，不对 viewer 放行）
 *         POST /memory/search -> XzMemSearch（只读，viewer 可放行）
 * 请求/响应契约见 c_app/xz_memkg.h。
 * 面板：① 沉淀经验（kind/title/content/importance/tags/source/ref_id + 沉淀按钮；本案已沉淀列表支持编辑/删除，删除二次确认）
 *       ② 检索（关键词 + 是否仅本案 + 结果列表：kind/importance_level/title/content/source/ref_id/tags/时间/access_count；
 *          复制 JSON / 复制 Markdown / 导出 .md）
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：buildIngestPayload / buildSearchPayload / normalizeItem / normalizeIngestResult /
 *         normalizeSearchResult / buildMarkdown / safeFileName / splitTags / importanceLabel 挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzMemKg && G.XzMemKg.attachCaseDetail) return;

  var STYLE_ID = 'xzMemKgStyle';
  var injected = false;
  var KINDS = ['经验', '教训', '知识', '事实', '办案要点'];
  var IMPORTANCE_OPTS = [
    { v: '5', label: '5 · 很重要' },
    { v: '4', label: '4 · 高' },
    { v: '3', label: '3 · 中（默认）' },
    { v: '2', label: '2 · 低' },
    { v: '1', label: '1 · 很低' }
  ];
  var LEVEL_LABEL = { 1: '很低', 2: '低', 3: '中', 4: '高', 5: '很重要' };
  var LIMIT_OPTS = ['10', '30', '50', '100'];

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }

  function importanceLabel(level) {
    var n = Number(level);
    if (!n || n < 1) return '';
    if (n > 5) n = 5;
    return LEVEL_LABEL[n] || '';
  }

  /* tags 文本/数组 -> 字符串数组（逗号/中文逗号分隔、去空白、去重） */
  function splitTags(raw) {
    var arr = isArr(raw) ? raw : str(raw).split(/[,，]/);
    var out = [];
    var seen = {};
    for (var i = 0; i < arr.length; i++) {
      var t = trim(arr[i]);
      if (!t || seen[t]) continue;
      seen[t] = true;
      out.push(t);
    }
    return out;
  }

  function normalizeItem(raw) {
    if (!raw || typeof raw !== 'object') return null;
    var lv = Number(raw.importance_level);
    if (!lv) {
      var imp0 = Number(raw.importance);
      lv = imp0 > 0 ? (imp0 <= 1 ? Math.round(imp0 * 5) : Math.round(imp0)) : 3;
      if (lv < 1) lv = 1;
      if (lv > 5) lv = 5;
    }
    return {
      id: str(raw.id),
      case_id: str(raw.case_id),
      case_no: str(raw.case_no),
      case_title: str(raw.case_title),
      kind: str(raw.kind),
      title: str(raw.title),
      content: str(raw.content),
      source: str(raw.source),
      ref_id: str(raw.ref_id),
      importance: Number(raw.importance) || 0,
      importance_level: lv,
      tags: str(raw.tags),
      created_at: str(raw.created_at),
      updated_at: str(raw.updated_at),
      access_count: Number(raw.access_count) || 0
    };
  }

  function normalizeItems(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var it = normalizeItem(arr[i]);
      if (it) out.push(it);
    }
    return out;
  }

  /* 构造写请求：action=add/update/delete；空字段省略；tags 为去重后的数组 */
  function buildIngestPayload(opts) {
    opts = opts || {};
    var action = trim(opts.action).toLowerCase() || 'add';
    var p = { action: action };
    var cid = trim(opts.caseId != null ? opts.caseId : opts.case_id);
    var id = trim(opts.id);
    if (cid) p.case_id = cid;
    if (action === 'delete') {
      if (id) p.id = id;
      if (trim(opts.actor)) p.actor = trim(opts.actor);
      return p;
    }
    if (id) p.id = id;
    if (action === 'add' || opts.kind != null) {
      var kind = trim(opts.kind);
      if (kind) p.kind = clip(kind, 32);
    }
    if (opts.title != null && trim(opts.title) !== '') p.title = clip(trim(opts.title), 240);
    else if (action === 'add' && opts.title != null) p.title = trim(opts.title);
    if (opts.content != null && trim(opts.content) !== '') p.content = clip(trim(opts.content), 2000);
    else if (action === 'add' && opts.content != null) p.content = trim(opts.content);
    if (opts.source != null && trim(opts.source) !== '') p.source = clip(trim(opts.source), 64);
    if (opts.ref_id != null && trim(opts.ref_id) !== '') p.ref_id = clip(trim(opts.ref_id), 160);
    if (opts.importance != null && trim(opts.importance) !== '') p.importance = trim(opts.importance);
    var tags = splitTags(opts.tags);
    if (tags.length) p.tags = tags;
    else if (action === 'update' && opts.tags != null) p.tags = [];
    if (opts.note != null && trim(opts.note) !== '') p.note = clip(trim(opts.note), 400);
    if (trim(opts.actor)) p.actor = trim(opts.actor);
    if (opts.dedup === false || opts.dedup === 'false' || opts.dedup === 0) p.dedup = false;
    return p;
  }

  function buildSearchPayload(opts) {
    opts = opts || {};
    var p = {};
    var q = trim(opts.q);
    if (q) p.q = clip(q, 400);
    var cid = trim(opts.caseId != null ? opts.caseId : opts.case_id);
    if (cid) p.case_id = cid;
    if (trim(opts.kind)) p.kind = clip(trim(opts.kind), 48);
    if (trim(opts.source)) p.source = clip(trim(opts.source), 48);
    var lim = Number(opts.limit);
    if (lim && lim >= 1) p.limit = Math.min(200, Math.floor(lim));
    return p;
  }

  function normalizeIngestResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'memory_ingest', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'memory_ingest'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '记忆操作失败')
      };
    }
    var warns = isArr(d.warnings) ? d.warnings : [];
    var wout = [];
    for (var i = 0; i < warns.length; i++) {
      if (trim(warns[i])) wout.push(str(warns[i]));
    }
    return {
      ok: true,
      tool: str(d.tool || 'memory_ingest'),
      action: str(d.action),
      id: str(d.id),
      case_id: str(d.case_id),
      case_no: str(d.case_no),
      case_title: str(d.case_title),
      deduped: d.deduped === true,
      item: normalizeItem(d.item),
      audit: d.audit === true,
      audit_action: str(d.audit_action),
      warnings: wout,
      message: str(d.message)
    };
  }

  function normalizeSearchResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'memory_search', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'memory_search'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '记忆检索失败')
      };
    }
    var items = normalizeItems(d.items);
    var count = typeof d.count === 'number' ? d.count : items.length;
    var total = typeof d.total === 'number' ? d.total : items.length;
    var warns = isArr(d.warnings) ? d.warnings : [];
    var wout = [];
    for (var i = 0; i < warns.length; i++) {
      if (trim(warns[i])) wout.push(str(warns[i]));
    }
    return {
      ok: true,
      tool: str(d.tool || 'memory_search'),
      q: str(d.q),
      case_id: str(d.case_id),
      case_no: str(d.case_no),
      case_title: str(d.case_title),
      case_resolved: d.case_resolved === true,
      count: count,
      total: total,
      truncated: d.truncated === true,
      items: items,
      summary: str(d.summary),
      limits: (d.limits && typeof d.limits === 'object') ? d.limits : {},
      ai_used: d.ai_used === true,
      ai_summary: str(d.ai_summary),
      ai_enhanced: d.ai_enhanced === true,
      warnings: wout,
      requires_human_review: d.requires_human_review === true
    };
  }

  function buildMarkdown(data) {
    data = data || {};
    var items = normalizeItems(data.items);
    var lines = [];
    lines.push('# 案件记忆检索结果');
    lines.push('');
    if (data.q) lines.push('- 关键词：' + trim(data.q));
    if (data.case_id) lines.push('- 案件限定：' + trim(data.case_id) + (data.case_no ? '（' + trim(data.case_no) + '）' : ''));
    lines.push('- 返回 ' + items.length + ' 条 / 命中 ' + (data.total != null ? data.total : items.length) + ' 条' + (data.truncated ? '（已截断）' : ''));
    if (data.summary) lines.push('- 综述：' + trim(data.summary));
    lines.push('');
    if (!items.length) lines.push('（无匹配记忆）');
    for (var i = 0; i < items.length; i++) {
      var it = items[i];
      lines.push('## ' + (i + 1) + '. [' + (it.kind || '记忆') + '] ' + it.title);
      lines.push('');
      if (it.content) { lines.push(it.content); lines.push(''); }
      lines.push('- 重要性：' + it.importance_level + '/5 ' + importanceLabel(it.importance_level) + '（importance=' + it.importance + '）');
      if (it.source) lines.push('- 来源：' + it.source);
      if (it.ref_id) lines.push('- 引用 ref_id：' + it.ref_id);
      if (it.tags) lines.push('- 标签：' + it.tags);
      lines.push('- 案件：' + (it.case_id || '') + (it.case_no ? '（' + it.case_no + '）' : '') + (it.case_title ? ' ' + it.case_title : ''));
      lines.push('- 时间：created=' + it.created_at + ' updated=' + it.updated_at + ' access_count=' + it.access_count);
      lines.push('- id：' + it.id);
      lines.push('');
    }
    lines.push('> 以上为 case_memory 真实行检索结果（纯 SQL，未调用大模型）；仅作办案辅助，需结合原卷核实。');
    return lines.join('\n');
  }

  function safeFileName(caseId) {
    var s = String(caseId || 'case').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'case';
    if (s.length > 40) s = s.slice(0, 40);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '记忆检索_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) +
      '_' + pad(d.getHours()) + pad(d.getMinutes()) + '.md';
  }

  /* 复制文本：优先 Clipboard API，失败回退 textarea */
  function fallbackCopy(text) {
    try {
      var ta = document.createElement('textarea');
      ta.value = text;
      ta.style.position = 'fixed';
      ta.style.left = '-9999px';
      document.body.appendChild(ta);
      ta.select();
      var ok = false;
      try { ok = document.execCommand('copy'); } catch (e) { ok = false; }
      document.body.removeChild(ta);
      return ok;
    } catch (e2) { return false; }
  }
  function copyText(text, done) {
    if (typeof navigator !== 'undefined' && navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(text).then(function () { done(true); }, function () { done(fallbackCopy(text)); });
    } else {
      done(fallbackCopy(text));
    }
  }
  function exportMd(filename, text) {
    try {
      var blob = new Blob([text], { type: 'text/markdown;charset=utf-8' });
      var url = URL.createObjectURL(blob);
      var a = document.createElement('a');
      a.href = url;
      a.download = filename;
      document.body.appendChild(a);
      a.click();
      document.body.removeChild(a);
      setTimeout(function () { try { URL.revokeObjectURL(url); } catch (e) {} }, 1000);
      return true;
    } catch (e2) { return false; }
  }

  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.mk-root{margin:6px 0 4px;border:1px solid rgba(16,185,129,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(244,252,248,.97));padding:12px 14px;display:flex;flex-direction:column;gap:10px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.mk-root *{box-sizing:border-box}',
      '.mk-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.mk-title{font-size:14px;font-weight:700}',
      '.mk-sub{font-size:10.5px;color:#6b7a8f}',
      '.mk-sec{border:1px solid rgba(23,38,74,.1);border-radius:11px;background:#fff;padding:9px 10px;display:flex;flex-direction:column;gap:7px}',
      '.mk-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.mk-sec-t{font-size:12.5px;font-weight:700;color:#123a2c}',
      '.mk-sec-note{font-size:10.5px;color:#7a879f}',
      '.mk-sec-h .mk-btn{margin-left:auto}',
      '.mk-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.mk-input,.mk-select,.mk-area{flex:1 1 200px;min-width:120px;height:32px;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:12px;padding:0 9px;outline:none}',
      '.mk-area{height:74px;padding:7px 9px;resize:vertical;line-height:1.5}',
      '.mk-input:focus,.mk-select:focus,.mk-area:focus{border-color:rgba(16,185,129,.7);box-shadow:0 0 0 2px rgba(16,185,129,.12)}',
      '.mk-input:disabled,.mk-select:disabled,.mk-area:disabled{background:#f4f6f9;opacity:.7}',
      '.mk-field{display:flex;flex-direction:column;gap:3px;flex:1 1 150px;min-width:110px}',
      '.mk-field label{font-size:10.5px;color:#53627a}',
      '.mk-field .mk-input,.mk-field .mk-select{flex:none;width:100%}',
      '.mk-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.mk-btn:hover{border-color:rgba(16,185,129,.6);color:#047857;background:rgba(16,185,129,.06)}',
      '.mk-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.mk-btn.primary{background:linear-gradient(120deg,#059669,#10b981);border-color:transparent;color:#fff;font-weight:700}',
      '.mk-btn.danger{color:#a32857;border-color:rgba(255,93,162,.4)}',
      '.mk-btn.danger:hover{border-color:rgba(255,93,162,.7);background:rgba(255,93,162,.08);color:#a32857}',
      '.mk-btn.mini{height:26px;font-size:11px;padding:0 9px}',
      '.mk-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap;word-break:break-word}',
      '.mk-status.err{color:#a32857}.mk-status.ok{color:#1e7d4f}',
      '.mk-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.mk-err{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
      '.mk-loading{font-size:11px;color:#047857}',
      '.mk-warn{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px;word-break:break-word}',
      '.mk-list{display:flex;flex-direction:column;gap:6px}',
      '.mk-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #10b981;border-radius:9px;background:#fbfefc;padding:7px 9px;display:flex;flex-direction:column;gap:4px}',
      '.mk-card.editing{border-left-color:#6366f1;background:#fbfbff}',
      '.mk-card-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.mk-card-title{font-size:12px;font-weight:700;word-break:break-word;flex:1 1 120px}',
      '.mk-card-content{font-size:11.5px;color:#33405a;white-space:pre-wrap;word-break:break-word}',
      '.mk-badges{display:flex;gap:4px;flex-wrap:wrap;align-items:center}',
      '.mk-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.mk-badge.kind{background:rgba(16,185,129,.12);border-color:rgba(16,185,129,.4);color:#047857}',
      '.mk-badge.imp{background:rgba(99,102,241,.1);border-color:rgba(99,102,241,.35);color:#4338ca}',
      '.mk-badge.imp.high{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.mk-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.mk-meta{font-size:10.5px;color:#5b6880;word-break:break-word;display:flex;flex-wrap:wrap;gap:3px 10px}',
      '.mk-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.mk-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.mk-tip{font-size:10.5px;color:#4a5670}',
      '.mk-hint{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px}',
      '.mk-check{display:flex;align-items:center;gap:4px;font-size:11.5px;color:#33405a;white-space:nowrap}',
      '.mk-dual{display:flex;gap:10px;flex-wrap:wrap;align-items:flex-start}',
      '.mk-dual>.mk-sec{flex:1 1 340px;min-width:260px}',
      '@media(max-width:760px){.mk-root{padding:10px}}'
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

  /* 统一 POST JSON；返回 Promise<规范化结果>（不 reject） */
  function postJson(path, payload, normalizer, tool) {
    return new Promise(function (resolve) {
      var url = String(apiBase()).replace(/\/+$/, '') + path;
      var body;
      try { body = JSON.stringify(payload || {}); }
      catch (e0) {
        resolve({ ok: false, tool: tool, code: 'BAD_REQUEST', message: '请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)) });
        return;
      }
      function finishHttp(status, okHttp, txt) {
        var o = null;
        try { o = txt ? JSON.parse(txt) : null; } catch (e1) { o = null; }
        if (!okHttp) {
          var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
          resolve({ ok: false, tool: tool, code: 'HTTP_' + status, message: 'HTTP ' + status + '：' + msg });
          return;
        }
        if (!o || typeof o !== 'object') {
          resolve({ ok: false, tool: tool, code: 'BAD_RESPONSE', message: '后端返回不是合法 JSON：' + clip(txt, 200) });
          return;
        }
        resolve(normalizer(o));
      }
      if (typeof fetch === 'function') {
        fetch(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: body })
          .then(function (res) {
            return res.text().then(function (txt) { finishHttp(res.status, res.ok, txt); });
          })
          .catch(function (err) {
            resolve({ ok: false, tool: tool, code: 'NETWORK', message: '请求失败：' + (err && err.message ? err.message : String(err)) });
          });
      } else {
        try {
          var xhr = new XMLHttpRequest();
          xhr.open('POST', url, true);
          xhr.setRequestHeader('Content-Type', 'application/json');
          xhr.onreadystatechange = function () {
            if (xhr.readyState !== 4) return;
            finishHttp(xhr.status, xhr.status >= 200 && xhr.status < 300, xhr.responseText || '');
          };
          xhr.onerror = function () {
            resolve({ ok: false, tool: tool, code: 'NETWORK', message: '网络错误：无法连接 ' + url });
          };
          xhr.send(body);
        } catch (e3) {
          resolve({ ok: false, tool: tool, code: 'NETWORK', message: '请求失败：' + (e3 && e3.message ? e3.message : String(e3)) });
        }
      }
    });
  }

  /* 写操作：POST /memory/ingest */
  function ingest(payload) {
    var p = payload && typeof payload === 'object' ? payload : {};
    var full = buildIngestPayload({
      action: p.action || 'add',
      caseId: p.caseId != null ? p.caseId : p.case_id,
      id: p.id, kind: p.kind, title: p.title, content: p.content, source: p.source,
      ref_id: p.ref_id, importance: p.importance, tags: p.tags, note: p.note,
      actor: p.actor, dedup: p.dedup
    });
    return postJson('/memory/ingest', full, normalizeIngestResult, 'memory_ingest');
  }
  /* 运行写操作（run 等同 ingest，便于统一入口调用） */
  function run(payload) { return ingest(payload); }

  /* 只读检索：POST /memory/search */
  function search(payload) {
    var p = payload && typeof payload === 'object' ? payload : {};
    var full = buildSearchPayload({
      q: p.q, caseId: p.caseId != null ? p.caseId : p.case_id,
      kind: p.kind, source: p.source, limit: p.limit
    });
    return postJson('/memory/search', full, normalizeSearchResult, 'memory_search');
  }

  /* ================= 渲染 ================= */
  function impCls(level) { return (Number(level) >= 4) ? ' imp high' : ' imp'; }

  function renderBadges(container, it) {
    var b = el('div', 'mk-badges');
    b.appendChild(el('span', 'mk-badge kind', it.kind || '记忆'));
    b.appendChild(el('span', 'mk-badge' + impCls(it.importance_level),
      '重要性 ' + it.importance_level + '/5 ' + importanceLabel(it.importance_level)));
    if (it.source) b.appendChild(el('span', 'mk-badge muted', '来源 ' + it.source));
    if (it.ref_id) b.appendChild(el('span', 'mk-ref', 'ref: ' + it.ref_id));
    container.appendChild(b);
  }

  function renderMeta(container, it) {
    var m = el('div', 'mk-meta');
    if (it.case_id) m.appendChild(el('span', '', '案件 ' + it.case_id + (it.case_no ? '（' + it.case_no + '）' : '') + (it.case_title ? ' ' + it.case_title : '')));
    if (it.tags) m.appendChild(el('span', '', '标签 ' + it.tags));
    m.appendChild(el('span', '', '创建 ' + (it.created_at || '-')));
    m.appendChild(el('span', '', '更新 ' + (it.updated_at || '-')));
    m.appendChild(el('span', '', 'access_count ' + it.access_count));
    m.appendChild(el('span', '', 'importance ' + it.importance));
    m.appendChild(el('span', '', 'id ' + it.id));
    container.appendChild(m);
  }

  function renderItemCard(it, opts) {
    opts = opts || {};
    var card = el('div', 'mk-card' + (opts.editing ? ' editing' : ''));
    var top = el('div', 'mk-card-top');
    top.appendChild(el('span', 'mk-card-title', it.title || '（无标题）'));
    card.appendChild(top);
    renderBadges(card, it);
    if (it.content) card.appendChild(el('div', 'mk-card-content', it.content));
    renderMeta(card, it);
    if (opts.actions) {
      var row = el('div', 'mk-row');
      if (opts.onEdit) {
        var be = el('button', 'mk-btn mini', '编辑');
        be.type = 'button';
        be.onclick = function () { opts.onEdit(it); };
        row.appendChild(be);
      }
      if (opts.onDelete) {
        var bd = el('button', 'mk-btn mini danger', '删除');
        bd.type = 'button';
        bd.onclick = function () { opts.onDelete(it); };
        row.appendChild(bd);
      }
      card.appendChild(row);
    }
    return card;
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.mk-root') : null;
    if (existing && existing.__xzMK) {
      var old = existing.__xzMK;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        old.editingId = '';
        clear(old.caseList);
        old.caseList.appendChild(el('div', 'mk-empty', cid ? ('已切换到案件 ' + cid + '，点击「刷新本案列表」或「检索」加载记忆。') : '未绑定案件：请先 attachCaseDetail(box, caseId)。'));
        old.status.className = 'mk-status';
        old.status.textContent = '';
        old.lastSearch = null;
      }
      return existing;
    }

    var root = el('div', 'mk-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, disposed: false, editingId: '', lastSearch: null,
      kindInput: null, titleInput: null, contentInput: null, tagsInput: null,
      sourceInput: null, refInput: null, impSelect: null,
      addBtn: null, saveBtn: null, cancelBtn: null,
      status: null, ingestResult: null, caseList: null, caseListHead: null,
      qInput: null, onlyCase: null, limitSel: null, searchBtn: null,
      searchSummary: null, searchTools: null, searchResults: null, searchTip: null
    };

    /* ---------- 头部 ---------- */
    var head = el('div', 'mk-head');
    head.appendChild(el('b', 'mk-title', '长期记忆 / 知识库沉淀'));
    head.appendChild(el('span', 'mk-sub', '把办案经验真实写入 case_memory（写审计），并可按关键词检索真实记忆'));
    var btnReload = el('button', 'mk-btn', '刷新本案列表');
    btnReload.type = 'button';
    head.appendChild(btnReload);
    root.appendChild(head);

    var dual = el('div', 'mk-dual');

    /* ---------- 区块 1：沉淀经验 ---------- */
    var sec1 = el('div', 'mk-sec');
    var h1 = el('div', 'mk-sec-h');
    h1.appendChild(el('b', 'mk-sec-t', '沉淀经验'));
    h1.appendChild(el('span', 'mk-sec-note', '写操作（add/update/delete）真实写库并写审计'));
    sec1.appendChild(h1);

    /* datalist for kind */
    var dl = document.createElement('datalist');
    dl.id = 'mkKindList';
    for (var ki = 0; ki < KINDS.length; ki++) {
      var op = document.createElement('option');
      op.value = KINDS[ki];
      dl.appendChild(op);
    }
    sec1.appendChild(dl);

    var row1 = el('div', 'mk-row');
    var fKind = el('div', 'mk-field');
    fKind.appendChild(el('label', '', '类型 kind'));
    var kindInput = document.createElement('input');
    kindInput.type = 'text';
    kindInput.className = 'mk-input';
    kindInput.setAttribute('list', 'mkKindList');
    kindInput.placeholder = '经验 / 教训 / 知识 / 事实 / 办案要点';
    kindInput.value = '经验';
    fKind.appendChild(kindInput);
    var fImp = el('div', 'mk-field');
    fImp.appendChild(el('label', '', '重要性 importance'));
    var impSelect = document.createElement('select');
    impSelect.className = 'mk-select';
    for (var ii = 0; ii < IMPORTANCE_OPTS.length; ii++) {
      var opt = document.createElement('option');
      opt.value = IMPORTANCE_OPTS[ii].v;
      opt.textContent = IMPORTANCE_OPTS[ii].label;
      if (IMPORTANCE_OPTS[ii].v === '3') opt.selected = true;
      impSelect.appendChild(opt);
    }
    fImp.appendChild(impSelect);
    var fSrc = el('div', 'mk-field');
    fSrc.appendChild(el('label', '', '来源 source'));
    var sourceInput = document.createElement('input');
    sourceInput.type = 'text';
    sourceInput.className = 'mk-input';
    sourceInput.placeholder = '人工 / 行动建议 / 简报 / 庭审预演 / 复盘';
    sourceInput.value = '人工';
    fSrc.appendChild(sourceInput);
    row1.appendChild(fKind); row1.appendChild(fImp); row1.appendChild(fSrc);
    sec1.appendChild(row1);

    var row2 = el('div', 'mk-row');
    var fRef = el('div', 'mk-field');
    fRef.appendChild(el('label', '', '来源引用 ref_id（可选）'));
    var refInput = document.createElement('input');
    refInput.type = 'text';
    refInput.className = 'mk-input';
    refInput.placeholder = '如 case:case_demo_1 / evidence:<id>';
    fRef.appendChild(refInput);
    var fTags = el('div', 'mk-field');
    fTags.appendChild(el('label', '', '标签 tags（逗号分隔）'));
    var tagsInput = document.createElement('input');
    tagsInput.type = 'text';
    tagsInput.className = 'mk-input';
    tagsInput.placeholder = '如 现场勘查,夜间';
    fTags.appendChild(tagsInput);
    row2.appendChild(fRef); row2.appendChild(fTags);
    sec1.appendChild(row2);

    var titleInput = document.createElement('input');
    titleInput.type = 'text';
    titleInput.className = 'mk-input';
    titleInput.placeholder = '标题 title（add 必填，≤240 字节）';
    sec1.appendChild(titleInput);

    var contentInput = document.createElement('textarea');
    contentInput.className = 'mk-area';
    contentInput.placeholder = '内容 content（add 必填，≤2000 字节；换行会归一为空格）';
    sec1.appendChild(contentInput);

    var btnRow = el('div', 'mk-row');
    var addBtn = el('button', 'mk-btn primary', '沉淀到知识库');
    addBtn.type = 'button';
    var saveBtn = el('button', 'mk-btn primary', '保存修改');
    saveBtn.type = 'button';
    saveBtn.style.display = 'none';
    var cancelBtn = el('button', 'mk-btn', '取消编辑');
    cancelBtn.type = 'button';
    cancelBtn.style.display = 'none';
    btnRow.appendChild(addBtn);
    btnRow.appendChild(saveBtn);
    btnRow.appendChild(cancelBtn);
    sec1.appendChild(btnRow);

    var status = el('div', 'mk-status');
    sec1.appendChild(status);
    var ingestResult = el('div', 'mk-status');
    sec1.appendChild(ingestResult);

    var clHead = el('div', 'mk-sec-h');
    clHead.appendChild(el('b', 'mk-sec-t', '本案已沉淀记忆'));
    var clNote = el('span', 'mk-sec-note', '');
    clHead.appendChild(clNote);
    sec1.appendChild(clHead);
    var caseList = el('div', 'mk-list');
    caseList.appendChild(el('div', 'mk-empty', '点击「刷新本案列表」加载本案真实 case_memory 行（支持编辑/删除）。'));
    sec1.appendChild(caseList);

    /* ---------- 区块 2：检索 ---------- */
    var sec2 = el('div', 'mk-sec');
    var h2 = el('div', 'mk-sec-h');
    h2.appendChild(el('b', 'mk-sec-t', '检索'));
    h2.appendChild(el('span', 'mk-sec-note', '只读 SQL：关键词在 title/content/tags 子串匹配，多词按 AND'));
    sec2.appendChild(h2);

    var srow = el('div', 'mk-row');
    var qInput = document.createElement('input');
    qInput.type = 'text';
    qInput.className = 'mk-input';
    qInput.placeholder = '关键词（空格分词，最多 8 个，多词按 AND）';
    srow.appendChild(qInput);
    var onlyCaseWrap = el('label', 'mk-check');
    var onlyCase = document.createElement('input');
    onlyCase.type = 'checkbox';
    onlyCase.checked = !!cid;
    onlyCase.disabled = !cid;
    onlyCaseWrap.appendChild(onlyCase);
    onlyCaseWrap.appendChild(el('span', '', '仅本案' + (cid ? '（' + cid + '）' : '（未绑定案件）')));
    srow.appendChild(onlyCaseWrap);
    var limitSel = document.createElement('select');
    limitSel.className = 'mk-select';
    limitSel.style.flex = '0 0 86px';
    limitSel.style.minWidth = '70px';
    for (var li = 0; li < LIMIT_OPTS.length; li++) {
      var lo = document.createElement('option');
      lo.value = LIMIT_OPTS[li];
      lo.textContent = '上限 ' + LIMIT_OPTS[li];
      if (LIMIT_OPTS[li] === '30') lo.selected = true;
      limitSel.appendChild(lo);
    }
    srow.appendChild(limitSel);
    var searchBtn = el('button', 'mk-btn primary', '检索');
    searchBtn.type = 'button';
    srow.appendChild(searchBtn);
    sec2.appendChild(srow);

    var searchSummary = el('div', 'mk-status');
    sec2.appendChild(searchSummary);

    var searchTools = el('div', 'mk-tools');
    var btnCopyJson = el('button', 'mk-btn mini', '复制 JSON');
    btnCopyJson.type = 'button';
    var btnCopyMd = el('button', 'mk-btn mini', '复制 Markdown');
    btnCopyMd.type = 'button';
    var btnExport = el('button', 'mk-btn mini', '导出 .md');
    btnExport.type = 'button';
    var searchTip = el('span', 'mk-tip', '');
    searchTools.appendChild(btnCopyJson);
    searchTools.appendChild(btnCopyMd);
    searchTools.appendChild(btnExport);
    searchTools.appendChild(searchTip);
    sec2.appendChild(searchTools);

    var searchResults = el('div', 'mk-list');
    searchResults.appendChild(el('div', 'mk-empty', '输入关键词（可留空）并点击「检索」：查询 case_memory 真实行；不支持 AI 归并总结。'));
    sec2.appendChild(searchResults);

    dual.appendChild(sec1);
    dual.appendChild(sec2);
    root.appendChild(dual);
    root.appendChild(el('div', 'mk-hint', '沉淀为真实写库（case_memory）+ 哈希链审计（MEMORY_INGEST/MEMORY_UPDATE/MEMORY_DELETE）；删除为真实 DELETE，不可恢复；检索不写库、不调用大模型。'));

    st.kindInput = kindInput; st.titleInput = titleInput; st.contentInput = contentInput;
    st.tagsInput = tagsInput; st.sourceInput = sourceInput; st.refInput = refInput; st.impSelect = impSelect;
    st.addBtn = addBtn; st.saveBtn = saveBtn; st.cancelBtn = cancelBtn;
    st.status = status; st.ingestResult = ingestResult; st.caseList = caseList; st.caseListHead = clNote;
    st.qInput = qInput; st.onlyCase = onlyCase; st.limitSel = limitSel; st.searchBtn = searchBtn;
    st.searchSummary = searchSummary; st.searchTools = searchTools; st.searchResults = searchResults; st.searchTip = searchTip;

    function setCaseNote() {
      clNote.textContent = st.caseId ? ('案件 ' + st.caseId) : '未绑定案件';
    }
    setCaseNote();

    function setBusy(b) {
      st.busy = b;
      var ctrls = [kindInput, titleInput, contentInput, tagsInput, sourceInput, refInput, impSelect,
        addBtn, saveBtn, cancelBtn, qInput, onlyCase, limitSel, searchBtn, btnReload];
      for (var i = 0; i < ctrls.length; i++) ctrls[i].disabled = !!b;
      if (!b && onlyCaseWrap) {
        onlyCase.disabled = !st.caseId;
        if (!st.caseId) onlyCase.checked = false;
      }
    }

    function fillForm(it) {
      st.editingId = it.id;
      kindInput.value = it.kind || '经验';
      impSelect.value = String(it.importance_level || 3);
      if (!impSelect.value) impSelect.value = '3';
      sourceInput.value = it.source || '人工';
      refInput.value = it.ref_id || '';
      tagsInput.value = it.tags || '';
      titleInput.value = it.title || '';
      contentInput.value = it.content || '';
      addBtn.style.display = 'none';
      saveBtn.style.display = '';
      cancelBtn.style.display = '';
      status.className = 'mk-status ok';
      status.textContent = '正在编辑记忆 ' + it.id + '：修改后点击「保存修改」（写回 case_memory 并写审计）。';
      if (typeof titleInput.scrollIntoView === 'function') {
        try { titleInput.scrollIntoView({ block: 'nearest' }); } catch (e) {}
      }
    }
    function resetEdit() {
      st.editingId = '';
      addBtn.style.display = '';
      saveBtn.style.display = 'none';
      cancelBtn.style.display = 'none';
    }
    function clearForm() {
      kindInput.value = '经验';
      impSelect.value = '3';
      sourceInput.value = '人工';
      refInput.value = '';
      tagsInput.value = '';
      titleInput.value = '';
      contentInput.value = '';
    }

    function renderCaseList(res) {
      clear(caseList);
      if (!res || !res.ok) {
        caseList.appendChild(el('div', 'mk-err', '加载本案记忆失败：' + (res && res.message ? res.message : '未知错误') + (res && res.code ? '（' + res.code + '）' : '')));
        return;
      }
      var items = res.items || [];
      clNote.textContent = '案件 ' + st.caseId + ' · 命中 ' + res.total + ' 条，返回 ' + items.length + ' 条';
      if (!items.length) {
        caseList.appendChild(el('div', 'mk-empty', '本案暂无已沉淀的记忆；可在上方填写经验后点击「沉淀到知识库」。'));
        return;
      }
      for (var i = 0; i < items.length; i++) {
        (function (it) {
          caseList.appendChild(renderItemCard(it, {
            editing: st.editingId === it.id,
            onEdit: function () {
              if (st.busy) return;
              fillForm(it);
              renderCaseList(res);
            },
            onDelete: function () { doDelete(it); }
          }));
        })(items[i]);
      }
    }

    function loadCaseList() {
      if (!st.caseId) {
        clear(caseList);
        caseList.appendChild(el('div', 'mk-empty', '未绑定案件：无法加载本案记忆列表。'));
        return Promise.resolve(null);
      }
      if (st.busy) return Promise.resolve(null);
      setBusy(true);
      var et = el('div', 'mk-loading', '正在读取本案 case_memory 真实行…');
      clear(caseList);
      caseList.appendChild(et);
      return search({ caseId: st.caseId, limit: 100 }).then(function (res) {
        if (st.disposed) return res;
        setBusy(false);
        renderCaseList(res);
        return res;
      });
    }

    function showIngestResult(r) {
      clear(ingestResult);
      var cls = r.ok ? 'mk-status ok' : 'mk-status err';
      ingestResult.className = cls;
      if (!r.ok) {
        ingestResult.textContent = '操作失败：' + r.message + (r.code ? '（' + r.code + '）' : '');
        status.className = 'mk-status err';
        status.textContent = '操作失败：' + r.message;
        return;
      }
      var txt = r.message || '操作成功';
      if (r.action === 'add') {
        txt = (r.deduped ? '已去重（未重复写入）：' : '已沉淀写入：') + 'id=' + r.id +
          ' · deduped=' + (r.deduped ? 'true' : 'false') + ' · audit=' + (r.audit ? 'true' : 'false') +
          (r.audit_action ? '（' + r.audit_action + '）' : '');
      } else if (r.action === 'update') {
        txt = '已更新：id=' + r.id + ' · audit=' + (r.audit ? 'true' : 'false') + '（' + (r.audit_action || 'MEMORY_UPDATE') + '）';
      } else if (r.action === 'delete') {
        txt = '已删除：id=' + r.id + ' · audit=' + (r.audit ? 'true' : 'false') + '（' + (r.audit_action || 'MEMORY_DELETE') + '）';
      }
      if (r.item) {
        var it = r.item;
        txt += ' · ' + (it.kind || '') + ' / ' + it.title + ' / 重要性 ' + it.importance_level + '/5' +
          (it.tags ? ' / 标签 ' + it.tags : '');
      }
      if (r.warnings && r.warnings.length) txt += '\n提示：' + r.warnings.join('；');
      ingestResult.textContent = txt;
      status.className = 'mk-status ok';
      status.textContent = r.message || '操作成功';
    }

    function submitAdd() {
      if (st.busy) return;
      if (!st.caseId) {
        status.className = 'mk-status err';
        status.textContent = '尚未绑定案件：请先 attachCaseDetail(box, caseId)。';
        return;
      }
      var payload = buildIngestPayload({
        action: 'add', caseId: st.caseId, kind: kindInput.value, title: titleInput.value,
        content: contentInput.value, source: sourceInput.value, ref_id: refInput.value,
        importance: impSelect.value, tags: tagsInput.value
      });
      if (!payload.title || !trim(payload.title)) {
        status.className = 'mk-status err';
        status.textContent = '请填写标题 title（add 必填）。';
        return;
      }
      if (!payload.content || !trim(payload.content)) {
        status.className = 'mk-status err';
        status.textContent = '请填写内容 content（add 必填）。';
        return;
      }
      var okC = true;
      if (typeof G.confirm === 'function') {
        okC = G.confirm('确认将该经验沉淀到知识库（真实写入 case_memory 并写审计）？\n\n案件：' + st.caseId +
          '\n类型：' + (payload.kind || '经验') + '\n标题：' + clip(payload.title, 60) +
          '\n重要性：' + impSelect.value + '/5');
      }
      if (!okC) return;
      setBusy(true);
      status.className = 'mk-status';
      status.textContent = '正在沉淀写入 case_memory…';
      clear(ingestResult);
      ingest(payload).then(function (r) {
        if (st.disposed) return;
        setBusy(false);
        showIngestResult(r);
        if (r && r.ok) {
          resetEdit();
          clearForm();
          loadCaseList();
        }
      });
    }

    function submitUpdate() {
      if (st.busy || !st.editingId) return;
      var payload = buildIngestPayload({
        action: 'update', caseId: st.caseId, id: st.editingId, kind: kindInput.value,
        title: titleInput.value, content: contentInput.value, source: sourceInput.value,
        ref_id: refInput.value, importance: impSelect.value, tags: tagsInput.value
      });
      if (!trim(titleInput.value) || !trim(contentInput.value)) {
        status.className = 'mk-status err';
        status.textContent = '编辑时 title/content 不能为空（留空会返回 BAD_REQUEST）。';
        return;
      }
      var okC = true;
      if (typeof G.confirm === 'function') {
        okC = G.confirm('确认保存对记忆 ' + st.editingId + ' 的修改（真实更新 case_memory 并写审计 MEMORY_UPDATE）？');
      }
      if (!okC) return;
      setBusy(true);
      status.className = 'mk-status';
      status.textContent = '正在更新记忆 ' + st.editingId + '…';
      ingest(payload).then(function (r) {
        if (st.disposed) return;
        setBusy(false);
        showIngestResult(r);
        if (r && r.ok) {
          resetEdit();
          clearForm();
          loadCaseList();
        }
      });
    }

    function doDelete(it) {
      if (st.busy || !it || !it.id) return;
      var okC = true;
      if (typeof G.confirm === 'function') {
        okC = G.confirm('确认删除该记忆？\n\nid：' + it.id + '\n标题：' + clip(it.title, 60) +
          '\n\n此操作将真实 DELETE case_memory 行并写入审计 MEMORY_DELETE，不可恢复。');
      }
      if (!okC) return;
      setBusy(true);
      status.className = 'mk-status';
      status.textContent = '正在删除记忆 ' + it.id + '…';
      ingest({ action: 'delete', caseId: st.caseId, id: it.id }).then(function (r) {
        if (st.disposed) return;
        setBusy(false);
        showIngestResult(r);
        if (r && r.ok) {
          if (st.editingId === it.id) { resetEdit(); clearForm(); }
          loadCaseList();
        }
      });
    }

    function renderSearchResults(res) {
      clear(searchResults);
      clear(searchTip);
      if (!res || !res.ok) {
        searchSummary.className = 'mk-status err';
        searchSummary.textContent = '检索失败：' + (res && res.message ? res.message : '未知错误') + (res && res.code ? '（' + res.code + '）' : '');
        searchResults.appendChild(el('div', 'mk-err', '检索失败：' + (res && res.message ? res.message : '未知错误')));
        return;
      }
      st.lastSearch = res;
      searchSummary.className = 'mk-status ok';
      searchSummary.textContent = '命中 ' + res.total + ' 条，返回 ' + res.items.length + ' 条' +
        (res.truncated ? '（已截断：达到上限 ' + ((res.limits && res.limits.limit) || res.items.length) + '）' : '') +
        (res.summary ? '\n' + res.summary : '');
      if (res.warnings && res.warnings.length) {
        searchResults.appendChild(el('div', 'mk-warn', '提示：' + res.warnings.join('；')));
      }
      if (!res.items.length) {
        searchResults.appendChild(el('div', 'mk-empty', '无匹配记忆：后端返回 items=[]（count=0）。可尝试减少关键词或取消「仅本案」。'));
        return;
      }
      for (var i = 0; i < res.items.length; i++) {
        searchResults.appendChild(renderItemCard(res.items[i], { actions: false }));
      }
    }

    function doSearch() {
      if (st.busy) return;
      var useCase = st.onlyCase.checked && st.caseId;
      var payload = buildSearchPayload({
        q: qInput.value, caseId: useCase ? st.caseId : '', limit: limitSel.value
      });
      setBusy(true);
      searchSummary.className = 'mk-status';
      searchSummary.textContent = '正在只读检索 case_memory…';
      clear(searchResults);
      searchResults.appendChild(el('div', 'mk-loading', '正在检索真实案件记忆…'));
      clear(searchTip);
      search(payload).then(function (res) {
        if (st.disposed) return;
        setBusy(false);
        renderSearchResults(res);
      });
    }

    addBtn.onclick = submitAdd;
    saveBtn.onclick = submitUpdate;
    cancelBtn.onclick = function () {
      if (st.busy) return;
      resetEdit();
      clearForm();
      status.className = 'mk-status';
      status.textContent = '已取消编辑。';
      if (st.caseId) loadCaseList();
    };
    searchBtn.onclick = doSearch;
    qInput.onkeydown = function (ev) {
      ev = ev || (typeof event !== 'undefined' ? event : null);
      if (ev && (ev.key === 'Enter' || ev.keyCode === 13)) {
        if (ev.preventDefault) ev.preventDefault();
        doSearch();
      }
    };
    btnReload.onclick = function () { if (!st.busy) loadCaseList(); };
    btnCopyJson.onclick = function () {
      if (!st.lastSearch) { searchTip.textContent = '请先检索。'; return; }
      var js = '';
      try { js = JSON.stringify(st.lastSearch, null, 2); } catch (e) { js = ''; }
      copyText(js, function (ok) {
        searchTip.textContent = ok ? '已复制检索结果 JSON 到剪贴板。' : '复制失败：当前环境不支持剪贴板。';
      });
    };
    btnCopyMd.onclick = function () {
      if (!st.lastSearch) { searchTip.textContent = '请先检索。'; return; }
      var md = buildMarkdown(st.lastSearch);
      copyText(md, function (ok) {
        searchTip.textContent = ok ? '已复制 Markdown 到剪贴板。' : '复制失败：当前环境不支持剪贴板，请使用「导出 .md」。';
      });
    };
    btnExport.onclick = function () {
      if (!st.lastSearch) { searchTip.textContent = '请先检索。'; return; }
      var ok = exportMd(safeFileName(st.lastSearch.case_id || st.caseId), buildMarkdown(st.lastSearch));
      searchTip.textContent = ok ? '已开始导出 .md 文件。' : '导出失败：当前环境不支持文件下载。';
    };

    root.__xzMK = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    if (st.caseId && typeof Promise === 'function') loadCaseList();
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    run: run,
    ingest: ingest,
    search: search,
    state: function () { return { stylesInjected: injected }; },
    _core: {
      buildIngestPayload: buildIngestPayload,
      buildSearchPayload: buildSearchPayload,
      normalizeItem: normalizeItem,
      normalizeItems: normalizeItems,
      normalizeIngestResult: normalizeIngestResult,
      normalizeSearchResult: normalizeSearchResult,
      buildMarkdown: buildMarkdown,
      safeFileName: safeFileName,
      splitTags: splitTags,
      importanceLabel: importanceLabel,
      KINDS: KINDS
    }
  };
  G.XzMemKg = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
