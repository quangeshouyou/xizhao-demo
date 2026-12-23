/* innov_doccheck.js - 犀照「文书合规校验（要素/格式/日期/占位符/用语确定性 + 可选大模型审核建议）」前端面板
 * 挂载：案件详情 → window.XzDocCheck.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/doc/check'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /doc/check -> XzDocCheck（只读计算）
 *      请求/响应契约见 c_app/xz_doccheck.h
 * 展示：文种下拉（自动/起诉意见书/询问笔录/讯问笔录/案件小结/工作汇报/立案决定书/其他）、正文 textarea、
 *      可选 document_id、大模型审核开关；overall/stats 徽章、issues 列表（category/severity/message/quote/
 *      suggestion/rule 来源）、checks、summary、AI 状态与 ai_error、warnings；
 *      ai_enhanced=false 时如实显示 ai_error（绝不伪造大模型结果）；加载/错误/空态真实显示；
 *      须人工复核提示；复制 JSON / 复制 Markdown / 导出 .md。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：normalizeResult / buildPayload / toMarkdown / toJson 等挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzDocCheck && G.XzDocCheck.attachCaseDetail) return;

  var STYLE_ID = 'xzDocCheckStyle';
  var injected = false;

  var OVERALL_LABEL = { 'pass': '通过', 'needs_revision': '需修改', 'reject': '退回重审' };
  var SEV_LABEL = { high: '高', medium: '中', low: '低' };
  var CAT_LABEL = {
    placeholder: '占位符', required_element: '必备要素', date: '日期',
    wording: '用语表述', format: '格式版面', logic: '逻辑一致性', other: '其他'
  };
  var CHECK_LABEL = { t: '通过', f: '不通过', n: '待核实' };
  var DOC_TYPES = ['自动', '起诉意见书', '询问笔录', '讯问笔录', '案件小结', '工作汇报', '立案决定书', '其他'];

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }

  function numOrZero(v) {
    var n = (typeof v === 'number' && isFinite(v)) ? v : parseInt(v, 10);
    if (isNaN(n) || !isFinite(n) || n < 0) return 0;
    return Math.floor(n);
  }
  function normOverall(v) {
    var t = trim(v).toLowerCase();
    if (t === 'pass' || t === 'needs_revision' || t === 'reject') return t;
    return 'needs_revision';
  }
  function normSev(v) {
    var t = trim(v).toLowerCase();
    if (t === 'high' || t === 'medium' || t === 'low') return t;
    return 'medium';
  }
  function normCat(v) {
    var t = trim(v).toLowerCase();
    if (CAT_LABEL[t]) return t;
    return 'other';
  }
  function overallLabel(v) { return OVERALL_LABEL[normOverall(v)] || '需修改'; }
  function sevLabel(v) { return SEV_LABEL[normSev(v)] || '中'; }
  function catLabel(v) { return CAT_LABEL[normCat(v)] || '其他'; }
  function sourceLabel(s) { return trim(s).toLowerCase() === 'llm' ? '大模型' : '规则'; }

  /* 构造请求体：只携带非空字段 */
  function buildPayload(o) {
    var opts = o || {};
    var p = {};
    var cid = trim(opts.caseId || opts.case_id || '');
    if (cid) p.case_id = cid;
    var text = str(opts.text != null ? opts.text : '');
    if (trim(text)) p.text = text;
    var did = trim(opts.document_id || '');
    if (did) p.document_id = did;
    var dt = trim(opts.doc_type || '');
    if (dt && dt !== '自动') p.doc_type = dt;
    p.options = { use_ai: opts.use_ai !== false };
    return p;
  }

  /* 规范化后端响应（保持契约字段；不做任何伪造） */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, code: 'BAD_RESPONSE', message: '后端未返回有效结果。', error: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'doc_check'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '文书合规校验失败'),
        error: str(d.error || d.message || '文书合规校验失败')
      };
    }
    var st = (d.stats && typeof d.stats === 'object') ? d.stats : {};
    var out = {
      ok: true,
      tool: str(d.tool || 'doc_check'),
      case_id: str(d.case_id),
      document_id: str(d.document_id),
      doc_type: str(d.doc_type || '其他'),
      title: str(d.title),
      char_count: numOrZero(d.char_count),
      paragraph_count: numOrZero(d.paragraph_count),
      sentence_count: numOrZero(d.sentence_count),
      stats: {
        high: numOrZero(st.high),
        medium: numOrZero(st.medium),
        low: numOrZero(st.low),
        total: numOrZero(st.total)
      },
      overall: normOverall(d.overall),
      issues: [],
      checks: [],
      summary: str(d.summary),
      ai_enhanced: d.ai_enhanced === true,
      ai_error: str(d.ai_error),
      ai_summary: str(d.ai_summary),
      warnings: [],
      requires_human_review: true
    };
    var vs = isArr(d.issues) ? d.issues : [];
    for (var i = 0; i < vs.length; i++) {
      var v = vs[i];
      if (!v || typeof v !== 'object') continue;
      out.issues.push({
        id: str(v.id) || ('i' + (out.issues.length + 1)),
        category: normCat(v.category),
        severity: normSev(v.severity),
        message: str(v.message),
        quote: str(v.quote),
        suggestion: str(v.suggestion),
        rule: str(v.rule),
        source: trim(v.source).toLowerCase() === 'llm' ? 'llm' : 'rule'
      });
    }
    var cs = isArr(d.checks) ? d.checks : [];
    for (var j = 0; j < cs.length; j++) {
      var c = cs[j];
      if (!c || typeof c !== 'object') continue;
      var okv = null;
      if (c.ok === true) okv = true;
      else if (c.ok === false) okv = false;
      out.checks.push({ item: str(c.item), ok: okv, detail: str(c.detail) });
    }
    var ws = isArr(d.warnings) ? d.warnings : [];
    for (var k = 0; k < ws.length; k++) {
      if (ws[k] != null && str(ws[k])) out.warnings.push(str(ws[k]));
    }
    if (!out.stats.total) out.stats.total = out.issues.length;
    return out;
  }

  function toJson(raw) {
    var d = normalizeResult(raw);
    try { return JSON.stringify(d, null, 2); } catch (e) { return '{}'; }
  }

  function checkState(ok) {
    if (ok === true) return 't';
    if (ok === false) return 'f';
    return 'n';
  }

  function toMarkdown(raw) {
    var d = normalizeResult(raw);
    if (!d.ok) return '# 文书合规校验结果\n\n校验失败（' + d.code + '）：' + d.message + '\n';
    var L = [];
    L.push('# 文书合规校验结果');
    L.push('');
    if (d.case_id) L.push('- 案件：' + d.case_id);
    if (d.document_id) L.push('- 文书 ID：' + d.document_id);
    if (d.title) L.push('- 标题：' + d.title);
    L.push('- 文种：' + (d.doc_type || '其他'));
    L.push('- 字数/段落/句子：' + d.char_count + ' / ' + d.paragraph_count + ' / ' + d.sentence_count);
    L.push('- 结论：' + overallLabel(d.overall) + '（' + d.overall + '）');
    L.push('- 问题统计：共 ' + d.stats.total + ' 项（高 ' + d.stats.high + '、中 ' + d.stats.medium + '、低 ' + d.stats.low + '）');
    L.push('- 大模型审核：' + (d.ai_enhanced ? '已增强' : ('未增强' + (d.ai_error ? '（' + d.ai_error + '）' : ''))));
    if (d.ai_summary) L.push('- 大模型总评：' + d.ai_summary);
    L.push('- 确定性总述：' + (d.summary || '（无）'));
    if (d.warnings.length) {
      L.push('');
      L.push('## 提示');
      L.push('');
      for (var w = 0; w < d.warnings.length; w++) L.push('- ' + d.warnings[w]);
    }
    L.push('');
    L.push('## 问题项（' + d.issues.length + ' 项）');
    L.push('');
    if (!d.issues.length) {
      L.push('（未发现问题项）');
    } else {
      for (var i = 0; i < d.issues.length; i++) {
        var v = d.issues[i];
        L.push((i + 1) + '. [' + sevLabel(v.severity) + ' / ' + catLabel(v.category) + ' / ' + sourceLabel(v.source) + '] ' + (v.rule || ''));
        if (v.message) L.push('   - 说明：' + v.message);
        if (v.quote) L.push('   - 原文：' + v.quote);
        if (v.suggestion) L.push('   - 建议：' + v.suggestion);
      }
    }
    L.push('');
    L.push('## 检查项');
    L.push('');
    if (!d.checks.length) {
      L.push('（无）');
    } else {
      for (var j = 0; j < d.checks.length; j++) {
        var c = d.checks[j];
        var st = checkState(c.ok);
        L.push('- [' + CHECK_LABEL[st] + '] ' + (c.item || '（未命名项）') + (c.detail ? '：' + c.detail : ''));
      }
    }
    L.push('');
    L.push('> 本结果仅为文书合规辅助校验提示，不构成法律意见；具体条文请人工核对，须由办案人员人工复核。');
    return L.join('\n') + '\n';
  }

  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.dc-root{margin:6px 0 4px;border:1px solid rgba(20,120,110,.28);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(245,252,251,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.dc-root *{box-sizing:border-box}',
      '.dc-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.dc-title{font-size:14px;font-weight:700}',
      '.dc-sub{font-size:10.5px;color:#7a879f}',
      '.dc-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.dc-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.dc-btn:hover{border-color:rgba(20,120,110,.5);color:#0f766e;background:rgba(20,120,110,.05)}',
      '.dc-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.dc-btn.primary{background:linear-gradient(120deg,#0f766e,#14b8a6);border-color:transparent;color:#fff;font-weight:700}',
      '.dc-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.dc-ta{width:100%;min-height:110px;resize:vertical;border:1px solid rgba(23,38,74,.14);border-radius:9px;background:#fff;color:#1b2436;padding:7px 9px;font-family:inherit;font-size:12px;line-height:1.5}',
      '.dc-in{height:27px;font-size:11px;border:1px solid rgba(23,38,74,.14);border-radius:8px;background:#fff;color:#1b2436;padding:0 7px;font-family:inherit;min-width:0}',
      '.dc-in.wide{width:190px}',
      '.dc-sel{height:27px;font-size:11px;border:1px solid rgba(23,38,74,.14);border-radius:8px;background:#fff;color:#1b2436;padding:0 6px;font-family:inherit}',
      '.dc-lbl{font-size:10.5px;color:#51607a;white-space:nowrap}',
      '.dc-chip{display:inline-flex;align-items:center;gap:4px;height:26px;padding:0 9px;border:1px solid rgba(23,38,74,.14);border-radius:8px;background:#fff;font-size:11px;color:#33405a;cursor:pointer;user-select:none}',
      '.dc-chip input{margin:0;width:12px;height:12px;cursor:pointer}',
      '.dc-chip.on{border-color:rgba(20,120,110,.55);background:rgba(20,120,110,.07);color:#0f766e;font-weight:700}',
      '.dc-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.dc-status.err{color:#a32857}.dc-status.ok{color:#1e7d4f}',
      '.dc-hint{font-size:10px;color:#8b96ab}',
      '.dc-review{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.15);border:1px solid rgba(255,196,102,.45);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '.dc-results{display:flex;flex-direction:column;gap:8px}',
      '.dc-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.dc-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.dc-sec-h b{font-size:12.5px}',
      '.dc-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.dc-badge.high{background:rgba(220,38,38,.14);border-color:rgba(220,38,38,.5);color:#a32857}',
      '.dc-badge.medium{background:rgba(245,158,11,.18);border-color:rgba(245,158,11,.55);color:#92400e}',
      '.dc-badge.low{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.dc-badge.dim{background:rgba(14,165,233,.10);border-color:rgba(14,165,233,.35);color:#0b6a8a}',
      '.dc-badge.pass{background:rgba(74,222,128,.16);border-color:rgba(74,222,128,.45);color:#1e7d4f}',
      '.dc-badge.needs_revision{background:rgba(245,158,11,.2);border-color:rgba(245,158,11,.55);color:#92400e}',
      '.dc-badge.reject{background:rgba(220,38,38,.16);border-color:rgba(220,38,38,.55);color:#a32857}',
      '.dc-badge.t{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.dc-badge.f{background:rgba(220,38,38,.14);border-color:rgba(220,38,38,.5);color:#a32857}',
      '.dc-badge.n{background:rgba(148,163,184,.2);border-color:rgba(148,163,184,.45);color:#4b5563}',
      '.dc-explain{font-size:11px;color:#3d4a63;white-space:pre-wrap;word-break:break-word}',
      '.dc-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #94a3b8;border-radius:9px;background:#fff;padding:8px 10px;display:flex;flex-direction:column;gap:4px}',
      '.dc-card.high{border-left-color:#dc2626}.dc-card.medium{border-left-color:#f59e0b}.dc-card.low{border-left-color:#4ade80}',
      '.dc-quote{font-size:11px;color:#33405a;background:rgba(20,120,110,.05);border-left:2px solid rgba(20,120,110,.35);border-radius:0 6px 6px 0;padding:4px 8px;white-space:pre-wrap;word-break:break-word}',
      '.dc-meta{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.dc-notes{font-size:10.5px;color:#64748b;word-break:break-word}',
      '.dc-ck{display:flex;align-items:flex-start;gap:6px;flex-wrap:wrap;font-size:11px;padding:4px 0;border-bottom:1px dashed rgba(23,38,74,.08)}',
      '.dc-ck:last-child{border-bottom:none}',
      '.dc-ck-item{font-weight:700;color:#1b2436;white-space:nowrap}',
      '.dc-ck-detail{color:#4a5670;flex:1;min-width:150px;word-break:break-word}',
      '.dc-ai-sum{font-size:11px;color:#33405a;white-space:pre-wrap;word-break:break-word}',
      '.dc-ai-err{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.14);border-radius:7px;padding:5px 9px;word-break:break-word}',
      '.dc-warn{font-size:10.5px;color:#0b6a8a;background:rgba(14,165,233,.08);border-radius:7px;padding:5px 9px;word-break:break-word}',
      '.dc-empty{font-size:11px;color:#7a879f;padding:3px 2px}',
      '.dc-err{font-size:10.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.3);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '@media(max-width:760px){.dc-root{padding:10px}.dc-in.wide{width:100%}}'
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

  function copyText(text) {
    var s = str(text);
    if (!s) return Promise.resolve(false);
    try {
      if (typeof navigator !== 'undefined' && navigator && navigator.clipboard && navigator.clipboard.writeText) {
        return navigator.clipboard.writeText(s).then(function () { return true; }, function () { return fallbackCopy(s); });
      }
    } catch (e0) {}
    return Promise.resolve(fallbackCopy(s));
  }
  function fallbackCopy(s) {
    try {
      var ta = document.createElement('textarea');
      ta.value = s;
      ta.setAttribute('readonly', 'readonly');
      ta.style.position = 'fixed';
      ta.style.left = '-9999px';
      ta.style.top = '0';
      (document.body || document.documentElement).appendChild(ta);
      ta.select();
      var ok = false;
      try { ok = document.execCommand('copy'); } catch (e1) { ok = false; }
      if (ta.parentNode) ta.parentNode.removeChild(ta);
      return !!ok;
    } catch (e2) { return false; }
  }
  function downloadText(filename, text) {
    try {
      var blob = new Blob([text], { type: 'text/markdown;charset=utf-8' });
      var url = (typeof URL !== 'undefined' && URL.createObjectURL) ? URL.createObjectURL(blob) : '';
      if (!url) return false;
      var a = document.createElement('a');
      a.href = url;
      a.download = filename;
      a.style.display = 'none';
      (document.body || document.documentElement).appendChild(a);
      a.click();
      if (a.parentNode) a.parentNode.removeChild(a);
      setTimeout(function () { try { URL.revokeObjectURL(url); } catch (e0) {} }, 2000);
      return true;
    } catch (e1) { return false; }
  }
  function safeFileName(s) {
    return str(s).replace(/[^0-9A-Za-z_\-]+/g, '_').slice(0, 40) || 'doc_check';
  }

  /* 调用后端校验：POST /doc/check；payload 可为对象或已序列化字符串 */
  function run(payload) {
    return new Promise(function (resolve, reject) {
      var body;
      try {
        if (typeof payload === 'string') body = payload;
        else body = JSON.stringify(buildPayload(payload));
      } catch (e0) { reject(new Error('请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)))); return; }
      var url = String(apiBase()).replace(/\/+$/, '') + '/doc/check';
      if (typeof fetch === 'function') {
        fetch(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: body })
          .then(function (res) {
            return res.text().then(function (txt) {
              var o = null;
              try { o = JSON.parse(txt); } catch (e1) { o = null; }
              if (!res.ok) {
                var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
                reject(new Error('HTTP ' + res.status + '：' + msg));
                return;
              }
              if (!o || typeof o !== 'object') { reject(new Error('后端返回不是合法 JSON：' + clip(txt, 200))); return; }
              resolve(o);
            });
          })
          .catch(function (err) {
            reject(new Error('请求失败：' + (err && err.message ? err.message : String(err))));
          });
      } else {
        try {
          var xhr = new XMLHttpRequest();
          xhr.open('POST', url, true);
          xhr.setRequestHeader('Content-Type', 'application/json');
          xhr.onreadystatechange = function () {
            if (xhr.readyState !== 4) return;
            var txt = xhr.responseText || '';
            var o = null;
            try { o = JSON.parse(txt); } catch (e2) { o = null; }
            if (xhr.status < 200 || xhr.status >= 300) {
              var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
              reject(new Error('HTTP ' + xhr.status + '：' + msg));
              return;
            }
            if (!o || typeof o !== 'object') { reject(new Error('后端返回不是合法 JSON：' + clip(txt, 200))); return; }
            resolve(o);
          };
          xhr.onerror = function () { reject(new Error('网络错误：无法连接 ' + url)); };
          xhr.send(body);
        } catch (e3) {
          reject(new Error('请求失败：' + (e3 && e3.message ? e3.message : String(e3))));
        }
      }
    });
  }

  function renderResult(container, raw) {
    clear(container);
    var d = normalizeResult(raw);
    if (!d.ok) {
      container.appendChild(el('div', 'dc-err', '校验失败：' + d.message + (d.code ? ('（' + d.code + '）') : '')));
      return;
    }
    container.appendChild(el('div', 'dc-review',
      '以下为文书合规辅助校验提示（确定性规则 + 可选大模型审核建议），不构成法律意见，不替代法制审核；具体条文请人工核对，须由办案人员人工复核。'));

    /* 总览 */
    var secO = el('div', 'dc-sec');
    var oh = el('div', 'dc-sec-h');
    oh.appendChild(el('b', '', '校验总览'));
    oh.appendChild(el('span', 'dc-badge ' + d.overall, '结论：' + overallLabel(d.overall)));
    oh.appendChild(el('span', 'dc-badge high', '高 ' + d.stats.high));
    oh.appendChild(el('span', 'dc-badge medium', '中 ' + d.stats.medium));
    oh.appendChild(el('span', 'dc-badge low', '低 ' + d.stats.low));
    oh.appendChild(el('span', 'dc-badge dim', '共 ' + d.stats.total + ' 项'));
    oh.appendChild(el('span', 'dc-badge ' + (d.ai_enhanced ? 'pass' : 'n'), d.ai_enhanced ? '大模型已增强' : '大模型未增强'));
    secO.appendChild(oh);
    var meta = [];
    if (d.case_id) meta.push('案件：' + d.case_id);
    if (d.document_id) meta.push('文书 ID：' + d.document_id);
    if (d.title) meta.push('标题：' + d.title);
    meta.push('文种：' + (d.doc_type || '其他'));
    meta.push('字数/段落/句子：' + d.char_count + ' / ' + d.paragraph_count + ' / ' + d.sentence_count);
    secO.appendChild(el('div', 'dc-meta', meta.join('；')));
    if (d.summary) secO.appendChild(el('div', 'dc-explain', d.summary));
    if (d.warnings.length) {
      for (var w = 0; w < d.warnings.length; w++) secO.appendChild(el('div', 'dc-warn', '提示：' + d.warnings[w]));
    }
    container.appendChild(secO);

    /* 大模型审核 */
    var secA = el('div', 'dc-sec');
    var ah = el('div', 'dc-sec-h');
    ah.appendChild(el('b', '', '大模型审核建议'));
    if (d.ai_enhanced) ah.appendChild(el('span', 'dc-badge pass', '已增强'));
    else ah.appendChild(el('span', 'dc-badge n', '未增强'));
    secA.appendChild(ah);
    if (d.ai_enhanced) {
      if (d.ai_summary) secA.appendChild(el('div', 'dc-ai-sum', d.ai_summary + '（仅辅助，不构成法律意见）'));
      else secA.appendChild(el('div', 'dc-empty', '模型未给出总体评价。'));
    } else if (d.ai_error) {
      secA.appendChild(el('div', 'dc-ai-err', '未获得大模型审核建议：' + d.ai_error + '（不伪造大模型结论，以下确定性规则结果仍可用）'));
    } else {
      secA.appendChild(el('div', 'dc-empty', '未启用大模型审核，仅显示确定性规则结果。'));
    }
    container.appendChild(secA);

    /* 问题项 */
    var secV = el('div', 'dc-sec');
    secV.appendChild(el('b', 'dc-sec-h', '问题项（' + d.issues.length + ' 项）'));
    if (!d.issues.length) {
      secV.appendChild(el('div', 'dc-empty', '未发现确定性规则问题项（已启用的大模型审核亦未提出经逐字核验的问题；仍须人工复核全文）。'));
    }
    for (var i = 0; i < d.issues.length; i++) {
      (function (v) {
        var card = el('div', 'dc-card ' + v.severity);
        var row = el('div', 'dc-row');
        row.appendChild(el('span', 'dc-badge ' + v.severity, '严重度：' + sevLabel(v.severity)));
        row.appendChild(el('span', 'dc-badge dim', catLabel(v.category)));
        row.appendChild(el('span', 'dc-badge', '来源：' + sourceLabel(v.source)));
        row.appendChild(el('span', 'dc-notes', v.id + (v.rule ? (' · ' + v.rule) : '')));
        card.appendChild(row);
        if (v.message) card.appendChild(el('div', 'dc-meta', '说明：' + v.message));
        if (v.quote) card.appendChild(el('div', 'dc-quote', '原文：“' + v.quote + '”'));
        if (v.suggestion) card.appendChild(el('div', 'dc-meta', '建议：' + v.suggestion));
        secV.appendChild(card);
      })(d.issues[i]);
    }
    container.appendChild(secV);

    /* 检查项 */
    var secC = el('div', 'dc-sec');
    secC.appendChild(el('b', 'dc-sec-h', '检查项'));
    if (!d.checks.length) {
      secC.appendChild(el('div', 'dc-empty', '（无检查项）'));
    }
    for (var j = 0; j < d.checks.length; j++) {
      var c = d.checks[j];
      var st = checkState(c.ok);
      var line = el('div', 'dc-ck');
      line.appendChild(el('span', 'dc-badge ' + st, CHECK_LABEL[st]));
      line.appendChild(el('span', 'dc-ck-item', c.item || '（未命名项）'));
      line.appendChild(el('span', 'dc-ck-detail', c.detail || ''));
      secC.appendChild(line);
    }
    container.appendChild(secC);

    /* 导出按钮 */
    var erow = el('div', 'dc-row');
    var btnMd = el('button', 'dc-btn mini', '复制 Markdown');
    btnMd.type = 'button';
    btnMd.onclick = function () {
      copyText(toMarkdown(raw)).then(function (ok) {
        btnMd.textContent = ok ? '已复制 Markdown' : '复制失败，请手动选择';
        if (ok) setTimeout(function () { try { btnMd.textContent = '复制 Markdown'; } catch (e0) {} }, 1800);
      });
    };
    var btnExport = el('button', 'dc-btn mini', '导出 .md');
    btnExport.type = 'button';
    btnExport.onclick = function () {
      var ok = downloadText('doc_check_' + safeFileName(d.case_id || d.document_id || 'doc') + '.md', toMarkdown(raw));
      if (!ok) {
        btnExport.textContent = '导出失败';
        setTimeout(function () { try { btnExport.textContent = '导出 .md'; } catch (e1) {} }, 1800);
      }
    };
    var btnJson = el('button', 'dc-btn mini', '复制 JSON');
    btnJson.type = 'button';
    btnJson.onclick = function () {
      copyText(toJson(raw)).then(function (ok) {
        btnJson.textContent = ok ? '已复制 JSON' : '复制失败，请手动选择';
        if (ok) setTimeout(function () { try { btnJson.textContent = '复制 JSON'; } catch (e2) {} }, 1800);
      });
    };
    erow.appendChild(btnMd);
    erow.appendChild(btnExport);
    erow.appendChild(btnJson);
    container.appendChild(erow);
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.dc-root') : null;
    if (existing && existing.__xzDC) {
      var old = existing.__xzDC;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
      }
      return existing;
    }

    var root = el('div', 'dc-root');
    root.setAttribute('data-case', cid);
    var st = { caseId: cid, root: root, busy: false, disposed: false };

    var head = el('div', 'dc-head');
    head.appendChild(el('b', 'dc-title', '文书合规校验'));
    head.appendChild(el('span', 'dc-sub', '文书要素/格式/日期/占位符/用语确定性规则 + 可选大模型审核建议（引用原文逐字校验，不编造法条）'));
    root.appendChild(head);

    /* 文种 + 库内文书 ID */
    var r0 = el('div', 'dc-row');
    r0.appendChild(el('span', 'dc-lbl', '文书类型：'));
    var selType = el('select', 'dc-sel');
    for (var ti = 0; ti < DOC_TYPES.length; ti++) {
      var opt = el('option', '', DOC_TYPES[ti]);
      opt.value = DOC_TYPES[ti] === '自动' ? '' : DOC_TYPES[ti];
      selType.appendChild(opt);
    }
    r0.appendChild(selType);
    r0.appendChild(el('span', 'dc-lbl', '或库内文书 ID：'));
    var inDoc = el('input', 'dc-in wide');
    inDoc.type = 'text';
    inDoc.setAttribute('placeholder', '可选：documents.id（正文留空时读取）');
    r0.appendChild(inDoc);
    root.appendChild(r0);

    /* 正文 */
    var ta = el('textarea', 'dc-ta');
    ta.setAttribute('placeholder', '粘贴或输入文书正文（与库内文书 ID 二选一；同时提供时正文以本框为准）');
    root.appendChild(ta);

    /* 选项 + 操作 */
    var r1 = el('div', 'dc-row');
    var chip = el('label', 'dc-chip on');
    var cbAi = document.createElement('input');
    cbAi.type = 'checkbox';
    cbAi.checked = true;
    cbAi.onchange = function () {
      chip.className = cbAi.checked ? 'dc-chip on' : 'dc-chip';
    };
    chip.appendChild(cbAi);
    chip.appendChild(el('span', '', '大模型审核建议'));
    r1.appendChild(chip);
    var btnRun = el('button', 'dc-btn primary', '检查');
    btnRun.type = 'button';
    var btnClear = el('button', 'dc-btn', '清空');
    btnClear.type = 'button';
    r1.appendChild(btnRun);
    r1.appendChild(btnClear);
    root.appendChild(r1);

    var status = el('div', 'dc-status');
    root.appendChild(status);
    root.appendChild(el('div', 'dc-hint',
      '只读计算（不写库、不写文件）；规则为保守阈值校验，可能漏报/误报；大模型未配置或失败时如实提示并仅返回规则结果；结果须人工复核，不构成法律意见。'));

    var result = el('div', 'dc-results');
    root.appendChild(result);

    function collect() {
      return {
        caseId: st.caseId,
        text: ta.value,
        document_id: inDoc.value,
        doc_type: selType.value === '' ? '' : selType.value,
        use_ai: cbAi.checked
      };
    }

    function doRun() {
      if (st.busy) return;
      var o = collect();
      var payload = buildPayload(o);
      st.busy = true;
      btnRun.disabled = true;
      btnRun.textContent = '检查中…';
      status.className = 'dc-status';
      status.textContent = cbAi.checked
        ? '正在执行确定性规则校验并调用大模型审核，请稍候…（可能需要数十秒）'
        : '正在执行确定性规则校验…';
      run(payload).then(function (d) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '检查';
        renderResult(result, d);
        if (d && d.ok !== false) {
          var dd = normalizeResult(d);
          status.className = 'dc-status ok';
          status.textContent = '校验完成：结论 ' + overallLabel(dd.overall) + '，共 ' +
            dd.stats.total + ' 项问题（高 ' + dd.stats.high + '、中 ' + dd.stats.medium + '、低 ' + dd.stats.low + '）' +
            (dd.ai_enhanced ? '；大模型审核已增强' : '；大模型审核未增强') + '（须人工复核）。';
        } else {
          status.className = 'dc-status err';
          status.textContent = '校验失败：' + String((d && (d.message || d.error)) || '后端返回 ok=false');
        }
      }).catch(function (err) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '检查';
        status.className = 'dc-status err';
        status.textContent = '校验失败：' + (err && err.message ? err.message : String(err));
        clear(result);
        result.appendChild(el('div', 'dc-err', '后端不可用或返回异常：' + (err && err.message ? err.message : String(err))));
      });
    }

    btnRun.onclick = doRun;
    btnClear.onclick = function () {
      if (st.busy) return;
      ta.value = '';
      inDoc.value = '';
      selType.value = '';
      cbAi.checked = true;
      chip.className = 'dc-chip on';
      clear(result);
      status.className = 'dc-status';
      status.textContent = '';
    };

    root.__xzDC = st;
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
      normalizeResult: normalizeResult,
      buildPayload: buildPayload,
      toMarkdown: toMarkdown,
      toJson: toJson,
      overallLabel: overallLabel,
      sevLabel: sevLabel,
      catLabel: catLabel,
      sourceLabel: sourceLabel,
      checkState: checkState,
      safeFileName: safeFileName,
      OVERALL_LABEL: OVERALL_LABEL,
      SEV_LABEL: SEV_LABEL,
      CAT_LABEL: CAT_LABEL,
      DOC_TYPES: DOC_TYPES
    }
  };
  G.XzDocCheck = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
