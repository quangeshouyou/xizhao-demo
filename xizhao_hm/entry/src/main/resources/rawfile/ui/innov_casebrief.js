/* innov_casebrief.js - 犀照「案件一页纸简报（大模型 · 真实数据引用）」前端面板
 * 挂载：案件详情 → window.XzCaseBrief.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/brief/generate'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /brief/generate -> XzCaseBrief（只读计算）
 *      请求 { case_id, focus? }；响应见 c_app/xz_casebrief.h
 * 展示：标题/概述、关键要点卡片（带 refs 标签）、风险与缺口、待处理、下一步、summary、
 *       引用列表（类型徽章/标题/摘要/ref_id）、「需人工复核」提示、Markdown 纯文本预览；
 *       提供「复制 Markdown / 导出 .md / 复制 JSON / 清空」；错误如实展示后端 message；
 *       空/少数据如实显示。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：buildPayload / normalizeResult / normalizeItems / normalizeCitations /
 *         buildMarkdown / safeFileName 挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzCaseBrief && G.XzCaseBrief.attachCaseDetail) return;

  var STYLE_ID = 'xzCaseBriefStyle';
  var injected = false;
  var TYPE_LABEL = {
    case: '案件', evidence: '证据', document: '文书', deadline: '期限', world: '现场世界',
    annotation: '现场锚点', clue: '线索', issue: '问题', memory: '记忆', conflict: '矛盾',
    person: '人员', property: '财物', event: '事件', finding: '巡检发现', report: '询问报告'
  };
  var TYPE_CLS = {
    case: 'info', evidence: 'ok', document: 'warn', deadline: 'err', world: 'info',
    annotation: 'ok', clue: 'warn', issue: 'err', memory: 'muted', conflict: 'err',
    person: 'info', property: 'warn', event: 'info', finding: 'warn', report: 'muted'
  };
  var MAX_KP = 8;
  var MAX_RISKS = 6;
  var MAX_PENDING = 6;
  var MAX_NEXT = 6;
  var MAX_CITS = 100;
  var REVIEW_LINE = '本简报为 AI 辅助生成，须人工复核';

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

  /* 条目数组规范化：{text, refs[]}；空 text 或无效项丢弃；无 refs 时仍保留（后端已过滤，这里仅展示） */
  function normalizeItems(raw, maxN) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var it = arr[i];
      if (!it || typeof it !== 'object') continue;
      var text = trim(it.text);
      if (!text) continue;
      out.push({ text: text, refs: normalizeRefs(it.refs, 8) });
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  function normalizeSteps(raw, maxN) {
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
      return { ok: false, tool: 'case_brief', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'case_brief'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '案件简报生成失败')
      };
    }
    return {
      ok: true,
      tool: str(d.tool || 'case_brief'),
      case_id: str(d.case_id),
      title: str(d.title),
      overview: str(d.overview),
      key_points: normalizeItems(d.key_points, MAX_KP),
      risks: normalizeItems(d.risks, MAX_RISKS),
      pending: normalizeItems(d.pending, MAX_PENDING),
      next_steps: normalizeSteps(d.next_steps, MAX_NEXT),
      summary: str(d.summary),
      citations: normalizeCitations(d.citations),
      markdown: str(d.markdown),
      candidate_count: typeof d.candidate_count === 'number' ? d.candidate_count : 0,
      requires_human_review: d.requires_human_review !== false
    };
  }

  /* 由结构化字段拼 Markdown（与后端 C 侧同构；后端已给 markdown 时仅作导出兜底） */
  function buildMarkdown(data) {
    data = data || {};
    var lines = [];
    var i, it, refs, refTxt;
    lines.push('# ' + (trim(data.title) || '案件一页纸简报'));
    lines.push('');
    lines.push('## 概述');
    lines.push(trim(data.overview) || '（待核实）');
    if (trim(data.summary)) {
      lines.push('');
      lines.push('一句话总述：' + trim(data.summary));
    }
    lines.push('');
    lines.push('## 关键要点');
    var kp = normalizeItems(data.key_points, MAX_KP);
    if (!kp.length) lines.push('- （无）');
    for (i = 0; i < kp.length; i++) {
      it = kp[i];
      refs = it.refs.length ? it.refs : [];
      refTxt = '';
      for (var a = 0; a < refs.length; a++) refTxt += ' [' + refs[a] + ']';
      lines.push('- ' + it.text + refTxt);
    }
    lines.push('');
    lines.push('## 风险与缺口');
    var risks = normalizeItems(data.risks, MAX_RISKS);
    if (!risks.length) lines.push('- （无）');
    for (i = 0; i < risks.length; i++) {
      it = risks[i];
      refTxt = '';
      for (var b = 0; b < it.refs.length; b++) refTxt += ' [' + it.refs[b] + ']';
      lines.push('- ' + it.text + refTxt);
    }
    lines.push('');
    lines.push('## 待处理');
    var pd = normalizeItems(data.pending, MAX_PENDING);
    if (!pd.length) lines.push('- （无）');
    for (i = 0; i < pd.length; i++) {
      it = pd[i];
      refTxt = '';
      for (var c = 0; c < it.refs.length; c++) refTxt += ' [' + it.refs[c] + ']';
      lines.push('- ' + it.text + refTxt);
    }
    lines.push('');
    lines.push('## 下一步');
    var ns = normalizeSteps(data.next_steps, MAX_NEXT);
    if (!ns.length) lines.push('- （无）');
    for (i = 0; i < ns.length; i++) lines.push('- ' + ns[i]);
    lines.push('');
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

  /* 安全文件名：案件简报_<caseId>_<YYYYMMDD_HHMM>.md */
  function safeFileName(caseId) {
    var s = String(caseId || 'case').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'case';
    if (s.length > 40) s = s.slice(0, 40);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '案件简报_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) +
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
      '.cbr-root{margin:6px 0 4px;border:1px solid rgba(99,102,241,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,248,255,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.cbr-root *{box-sizing:border-box}',
      '.cbr-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.cbr-title{font-size:14px;font-weight:700}',
      '.cbr-sub{font-size:10.5px;color:#7a879f}',
      '.cbr-head .cbr-btn{margin-left:auto}',
      '.cbr-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.cbr-input{flex:1 1 240px;min-width:160px;height:32px;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:12px;padding:0 9px;outline:none}',
      '.cbr-input:focus{border-color:rgba(99,102,241,.7);box-shadow:0 0 0 2px rgba(99,102,241,.12)}',
      '.cbr-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.cbr-btn:hover{border-color:rgba(99,102,241,.6);color:#4338ca;background:rgba(99,102,241,.06)}',
      '.cbr-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.cbr-btn.primary{background:linear-gradient(120deg,#4f46e5,#6366f1);border-color:transparent;color:#fff;font-weight:700}',
      '.cbr-btn.mini{height:26px;font-size:11px;padding:0 9px}',
      '.cbr-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.cbr-status.err{color:#a32857}.cbr-status.ok{color:#1e7d4f}',
      '.cbr-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.cbr-review{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.cbr-body{display:flex;flex-direction:column;gap:8px}',
      '.cbr-briefhead{display:flex;flex-direction:column;gap:4px;border-bottom:1px dashed rgba(23,38,74,.12);padding-bottom:6px}',
      '.cbr-btitle{font-size:15px;font-weight:800;word-break:break-word}',
      '.cbr-overview{font-size:12px;color:#33405a;white-space:pre-wrap;word-break:break-word}',
      '.cbr-summary{font-size:11px;color:#3730a3;background:rgba(99,102,241,.07);border:1px solid rgba(99,102,241,.22);border-radius:8px;padding:4px 8px;word-break:break-word}',
      '.cbr-sec{display:flex;flex-direction:column;gap:5px}',
      '.cbr-sec-h{font-size:11px;font-weight:700;color:#44506a}',
      '.cbr-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #6366f1;border-radius:8px;background:#fbfbff;padding:6px 8px;display:flex;flex-direction:column;gap:4px}',
      '.cbr-card.risk{border-left-color:#f59e0b;background:#fffdf7}',
      '.cbr-card.pend{border-left-color:#ef4444;background:#fffafa}',
      '.cbr-card-text{font-size:12px;word-break:break-word}',
      '.cbr-refs{display:flex;gap:4px;flex-wrap:wrap}',
      '.cbr-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(99,102,241,.08);border:1px solid rgba(99,102,241,.22);color:#4338ca;word-break:break-all}',
      '.cbr-list{margin:0;padding-left:18px;display:flex;flex-direction:column;gap:3px;font-size:12px}',
      '.cbr-list li{word-break:break-word}',
      '.cbr-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.cbr-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.cbr-badge.info{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.cbr-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.cbr-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.cbr-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.cbr-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.cbr-cits{display:flex;flex-direction:column;gap:5px}',
      '.cbr-cit{border:1px solid rgba(23,38,74,.08);border-left:3px solid #6366f1;border-radius:8px;background:#fbfbff;padding:6px 8px;display:flex;flex-direction:column;gap:3px}',
      '.cbr-cit-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.cbr-cit-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.cbr-cit-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.cbr-cit-snip{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.cbr-md{border:1px solid rgba(23,38,74,.1);border-radius:9px;background:#fff;padding:8px 10px;max-height:340px;overflow-y:auto;display:flex;flex-direction:column;gap:2px}',
      '.cbr-md-line{font-size:11px;color:#33405a;white-space:pre-wrap;word-break:break-word;font-family:inherit}',
      '.cbr-md-line.h{font-weight:800;color:#1b2436;margin-top:4px}',
      '.cbr-md-line.q{color:#8a6415;font-style:italic}',
      '.cbr-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.cbr-tip{font-size:10.5px;color:#4a5670}',
      '.cbr-hint{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px}',
      '.cbr-loading{font-size:11px;color:#4338ca}',
      '.cbr-err{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
      '@media(max-width:760px){.cbr-root{padding:10px}}'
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

  /* 调用后端简报接口：POST /brief/generate；返回 Promise<规范化结果对象>（不 reject，错误转 ok:false） */
  function generate(opts) {
    return new Promise(function (resolve) {
      var payload = buildPayload(opts);
      if (!payload.case_id) {
        resolve({ ok: false, tool: 'case_brief', code: 'BAD_REQUEST', message: '尚未绑定案件：请先 attachCaseDetail(box, caseId) 或传入 opts.caseId' });
        return;
      }
      var url = String(apiBase()).replace(/\/+$/, '') + '/brief/generate';
      var body;
      try { body = JSON.stringify(payload); }
      catch (e0) {
        resolve({ ok: false, tool: 'case_brief', code: 'BAD_REQUEST', message: '请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)) });
        return;
      }
      function finishHttp(status, okHttp, txt) {
        var o = null;
        try { o = txt ? JSON.parse(txt) : null; } catch (e1) { o = null; }
        if (!okHttp) {
          var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
          resolve({ ok: false, tool: 'case_brief', code: 'HTTP_' + status, message: 'HTTP ' + status + '：' + msg });
          return;
        }
        if (!o || typeof o !== 'object') {
          resolve({ ok: false, tool: 'case_brief', code: 'BAD_RESPONSE', message: '后端返回不是合法 JSON：' + clip(txt, 200) });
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
            resolve({ ok: false, tool: 'case_brief', code: 'NETWORK', message: '请求失败：' + (err && err.message ? err.message : String(err)) });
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
            resolve({ ok: false, tool: 'case_brief', code: 'NETWORK', message: '网络错误：无法连接 ' + url });
          };
          xhr.send(body);
        } catch (e3) {
          resolve({ ok: false, tool: 'case_brief', code: 'NETWORK', message: '请求失败：' + (e3 && e3.message ? e3.message : String(e3)) });
        }
      }
    });
  }

  /* ================= 面板渲染 ================= */
  function renderRefTags(container, refs) {
    var box = el('div', 'cbr-refs');
    for (var i = 0; i < refs.length; i++) box.appendChild(el('span', 'cbr-ref', refs[i]));
    container.appendChild(box);
  }

  function renderItemSection(parent, title, items, cardCls, emptyText) {
    var sec = el('div', 'cbr-sec');
    sec.appendChild(el('div', 'cbr-sec-h', title + '（' + items.length + ' 条）'));
    if (!items.length) {
      sec.appendChild(el('div', 'cbr-empty', emptyText));
    } else {
      for (var i = 0; i < items.length; i++) {
        var card = el('div', 'cbr-card ' + (cardCls || ''));
        card.appendChild(el('div', 'cbr-card-text', items[i].text));
        if (items[i].refs && items[i].refs.length) renderRefTags(card, items[i].refs);
        sec.appendChild(card);
      }
    }
    parent.appendChild(sec);
  }

  function renderCitations(box, cits) {
    var wrap = el('div', 'cbr-sec');
    wrap.appendChild(el('div', 'cbr-sec-h', '引用（' + cits.length + ' 条，ref_id 均来自本案真实候选数据）'));
    if (!cits.length) {
      wrap.appendChild(el('div', 'cbr-empty', '无引用：模型未给出可追溯到本案候选数据的条目。'));
    } else {
      var list = el('div', 'cbr-cits');
      for (var i = 0; i < cits.length; i++) {
        (function (c) {
          var card = el('div', 'cbr-cit');
          var top = el('div', 'cbr-cit-top');
          top.appendChild(el('span', 'cbr-badge ' + typeCls(c.type), typeLabel(c.type)));
          top.appendChild(el('span', 'cbr-cit-title', c.title));
          card.appendChild(top);
          card.appendChild(el('div', 'cbr-cit-ref', c.ref_id));
          if (c.snippet) card.appendChild(el('div', 'cbr-cit-snip', c.snippet));
          list.appendChild(card);
        })(cits[i]);
      }
      wrap.appendChild(list);
    }
    box.appendChild(wrap);
  }

  /* 逐行安全渲染 Markdown：每行作为独立 div 的 textContent，绝不使用 innerHTML */
  function renderMarkdownLines(container, mdText) {
    var lines = String(mdText == null ? '' : mdText).split(/\r\n|\r|\n/);
    if (!lines.length) lines = [''];
    for (var i = 0; i < lines.length; i++) {
      var line = lines[i];
      var t = trim(line);
      var cls = 'cbr-md-line';
      if (t.charAt(0) === '#') cls += ' h';
      if (t.charAt(0) === '>') cls += ' q';
      container.appendChild(el('div', cls, line === '' ? ' ' : line));
    }
  }

  function renderResult(box, d, caseId) {
    clear(box);
    var md = d.markdown && d.markdown ? d.markdown : buildMarkdown(d);

    /* 醒目的「需人工复核」提示 */
    box.appendChild(el('div', 'cbr-review',
      '需人工复核：本简报由大模型基于本案真实数据生成（候选 ' + (d.candidate_count || 0) + ' 条，引用 ' +
      (d.citations ? d.citations.length : 0) + ' 条），ref_id 可回库核对；仅作办案辅助，须办案人员逐条核对，不得直接作为结论。'));

    var body = el('div', 'cbr-body');

    /* 标题 / 概述 / 一句话总述 */
    var head = el('div', 'cbr-briefhead');
    head.appendChild(el('div', 'cbr-btitle', d.title || '（模型未返回标题）'));
    head.appendChild(el('div', 'cbr-overview', d.overview || '（待核实：模型未返回概述）'));
    if (d.summary) head.appendChild(el('div', 'cbr-summary', '一句话总述：' + d.summary));
    var badges = el('div', 'cbr-badges');
    badges.appendChild(el('span', 'cbr-badge info', 'tool=' + (d.tool || 'case_brief')));
    badges.appendChild(el('span', 'cbr-badge muted', '候选 ' + (d.candidate_count || 0) + ' 条'));
    badges.appendChild(el('span', 'cbr-badge ok', '引用 ' + d.citations.length + ' 条'));
    if (d.requires_human_review) badges.appendChild(el('span', 'cbr-badge warn', '需人工复核'));
    head.appendChild(badges);
    body.appendChild(head);

    renderItemSection(body, '关键要点', d.key_points, '', '模型未给出可追溯的关键要点（无有效引用的条目已按规则丢弃）。');
    renderItemSection(body, '风险与缺口', d.risks, 'risk', '未列出可追溯的风险/缺口条目。');
    renderItemSection(body, '待处理', d.pending, 'pend', '未列出可追溯的待处理条目。');

    /* 下一步 */
    var secNext = el('div', 'cbr-sec');
    secNext.appendChild(el('div', 'cbr-sec-h', '下一步（' + d.next_steps.length + ' 条）'));
    if (!d.next_steps.length) {
      secNext.appendChild(el('div', 'cbr-empty', '模型未给出下一步建议。'));
    } else {
      var ul = el('ul', 'cbr-list');
      for (var i = 0; i < d.next_steps.length; i++) ul.appendChild(el('li', '', d.next_steps[i]));
      secNext.appendChild(ul);
    }
    body.appendChild(secNext);

    renderCitations(body, d.citations);

    /* Markdown 纯文本预览（后端 C 侧生成；缺失时用前端 _core 兜底） */
    var secMd = el('div', 'cbr-sec');
    secMd.appendChild(el('div', 'cbr-sec-h', 'Markdown 简报预览（纯文本安全渲染）'));
    var mdBox = el('div', 'cbr-md');
    renderMarkdownLines(mdBox, md);
    secMd.appendChild(mdBox);
    body.appendChild(secMd);

    /* 复制 Markdown / 导出 .md / 复制 JSON */
    var tools = el('div', 'cbr-tools');
    var btnCopy = el('button', 'cbr-btn mini', '复制 Markdown');
    btnCopy.type = 'button';
    var btnExport = el('button', 'cbr-btn mini', '导出 .md');
    btnExport.type = 'button';
    var btnCopyJson = el('button', 'cbr-btn mini', '复制 JSON');
    btnCopyJson.type = 'button';
    var tip = el('span', 'cbr-tip', '');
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

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.cbr-root') : null;
    if (existing && existing.__xzCBR) {
      var old = existing.__xzCBR;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.result.appendChild(el('div', 'cbr-empty', '已切换到案件 ' + cid + '，请重新生成一页纸简报。'));
        old.status.className = 'cbr-status';
        old.status.textContent = '';
        old.lastData = null;
      }
      return existing;
    }

    var root = el('div', 'cbr-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, disposed: false, lastData: null,
      focusInput: null, genBtn: null, status: null, result: null
    };

    var head = el('div', 'cbr-head');
    head.appendChild(el('b', 'cbr-title', '案件一页纸简报（大模型 · 真实数据引用）'));
    head.appendChild(el('span', 'cbr-sub', '只读汇总本案真实库内数据；引用 ref_id 可回库核对，无依据写“待核实”'));
    var btnClear = el('button', 'cbr-btn', '清空');
    btnClear.type = 'button';
    head.appendChild(btnClear);
    root.appendChild(head);

    var row = el('div', 'cbr-row');
    var focusInput = document.createElement('input');
    focusInput.type = 'text';
    focusInput.className = 'cbr-input';
    focusInput.placeholder = '聚焦重点（可选，如：汇报 / 研判重点）';
    var genBtn = el('button', 'cbr-btn primary', '生成一页纸简报');
    genBtn.type = 'button';
    row.appendChild(focusInput);
    row.appendChild(genBtn);
    root.appendChild(row);

    var status = el('div', 'cbr-status');
    root.appendChild(status);

    var result = el('div', 'cbr-result');
    var emptyHint = el('div', 'cbr-empty', '点击「生成一页纸简报」：后端只读汇总本案真实数据（案件/证据/文书/期限/现场/问题等），交大模型生成一页纸简报并回填可核对引用。');
    result.appendChild(emptyHint);
    root.appendChild(result);
    root.appendChild(el('div', 'cbr-hint', '本简报为 AI 辅助生成，仅作办案辅助，须办案人员人工复核；不编造证据/日期/法条，不作定罪/量刑/情绪测谎结论。'));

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
        status.className = 'cbr-status err';
        status.textContent = '尚未绑定案件：请先 attachCaseDetail(box, caseId)。';
        return;
      }
      var focus = trim(focusInput.value);
      setBusy(true);
      clear(result);
      status.className = 'cbr-status';
      status.textContent = '生成中…（只读汇总本案真实数据并调用大模型，稍候）';
      var loading = el('div', 'cbr-loading', '正在只读汇总本案真实数据并生成一页纸简报…');
      result.appendChild(loading);
      generate({ caseId: st.caseId, focus: focus }).then(function (d) {
        if (st.disposed) return;
        setBusy(false);
        if (d && d.ok) {
          st.lastData = d;
          renderResult(result, d, st.caseId);
          status.className = 'cbr-status ok';
          status.textContent = '生成完成：候选 ' + (d.candidate_count || 0) + ' 条，可追溯引用 ' +
            d.citations.length + ' 条，关键要点 ' + d.key_points.length + ' 条；须人工复核。';
        } else {
          st.lastData = null;
          clear(result);
          var msg = (d && d.message) ? d.message : '案件简报生成失败';
          var boxErr = el('div', 'cbr-err', msg + (d && d.code ? '（' + d.code + '）' : ''));
          result.appendChild(boxErr);
          status.className = 'cbr-status err';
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
      result.appendChild(el('div', 'cbr-empty', '已清空，请重新生成一页纸简报。'));
      focusInput.value = '';
      status.className = 'cbr-status';
      status.textContent = '';
    };

    root.__xzCBR = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    generate: generate,
    state: function () { return { stylesInjected: injected }; },
    _core: {
      buildPayload: buildPayload,
      normalizeResult: normalizeResult,
      normalizeItems: normalizeItems,
      normalizeSteps: normalizeSteps,
      normalizeRefs: normalizeRefs,
      normalizeCitations: normalizeCitations,
      buildMarkdown: buildMarkdown,
      safeFileName: safeFileName,
      typeLabel: typeLabel,
      typeCls: typeCls
    }
  };
  G.XzCaseBrief = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
