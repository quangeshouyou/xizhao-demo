/* innov_contradict.js - 犀照「口供/陈述矛盾矩阵」前端面板
 * 挂载：案件详情 → window.XzContradict.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/testimony/contradict'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /testimony/contradict -> XzContradict（只读计算）
 *      请求 { case_id, source_types?, limit?, options?, statements? }；响应见 c_app/xz_contradict.h
 * 展示：来源勾选（询问转写/讯问转写/文书/线索/事件）+ 手动输入陈述（JSON 数组或每行“说话人：内容”）、
 *       开始比对、清空、复制 JSON、复制 Markdown、导出 .md；结果按 矛盾/一致/单一来源或存疑 分区卡片
 *       展示主题、各来源说法对比、严重度徽章、说明、refs、原文摘录（quote）与引用列表；须人工复核提示。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：parseManualStatements / buildPayload / normalizeResult / normalizeFacts / normalizeCitations /
 *         buildMarkdown / safeFileName 挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzContradict && G.XzContradict.attachCaseDetail) return;

  var STYLE_ID = 'xzContradictStyle';
  var injected = false;
  var SRC_TYPES = [
    { key: 'transcript', label: '询问转写' },
    { key: 'interview', label: '讯问/会议转写' },
    { key: 'document', label: '文书/笔录' },
    { key: 'clue', label: '线索' },
    { key: 'event', label: '陈述性事件' }
  ];
  var TYPE_LABEL = {
    transcript: '询问转写', interview: '讯问转写', document: '文书',
    clue: '线索', event: '事件', statement: '手动陈述'
  };
  var TYPE_CLS = {
    transcript: 'info', interview: 'info', document: 'warn',
    clue: 'warn', event: 'muted', statement: 'ok'
  };
  var STATUS_LABEL = {
    contradiction: '矛盾', consistent: '一致', single_source: '单一来源', unclear: '存疑/模糊'
  };
  var STATUS_CLS = {
    contradiction: 'err', consistent: 'ok', single_source: 'muted', unclear: 'warn'
  };
  var SEV_LABEL = { high: '严重度 高', medium: '严重度 中', low: '严重度 低' };
  var MAX_FACTS = 40;
  var MAX_CITS = 100;
  var REVIEW_LINE = '本矩阵为 AI 辅助发现陈述表面差异，不判断真伪、不作定罪/量刑结论，须办案人员核对原始笔录';

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }
  function typeLabel(t) { var k = str(t); return TYPE_LABEL[k] || k || '来源'; }
  function typeCls(t) { var k = str(t); return TYPE_CLS[k] || 'muted'; }
  function statusLabel(s) { var k = str(s); return STATUS_LABEL[k] || k || '未判定'; }
  function statusCls(s) { var k = str(s); return STATUS_CLS[k] || 'muted'; }
  function severityLabel(s) { var k = str(s); return SEV_LABEL[k] || ('严重度 ' + (k || '-')); }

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

  function normalizeStatements(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length && out.length < 12; i++) {
      var it = arr[i];
      if (!it || typeof it !== 'object') continue;
      var sid = trim(it.source_id);
      var quote = trim(it.quote);
      if (!sid) continue;
      out.push({ source_id: sid, quote: quote, value: trim(it.value) || quote });
    }
    return out;
  }

  function normalizeFacts(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length && out.length < MAX_FACTS; i++) {
      var it = arr[i];
      if (!it || typeof it !== 'object') continue;
      var topic = trim(it.topic);
      var stmts = normalizeStatements(it.statements);
      if (!topic || !stmts.length) continue;
      var status = trim(it.status);
      if (['consistent', 'contradiction', 'single_source', 'unclear'].indexOf(status) < 0) status = 'unclear';
      var sev = trim(it.severity);
      if (['high', 'medium', 'low'].indexOf(sev) < 0) sev = status === 'contradiction' ? 'medium' : 'low';
      out.push({
        topic: topic,
        statements: stmts,
        status: status,
        severity: sev,
        explanation: trim(it.explanation),
        refs: normalizeRefs(it.refs, 8)
      });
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

  /* 手动输入解析：支持 JSON 数组/对象（{statements:[...]} 或单个 {text}）或每行“说话人：内容” */
  function parseManualStatements(raw) {
    var text = trim(raw);
    if (!text) return [];
    var out = [];
    var i, it, obj;
    if (text.charAt(0) === '[' || text.charAt(0) === '{') {
      var parsed = null;
      try { parsed = JSON.parse(text); } catch (e0) { parsed = null; }
      if (parsed) {
        var arr = null;
        if (isArr(parsed)) arr = parsed;
        else if (isArr(parsed.statements)) arr = parsed.statements;
        else if (typeof parsed === 'object' && parsed.text != null) arr = [parsed];
        if (arr) {
          for (i = 0; i < arr.length && out.length < 24; i++) {
            it = arr[i];
            if (typeof it === 'string') obj = { id: '', speaker: '', time: '', text: trim(it) };
            else if (it && typeof it === 'object') obj = {
              id: trim(it.id != null ? it.id : it.source_id),
              speaker: trim(it.speaker),
              time: trim(it.time != null ? it.time : it.ts),
              text: trim(it.text)
            };
            else obj = null;
            if (!obj || !obj.text) continue;
            out.push(obj);
          }
          if (out.length) return out;
        }
      }
    }
    var lines = text.split(/\r\n|\r|\n/);
    for (i = 0; i < lines.length && out.length < 24; i++) {
      var line = trim(lines[i]);
      if (!line) continue;
      if (line.charAt(0) === '{') {
        try {
          var o = JSON.parse(line);
          if (o && typeof o === 'object' && trim(o.text)) {
            out.push({
              id: trim(o.id != null ? o.id : o.source_id), speaker: trim(o.speaker),
              time: trim(o.time != null ? o.time : o.ts), text: trim(o.text)
            });
            continue;
          }
        } catch (e1) {}
      }
      var m = line.match(/^([^：:]{1,20})[：:]\s*(.+)$/);
      if (m) out.push({ id: '', speaker: trim(m[1]), time: '', text: trim(m[2]) });
      else out.push({ id: '', speaker: '', time: '', text: line });
    }
    return out;
  }

  /* 构造请求体：{case_id, source_types?, limit?, options?, statements?} */
  function buildPayload(opts) {
    opts = opts || {};
    var cid = trim(opts.caseId != null ? opts.caseId : opts.case_id);
    var payload = { case_id: cid };
    var st = opts.sourceTypes != null ? opts.sourceTypes : opts.source_types;
    if (isArr(st) && st.length) payload.source_types = st.slice(0);
    if (typeof opts.limit === 'number' && opts.limit > 0) payload.limit = Math.floor(opts.limit);
    if (isArr(opts.statements) && opts.statements.length) {
      var arr = [];
      for (var i = 0; i < opts.statements.length && arr.length < 24; i++) {
        var it = opts.statements[i];
        if (!it || typeof it !== 'object') continue;
        var text = trim(it.text);
        if (!text) continue;
        var o = { text: text };
        if (trim(it.id)) o.id = trim(it.id);
        if (trim(it.speaker)) o.speaker = trim(it.speaker);
        if (trim(it.time)) o.time = trim(it.time);
        arr.push(o);
      }
      if (arr.length) payload.statements = arr;
    }
    var opt = opts.options;
    if (opt && typeof opt === 'object') {
      var po = {};
      var hasOpt = false;
      if (typeof opt.max_source_bytes === 'number') { po.max_source_bytes = opt.max_source_bytes; hasOpt = true; }
      if (typeof opt.max_facts === 'number') { po.max_facts = opt.max_facts; hasOpt = true; }
      if (hasOpt) payload.options = po;
    }
    return payload;
  }

  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'testimony_contradict', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'testimony_contradict'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '陈述矛盾比对失败')
      };
    }
    return {
      ok: true,
      tool: str(d.tool || 'testimony_contradict'),
      case_id: str(d.case_id),
      source_count: typeof d.source_count === 'number' ? d.source_count : 0,
      statement_count: typeof d.statement_count === 'number' ? d.statement_count : 0,
      fact_count: typeof d.fact_count === 'number' ? d.fact_count : 0,
      contradictions: normalizeFacts(d.contradictions),
      consistents: normalizeFacts(d.consistents),
      singles: normalizeFacts(d.singles),
      summary: str(d.summary),
      citations: normalizeCitations(d.citations),
      candidate_count: typeof d.candidate_count === 'number' ? d.candidate_count : 0,
      requires_human_review: d.requires_human_review !== false
    };
  }

  function appendFactMd(lines, f, idx) {
    lines.push('### ' + (idx + 1) + '. ' + f.topic + '（' + statusLabel(f.status) + ' · ' + f.severity + '）');
    for (var i = 0; i < f.statements.length; i++) {
      var st = f.statements[i];
      lines.push('- [' + st.source_id + '] ' + st.value + (st.quote ? '（原文：「' + st.quote + '」）' : ''));
    }
    if (f.explanation) lines.push('- 说明：' + f.explanation);
    if (f.refs.length) lines.push('- refs：' + f.refs.join('、'));
    lines.push('');
  }

  function buildMarkdown(data) {
    data = data || {};
    var lines = [];
    var i;
    lines.push('# 口供/陈述矛盾矩阵（' + (trim(data.case_id) || '案件') + '）');
    lines.push('');
    lines.push('> ' + REVIEW_LINE);
    lines.push('');
    lines.push('## 总体判断');
    lines.push(trim(data.summary) || '（模型未返回总体判断）');
    lines.push('');
    var contra = normalizeFacts(data.contradictions);
    var cons = normalizeFacts(data.consistents);
    var singles = normalizeFacts(data.singles);
    lines.push('## 矛盾（' + contra.length + ' 项）');
    if (!contra.length) lines.push('- （无）');
    for (i = 0; i < contra.length; i++) appendFactMd(lines, contra[i], i);
    lines.push('## 一致（' + cons.length + ' 项）');
    if (!cons.length) lines.push('- （无）');
    for (i = 0; i < cons.length; i++) appendFactMd(lines, cons[i], i);
    lines.push('## 单一来源/存疑（' + singles.length + ' 项）');
    if (!singles.length) lines.push('- （无）');
    for (i = 0; i < singles.length; i++) appendFactMd(lines, singles[i], i);
    lines.push('## 引用');
    var cits = normalizeCitations(data.citations);
    if (!cits.length) lines.push('- （无）');
    for (i = 0; i < cits.length; i++) {
      var c = cits[i];
      lines.push('- [' + c.type + '] ' + c.title + '（' + c.ref_id + '）' + (c.snippet ? '：' + c.snippet : ''));
    }
    lines.push('');
    return lines.join('\n');
  }

  function safeFileName(caseId) {
    var s = String(caseId || 'case').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'case';
    if (s.length > 40) s = s.slice(0, 40);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '陈述矛盾矩阵_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) +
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
      '.ct-root{margin:6px 0 4px;border:1px solid rgba(139,92,246,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(248,247,255,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.ct-root *{box-sizing:border-box}',
      '.ct-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.ct-title{font-size:14px;font-weight:700}',
      '.ct-sub{font-size:10.5px;color:#7a879f}',
      '.ct-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.ct-srcs{display:flex;gap:10px;flex-wrap:wrap;align-items:center;padding:4px 2px}',
      '.ct-src-item{display:inline-flex;align-items:center;gap:4px;font-size:11.5px;color:#33405a;cursor:pointer;white-space:nowrap}',
      '.ct-src-item input{margin:0;cursor:pointer}',
      '.ct-src-hint{font-size:10.5px;color:#7a879f}',
      '.ct-textarea{width:100%;min-height:64px;resize:vertical;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:11.5px;padding:6px 9px;outline:none;line-height:1.5}',
      '.ct-textarea:focus{border-color:rgba(139,92,246,.7);box-shadow:0 0 0 2px rgba(139,92,246,.12)}',
      '.ct-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.ct-btn:hover{border-color:rgba(139,92,246,.6);color:#5b21b6;background:rgba(139,92,246,.06)}',
      '.ct-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.ct-btn.primary{background:linear-gradient(120deg,#7c3aed,#8b5cf6);border-color:transparent;color:#fff;font-weight:700}',
      '.ct-btn.mini{height:26px;font-size:11px;padding:0 9px}',
      '.ct-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.ct-status.err{color:#a32857}.ct-status.ok{color:#1e7d4f}',
      '.ct-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.ct-review{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.ct-body{display:flex;flex-direction:column;gap:8px}',
      '.ct-summary{font-size:11.5px;color:#4c1d95;background:rgba(139,92,246,.07);border:1px solid rgba(139,92,246,.22);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.ct-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.ct-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.ct-badge.info{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.ct-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.ct-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.ct-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.ct-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.ct-sec{display:flex;flex-direction:column;gap:5px}',
      '.ct-sec-h{font-size:11px;font-weight:700;color:#44506a}',
      '.ct-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #8b5cf6;border-radius:8px;background:#fbfbff;padding:7px 9px;display:flex;flex-direction:column;gap:5px}',
      '.ct-card.contra{border-left-color:#ef4444;background:#fffafa}',
      '.ct-card.cons{border-left-color:#22c55e;background:#f8fdf9}',
      '.ct-card.single{border-left-color:#94a3b8;background:#fafbfc}',
      '.ct-card-top{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.ct-topic{font-size:12.5px;font-weight:700;word-break:break-word}',
      '.ct-sev{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;white-space:nowrap;border:1px solid rgba(23,38,74,.12)}',
      '.ct-sev.high{background:rgba(239,68,68,.12);border-color:rgba(239,68,68,.4);color:#b91c1c}',
      '.ct-sev.medium{background:rgba(245,158,11,.14);border-color:rgba(245,158,11,.45);color:#92400e}',
      '.ct-sev.low{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#475569}',
      '.ct-stmts{display:flex;flex-direction:column;gap:4px}',
      '.ct-stmt{border:1px solid rgba(23,38,74,.07);border-radius:7px;background:#fff;padding:5px 7px;display:flex;flex-direction:column;gap:3px}',
      '.ct-stmt-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.ct-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(139,92,246,.08);border:1px solid rgba(139,92,246,.22);color:#5b21b6;word-break:break-all}',
      '.ct-val{font-size:11.5px;color:#1b2436;word-break:break-word}',
      '.ct-quote{font-size:11px;color:#4a5670;background:rgba(255,196,102,.12);border-left:3px solid rgba(245,158,11,.55);border-radius:0 6px 6px 0;padding:3px 7px;word-break:break-word;white-space:pre-wrap}',
      '.ct-quote-label{font-size:9.5px;font-weight:700;color:#8a6415;margin-right:4px}',
      '.ct-expl{font-size:11px;color:#33405a;word-break:break-word}',
      '.ct-refs{display:flex;gap:4px;flex-wrap:wrap}',
      '.ct-cits{display:flex;flex-direction:column;gap:5px}',
      '.ct-cit{border:1px solid rgba(23,38,74,.08);border-left:3px solid #8b5cf6;border-radius:8px;background:#fbfbff;padding:6px 8px;display:flex;flex-direction:column;gap:3px}',
      '.ct-cit-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.ct-cit-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.ct-cit-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.ct-cit-snip{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.ct-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.ct-tip{font-size:10.5px;color:#4a5670}',
      '.ct-hint{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px}',
      '.ct-loading{font-size:11px;color:#5b21b6}',
      '.ct-err{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
      '@media(max-width:760px){.ct-root{padding:10px}}'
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

  /* 调用后端矛盾矩阵接口：POST /testimony/contradict；返回 Promise<规范化结果对象>（不 reject） */
  function run(payload) {
    return new Promise(function (resolve) {
      var body;
      if (typeof payload === 'string') {
        body = payload;
      } else {
        try { body = JSON.stringify(payload || {}); }
        catch (e0) {
          resolve({ ok: false, tool: 'testimony_contradict', code: 'BAD_REQUEST', message: '请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)) });
          return;
        }
      }
      var url = String(apiBase()).replace(/\/+$/, '') + '/testimony/contradict';
      function finishHttp(status, okHttp, txt) {
        var o = null;
        try { o = txt ? JSON.parse(txt) : null; } catch (e1) { o = null; }
        if (!okHttp) {
          var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
          resolve({ ok: false, tool: 'testimony_contradict', code: 'HTTP_' + status, message: 'HTTP ' + status + '：' + msg });
          return;
        }
        if (!o || typeof o !== 'object') {
          resolve({ ok: false, tool: 'testimony_contradict', code: 'BAD_RESPONSE', message: '后端返回不是合法 JSON：' + clip(txt, 200) });
          return;
        }
        resolve(normalizeResult(o));
      }
      if (typeof fetch === 'function') {
        fetch(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: body })
          .then(function (res) {
            return res.text().then(function (txt) { finishHttp(res.status, res.ok, txt); });
          })
          .catch(function (err) {
            resolve({ ok: false, tool: 'testimony_contradict', code: 'NETWORK', message: '请求失败：' + (err && err.message ? err.message : String(err)) });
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
            resolve({ ok: false, tool: 'testimony_contradict', code: 'NETWORK', message: '网络错误：无法连接 ' + url });
          };
          xhr.send(body);
        } catch (e3) {
          resolve({ ok: false, tool: 'testimony_contradict', code: 'NETWORK', message: '请求失败：' + (e3 && e3.message ? e3.message : String(e3)) });
        }
      }
    });
  }

  /* ================= 面板渲染 ================= */
  function renderCitations(box, cits) {
    var wrap = el('div', 'ct-sec');
    wrap.appendChild(el('div', 'ct-sec-h', '引用（' + cits.length + ' 条，ref_id 均来自本案真实来源/手动陈述）'));
    if (!cits.length) {
      wrap.appendChild(el('div', 'ct-empty', '无引用：模型未给出可追溯的来源。'));
    } else {
      var list = el('div', 'ct-cits');
      for (var i = 0; i < cits.length; i++) {
        (function (c) {
          var card = el('div', 'ct-cit');
          var top = el('div', 'ct-cit-top');
          top.appendChild(el('span', 'ct-badge ' + typeCls(c.type), typeLabel(c.type)));
          top.appendChild(el('span', 'ct-cit-title', c.title));
          card.appendChild(top);
          card.appendChild(el('div', 'ct-cit-ref', c.ref_id));
          if (c.snippet) card.appendChild(el('div', 'ct-cit-snip', c.snippet));
          list.appendChild(card);
        })(cits[i]);
      }
      wrap.appendChild(list);
    }
    box.appendChild(wrap);
  }

  function renderFactSection(parent, title, facts, cardCls, emptyText) {
    var sec = el('div', 'ct-sec');
    sec.appendChild(el('div', 'ct-sec-h', title + '（' + facts.length + ' 项）'));
    if (!facts.length) {
      sec.appendChild(el('div', 'ct-empty', emptyText));
      parent.appendChild(sec);
      return;
    }
    for (var i = 0; i < facts.length; i++) {
      (function (f) {
        var card = el('div', 'ct-card ' + (cardCls || ''));
        var top = el('div', 'ct-card-top');
        top.appendChild(el('span', 'ct-topic', f.topic));
        top.appendChild(el('span', 'ct-badge ' + statusCls(f.status), statusLabel(f.status)));
        top.appendChild(el('span', 'ct-sev ' + f.severity, severityLabel(f.severity)));
        card.appendChild(top);
        var stWrap = el('div', 'ct-stmts');
        for (var k = 0; k < f.statements.length; k++) {
          var st = f.statements[k];
          var sb = el('div', 'ct-stmt');
          var stTop = el('div', 'ct-stmt-top');
          stTop.appendChild(el('span', 'ct-ref', st.source_id));
          stTop.appendChild(el('span', 'ct-val', st.value));
          sb.appendChild(stTop);
          if (st.quote) {
            var q = el('div', 'ct-quote');
            q.appendChild(el('span', 'ct-quote-label', '原文'));
            q.appendChild(document.createTextNode('「' + st.quote + '」'));
            sb.appendChild(q);
          }
          stWrap.appendChild(sb);
        }
        card.appendChild(stWrap);
        if (f.explanation) card.appendChild(el('div', 'ct-expl', '说明：' + f.explanation));
        if (f.refs.length) {
          var rw = el('div', 'ct-refs');
          for (var r = 0; r < f.refs.length; r++) rw.appendChild(el('span', 'ct-ref', f.refs[r]));
          card.appendChild(rw);
        }
        sec.appendChild(card);
      })(facts[i]);
    }
    parent.appendChild(sec);
  }

  function renderResult(box, d, caseId) {
    clear(box);
    box.appendChild(el('div', 'ct-review',
      '需人工复核：本矩阵由大模型基于 ' + (d.source_count || 0) + ' 份真实来源/陈述比对生成（矛盾 ' +
      d.contradictions.length + ' 项 / 一致 ' + d.consistents.length + ' 项 / 单一来源或存疑 ' +
      d.singles.length + ' 项）；每条说法均附原文摘录与来源 id，请逐条核对原始笔录，仅作办案辅助，不得直接作为结论。'));

    var body = el('div', 'ct-body');
    body.appendChild(el('div', 'ct-summary', d.summary ? ('总体判断：' + d.summary) : '（模型未返回总体判断，请结合下方事实点人工判断）'));
    var badges = el('div', 'ct-badges');
    badges.appendChild(el('span', 'ct-badge info', 'tool=' + (d.tool || 'testimony_contradict')));
    badges.appendChild(el('span', 'ct-badge muted', '来源 ' + (d.source_count || 0) + ' 份'));
    badges.appendChild(el('span', 'ct-badge muted', '有效说法 ' + (d.statement_count || 0) + ' 条'));
    badges.appendChild(el('span', 'ct-badge err', '矛盾 ' + d.contradictions.length));
    badges.appendChild(el('span', 'ct-badge ok', '一致 ' + d.consistents.length));
    badges.appendChild(el('span', 'ct-badge warn', '单一/存疑 ' + d.singles.length));
    if (d.requires_human_review) badges.appendChild(el('span', 'ct-badge warn', '需人工复核'));
    body.appendChild(badges);

    renderFactSection(body, '矛盾', d.contradictions, 'contra', '未发现可由多来源原文佐证的矛盾事实点。');
    renderFactSection(body, '一致', d.consistents, 'cons', '未发现多来源一致的事实点。');
    renderFactSection(body, '单一来源 / 存疑', d.singles, 'single', '未发现单一来源或表述模糊的事实点。');
    renderCitations(body, d.citations);
    box.appendChild(body);
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.ct-root') : null;
    if (existing && existing.__xzCT) {
      var old = existing.__xzCT;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.result.appendChild(el('div', 'ct-empty', '已切换到案件 ' + cid + '，请重新进行矛盾比对。'));
        old.status.className = 'ct-status';
        old.status.textContent = '';
        old.lastData = null;
      }
      return existing;
    }

    var root = el('div', 'ct-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, disposed: false, lastData: null,
      srcChecks: [], manualInput: null, runBtn: null, status: null, result: null, tip: null
    };

    var head = el('div', 'ct-head');
    head.appendChild(el('b', 'ct-title', '口供/陈述矛盾矩阵（大模型 · 原文可核对）'));
    head.appendChild(el('span', 'ct-sub', '只读汇总本案询问/讯问转写、文书等真实来源，逐事实点对齐并校验原文摘录'));
    root.appendChild(head);

    var srcRow = el('div', 'ct-srcs');
    for (var si = 0; si < SRC_TYPES.length; si++) {
      (function (t) {
        var lab = el('label', 'ct-src-item');
        var cb = document.createElement('input');
        cb.type = 'checkbox';
        cb.value = t.key;
        cb.checked = true;
        lab.appendChild(cb);
        lab.appendChild(document.createTextNode(t.label));
        srcRow.appendChild(lab);
        st.srcChecks.push(cb);
      })(SRC_TYPES[si]);
    }
    srcRow.appendChild(el('span', 'ct-src-hint', '全部取消勾选时不读取数据库来源（仅比对手动输入的陈述）'));
    root.appendChild(srcRow);

    var manualInput = document.createElement('textarea');
    manualInput.className = 'ct-textarea';
    manualInput.placeholder = '手动输入多份陈述（可选）：JSON 数组 [{"id":"s1","speaker":"张三","text":"陈述原文","time":"2026-12-20 21:00"}]，或每行「说话人：内容」';
    root.appendChild(manualInput);

    var row = el('div', 'ct-row');
    var runBtn = el('button', 'ct-btn primary', '开始比对');
    runBtn.type = 'button';
    var btnClear = el('button', 'ct-btn', '清空');
    btnClear.type = 'button';
    var btnCopyJson = el('button', 'ct-btn', '复制 JSON');
    btnCopyJson.type = 'button';
    var btnCopyMd = el('button', 'ct-btn', '复制 Markdown');
    btnCopyMd.type = 'button';
    var btnExport = el('button', 'ct-btn', '导出 .md');
    btnExport.type = 'button';
    row.appendChild(runBtn);
    row.appendChild(btnClear);
    row.appendChild(btnCopyJson);
    row.appendChild(btnCopyMd);
    row.appendChild(btnExport);
    root.appendChild(row);

    var status = el('div', 'ct-status');
    root.appendChild(status);

    var result = el('div', 'ct-result');
    result.appendChild(el('div', 'ct-empty', '点击「开始比对」：后端只读汇总本案真实陈述来源（询问转写/讯问转写/文书/线索/陈述性事件）与手动输入陈述，交大模型逐事实点对齐，并逐字校验每条原文摘录。'));
    root.appendChild(result);
    var tip = el('span', 'ct-tip', '');
    root.appendChild(tip);
    root.appendChild(el('div', 'ct-hint', '本矩阵只辅助发现各来源陈述的表面差异并给出可核对原文摘录，不判断真伪、不作定罪/量刑/情绪测谎结论，须办案人员核对原始笔录后人工复核。'));

    st.manualInput = manualInput;
    st.runBtn = runBtn;
    st.status = status;
    st.result = result;
    st.tip = tip;

    function setBusy(b) {
      st.busy = b;
      runBtn.disabled = !!b;
      manualInput.disabled = !!b;
      for (var i = 0; i < st.srcChecks.length; i++) st.srcChecks[i].disabled = !!b;
    }

    function collectSrcTypes() {
      var picked = [];
      for (var i = 0; i < st.srcChecks.length; i++) {
        if (st.srcChecks[i].checked) picked.push(st.srcChecks[i].value);
      }
      if (picked.length === SRC_TYPES.length) return null; /* 默认 all，省略 */
      if (picked.length === 0) return ['none'];
      return picked;
    }

    function doRun() {
      if (st.busy) return;
      if (!st.caseId) {
        status.className = 'ct-status err';
        status.textContent = '尚未绑定案件：请先 attachCaseDetail(box, caseId)。';
        return;
      }
      var manualRaw = trim(manualInput.value);
      var statements = [];
      if (manualRaw) {
        statements = parseManualStatements(manualRaw);
        if (!statements.length) {
          status.className = 'ct-status err';
          status.textContent = '手动输入无法解析为陈述：请使用 JSON 数组或每行「说话人：内容」。';
          return;
        }
      }
      var payload = buildPayload({
        caseId: st.caseId,
        sourceTypes: collectSrcTypes(),
        statements: statements
      });
      setBusy(true);
      clear(result);
      status.className = 'ct-status';
      status.textContent = '比对中…（只读汇总本案来源并调用大模型逐点对齐，稍候）';
      tip.textContent = '';
      result.appendChild(el('div', 'ct-loading', '正在汇总陈述来源并逐事实点比对原文…'));
      run(payload).then(function (d) {
        if (st.disposed) return;
        setBusy(false);
        if (d && d.ok) {
          st.lastData = d;
          renderResult(result, d, st.caseId);
          status.className = 'ct-status ok';
          status.textContent = '比对完成：来源 ' + d.source_count + ' 份，事实点 ' + d.fact_count + ' 个（矛盾 ' +
            d.contradictions.length + ' / 一致 ' + d.consistents.length + ' / 单一或存疑 ' + d.singles.length + '）；须人工复核原始笔录。';
        } else {
          st.lastData = null;
          clear(result);
          var msg = (d && d.message) ? d.message : '陈述矛盾比对失败';
          result.appendChild(el('div', 'ct-err', msg + (d && d.code ? '（' + d.code + '）' : '')));
          status.className = 'ct-status err';
          status.textContent = '比对失败：' + msg;
        }
      });
    }

    runBtn.onclick = doRun;
    btnClear.onclick = function () {
      if (st.busy) return;
      st.lastData = null;
      clear(result);
      result.appendChild(el('div', 'ct-empty', '已清空，请重新比对。'));
      manualInput.value = '';
      status.className = 'ct-status';
      status.textContent = '';
      tip.textContent = '';
    };
    btnCopyJson.onclick = function () {
      if (!st.lastData) { tip.textContent = '暂无可复制的比对结果，请先开始比对。'; return; }
      var js = '';
      try { js = JSON.stringify(st.lastData, null, 2); } catch (e) { js = ''; }
      copyText(js, function (ok) {
        tip.textContent = ok ? '已复制 JSON 到剪贴板。' : '复制失败：当前环境不支持剪贴板，请使用「复制 Markdown」。';
      });
    };
    btnCopyMd.onclick = function () {
      if (!st.lastData) { tip.textContent = '暂无可复制的比对结果，请先开始比对。'; return; }
      var md = buildMarkdown(st.lastData);
      copyText(md, function (ok) {
        tip.textContent = ok ? '已复制 Markdown 到剪贴板。' : '复制失败：当前环境不支持剪贴板，请使用「导出 .md」。';
      });
    };
    btnExport.onclick = function () {
      if (!st.lastData) { tip.textContent = '暂无可导出的比对结果，请先开始比对。'; return; }
      var md = buildMarkdown(st.lastData);
      var ok = exportMd(safeFileName(st.caseId || st.lastData.case_id), md);
      tip.textContent = ok ? '已开始导出 .md 文件。' : '导出失败：当前环境不支持文件下载。';
    };

    root.__xzCT = st;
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
      parseManualStatements: parseManualStatements,
      buildPayload: buildPayload,
      normalizeResult: normalizeResult,
      normalizeFacts: normalizeFacts,
      normalizeStatements: normalizeStatements,
      normalizeRefs: normalizeRefs,
      normalizeCitations: normalizeCitations,
      buildMarkdown: buildMarkdown,
      safeFileName: safeFileName,
      typeLabel: typeLabel,
      typeCls: typeCls,
      statusLabel: statusLabel,
      statusCls: statusCls,
      severityLabel: severityLabel
    }
  };
  G.XzContradict = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
