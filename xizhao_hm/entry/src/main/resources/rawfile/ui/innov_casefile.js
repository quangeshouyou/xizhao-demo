/* innov_casefile.js - 犀照「卷宗一键组卷 / 归档体检」前端面板
 * 挂载：案件详情 → window.XzCaseFile.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/casefile/build'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /casefile/build -> XzCaseFile（只读计算）
 *      请求 { case_id, options:{ use_ai, include_pages } }；响应见 c_app/xz_casefile.h
 * 展示：卷宗封面信息、统计徽章（材料数/总页数估算/缺项数）、各卷折叠列表（序号/材料名/类型/日期/
 *       页数估算/来源/缺失标记/真实 ref）、缺项体检卡片（优先级/建议/refs）、检查清单、引用列表、
 *       summary、AI 状态（是否增强 / 错误如实）、warnings、Markdown 预览与纯文本；
 *       提供「生成 / 清空 / 复制 Markdown / 复制 JSON / 导出 .md」及「包含 AI 建议」复选框。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：buildPayload / normalizeResult / normalizeVolumes / normalizeMissing /
 *         normalizeChecklist / normalizeCitations / buildMarkdown / safeFileName 挂载在 _core。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzCaseFile && G.XzCaseFile.attachCaseDetail) return;

  var STYLE_ID = 'xzCaseFileStyle';
  var injected = false;
  var MAX_ITEMS = 200;
  var MAX_MISSING = 60;
  var MAX_CHECKS = 40;
  var MAX_CITS = 120;
  var MAX_WARN = 20;
  var REVIEW_LINE = '页数为估算值，仅供整卷参考；组卷目录与缺项体检须办案人员人工复核后归档';

  var PRIO_LABEL = { high: '高', medium: '中', low: '低' };
  var PRIO_CLS = { high: 'err', medium: 'warn', low: 'muted' };
  var SRC_LABEL = { real: '真实', placeholder: '占位' };

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function num(v, def) { var n = typeof v === 'number' ? v : parseFloat(v); return isFinite(n) ? n : (def || 0); }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }

  function prioLabel(p) { return PRIO_LABEL[str(p)] || '中'; }
  function prioCls(p) { return PRIO_CLS[str(p)] || 'warn'; }

  function normalizeRefs(raw, maxRefs) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    var seen = {};
    for (var i = 0; i < arr.length; i++) {
      var r = typeof arr[i] === 'string' ? trim(arr[i]) : '';
      if (!r || seen[r]) continue;
      seen[r] = true;
      out.push(r);
      if (maxRefs && out.length >= maxRefs) break;
    }
    return out;
  }

  function normalizeVolumes(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var v = arr[i];
      if (!v || typeof v !== 'object') continue;
      var items = [];
      var rawItems = isArr(v.items) ? v.items : [];
      for (var j = 0; j < rawItems.length; j++) {
        var it = rawItems[j];
        if (!it || typeof it !== 'object') continue;
        var title = trim(it.title);
        if (!title) continue;
        var src = trim(it.source) === 'real' ? 'real' : 'placeholder';
        items.push({
          order: num(it.order, j + 1),
          title: title,
          doc_type: trim(it.doc_type),
          ref: trim(it.ref),
          date: trim(it.date),
          pages_estimate: num(it.pages_estimate, 0),
          missing: it.missing === true,
          source: src
        });
        if (items.length >= MAX_ITEMS) break;
      }
      out.push({
        volume_no: num(v.volume_no, out.length + 1),
        name: trim(v.name) || ('第 ' + (out.length + 1) + ' 卷'),
        items: items,
        pages_total: num(v.pages_total, 0)
      });
    }
    return out;
  }

  function normalizeMissing(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var m = arr[i];
      if (!m || typeof m !== 'object') continue;
      var item = trim(m.item);
      if (!item) continue;
      var pr = trim(m.priority).toLowerCase();
      if (pr !== 'high' && pr !== 'medium' && pr !== 'low') pr = 'medium';
      out.push({
        item: item,
        category: trim(m.category) || '通用',
        reason: trim(m.reason),
        priority: pr,
        suggestion: trim(m.suggestion),
        refs: normalizeRefs(m.refs, 4)
      });
      if (out.length >= MAX_MISSING) break;
    }
    return out;
  }

  function normalizeChecklist(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var c = arr[i];
      if (!c || typeof c !== 'object') continue;
      var item = trim(c.item);
      if (!item) continue;
      var ok = c.ok === true ? true : (c.ok === false ? false : 'unknown');
      out.push({ item: item, ok: ok, detail: trim(c.detail) });
      if (out.length >= MAX_CHECKS) break;
    }
    return out;
  }

  function normalizeCitations(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    var seen = {};
    for (var i = 0; i < arr.length; i++) {
      var c = arr[i];
      if (!c || typeof c !== 'object') continue;
      var ref = trim(c.ref_id);
      if (!ref || seen[ref]) continue;
      seen[ref] = true;
      out.push({
        ref_id: ref,
        type: trim(c.type) || 'item',
        title: trim(c.title) || ref,
        snippet: str(c.snippet)
      });
      if (out.length >= MAX_CITS) break;
    }
    return out;
  }

  /* 构造请求体：{case_id, options:{use_ai, include_pages}} */
  function buildPayload(opts) {
    opts = opts || {};
    var cid = trim(opts.caseId != null ? opts.caseId : opts.case_id);
    return {
      case_id: cid,
      options: {
        use_ai: opts.useAi !== false && opts.use_ai !== false,
        include_pages: opts.includePages !== false && opts.include_pages !== false
      }
    };
  }

  /* 规范化后端响应（缺省字段补安全默认值，不做任何伪造） */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'case_file', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'case_file'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '卷宗组卷失败')
      };
    }
    var warnings = [];
    var rawWarn = isArr(d.warnings) ? d.warnings : [];
    for (var i = 0; i < rawWarn.length && warnings.length < MAX_WARN; i++) {
      var w = trim(rawWarn[i]);
      if (w) warnings.push(w);
    }
    return {
      ok: true,
      tool: str(d.tool || 'case_file'),
      case_id: str(d.case_id),
      case_no: str(d.case_no),
      case_title: str(d.case_title),
      volumes: normalizeVolumes(d.volumes),
      total_pages_estimate: num(d.total_pages_estimate, 0),
      material_count: num(d.material_count, 0),
      missing: normalizeMissing(d.missing),
      checklist: normalizeChecklist(d.checklist),
      citations: normalizeCitations(d.citations),
      summary: str(d.summary),
      markdown: str(d.markdown),
      ai_enhanced: d.ai_enhanced === true,
      ai_error: str(d.ai_error),
      warnings: warnings,
      candidate_count: num(d.candidate_count, 0),
      requires_human_review: d.requires_human_review !== false
    };
  }

  /* 由结构化字段拼 Markdown（后端已给 markdown 时仅作导出兜底） */
  function buildMarkdown(data) {
    data = data || {};
    var lines = [];
    var i, j, v, it, m, c, k;
    lines.push('# 卷宗（自动组卷参考）');
    lines.push('');
    lines.push('## 卷宗封面');
    lines.push('');
    lines.push('- 案件名称：' + (trim(data.case_title) || '（未命名）'));
    lines.push('- 案号：' + (trim(data.case_no) || '（未填写）'));
    lines.push('- 案件标识：' + (trim(data.case_id) || '（未填写）'));
    lines.push('');
    lines.push('## 卷内目录');
    lines.push('');
    var vols = normalizeVolumes(data.volumes);
    for (v = 0; v < vols.length; v++) {
      lines.push('### ' + vols[v].name + '（页数估算合计 ' + vols[v].pages_total + ' 页）');
      lines.push('');
      lines.push('| 序号 | 材料名称 | 类型 | 日期 | 页数估算 | 来源 | 参考 |');
      lines.push('| --- | --- | --- | --- | --- | --- | --- |');
      for (i = 0; i < vols[v].items.length; i++) {
        it = vols[v].items[i];
        var src = it.source === 'real' ? '真实' : (it.missing ? '缺失占位' : '自动生成');
        lines.push('| ' + it.order + ' | ' + it.title + ' | ' + it.doc_type + ' | ' + it.date + ' | ' +
          it.pages_estimate + ' | ' + src + ' | ' + it.ref + ' |');
      }
      lines.push('');
    }
    lines.push('## 归档体检（缺项）');
    lines.push('');
    var ms = normalizeMissing(data.missing);
    if (!ms.length) lines.push('- （未发现缺项）');
    for (i = 0; i < ms.length; i++) {
      m = ms[i];
      var rt = '';
      for (k = 0; k < m.refs.length; k++) rt += (k ? ', ' : ' ') + m.refs[k];
      lines.push('- [' + prioLabel(m.priority) + '] ' + m.item + '（' + m.category + '）：' + m.reason + '；建议：' + m.suggestion + (rt ? ' 参考：' + rt : ''));
    }
    lines.push('');
    lines.push('## 检查清单');
    lines.push('');
    lines.push('| 项目 | 状态 | 说明 |');
    lines.push('| --- | --- | --- |');
    var ck = normalizeChecklist(data.checklist);
    for (i = 0; i < ck.length; i++) {
      c = ck[i];
      lines.push('| ' + c.item + ' | ' + (c.ok === true ? '通过' : (c.ok === false ? '缺失' : '待核实')) + ' | ' + c.detail + ' |');
    }
    lines.push('');
    lines.push('## 说明');
    lines.push('');
    lines.push('- ' + REVIEW_LINE + '。');
    lines.push('- 缺失材料以占位条目（缺失占位）表示，未虚构任何文书内容、编号或日期。');
    if (data.ai_enhanced) lines.push('- AI 补充建议已合并，仍须人工核实。');
    else if (trim(data.ai_error)) lines.push('- AI 补充未启用或失败：' + trim(data.ai_error));
    lines.push('');
    lines.push('> 本卷宗为系统辅助整理，须办案人员人工复核后归档。');
    lines.push('');
    return lines.join('\n');
  }

  function safeFileName(caseId) {
    var s = String(caseId || 'case').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'case';
    if (s.length > 40) s = s.slice(0, 40);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '卷宗_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) +
      '_' + pad(d.getHours()) + pad(d.getMinutes()) + '.md';
  }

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
      '.cf-root{margin:6px 0 4px;border:1px solid rgba(99,102,241,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,248,255,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.cf-root *{box-sizing:border-box}',
      '.cf-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.cf-title{font-size:14px;font-weight:700}',
      '.cf-sub{font-size:10.5px;color:#7a879f}',
      '.cf-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.cf-check{display:inline-flex;align-items:center;gap:4px;font-size:11.5px;color:#33405a;cursor:pointer;user-select:none}',
      '.cf-check input{margin:0;width:14px;height:14px;accent-color:#4f46e5}',
      '.cf-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.cf-btn:hover{border-color:rgba(99,102,241,.6);color:#4338ca;background:rgba(99,102,241,.06)}',
      '.cf-btn:disabled{opacity:.5;cursor:not-allowed}',
      '.cf-btn.primary{background:linear-gradient(120deg,#4f46e5,#6366f1);border-color:transparent;color:#fff;font-weight:700}',
      '.cf-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap;word-break:break-word}',
      '.cf-status.err{color:#a32857}.cf-status.ok{color:#1e7d4f}.cf-status.warn{color:#8a6415}',
      '.cf-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.cf-hint{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px;word-break:break-word}',
      '.cf-loading{font-size:11px;color:#4338ca}',
      '.cf-err{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
      '.cf-body{display:flex;flex-direction:column;gap:8px}',
      '.cf-cover{border:1px solid rgba(23,38,74,.1);border-radius:10px;background:#fff;padding:8px 10px;display:flex;flex-direction:column;gap:4px}',
      '.cf-cover-title{font-size:15px;font-weight:800;word-break:break-word}',
      '.cf-cover-grid{display:flex;flex-wrap:wrap;gap:4px 14px;font-size:11.5px;color:#33405a}',
      '.cf-kv{display:inline-flex;gap:4px;word-break:break-word}',
      '.cf-kv b{color:#1b2436;font-weight:700}',
      '.cf-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.cf-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.cf-badge.info{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.cf-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.cf-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.cf-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.cf-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.cf-summary{font-size:11.5px;color:#3730a3;background:rgba(99,102,241,.07);border:1px solid rgba(99,102,241,.22);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.cf-ai{font-size:11px;border-radius:8px;padding:4px 8px;border:1px solid rgba(23,38,74,.12);background:#f8fafc;color:#44506a;word-break:break-word}',
      '.cf-ai.on{color:#1e7d4f;background:rgba(74,222,128,.1);border-color:rgba(74,222,128,.4)}',
      '.cf-ai.off{color:#8a6415;background:rgba(255,196,102,.14);border-color:rgba(255,196,102,.4)}',
      '.cf-sec-h{font-size:11px;font-weight:700;color:#44506a;margin-top:2px}',
      '.cf-vol{border:1px solid rgba(23,38,74,.1);border-radius:9px;background:#fff;overflow:hidden}',
      '.cf-vol-head{display:flex;align-items:center;gap:6px;flex-wrap:wrap;padding:6px 9px;background:rgba(99,102,241,.06);cursor:pointer;user-select:none;font-size:12px;font-weight:700}',
      '.cf-vol-head .cf-arrow{font-size:10px;color:#6366f1;width:10px;display:inline-block}',
      '.cf-vol-meta{font-size:10px;color:#6b7890;font-weight:500}',
      '.cf-vol-body{padding:4px 6px 6px;display:flex;flex-direction:column;gap:3px}',
      '.cf-vol-body.hidden{display:none}',
      '.cf-item{display:grid;grid-template-columns:26px 1fr auto;gap:4px 8px;align-items:start;padding:4px 5px;border-bottom:1px dashed rgba(23,38,74,.07);font-size:11.5px}',
      '.cf-item:last-child{border-bottom:none}',
      '.cf-item.missing{background:rgba(255,93,162,.04)}',
      '.cf-item-no{color:#8b96ab;font-size:10.5px;text-align:right}',
      '.cf-item-main{display:flex;flex-direction:column;gap:2px;min-width:0}',
      '.cf-item-title{font-weight:700;word-break:break-word}',
      '.cf-item.missing .cf-item-title{color:#a32857}',
      '.cf-item-sub{display:flex;flex-wrap:wrap;gap:3px 8px;font-size:10px;color:#6b7890}',
      '.cf-item-right{display:flex;flex-wrap:wrap;gap:4px;justify-content:flex-end;align-items:center}',
      '.cf-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.cf-miss{border:1px solid rgba(23,38,74,.08);border-left:3px solid #f59e0b;border-radius:8px;background:#fffdf7;padding:6px 8px;display:flex;flex-direction:column;gap:3px}',
      '.cf-miss.high{border-left-color:#ef4444;background:#fffafa}',
      '.cf-miss.low{border-left-color:#94a3b8;background:#fbfcfe}',
      '.cf-miss-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.cf-miss-item{font-size:12px;font-weight:700;word-break:break-word}',
      '.cf-miss-cat{font-size:9.5px;font-weight:700;padding:1px 6px;border-radius:6px;background:rgba(23,38,74,.06);color:#44506a}',
      '.cf-miss-reason{font-size:11px;color:#33405a;word-break:break-word}',
      '.cf-miss-sug{font-size:11px;color:#1e7d4f;word-break:break-word}',
      '.cf-table{width:100%;border-collapse:collapse;font-size:11px}',
      '.cf-table th,.cf-table td{border-bottom:1px solid rgba(23,38,74,.07);padding:4px 5px;text-align:left;vertical-align:top;word-break:break-word}',
      '.cf-table th{font-size:10px;color:#6b7890;font-weight:700;background:rgba(23,38,74,.03)}',
      '.cf-check-wrap{border:1px solid rgba(23,38,74,.1);border-radius:9px;background:#fff;overflow:auto}',
      '.cf-cit{border:1px solid rgba(23,38,74,.08);border-left:3px solid #6366f1;border-radius:8px;background:#fbfbff;padding:5px 8px;display:flex;flex-direction:column;gap:2px}',
      '.cf-cit-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.cf-cit-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.cf-cit-snip{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.cf-warns{margin:0;padding-left:18px;font-size:10.5px;color:#8a6415;display:flex;flex-direction:column;gap:2px}',
      '.cf-md{border:1px solid rgba(23,38,74,.1);border-radius:9px;background:#fff;padding:6px 8px}',
      '.cf-md summary{font-size:11px;font-weight:700;color:#44506a;cursor:pointer}',
      '.cf-md pre{margin:6px 0 0;font-size:10.5px;color:#33405a;white-space:pre-wrap;word-break:break-word;font-family:Consolas,Menlo,monospace;max-height:320px;overflow:auto}',
      '.cf-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.cf-tip{font-size:10.5px;color:#4a5670}',
      '@media(max-width:760px){.cf-root{padding:10px}.cf-item{grid-template-columns:22px 1fr}.cf-item-right{grid-column:2;justify-content:flex-start}}'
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

  /* 调用后端组卷接口：POST /casefile/build；返回 Promise<规范化结果对象>（不 reject，错误转 ok:false） */
  function run(payload) {
    return new Promise(function (resolve) {
      var body;
      if (typeof payload === 'string') {
        try { body = JSON.parse(payload); }
        catch (e0) {
          resolve({ ok: false, tool: 'case_file', code: 'BAD_REQUEST', message: '请求体不是合法 JSON 对象' });
          return;
        }
      } else {
        body = payload;
      }
      if (!body || typeof body !== 'object' || !trim(body.case_id)) {
        resolve({ ok: false, tool: 'case_file', code: 'BAD_REQUEST', message: '缺少 case_id：请先 attachCaseDetail(box, caseId) 或传入包含 case_id 的 payload' });
        return;
      }
      var url = String(apiBase()).replace(/\/+$/, '') + '/casefile/build';
      var raw;
      try { raw = JSON.stringify(body); }
      catch (e1) {
        resolve({ ok: false, tool: 'case_file', code: 'BAD_REQUEST', message: '请求序列化失败：' + (e1 && e1.message ? e1.message : String(e1)) });
        return;
      }
      var p;
      try {
        p = fetch(url, {
          method: 'POST',
          headers: { 'Content-Type': 'application/json' },
          body: raw
        });
      } catch (e2) {
        resolve({ ok: false, tool: 'case_file', code: 'NETWORK_ERROR', message: '请求失败：' + (e2 && e2.message ? e2.message : String(e2)) });
        return;
      }
      p.then(function (r) {
        return r.text().then(function (t) {
          var d = null;
          try { d = JSON.parse(t); } catch (e3) { d = null; }
          if (!d) {
            resolve({ ok: false, tool: 'case_file', code: 'BAD_RESPONSE', message: '后端返回非 JSON 内容（HTTP ' + r.status + '）' });
            return;
          }
          resolve(normalizeResult(d));
        });
      }, function (e4) {
        resolve({ ok: false, tool: 'case_file', code: 'NETWORK_ERROR', message: '网络请求失败：' + (e4 && e4.message ? e4.message : String(e4)) });
      });
    });
  }

  function badge(cls, text) { return el('span', 'cf-badge ' + cls, text); }

  function itemSourceBadge(it) {
    if (it.source === 'real') return badge('ok', '真实');
    if (it.missing) return badge('err', '缺失');
    return badge('muted', '自动生成');
  }

  function renderVolume(vol) {
    var wrap = el('div', 'cf-vol');
    var head = el('div', 'cf-vol-head');
    var arrow = el('span', 'cf-arrow', '▾');
    head.appendChild(arrow);
    head.appendChild(el('span', '', vol.name));
    head.appendChild(el('span', 'cf-vol-meta', '材料 ' + vol.items.length + ' 项 · 页数估算 ' + vol.pages_total + ' 页'));
    var body = el('div', 'cf-vol-body');
    head.onclick = function () {
      if (body.className.indexOf('hidden') >= 0) {
        body.className = 'cf-vol-body';
        arrow.textContent = '▾';
      } else {
        body.className = 'cf-vol-body hidden';
        arrow.textContent = '▸';
      }
    };
    if (!vol.items.length) {
      body.appendChild(el('div', 'cf-empty', '本卷暂无条目。'));
    }
    for (var i = 0; i < vol.items.length; i++) {
      var it = vol.items[i];
      var row = el('div', 'cf-item' + (it.missing ? ' missing' : ''));
      row.appendChild(el('div', 'cf-item-no', String(it.order)));
      var main = el('div', 'cf-item-main');
      main.appendChild(el('div', 'cf-item-title', it.title));
      var sub = el('div', 'cf-item-sub');
      sub.appendChild(el('span', '', '类型：' + (it.doc_type || '—')));
      sub.appendChild(el('span', '', '日期：' + (it.date || '—')));
      sub.appendChild(el('span', '', '页数估算：' + it.pages_estimate + ' 页'));
      if (it.ref) {
        var rf = el('span', 'cf-ref', it.ref);
        sub.appendChild(rf);
      }
      main.appendChild(sub);
      row.appendChild(main);
      var right = el('div', 'cf-item-right');
      right.appendChild(itemSourceBadge(it));
      row.appendChild(right);
      body.appendChild(row);
    }
    wrap.appendChild(head);
    wrap.appendChild(body);
    return wrap;
  }

  function renderMissingCard(m) {
    var card = el('div', 'cf-miss ' + m.priority);
    var top = el('div', 'cf-miss-top');
    top.appendChild(badge(prioCls(m.priority), '优先级：' + prioLabel(m.priority)));
    top.appendChild(el('span', 'cf-miss-item', m.item));
    top.appendChild(el('span', 'cf-miss-cat', m.category));
    card.appendChild(top);
    if (m.reason) card.appendChild(el('div', 'cf-miss-reason', '原因：' + m.reason));
    if (m.suggestion) card.appendChild(el('div', 'cf-miss-sug', '建议：' + m.suggestion));
    if (m.refs.length) {
      var refs = el('div', 'cf-item-sub');
      for (var i = 0; i < m.refs.length; i++) refs.appendChild(el('span', 'cf-ref', m.refs[i]));
      card.appendChild(refs);
    }
    return card;
  }

  function renderChecklist(checks) {
    var wrap = el('div', 'cf-check-wrap');
    var tb = el('table', 'cf-table');
    var thead = el('thead');
    var hr = el('tr');
    hr.appendChild(el('th', '', '检查项目'));
    hr.appendChild(el('th', '', '状态'));
    hr.appendChild(el('th', '', '说明'));
    thead.appendChild(hr);
    tb.appendChild(thead);
    var tbody = el('tbody');
    for (var i = 0; i < checks.length; i++) {
      var c = checks[i];
      var tr = el('tr');
      tr.appendChild(el('td', '', c.item));
      var td = el('td');
      if (c.ok === true) td.appendChild(badge('ok', '通过'));
      else if (c.ok === false) td.appendChild(badge('err', '缺失'));
      else td.appendChild(badge('muted', '待核实'));
      tr.appendChild(td);
      tr.appendChild(el('td', '', c.detail || ''));
      tbody.appendChild(tr);
    }
    tb.appendChild(tbody);
    wrap.appendChild(tb);
    return wrap;
  }

  function renderCitations(cits) {
    var wrap = el('div', 'cf-sec');
    for (var i = 0; i < cits.length; i++) {
      var c = cits[i];
      var card = el('div', 'cf-cit');
      var top = el('div', 'cf-cit-top');
      top.appendChild(badge('info', c.type));
      top.appendChild(el('span', 'cf-cit-title', c.title));
      top.appendChild(el('span', 'cf-ref', c.ref_id));
      card.appendChild(top);
      if (c.snippet) card.appendChild(el('div', 'cf-cit-snip', c.snippet));
      wrap.appendChild(card);
    }
    return wrap;
  }

  function renderResult(container, d) {
    clear(container);
    var body = el('div', 'cf-body');

    /* 卷宗封面信息 */
    var cover = el('div', 'cf-cover');
    cover.appendChild(el('div', 'cf-cover-title', d.case_title || d.case_no || d.case_id || '未命名案件'));
    var grid = el('div', 'cf-cover-grid');
    function kv(label, val) {
      if (!val) return;
      var s = el('span', 'cf-kv');
      s.appendChild(el('b', '', label + '：'));
      s.appendChild(el('span', '', val));
      grid.appendChild(s);
    }
    kv('案号', d.case_no);
    kv('案件标识', d.case_id);
    kv('材料条目', d.material_count + ' 项');
    kv('总页数估算', d.total_pages_estimate + ' 页');
    cover.appendChild(grid);
    body.appendChild(cover);

    /* summary */
    if (d.summary) body.appendChild(el('div', 'cf-summary', d.summary));

    /* 统计徽章 */
    var nHigh = 0, nMed = 0, nLow = 0;
    for (var i = 0; i < d.missing.length; i++) {
      if (d.missing[i].priority === 'high') nHigh++;
      else if (d.missing[i].priority === 'low') nLow++;
      else nMed++;
    }
    var badges = el('div', 'cf-badges');
    badges.appendChild(badge('info', '材料 ' + d.material_count + ' 项'));
    badges.appendChild(badge('info', '总页数估算 ' + d.total_pages_estimate + ' 页'));
    badges.appendChild(badge(d.missing.length ? 'warn' : 'ok', '缺项 ' + d.missing.length + ' 项（高 ' + nHigh + ' / 中 ' + nMed + ' / 低 ' + nLow + '）'));
    badges.appendChild(badge(d.ai_enhanced ? 'ok' : 'muted', d.ai_enhanced ? 'AI 已增强' : 'AI 未增强'));
    body.appendChild(badges);

    /* AI 状态如实显示 */
    var aiLine = el('div', 'cf-ai ' + (d.ai_enhanced ? 'on' : 'off'));
    if (d.ai_enhanced) aiLine.textContent = 'AI 补充建议已合并到缺项体检与 Markdown（须人工核实）；候选材料 ' + d.candidate_count + ' 条。';
    else if (d.ai_error) aiLine.textContent = 'AI 补充未启用或失败（确定性组卷与体检结果照常返回）：' + d.ai_error;
    else aiLine.textContent = '未启用 AI 补充（确定性组卷与体检）。';
    body.appendChild(aiLine);

    /* 各卷目录 */
    body.appendChild(el('div', 'cf-sec-h', '卷内目录（' + d.volumes.length + ' 卷）'));
    if (!d.volumes.length) body.appendChild(el('div', 'cf-empty', '未生成任何卷宗目录。'));
    for (var v = 0; v < d.volumes.length; v++) body.appendChild(renderVolume(d.volumes[v]));

    /* 缺项体检 */
    body.appendChild(el('div', 'cf-sec-h', '归档体检（缺项 ' + d.missing.length + ' 项）'));
    if (!d.missing.length) body.appendChild(el('div', 'cf-empty', '未发现缺项。'));
    for (var m = 0; m < d.missing.length; m++) body.appendChild(renderMissingCard(d.missing[m]));

    /* 检查清单 */
    body.appendChild(el('div', 'cf-sec-h', '检查清单（' + d.checklist.length + ' 项）'));
    if (!d.checklist.length) body.appendChild(el('div', 'cf-empty', '暂无检查清单。'));
    else body.appendChild(renderChecklist(d.checklist));

    /* 引用 */
    body.appendChild(el('div', 'cf-sec-h', '引用（' + d.citations.length + ' 条）'));
    if (!d.citations.length) body.appendChild(el('div', 'cf-empty', '暂无引用（未启用 AI 补充时仅确定性缺项引用案件标识）。'));
    else body.appendChild(renderCitations(d.citations));

    /* warnings */
    if (d.warnings.length) {
      body.appendChild(el('div', 'cf-sec-h', '注意事项'));
      var ul = el('ul', 'cf-warns');
      for (var w = 0; w < d.warnings.length; w++) ul.appendChild(el('li', '', d.warnings[w]));
      body.appendChild(ul);
    }

    /* Markdown 预览 */
    var mdText = d.markdown || buildMarkdown(d);
    var det = document.createElement('details');
    det.className = 'cf-md';
    det.appendChild(el('summary', '', 'Markdown 预览（可复制/导出 .md）'));
    var pre = document.createElement('pre');
    pre.textContent = mdText;
    det.appendChild(pre);
    body.appendChild(det);

    container.appendChild(body);
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.cf-root') : null;
    if (existing && existing.__xzCF) {
      var old = existing.__xzCF;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        old.lastData = null;
        clear(old.result);
        old.result.appendChild(el('div', 'cf-empty', '已切换到案件 ' + cid + '，请重新生成卷宗。'));
        old.status.className = 'cf-status';
        old.status.textContent = '';
        old.setToolsEnabled(false);
      }
      return existing;
    }

    var root = el('div', 'cf-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, disposed: false, lastData: null,
      useAiInput: null, genBtn: null, status: null, result: null,
      btnClear: null, btnCopyMd: null, btnCopyJson: null, btnExport: null
    };

    var head = el('div', 'cf-head');
    head.appendChild(el('b', 'cf-title', '卷宗一键组卷 · 归档体检'));
    head.appendChild(el('span', 'cf-sub', '只读汇总本案真实材料 → 确定性三卷目录 + 缺项体检 + 可导出 Markdown；可选 AI 补充'));
    root.appendChild(head);

    var row = el('div', 'cf-row');
    var chk = document.createElement('label');
    chk.className = 'cf-check';
    var useAiInput = document.createElement('input');
    useAiInput.type = 'checkbox';
    useAiInput.checked = true;
    chk.appendChild(useAiInput);
    chk.appendChild(el('span', '', '包含 AI 建议（失败如实显示，不影响确定性结果）'));
    var genBtn = el('button', 'cf-btn primary', '生成卷宗');
    genBtn.type = 'button';
    row.appendChild(chk);
    row.appendChild(genBtn);
    root.appendChild(row);

    var tools = el('div', 'cf-tools');
    var btnClear = el('button', 'cf-btn', '清空');
    var btnCopyMd = el('button', 'cf-btn', '复制 Markdown');
    var btnCopyJson = el('button', 'cf-btn', '复制 JSON');
    var btnExport = el('button', 'cf-btn', '导出 .md');
    btnClear.type = 'button';
    btnCopyMd.type = 'button';
    btnCopyJson.type = 'button';
    btnExport.type = 'button';
    tools.appendChild(btnClear);
    tools.appendChild(btnCopyMd);
    tools.appendChild(btnCopyJson);
    tools.appendChild(btnExport);
    tools.appendChild(el('span', 'cf-tip', '本面板不写库/不写服务器文件；导出由浏览器下载 .md'));
    root.appendChild(tools);

    var status = el('div', 'cf-status');
    root.appendChild(status);

    var hint = el('div', 'cf-hint', '页数为估算值（文书按内容长度、证据/证物/强制措施按固定值推算），仅供整卷参考；组卷目录与缺项体检为通用归档规范辅助，须办案人员人工复核后归档。');
    root.appendChild(hint);

    var result = el('div', 'cf-result');
    result.appendChild(el('div', 'cf-empty', '点击「生成卷宗」：后端只读读取本案真实案件信息、文书、证据、讯问报告、强制措施等，生成规范卷宗目录、缺项体检、检查清单与 Markdown。'));
    root.appendChild(result);

    st.useAiInput = useAiInput;
    st.genBtn = genBtn;
    st.status = status;
    st.result = result;
    st.btnClear = btnClear;
    st.btnCopyMd = btnCopyMd;
    st.btnCopyJson = btnCopyJson;
    st.btnExport = btnExport;

    function setToolsEnabled(b) {
      btnCopyMd.disabled = !b;
      btnCopyJson.disabled = !b;
      btnExport.disabled = !b;
    }
    setToolsEnabled(false);

    function setBusy(b) {
      st.busy = b;
      genBtn.disabled = !!b;
      useAiInput.disabled = !!b;
    }

    function doGenerate() {
      if (st.busy) return;
      if (!st.caseId) {
        status.className = 'cf-status err';
        status.textContent = '尚未绑定案件：请先 attachCaseDetail(box, caseId)。';
        return;
      }
      var useAi = useAiInput.checked;
      setBusy(true);
      clear(result);
      setToolsEnabled(false);
      status.className = 'cf-status';
      status.textContent = '组卷中…（只读汇总本案真实材料' + (useAi ? '，并请求 AI 补充建议' : '') + '，稍候）';
      result.appendChild(el('div', 'cf-loading', '正在只读读取案件数据并生成卷宗目录与归档体检…'));
      var payload = buildPayload({ caseId: st.caseId, useAi: useAi, includePages: true });
      run(payload).then(function (d) {
        if (st.disposed) return;
        setBusy(false);
        if (d && d.ok) {
          st.lastData = d;
          renderResult(result, d);
          setToolsEnabled(true);
          status.className = 'cf-status ok';
          status.textContent = '组卷完成：' + d.volumes.length + ' 卷 / ' + d.material_count + ' 项材料，总页数估算 ' +
            d.total_pages_estimate + ' 页，缺项 ' + d.missing.length + ' 项；' +
            (d.ai_enhanced ? 'AI 补充已合并' : (d.ai_error ? 'AI 未增强（见面板说明）' : '未启用 AI')) + '；须人工复核。';
        } else {
          st.lastData = null;
          clear(result);
          var msg = (d && d.message) ? d.message : '卷宗组卷失败';
          result.appendChild(el('div', 'cf-err', msg + (d && d.code ? '（' + d.code + '）' : '')));
          status.className = 'cf-status err';
          status.textContent = '组卷失败：' + msg;
        }
      });
    }

    genBtn.onclick = doGenerate;
    useAiInput.onchange = function () { /* 下次生成生效 */ };

    btnClear.onclick = function () {
      if (st.busy) return;
      st.lastData = null;
      clear(result);
      result.appendChild(el('div', 'cf-empty', '已清空，请重新生成卷宗。'));
      setToolsEnabled(false);
      status.className = 'cf-status';
      status.textContent = '';
    };

    btnCopyMd.onclick = function () {
      if (!st.lastData) return;
      var md = st.lastData.markdown || buildMarkdown(st.lastData);
      copyText(md, function (ok) {
        status.className = 'cf-status ' + (ok ? 'ok' : 'err');
        status.textContent = ok ? '已复制 Markdown 到剪贴板。' : '复制失败：请手动展开 Markdown 预览复制。';
      });
    };

    btnCopyJson.onclick = function () {
      if (!st.lastData) return;
      var json;
      try { json = JSON.stringify(st.lastData, null, 2); }
      catch (e) { json = ''; }
      if (!json) {
        status.className = 'cf-status err';
        status.textContent = 'JSON 序列化失败。';
        return;
      }
      copyText(json, function (ok) {
        status.className = 'cf-status ' + (ok ? 'ok' : 'err');
        status.textContent = ok ? '已复制 JSON 到剪贴板。' : '复制失败：请检查剪贴板权限。';
      });
    };

    btnExport.onclick = function () {
      if (!st.lastData) return;
      var md = st.lastData.markdown || buildMarkdown(st.lastData);
      var fname = safeFileName(st.lastData.case_id || st.lastData.case_no || st.caseId);
      var ok = exportMd(fname, md);
      status.className = 'cf-status ' + (ok ? 'ok' : 'err');
      status.textContent = ok ? ('已导出：' + fname) : '导出失败：浏览器可能阻止下载。';
    };

    root.__xzCF = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    run: run,
    state: function () { return { stylesInjected: injected }; },
    _core: {
      buildPayload: buildPayload,
      normalizeResult: normalizeResult,
      normalizeVolumes: normalizeVolumes,
      normalizeMissing: normalizeMissing,
      normalizeChecklist: normalizeChecklist,
      normalizeRefs: normalizeRefs,
      normalizeCitations: normalizeCitations,
      buildMarkdown: buildMarkdown,
      safeFileName: safeFileName,
      prioLabel: prioLabel,
      prioCls: prioCls,
      REVIEW_LINE: REVIEW_LINE
    }
  };
  G.XzCaseFile = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
