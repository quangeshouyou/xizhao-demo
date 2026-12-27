/* innov_nlu.js - 犀照「全流程语义理解」前端面板（ES5 / IIFE / 无外部依赖）
 * 挂载：案件详情 → window.XzNlu.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/nlu/parse'
 *      请求 { text, context, commands? }；commands 取自 XZCmd.list()（若可用）
 * 展示：逐句意图/置信度/槽位标签/动作/是否需确认/澄清、overall_intent、plan 步骤、explanation；
 *       动作带 command_id 时提供「执行命令」按钮，仅在点击时调用 XZCmd.exec(command_id, params)。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）。
 */
(function () {
  'use strict';
  if (window.XzNlu && window.XzNlu.attachCaseDetail) return;

  var STYLE_ID = 'xzNluStyle';
  var injected = false;

  function injectStyle() {
    if (injected) return;
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.an-root{margin:6px 0 4px;border:1px solid rgba(139,92,246,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(249,247,255,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.an-root *{box-sizing:border-box}',
      '.an-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.an-title{font-size:14px;font-weight:700}',
      '.an-sub{font-size:10.5px;color:#7a879f}',
      '.an-tools{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}',
      '.an-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.an-btn:hover{border-color:rgba(139,92,246,.6);color:#5b21b6;background:rgba(139,92,246,.06)}',
      '.an-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.an-btn.primary{background:linear-gradient(120deg,#7c3aed,#8b5cf6);border-color:transparent;color:#fff;font-weight:700}',
      '.an-btn.mini{height:23px;font-size:10px;padding:0 8px;border-radius:6px}',
      '.an-label{font-size:11px;font-weight:600;color:#44506a}',
      '.an-input{width:100%;min-height:72px;resize:vertical;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:12px;line-height:1.6;padding:7px 9px;outline:none}',
      '.an-input:focus{border-color:rgba(139,92,246,.7);box-shadow:0 0 0 2px rgba(139,92,246,.12)}',
      '.an-actions{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.an-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.an-status.err{color:#a32857}.an-status.ok{color:#1e7d4f}',
      '.an-hint{font-size:10px;color:#8b96ab}',
      '.an-results{display:flex;flex-direction:column;gap:8px}',
      '.an-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.an-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.an-sec-h b{font-size:12.5px}',
      '.an-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.an-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a}',
      '.an-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.an-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.an-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.an-badge.info{background:rgba(139,92,246,.12);border-color:rgba(139,92,246,.4);color:#5b21b6}',
      '.an-code{font-family:Consolas,Menlo,monospace;font-size:10px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.an-sentence{border:1px solid rgba(23,38,74,.08);border-left:3px solid #8b5cf6;border-radius:9px;background:#fff;padding:8px 10px;display:flex;flex-direction:column;gap:5px}',
      '.an-sentence.neg{border-left-color:#94a3b8;opacity:.86}',
      '.an-sentence.unknown{border-left-color:#f5b64b}',
      '.an-stext{font-size:12px;font-weight:600;word-break:break-word}',
      '.an-dim{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.an-tags{display:flex;gap:4px;flex-wrap:wrap}',
      '.an-tag{font-size:10px;padding:1px 6px;border-radius:6px;border:1px solid rgba(139,92,246,.28);background:rgba(139,92,246,.06);color:#5b21b6;word-break:break-all}',
      '.an-act{border:1px dashed rgba(23,38,74,.12);border-radius:7px;padding:5px 7px;display:flex;flex-direction:column;gap:4px;background:rgba(23,38,74,.015)}',
      '.an-params{font-family:Consolas,Menlo,monospace;font-size:10px;color:#44506a;word-break:break-all;white-space:pre-wrap}',
      '.an-clar{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.14);border-radius:7px;padding:3px 7px;word-break:break-word}',
      '.an-explain{font-size:11px;color:#3d4a63;white-space:pre-wrap;word-break:break-word}',
      '.an-empty{font-size:11px;color:#8b96ab;padding:2px}',
      '.an-plan-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap;font-size:11px;border:1px dashed rgba(23,38,74,.1);border-radius:7px;padding:4px 7px}',
      '.an-exec-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.an-exec-status.err{color:#a32857}.an-exec-status.ok{color:#1e7d4f}',
      '@media(max-width:760px){.an-root{padding:10px}}'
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

  /* 从 XZCmd.list() 收集当前命令清单（id/title/keywords）；不可用时返回 null */
  function collectCommands() {
    try {
      if (!window.XZCmd || typeof window.XZCmd.list !== 'function') return null;
      var all = window.XZCmd.list() || [];
      var out = [];
      for (var i = 0; i < all.length && out.length < 80; i++) {
        var it = all[i];
        if (!it || !it.id) continue;
        var kws = [];
        if (Object.prototype.toString.call(it.keywords) === '[object Array]') kws = kws.concat(it.keywords);
        if (Object.prototype.toString.call(it.aliases) === '[object Array]') kws = kws.concat(it.aliases);
        out.push({ id: String(it.id), title: String(it.title || it.name || it.id), keywords: kws });
      }
      return out;
    } catch (e) { return null; }
  }

  /* 调用后端 NLU：POST /nlu/parse；返回 Promise<响应对象> */
  function parse(text, ctx) {
    return new Promise(function (resolve, reject) {
      var url = String(apiBase()).replace(/\/+$/, '') + '/nlu/parse';
      var payload = { text: String(text == null ? '' : text) };
      if (ctx && typeof ctx === 'object') payload.context = ctx;
      var cmds = collectCommands();
      if (cmds && cmds.length) payload.commands = cmds;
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
                var msg = (o && (o.error || o.message)) ? (o.error || o.message) : clip(txt, 200);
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
              var msg = (o && (o.error || o.message)) ? (o.error || o.message) : clip(txt, 200);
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

  function slotsToTags(obj) {
    var wrap = el('div', 'an-tags');
    if (!obj || typeof obj !== 'object') return wrap;
    var keys = Object.keys(obj);
    var count = 0;
    for (var i = 0; i < keys.length; i++) {
      var k = keys[i], v = obj[k];
      if (v == null || v === '' || (Object.prototype.toString.call(v) === '[object Array]' && !v.length)) continue;
      var sv = Object.prototype.toString.call(v) === '[object Array]' ? v.join(' / ') : String(v);
      wrap.appendChild(el('span', 'an-tag', k + '=' + sv));
      count++;
    }
    if (!count) wrap.appendChild(el('span', 'an-empty', '未提取槽位'));
    return wrap;
  }

  /* 仅按钮点击时执行命令；不自动执行写操作 */
  function execCommand(commandId, params, statusEl) {
    if (!commandId) return;
    if (!window.XZCmd || typeof window.XZCmd.exec !== 'function') {
      statusEl.className = 'an-exec-status err';
      statusEl.textContent = 'XZCmd 不可用，无法执行命令：' + commandId;
      return;
    }
    statusEl.className = 'an-exec-status';
    statusEl.textContent = '正在执行命令 ' + commandId + ' …';
    var p = params && typeof params === 'object' ? params : {};
    function done(res) {
      var ok = !(res && res.ok === false);
      var reply = res && (res.reply || res.message) ? (res.reply || res.message) : (ok ? '已执行' : '执行失败');
      statusEl.className = 'an-exec-status ' + (ok ? 'ok' : 'err');
      statusEl.textContent = ok ? ('命令已执行：' + reply) : ('命令执行失败：' + reply);
    }
    function fail(err) {
      statusEl.className = 'an-exec-status err';
      statusEl.textContent = '命令执行异常：' + (err && err.message ? err.message : String(err));
    }
    try {
      var r = window.XZCmd.exec(commandId, p);
      if (r && typeof r.then === 'function') r.then(done).catch(fail);
      else done(r);
    } catch (e) {
      fail(e);
    }
  }

  function renderActions(actWrap, actions) {
    if (!actions || !actions.length) return;
    var title = el('div', 'an-label', '生成动作');
    actWrap.appendChild(title);
    for (var i = 0; i < actions.length; i++) {
      var a = actions[i] || {};
      var box = el('div', 'an-act');
      var row = el('div', 'an-row');
      row.appendChild(el('span', 'an-code', String(a.action || '—')));
      row.appendChild(el('span', 'an-badge ' + (a.requires_confirm ? 'warn' : 'ok'), a.requires_confirm ? '需确认' : '无需确认'));
      if (a.command_id) row.appendChild(el('span', 'an-badge info', 'command_id=' + a.command_id));
      box.appendChild(row);
      var pj = '';
      try { pj = JSON.stringify(a.params || {}, null, 0); } catch (e0) { pj = String(a.params); }
      box.appendChild(el('div', 'an-params', pj));
      if (a.command_id) {
        var execBtn = el('button', 'an-btn mini', '执行命令');
        execBtn.type = 'button';
        execBtn.title = '仅点击时调用 XZCmd.exec(command_id, params)';
        var status = el('div', 'an-exec-status');
        (function (cid, params, st) {
          execBtn.onclick = function () { execCommand(cid, params, st); };
        })(String(a.command_id), a.params || {}, status);
        var erow = el('div', 'an-row');
        erow.appendChild(execBtn);
        box.appendChild(erow);
        box.appendChild(status);
      }
      actWrap.appendChild(box);
    }
  }

  function renderResult(container, d) {
    clear(container);
    if (!d || typeof d !== 'object') {
      container.appendChild(el('div', 'an-empty', '后端未返回有效结果。'));
      return;
    }
    if (d.ok === false) {
      var errBox = el('div', 'an-clar');
      errBox.textContent = '解析失败：' + String(d.message || d.error || '未知错误') + (d.code ? ('（' + String(d.code) + '）') : '');
      container.appendChild(errBox);
      return;
    }
    var oi = d.overall_intent || {};
    var ov = el('div', 'an-sec');
    var ovh = el('div', 'an-sec-h');
    ovh.appendChild(el('b', '', '整体意图'));
    ovh.appendChild(el('span', '', String(oi.label || '未识别指令')));
    ovh.appendChild(el('span', 'an-code', String(oi.id || 'unknown')));
    ovh.appendChild(el('span', 'an-badge info', '置信度 ' + (oi.confidence != null ? oi.confidence : 0)));
    ovh.appendChild(el('span', 'an-badge ' + (d.requires_confirm ? 'warn' : 'ok'), d.requires_confirm ? '整体需确认' : '整体无需确认'));
    ov.appendChild(ovh);
    ov.appendChild(el('div', 'an-explain', String(d.explanation || '')));
    container.appendChild(ov);

    var clars = Object.prototype.toString.call(d.clarifications) === '[object Array]' ? d.clarifications : [];
    if (clars.length) {
      var cs = el('div', 'an-sec');
      cs.appendChild(el('b', 'an-sec-h', '待澄清'));
      for (var c = 0; c < clars.length; c++) cs.appendChild(el('div', 'an-clar', String(clars[c])));
      container.appendChild(cs);
    }

    var sents = Object.prototype.toString.call(d.sentences) === '[object Array]' ? d.sentences : [];
    var ss = el('div', 'an-sec');
    ss.appendChild(el('b', 'an-sec-h', '逐句解析（' + sents.length + ' 句）'));
    if (!sents.length) ss.appendChild(el('div', 'an-empty', '无 sentence。'));
    for (var i = 0; i < sents.length; i++) {
      var s = sents[i] || {};
      var it = s.intent || {};
      var card = el('div', 'an-sentence' + (s.negated ? ' neg' : '') + (String(it.id) === 'unknown' ? ' unknown' : ''));
      var head = el('div', 'an-row');
      head.appendChild(el('span', 'an-badge info', '第' + (s.index != null ? s.index : i + 1) + '句'));
      head.appendChild(el('b', '', String(it.label || '未识别指令')));
      head.appendChild(el('span', 'an-code', String(it.id || 'unknown')));
      head.appendChild(el('span', 'an-badge info', '置信度 ' + (it.confidence != null ? it.confidence : 0)));
      if (s.negated) head.appendChild(el('span', 'an-badge err', '否定'));
      if (s.ref_resolved) head.appendChild(el('span', 'an-badge ok', '指代已解析：' + s.ref_resolved));
      if (s.condition) head.appendChild(el('span', 'an-badge warn', '条件'));
      card.appendChild(head);
      card.appendChild(el('div', 'an-stext', String(s.text || '')));
      if (s.condition) card.appendChild(el('div', 'an-dim', '条件原文：' + String(s.condition)));
      card.appendChild(slotsToTags(s.slots));
      renderActions(card, Object.prototype.toString.call(s.actions) === '[object Array]' ? s.actions : []);
      var sc = Object.prototype.toString.call(s.clarify) === '[object Array]' ? s.clarify : [];
      for (var q = 0; q < sc.length; q++) card.appendChild(el('div', 'an-clar', '澄清：' + String(sc[q])));
      ss.appendChild(card);
    }
    container.appendChild(ss);

    var plan = Object.prototype.toString.call(d.plan) === '[object Array]' ? d.plan : [];
    var ps = el('div', 'an-sec');
    ps.appendChild(el('b', 'an-sec-h', '执行计划（' + plan.length + ' 步）'));
    if (!plan.length) ps.appendChild(el('div', 'an-empty', '无可执行步骤（可能被否定、待澄清或未识别）。'));
    for (var p = 0; p < plan.length; p++) {
      var st = plan[p] || {};
      var prow = el('div', 'an-plan-row');
      prow.appendChild(el('span', 'an-badge info', '步骤 ' + (st.step != null ? st.step : p + 1)));
      prow.appendChild(el('span', 'an-code', String(st.action || '—')));
      prow.appendChild(el('span', 'an-badge ' + (st.requires_confirm ? 'warn' : 'ok'), st.requires_confirm ? '需确认' : '无需确认'));
      var pjson = '';
      try { pjson = JSON.stringify(st.params || {}); } catch (e2) { pjson = String(st.params); }
      prow.appendChild(el('span', 'an-params', pjson));
      ps.appendChild(prow);
    }
    container.appendChild(ps);

    var sl = el('div', 'an-sec');
    sl.appendChild(el('b', 'an-sec-h', '聚合槽位'));
    sl.appendChild(slotsToTags(d.slots || {}));
    container.appendChild(sl);
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.an-root') : null;
    if (existing && existing.__xzNlu) {
      var old = existing.__xzNlu;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        old.caseNo = '';
        old.lastIntent = '';
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.status.className = 'an-status';
        old.status.textContent = '';
      }
      return existing;
    }

    var root = el('div', 'an-root');
    root.setAttribute('data-case', cid);
    var st = { caseId: cid, caseNo: '', lastIntent: '', busy: false, disposed: false };

    var head = el('div', 'an-head');
    head.appendChild(el('b', 'an-title', '全流程语义理解'));
    head.appendChild(el('span', 'an-sub', '大模型语义理解（由后端调用已配置大模型；不依赖本地意图词典）'));
    root.appendChild(head);

    var intro = el('div', 'an-intro');
    intro.appendChild(el('div', 'an-label', '输入自然语言指令（由大模型理解多意图、否定、指代与条件句）'));
    var textarea = document.createElement('textarea');
    textarea.className = 'an-input';
    textarea.rows = 3;
    textarea.value = '帮我把今天的询问笔录整理成六维审查，并列出本周到期的案件。';
    textarea.placeholder = '例如：先查期限，再导出卷宗；或：把作案刀具加入证据；或：不要导出卷宗';
    intro.appendChild(textarea);
    root.appendChild(intro);

    var actions = el('div', 'an-actions');
    var btnParse = el('button', 'an-btn primary', '解析');
    btnParse.type = 'button';
    var btnClear = el('button', 'an-btn', '清空');
    btnClear.type = 'button';
    actions.appendChild(btnParse);
    actions.appendChild(btnClear);
    var status = el('div', 'an-status');
    actions.appendChild(status);
    root.appendChild(actions);
    root.appendChild(el('div', 'an-hint', '解析由后端调用已配置大模型（未配置时请先在设置中配置大模型/DeepSeek）；写操作需确认，自定义命令仅点击按钮后执行。'));

    var result = el('div', 'an-results');
    root.appendChild(result);

    function buildCtx() {
      var ctx = { page: 'detail' };
      if (st.caseId) ctx.case_id = st.caseId;
      if (st.caseNo) ctx.case_no = st.caseNo;
      if (st.lastIntent) ctx.last_intent = st.lastIntent;
      return ctx;
    }

    function doParse() {
      if (st.busy) return;
      var text = String(textarea.value || '').trim();
      if (!text) {
        status.className = 'an-status err';
        status.textContent = '请输入自然语言指令。';
        return;
      }
      st.busy = true;
      btnParse.disabled = true;
      status.className = 'an-status';
      status.textContent = '解析中…';
      parse(text, buildCtx()).then(function (d) {
        if (st.disposed) return;
        st.busy = false;
        btnParse.disabled = false;
        renderResult(result, d);
        if (d && d.ok !== false) {
          var oi = d.overall_intent || {};
          if (oi.id && oi.id !== 'unknown') st.lastIntent = String(oi.id);
          if (d.slots && d.slots.case_no) st.caseNo = String(d.slots.case_no);
          var ns = (d.sentences && d.sentences.length) || 0;
          var np = (d.plan && d.plan.length) || 0;
          var nc = (d.clarifications && d.clarifications.length) || 0;
          status.className = 'an-status ok';
          status.textContent = '解析完成：' + ns + ' 句，' + np + ' 步计划' + (nc ? ('，' + nc + ' 项待澄清') : '') + (d.requires_confirm ? '，含需确认动作' : '') + '。';
        } else {
          status.className = 'an-status err';
          status.textContent = '解析失败：' + String((d && (d.message || d.error)) || '后端返回 ok=false');
        }
      }).catch(function (err) {
        if (st.disposed) return;
        st.busy = false;
        btnParse.disabled = false;
        status.className = 'an-status err';
        status.textContent = '解析失败：' + (err && err.message ? err.message : String(err));
        clear(result);
        result.appendChild(el('div', 'an-clar', '后端不可用或返回异常：' + (err && err.message ? err.message : String(err))));
      });
    }

    btnParse.onclick = doParse;
    btnClear.onclick = function () {
      textarea.value = '';
      clear(result);
      status.className = 'an-status';
      status.textContent = '';
    };

    root.__xzNlu = st;
    st.result = result;
    st.status = status;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    return root;
  }

  window.XzNlu = {
    attachCaseDetail: attachCaseDetail,
    parse: parse,
    state: function () { return { stylesInjected: injected }; },
    _collectCommands: collectCommands
  };
})();
