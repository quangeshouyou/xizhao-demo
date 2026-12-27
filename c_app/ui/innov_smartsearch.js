/* innov_smartsearch.js - 犀照「全流程智能检索 · 相似案推荐（大模型）」前端面板
 * 挂载：案件详情 → window.XzSmartSearch.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/search/smart'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /search/smart -> XzSmartSearch
 *      请求 { query, limit?, case_id? }；响应见 c_app/xz_smartsearch.h
 * 展示：查询理解与过滤条件、总结回答、命中列表（类型徽章/所属案件/标题/摘要片段/相关度/理由）、
 *       相似案件卡片（标题/相似点/得分）、待澄清；错误如实展示后端 message；空结果如实显示。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：normalizeResult / buildPayload / formatSummary 等挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzSmartSearch && G.XzSmartSearch.attachCaseDetail) return;

  var STYLE_ID = 'xzSmartSearchStyle';
  var injected = false;
  var TYPE_LABEL = { case: '案件', evidence: '证据', document: '文书', memory: '记忆', clue: '线索' };
  var TYPE_CLS = { case: 'info', evidence: 'ok', document: 'warn', memory: 'muted', clue: 'err' };
  var MAX_LIMIT = 50;

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }

  function typeLabel(t) {
    var k = str(t);
    return TYPE_LABEL[k] ? TYPE_LABEL[k] : (k || '条目');
  }
  function clamp01(v) {
    var n = typeof v === 'number' ? v : parseFloat(v);
    if (n !== n || isNaN(n)) return 0;
    if (n < 0) return 0;
    if (n > 1) return 1;
    return n;
  }
  function strArr(v) {
    var out = [];
    if (!isArr(v)) return out;
    for (var i = 0; i < v.length; i++) {
      if (typeof v[i] === 'string' && v[i]) out.push(v[i]);
    }
    return out;
  }
  function scoreText(v) {
    var n = clamp01(v);
    return (Math.round(n * 100) / 100).toFixed(2);
  }

  /* 构造请求体：{query, limit?, case_id?} */
  function buildPayload(query, opts) {
    opts = opts || {};
    var payload = { query: str(query).replace(/^\s+|\s+$/g, '') };
    var lim = opts.limit != null ? parseInt(opts.limit, 10) : 10;
    if (isNaN(lim) || lim < 1) lim = 10;
    if (lim > MAX_LIMIT) lim = MAX_LIMIT;
    payload.limit = lim;
    var cid = opts.caseId != null ? str(opts.caseId) : (opts.case_id != null ? str(opts.case_id) : '');
    if (cid) payload.case_id = cid;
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
        tool: str(d.tool || 'smart_search'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '检索失败'),
        error: str(d.error || d.message || '检索失败')
      };
    }
    var f = (d.filters && typeof d.filters === 'object') ? d.filters : {};
    var rs = isArr(d.results) ? d.results : [];
    var rel = isArr(d.related_cases) ? d.related_cases : [];
    var out = {
      ok: true,
      tool: str(d.tool || 'smart_search'),
      query: str(d.query),
      candidate_count: typeof d.candidate_count === 'number' ? d.candidate_count : (parseInt(d.candidate_count, 10) || 0),
      interpretation: str(d.interpretation),
      filters: { keywords: strArr(f.keywords), case_ids: strArr(f.case_ids), types: strArr(f.types) },
      results: [],
      related_cases: [],
      summary: str(d.summary),
      clarifications: strArr(d.clarifications),
      requires_human_review: d.requires_human_review === true
    };
    for (var i = 0; i < rs.length; i++) {
      var r = rs[i];
      if (!r || typeof r !== 'object') continue;
      var ty = str(r.type || 'case');
      out.results.push({
        ref_id: str(r.ref_id),
        type: TYPE_LABEL[ty] ? ty : (ty || 'case'),
        case_id: str(r.case_id),
        case_title: str(r.case_title),
        title: str(r.title) || str(r.ref_id) || '未命名条目',
        snippet: str(r.snippet),
        score: clamp01(r.score),
        reason: str(r.reason)
      });
    }
    for (var j = 0; j < rel.length; j++) {
      var c = rel[j];
      if (!c || typeof c !== 'object') continue;
      out.related_cases.push({
        case_id: str(c.case_id),
        title: str(c.title) || str(c.case_id) || '未命名案件',
        reason: str(c.reason),
        score: clamp01(c.score)
      });
    }
    return out;
  }

  /* 可读文本摘要（用于页面摘要/导出/测试） */
  function formatSummary(raw) {
    var d = normalizeResult(raw);
    if (!d.ok) return '检索失败（' + d.code + '）：' + d.message;
    var lines = [];
    lines.push('查询：' + (d.query || '（空）'));
    lines.push('理解：' + (d.interpretation || '（无）'));
    var fl = [];
    if (d.filters.keywords.length) fl.push('关键词=' + d.filters.keywords.join('/'));
    if (d.filters.case_ids.length) fl.push('案件=' + d.filters.case_ids.join('/'));
    if (d.filters.types.length) fl.push('类型=' + d.filters.types.join('/'));
    lines.push('过滤：' + (fl.length ? fl.join('；') : '（无）'));
    lines.push('命中：' + d.results.length + ' 条（候选池 ' + d.candidate_count + ' 条）');
    for (var i = 0; i < d.results.length; i++) {
      var r = d.results[i];
      lines.push('  ' + (i + 1) + '. [' + typeLabel(r.type) + '] ' + r.title + '（相关度 ' + scoreText(r.score) + '）' + (r.reason ? ' — ' + r.reason : ''));
    }
    lines.push('相似案件：' + d.related_cases.length + ' 个');
    for (var j = 0; j < d.related_cases.length; j++) {
      var c = d.related_cases[j];
      lines.push('  - ' + c.title + '（得分 ' + scoreText(c.score) + '）' + (c.reason ? '：' + c.reason : ''));
    }
    lines.push('总结：' + (d.summary || '（无）'));
    if (d.clarifications.length) lines.push('待澄清：' + d.clarifications.join('；'));
    return lines.join('\n');
  }

  /* 过滤条件标签列表（便于 UI 与测试） */
  function filterTokens(filters) {
    var f = (filters && typeof filters === 'object') ? filters : {};
    var out = [];
    var kw = strArr(f.keywords), ci = strArr(f.case_ids), ty = strArr(f.types);
    var i;
    for (i = 0; i < kw.length; i++) out.push({ kind: '关键词', text: kw[i] });
    for (i = 0; i < ci.length; i++) out.push({ kind: '案件', text: ci[i] });
    for (i = 0; i < ty.length; i++) out.push({ kind: '类型', text: typeLabel(ty[i]) });
    return out;
  }

  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.ass-root{margin:6px 0 4px;border:1px solid rgba(99,102,241,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,247,255,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.ass-root *{box-sizing:border-box}',
      '.ass-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.ass-title{font-size:14px;font-weight:700}',
      '.ass-sub{font-size:10.5px;color:#7a879f}',
      '.ass-search{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.ass-input{flex:1 1 260px;min-width:180px;height:30px;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:12px;padding:0 9px;outline:none}',
      '.ass-input:focus{border-color:rgba(99,102,241,.7);box-shadow:0 0 0 2px rgba(99,102,241,.12)}',
      '.ass-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.ass-btn:hover{border-color:rgba(99,102,241,.6);color:#4338ca;background:rgba(99,102,241,.06)}',
      '.ass-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.ass-btn.primary{background:linear-gradient(120deg,#4f46e5,#6366f1);border-color:transparent;color:#fff;font-weight:700}',
      '.ass-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.ass-status.err{color:#a32857}.ass-status.ok{color:#1e7d4f}',
      '.ass-hint{font-size:10px;color:#8b96ab}',
      '.ass-results{display:flex;flex-direction:column;gap:8px}',
      '.ass-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.ass-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.ass-sec-h b{font-size:12.5px}',
      '.ass-row{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.ass-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.ass-badge.info{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.ass-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.ass-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.ass-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.ass-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.ass-tag{font-size:10px;padding:1px 6px;border-radius:6px;border:1px solid rgba(99,102,241,.28);background:rgba(99,102,241,.06);color:#4338ca;word-break:break-all}',
      '.ass-explain{font-size:11px;color:#3d4a63;white-space:pre-wrap;word-break:break-word}',
      '.ass-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #6366f1;border-radius:9px;background:#fff;padding:8px 10px;display:flex;flex-direction:column;gap:4px}',
      '.ass-card.case{border-left-color:#0ea5e9}',
      '.ass-card.clickable{cursor:pointer}',
      '.ass-card.clickable:hover{border-color:rgba(99,102,241,.55);background:rgba(99,102,241,.03)}',
      '.ass-card-title{font-size:12px;font-weight:700;word-break:break-word}',
      '.ass-snippet{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.ass-reason{font-size:10.5px;color:#4338ca;background:rgba(99,102,241,.05);border-radius:7px;padding:3px 7px;word-break:break-word}',
      '.ass-clar{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.14);border-radius:7px;padding:3px 7px;word-break:break-word}',
      '.ass-code{font-family:Consolas,Menlo,monospace;font-size:10px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.ass-empty{font-size:11px;color:#8b96ab;padding:2px}',
      '@media(max-width:760px){.ass-root{padding:10px}}'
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

  /* 调用后端检索：POST /search/smart；返回 Promise<响应对象> */
  function search(query, opts) {
    return new Promise(function (resolve, reject) {
      var payload = buildPayload(query, opts);
      if (!payload.query) { reject(new Error('请输入检索内容。')); return; }
      var url = String(apiBase()).replace(/\/+$/, '') + '/search/smart';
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

  function emitPick(state, item) {
    if (!item) return;
    try {
      if (typeof state.onPick === 'function') state.onPick(item);
    } catch (e0) {}
    try {
      var ev;
      if (typeof CustomEvent === 'function') {
        ev = new CustomEvent('xz-smartsearch-pick', { detail: item, bubbles: true });
      } else {
        ev = document.createEvent('CustomEvent');
        ev.initCustomEvent('xz-smartsearch-pick', true, false, item);
      }
      if (state.root && state.root.dispatchEvent) state.root.dispatchEvent(ev);
    } catch (e1) {}
  }

  function renderResult(container, raw, state) {
    clear(container);
    var d = normalizeResult(raw);
    if (!d.ok) {
      var errBox = el('div', 'ass-clar');
      errBox.textContent = '检索失败：' + d.message + (d.code ? ('（' + d.code + '）') : '');
      container.appendChild(errBox);
      return;
    }
    /* 查询理解与过滤条件 */
    var secI = el('div', 'ass-sec');
    var ih = el('div', 'ass-sec-h');
    ih.appendChild(el('b', '', '查询理解'));
    ih.appendChild(el('span', 'ass-code', d.query || '—'));
    ih.appendChild(el('span', 'ass-badge info', '候选池 ' + d.candidate_count + ' 条'));
    secI.appendChild(ih);
    if (d.interpretation) secI.appendChild(el('div', 'ass-explain', d.interpretation));
    var toks = filterTokens(d.filters);
    var tw = el('div', 'ass-row');
    if (!toks.length) tw.appendChild(el('span', 'ass-empty', '模型未提取过滤条件'));
    for (var t = 0; t < toks.length; t++) tw.appendChild(el('span', 'ass-tag', toks[t].kind + '：' + toks[t].text));
    secI.appendChild(tw);
    container.appendChild(secI);

    /* 总结回答 */
    var secS = el('div', 'ass-sec');
    secS.appendChild(el('b', 'ass-sec-h', '总结回答'));
    secS.appendChild(el('div', 'ass-explain', d.summary || '（模型未给出总结）'));
    container.appendChild(secS);

    /* 命中列表 */
    var secR = el('div', 'ass-sec');
    secR.appendChild(el('b', 'ass-sec-h', '命中结果（' + d.results.length + ' 条）'));
    if (!d.results.length) {
      secR.appendChild(el('div', 'ass-empty', '未找到符合条件的库内条目。'));
    }
    for (var i = 0; i < d.results.length; i++) {
      (function (r) {
        var card = el('div', 'ass-card' + (state && state.onPick ? ' clickable' : ''));
        var row = el('div', 'ass-row');
        row.appendChild(el('span', 'ass-badge ' + (TYPE_CLS[r.type] || 'muted'), typeLabel(r.type)));
        row.appendChild(el('span', 'ass-badge', '所属案件：' + (r.case_title || r.case_id || '未归属')));
        row.appendChild(el('span', 'ass-badge info', '相关度 ' + scoreText(r.score)));
        card.appendChild(row);
        card.appendChild(el('div', 'ass-card-title', r.title));
        if (r.snippet) card.appendChild(el('div', 'ass-snippet', r.snippet));
        if (r.reason) card.appendChild(el('div', 'ass-reason', '理由：' + r.reason));
        card.appendChild(el('div', 'ass-row')).appendChild(el('span', 'ass-code', r.ref_id));
        if (state && state.onPick) {
          card.onclick = function () { emitPick(state, { kind: r.type, ref_id: r.ref_id, case_id: r.case_id, title: r.title }); };
        }
        secR.appendChild(card);
      })(d.results[i]);
    }
    container.appendChild(secR);

    /* 相似案件 */
    var secC = el('div', 'ass-sec');
    secC.appendChild(el('b', 'ass-sec-h', '相似案件推荐（' + d.related_cases.length + ' 个）'));
    if (!d.related_cases.length) secC.appendChild(el('div', 'ass-empty', '无相似案件推荐。'));
    for (var j = 0; j < d.related_cases.length; j++) {
      (function (c) {
        var card = el('div', 'ass-card case' + (state && state.onPick ? ' clickable' : ''));
        var row = el('div', 'ass-row');
        row.appendChild(el('b', 'ass-card-title', c.title));
        row.appendChild(el('span', 'ass-badge info', '得分 ' + scoreText(c.score)));
        card.appendChild(row);
        card.appendChild(el('div', 'ass-code', c.case_id));
        if (c.reason) card.appendChild(el('div', 'ass-reason', '相似点：' + c.reason));
        if (state && state.onPick) {
          card.onclick = function () { emitPick(state, { kind: 'case', case_id: c.case_id, title: c.title }); };
        }
        secC.appendChild(card);
      })(d.related_cases[j]);
    }
    container.appendChild(secC);

    /* 待澄清 */
    if (d.clarifications.length) {
      var secQ = el('div', 'ass-sec');
      secQ.appendChild(el('b', 'ass-sec-h', '待澄清'));
      for (var q = 0; q < d.clarifications.length; q++) secQ.appendChild(el('div', 'ass-clar', d.clarifications[q]));
      container.appendChild(secQ);
    }
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.ass-root') : null;
    if (existing && existing.__xzSS) {
      var old = existing.__xzSS;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.status.className = 'ass-status';
        old.status.textContent = '';
      }
      return existing;
    }

    var root = el('div', 'ass-root');
    root.setAttribute('data-case', cid);
    var st = { caseId: cid, root: root, busy: false, disposed: false, onPick: null };

    var head = el('div', 'ass-head');
    head.appendChild(el('b', 'ass-title', '全流程智能检索 · 相似案推荐（大模型）'));
    head.appendChild(el('span', 'ass-sub', '读取真实库内案件/证据/文书/记忆/线索候选，由大模型筛选重排；不编造库中不存在条目'));
    root.appendChild(head);

    var srow = el('div', 'ass-search');
    var input = document.createElement('input');
    input.type = 'text';
    input.className = 'ass-input';
    input.placeholder = '例如：涉及仓库血迹与东门监控的案件和证据';
    var btnSearch = el('button', 'ass-btn primary', '智能检索');
    btnSearch.type = 'button';
    var btnClear = el('button', 'ass-btn', '清空');
    btnClear.type = 'button';
    srow.appendChild(input);
    srow.appendChild(btnSearch);
    srow.appendChild(btnClear);
    root.appendChild(srow);

    var status = el('div', 'ass-status');
    root.appendChild(status);
    root.appendChild(el('div', 'ass-hint', '检索由后端调用已配置大模型（未配置时请先在设置中配置大模型/DeepSeek）；结果与相似案件均来自真实库内候选池。'));

    var result = el('div', 'ass-results');
    root.appendChild(result);

    function doSearch() {
      if (st.busy) return;
      var q = String(input.value || '').replace(/^\s+|\s+$/g, '');
      if (!q) {
        status.className = 'ass-status err';
        status.textContent = '请输入检索内容。';
        return;
      }
      st.busy = true;
      btnSearch.disabled = true;
      status.className = 'ass-status';
      status.textContent = '检索中…（后端读取库内候选并调用大模型筛选）';
      search(q, { caseId: st.caseId }).then(function (d) {
        if (st.disposed) return;
        st.busy = false;
        btnSearch.disabled = false;
        renderResult(result, d, st);
        if (d && d.ok !== false) {
          var nr = isArr(d.results) ? d.results.length : 0;
          var nc = isArr(d.related_cases) ? d.related_cases.length : 0;
          status.className = 'ass-status ok';
          status.textContent = '检索完成：命中 ' + nr + ' 条，相似案件 ' + nc + ' 个（候选池 ' + (d.candidate_count != null ? d.candidate_count : 0) + ' 条）。';
        } else {
          status.className = 'ass-status err';
          status.textContent = '检索失败：' + String((d && (d.message || d.error)) || '后端返回 ok=false');
        }
      }).catch(function (err) {
        if (st.disposed) return;
        st.busy = false;
        btnSearch.disabled = false;
        status.className = 'ass-status err';
        status.textContent = '检索失败：' + (err && err.message ? err.message : String(err));
        clear(result);
        result.appendChild(el('div', 'ass-clar', '后端不可用或返回异常：' + (err && err.message ? err.message : String(err))));
      });
    }

    btnSearch.onclick = doSearch;
    input.onkeydown = function (ev) {
      ev = ev || (typeof event !== 'undefined' ? event : null);
      if (ev && (ev.key === 'Enter' || ev.keyCode === 13)) {
        if (ev.preventDefault) ev.preventDefault();
        doSearch();
      }
    };
    btnClear.onclick = function () {
      input.value = '';
      clear(result);
      status.className = 'ass-status';
      status.textContent = '';
    };

    root.__xzSS = st;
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
    search: search,
    state: function () { return { stylesInjected: injected }; },
    _core: {
      normalizeResult: normalizeResult,
      buildPayload: buildPayload,
      formatSummary: formatSummary,
      filterTokens: filterTokens,
      typeLabel: typeLabel,
      clamp01: clamp01,
      scoreText: scoreText
    }
  };
  G.XzSmartSearch = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
