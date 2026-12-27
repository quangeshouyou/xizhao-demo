/* innov_edata.js - 犀照「多源电子数据解析（话单/账单/聊天记录/行踪 · 大模型可疑点分析）」前端面板
 * 挂载：案件详情 → window.XzEdata.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/edata/analyze'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /edata/analyze -> XzEdataAnalyze（只读计算，不写 DB）
 *      请求 { case_id?, source?, format:"auto|csv|json|text", content, files?, options? }；响应见 c_app/xz_edata.h
 * 全局接口：window.XzEdata = { attachCaseDetail(box, caseId), run(payload), _core }
 * 展示：粘贴内容 + 来源 + 填入示例（话单）+ 分析；统计徽章、统计卡片（时间范围/主体/通话/交易/大额/夜间）、
 *       归一记录预览表、可疑点卡片（风险徽章、subjects、record_ids、说明、建议）、人员、
 *       未解析行、warnings、summary、citations、「需人工复核」提示；
 *       提供「分析 / 清空 / 复制 JSON / 复制 Markdown / 导出 .md」；加载/错误/空态真实显示。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：buildPayload / normalizeResult / normalizeRecords / normalizeSuspicious / normalizePersons /
 *         normalizeCitations / normalizeStats / buildMarkdown / safeFileName 挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzEdata && G.XzEdata.attachCaseDetail) return;

  var STYLE_ID = 'xzEdataStyle';
  var injected = false;
  var TYPE_LABEL = { call: '通话', sms: '短信', transaction: '交易', chat: '聊天', location: '行踪', other: '其他' };
  var TYPE_CLS = { call: 'info', sms: 'muted', transaction: 'warn', chat: 'ok', location: 'info', other: 'muted' };
  var TYPE_KEYS = ['call', 'sms', 'transaction', 'chat', 'location', 'other'];
  var RISK_LABEL = { high: '高风险', medium: '中风险', low: '低风险' };
  var RISK_CLS = { high: 'err', medium: 'warn', low: 'ok' };
  var ROLE_CLS = { '嫌疑人': 'err', '同伙': 'warn', '关联人': 'info', '未知': 'muted' };
  var MAX_PREVIEW = 50;
  var MAX_SUSPICIOUS = 10;
  var MAX_PERSONS = 10;
  var MAX_CITS = 100;
  var MAX_WARN = 30;
  var MAX_UNP = 50;
  var MAX_SUBS = 100;
  var REVIEW_LINE = '本结果为 AI 辅助分析，仅作办案辅助，须人工复核；不编造记录，不作定罪/量刑/测谎结论';

  /* 真实示例：话单 CSV（匿名测试数据） */
  var EXAMPLE_CSV = [
    '通话时间,主叫号码,被叫号码,通话类型,时长(秒),备注',
    '2026-12-20 21:05:00,13800138000,13900139000,主叫,320,正常通话',
    '2026-12-20 23:12:00,13800138000,13900139000,主叫,45,',
    '2026-12-21 01:30:00,13800138000,13700137000,主叫,180,',
    '2026-12-21 09:10:00,13900139000,13800138000,被叫,60,',
    '2026-12-21 22:40:00,13800138000,13700137000,主叫,12,深夜联系'
  ].join('\n');

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }
  function num(v, dflt) { return (typeof v === 'number' && isFinite(v)) ? v : (dflt == null ? 0 : dflt); }

  function typeLabel(t) {
    var k = str(t);
    return TYPE_LABEL[k] ? TYPE_LABEL[k] : (k || '其他');
  }
  function typeCls(t) {
    var k = str(t);
    return TYPE_CLS[k] || 'muted';
  }
  function normalizeRisk(r) {
    var k = trim(r).toLowerCase();
    if (k === 'high' || k === 'urgent' || k === 'critical') return 'high';
    if (k === 'low') return 'low';
    return 'medium';
  }
  function riskLabel(r) { return RISK_LABEL[normalizeRisk(r)] || '中风险'; }
  function riskCls(r) { return RISK_CLS[normalizeRisk(r)] || 'warn'; }
  function normalizeRole(r) {
    var t = trim(r);
    if (t === '嫌疑人' || t === '同伙' || t === '关联人' || t === '未知') return t;
    if (!t) return '未知';
    if (t.indexOf('嫌疑') >= 0 || t.indexOf('主犯') >= 0) return '嫌疑人';
    if (t.indexOf('同伙') >= 0 || t.indexOf('共犯') >= 0 || t.indexOf('同案') >= 0) return '同伙';
    if (t.indexOf('关联') >= 0 || t.indexOf('关系') >= 0 || t.indexOf('证人') >= 0 || t.indexOf('被害') >= 0) return '关联人';
    return '未知';
  }

  /* 字符串数组规范化：去重、截断，最多 maxN 个 */
  function normalizeStrings(raw, maxN, maxLen) {
    var arr = isArr(raw) ? raw : (typeof raw === 'string' && trim(raw) ? [raw] : []);
    var out = [];
    var seen = {};
    for (var i = 0; i < arr.length; i++) {
      var v = typeof arr[i] === 'string' ? trim(arr[i]) : '';
      if (!v || seen[v]) continue;
      seen[v] = true;
      out.push(maxLen ? clip(v, maxLen) : v);
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  /* 归一记录规范化：{id,type,time,from,to,amount,direction,duration,content,raw} */
  function normalizeRecords(raw, maxN) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var r = arr[i];
      if (!r || typeof r !== 'object') continue;
      var id = trim(r.id);
      if (!id) continue;
      var t = trim(r.type);
      if (!TYPE_LABEL[t]) t = 'other';
      var dir = trim(r.direction);
      if (dir !== 'in' && dir !== 'out') dir = '';
      out.push({
        id: id,
        type: t,
        time: trim(r.time),
        from: trim(r.from),
        to: trim(r.to),
        amount: (typeof r.amount === 'number' && isFinite(r.amount)) ? r.amount : null,
        direction: dir,
        duration: (typeof r.duration === 'number' && isFinite(r.duration)) ? r.duration : null,
        content: str(r.content),
        raw: str(r.raw)
      });
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  /* 可疑点规范化：type/description 空丢弃；record_ids 去重（后端已过滤真实 id）；最多 maxN 条 */
  function normalizeSuspicious(raw, maxN) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var s = arr[i];
      if (!s || typeof s !== 'object') continue;
      var type = trim(s.type);
      var desc = trim(s.description);
      if (!type || !desc) continue;
      out.push({
        type: clip(type, 120),
        subjects: normalizeStrings(s.subjects, 8, 60),
        description: clip(desc, 400),
        record_ids: normalizeStrings(s.record_ids, 8, 24),
        risk: normalizeRisk(s.risk),
        suggestion: clip(trim(s.suggestion), 300)
      });
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  /* 人员规范化：name 空丢弃、重名去重；role 白名单归一；最多 maxN 条 */
  function normalizePersons(raw, maxN) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    var seen = {};
    for (var i = 0; i < arr.length; i++) {
      var p = arr[i];
      if (!p || typeof p !== 'object') continue;
      var name = trim(p.name);
      if (!name || seen[name]) continue;
      seen[name] = true;
      out.push({
        name: clip(name, 60),
        role: normalizeRole(p.role),
        summary: clip(trim(p.summary), 200)
      });
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  /* citations 规范化：按 ref_id 去重；type/title/snippet 来自后端真实记录回填 */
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
        type: trim(c.type) || 'other',
        title: trim(c.title) || ref,
        snippet: str(c.snippet)
      });
      if (out.length >= MAX_CITS) break;
    }
    return out;
  }

  function normalizeStats(raw) {
    raw = (raw && typeof raw === 'object') ? raw : {};
    var tr = (raw.time_range && typeof raw.time_range === 'object') ? raw.time_range : {};
    return {
      time_range: { from: trim(tr.from), to: trim(tr.to) },
      subjects: normalizeStrings(raw.subjects, MAX_SUBS, 80),
      subject_count: num(raw.subject_count, 0),
      call_count: num(raw.call_count, 0),
      call_duration_total: num(raw.call_duration_total, 0),
      transaction_count: num(raw.transaction_count, 0),
      transaction_total: num(raw.transaction_total, 0),
      in_total: num(raw.in_total, 0),
      out_total: num(raw.out_total, 0),
      large_count: num(raw.large_count, 0),
      large_threshold: num(raw.large_threshold, 5000),
      night_count: num(raw.night_count, 0)
    };
  }

  function normalizeWarnings(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length && out.length < MAX_WARN; i++) {
      var v = trim(arr[i]);
      if (v) out.push(v);
    }
    return out;
  }

  function normalizeUnparsed(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length && out.length < MAX_UNP; i++) {
      var u = arr[i];
      if (!u || typeof u !== 'object') continue;
      out.push({
        file: trim(u.file) || 'content',
        line: num(u.line, 0),
        reason: trim(u.reason) || '解析失败',
        text: clip(str(u.text), 80)
      });
    }
    return out;
  }

  /* 规范化后端响应（缺省字段补安全默认值，不做任何伪造） */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'edata_analyze', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'edata_analyze'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '电子数据分析失败')
      };
    }
    var rt = { call: 0, sms: 0, transaction: 0, chat: 0, location: 0, other: 0 };
    if (d.record_types && typeof d.record_types === 'object') {
      for (var i = 0; i < TYPE_KEYS.length; i++) rt[TYPE_KEYS[i]] = num(d.record_types[TYPE_KEYS[i]], 0);
    }
    return {
      ok: true,
      tool: str(d.tool || 'edata_analyze'),
      case_id: str(d.case_id),
      source: str(d.source),
      parsed_count: num(d.parsed_count, 0),
      unparsed_count: num(d.unparsed_count, 0),
      warnings: normalizeWarnings(d.warnings),
      unparsed: normalizeUnparsed(d.unparsed),
      record_types: rt,
      stats: normalizeStats(d.stats),
      records_preview: normalizeRecords(d.records_preview, MAX_PREVIEW),
      suspicious: normalizeSuspicious(d.suspicious, MAX_SUSPICIOUS),
      persons: normalizePersons(d.persons, MAX_PERSONS),
      summary: str(d.summary),
      citations: normalizeCitations(d.citations),
      ai_enhanced: d.ai_enhanced !== false,
      ai_error: str(d.ai_error),
      candidate_count: num(d.candidate_count, 0),
      requires_human_review: d.requires_human_review !== false
    };
  }

  /* 构造请求体：{case_id?, source?, format, content|files, options?} */
  function buildPayload(opts) {
    opts = opts || {};
    var payload = {};
    var cid = trim(opts.caseId != null ? opts.caseId : opts.case_id);
    if (cid) payload.case_id = clip(cid, 120);
    if (opts.files != null) {
      payload.files = opts.files;
    } else if (typeof opts.content === 'string') {
      payload.content = opts.content;
    }
    var src = trim(opts.source);
    if (src) payload.source = clip(src, 150);
    var fmt = trim(opts.format);
    payload.format = (fmt === 'csv' || fmt === 'json' || fmt === 'text' || fmt === 'auto') ? fmt : 'auto';
    if (opts.options && typeof opts.options === 'object') payload.options = opts.options;
    return payload;
  }

  function fmtNumber(n) {
    if (typeof n !== 'number' || !isFinite(n)) return '—';
    return String(Math.round(n * 100) / 100);
  }
  function fmtAmount(n) {
    if (n == null) return '—';
    return '¥' + fmtNumber(n);
  }

  /* 由结构化字段拼 Markdown（用于复制/导出） */
  function buildMarkdown(data) {
    data = data || {};
    var d = normalizeResult(data);
    var lines = [];
    var i, s, p, c;
    var head = '# 电子数据分析报告';
    if (trim(d.case_id)) head += '（' + trim(d.case_id) + '）';
    lines.push(head);
    lines.push('');
    if (trim(d.source)) lines.push('- 来源：' + trim(d.source));
    lines.push('- 记录数：' + d.parsed_count + '（解析失败：' + d.unparsed_count + '）');
    lines.push('- 类型分布：' + TYPE_KEYS.map(function (k) { return TYPE_LABEL[k] + ' ' + d.record_types[k]; }).join(' / '));
    lines.push('');
    lines.push('## 确定性统计');
    var st = d.stats;
    lines.push('- 时间范围：' + ((st.time_range.from || st.time_range.to) ? (st.time_range.from || '?') + ' ~ ' + (st.time_range.to || '?') : '（无可归一时间的记录）'));
    lines.push('- 涉及主体（去重）：' + st.subject_count + ' 个' + (st.subjects.length ? '：' + st.subjects.slice(0, 30).join('、') : ''));
    lines.push('- 通话：' + st.call_count + ' 次，总时长 ' + st.call_duration_total + ' 秒');
    lines.push('- 交易：' + st.transaction_count + ' 笔，总额 ' + fmtNumber(st.transaction_total) + '，流入 ' + fmtNumber(st.in_total) + '，流出 ' + fmtNumber(st.out_total));
    lines.push('- 大额（>' + fmtNumber(st.large_threshold) + '）：' + st.large_count + ' 笔；夜间（22:00-06:00）：' + st.night_count + ' 条');
    if (d.warnings.length) {
      lines.push('');
      lines.push('## 解析告警');
      for (i = 0; i < d.warnings.length; i++) lines.push('- ' + d.warnings[i]);
    }
    lines.push('');
    lines.push('## 归一记录预览（前 ' + d.records_preview.length + ' / ' + d.parsed_count + ' 条）');
    if (!d.records_preview.length) {
      lines.push('- （无）');
    } else {
      for (i = 0; i < d.records_preview.length; i++) {
        var r = d.records_preview[i];
        var seg = '- ' + r.id + ' [' + typeLabel(r.type) + '] ' + (r.time || '时间未知');
        if (r.from || r.to) seg += ' ' + (r.from || '?') + ' -> ' + (r.to || '?');
        if (r.amount != null) seg += ' 金额 ' + fmtNumber(r.amount);
        if (r.direction) seg += '（' + (r.direction === 'in' ? '流入' : '流出') + '）';
        if (r.duration != null) seg += ' 时长 ' + r.duration + ' 秒';
        seg += ' 内容：' + clip(trim(r.content) || trim(r.raw), 80);
        lines.push(seg);
      }
    }
    lines.push('');
    lines.push('## 可疑点（' + d.suspicious.length + ' 条）');
    if (!d.suspicious.length) lines.push('- （无：模型未列出可疑点）');
    for (i = 0; i < d.suspicious.length; i++) {
      s = d.suspicious[i];
      lines.push('### ' + (i + 1) + '. [' + riskLabel(s.risk) + '] ' + s.type);
      if (s.subjects.length) lines.push('- 涉及主体：' + s.subjects.join('、'));
      lines.push('- 关联记录：' + (s.record_ids.length ? s.record_ids.join('、') : '（无有效关联记录）'));
      lines.push('- 说明：' + s.description);
      if (s.suggestion) lines.push('- 建议：' + s.suggestion);
    }
    lines.push('');
    lines.push('## 涉及人员（' + d.persons.length + ' 条）');
    if (!d.persons.length) lines.push('- （无）');
    for (i = 0; i < d.persons.length; i++) {
      p = d.persons[i];
      lines.push('- ' + p.name + '（' + p.role + '）' + (p.summary ? '：' + p.summary : ''));
    }
    if (trim(d.summary)) {
      lines.push('');
      lines.push('## 一句话总体判断');
      lines.push(trim(d.summary));
    }
    lines.push('');
    lines.push('## 引用（' + d.citations.length + ' 条，均来自真实解析记录）');
    if (!d.citations.length) lines.push('- （无）');
    for (i = 0; i < d.citations.length; i++) {
      c = d.citations[i];
      lines.push('- [' + typeLabel(c.type) + '] ' + c.title + '（' + c.ref_id + '）' + (c.snippet ? '：' + c.snippet : ''));
    }
    if (d.unparsed.length) {
      lines.push('');
      lines.push('## 未解析行/元素（共 ' + d.unparsed_count + ' 条，列出前 ' + d.unparsed.length + ' 条）');
      for (i = 0; i < d.unparsed.length; i++) {
        var u = d.unparsed[i];
        lines.push('- ' + u.file + ' 第 ' + u.line + ' 行：' + u.reason + (u.text ? '（' + u.text + '）' : ''));
      }
    }
    lines.push('');
    lines.push('> ' + REVIEW_LINE);
    lines.push('');
    return lines.join('\n');
  }

  /* 安全文件名：电子数据分析_<caseId>_<YYYYMMDD_HHMM>.md */
  function safeFileName(caseId) {
    var s = String(caseId || 'case').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'case';
    if (s.length > 40) s = s.slice(0, 40);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '电子数据分析_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) +
      '_' + pad(d.getHours()) + pad(d.getMinutes()) + '.md';
  }

  /* 复制文本：优先 Clipboard API，失败时回退到临时 textarea */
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
      '.ed-root{margin:6px 0 4px;border:1px solid rgba(99,102,241,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,248,255,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.ed-root *{box-sizing:border-box}',
      '.ed-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.ed-title{font-size:14px;font-weight:700}',
      '.ed-sub{font-size:10.5px;color:#7a879f}',
      '.ed-head .ed-btn{margin-left:auto}',
      '.ed-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.ed-input{flex:1 1 180px;min-width:120px;height:32px;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:12px;padding:0 9px;outline:none}',
      '.ed-input:focus{border-color:rgba(99,102,241,.7);box-shadow:0 0 0 2px rgba(99,102,241,.12)}',
      '.ed-textarea{width:100%;min-height:120px;max-height:320px;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:Consolas,Menlo,monospace;font-size:11.5px;line-height:1.5;padding:8px 10px;resize:vertical;outline:none}',
      '.ed-textarea:focus{border-color:rgba(99,102,241,.7);box-shadow:0 0 0 2px rgba(99,102,241,.12)}',
      '.ed-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.ed-btn:hover{border-color:rgba(99,102,241,.6);color:#4338ca;background:rgba(99,102,241,.06)}',
      '.ed-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.ed-btn.primary{background:linear-gradient(120deg,#4f46e5,#6366f1);border-color:transparent;color:#fff;font-weight:700}',
      '.ed-btn.mini{height:26px;font-size:11px;padding:0 9px}',
      '.ed-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.ed-status.err{color:#a32857}.ed-status.ok{color:#1e7d4f}',
      '.ed-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.ed-review{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.ed-body{display:flex;flex-direction:column;gap:8px}',
      '.ed-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.ed-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.ed-badge.info{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.ed-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.ed-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.ed-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.ed-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.ed-summary{font-size:11.5px;color:#3730a3;background:rgba(99,102,241,.07);border:1px solid rgba(99,102,241,.22);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.ed-sec{display:flex;flex-direction:column;gap:5px}',
      '.ed-sec-h{font-size:11px;font-weight:700;color:#44506a}',
      '.ed-stats{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:6px}',
      '.ed-stat{border:1px solid rgba(23,38,74,.08);border-radius:8px;background:#fbfbff;padding:6px 8px;display:flex;flex-direction:column;gap:2px}',
      '.ed-stat-k{font-size:9.5px;color:#7a879f;font-weight:700}',
      '.ed-stat-v{font-size:12px;word-break:break-word}',
      '.ed-chips{display:flex;gap:4px;flex-wrap:wrap}',
      '.ed-chip{font-size:10px;padding:1px 6px;border-radius:6px;background:rgba(23,38,74,.05);border:1px solid rgba(23,38,74,.1);color:#33405a;word-break:break-all}',
      '.ed-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(99,102,241,.08);border:1px solid rgba(99,102,241,.22);color:#4338ca;word-break:break-all}',
      '.ed-tablewrap{overflow-x:auto;border:1px solid rgba(23,38,74,.1);border-radius:9px;background:#fff}',
      '.ed-table{border-collapse:collapse;width:100%;font-size:11px}',
      '.ed-table th,.ed-table td{border-bottom:1px solid rgba(23,38,74,.07);padding:4px 7px;text-align:left;vertical-align:top;white-space:nowrap}',
      '.ed-table th{background:rgba(99,102,241,.06);font-size:10px;color:#44506a;position:sticky;top:0}',
      '.ed-table td.ed-wrap{white-space:normal;min-width:160px;max-width:320px;word-break:break-word}',
      '.ed-table tr:last-child td{border-bottom:none}',
      '.ed-susp{border:1px solid rgba(23,38,74,.08);border-left:3px solid #6366f1;border-radius:8px;background:#fbfbff;padding:6px 8px;display:flex;flex-direction:column;gap:4px}',
      '.ed-susp.risk-high{border-left-color:#ef4444;background:#fffafa}',
      '.ed-susp.risk-medium{border-left-color:#f59e0b;background:#fffdf7}',
      '.ed-susp.risk-low{border-left-color:#22c55e;background:#f8fff9}',
      '.ed-susp-head{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.ed-susp-type{font-size:12px;font-weight:700;word-break:break-word}',
      '.ed-susp-desc{font-size:12px;word-break:break-word}',
      '.ed-susp-sug{font-size:11px;color:#33405a;background:rgba(99,102,241,.05);border-radius:6px;padding:3px 6px;word-break:break-word}',
      '.ed-person{display:flex;gap:6px;align-items:baseline;flex-wrap:wrap;border-bottom:1px dashed rgba(23,38,74,.08);padding:3px 0}',
      '.ed-person:last-child{border-bottom:none}',
      '.ed-person-name{font-size:12px;font-weight:700}',
      '.ed-person-sum{font-size:11px;color:#51607a;word-break:break-word}',
      '.ed-warn{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.12);border:1px solid rgba(255,196,102,.4);border-radius:7px;padding:3px 7px;word-break:break-word}',
      '.ed-unp{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.ed-cits{display:flex;flex-direction:column;gap:5px}',
      '.ed-cit{border:1px solid rgba(23,38,74,.08);border-left:3px solid #6366f1;border-radius:8px;background:#fbfbff;padding:6px 8px;display:flex;flex-direction:column;gap:3px}',
      '.ed-cit-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.ed-cit-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.ed-cit-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.ed-cit-snip{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.ed-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.ed-tip{font-size:10.5px;color:#4a5670}',
      '.ed-hint{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px}',
      '.ed-loading{font-size:11px;color:#4338ca}',
      '.ed-err{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
      '@media(max-width:760px){.ed-root{padding:10px}}'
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

  /* 调用后端接口：POST /edata/analyze；返回 Promise<规范化结果对象>（不 reject，错误转 ok:false） */
  function run(opts) {
    return new Promise(function (resolve) {
      var payload = buildPayload(opts || {});
      var has = false, i;
      if (typeof payload.content === 'string' && trim(payload.content)) has = true;
      if (isArr(payload.files)) {
        for (i = 0; i < payload.files.length; i++) {
          var it = payload.files[i];
          if (it && typeof it.content === 'string' && trim(it.content)) { has = true; break; }
        }
      }
      if (!has) {
        resolve({ ok: false, tool: 'edata_analyze', code: 'NO_INPUT', message: '请粘贴或输入待分析的电子数据内容（话单/流水/聊天记录/行踪文本）。' });
        return;
      }
      var url = String(apiBase()).replace(/\/+$/, '') + '/edata/analyze';
      var body;
      try { body = JSON.stringify(payload); }
      catch (e0) {
        resolve({ ok: false, tool: 'edata_analyze', code: 'BAD_REQUEST', message: '请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)) });
        return;
      }
      function finishHttp(status, okHttp, txt) {
        var o = null;
        try { o = txt ? JSON.parse(txt) : null; } catch (e1) { o = null; }
        if (!okHttp) {
          var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
          resolve({ ok: false, tool: 'edata_analyze', code: 'HTTP_' + status, message: 'HTTP ' + status + '：' + msg });
          return;
        }
        if (!o || typeof o !== 'object') {
          resolve({ ok: false, tool: 'edata_analyze', code: 'BAD_RESPONSE', message: '后端返回不是合法 JSON：' + clip(txt, 200) });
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
            resolve({ ok: false, tool: 'edata_analyze', code: 'NETWORK', message: '请求失败：' + (err && err.message ? err.message : String(err)) });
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
            resolve({ ok: false, tool: 'edata_analyze', code: 'NETWORK', message: '网络错误：无法连接 ' + url });
          };
          xhr.send(body);
        } catch (e3) {
          resolve({ ok: false, tool: 'edata_analyze', code: 'NETWORK', message: '请求失败：' + (e3 && e3.message ? e3.message : String(e3)) });
        }
      }
    });
  }

  /* ================= 面板渲染 ================= */
  function renderRecordsTable(container, recs) {
    var wrap = el('div', 'ed-tablewrap');
    var table = document.createElement('table');
    table.className = 'ed-table';
    var thead = document.createElement('thead');
    var htr = document.createElement('tr');
    var heads = ['ID', '类型', '时间', '主体（from → to）', '金额', '方向', '时长(秒)', '内容'];
    var i, j;
    for (i = 0; i < heads.length; i++) htr.appendChild(el('th', '', heads[i]));
    thead.appendChild(htr);
    table.appendChild(thead);
    var tbody = document.createElement('tbody');
    for (i = 0; i < recs.length; i++) {
      var r = recs[i];
      var tr = document.createElement('tr');
      tr.appendChild(el('td', '', r.id));
      var tdT = document.createElement('td');
      tdT.appendChild(el('span', 'ed-badge ' + typeCls(r.type), typeLabel(r.type)));
      tr.appendChild(tdT);
      tr.appendChild(el('td', '', r.time || '—'));
      var who = r.from || r.to ? ((r.from || '?') + ' → ' + (r.to || '?')) : '—';
      tr.appendChild(el('td', 'ed-wrap', who));
      tr.appendChild(el('td', '', r.amount == null ? '—' : fmtAmount(r.amount)));
      tr.appendChild(el('td', '', r.direction === 'in' ? '流入' : (r.direction === 'out' ? '流出' : '—')));
      tr.appendChild(el('td', '', r.duration == null ? '—' : String(r.duration)));
      var tdC = el('td', 'ed-wrap', clip(trim(r.content) || trim(r.raw), 80));
      if (r.raw) tdC.setAttribute('title', r.raw);
      tr.appendChild(tdC);
      tbody.appendChild(tr);
    }
    table.appendChild(tbody);
    wrap.appendChild(table);
    container.appendChild(wrap);
  }

  function renderBadgeChips(parent, items, cls) {
    var box = el('div', 'ed-chips');
    for (var i = 0; i < items.length; i++) box.appendChild(el('span', cls || 'ed-chip', items[i]));
    parent.appendChild(box);
  }

  function renderStats(body, d) {
    var st = d.stats;
    var sec = el('div', 'ed-sec');
    sec.appendChild(el('div', 'ed-sec-h', '确定性统计（纯 C 规则解析，可复核）'));
    var grid = el('div', 'ed-stats');

    function card(k, v) {
      var c = el('div', 'ed-stat');
      c.appendChild(el('div', 'ed-stat-k', k));
      var vv = el('div', 'ed-stat-v', v);
      c.appendChild(vv);
      grid.appendChild(c);
      return vv;
    }

    card('记录数 / 未解析', d.parsed_count + ' 条 / ' + d.unparsed_count + ' 行');
    card('时间范围', (st.time_range.from || st.time_range.to) ? (st.time_range.from || '?') + ' ~ ' + (st.time_range.to || '?') : '（无可归一时间的记录）');
    var vSub = card('涉及主体（去重）', st.subject_count + ' 个');
    if (st.subjects.length) {
      var chipBox = el('div', 'ed-chips');
      var lim = Math.min(st.subjects.length, 24);
      for (var i = 0; i < lim; i++) chipBox.appendChild(el('span', 'ed-chip', st.subjects[i]));
      if (st.subjects.length > lim) chipBox.appendChild(el('span', 'ed-chip', '…共 ' + st.subject_count + ' 个'));
      vSub.appendChild(chipBox);
    }
    card('通话', st.call_count + ' 次 / 总时长 ' + st.call_duration_total + ' 秒');
    card('交易', st.transaction_count + ' 笔 / 总额 ' + fmtNumber(st.transaction_total) + '（流入 ' + fmtNumber(st.in_total) + ' / 流出 ' + fmtNumber(st.out_total) + '）');
    card('大额（>' + fmtNumber(st.large_threshold) + '）', st.large_count + ' 笔');
    card('夜间（22:00-06:00）', st.night_count + ' 条');
    sec.appendChild(grid);
    body.appendChild(sec);
  }

  function renderSuspicious(body, list) {
    var sec = el('div', 'ed-sec');
    sec.appendChild(el('div', 'ed-sec-h', '大模型可疑点（' + list.length + ' 条；record_ids 已逐字校验真实记录池）'));
    if (!list.length) {
      sec.appendChild(el('div', 'ed-empty', '模型未给出可疑点（或返回为空）。'));
    }
    for (var i = 0; i < list.length; i++) {
      var s = list[i];
      var card = el('div', 'ed-susp risk-' + s.risk);
      var head = el('div', 'ed-susp-head');
      head.appendChild(el('span', 'ed-badge ' + riskCls(s.risk), riskLabel(s.risk)));
      head.appendChild(el('span', 'ed-susp-type', (i + 1) + '. ' + s.type));
      card.appendChild(head);
      if (s.subjects.length) {
        var srow = el('div', 'ed-chips');
        srow.appendChild(el('span', 'ed-stat-k', '涉及主体'));
        for (var a = 0; a < s.subjects.length; a++) srow.appendChild(el('span', 'ed-chip', s.subjects[a]));
        card.appendChild(srow);
      }
      var rrow = el('div', 'ed-chips');
      rrow.appendChild(el('span', 'ed-stat-k', '关联记录'));
      if (s.record_ids.length) {
        for (var b = 0; b < s.record_ids.length; b++) rrow.appendChild(el('span', 'ed-ref', s.record_ids[b]));
      } else {
        rrow.appendChild(el('span', 'ed-chip', '（无有效关联记录）'));
      }
      card.appendChild(rrow);
      card.appendChild(el('div', 'ed-susp-desc', s.description));
      if (s.suggestion) card.appendChild(el('div', 'ed-susp-sug', '建议：' + s.suggestion));
      sec.appendChild(card);
    }
    body.appendChild(sec);
  }

  function renderPersons(body, list) {
    var sec = el('div', 'ed-sec');
    sec.appendChild(el('div', 'ed-sec-h', '涉及人员（' + list.length + ' 条）'));
    if (!list.length) {
      sec.appendChild(el('div', 'ed-empty', '模型未归纳出人员。'));
    } else {
      for (var i = 0; i < list.length; i++) {
        var p = list[i];
        var row = el('div', 'ed-person');
        row.appendChild(el('span', 'ed-person-name', p.name));
        row.appendChild(el('span', 'ed-badge ' + (ROLE_CLS[p.role] || 'muted'), p.role));
        if (p.summary) row.appendChild(el('span', 'ed-person-sum', p.summary));
        sec.appendChild(row);
      }
    }
    body.appendChild(sec);
  }

  function renderCitations(body, cits) {
    var sec = el('div', 'ed-sec');
    sec.appendChild(el('div', 'ed-sec-h', '引用（' + cits.length + ' 条，ref_id 均来自真实解析记录）'));
    if (!cits.length) {
      sec.appendChild(el('div', 'ed-empty', '无引用：模型未给出可追溯到真实记录的条目。'));
    } else {
      var list = el('div', 'ed-cits');
      for (var i = 0; i < cits.length; i++) {
        (function (c) {
          var card = el('div', 'ed-cit');
          var top = el('div', 'ed-cit-top');
          top.appendChild(el('span', 'ed-badge ' + typeCls(c.type), typeLabel(c.type)));
          top.appendChild(el('span', 'ed-cit-title', c.title));
          card.appendChild(top);
          card.appendChild(el('div', 'ed-cit-ref', c.ref_id));
          if (c.snippet) card.appendChild(el('div', 'ed-cit-snip', c.snippet));
          list.appendChild(card);
        })(cits[i]);
      }
      sec.appendChild(list);
    }
    body.appendChild(sec);
  }

  function renderResult(box, d, caseId) {
    clear(box);
    var md = buildMarkdown(d);

    box.appendChild(el('div', 'ed-review',
      '需人工复核：本结果由规则解析 + 大模型生成（记录 ' + d.parsed_count + ' 条，可疑点 ' + d.suspicious.length +
      ' 条，可核对引用 ' + d.citations.length + ' 条）；record_ids 均来自真实解析记录，仅作办案辅助，须办案人员逐条核对，不得直接作为结论。'));

    var body = el('div', 'ed-body');
    var badges = el('div', 'ed-badges');
    badges.appendChild(el('span', 'ed-badge info', 'tool=' + (d.tool || 'edata_analyze')));
    badges.appendChild(el('span', 'ed-badge ok', '记录 ' + d.parsed_count + ' 条'));
    badges.appendChild(el('span', 'ed-badge muted', '未解析 ' + d.unparsed_count + ' 行'));
    for (var i = 0; i < TYPE_KEYS.length; i++) {
      if (d.record_types[TYPE_KEYS[i]] > 0) {
        badges.appendChild(el('span', 'ed-badge ' + typeCls(TYPE_KEYS[i]), typeLabel(TYPE_KEYS[i]) + ' ' + d.record_types[TYPE_KEYS[i]]));
      }
    }
    badges.appendChild(el('span', 'ed-badge warn', '大额 ' + d.stats.large_count + ' 笔'));
    badges.appendChild(el('span', 'ed-badge warn', '夜间 ' + d.stats.night_count + ' 条'));
    if (d.requires_human_review) badges.appendChild(el('span', 'ed-badge warn', '需人工复核'));
    body.appendChild(badges);

    if (d.summary) body.appendChild(el('div', 'ed-summary', '一句话总体判断：' + d.summary));

    if (d.warnings.length) {
      var secW = el('div', 'ed-sec');
      secW.appendChild(el('div', 'ed-sec-h', '解析告警（' + d.warnings.length + ' 条）'));
      for (var w = 0; w < d.warnings.length; w++) secW.appendChild(el('div', 'ed-warn', d.warnings[w]));
      body.appendChild(secW);
    }

    renderStats(body, d);

    var secRec = el('div', 'ed-sec');
    secRec.appendChild(el('div', 'ed-sec-h', '归一记录预览（前 ' + d.records_preview.length + ' / ' + d.parsed_count + ' 条）'));
    if (!d.records_preview.length) secRec.appendChild(el('div', 'ed-empty', '无记录。'));
    else renderRecordsTable(secRec, d.records_preview);
    body.appendChild(secRec);

    renderSuspicious(body, d.suspicious);
    renderPersons(body, d.persons);
    renderCitations(body, d.citations);

    if (d.unparsed.length) {
      var secU = el('div', 'ed-sec');
      secU.appendChild(el('div', 'ed-sec-h', '未解析行/元素（共 ' + d.unparsed_count + ' 条，列出前 ' + d.unparsed.length + ' 条）'));
      for (var u = 0; u < d.unparsed.length; u++) {
        var x = d.unparsed[u];
        secU.appendChild(el('div', 'ed-unp', x.file + ' 第 ' + x.line + ' 行：' + x.reason + (x.text ? '（' + x.text + '）' : '')));
      }
      body.appendChild(secU);
    }

    var tools = el('div', 'ed-tools');
    var btnCopyJson = el('button', 'ed-btn mini', '复制 JSON');
    btnCopyJson.type = 'button';
    var btnCopyMd = el('button', 'ed-btn mini', '复制 Markdown');
    btnCopyMd.type = 'button';
    var btnExport = el('button', 'ed-btn mini', '导出 .md');
    btnExport.type = 'button';
    var tip = el('span', 'ed-tip', '');
    btnCopyJson.onclick = function () {
      var js = '';
      try { js = JSON.stringify(d, null, 2); } catch (e) { js = ''; }
      copyText(js, function (ok) {
        tip.textContent = ok ? '已复制 JSON 到剪贴板。' : '复制失败：当前环境不支持剪贴板。';
      });
    };
    btnCopyMd.onclick = function () {
      copyText(md, function (ok) {
        tip.textContent = ok ? '已复制 Markdown 到剪贴板。' : '复制失败：当前环境不支持剪贴板，请使用「导出 .md」。';
      });
    };
    btnExport.onclick = function () {
      var ok = exportMd(safeFileName(caseId || d.case_id), md);
      tip.textContent = ok ? '已开始导出 .md 文件。' : '导出失败：当前环境不支持文件下载。';
    };
    tools.appendChild(btnCopyJson);
    tools.appendChild(btnCopyMd);
    tools.appendChild(btnExport);
    tools.appendChild(tip);
    body.appendChild(tools);

    box.appendChild(body);
    return md;
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.ed-root') : null;
    if (existing && existing.__xzED) {
      var old = existing.__xzED;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.result.appendChild(el('div', 'ed-empty', '已切换到案件 ' + (cid || '（未绑定）') + '，请重新粘贴内容并分析。'));
        old.status.className = 'ed-status';
        old.status.textContent = '';
        old.lastData = null;
      }
      return existing;
    }

    var root = el('div', 'ed-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, disposed: false, lastData: null,
      contentInput: null, sourceInput: null, genBtn: null, exampleBtn: null,
      status: null, result: null
    };

    var head = el('div', 'ed-head');
    head.appendChild(el('b', 'ed-title', '多源电子数据解析（话单 / 账单 / 聊天记录 / 行踪 · 大模型可疑点）'));
    head.appendChild(el('span', 'ed-sub', '纯规则解析为归一记录 + 确定性统计 + 大模型分析；record_ids 逐字校验真实记录'));
    var btnClear = el('button', 'ed-btn', '清空');
    btnClear.type = 'button';
    head.appendChild(btnClear);
    root.appendChild(head);

    var row = el('div', 'ed-row');
    var sourceInput = document.createElement('input');
    sourceInput.type = 'text';
    sourceInput.className = 'ed-input';
    sourceInput.placeholder = '来源（可选，如：话单 / 银行流水 / 聊天记录 / 行踪）';
    var exampleBtn = el('button', 'ed-btn', '填入示例（话单）');
    exampleBtn.type = 'button';
    var genBtn = el('button', 'ed-btn primary', '分析');
    genBtn.type = 'button';
    row.appendChild(sourceInput);
    row.appendChild(exampleBtn);
    row.appendChild(genBtn);
    root.appendChild(row);

    var contentInput = document.createElement('textarea');
    contentInput.className = 'ed-textarea';
    contentInput.placeholder = '在此粘贴待分析的电子数据内容：支持 CSV（话单/银行流水，首行表头）、JSON（records 数组或对象数组）或纯文本行（如“张三 13800138000 2026-12-20 21:00 通话 5分钟”“2026-12-20 21:10 张三: 消息内容”）。程序自动识别格式，不依赖大模型解析。';
    contentInput.spellcheck = false;
    root.appendChild(contentInput);

    var status = el('div', 'ed-status');
    root.appendChild(status);

    var result = el('div', 'ed-result');
    result.appendChild(el('div', 'ed-empty', '粘贴内容后点击「分析」：先由规则解析出归一记录并做确定性统计（通话/交易/大额/夜间等），再交大模型识别可疑点并归纳人员，最后按真实记录回填可核对引用。'));
    root.appendChild(result);
    root.appendChild(el('div', 'ed-hint', REVIEW_LINE + '。'));

    st.contentInput = contentInput;
    st.sourceInput = sourceInput;
    st.genBtn = genBtn;
    st.exampleBtn = exampleBtn;
    st.status = status;
    st.result = result;

    function setBusy(b) {
      st.busy = b;
      genBtn.disabled = !!b;
      exampleBtn.disabled = !!b;
      sourceInput.disabled = !!b;
      contentInput.disabled = !!b;
    }

    function doAnalyze() {
      if (st.busy) return;
      if (!trim(contentInput.value)) {
        status.className = 'ed-status err';
        status.textContent = '请先粘贴或输入待分析的电子数据内容（可点击「填入示例（话单）」）。';
        return;
      }
      var src = trim(sourceInput.value);
      setBusy(true);
      clear(result);
      status.className = 'ed-status';
      status.textContent = '分析中…（规则解析记录 + 调用大模型识别可疑点，稍候）';
      result.appendChild(el('div', 'ed-loading', '正在解析电子数据并调用大模型分析可疑点…'));
      run({ caseId: st.caseId, source: src, content: contentInput.value, format: 'auto' }).then(function (d) {
        if (st.disposed) return;
        setBusy(false);
        if (d && d.ok) {
          st.lastData = d;
          renderResult(result, d, st.caseId);
          status.className = 'ed-status ok';
          status.textContent = '分析完成：记录 ' + d.parsed_count + ' 条（未解析 ' + d.unparsed_count + ' 行），可疑点 ' +
            d.suspicious.length + ' 条，可核对引用 ' + d.citations.length + ' 条；须人工复核。';
        } else {
          st.lastData = null;
          clear(result);
          var msg = (d && d.message) ? d.message : '电子数据分析失败';
          result.appendChild(el('div', 'ed-err', msg + (d && d.code ? '（' + d.code + '）' : '')));
          status.className = 'ed-status err';
          status.textContent = '分析失败：' + msg;
        }
      });
    }

    genBtn.onclick = doAnalyze;
    exampleBtn.onclick = function () {
      if (st.busy) return;
      contentInput.value = EXAMPLE_CSV;
      if (!trim(sourceInput.value)) sourceInput.value = '话单';
      status.className = 'ed-status';
      status.textContent = '已填入示例话单 CSV（5 条通话记录），点击「分析」查看结果。';
    };
    contentInput.onkeydown = function (ev) {
      ev = ev || (typeof event !== 'undefined' ? event : null);
      if (ev && (ev.ctrlKey || ev.metaKey) && (ev.key === 'Enter' || ev.keyCode === 13)) {
        if (ev.preventDefault) ev.preventDefault();
        doAnalyze();
      }
    };
    btnClear.onclick = function () {
      if (st.busy) return;
      st.lastData = null;
      contentInput.value = '';
      sourceInput.value = '';
      clear(result);
      result.appendChild(el('div', 'ed-empty', '已清空，请粘贴内容或点击「填入示例（话单）」后重新分析。'));
      status.className = 'ed-status';
      status.textContent = '';
    };

    root.__xzED = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    run: run,
    example: EXAMPLE_CSV,
    state: function () { return { stylesInjected: injected }; },
    _core: {
      buildPayload: buildPayload,
      normalizeResult: normalizeResult,
      normalizeRecords: normalizeRecords,
      normalizeSuspicious: normalizeSuspicious,
      normalizePersons: normalizePersons,
      normalizeCitations: normalizeCitations,
      normalizeStats: normalizeStats,
      normalizeStrings: normalizeStrings,
      normalizeRisk: normalizeRisk,
      normalizeRole: normalizeRole,
      buildMarkdown: buildMarkdown,
      safeFileName: safeFileName,
      typeLabel: typeLabel,
      typeCls: typeCls,
      riskLabel: riskLabel,
      riskCls: riskCls
    }
  };
  G.XzEdata = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
