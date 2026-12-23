/* innov_syncconflict.js - 犀照「跨端同步冲突中心」前端面板
 * 挂载：案件详情 -> window.XzSyncConflict.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/sync/conflicts'  （只读检测）
 *      POST ... + '/sync/resolve'    （人工解决，写库并落审计）
 *      响应契约见 c_app/xz_syncconflict.h
 * 展示：真实检测冲突统计徽章（open/resolved/severity）、冲突卡片（source/table/kind/title/
 *      summary/local vs remote/severity/status），每条 open 冲突可「保留本地/保留远端/合并/忽略」
 *      并二次确认解决；支持来源/状态筛选、清空、复制 JSON、复制 Markdown、导出 .md；
 *      加载/错误/空态如实显示；醒目「需人工复核」提示。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：buildPayload / normalizeResult / normalizeConflict / buildMarkdown / safeFileName /
 *        normalizeResolveResult / buildResolvePayload / validResolution 挂载 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzSyncConflict && G.XzSyncConflict.attachCaseDetail) return;

  var STYLE_ID = 'xzSyncConflictStyle';
  var injected = false;
  var SOURCES = ['memory_conflict', 'kg_conflict', 'mobile_capture', 'wenjian_step', 'digest'];
  var SOURCE_LABEL = {
    memory_conflict: '记忆冲突', kg_conflict: '知识图谱冲突', mobile_capture: '移动采集',
    wenjian_step: '闻简步骤', digest: '摘要游标'
  };
  var KIND_LABEL = {
    unresolved_conflict: '未解决冲突', duplicate_diff: '重复内容不一致', status_conflict: '状态冲突',
    orphan_case_ref: '引用不存在的案件', digest_mismatch: '摘要不一致', resolved_record: '历史已解决'
  };
  var SEVERITY_LABEL = { high: '高', medium: '中', low: '低' };
  var STATUS_LABEL = { open: '未解决', resolved: '已解决' };
  var RESOLUTION_LABEL = { local: '保留本地', remote: '保留远端', merged: '合并', ignore: '忽略' };
  var REVIEW_LINE = '需人工复核：冲突均由真实同步相关表确定性检出；解决操作写入 sync_conflict_resolutions 并写入审计，仅作办案辅助，须办案人员逐条核对后确认。';
  var MAX_CONFLICTS = 200;

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }

  function sourceLabel(s) { var k = str(s); return SOURCE_LABEL[k] ? SOURCE_LABEL[k] : (k || '来源'); }
  function kindLabel(k) { var v = str(k); return KIND_LABEL[v] ? KIND_LABEL[v] : (v || '冲突'); }
  function severityLabel(s) { var v = str(s); return SEVERITY_LABEL[v] ? SEVERITY_LABEL[v] : (v || '中'); }
  function severityCls(s) { if (s === 'high') return 'err'; if (s === 'medium') return 'warn'; return 'muted'; }
  function statusLabel(s) { var v = str(s); return STATUS_LABEL[v] ? STATUS_LABEL[v] : v; }
  function statusCls(s) { return s === 'resolved' ? 'ok' : 'warn'; }
  function resolutionLabel(r) { var v = str(r); return RESOLUTION_LABEL[v] ? RESOLUTION_LABEL[v] : (v || '未解决'); }
  function validResolution(r) { var v = trim(r).toLowerCase(); return v === 'local' || v === 'remote' || v === 'merged' || v === 'ignore'; }

  /* 构造 /sync/conflicts 请求体：{case_id?, source?, status?, limit} */
  function buildPayload(opts) {
    opts = opts || {};
    var out = {};
    var cid = trim(opts.caseId != null ? opts.caseId : opts.case_id);
    if (cid) out.case_id = cid;
    var src = trim(opts.source);
    if (src && src !== 'all') out.source = src;
    var stt = trim(opts.status);
    if (stt && stt !== 'all') out.status = stt;
    var lim = opts.limit;
    var n = parseInt(lim == null || lim === '' ? '50' : String(lim), 10);
    if (!isFinite(n) || n < 1) n = 50;
    if (n > 200) n = 200;
    out.limit = n;
    return out;
  }

  function normalizeFields(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      if (typeof arr[i] !== 'string') continue;
      var f = trim(arr[i]);
      if (f) out.push(f);
    }
    return out;
  }

  /* 单条冲突规范化：缺省补安全默认值，不做任何伪造 */
  function normalizeConflict(c) {
    if (!c || typeof c !== 'object') return null;
    var id = trim(c.id);
    if (!id) return null;
    var src = trim(c.source) || 'unknown';
    return {
      id: id,
      source: src,
      table: trim(c.table),
      record_ref: trim(c.record_ref),
      case_id: trim(c.case_id),
      kind: trim(c.kind) || 'unknown',
      title: trim(c.title) || (kindLabel(c.kind) + ' · ' + id),
      summary: str(c.summary),
      local: str(c.local),
      remote: str(c.remote),
      fields: normalizeFields(c.fields),
      severity: (function () { var s = trim(c.severity).toLowerCase(); return (s === 'high' || s === 'medium' || s === 'low') ? s : 'medium'; })(),
      status: trim(c.status) === 'resolved' ? 'resolved' : 'open',
      created_at: str(c.created_at),
      evidence_count: typeof c.evidence_count === 'number' ? c.evidence_count : (parseInt(c.evidence_count, 10) || 0),
      resolution: trim(c.resolution),
      merged_value: str(c.merged_value),
      resolved_by: trim(c.resolved_by),
      resolved_at: str(c.resolved_at),
      note: str(c.note)
    };
  }

  function normalizeCounts(raw) {
    raw = (raw && typeof raw === 'object') ? raw : {};
    var bsIn = (raw.by_source && typeof raw.by_source === 'object') ? raw.by_source : {};
    var bvIn = (raw.by_severity && typeof raw.by_severity === 'object') ? raw.by_severity : {};
    var bs = {};
    var i;
    for (i = 0; i < SOURCES.length; i++) {
      var k = SOURCES[i];
      bs[k] = parseInt(bsIn[k], 10) || 0;
    }
    for (var key in bsIn) {
      if (Object.prototype.hasOwnProperty.call(bsIn, key) && !Object.prototype.hasOwnProperty.call(bs, key)) {
        bs[key] = parseInt(bsIn[key], 10) || 0;
      }
    }
    return {
      by_source: bs,
      by_severity: {
        high: parseInt(bvIn.high, 10) || 0,
        medium: parseInt(bvIn.medium, 10) || 0,
        low: parseInt(bvIn.low, 10) || 0
      },
      open: parseInt(raw.open, 10) || 0,
      resolved: parseInt(raw.resolved, 10) || 0
    };
  }

  function normalizeWarnings(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var w = trim(arr[i]);
      if (w) out.push(w);
    }
    return out;
  }

  /* 规范化 /sync/conflicts 响应 */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'sync_conflicts', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'sync_conflicts'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '同步冲突检测失败')
      };
    }
    var arr = isArr(d.conflicts) ? d.conflicts : [];
    var list = [];
    for (var i = 0; i < arr.length && list.length < MAX_CONFLICTS; i++) {
      var c = normalizeConflict(arr[i]);
      if (c) list.push(c);
    }
    return {
      ok: true,
      tool: str(d.tool || 'sync_conflicts'),
      conflicts: list,
      counts: normalizeCounts(d.counts),
      total: typeof d.total === 'number' ? d.total : list.length,
      returned: typeof d.returned === 'number' ? d.returned : list.length,
      truncated: d.truncated === true,
      filters: (d.filters && typeof d.filters === 'object') ? d.filters : {},
      summary: str(d.summary),
      warnings: normalizeWarnings(d.warnings),
      generated_at: str(d.generated_at),
      requires_human_review: d.requires_human_review !== false
    };
  }

  /* 构造 /sync/resolve 请求体 */
  function buildResolvePayload(p) {
    p = p || {};
    var out = {};
    var id = trim(p.id != null ? p.id : p.conflict_id);
    if (id) out.id = id;
    var res = trim(p.resolution).toLowerCase();
    if (res) out.resolution = res;
    var mv = str(p.merged_value);
    if (mv !== '' && res === 'merged') out.merged_value = clip(mv, 280);
    var actor = trim(p.actor);
    if (actor) out.actor = clip(actor, 64);
    var note = trim(p.note);
    if (note) out.note = clip(note, 300);
    return out;
  }

  function normalizeApplied(a) {
    a = (a && typeof a === 'object') ? a : {};
    return {
      table_changed: a.table_changed === true,
      strategy: str(a.strategy),
      business_table: str(a.business_table),
      business_row: str(a.business_row),
      business_resolution: str(a.business_resolution),
      resolution_row: typeof a.resolution_row === 'number' ? a.resolution_row : (parseInt(a.resolution_row, 10) || 0),
      merged_value: str(a.merged_value)
    };
  }

  /* 规范化 /sync/resolve 响应 */
  function normalizeResolveResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'sync_resolve', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'sync_resolve'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '冲突解决失败')
      };
    }
    return {
      ok: true,
      tool: str(d.tool || 'sync_resolve'),
      id: str(d.id),
      resolution: str(d.resolution),
      resolved: d.resolved !== false,
      source: str(d.source),
      table: str(d.table),
      record_ref: str(d.record_ref),
      case_id: str(d.case_id),
      actor: str(d.actor),
      resolved_at: str(d.resolved_at),
      merged_value: str(d.merged_value),
      note: str(d.note),
      previous_resolution: str(d.previous_resolution),
      applied: normalizeApplied(d.applied),
      audit: d.audit !== false,
      message: str(d.message || '已记录解决决议并写入审计。')
    };
  }

  /* 由结构化字段拼 Markdown（纯文本，用于复制/导出） */
  function buildMarkdown(data) {
    data = data || {};
    var lines = [];
    var i, c;
    lines.push('# 跨端同步冲突中心');
    lines.push('');
    lines.push('> ' + REVIEW_LINE);
    lines.push('');
    lines.push('## 综述');
    lines.push(trim(data.summary) || '（无）');
    var counts = normalizeCounts(data.counts);
    lines.push('');
    lines.push('## 统计');
    lines.push('- 总计：' + (typeof data.total === 'number' ? data.total : normalizeList(data.conflicts).length) +
      '（未解决 ' + counts.open + '，已解决 ' + counts.resolved + '）');
    lines.push('- 严重度：高 ' + counts.by_severity.high + ' / 中 ' + counts.by_severity.medium + ' / 低 ' + counts.by_severity.low);
    lines.push('- 来源：记忆冲突 ' + counts.by_source.memory_conflict + '，图谱冲突 ' + counts.by_source.kg_conflict +
      '，移动采集 ' + counts.by_source.mobile_capture + '，闻简步骤 ' + counts.by_source.wenjian_step +
      '，摘要游标 ' + counts.by_source.digest);
    if (data.generated_at) {
      lines.push('');
      lines.push('检测时间：' + data.generated_at);
    }
    if (isArr(data.warnings) && data.warnings.length) {
      lines.push('');
      lines.push('## 告警');
      for (i = 0; i < data.warnings.length; i++) lines.push('- ' + data.warnings[i]);
    }
    lines.push('');
    lines.push('## 冲突列表');
    var list = normalizeList(data.conflicts);
    if (!list.length) {
      lines.push('- （无）');
    } else {
      for (i = 0; i < list.length; i++) {
        c = list[i];
        lines.push('');
        lines.push('### ' + (i + 1) + '. [' + severityLabel(c.severity) + '/' + statusLabel(c.status) + '] ' + c.title);
        lines.push('- id：' + c.id);
        lines.push('- 来源：' + sourceLabel(c.source) + '（' + c.source + '）；表：' + c.table + '；记录：' + c.record_ref);
        lines.push('- 案件：' + (c.case_id || '（未指定）') + '；类型：' + kindLabel(c.kind) + '（' + c.kind + '）');
        lines.push('- 创建时间：' + (c.created_at || '-') + '；证据数：' + c.evidence_count);
        if (c.summary) lines.push('- 说明：' + c.summary);
        lines.push('- 本地/最新：' + (c.local || '（空）'));
        lines.push('- 远端/另一版本：' + (c.remote || '（空）'));
        if (c.fields && c.fields.length) lines.push('- 差异字段：' + c.fields.join('、'));
        if (c.status === 'resolved') {
          lines.push('- 解决：' + resolutionLabel(c.resolution) + (c.resolution ? '（' + c.resolution + '）' : '') +
            '；解决人：' + (c.resolved_by || '-') + '；时间：' + (c.resolved_at || '-'));
          if (c.merged_value) lines.push('- 合并值：' + c.merged_value);
          if (c.note) lines.push('- 备注：' + c.note);
        }
      }
    }
    lines.push('');
    lines.push('---');
    lines.push(REVIEW_LINE);
    lines.push('');
    return lines.join('\n');
  }

  function normalizeList(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length && out.length < MAX_CONFLICTS; i++) {
      var c = normalizeConflict(arr[i]);
      if (c) out.push(c);
    }
    return out;
  }

  /* 安全文件名：跨端同步冲突_<caseId|all>_<YYYYMMDD_HHMM>.md */
  function safeFileName(caseId) {
    var s = String(caseId || 'all').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'all';
    if (s.length > 40) s = s.slice(0, 40);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '跨端同步冲突_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) +
      '_' + pad(d.getHours()) + pad(d.getMinutes()) + '.md';
  }

  /* ================= 剪贴板 / 导出 ================= */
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

  /* ================= HTTP 封装（POST JSON 同源，fetch + XHR 回退） ================= */
  function postJson(path, payload) {
    return new Promise(function (resolve) {
      var url = String(apiBase()).replace(/\/+$/, '') + path;
      var body;
      try { body = JSON.stringify(payload || {}); }
      catch (e0) {
        resolve({ netErr: '请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)) });
        return;
      }
      function finish(status, okHttp, txt) {
        resolve({ okHttp: okHttp, status: status, text: txt || '' });
      }
      if (typeof fetch === 'function') {
        fetch(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: body })
          .then(function (res) {
            return res.text().then(function (txt) { finish(res.status, res.ok, txt); });
          })
          .catch(function (err) {
            resolve({ netErr: '请求失败：' + (err && err.message ? err.message : String(err)) });
          });
      } else {
        try {
          var xhr = new XMLHttpRequest();
          xhr.open('POST', url, true);
          xhr.setRequestHeader('Content-Type', 'application/json');
          xhr.onreadystatechange = function () {
            if (xhr.readyState !== 4) return;
            finish(xhr.status, xhr.status >= 200 && xhr.status < 300, xhr.responseText || '');
          };
          xhr.onerror = function () {
            resolve({ netErr: '网络错误：无法连接 ' + url });
          };
          xhr.send(body);
        } catch (e3) {
          resolve({ netErr: '请求失败：' + (e3 && e3.message ? e3.message : String(e3)) });
        }
      }
    });
  }

  function parseResponse(tool, r) {
    if (r && r.netErr) {
      return { ok: false, tool: tool, code: 'NETWORK', message: r.netErr };
    }
    var o = null;
    try { o = r.text ? JSON.parse(r.text) : null; } catch (e) { o = null; }
    if (!r.okHttp) {
      var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(r.text, 200);
      return { ok: false, tool: tool, code: 'HTTP_' + r.status, message: 'HTTP ' + r.status + '：' + msg };
    }
    if (!o || typeof o !== 'object') {
      return { ok: false, tool: tool, code: 'BAD_RESPONSE', message: '后端返回不是合法 JSON：' + clip(r.text, 200) };
    }
    return null;
  }

  /* 调用后端检测接口：POST /sync/conflicts；返回 Promise<规范化结果>（不 reject） */
  function run(payload) {
    return new Promise(function (resolve) {
      var body = buildPayload(payload || {});
      postJson('/sync/conflicts', body).then(function (r) {
        var perr = parseResponse('sync_conflicts', r);
        if (perr) { resolve(perr); return; }
        var o = null;
        try { o = JSON.parse(r.text); } catch (e) { o = null; }
        resolve(normalizeResult(o));
      });
    });
  }

  /* 调用后端解决接口：POST /sync/resolve；返回 Promise<规范化结果>（不 reject） */
  function resolve(payload) {
    return new Promise(function (resolveP) {
      var p = payload || {};
      if (!trim(p.id != null ? p.id : p.conflict_id)) {
        resolveP({ ok: false, tool: 'sync_resolve', code: 'BAD_REQUEST', message: '缺少冲突 id，无法解决。' });
        return;
      }
      if (!validResolution(p.resolution)) {
        resolveP({ ok: false, tool: 'sync_resolve', code: 'BAD_REQUEST', message: 'resolution 仅支持 local（保留本地）/remote（保留远端）/merged（合并）/ignore（忽略）。' });
        return;
      }
      var body = buildResolvePayload(p);
      postJson('/sync/resolve', body).then(function (r) {
        var perr = parseResponse('sync_resolve', r);
        if (perr) { resolveP(perr); return; }
        var o = null;
        try { o = JSON.parse(r.text); } catch (e) { o = null; }
        resolveP(normalizeResolveResult(o));
      });
    });
  }

  /* ================= 样式（仅注入一次） ================= */
  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.sc-root{margin:6px 0 4px;border:1px solid rgba(13,148,136,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(244,252,250,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.sc-root *{box-sizing:border-box}',
      '.sc-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.sc-title{font-size:14px;font-weight:700}',
      '.sc-sub{font-size:10.5px;color:#7a879f}',
      '.sc-head .sc-btn{margin-left:auto}',
      '.sc-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.sc-select{height:30px;border:1px solid rgba(23,38,74,.16);border-radius:8px;background:#fff;color:#1b2436;font-family:inherit;font-size:11.5px;padding:0 8px;outline:none}',
      '.sc-select:focus{border-color:rgba(13,148,136,.7);box-shadow:0 0 0 2px rgba(13,148,136,.12)}',
      '.sc-input{flex:1 1 180px;min-width:140px;height:30px;border:1px solid rgba(23,38,74,.16);border-radius:8px;background:#fff;color:#1b2436;font-family:inherit;font-size:11.5px;padding:0 8px;outline:none}',
      '.sc-input:focus{border-color:rgba(13,148,136,.7);box-shadow:0 0 0 2px rgba(13,148,136,.12)}',
      '.sc-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.sc-btn:hover{border-color:rgba(13,148,136,.6);color:#0f766e;background:rgba(13,148,136,.06)}',
      '.sc-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.sc-btn.primary{background:linear-gradient(120deg,#0f766e,#14b8a6);border-color:transparent;color:#fff;font-weight:700}',
      '.sc-btn.mini{height:26px;font-size:11px;padding:0 9px}',
      '.sc-btn.solve{background:linear-gradient(120deg,#b45309,#f59e0b);border-color:transparent;color:#fff;font-weight:700}',
      '.sc-btn.mini.solve{background:linear-gradient(120deg,#b45309,#f59e0b);color:#fff}',
      '.sc-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap;word-break:break-word}',
      '.sc-status.err{color:#a32857}.sc-status.ok{color:#1e7d4f}',
      '.sc-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.sc-review{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.sc-body{display:flex;flex-direction:column;gap:8px}',
      '.sc-summary{font-size:11.5px;color:#0f4c46;background:rgba(13,148,136,.07);border:1px solid rgba(13,148,136,.22);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '.sc-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.sc-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.sc-badge.info{background:rgba(13,148,136,.12);border-color:rgba(13,148,136,.4);color:#0f766e}',
      '.sc-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.sc-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.sc-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.sc-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.sc-warns{border:1px solid rgba(255,196,102,.45);background:rgba(255,196,102,.12);border-radius:8px;padding:5px 8px;font-size:10.5px;color:#8a6415;display:flex;flex-direction:column;gap:2px}',
      '.sc-cards{display:flex;flex-direction:column;gap:8px}',
      '.sc-card{border:1px solid rgba(23,38,74,.09);border-left:3px solid #0d9488;border-radius:10px;background:#fbfefd;padding:8px 10px;display:flex;flex-direction:column;gap:5px}',
      '.sc-card.high{border-left-color:#e11d48;background:#fffafb}',
      '.sc-card.medium{border-left-color:#f59e0b;background:#fffdf7}',
      '.sc-card.low{border-left-color:#64748b;background:#fafbfc}',
      '.sc-card.resolved{opacity:.9;background:#f7faf9}',
      '.sc-ctop{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.sc-ctitle{font-size:12.5px;font-weight:700;word-break:break-word}',
      '.sc-csum{font-size:11.5px;color:#33405a;white-space:pre-wrap;word-break:break-word}',
      '.sc-meta{font-size:10px;color:#64748b;word-break:break-all;font-family:Consolas,Menlo,monospace}',
      '.sc-cmp{display:flex;gap:6px;flex-wrap:wrap}',
      '.sc-side{flex:1 1 200px;min-width:150px;border:1px solid rgba(23,38,74,.1);border-radius:8px;background:#fff;padding:5px 7px;display:flex;flex-direction:column;gap:2px}',
      '.sc-side.local{border-left:3px solid #0d9488}',
      '.sc-side.remote{border-left:3px solid #7c3aed}',
      '.sc-side-h{font-size:9.5px;font-weight:700;color:#64748b}',
      '.sc-side-v{font-size:11.5px;color:#1b2436;white-space:pre-wrap;word-break:break-word}',
      '.sc-fields{display:flex;gap:4px;flex-wrap:wrap;align-items:center;font-size:10px;color:#64748b}',
      '.sc-field{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);border:1px solid rgba(23,38,74,.1);color:#44506a}',
      '.sc-resolved{border:1px dashed rgba(30,125,79,.45);background:rgba(74,222,128,.08);border-radius:8px;padding:5px 8px;font-size:10.5px;color:#166534;display:flex;flex-direction:column;gap:2px;word-break:break-word}',
      '.sc-resrow{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.sc-astat{font-size:10.5px;color:#4a5670;word-break:break-word;white-space:pre-wrap}',
      '.sc-astat.err{color:#a32857}.sc-astat.ok{color:#1e7d4f}',
      '.sc-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.sc-tip{font-size:10.5px;color:#4a5670}',
      '.sc-hint{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px;word-break:break-word}',
      '.sc-loading{font-size:11px;color:#0f766e}',
      '.sc-err{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
      '@media(max-width:760px){.sc-root{padding:10px}.sc-side{flex-basis:100%}}'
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

  /* ================= 面板渲染 ================= */
  function renderWarnings(warns) {
    var box = el('div', 'sc-warns');
    for (var i = 0; i < warns.length; i++) box.appendChild(el('div', '', '告警：' + warns[i]));
    return box;
  }

  function renderConflictCard(conflict, st, payload) {
    var card = el('div', 'sc-card ' + conflict.severity + (conflict.status === 'resolved' ? ' resolved' : ''));
    card.setAttribute('data-id', conflict.id);
    var top = el('div', 'sc-ctop');
    top.appendChild(el('span', 'sc-badge ' + severityCls(conflict.severity), '严重度 ' + severityLabel(conflict.severity)));
    top.appendChild(el('span', 'sc-badge ' + statusCls(conflict.status), statusLabel(conflict.status)));
    top.appendChild(el('span', 'sc-badge info', sourceLabel(conflict.source)));
    top.appendChild(el('span', 'sc-badge muted', conflict.table || '表'));
    top.appendChild(el('span', 'sc-badge muted', kindLabel(conflict.kind)));
    card.appendChild(top);
    card.appendChild(el('div', 'sc-ctitle', conflict.title));
    if (conflict.summary) card.appendChild(el('div', 'sc-csum', conflict.summary));

    var meta = 'id=' + conflict.id + ' · 记录=' + (conflict.record_ref || '-') + ' · 案件=' + (conflict.case_id || '（未指定）') +
      ' · 创建=' + (conflict.created_at || '-') + ' · 证据数=' + conflict.evidence_count;
    card.appendChild(el('div', 'sc-meta', meta));

    var cmp = el('div', 'sc-cmp');
    var left = el('div', 'sc-side local');
    left.appendChild(el('div', 'sc-side-h', '本地 / 最新版本'));
    left.appendChild(el('div', 'sc-side-v', conflict.local || '（空）'));
    var right = el('div', 'sc-side remote');
    right.appendChild(el('div', 'sc-side-h', '远端 / 另一版本'));
    right.appendChild(el('div', 'sc-side-v', conflict.remote || '（空）'));
    cmp.appendChild(left);
    cmp.appendChild(right);
    card.appendChild(cmp);

    if (conflict.fields && conflict.fields.length) {
      var fr = el('div', 'sc-fields');
      fr.appendChild(el('span', '', '差异字段：'));
      for (var i = 0; i < conflict.fields.length; i++) fr.appendChild(el('span', 'sc-field', conflict.fields[i]));
      card.appendChild(fr);
    }

    if (conflict.status === 'resolved') {
      var rb = el('div', 'sc-resolved');
      var line = '已解决：' + resolutionLabel(conflict.resolution) + (conflict.resolution ? '（' + conflict.resolution + '）' : '');
      rb.appendChild(el('div', '', line + ' · 解决人：' + (conflict.resolved_by || '-') + ' · 时间：' + (conflict.resolved_at || '-')));
      if (conflict.merged_value) rb.appendChild(el('div', '', '合并值：' + conflict.merged_value));
      if (conflict.note) rb.appendChild(el('div', '', '备注：' + conflict.note));
      card.appendChild(rb);
      return card;
    }

    /* open 冲突：解决操作（二次确认 + 忙碌态） */
    var act = el('div', 'sc-resrow');
    var resSel = el('select', 'sc-select');
    resSel.setAttribute('data-role', 'resolution');
    var opts = [
      { v: 'local', t: '保留本地' },
      { v: 'remote', t: '保留远端' },
      { v: 'merged', t: '合并' },
      { v: 'ignore', t: '忽略' }
    ];
    for (var k = 0; k < opts.length; k++) {
      var op = document.createElement('option');
      op.value = opts[k].v;
      op.textContent = opts[k].t;
      resSel.appendChild(op);
    }
    var mergedInput = document.createElement('input');
    mergedInput.type = 'text';
    mergedInput.className = 'sc-input';
    mergedInput.placeholder = '合并值（选择“合并”时填写，可选）';
    var solveBtn = el('button', 'sc-btn mini solve', '确认解决');
    solveBtn.type = 'button';
    var actStat = el('span', 'sc-astat', '');
    act.appendChild(resSel);
    act.appendChild(mergedInput);
    act.appendChild(solveBtn);
    card.appendChild(act);
    card.appendChild(actStat);

    var armTimer = null;
    function reEnable() {
      try { resSel.disabled = false; mergedInput.disabled = false; solveBtn.disabled = false; } catch (e0) {}
    }
    solveBtn.onclick = function () {
      if (st.disposed) return;
      if (st.resolving) {
        actStat.className = 'sc-astat';
        actStat.textContent = '另一条冲突正在解决中，请稍候…';
        return;
      }
      var res = resSel.value;
      var merged = trim(mergedInput.value);
      var armed = solveBtn.getAttribute('data-armed') === '1';
      if (!armed) {
        solveBtn.setAttribute('data-armed', '1');
        solveBtn.textContent = '再次点击确认解决';
        actStat.className = 'sc-astat';
        actStat.textContent = '请再次点击确认：' + resolutionLabel(res) +
          (res === 'merged' ? '（合并值：' + (merged || '未填写，将记为 merged/keep_merged') + '）' : '') +
          '；确认后写入解决记录并写入审计。';
        armTimer = setTimeout(function () {
          if (st.disposed) return;
          if (solveBtn.getAttribute('data-armed') === '1' && !st.resolving) {
            solveBtn.setAttribute('data-armed', '0');
            solveBtn.textContent = '确认解决';
            actStat.textContent = '已取消确认（超时）。';
          }
        }, 6000);
        return;
      }
      if (armTimer) { clearTimeout(armTimer); armTimer = null; }
      solveBtn.setAttribute('data-armed', '0');
      solveBtn.textContent = '确认解决';
      st.resolving = conflict.id;
      resSel.disabled = true;
      mergedInput.disabled = true;
      solveBtn.disabled = true;
      actStat.className = 'sc-astat';
      actStat.textContent = '解决中…正在写入解决记录与审计（resolution=' + res + '）';
      var rp = buildResolvePayload({ id: conflict.id, resolution: res, merged_value: merged });
      resolve(rp).then(function (r) {
        if (st.disposed) return;
        if (r && r.ok) {
          var msg = r.message || '已写入解决记录并写入审计。';
          st.resolving = '';
          st.lastResolveMsg = '已解决冲突 ' + conflict.id + '：' + msg;
          actStat.className = 'sc-astat ok';
          actStat.textContent = st.lastResolveMsg + '；正在刷新列表…';
          doDetect(st.lastResolveMsg);
        } else {
          st.resolving = '';
          reEnable();
          var em = (r && r.message) ? r.message : '未知错误';
          actStat.className = 'sc-astat err';
          actStat.textContent = '解决失败：' + em + (r && r.code ? '（' + r.code + '）' : '');
          st.status.className = 'sc-status err';
          st.status.textContent = '解决失败：' + em + (r && r.code ? '（' + r.code + '）' : '');
        }
      });
    };
    return card;
  }

  function renderResult(result, d, st, payload) {
    clear(result);
    var body = el('div', 'sc-body');
    if (d.requires_human_review !== false) body.appendChild(el('div', 'sc-review', REVIEW_LINE));

    var badges = el('div', 'sc-badges');
    badges.appendChild(el('span', 'sc-badge info', 'tool=' + (d.tool || 'sync_conflicts')));
    badges.appendChild(el('span', 'sc-badge info', '总计 ' + d.total + ' 条'));
    badges.appendChild(el('span', 'sc-badge warn', '未解决 ' + d.counts.open));
    badges.appendChild(el('span', 'sc-badge ok', '已解决 ' + d.counts.resolved));
    badges.appendChild(el('span', 'sc-badge err', '高 ' + d.counts.by_severity.high));
    badges.appendChild(el('span', 'sc-badge warn', '中 ' + d.counts.by_severity.medium));
    badges.appendChild(el('span', 'sc-badge muted', '低 ' + d.counts.by_severity.low));
    if (d.truncated) badges.appendChild(el('span', 'sc-badge err', '结果已截断（返回 ' + d.returned + '/' + d.total + '）'));
    if (d.requires_human_review !== false) badges.appendChild(el('span', 'sc-badge warn', '需人工复核'));
    body.appendChild(badges);

    if (d.summary) body.appendChild(el('div', 'sc-summary', d.summary));
    if (d.warnings && d.warnings.length) body.appendChild(renderWarnings(d.warnings));

    var cards = el('div', 'sc-cards');
    if (!d.conflicts.length) {
      cards.appendChild(el('div', 'sc-empty', '未检出跨端同步冲突：真实同步表在当前筛选范围内没有可检测的冲突。'));
    } else {
      for (var i = 0; i < d.conflicts.length; i++) {
        cards.appendChild(renderConflictCard(d.conflicts[i], st, payload));
      }
    }
    body.appendChild(cards);

    var md = buildMarkdown(d);
    var tools = el('div', 'sc-tools');
    var btnCopy = el('button', 'sc-btn mini', '复制 Markdown');
    btnCopy.type = 'button';
    var btnExport = el('button', 'sc-btn mini', '导出 .md');
    btnExport.type = 'button';
    var btnCopyJson = el('button', 'sc-btn mini', '复制 JSON');
    btnCopyJson.type = 'button';
    var tip = el('span', 'sc-tip', '');
    btnCopy.onclick = function () {
      copyText(md, function (ok) {
        tip.textContent = ok ? '已复制 Markdown 到剪贴板。' : '复制失败：当前环境不支持剪贴板，请使用「导出 .md」。';
      });
    };
    btnExport.onclick = function () {
      var ok = exportMd(safeFileName((payload && payload.case_id) || d.case_id || ''), md);
      tip.textContent = ok ? '已开始导出 .md 文件。' : '导出失败：当前环境不支持文件下载。';
    };
    btnCopyJson.onclick = function () {
      var js = '';
      try { js = JSON.stringify(d, null, 2); } catch (e) { js = ''; }
      copyText(js, function (ok) {
        tip.textContent = ok ? '已复制 JSON 到剪贴板。' : '复制失败：当前环境不支持剪贴板。';
      });
    };
    tools.appendChild(btnCopy);
    tools.appendChild(btnExport);
    tools.appendChild(btnCopyJson);
    tools.appendChild(tip);
    body.appendChild(tools);

    result.appendChild(body);
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.sc-root') : null;
    if (existing && existing.__xzSC) {
      var old = existing.__xzSC;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        old.lastData = null;
        old.resolving = '';
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.result.appendChild(el('div', 'sc-empty', '已切换到案件 ' + cid + '，请重新点击「检测冲突」。'));
        old.status.className = 'sc-status';
        old.status.textContent = '';
      }
      return existing;
    }

    var root = el('div', 'sc-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, resolving: '', disposed: false,
      lastData: null, lastPayload: null, lastResolveMsg: '',
      sourceSel: null, statusSel: null, detectBtn: null, status: null, result: null
    };

    var head = el('div', 'sc-head');
    head.appendChild(el('b', 'sc-title', '跨端同步冲突中心（真实同步表 · 人工解决 · 落审计）'));
    head.appendChild(el('span', 'sc-sub', '只读检测真实同步表冲突；解决写库并写入 audit_events 哈希链审计'));
    var btnClear = el('button', 'sc-btn', '清空');
    btnClear.type = 'button';
    head.appendChild(btnClear);
    root.appendChild(head);

    var row = el('div', 'sc-row');
    var sourceSel = el('select', 'sc-select');
    sourceSel.setAttribute('data-role', 'source');
    var srcOpts = [
      { v: 'all', t: '全部来源' },
      { v: 'mobile_captures', t: '移动采集 mobile_captures' },
      { v: 'wenjian_steps', t: '闻简步骤 wenjian_steps' },
      { v: 'kg_conflicts', t: '知识图谱冲突 kg_conflicts' },
      { v: 'memory_conflicts', t: '记忆冲突 memory_conflicts' },
      { v: 'digest', t: '摘要游标 digest' }
    ];
    for (var i = 0; i < srcOpts.length; i++) {
      var op = document.createElement('option');
      op.value = srcOpts[i].v;
      op.textContent = srcOpts[i].t;
      sourceSel.appendChild(op);
    }
    var statusSel = el('select', 'sc-select');
    statusSel.setAttribute('data-role', 'status');
    var stOpts = [
      { v: 'all', t: '全部状态' },
      { v: 'open', t: '仅未解决' },
      { v: 'resolved', t: '仅已解决' }
    ];
    for (var j = 0; j < stOpts.length; j++) {
      var op2 = document.createElement('option');
      op2.value = stOpts[j].v;
      op2.textContent = stOpts[j].t;
      statusSel.appendChild(op2);
    }
    var detectBtn = el('button', 'sc-btn primary', '检测冲突');
    detectBtn.type = 'button';
    row.appendChild(sourceSel);
    row.appendChild(statusSel);
    row.appendChild(detectBtn);
    root.appendChild(row);

    var status = el('div', 'sc-status');
    root.appendChild(status);

    var result = el('div', 'sc-result');
    result.appendChild(el('div', 'sc-empty', '点击「检测冲突」：后端只读扫描真实同步表（memory_conflicts / kg_conflicts / mobile_captures / wenjian_steps / case_wenjian_digest_state），列出跨端冲突供人工解决。'));
    root.appendChild(result);
    root.appendChild(el('div', 'sc-hint', '本面板只展示真实检出的冲突；解决必须人工二次确认，写入 sync_conflict_resolutions 并写入审计哈希链；不自动裁决，不作单一结论。'));

    st.sourceSel = sourceSel;
    st.statusSel = statusSel;
    st.detectBtn = detectBtn;
    st.status = status;
    st.result = result;

    function setBusy(b) {
      st.busy = b;
      detectBtn.disabled = !!b;
      sourceSel.disabled = !!b;
      statusSel.disabled = !!b;
    }

    function doDetect(prefixMsg) {
      if (st.busy || st.resolving) return;
      if (!st.caseId) {
        st.status.className = 'sc-status err';
        st.status.textContent = '尚未绑定案件：请先 attachCaseDetail(box, caseId)。';
        return;
      }
      var payload = buildPayload({
        caseId: st.caseId,
        source: sourceSel.value,
        status: statusSel.value,
        limit: 50
      });
      st.lastPayload = payload;
      setBusy(true);
      clear(result);
      var loading = el('div', 'sc-loading', '正在只读检测跨端同步冲突…');
      result.appendChild(loading);
      st.status.className = 'sc-status';
      st.status.textContent = '检测中…（只读扫描真实同步表）';
      run(payload).then(function (d) {
        if (st.disposed) return;
        setBusy(false);
        if (d && d.ok) {
          st.lastData = d;
          renderResult(result, d, st, payload);
          var okLine = '检测完成：共 ' + d.total + ' 条（未解决 ' + d.counts.open + '，已解决 ' + d.counts.resolved +
            '；高 ' + d.counts.by_severity.high + ' / 中 ' + d.counts.by_severity.medium + ' / 低 ' + d.counts.by_severity.low + '）。';
          if (d.truncated) okLine += '结果已截断（返回 ' + d.returned + ' 条）。';
          st.status.className = 'sc-status ok';
          st.status.textContent = (prefixMsg ? prefixMsg + '；' : '') + okLine;
        } else {
          st.lastData = null;
          clear(result);
          var msg = (d && d.message) ? d.message : '同步冲突检测失败';
          result.appendChild(el('div', 'sc-err', msg + (d && d.code ? '（' + d.code + '）' : '')));
          st.status.className = 'sc-status err';
          st.status.textContent = '检测失败：' + msg + (d && d.code ? '（' + d.code + '）' : '');
        }
      });
    }

    detectBtn.onclick = function () { doDetect(''); };
    btnClear.onclick = function () {
      if (st.busy || st.resolving) return;
      st.lastData = null;
      st.lastPayload = null;
      clear(result);
      result.appendChild(el('div', 'sc-empty', '已清空，请重新点击「检测冲突」。'));
      status.className = 'sc-status';
      status.textContent = '';
    };

    root.__xzSC = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    run: run,
    resolve: resolve,
    state: function () { return { stylesInjected: injected }; },
    _core: {
      buildPayload: buildPayload,
      normalizeResult: normalizeResult,
      normalizeConflict: normalizeConflict,
      normalizeCounts: normalizeCounts,
      normalizeResolveResult: normalizeResolveResult,
      buildResolvePayload: buildResolvePayload,
      buildMarkdown: buildMarkdown,
      safeFileName: safeFileName,
      validResolution: validResolution,
      resolutionLabel: resolutionLabel,
      sourceLabel: sourceLabel,
      kindLabel: kindLabel,
      severityLabel: severityLabel,
      statusLabel: statusLabel,
      REVIEW_LINE: REVIEW_LINE
    }
  };
  G.XzSyncConflict = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
