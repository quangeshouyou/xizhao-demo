/* innov_actionsuggest.js - 犀照「全流程智能工作台 · 今日行动建议」前端面板
 * 挂载：案件详情/工作台 → window.XzActionSuggest.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/actions/suggest'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /actions/suggest -> XzActionSuggest
 *      请求 { case_id?: 可选聚焦案件, limit?: 8 }；响应见 c_app/xz_actionsuggest.h
 * 展示：标题、生成按钮（带当前 caseId 偏置，loading 禁用）、日期与候选统计徽章
 *      （期限/待办/问题/线索/案件数量）、top_actions 卡片（优先级序号、紧急度颜色、类别徽章、
 *      标题、理由、refs 标签）、summary、notes、空结果说明、人工复核提示；
 *      支持复制 Markdown / 导出 .md / 复制 JSON；错误如实显示后端 message；支持清空。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：normalizeResult / buildPayload / formatSummary / toMarkdown / toJsonText 等挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzActionSuggest && G.XzActionSuggest.attachCaseDetail) return;

  var STYLE_ID = 'xzActionSuggestStyle';
  var injected = false;
  var DEFAULT_LIMIT = 8;
  var MAX_LIMIT = 15;
  var MAX_REFS = 4;
  var MAX_NOTES = 6;
  var CAT_LABEL = { deadline: '期限', todo: '待办', evidence: '证据', clue: '线索', review: '复核', other: '其他' };
  var URG_LABEL = { high: '高', medium: '中', low: '低' };
  var URG_RANK = { high: 0, medium: 1, low: 2 };

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }

  function clampInt(v, min, max, def) {
    var n = typeof v === 'number' ? v : parseInt(v, 10);
    if (isNaN(n)) return def;
    if (n < min) return min;
    if (n > max) return max;
    return Math.round(n);
  }

  function strArr(v, maxN) {
    var out = [];
    if (!isArr(v)) return out;
    for (var i = 0; i < v.length; i++) {
      if (typeof v[i] === 'string' && v[i]) {
        var dup = false;
        for (var j = 0; j < out.length; j++) { if (out[j] === v[i]) { dup = true; break; } }
        if (!dup) out.push(v[i]);
        if (maxN && out.length >= maxN) break;
      }
    }
    return out;
  }

  function normCategory(c) {
    var t = trim(c).toLowerCase();
    if (t === 'deadline' || t === 'deadlines' || t === '期限') return 'deadline';
    if (t === 'todo' || t === 'todos' || t === '待办') return 'todo';
    if (t === 'evidence' || t === '证据') return 'evidence';
    if (t === 'clue' || t === 'clues' || t === '线索') return 'clue';
    if (t === 'review' || t === 'issue' || t === 'issues' || t === 'health' || t === '巡检' || t === '复核') return 'review';
    return 'other';
  }
  function normUrgency(u) {
    var t = trim(u).toLowerCase();
    if (t === 'high' || t === 'critical' || t === 'urgent' || t === '高') return 'high';
    if (t === 'low' || t === 'info' || t === '低') return 'low';
    return 'medium';
  }
  function catLabel(c) { var k = normCategory(c); return CAT_LABEL[k] || CAT_LABEL.other; }
  function urgencyLabel(u) { var k = normUrgency(u); return URG_LABEL[k] || URG_LABEL.medium; }

  /* 统计计数规范化：deadline/todo/issue/clue/case 非负整数 */
  function normalizeCounts(c) {
    var o = { deadline: 0, todo: 0, issue: 0, clue: 0, case: 0 };
    if (!c || typeof c !== 'object') return o;
    o.deadline = clampInt(c.deadline, 0, 1000000, 0);
    o.todo = clampInt(c.todo, 0, 1000000, 0);
    o.issue = clampInt(c.issue, 0, 1000000, 0);
    o.clue = clampInt(c.clue, 0, 1000000, 0);
    o.case = clampInt(c.case, 0, 1000000, 0);
    return o;
  }

  /* 构造请求体：{ case_id?: 聚焦案件, limit?: 1..15 } */
  function buildPayload(opts) {
    var o = (typeof opts === 'string') ? { caseId: opts } : ((opts && typeof opts === 'object') ? opts : {});
    var cid = trim(o.caseId != null ? o.caseId : (o.case_id != null ? o.case_id : ''));
    var payload = {};
    if (cid) payload.case_id = cid;
    if (o.limit != null && o.limit !== '') payload.limit = clampInt(o.limit, 1, MAX_LIMIT, DEFAULT_LIMIT);
    return payload;
  }

  /* 规范化后端响应（保持契约字段；缺省补安全默认值，不伪造任何数据） */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, code: 'BAD_RESPONSE', message: '后端未返回有效结果。', error: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'action_suggest'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '生成今日行动建议失败'),
        error: str(d.error || d.message || '生成今日行动建议失败')
      };
    }
    var out = {
      ok: true,
      tool: str(d.tool || 'action_suggest'),
      date: str(d.date),
      candidate_count: clampInt(d.candidate_count, 0, 1000000, 0),
      counts: normalizeCounts(d.counts),
      top_actions: [],
      summary: str(d.summary),
      notes: [],
      requires_human_review: true
    };
    var ra = isArr(d.top_actions) ? d.top_actions : [];
    for (var i = 0; i < ra.length; i++) {
      var it = ra[i];
      if (!it || typeof it !== 'object') continue;
      var refs = strArr(it.refs, MAX_REFS);
      if (!refs.length) continue; /* 无可追溯引用：丢弃（与后端反幻觉策略一致） */
      out.top_actions.push({
        priority: clampInt(it.priority, 1, 999, i + 1),
        title: str(it.title),
        reason: str(it.reason),
        category: normCategory(it.category),
        urgency: normUrgency(it.urgency),
        refs: refs,
        _idx: i
      });
    }
    /* 按紧急度 高>中>低 + 后端 priority 升序稳定排序，并重编 priority=1..N（防御性兜底） */
    out.top_actions = out.top_actions.map(function (x) { return x; }).sort(function (a, b) {
      var ua = URG_RANK[a.urgency], ub = URG_RANK[b.urgency];
      if (ua !== ub) return ua - ub;
      if (a.priority !== b.priority) return a.priority - b.priority;
      return a._idx - b._idx;
    });
    for (var k = 0; k < out.top_actions.length; k++) {
      out.top_actions[k].priority = k + 1;
      delete out.top_actions[k]._idx;
    }
    var na = isArr(d.notes) ? d.notes : [];
    for (var j = 0; j < na.length && out.notes.length < MAX_NOTES; j++) {
      if (typeof na[j] === 'string' && na[j]) out.notes.push(na[j]);
    }
    out.requires_human_review = true;
    return out;
  }

  /* 可读文本摘要（用于测试/摘要） */
  function formatSummary(raw) {
    var d = normalizeResult(raw);
    if (!d.ok) return '生成失败（' + d.code + '）：' + d.message;
    var lines = [];
    lines.push('日期：' + (d.date || '（未知）') + '；候选 ' + d.candidate_count + ' 条（期限 ' + d.counts.deadline +
      ' / 待办 ' + d.counts.todo + ' / 问题 ' + d.counts.issue + ' / 线索 ' + d.counts.clue + ' / 案件 ' + d.counts.case + '）');
    lines.push('总述：' + (d.summary || '（无）'));
    lines.push('今日行动建议：' + d.top_actions.length + ' 条');
    for (var i = 0; i < d.top_actions.length; i++) {
      var a = d.top_actions[i];
      lines.push('  ' + a.priority + '. [' + urgencyLabel(a.urgency) + '/' + catLabel(a.category) + '] ' +
        a.title + (a.reason ? ' — ' + a.reason : '') + ' refs=' + a.refs.join(','));
    }
    for (var j = 0; j < d.notes.length; j++) lines.push('备注：' + d.notes[j]);
    lines.push('需人工复核：是（仅办案辅助，不作为定案或处分依据）');
    return lines.join('\n');
  }

  /* Markdown 文本（用于复制/导出 .md） */
  function toMarkdown(raw) {
    var d = normalizeResult(raw);
    if (!d.ok) return '';
    var L = [];
    L.push('# 今日行动建议（' + (d.date || '') + '）');
    L.push('');
    L.push('- 候选统计：期限 ' + d.counts.deadline + ' 条 / 待办 ' + d.counts.todo + ' 条 / 问题 ' +
      d.counts.issue + ' 条 / 线索 ' + d.counts.clue + ' 条 / 案件 ' + d.counts.case + ' 条（合计 ' + d.candidate_count + ' 条）');
    L.push('- 总述：' + (d.summary || '（无）'));
    L.push('');
    L.push('## 今日优先行动');
    L.push('');
    if (!d.top_actions.length) {
      L.push('本次未返回可追溯的行动建议（可能暂无紧迫事项或模型输出缺少真实引用），请结合真实案卷人工核查。');
      L.push('');
    }
    for (var i = 0; i < d.top_actions.length; i++) {
      var a = d.top_actions[i];
      L.push((a.priority) + '. **' + a.title + '** [' + urgencyLabel(a.urgency) + '紧急 · ' + catLabel(a.category) + ']');
      if (a.reason) L.push('   - 理由：' + a.reason);
      if (a.refs.length) L.push('   - 依据：' + a.refs.join('、'));
      L.push('');
    }
    if (d.notes.length) {
      L.push('## 备注');
      L.push('');
      for (var j = 0; j < d.notes.length; j++) L.push('- ' + d.notes[j]);
      L.push('');
    }
    L.push('> 以上为只读辅助结果，须由办案人员人工复核；不得作为定案、处罚或处分依据。');
    L.push('');
    return L.join('\n');
  }

  /* JSON 文本（用于复制 JSON） */
  function toJsonText(raw) {
    var d = normalizeResult(raw);
    if (!d.ok) return JSON.stringify(d);
    return JSON.stringify({
      ok: true, tool: d.tool, date: d.date, candidate_count: d.candidate_count, counts: d.counts,
      top_actions: d.top_actions, summary: d.summary, notes: d.notes, requires_human_review: true
    }, null, 2);
  }

  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.as-root{margin:6px 0 4px;border:1px solid rgba(99,102,241,.32);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,249,253,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.as-root *{box-sizing:border-box}',
      '.as-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.as-title{font-size:14px;font-weight:700}',
      '.as-sub{font-size:10.5px;color:#7a879f}',
      '.as-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.as-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.as-btn:hover{border-color:rgba(99,102,241,.6);color:#4338ca;background:rgba(99,102,241,.06)}',
      '.as-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.as-btn.primary{background:linear-gradient(120deg,#4f46e5,#818cf8);border-color:transparent;color:#fff;font-weight:700}',
      '.as-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.as-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.as-status.err{color:#a32857}.as-status.ok{color:#1e7d4f}',
      '.as-hint{font-size:10px;color:#8b96ab}',
      '.as-review{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.15);border:1px solid rgba(255,196,102,.45);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '.as-results{display:flex;flex-direction:column;gap:8px}',
      '.as-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.as-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.as-sec-h b{font-size:12.5px}',
      '.as-row{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.as-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.as-badge.high{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.45);color:#a32857}',
      '.as-badge.medium{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.as-badge.low{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.as-badge.cat{background:rgba(14,165,233,.10);border-color:rgba(14,165,233,.35);color:#0b6a8a}',
      '.as-badge.prio{background:rgba(99,102,241,.10);border-color:rgba(99,102,241,.35);color:#4338ca}',
      '.as-badge.date{background:rgba(99,102,241,.08);border-color:rgba(99,102,241,.32);color:#4338ca}',
      '.as-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.as-explain{font-size:11px;color:#3d4a63;white-space:pre-wrap;word-break:break-word}',
      '.as-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #94a3b8;border-radius:9px;background:#fff;padding:8px 10px;display:flex;flex-direction:column;gap:4px}',
      '.as-card.high{border-left-color:#ff5da2}.as-card.medium{border-left-color:#f5b64b}.as-card.low{border-left-color:#94a3b8}',
      '.as-card-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.as-reason{font-size:10.5px;color:#4338ca;background:rgba(99,102,241,.05);border-radius:7px;padding:3px 7px;word-break:break-word}',
      '.as-tag{font-size:9.5px;padding:1px 6px;border-radius:6px;border:1px solid rgba(14,165,233,.3);background:rgba(14,165,233,.06);color:#0b6a8a;word-break:break-all}',
      '.as-empty{font-size:11px;color:#7a879f;padding:3px 2px}',
      '.as-clar{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.14);border-radius:7px;padding:4px 8px;word-break:break-word}',
      '.as-err{font-size:10.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.3);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '.as-note{font-size:10.5px;color:#51607a;word-break:break-word}',
      '@media(max-width:760px){.as-root{padding:10px}}'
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

  /* 复制文本：优先 Clipboard API，降级 textarea + execCommand（只复制，不写库/文件） */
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

  /* 导出 .md：Blob + 临时 <a download> 下载（仅本地导出，不写数据库） */
  function downloadMd(name, text) {
    try {
      var blob = new Blob([str(text)], { type: 'text/markdown;charset=utf-8' });
      var url = (typeof URL !== 'undefined' && URL.createObjectURL) ? URL.createObjectURL(blob) : '';
      if (!url) return false;
      var a = document.createElement('a');
      a.href = url;
      a.download = name || '今日行动建议.md';
      a.style.display = 'none';
      (document.body || document.documentElement).appendChild(a);
      a.click();
      setTimeout(function () {
        try { if (a.parentNode) a.parentNode.removeChild(a); } catch (e0) {}
        try { URL.revokeObjectURL(url); } catch (e1) {}
      }, 800);
      return true;
    } catch (e2) { return false; }
  }

  /* 调用后端：POST /actions/suggest；返回 Promise<响应对象>
   * 用法：run('case_demo_1') 或 run({ caseId:'...', limit:8 }) 或 run()（全局） */
  function run(opts) {
    return new Promise(function (resolve, reject) {
      var o = opts;
      if (typeof opts === 'string') o = { caseId: opts };
      var payload = buildPayload(o || {});
      var url = String(apiBase()).replace(/\/+$/, '') + '/actions/suggest';
      var body;
      try { body = JSON.stringify(payload); }
      catch (e0) { reject(new Error('请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)))); return; }
      if (typeof fetch === 'function') {
        fetch(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: body })
          .then(function (res) {
            return res.text().then(function (txt) {
              var d = null;
              try { d = JSON.parse(txt); } catch (e1) { d = null; }
              if (!res.ok) {
                var msg = (d && (d.message || d.error)) ? (d.message || d.error) : clip(txt, 200);
                reject(new Error('HTTP ' + res.status + '：' + msg));
                return;
              }
              if (!d || typeof d !== 'object') { reject(new Error('后端返回不是合法 JSON：' + clip(txt, 200))); return; }
              resolve(d);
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
            var d = null;
            try { d = JSON.parse(txt); } catch (e2) { d = null; }
            if (xhr.status < 200 || xhr.status >= 300) {
              var msg = (d && (d.message || d.error)) ? (d.message || d.error) : clip(txt, 200);
              reject(new Error('HTTP ' + xhr.status + '：' + msg));
              return;
            }
            if (!d || typeof d !== 'object') { reject(new Error('后端返回不是合法 JSON：' + clip(txt, 200))); return; }
            resolve(d);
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
    var row = el('div', 'as-row');
    row.appendChild(el('span', 'as-empty', '依据：'));
    for (var i = 0; i < refs.length; i++) row.appendChild(el('span', 'as-tag', refs[i]));
    parent.appendChild(row);
  }

  function renderResult(container, raw, state) {
    clear(container);
    var d = normalizeResult(raw);
    if (!d.ok) {
      container.appendChild(el('div', 'as-err', '生成失败：' + d.message + (d.code ? ('（' + d.code + '）') : '')));
      return;
    }

    /* 需人工复核提示（始终显示） */
    container.appendChild(el('div', 'as-review',
      '以下为只读工作台辅助结果，须由办案人员人工复核；不得作为定案、处罚或处分依据。所有建议均应回到真实案卷核对。'));

    /* 日期与候选统计徽章 */
    var stats = el('div', 'as-sec');
    var sh = el('div', 'as-sec-h');
    sh.appendChild(el('b', '', '候选全景'));
    sh.appendChild(el('span', 'as-badge date', '日期 ' + (d.date || '—')));
    sh.appendChild(el('span', 'as-badge prio', '候选记录 ' + d.candidate_count + ' 条'));
    sh.appendChild(el('span', 'as-badge high', '期限 ' + d.counts.deadline));
    sh.appendChild(el('span', 'as-badge cat', '待办 ' + d.counts.todo));
    sh.appendChild(el('span', 'as-badge medium', '问题 ' + d.counts.issue));
    sh.appendChild(el('span', 'as-badge cat', '线索 ' + d.counts.clue));
    sh.appendChild(el('span', 'as-badge low', '案件 ' + d.counts.case));
    sh.appendChild(el('span', 'as-badge warn', '需人工复核'));
    stats.appendChild(sh);
    stats.appendChild(el('div', 'as-explain', d.summary || '（模型未给出总述）'));
    container.appendChild(stats);

    /* 导出操作行 */
    var ops = el('div', 'as-row');
    var btnMd = el('button', 'as-btn mini', '复制 Markdown');
    btnMd.type = 'button';
    var btnFile = el('button', 'as-btn mini', '导出 .md');
    btnFile.type = 'button';
    var btnJson = el('button', 'as-btn mini', '复制 JSON');
    btnJson.type = 'button';
    btnMd.onclick = function () {
      copyText(toMarkdown(d)).then(function (ok) {
        btnMd.textContent = ok ? '已复制 Markdown' : '复制失败，请手动选择';
        if (ok) setTimeout(function () { try { btnMd.textContent = '复制 Markdown'; } catch (e0) {} }, 1800);
      });
    };
    btnFile.onclick = function () {
      var ok = downloadMd('今日行动建议_' + (d.date || '') + '.md', toMarkdown(d));
      btnFile.textContent = ok ? '已导出 .md' : '导出失败';
      setTimeout(function () { try { btnFile.textContent = '导出 .md'; } catch (e1) {} }, 1800);
    };
    btnJson.onclick = function () {
      copyText(toJsonText(d)).then(function (ok) {
        btnJson.textContent = ok ? '已复制 JSON' : '复制失败';
        if (ok) setTimeout(function () { try { btnJson.textContent = '复制 JSON'; } catch (e2) {} }, 1800);
      });
    };
    ops.appendChild(btnMd);
    ops.appendChild(btnFile);
    ops.appendChild(btnJson);
    container.appendChild(ops);

    /* top_actions 卡片 */
    var secA = el('div', 'as-sec');
    secA.appendChild(el('b', 'as-sec-h', '今日优先行动（' + d.top_actions.length + ' 条）'));
    if (!d.top_actions.length) {
      secA.appendChild(el('div', 'as-clar',
        '本次未返回可追溯的行动建议。可能表示今日暂无紧迫事项，也可能表示模型输出缺少真实引用已被丢弃；该结果不构成“无事项”的结论，请结合真实案卷人工核查。'));
    }
    for (var i = 0; i < d.top_actions.length; i++) {
      (function (a) {
        var card = el('div', 'as-card ' + a.urgency);
        var row = el('div', 'as-row');
        row.appendChild(el('span', 'as-badge prio', 'P' + a.priority));
        row.appendChild(el('span', 'as-badge ' + a.urgency, '紧急度：' + urgencyLabel(a.urgency)));
        row.appendChild(el('span', 'as-badge cat', '类别：' + catLabel(a.category)));
        card.appendChild(row);
        card.appendChild(el('div', 'as-card-title', a.title || '（无标题行动）'));
        if (a.reason) card.appendChild(el('div', 'as-reason', '理由：' + a.reason));
        renderRefs(card, a.refs);
        secA.appendChild(card);
      })(d.top_actions[i]);
    }
    container.appendChild(secA);

    /* notes */
    if (d.notes.length) {
      var secN = el('div', 'as-sec');
      secN.appendChild(el('b', 'as-sec-h', '备注与提醒（' + d.notes.length + ' 条）'));
      for (var j = 0; j < d.notes.length; j++) {
        secN.appendChild(el('div', 'as-note', '· ' + d.notes[j]));
      }
      container.appendChild(secN);
    }
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.as-root') : null;
    if (existing && existing.__xzAS) {
      var old = existing.__xzAS;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.status.className = 'as-status';
        old.status.textContent = '';
      }
      return existing;
    }

    var root = el('div', 'as-root');
    root.setAttribute('data-case', cid);
    var st = { caseId: cid, root: root, busy: false, disposed: false, result: null, status: null };

    var head = el('div', 'as-head');
    head.appendChild(el('b', 'as-title', '今日行动建议（大模型 · 汇总期限/待办/问题/线索）'));
    root.appendChild(head);
    root.appendChild(el('span', 'as-sub',
      '只读汇总库内期限、待办、巡检问题、询问线索与案件状态，由已配置大模型按紧急度排序给出今日优先行动；引用均须来自真实候选，不编造。'));

    var trow = el('div', 'as-tools');
    var btnRun = el('button', 'as-btn primary', '生成今日行动建议');
    btnRun.type = 'button';
    var btnClear = el('button', 'as-btn', '清空');
    btnClear.type = 'button';
    trow.appendChild(btnRun);
    trow.appendChild(btnClear);
    root.appendChild(trow);

    var status = el('div', 'as-status');
    root.appendChild(status);
    root.appendChild(el('div', 'as-hint',
      '仅只读真实数据库（不写库、不读密钥）；未配置大模型时请先在设置中配置 DeepSeek。结果仅作办案辅助，必须人工复核。' +
      '已绑定案件时优先聚焦该案，未绑定时汇总全局。'));

    var result = el('div', 'as-results');
    root.appendChild(result);

    function doRun() {
      if (st.busy) return;
      st.busy = true;
      btnRun.disabled = true;
      btnRun.textContent = '生成中…';
      status.className = 'as-status';
      status.textContent = '正在只读汇总案件全景并调用大模型排序，请稍候…（可能需要数十秒）';
      run(st.caseId ? { caseId: st.caseId } : {}).then(function (d) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '生成今日行动建议';
        renderResult(result, d, st);
        if (d && d.ok !== false) {
          var na = isArr(d.top_actions) ? d.top_actions.length : 0;
          status.className = 'as-status ok';
          status.textContent = '生成完成：今日行动建议 ' + na + ' 条（候选记录 ' +
            (d.candidate_count != null ? d.candidate_count : 0) + ' 条；须人工复核）。';
        } else {
          status.className = 'as-status err';
          status.textContent = '生成失败：' + String((d && (d.message || d.error)) || '后端返回 ok=false');
        }
      }).catch(function (err) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '生成今日行动建议';
        status.className = 'as-status err';
        status.textContent = '生成失败：' + (err && err.message ? err.message : String(err));
        clear(result);
        result.appendChild(el('div', 'as-err', '后端不可用或返回异常：' + (err && err.message ? err.message : String(err))));
      });
    }

    btnRun.onclick = doRun;
    btnClear.onclick = function () {
      if (st.busy) return;
      clear(result);
      status.className = 'as-status';
      status.textContent = '';
    };

    root.__xzAS = st;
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
      normalizeCounts: normalizeCounts,
      buildPayload: buildPayload,
      formatSummary: formatSummary,
      toMarkdown: toMarkdown,
      toJsonText: toJsonText,
      normCategory: normCategory,
      normUrgency: normUrgency,
      catLabel: catLabel,
      urgencyLabel: urgencyLabel,
      clampInt: clampInt,
      CAT_LABEL: CAT_LABEL,
      URG_LABEL: URG_LABEL
    }
  };
  G.XzActionSuggest = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
