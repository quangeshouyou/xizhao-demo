/* innov_auditpilot.js - 犀照「案卷矛盾与缺口巡检（大模型 · 只读真实案件数据）」前端面板
 * 挂载：案件详情 → window.XzAuditPilot.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/audit/pilot'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /audit/pilot -> XzAuditPilot
 *      请求 { case_id, focus?: ["evidence","document","deadline","consistency","procedure","clue"] }
 *      响应见 c_app/xz_auditpilot.h
 * 展示：关注维度多选、开始巡检按钮（loading 禁用）、巡检总述、issues 卡片
 *      （严重度颜色/维度徽章/摘要/依据/refs 标签/建议/优先级）、missing_items 列表、
 *      suggested_todos 卡片（仅“复制文本”，不直接写待办）、需人工复核提示；错误如实显示后端 message。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：normalizeResult / buildPayload / formatSummary 等挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzAuditPilot && G.XzAuditPilot.attachCaseDetail) return;

  var STYLE_ID = 'xzAuditPilotStyle';
  var injected = false;
  var MAX_FOCUS = 6;
  var FOCUS_OPTIONS = [
    { key: 'evidence', label: '证据' },
    { key: 'document', label: '文书' },
    { key: 'deadline', label: '期限' },
    { key: 'consistency', label: '一致性' },
    { key: 'procedure', label: '程序' },
    { key: 'clue', label: '线索' }
  ];
  var SEV_LABEL = { high: '高', medium: '中', low: '低' };
  var SEV_RANK = { high: 0, medium: 1, low: 2 };
  var DIM_LABEL = {
    evidence: '证据', document: '文书', deadline: '期限',
    consistency: '一致性', procedure: '程序', clue: '线索'
  };
  var PRIO_LABEL = { high: '高', medium: '中', low: '低' };

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }

  function strArr(v) {
    var out = [];
    if (!isArr(v)) return out;
    for (var i = 0; i < v.length; i++) {
      if (typeof v[i] === 'string' && v[i]) out.push(v[i]);
    }
    return out;
  }

  function normSeverity(s) {
    var t = trim(s).toLowerCase();
    if (t === 'high' || t === 'critical') return 'high';
    if (t === 'low' || t === 'info') return 'low';
    return 'medium';
  }
  function normDimension(d) {
    var t = trim(d).toLowerCase();
    if (DIM_LABEL[t]) return t;
    if (t === 'documents' || t === 'docs' || t === 'doc') return 'document';
    if (t === 'deadlines') return 'deadline';
    if (t === 'procedure' || t === 'procedural' || t === 'legal') return 'procedure';
    if (t === 'clues') return 'clue';
    return 'consistency';
  }
  function normPriority(v) {
    var n = typeof v === 'number' ? v : parseInt(v, 10);
    if (isNaN(n) || n <= 0) return 3;
    if (n > 5) return 5;
    return Math.round(n);
  }
  function normTodoPriority(v) {
    var t = trim(v).toLowerCase();
    if (t === 'high' || t === 'critical' || t === 'urgent') return 'high';
    if (t === 'low' || t === 'info') return 'low';
    if (t === '1' || t === '2') return 'high';
    if (t === '4' || t === '5') return 'low';
    return 'medium';
  }
  function clampInt(v, min, max, def) {
    var n = typeof v === 'number' ? v : parseInt(v, 10);
    if (isNaN(n)) return def;
    if (n < min) return min;
    if (n > max) return max;
    return n;
  }

  function severityLabel(s) { var k = normSeverity(s); return SEV_LABEL[k] || SEV_LABEL.medium; }
  function dimensionLabel(d) { var k = normDimension(d); return DIM_LABEL[k] || '一致性'; }
  function todoPriorityLabel(p) { var k = normTodoPriority(p); return PRIO_LABEL[k] || PRIO_LABEL.medium; }

  /* 关注维度白名单规范化（去重、忽略未知值） */
  function normalizeFocus(focus) {
    var out = [];
    if (!isArr(focus)) return out;
    for (var i = 0; i < focus.length && out.length < MAX_FOCUS; i++) {
      var k = trim(focus[i]).toLowerCase();
      if (k === 'documents' || k === 'docs' || k === 'doc') k = 'document';
      if (k === 'deadlines') k = 'deadline';
      if (k === 'clues') k = 'clue';
      if (k === 'procedural' || k === 'legal') k = 'procedure';
      if (k === '证据') k = 'evidence';
      if (k === '文书') k = 'document';
      if (k === '期限') k = 'deadline';
      if (k === '一致性') k = 'consistency';
      if (k === '程序') k = 'procedure';
      if (k === '线索') k = 'clue';
      if (!DIM_LABEL[k]) continue;
      var dup = false;
      for (var j = 0; j < out.length; j++) { if (out[j] === k) { dup = true; break; } }
      if (!dup) out.push(k);
    }
    return out;
  }

  /* 构造请求体：{case_id, focus?} */
  function buildPayload(caseId, focus) {
    var payload = { case_id: trim(caseId) };
    var f = normalizeFocus(focus);
    if (f.length) payload.focus = f;
    return payload;
  }

  /* 规范化后端响应（保持契约字段；对缺省字段补安全默认值，不做任何伪造） */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, code: 'BAD_RESPONSE', message: '后端未返回有效结果。', error: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'audit_pilot'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '巡检失败'),
        error: str(d.error || d.message || '巡检失败')
      };
    }
    var out = {
      ok: true,
      tool: str(d.tool || 'audit_pilot'),
      case_id: str(d.case_id),
      candidate_count: clampInt(d.candidate_count, 0, 1000000, 0),
      issues: [],
      missing_items: [],
      suggested_todos: [],
      summary: str(d.summary),
      requires_human_review: true
    };
    var ra = isArr(d.issues) ? d.issues : [];
    for (var i = 0; i < ra.length; i++) {
      var it = ra[i];
      if (!it || typeof it !== 'object') continue;
      var sev = normSeverity(it.severity);
      out.issues.push({
        severity: sev,
        dimension: normDimension(it.dimension),
        summary: str(it.summary),
        basis: str(it.basis) || '待核实',
        refs: strArr(it.refs),
        suggestion: str(it.suggestion),
        priority: normPriority(it.priority)
      });
    }
    /* 按优先级升序 + 严重度 高>中>低 稳定排序（与后端一致，防御性兜底） */
    out.issues = out.issues.map(function (x, idx) { return { x: x, idx: idx }; }).sort(function (a, b) {
      if (a.x.priority !== b.x.priority) return a.x.priority - b.x.priority;
      var sa = SEV_RANK[a.x.severity], sb = SEV_RANK[b.x.severity];
      if (sa !== sb) return sa - sb;
      return a.idx - b.idx;
    }).map(function (w) { return w.x; });

    var ma = isArr(d.missing_items) ? d.missing_items : [];
    for (var j = 0; j < ma.length; j++) {
      var m = ma[j];
      if (!m || typeof m !== 'object') continue;
      out.missing_items.push({
        item: str(m.item),
        why: str(m.why),
        refs: strArr(m.refs)
      });
    }
    var ta = isArr(d.suggested_todos) ? d.suggested_todos : [];
    for (var k = 0; k < ta.length; k++) {
      var t = ta[k];
      if (!t || typeof t !== 'object') continue;
      out.suggested_todos.push({
        title: str(t.title),
        reason: str(t.reason),
        priority: normTodoPriority(t.priority)
      });
    }
    return out;
  }

  /* 建议待办可复制文本（仅复制，不直接写待办） */
  function todoText(todo) {
    if (!todo || typeof todo !== 'object') return '';
    var lines = [];
    lines.push('【办案待办建议】' + str(todo.title));
    if (todo.reason) lines.push('原因：' + str(todo.reason));
    lines.push('优先级：' + todoPriorityLabel(todo.priority));
    return lines.join('\n');
  }

  /* 可读文本摘要（用于测试/摘要） */
  function formatSummary(raw) {
    var d = normalizeResult(raw);
    if (!d.ok) return '巡检失败（' + d.code + '）：' + d.message;
    var lines = [];
    lines.push('案件：' + (d.case_id || '（未知）') + '（候选记录 ' + d.candidate_count + ' 条）');
    lines.push('总述：' + (d.summary || '（无）'));
    lines.push('问题：' + d.issues.length + ' 条');
    for (var i = 0; i < d.issues.length; i++) {
      var it = d.issues[i];
      lines.push('  ' + (i + 1) + '. [P' + it.priority + ' ' + severityLabel(it.severity) + '/' + dimensionLabel(it.dimension) + '] ' +
        it.summary + (it.basis ? ' — 依据：' + it.basis : '') + (it.refs.length ? ' refs=' + it.refs.join(',') : ''));
    }
    lines.push('缺失项：' + d.missing_items.length + ' 条');
    for (var j = 0; j < d.missing_items.length; j++) {
      var m = d.missing_items[j];
      lines.push('  - ' + m.item + (m.why ? '（' + m.why + '）' : ''));
    }
    lines.push('建议待办：' + d.suggested_todos.length + ' 条');
    for (var k = 0; k < d.suggested_todos.length; k++) {
      var t = d.suggested_todos[k];
      lines.push('  - [' + todoPriorityLabel(t.priority) + '] ' + t.title + (t.reason ? '：' + t.reason : ''));
    }
    lines.push('需人工复核：是（仅办案辅助，不作为定案或处分依据）');
    return lines.join('\n');
  }

  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.ap-root{margin:6px 0 4px;border:1px solid rgba(14,165,233,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,250,253,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.ap-root *{box-sizing:border-box}',
      '.ap-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.ap-title{font-size:14px;font-weight:700}',
      '.ap-sub{font-size:10.5px;color:#7a879f}',
      '.ap-tools{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}',
      '.ap-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.ap-btn:hover{border-color:rgba(14,165,233,.6);color:#0b6a8a;background:rgba(14,165,233,.06)}',
      '.ap-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.ap-btn.primary{background:linear-gradient(120deg,#0284c7,#38bdf8);border-color:transparent;color:#fff;font-weight:700}',
      '.ap-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.ap-focus{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.ap-focus-tip{font-size:10.5px;color:#7a879f}',
      '.ap-chip{display:inline-flex;align-items:center;gap:4px;height:26px;padding:0 9px;border:1px solid rgba(23,38,74,.14);border-radius:8px;background:#fff;font-size:11px;color:#33405a;cursor:pointer;user-select:none}',
      '.ap-chip input{margin:0;width:12px;height:12px;cursor:pointer}',
      '.ap-chip.on{border-color:rgba(14,165,233,.6);background:rgba(14,165,233,.08);color:#0b6a8a;font-weight:700}',
      '.ap-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.ap-status.err{color:#a32857}.ap-status.ok{color:#1e7d4f}',
      '.ap-hint{font-size:10px;color:#8b96ab}',
      '.ap-review{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.15);border:1px solid rgba(255,196,102,.45);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '.ap-results{display:flex;flex-direction:column;gap:8px}',
      '.ap-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.ap-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.ap-sec-h b{font-size:12.5px}',
      '.ap-row{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.ap-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.ap-badge.high{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.45);color:#a32857}',
      '.ap-badge.medium{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.ap-badge.low{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.ap-badge.dim{background:rgba(14,165,233,.10);border-color:rgba(14,165,233,.35);color:#0b6a8a}',
      '.ap-badge.prio{background:rgba(99,102,241,.10);border-color:rgba(99,102,241,.35);color:#4338ca}',
      '.ap-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.ap-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.ap-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.ap-explain{font-size:11px;color:#3d4a63;white-space:pre-wrap;word-break:break-word}',
      '.ap-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #94a3b8;border-radius:9px;background:#fff;padding:8px 10px;display:flex;flex-direction:column;gap:4px}',
      '.ap-card.high{border-left-color:#ff5da2}.ap-card.medium{border-left-color:#f5b64b}.ap-card.low{border-left-color:#94a3b8}',
      '.ap-card-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.ap-basis{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.ap-sug{font-size:10.5px;color:#0b6a8a;background:rgba(14,165,233,.06);border-radius:7px;padding:3px 7px;word-break:break-word}',
      '.ap-reason{font-size:10.5px;color:#4338ca;background:rgba(99,102,241,.05);border-radius:7px;padding:3px 7px;word-break:break-word}',
      '.ap-tag{font-size:9.5px;padding:1px 6px;border-radius:6px;border:1px solid rgba(14,165,233,.3);background:rgba(14,165,233,.06);color:#0b6a8a;word-break:break-all}',
      '.ap-miss{border:1px dashed rgba(23,38,74,.14);border-radius:8px;padding:5px 8px;display:flex;flex-direction:column;gap:2px}',
      '.ap-miss-item{font-size:11px;font-weight:600;word-break:break-word}',
      '.ap-miss-why{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.ap-empty{font-size:11px;color:#7a879f;padding:3px 2px}',
      '.ap-clar{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.14);border-radius:7px;padding:4px 8px;word-break:break-word}',
      '.ap-err{font-size:10.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.3);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '@media(max-width:760px){.ap-root{padding:10px}}'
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

  /* 复制文本：优先 Clipboard API，降级 textarea + execCommand（仅复制，不写任何待办/数据库） */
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

  /* 调用后端巡检：POST /audit/pilot；返回 Promise<响应对象>
   * 用法：run(focus, caseId) 或 run({focus:[], caseId:'...'}) */
  function run(focus, caseId) {
    return new Promise(function (resolve, reject) {
      var f = focus, cid = caseId;
      if (focus && !isArr(focus) && typeof focus === 'object') {
        cid = focus.caseId || focus.case_id || caseId;
        f = focus.focus || [];
      }
      var payload = buildPayload(cid, f);
      if (!payload.case_id) { reject(new Error('缺少案件 ID。')); return; }
      var url = String(apiBase()).replace(/\/+$/, '') + '/audit/pilot';
      var body;
      try { body = JSON.stringify(payload); }
      catch (e0) { reject(new Error('请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)))); return; }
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

  function renderRefs(parent, refs) {
    if (!refs || !refs.length) return;
    var row = el('div', 'ap-row');
    row.appendChild(el('span', 'ap-empty', '引用：'));
    for (var i = 0; i < refs.length; i++) row.appendChild(el('span', 'ap-tag', refs[i]));
    parent.appendChild(row);
  }

  function renderResult(container, raw, state) {
    clear(container);
    var d = normalizeResult(raw);
    if (!d.ok) {
      var errBox = el('div', 'ap-err', '巡检失败：' + d.message + (d.code ? ('（' + d.code + '）') : ''));
      container.appendChild(errBox);
      return;
    }

    /* 需人工复核提示（始终显示） */
    container.appendChild(el('div', 'ap-review',
      '以下为只读巡检辅助结果，须由办案人员人工复核；不得作为定案、处罚或处分依据。涉及程序/法律事项请按当地规范执行并核实。'));

    /* 总述 */
    var secS = el('div', 'ap-sec');
    var sh = el('div', 'ap-sec-h');
    sh.appendChild(el('b', '', '巡检总述'));
    sh.appendChild(el('span', 'ap-badge dim', '候选记录 ' + d.candidate_count + ' 条'));
    sh.appendChild(el('span', 'ap-badge warn', '需人工复核'));
    secS.appendChild(sh);
    secS.appendChild(el('div', 'ap-explain', d.summary || '（模型未给出总述）'));
    container.appendChild(secS);

    var totalItems = d.issues.length + d.missing_items.length + d.suggested_todos.length;
    if (totalItems === 0) {
      var secE = el('div', 'ap-sec');
      secE.appendChild(el('b', 'ap-sec-h', '空结果说明'));
      secE.appendChild(el('div', 'ap-clar',
        '本次巡检未返回问题、缺失项或建议待办。这可能表示模型未发现明显问题，也可能表示模型输出格式不符；该结果不构成“案卷无问题”的结论，请结合真实案卷人工核查。'));
      container.appendChild(secE);
    }

    /* issues 卡片 */
    var secI = el('div', 'ap-sec');
    secI.appendChild(el('b', 'ap-sec-h', '发现的问题与风险（' + d.issues.length + ' 条）'));
    if (!d.issues.length) secI.appendChild(el('div', 'ap-empty', '未返回发现的问题。'));
    for (var i = 0; i < d.issues.length; i++) {
      (function (it) {
        var card = el('div', 'ap-card ' + it.severity);
        var row = el('div', 'ap-row');
        row.appendChild(el('span', 'ap-badge ' + it.severity, '严重度：' + severityLabel(it.severity)));
        row.appendChild(el('span', 'ap-badge dim', '维度：' + dimensionLabel(it.dimension)));
        row.appendChild(el('span', 'ap-badge prio', '优先级 P' + it.priority));
        card.appendChild(row);
        card.appendChild(el('div', 'ap-card-title', it.summary || '（无摘要）'));
        card.appendChild(el('div', 'ap-basis', '依据：' + (it.basis || '待核实')));
        renderRefs(card, it.refs);
        if (it.suggestion) card.appendChild(el('div', 'ap-sug', '建议：' + it.suggestion));
        secI.appendChild(card);
      })(d.issues[i]);
    }
    container.appendChild(secI);

    /* missing_items */
    var secM = el('div', 'ap-sec');
    secM.appendChild(el('b', 'ap-sec-h', '缺失环节与材料（' + d.missing_items.length + ' 条）'));
    if (!d.missing_items.length) secM.appendChild(el('div', 'ap-empty', '未返回缺失项。'));
    for (var j = 0; j < d.missing_items.length; j++) {
      (function (m) {
        var box = el('div', 'ap-miss');
        box.appendChild(el('div', 'ap-miss-item', '· ' + (m.item || '（未命名缺失项）')));
        if (m.why) box.appendChild(el('div', 'ap-miss-why', '为何重要：' + m.why));
        renderRefs(box, m.refs);
        secM.appendChild(box);
      })(d.missing_items[j]);
    }
    container.appendChild(secM);

    /* suggested_todos（只复制文本，不写待办） */
    var secT = el('div', 'ap-sec');
    secT.appendChild(el('b', 'ap-sec-h', '建议待办（' + d.suggested_todos.length + ' 条，仅复制文本，不自动写入待办）'));
    if (!d.suggested_todos.length) secT.appendChild(el('div', 'ap-empty', '未返回建议待办。'));
    for (var k = 0; k < d.suggested_todos.length; k++) {
      (function (t) {
        var card = el('div', 'ap-card');
        var row = el('div', 'ap-row');
        row.appendChild(el('span', 'ap-badge ' + (t.priority === 'high' ? 'high' : (t.priority === 'medium' ? 'medium' : 'low')),
          '优先级：' + todoPriorityLabel(t.priority)));
        var btnCopy = el('button', 'ap-btn mini', '复制文本');
        btnCopy.type = 'button';
        btnCopy.style.marginLeft = 'auto';
        btnCopy.onclick = function () {
          copyText(todoText(t)).then(function (ok) {
            btnCopy.textContent = ok ? '已复制' : '复制失败，请手动选择文本';
            if (ok) {
              setTimeout(function () { try { btnCopy.textContent = '复制文本'; } catch (e0) {} }, 1800);
            }
          });
        };
        row.appendChild(btnCopy);
        card.appendChild(row);
        card.appendChild(el('div', 'ap-card-title', t.title || '（无标题待办）'));
        if (t.reason) card.appendChild(el('div', 'ap-reason', '原因：' + t.reason));
        secT.appendChild(card);
      })(d.suggested_todos[k]);
    }
    container.appendChild(secT);
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.ap-root') : null;
    if (existing && existing.__xzAP) {
      var old = existing.__xzAP;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.status.className = 'ap-status';
        old.status.textContent = '';
      }
      return existing;
    }

    var root = el('div', 'ap-root');
    root.setAttribute('data-case', cid);
    var st = { caseId: cid, root: root, busy: false, disposed: false, result: null, status: null };

    var head = el('div', 'ap-head');
    head.appendChild(el('b', 'ap-title', '案卷矛盾与缺口巡检（大模型 · 只读真实案件数据）'));
    head.appendChild(el('span', 'ap-sub', '自动汇总本案真实记录，查找跨记录矛盾、缺失环节与风险；不编造库外内容'));
    root.appendChild(head);

    /* 关注维度多选（可选） */
    var frow = el('div', 'ap-focus');
    frow.appendChild(el('span', 'ap-focus-tip', '关注维度（可选，多选；不选则全面巡检）：'));
    var chips = [];
    for (var fi = 0; fi < FOCUS_OPTIONS.length; fi++) {
      (function (opt) {
        var lab = el('label', 'ap-chip');
        var cb = document.createElement('input');
        cb.type = 'checkbox';
        cb.value = opt.key;
        cb.onchange = function () {
          if (cb.checked) lab.className = 'ap-chip on';
          else lab.className = 'ap-chip';
        };
        lab.appendChild(cb);
        lab.appendChild(el('span', '', opt.label));
        frow.appendChild(lab);
        chips.push(cb);
      })(FOCUS_OPTIONS[fi]);
    }
    root.appendChild(frow);

    var trow = el('div', 'ap-row');
    var btnRun = el('button', 'ap-btn primary', '开始巡检');
    btnRun.type = 'button';
    var btnClear = el('button', 'ap-btn', '清空');
    btnClear.type = 'button';
    trow.appendChild(btnRun);
    trow.appendChild(btnClear);
    root.appendChild(trow);

    var status = el('div', 'ap-status');
    root.appendChild(status);
    root.appendChild(el('div', 'ap-hint',
      '巡检仅只读真实案件数据库（不写库、不读密钥），由后端调用已配置大模型（未配置时请先在设置中配置 DeepSeek）；结果仅作办案辅助，必须人工复核。'));

    var result = el('div', 'ap-results');
    root.appendChild(result);

    function selectedFocus() {
      var out = [];
      for (var i = 0; i < chips.length; i++) { if (chips[i].checked) out.push(chips[i].value); }
      return out;
    }

    function doRun() {
      if (st.busy) return;
      if (!st.caseId) {
        status.className = 'ap-status err';
        status.textContent = '缺少案件 ID，无法巡检。';
        return;
      }
      st.busy = true;
      btnRun.disabled = true;
      btnRun.textContent = '巡检中…';
      status.className = 'ap-status';
      status.textContent = '正在只读汇总案件记录并调用大模型巡检，请稍候…（可能需要数十秒）';
      run(selectedFocus(), st.caseId).then(function (d) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '开始巡检';
        renderResult(result, d, st);
        if (d && d.ok !== false) {
          var nr = isArr(d.issues) ? d.issues.length : 0;
          var nm = isArr(d.missing_items) ? d.missing_items.length : 0;
          var nt = isArr(d.suggested_todos) ? d.suggested_todos.length : 0;
          status.className = 'ap-status ok';
          status.textContent = '巡检完成：问题 ' + nr + ' 条，缺失项 ' + nm + ' 条，建议待办 ' + nt +
            ' 条（候选记录 ' + (d.candidate_count != null ? d.candidate_count : 0) + ' 条；须人工复核）。';
        } else {
          status.className = 'ap-status err';
          status.textContent = '巡检失败：' + String((d && (d.message || d.error)) || '后端返回 ok=false');
        }
      }).catch(function (err) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '开始巡检';
        status.className = 'ap-status err';
        status.textContent = '巡检失败：' + (err && err.message ? err.message : String(err));
        clear(result);
        result.appendChild(el('div', 'ap-err', '后端不可用或返回异常：' + (err && err.message ? err.message : String(err))));
      });
    }

    btnRun.onclick = doRun;
    btnClear.onclick = function () {
      if (st.busy) return;
      clear(result);
      status.className = 'ap-status';
      status.textContent = '';
    };

    root.__xzAP = st;
    st.result = result;
    st.status = status;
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
      formatSummary: formatSummary,
      normalizeFocus: normalizeFocus,
      severityLabel: severityLabel,
      dimensionLabel: dimensionLabel,
      normPriority: normPriority,
      normTodoPriority: normTodoPriority,
      todoText: todoText,
      clampInt: clampInt,
      FOCUS_OPTIONS: FOCUS_OPTIONS
    }
  };
  G.XzAuditPilot = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
