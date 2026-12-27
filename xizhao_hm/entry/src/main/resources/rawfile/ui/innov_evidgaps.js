/* innov_evidgaps.js - 犀照「待补证据清单（大模型 · 真实数据引用）」前端面板
 * 挂载：案件详情 → window.XzEvidGaps.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/evidence/gaps'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /evidence/gaps -> XzEvidGaps（只读计算）
 *      请求 { case_id, focus? }；响应见 c_app/xz_evidgaps.h
 * 全局接口：window.XzEvidGaps = { attachCaseDetail(box, caseId), run(payload), _core }
 * 展示：现有证据归纳（have_summary + have 卡片带 refs）、待补证据清单（优先级徽章、
 *       类别徽章、应取证据、理由、依据、取证建议、related_refs）、notes、summary、
 *       citations（类型/标题/摘要/ref_id）、「需人工复核」提示；
 *       提供「生成 / 清空 / 复制 JSON / 复制 Markdown / 导出 .md」；
 *       错误如实展示后端 message；加载/空态真实显示。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：buildPayload / normalizeResult / normalizeGaps / normalizeHave / normalizeNotes /
 *         normalizeCitations / normalizeRefs / normalizePriority / buildMarkdown /
 *         safeFileName 挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzEvidGaps && G.XzEvidGaps.attachCaseDetail) return;

  var STYLE_ID = 'xzEvidGapsStyle';
  var injected = false;
  var TYPE_LABEL = {
    case: '案件', evidence: '证据', evidence_item: '证物项', document: '文书', deadline: '期限',
    measure: '强制措施', clue: '线索', issue: '问题', memory: '记忆', conflict: '矛盾',
    event: '事件', world: '现场世界', person: '人员', property: '财物'
  };
  var TYPE_CLS = {
    case: 'info', evidence: 'ok', evidence_item: 'ok', document: 'warn', deadline: 'err',
    measure: 'err', clue: 'warn', issue: 'err', memory: 'muted', conflict: 'err',
    event: 'info', world: 'info', person: 'info', property: 'warn'
  };
  var PRIORITY_LABEL = { high: '高优先级', medium: '中优先级', low: '低优先级' };
  var PRIORITY_CLS = { high: 'err', medium: 'warn', low: 'ok' };
  var MAX_GAPS = 8;
  var MAX_HAVE = 8;
  var MAX_NOTES = 6;
  var MAX_CITS = 100;
  var REVIEW_LINE = '本清单为 AI 辅助生成，仅作办案辅助，须人工复核（取证标准以现行法律和办案规范为准）';

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }

  function typeLabel(t) {
    var k = str(t);
    return TYPE_LABEL[k] ? TYPE_LABEL[k] : (k || '条目');
  }
  function typeCls(t) {
    var k = str(t);
    return TYPE_CLS[k] || 'muted';
  }
  function normalizePriority(p) {
    var k = trim(p).toLowerCase();
    if (k === 'high' || k === 'urgent') return 'high';
    if (k === 'low') return 'low';
    return 'medium';
  }
  function priorityLabel(p) {
    var k = normalizePriority(p);
    return PRIORITY_LABEL[k] || k;
  }
  function priorityCls(p) {
    var k = normalizePriority(p);
    return PRIORITY_CLS[k] || 'muted';
  }

  /* refs 规范化：只保留非空字符串、去重、最多 maxRefs 个 */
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

  /* have 数组规范化：{text, refs[]}；空 text 丢弃；refs 去重（后端已过滤候选池） */
  function normalizeHave(raw, maxN) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var it = arr[i];
      if (!it || typeof it !== 'object') continue;
      var text = trim(it.text);
      if (!text) continue;
      out.push({ text: text, refs: normalizeRefs(it.refs, 6) });
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  /* gaps 数组规范化：{id,evidence_needed,category,reason,priority,basis,how_to_collect,related_refs[]}
   * evidence_needed 为空的丢弃；related_refs 可为空数组（不编造引用） */
  function normalizeGaps(raw, maxN) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var it = arr[i];
      if (!it || typeof it !== 'object') continue;
      var needed = trim(it.evidence_needed);
      if (!needed) continue;
      out.push({
        id: trim(it.id) || ('gap_' + (out.length + 1)),
        evidence_needed: needed,
        category: trim(it.category) || '其他',
        reason: trim(it.reason),
        priority: normalizePriority(it.priority),
        basis: trim(it.basis),
        how_to_collect: trim(it.how_to_collect),
        related_refs: normalizeRefs(it.related_refs, 6)
      });
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  function normalizeNotes(raw, maxN) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var v = trim(arr[i]);
      if (!v) continue;
      out.push(v);
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  /* citations 规范化：保持契约；按 ref_id 去重；type/title/snippet 来自后端真实候选回填 */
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

  /* 构造请求体：{case_id, focus?}（focus 为空时省略） */
  function buildPayload(opts) {
    opts = opts || {};
    var cid = trim(opts.caseId != null ? opts.caseId : opts.case_id);
    var focus = trim(opts.focus);
    var payload = { case_id: cid };
    if (focus) payload.focus = clip(focus, 200);
    return payload;
  }

  /* 规范化后端响应（缺省字段补安全默认值，不做任何伪造） */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'evidence_gaps', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'evidence_gaps'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '待补证据清单生成失败')
      };
    }
    return {
      ok: true,
      tool: str(d.tool || 'evidence_gaps'),
      case_id: str(d.case_id),
      case_type: str(d.case_type),
      existing_count: typeof d.existing_count === 'number' ? d.existing_count : 0,
      gaps: normalizeGaps(d.gaps, MAX_GAPS),
      have: normalizeHave(d.have, MAX_HAVE),
      have_summary: str(d.have_summary),
      notes: normalizeNotes(d.notes, MAX_NOTES),
      summary: str(d.summary),
      citations: normalizeCitations(d.citations),
      candidate_count: typeof d.candidate_count === 'number' ? d.candidate_count : 0,
      requires_human_review: d.requires_human_review !== false
    };
  }

  /* 由结构化字段拼 Markdown（导出/复制兜底，与后端字段契约一致） */
  function buildMarkdown(data) {
    data = data || {};
    var lines = [];
    var i, it, refTxt;
    lines.push('# 待补证据清单' + (trim(data.case_id) ? '（' + trim(data.case_id) + '）' : ''));
    lines.push('');
    if (trim(data.have_summary)) {
      lines.push('## 现有证据归纳');
      lines.push(trim(data.have_summary));
      lines.push('');
    }
    var have = normalizeHave(data.have, MAX_HAVE);
    if (have.length) {
      lines.push('### 已有证据要点');
      for (i = 0; i < have.length; i++) {
        it = have[i];
        refTxt = '';
        for (var a = 0; a < it.refs.length; a++) refTxt += ' [' + it.refs[a] + ']';
        lines.push('- ' + it.text + refTxt);
      }
      lines.push('');
    }
    lines.push('## 待补证据清单');
    var gaps = normalizeGaps(data.gaps, MAX_GAPS);
    if (!gaps.length) lines.push('- （无：模型未列出待补证据）');
    for (i = 0; i < gaps.length; i++) {
      it = gaps[i];
      refTxt = '';
      for (var b = 0; b < it.related_refs.length; b++) refTxt += ' [' + it.related_refs[b] + ']';
      lines.push('### ' + (i + 1) + '. ' + it.evidence_needed);
      lines.push('- 优先级：' + normalizePriority(it.priority) + ' / 类别：' + it.category);
      if (it.reason) lines.push('- 理由：' + it.reason);
      if (it.basis) lines.push('- 依据：' + it.basis);
      if (it.how_to_collect) lines.push('- 取证建议：' + it.how_to_collect);
      lines.push('- 相关引用：' + (refTxt ? refTxt.replace(/^ /, '') : '（无）'));
      lines.push('');
    }
    var notes = normalizeNotes(data.notes, MAX_NOTES);
    if (notes.length) {
      lines.push('## 说明');
      for (i = 0; i < notes.length; i++) lines.push('- ' + notes[i]);
      lines.push('');
    }
    if (trim(data.summary)) {
      lines.push('## 一句话结论');
      lines.push(trim(data.summary));
      lines.push('');
    }
    lines.push('## 引用');
    var cits = normalizeCitations(data.citations);
    if (!cits.length) lines.push('- （无）');
    for (i = 0; i < cits.length; i++) {
      var ct = cits[i];
      lines.push('- [' + ct.type + '] ' + ct.title + '（' + ct.ref_id + '）' + (ct.snippet ? '：' + ct.snippet : ''));
    }
    lines.push('');
    lines.push('> ' + REVIEW_LINE);
    lines.push('');
    return lines.join('\n');
  }

  /* 安全文件名：待补证据清单_<caseId>_<YYYYMMDD_HHMM>.md */
  function safeFileName(caseId) {
    var s = String(caseId || 'case').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'case';
    if (s.length > 40) s = s.slice(0, 40);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '待补证据清单_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) +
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
      '.eg-root{margin:6px 0 4px;border:1px solid rgba(13,148,136,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(240,253,250,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.eg-root *{box-sizing:border-box}',
      '.eg-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.eg-title{font-size:14px;font-weight:700}',
      '.eg-sub{font-size:10.5px;color:#7a879f}',
      '.eg-head .eg-btn{margin-left:auto}',
      '.eg-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.eg-input{flex:1 1 240px;min-width:160px;height:32px;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:12px;padding:0 9px;outline:none}',
      '.eg-input:focus{border-color:rgba(13,148,136,.7);box-shadow:0 0 0 2px rgba(13,148,136,.12)}',
      '.eg-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.eg-btn:hover{border-color:rgba(13,148,136,.6);color:#0f766e;background:rgba(13,148,136,.06)}',
      '.eg-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.eg-btn.primary{background:linear-gradient(120deg,#0d9488,#14b8a6);border-color:transparent;color:#fff;font-weight:700}',
      '.eg-btn.mini{height:26px;font-size:11px;padding:0 9px}',
      '.eg-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.eg-status.err{color:#a32857}.eg-status.ok{color:#1e7d4f}',
      '.eg-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.eg-review{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.eg-body{display:flex;flex-direction:column;gap:8px}',
      '.eg-summary{font-size:11px;color:#0f766e;background:rgba(13,148,136,.07);border:1px solid rgba(13,148,136,.22);border-radius:8px;padding:4px 8px;word-break:break-word}',
      '.eg-havesum{font-size:12px;color:#33405a;white-space:pre-wrap;word-break:break-word}',
      '.eg-sec{display:flex;flex-direction:column;gap:5px}',
      '.eg-sec-h{font-size:11px;font-weight:700;color:#44506a}',
      '.eg-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #14b8a6;border-radius:8px;background:#fbfefd;padding:6px 8px;display:flex;flex-direction:column;gap:4px}',
      '.eg-card.prio-high{border-left-color:#ef4444;background:#fffafa}',
      '.eg-card.prio-medium{border-left-color:#f59e0b;background:#fffdf7}',
      '.eg-card.prio-low{border-left-color:#22c55e;background:#f7fef9}',
      '.eg-card-text{font-size:12px;font-weight:600;word-break:break-word}',
      '.eg-card-line{font-size:11.5px;color:#33405a;word-break:break-word;white-space:pre-wrap}',
      '.eg-card-k{font-weight:700;color:#44506a}',
      '.eg-refs{display:flex;gap:4px;flex-wrap:wrap}',
      '.eg-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(13,148,136,.08);border:1px solid rgba(13,148,136,.22);color:#0f766e;word-break:break-all}',
      '.eg-list{margin:0;padding-left:18px;display:flex;flex-direction:column;gap:3px;font-size:12px}',
      '.eg-list li{word-break:break-word}',
      '.eg-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.eg-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.eg-badge.info{background:rgba(13,148,136,.12);border-color:rgba(13,148,136,.4);color:#0f766e}',
      '.eg-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.eg-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.eg-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.eg-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.eg-cits{display:flex;flex-direction:column;gap:5px}',
      '.eg-cit{border:1px solid rgba(23,38,74,.08);border-left:3px solid #14b8a6;border-radius:8px;background:#fbfefd;padding:6px 8px;display:flex;flex-direction:column;gap:3px}',
      '.eg-cit-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.eg-cit-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.eg-cit-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.eg-cit-snip{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.eg-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.eg-tip{font-size:10.5px;color:#4a5670}',
      '.eg-hint{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px}',
      '.eg-loading{font-size:11px;color:#0f766e}',
      '.eg-err{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
      '@media(max-width:760px){.eg-root{padding:10px}}'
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

  /* 调用后端待补证据清单接口：POST /evidence/gaps；返回 Promise<规范化结果对象>（不 reject，错误转 ok:false） */
  function run(payload) {
    return new Promise(function (resolve) {
      var bodyObj = buildPayload(payload || {});
      if (!bodyObj.case_id) {
        resolve({ ok: false, tool: 'evidence_gaps', code: 'BAD_REQUEST', message: '尚未绑定案件：请传入 case_id（或先 attachCaseDetail(box, caseId)）' });
        return;
      }
      var url = String(apiBase()).replace(/\/+$/, '') + '/evidence/gaps';
      var body;
      try { body = JSON.stringify(bodyObj); }
      catch (e0) {
        resolve({ ok: false, tool: 'evidence_gaps', code: 'BAD_REQUEST', message: '请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)) });
        return;
      }
      function finishHttp(status, okHttp, txt) {
        var o = null;
        try { o = txt ? JSON.parse(txt) : null; } catch (e1) { o = null; }
        if (!okHttp) {
          var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
          resolve({ ok: false, tool: 'evidence_gaps', code: 'HTTP_' + status, message: 'HTTP ' + status + '：' + msg });
          return;
        }
        if (!o || typeof o !== 'object') {
          resolve({ ok: false, tool: 'evidence_gaps', code: 'BAD_RESPONSE', message: '后端返回不是合法 JSON：' + clip(txt, 200) });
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
            resolve({ ok: false, tool: 'evidence_gaps', code: 'NETWORK', message: '请求失败：' + (err && err.message ? err.message : String(err)) });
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
            resolve({ ok: false, tool: 'evidence_gaps', code: 'NETWORK', message: '网络错误：无法连接 ' + url });
          };
          xhr.send(body);
        } catch (e3) {
          resolve({ ok: false, tool: 'evidence_gaps', code: 'NETWORK', message: '请求失败：' + (e3 && e3.message ? e3.message : String(e3)) });
        }
      }
    });
  }

  /* ================= 面板渲染 ================= */
  function renderRefTags(container, refs) {
    var box = el('div', 'eg-refs');
    for (var i = 0; i < refs.length; i++) box.appendChild(el('span', 'eg-ref', refs[i]));
    container.appendChild(box);
  }

  function renderHave(box, d) {
    var wrap = el('div', 'eg-sec');
    wrap.appendChild(el('div', 'eg-sec-h', '现有证据归纳'));
    wrap.appendChild(el('div', 'eg-havesum', d.have_summary || '（模型未返回现有证据总体归纳）'));
    if (!d.have.length) {
      wrap.appendChild(el('div', 'eg-empty', '模型未给出可追溯到本案候选数据的已有证据要点（无有效引用的条目已按规则丢弃）。'));
    } else {
      for (var i = 0; i < d.have.length; i++) {
        var card = el('div', 'eg-card');
        card.appendChild(el('div', 'eg-card-line', d.have[i].text));
        if (d.have[i].refs && d.have[i].refs.length) renderRefTags(card, d.have[i].refs);
        wrap.appendChild(card);
      }
    }
    box.appendChild(wrap);
  }

  function renderGaps(box, gaps) {
    var wrap = el('div', 'eg-sec');
    wrap.appendChild(el('div', 'eg-sec-h', '待补证据清单（' + gaps.length + ' 条）'));
    if (!gaps.length) {
      wrap.appendChild(el('div', 'eg-empty', '模型未列出待补证据（当前候选数据可能不足以判断缺口）。'));
      box.appendChild(wrap);
      return;
    }
    for (var i = 0; i < gaps.length; i++) {
      var g = gaps[i];
      var card = el('div', 'eg-card prio-' + g.priority);
      var top = el('div', 'eg-badges');
      top.appendChild(el('span', 'eg-badge ' + priorityCls(g.priority), priorityLabel(g.priority)));
      top.appendChild(el('span', 'eg-badge info', g.category));
      top.appendChild(el('span', 'eg-badge muted', g.id));
      card.appendChild(top);
      card.appendChild(el('div', 'eg-card-text', g.evidence_needed));
      if (g.reason) {
        var r = el('div', 'eg-card-line');
        r.appendChild(el('span', 'eg-card-k', '理由：'));
        r.appendChild(document.createTextNode(g.reason));
        card.appendChild(r);
      }
      if (g.basis) {
        var b = el('div', 'eg-card-line');
        b.appendChild(el('span', 'eg-card-k', '依据：'));
        b.appendChild(document.createTextNode(g.basis));
        card.appendChild(b);
      }
      if (g.how_to_collect) {
        var h = el('div', 'eg-card-line');
        h.appendChild(el('span', 'eg-card-k', '取证建议：'));
        h.appendChild(document.createTextNode(g.how_to_collect));
        card.appendChild(h);
      }
      if (g.related_refs.length) {
        var rr = el('div', 'eg-card-line');
        rr.appendChild(el('span', 'eg-card-k', '相关引用：'));
        card.appendChild(rr);
        renderRefTags(card, g.related_refs);
      } else {
        card.appendChild(el('div', 'eg-card-line', '相关引用：（无，未在现有候选中找到直接对应条目）'));
      }
      wrap.appendChild(card);
    }
    box.appendChild(wrap);
  }

  function renderCitations(box, cits) {
    var wrap = el('div', 'eg-sec');
    wrap.appendChild(el('div', 'eg-sec-h', '引用（' + cits.length + ' 条，ref_id 均来自本案真实候选数据）'));
    if (!cits.length) {
      wrap.appendChild(el('div', 'eg-empty', '无引用：模型未给出可追溯到本案候选数据的条目。'));
    } else {
      var list = el('div', 'eg-cits');
      for (var i = 0; i < cits.length; i++) {
        (function (c) {
          var card = el('div', 'eg-cit');
          var top = el('div', 'eg-cit-top');
          top.appendChild(el('span', 'eg-badge ' + typeCls(c.type), typeLabel(c.type)));
          top.appendChild(el('span', 'eg-cit-title', c.title));
          card.appendChild(top);
          card.appendChild(el('div', 'eg-cit-ref', c.ref_id));
          if (c.snippet) card.appendChild(el('div', 'eg-cit-snip', c.snippet));
          list.appendChild(card);
        })(cits[i]);
      }
      wrap.appendChild(list);
    }
    box.appendChild(wrap);
  }

  function renderResult(box, d, caseId) {
    clear(box);
    var md = buildMarkdown(d);

    /* 醒目的「需人工复核」提示 */
    box.appendChild(el('div', 'eg-review',
      '需人工复核：本清单由大模型基于本案真实数据生成（现有证据 ' + (d.existing_count || 0) + ' 条，候选 ' +
      (d.candidate_count || 0) + ' 条，引用 ' + (d.citations ? d.citations.length : 0) +
      ' 条），ref_id 可回库核对；取证标准以现行法律和办案规范为准，仅作办案辅助，须办案人员逐条核对，不得直接作为结论。'));

    var body = el('div', 'eg-body');

    var badges = el('div', 'eg-badges');
    badges.appendChild(el('span', 'eg-badge info', 'tool=' + (d.tool || 'evidence_gaps')));
    if (d.case_type) badges.appendChild(el('span', 'eg-badge muted', '类型 ' + d.case_type));
    badges.appendChild(el('span', 'eg-badge muted', '现有证据 ' + (d.existing_count || 0) + ' 条'));
    badges.appendChild(el('span', 'eg-badge muted', '候选 ' + (d.candidate_count || 0) + ' 条'));
    badges.appendChild(el('span', 'eg-badge ok', '引用 ' + d.citations.length + ' 条'));
    if (d.requires_human_review) badges.appendChild(el('span', 'eg-badge warn', '需人工复核'));
    body.appendChild(badges);

    if (d.summary) body.appendChild(el('div', 'eg-summary', '一句话结论：' + d.summary));

    renderHave(body, d);
    renderGaps(body, d.gaps);

    if (d.notes.length) {
      var secN = el('div', 'eg-sec');
      secN.appendChild(el('div', 'eg-sec-h', '说明（' + d.notes.length + ' 条）'));
      var ul = el('ul', 'eg-list');
      for (var i = 0; i < d.notes.length; i++) ul.appendChild(el('li', '', d.notes[i]));
      secN.appendChild(ul);
      body.appendChild(secN);
    }

    renderCitations(body, d.citations);

    /* 复制 JSON / 复制 Markdown / 导出 .md */
    var tools = el('div', 'eg-tools');
    var btnCopy = el('button', 'eg-btn mini', '复制 Markdown');
    btnCopy.type = 'button';
    var btnExport = el('button', 'eg-btn mini', '导出 .md');
    btnExport.type = 'button';
    var btnCopyJson = el('button', 'eg-btn mini', '复制 JSON');
    btnCopyJson.type = 'button';
    var tip = el('span', 'eg-tip', '');
    btnCopy.onclick = function () {
      copyText(md, function (ok) {
        tip.textContent = ok ? '已复制 Markdown 到剪贴板。' : '复制失败：当前环境不支持剪贴板，请使用「导出 .md」。';
      });
    };
    btnExport.onclick = function () {
      var ok = exportMd(safeFileName(caseId || d.case_id), md);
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

    box.appendChild(body);
    return md;
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.eg-root') : null;
    if (existing && existing.__xzEG) {
      var old = existing.__xzEG;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.result.appendChild(el('div', 'eg-empty', '已切换到案件 ' + cid + '，请重新生成待补证据清单。'));
        old.status.className = 'eg-status';
        old.status.textContent = '';
        old.lastData = null;
      }
      return existing;
    }

    var root = el('div', 'eg-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, disposed: false, lastData: null,
      focusInput: null, genBtn: null, status: null, result: null
    };

    var head = el('div', 'eg-head');
    head.appendChild(el('b', 'eg-title', '待补证据清单（大模型 · 真实数据引用）'));
    head.appendChild(el('span', 'eg-sub', '只读汇总本案真实数据，识别应取未取的证据；引用 ref_id 可回库核对'));
    var btnClear = el('button', 'eg-btn', '清空');
    btnClear.type = 'button';
    head.appendChild(btnClear);
    root.appendChild(head);

    var row = el('div', 'eg-row');
    var focusInput = document.createElement('input');
    focusInput.type = 'text';
    focusInput.className = 'eg-input';
    focusInput.placeholder = '关注方向（可选，如：罪名/方向/阶段，如 盗窃罪构成要件 / 侦查终结前）';
    var genBtn = el('button', 'eg-btn primary', '生成待补证据清单');
    genBtn.type = 'button';
    row.appendChild(focusInput);
    row.appendChild(genBtn);
    root.appendChild(row);

    var status = el('div', 'eg-status');
    root.appendChild(status);

    var result = el('div', 'eg-result');
    var emptyHint = el('div', 'eg-empty', '点击「生成待补证据清单」：后端只读汇总本案真实数据（案件/证据/文书/期限/问题/线索/事件等），交大模型识别应取未取的证据并回填可核对引用。');
    result.appendChild(emptyHint);
    root.appendChild(result);
    root.appendChild(el('div', 'eg-hint', '本清单为 AI 辅助生成，仅作办案辅助，须办案人员人工复核；取证标准以现行法律、司法解释及办案规范为准，不编造证据或条文，不作定罪/量刑结论。'));

    st.focusInput = focusInput;
    st.genBtn = genBtn;
    st.status = status;
    st.result = result;

    function setBusy(b) {
      st.busy = b;
      genBtn.disabled = !!b;
      focusInput.disabled = !!b;
    }

    function doGenerate() {
      if (st.busy) return;
      if (!st.caseId) {
        status.className = 'eg-status err';
        status.textContent = '尚未绑定案件：请先 attachCaseDetail(box, caseId)。';
        return;
      }
      var focus = trim(focusInput.value);
      setBusy(true);
      clear(result);
      status.className = 'eg-status';
      status.textContent = '生成中…（只读汇总本案真实数据并调用大模型，稍候）';
      var loading = el('div', 'eg-loading', '正在只读汇总本案真实数据并生成待补证据清单…');
      result.appendChild(loading);
      run({ caseId: st.caseId, focus: focus }).then(function (d) {
        if (st.disposed) return;
        setBusy(false);
        if (d && d.ok) {
          st.lastData = d;
          renderResult(result, d, st.caseId);
          status.className = 'eg-status ok';
          status.textContent = '生成完成：现有证据 ' + (d.existing_count || 0) + ' 条，候选 ' +
            (d.candidate_count || 0) + ' 条，待补证据 ' + d.gaps.length + ' 条，可追溯引用 ' +
            d.citations.length + ' 条；须人工复核。';
        } else {
          st.lastData = null;
          clear(result);
          var msg = (d && d.message) ? d.message : '待补证据清单生成失败';
          var boxErr = el('div', 'eg-err', msg + (d && d.code ? '（' + d.code + '）' : ''));
          result.appendChild(boxErr);
          status.className = 'eg-status err';
          status.textContent = '生成失败：' + msg;
        }
      });
    }

    genBtn.onclick = doGenerate;
    focusInput.onkeydown = function (ev) {
      ev = ev || (typeof event !== 'undefined' ? event : null);
      if (ev && (ev.key === 'Enter' || ev.keyCode === 13)) {
        if (ev.preventDefault) ev.preventDefault();
        doGenerate();
      }
    };
    btnClear.onclick = function () {
      if (st.busy) return;
      st.lastData = null;
      clear(result);
      result.appendChild(el('div', 'eg-empty', '已清空，请重新生成待补证据清单。'));
      focusInput.value = '';
      status.className = 'eg-status';
      status.textContent = '';
    };

    root.__xzEG = st;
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
      normalizeGaps: normalizeGaps,
      normalizeHave: normalizeHave,
      normalizeNotes: normalizeNotes,
      normalizeRefs: normalizeRefs,
      normalizeCitations: normalizeCitations,
      normalizePriority: normalizePriority,
      priorityLabel: priorityLabel,
      priorityCls: priorityCls,
      buildMarkdown: buildMarkdown,
      safeFileName: safeFileName,
      typeLabel: typeLabel,
      typeCls: typeCls
    }
  };
  G.XzEvidGaps = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
