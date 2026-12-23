/* innov_interview.js - 犀照「询问 / 讯问提纲（大模型辅助）」前端面板（双端同源）
 * 挂载：案件详情 → window.XzInterview.attachCaseDetail(box, caseId)
 * 建议后端接口：POST /interview/outline（基址 window.__xzApiBase || 'http://127.0.0.1:8766'）
 * 说明：提纲由已配置大模型生成（需先在后端配置大模型）；本面板不读取数据库、不访问文件。
 *       所有内容仅作询问/讯问思路辅助，须人工审核，不构成事实认定或法律意见。
 * 输入：询问目标（必填）、关注点（逗号分隔）、补充背景/证言/矛盾/线索（可选，粘贴文本或 JSON 对象）。
 * 输出：objectives、questions 卡片（问题/目的/依据/追问/相关证据/注意事项）、
 *       verification_items、legal_reminders、summary，以及醒目的「需人工审核」提示；
 *       支持复制 Markdown 与导出 .md（纯前端生成）。
 */
(function () {
  'use strict';
  if (window.XzInterview && window.XzInterview.attachCaseDetail) return;
  var STYLE_ID = 'xzInterviewStyle';
  var injected = false;

  function injectStyle() {
    if (injected) return;
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.iv-root{margin:6px 0 4px;border:1px solid rgba(56,189,248,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,250,253,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.iv-root *{box-sizing:border-box}',
      '.iv-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.iv-title{font-size:14px;font-weight:700}',
      '.iv-sub{font-size:10.5px;color:#7a879f}',
      '.iv-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.iv-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.iv-sec-h b{font-size:12.5px}',
      '.iv-field{display:flex;flex-direction:column;gap:3px;min-width:0}',
      '.iv-label{font-size:11px;font-weight:600;color:#44506a}',
      '.iv-input{width:100%;min-height:30px;resize:vertical;border:1px solid rgba(23,38,74,.14);border-radius:9px;padding:6px 9px;font-size:12px;font-family:inherit;color:#1b2436;background:#fff;outline:none}',
      '.iv-input:focus{border-color:rgba(56,189,248,.7);box-shadow:0 0 0 2px rgba(56,189,248,.12)}',
      '.iv-actions{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.iv-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.iv-btn:hover{border-color:rgba(56,189,248,.6);color:#0b6a8a;background:rgba(56,189,248,.06)}',
      '.iv-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.iv-btn.primary{background:linear-gradient(120deg,#0ea5e9,#38bdf8);border-color:transparent;color:#fff;font-weight:700}',
      '.iv-btn.mini{height:24px;font-size:10.5px;padding:0 8px;border-radius:6px}',
      '.iv-status{font-size:11px;color:#4a5670;white-space:pre-wrap}',
      '.iv-status.err{color:#a32857}.iv-status.ok{color:#1e7d4f}',
      '.iv-hint{font-size:10px;color:#7a879f;line-height:1.5;word-break:break-word}',
      '.iv-review{font-size:11.5px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:9px;padding:6px 10px}',
      '.iv-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.iv-loading{color:#0b6a8a}',
      '.iv-errbox{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:9px;padding:7px 10px;word-break:break-word}',
      '.iv-summary{font-size:11.5px;color:#1b2436;background:rgba(47,107,255,.06);border:1px solid rgba(47,107,255,.18);border-radius:9px;padding:7px 9px;word-break:break-word}',
      '.iv-list{margin:0;padding-left:18px;display:flex;flex-direction:column;gap:3px;font-size:11.5px}',
      '.iv-list li{word-break:break-word}',
      '.iv-q{border:1px solid rgba(23,38,74,.08);border-left:3px solid #38bdf8;border-radius:9px;padding:7px 10px;background:#fff;display:flex;flex-direction:column;gap:4px}',
      '.iv-q-head{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.iv-q-seq{font-size:10px;font-weight:700;padding:1px 7px;border-radius:7px;background:rgba(56,189,248,.12);color:#0b6a8a}',
      '.iv-q-text{font-size:12px;font-weight:700;word-break:break-word}',
      '.iv-q-row{display:flex;gap:6px;align-items:flex-start;font-size:11px}',
      '.iv-q-k{color:#7a879f;min-width:58px;font-size:10.5px;padding-top:1px;flex-shrink:0}',
      '.iv-q-v{flex:1;min-width:0;word-break:break-word;color:#334155}',
      '.iv-q-sub{margin:0;padding-left:16px;font-size:11px;color:#334155}',
      '.iv-chips{display:flex;gap:4px;flex-wrap:wrap}',
      '.iv-chip{font-size:10px;padding:0 6px;border-radius:6px;border:1px solid rgba(56,189,248,.3);background:rgba(56,189,248,.06);color:#0b6a8a;max-width:100%;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}',
      '.iv-chip.warn{border-color:rgba(245,158,11,.45);background:rgba(245,158,11,.12);color:#8a6415}',
      '.iv-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '@media(max-width:760px){.iv-q-row{flex-direction:column;gap:1px}}'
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
  function clip(s, n) { s = String(s == null ? '' : s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return window.__xzApiBase || 'http://127.0.0.1:8766'; }
  function trimStr(s) { return String(s == null ? '' : s).replace(/^\s+|\s+$/g, ''); }
  function isPlainObject(o) { return !!o && typeof o === 'object' && !Array.isArray(o); }

  /* 关注点：按中英文逗号/顿号/分号/换行拆分，去重，最多 20 个 */
  function parseFocus(raw) {
    var parts = String(raw == null ? '' : raw).split(/[,，、;；\n\r]+/);
    var out = [];
    var seen = {};
    for (var i = 0; i < parts.length; i++) {
      var w = trimStr(parts[i]);
      if (!w) continue;
      if (seen[w]) continue;
      seen[w] = true;
      out.push(w);
      if (out.length >= 20) break;
    }
    return out;
  }

  /* 组装请求体：goal 必填；补充背景若为 JSON 对象则作为 case_context，否则作为 case_context.extra */
  function buildPayload(caseId, fields) {
    fields = fields || {};
    var goal = trimStr(fields.goal);
    if (!goal) {
      return { error: '请填写询问目标（必填），例如：核实仓库被盗案时间线与嫌疑人位置。' };
    }
    var payload = { goal: goal };
    if (caseId) payload.case_id = String(caseId);
    var focus = parseFocus(fields.focusRaw);
    if (focus.length) payload.focus = focus;
    var raw = trimStr(fields.contextRaw);
    if (raw) {
      if (raw.charAt(0) === '{') {
        var ctx = null;
        try { ctx = JSON.parse(raw); } catch (e) {
          return { error: '补充背景看起来是 JSON，但解析失败：' + (e && e.message ? e.message : String(e)) };
        }
        if (!isPlainObject(ctx)) return { error: '补充背景 JSON 必须是对象（{...}）。' };
        var hasKey = false;
        for (var k in ctx) { if (Object.prototype.hasOwnProperty.call(ctx, k)) { hasKey = true; break; } }
        if (hasKey) payload.case_context = ctx;
      } else {
        payload.case_context = { extra: raw };
      }
    }
    return { payload: payload };
  }

  /* 纯前端生成 Markdown（不经过 innerHTML，导出/复制内容均来自模型结果的纯文本） */
  function buildMarkdown(data) {
    var o = (data && isPlainObject(data.outline)) ? data.outline : (data || {});
    var lines = [];
    var i, j;
    lines.push('# 询问 / 讯问提纲（大模型辅助）');
    lines.push('');
    lines.push('> 本提纲由大模型辅助生成，仅供办案参考，不构成事实认定或法律意见，使用前须由办案人员逐条审核。');
    lines.push('');
    lines.push('## 一、提纲摘要');
    lines.push('');
    lines.push(o.summary ? String(o.summary) : '（无）');
    lines.push('');
    lines.push('## 二、要查明的核心问题');
    lines.push('');
    var objs = Array.isArray(o.objectives) ? o.objectives : [];
    if (!objs.length) lines.push('- （无）');
    for (i = 0; i < objs.length; i++) lines.push((i + 1) + '. ' + String(objs[i]));
    lines.push('');
    lines.push('## 三、问题清单');
    lines.push('');
    var qs = Array.isArray(o.questions) ? o.questions : [];
    if (!qs.length) lines.push('（无）');
    for (i = 0; i < qs.length; i++) {
      var q = qs[i] || {};
      lines.push('### 问题 ' + (q.seq != null ? q.seq : (i + 1)));
      lines.push('');
      lines.push('**问题**：' + String(q.question || ''));
      lines.push('');
      lines.push('- **目的**：' + String(q.purpose || '（无）'));
      lines.push('- **依据**：' + String(q.basis || '（待核实）'));
      var fu = Array.isArray(q.followups) ? q.followups : [];
      if (fu.length) {
        lines.push('- **追问**：');
        for (j = 0; j < fu.length; j++) lines.push('  - ' + String(fu[j]));
      } else {
        lines.push('- **追问**：（无）');
      }
      var ev = Array.isArray(q.evidence) ? q.evidence : [];
      lines.push('- **相关证据 / 线索**：' + (ev.length ? ev.join('；') : '（无）'));
      lines.push('- **注意事项**：' + String(q.caution || '（无）'));
      lines.push('');
    }
    lines.push('## 四、需核实 / 待补证事项');
    lines.push('');
    var vi = Array.isArray(o.verification_items) ? o.verification_items : [];
    if (!vi.length) lines.push('- （无）');
    for (i = 0; i < vi.length; i++) lines.push('- ' + String(vi[i]));
    lines.push('');
    lines.push('## 五、合法性 / 程序提醒');
    lines.push('');
    var lr = Array.isArray(o.legal_reminders) ? o.legal_reminders : [];
    if (!lr.length) lines.push('- （无）');
    for (i = 0; i < lr.length; i++) lines.push('- ' + String(lr[i]));
    lines.push('');
    lines.push('---');
    lines.push('');
    lines.push('> 需人工审核：本提纲仅作询问/讯问思路辅助，不构成事实认定或法律意见；涉及表情/微表情等线索仅为客观观察线索，须核实；程序性要求按当地规范执行，待核实。');
    lines.push('');
    return lines.join('\n');
  }

  function explainError(res) {
    res = res || {};
    var msg = String(res.message || res.error || '未知错误');
    if (res.notFound) {
      return '接口 /interview/outline 不可用（HTTP ' + (res.status || 404) + '）：后端可能尚未包含「询问/讯问提纲」模块或未重启。';
    }
    var code = (res.data && res.data.code) ? String(res.data.code) : '';
    return code ? ('[' + code + '] ' + msg) : msg;
  }

  /* 调用后端 POST /interview/outline；返回 { ok:true, data } 或 { ok:false, message, status, notFound, data } */
  function callOutline(payload) {
    var resp;
    return fetch(apiBase() + '/interview/outline', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(payload || {})
    }).then(function (r) {
      resp = r;
      return r.text();
    }).then(function (text) {
      var data = null;
      if (text) { try { data = JSON.parse(text); } catch (e) { data = null; } }
      if (!resp.ok) {
        var m1 = (data && (data.message || data.error || data.msg)) || '';
        return {
          ok: false, status: resp.status,
          notFound: resp.status === 404 || resp.status === 405,
          data: data || null,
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
    }).catch(function (e) {
      return { ok: false, message: '网络请求失败：' + (e && e.message ? e.message : String(e)) };
    });
  }

  function generate(payload) { return callOutline(payload || {}); }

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

  function safeFileName(caseId) {
    var s = String(caseId || 'case').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'case';
    if (s.length > 40) s = s.slice(0, 40);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '询问讯问提纲_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) + '_' + pad(d.getHours()) + pad(d.getMinutes()) + '.md';
  }

  /* ================= 结果渲染 ================= */

  function renderList(box, cls, title, items, emptyText) {
    var sec = el('div', 'iv-sec');
    var h = el('div', 'iv-sec-h');
    h.appendChild(el('b', '', title));
    sec.appendChild(h);
    var arr = Array.isArray(items) ? items : [];
    if (!arr.length) {
      sec.appendChild(el('div', 'iv-empty', emptyText || '无。'));
    } else {
      var ul = el('ul', 'iv-list');
      for (var i = 0; i < arr.length; i++) ul.appendChild(el('li', '', arr[i]));
      sec.appendChild(ul);
    }
    box.appendChild(sec);
    return sec;
  }

  function renderQuestionCard(q, idx) {
    q = q || {};
    var card = el('div', 'iv-q');
    var head = el('div', 'iv-q-head');
    head.appendChild(el('span', 'iv-q-seq', '问题 ' + (q.seq != null ? q.seq : (idx + 1))));
    card.appendChild(head);
    card.appendChild(el('div', 'iv-q-text', q.question || '（无问题内容）'));

    function row(label, text, isList) {
      var r = el('div', 'iv-q-row');
      r.appendChild(el('span', 'iv-q-k', label));
      var v = el('div', 'iv-q-v');
      if (isList) {
        var arr = Array.isArray(text) ? text : [];
        if (!arr.length) {
          v.appendChild(el('span', '', '（无）'));
        } else {
          var ul = el('ul', 'iv-q-sub');
          for (var k = 0; k < arr.length; k++) ul.appendChild(el('li', '', arr[k]));
          v.appendChild(ul);
        }
      } else {
        v.appendChild(el('span', '', (text != null && String(text) !== '') ? String(text) : '（无）'));
      }
      r.appendChild(v);
      card.appendChild(r);
    }

    row('目的', q.purpose);
    row('依据', q.basis);
    row('追问', q.followups, true);

    /* 相关证据/线索用标签展示 */
    var er = el('div', 'iv-q-row');
    er.appendChild(el('span', 'iv-q-k', '相关证据'));
    var evBox = el('div', 'iv-q-v');
    var ev = Array.isArray(q.evidence) ? q.evidence : [];
    if (!ev.length) {
      evBox.appendChild(el('span', '', '（无）'));
    } else {
      var chips = el('div', 'iv-chips');
      for (var e = 0; e < ev.length; e++) {
        var chip = el('span', 'iv-chip', ev[e]);
        chip.title = String(ev[e]);
        chips.appendChild(chip);
      }
      evBox.appendChild(chips);
    }
    er.appendChild(evBox);
    card.appendChild(er);

    row('注意事项', q.caution);
    return card;
  }

  function renderResults(box, data, caseId) {
    clear(box);
    var o = (data && isPlainObject(data.outline)) ? data.outline : {};
    /* 醒目的需人工审核提示 */
    box.appendChild(el('div', 'iv-review',
      '需人工审核：本提纲由大模型辅助生成，仅作询问 / 讯问思路参考，不构成事实认定或法律意见；' +
      '使用前须由办案人员逐条审核，核对其中的依据、程序提醒与事实信息。'));

    var secSum = el('div', 'iv-sec');
    var hSum = el('div', 'iv-sec-h');
    hSum.appendChild(el('b', '', '提纲摘要'));
    secSum.appendChild(hSum);
    secSum.appendChild(el('div', 'iv-summary', (o.summary && String(o.summary)) ? String(o.summary) : '（无摘要）'));
    box.appendChild(secSum);

    renderList(box, '', '要查明的核心问题（objectives）', o.objectives, '无。');

    var secQ = el('div', 'iv-sec');
    var hQ = el('div', 'iv-sec-h');
    hQ.appendChild(el('b', '', '问题清单（questions）'));
    var qs = Array.isArray(o.questions) ? o.questions : [];
    hQ.appendChild(el('span', 'iv-hint', '共 ' + qs.length + ' 条'));
    secQ.appendChild(hQ);
    if (!qs.length) {
      secQ.appendChild(el('div', 'iv-empty', '模型未返回问题，请人工检查输入或重试。'));
    } else {
      for (var i = 0; i < qs.length; i++) secQ.appendChild(renderQuestionCard(qs[i], i));
    }
    box.appendChild(secQ);

    renderList(box, '', '需核实 / 待补证事项（verification_items）', o.verification_items, '无。');
    renderList(box, '', '合法性 / 程序提醒（legal_reminders）', o.legal_reminders, '无。');

    /* 复制 Markdown / 导出 .md */
    var md = buildMarkdown(data);
    var tools = el('div', 'iv-tools');
    var btnCopy = el('button', 'iv-btn mini', '复制 Markdown');
    btnCopy.type = 'button';
    var btnExport = el('button', 'iv-btn mini', '导出 .md');
    btnExport.type = 'button';
    var tip = el('span', 'iv-hint', '');
    btnCopy.onclick = function () {
      copyText(md, function (ok) {
        tip.textContent = ok ? '已复制 Markdown 到剪贴板。' : '复制失败：当前环境不支持剪贴板，请使用「导出 .md」。';
      });
    };
    btnExport.onclick = function () {
      var ok = exportMd(safeFileName(caseId), md);
      tip.textContent = ok ? '已开始导出 .md 文件。' : '导出失败：当前环境不支持文件下载。';
    };
    tools.appendChild(btnCopy);
    tools.appendChild(btnExport);
    tools.appendChild(tip);
    box.appendChild(tools);
    return md;
  }

  /* ================= 面板挂载 ================= */

  function attachCaseDetail(box, caseId) {
    if (!box) return null;
    injectStyle();
    var cid = caseId ? String(caseId) : '';

    /* 幂等：已挂载则复用；切换案件时更新 caseId 并清空旧结果 */
    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.iv-root') : null;
    if (existing && existing.__xzInterview) {
      var old = existing.__xzInterview;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        old.resetForCase();
      }
      return existing;
    }

    var root = el('div', 'iv-root');
    root.setAttribute('data-case', cid);
    var st = { disposed: false, caseId: cid, busy: false, data: null, markdown: '' };

    /* 头部 */
    var head = el('div', 'iv-head');
    head.appendChild(el('b', 'iv-title', '询问 / 讯问提纲（大模型辅助）'));
    head.appendChild(el('span', 'iv-sub', '依据案件背景 / 证言 / 矛盾线索 / 多模态线索，由已配置大模型生成结构化提纲；仅辅助思路，须人工审核'));
    root.appendChild(head);

    /* 输入区 */
    var secIn = el('div', 'iv-sec');
    var hIn = el('div', 'iv-sec-h');
    hIn.appendChild(el('b', '', '提纲输入'));
    secIn.appendChild(hIn);

    var fGoal = el('div', 'iv-field');
    fGoal.appendChild(el('div', 'iv-label', '询问目标（必填）'));
    var goalInput = document.createElement('input');
    goalInput.type = 'text';
    goalInput.className = 'iv-input';
    goalInput.placeholder = '例如：核实仓库被盗案时间线与嫌疑人位置';
    fGoal.appendChild(goalInput);
    secIn.appendChild(fGoal);

    var fFocus = el('div', 'iv-field');
    fFocus.appendChild(el('div', 'iv-label', '关注点（逗号分隔，可选）'));
    var focusInput = document.createElement('input');
    focusInput.type = 'text';
    focusInput.className = 'iv-input';
    focusInput.placeholder = '例如：时间线,监控,嫌疑人位置';
    fFocus.appendChild(focusInput);
    secIn.appendChild(fFocus);

    var fCtx = el('div', 'iv-field');
    fCtx.appendChild(el('div', 'iv-label', '补充背景 / 证言 / 矛盾线索 / 多模态线索（可选）'));
    var ctxArea = document.createElement('textarea');
    ctxArea.className = 'iv-input';
    ctxArea.rows = 4;
    ctxArea.spellcheck = false;
    ctxArea.placeholder = '可直接粘贴案件背景、证言、矛盾线索、多模态线索；例如：\n威海港口仓库盗窃案；证人称在东门看到嫌疑人蹲在冰箱旁；语音说没有看到但唇语为是；微表情候选：嘴部，仅观察线索';
    fCtx.appendChild(ctxArea);
    fCtx.appendChild(el('div', 'iv-hint', '可先运行「言景核验」「多模态融合」后，把结果文本粘贴到此处引用（本面板不自动读取数据库）。若粘贴内容为 JSON 对象（{"title":"...","statements":[...],...}），将作为 case_context 提交；否则作为 case_context.extra 提交。'));
    secIn.appendChild(fCtx);

    var actions = el('div', 'iv-actions');
    var btnRun = el('button', 'iv-btn primary', '生成提纲');
    btnRun.type = 'button';
    var btnClear = el('button', 'iv-btn', '清空');
    btnClear.type = 'button';
    actions.appendChild(btnRun);
    actions.appendChild(btnClear);
    secIn.appendChild(actions);

    var statusLine = el('div', 'iv-status', '就绪：填写询问目标后点击「生成提纲」。');
    secIn.appendChild(statusLine);
    secIn.appendChild(el('div', 'iv-hint', '提示：表情 / 微表情等线索只能作为客观观察线索列为待核实项，不得作为说谎或情绪依据；涉及未成年人、律师在场、同步录音录像等程序事项按当地规范执行，待核实；生成结果须人工审核。'));
    root.appendChild(secIn);

    /* 结果区 */
    var resultsBox = el('div', 'iv-results');
    resultsBox.appendChild(el('div', 'iv-empty', '尚未生成。'));
    root.appendChild(resultsBox);

    function setStatus(m, c) { statusLine.textContent = m || ''; statusLine.className = 'iv-status' + (c ? ' ' + c : ''); }

    function resetForCase() {
      st.busy = false;
      st.data = null;
      st.markdown = '';
      btnRun.disabled = false;
      btnRun.textContent = '生成提纲';
      goalInput.value = '';
      focusInput.value = '';
      ctxArea.value = '';
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'iv-empty', '已切换案件，请填写询问目标后点击「生成提纲」。'));
      setStatus('已切换案件（' + clip(st.caseId, 24) + '），就绪。', '');
    }
    st.resetForCase = resetForCase;

    function runGenerate() {
      if (st.busy || st.disposed) return;
      var built = buildPayload(st.caseId, {
        goal: goalInput.value,
        focusRaw: focusInput.value,
        contextRaw: ctxArea.value
      });
      if (built.error) {
        clear(resultsBox);
        resultsBox.appendChild(el('div', 'iv-errbox', built.error));
        setStatus(built.error, 'err');
        try { if (goalInput.focus) goalInput.focus(); } catch (e1) {}
        return;
      }
      var reqCase = String(st.caseId);
      st.busy = true;
      btnRun.disabled = true;
      btnRun.textContent = '生成中…';
      setStatus('正在调用大模型生成询问 / 讯问提纲…', '');
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'iv-empty iv-loading', '正在调用 /interview/outline …'));

      callOutline(built.payload).then(function (res) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '生成提纲';
        if (String(st.caseId) !== reqCase) return; /* 请求期间切换案件：丢弃旧响应 */
        if (!res || !res.ok) {
          st.data = null;
          st.markdown = '';
          clear(resultsBox);
          var msg = explainError(res);
          resultsBox.appendChild(el('div', 'iv-errbox', '生成失败：' + msg));
          setStatus('生成失败：' + msg, 'err');
          return;
        }
        var data = (res.data && typeof res.data === 'object') ? res.data : {};
        st.data = data;
        st.markdown = renderResults(resultsBox, data, st.caseId);
        var nq = (data.outline && Array.isArray(data.outline.questions)) ? data.outline.questions.length : 0;
        setStatus('生成完成：' + nq + ' 个问题。请人工逐条审核后使用。', 'ok');
      });
    }

    btnRun.onclick = runGenerate;
    btnClear.onclick = function () {
      if (st.busy) return;
      goalInput.value = '';
      focusInput.value = '';
      ctxArea.value = '';
      st.data = null;
      st.markdown = '';
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'iv-empty', '已清空，请填写询问目标后重新生成。'));
      setStatus('已清空输入。', '');
    };

    root.__xzInterview = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') xregisterDetailCleanup(function () { st.disposed = true; });
    return root;
  }

  window.XzInterview = {
    attachCaseDetail: attachCaseDetail,
    generate: generate,
    state: function () { return { stylesInjected: injected }; },
    /* 纯逻辑（供 Node 自测与其它脚本复用） */
    _core: {
      parseFocus: parseFocus,
      buildPayload: buildPayload,
      buildMarkdown: buildMarkdown,
      explainError: explainError,
      safeFileName: safeFileName
    }
  };
  if (typeof module !== 'undefined' && module.exports) module.exports = window.XzInterview;
})();
