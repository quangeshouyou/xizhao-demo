/* innov_caseqa.js - 犀照「案件全知问答（真实案件数据 · 大模型回答 · 可核对引用）」前端面板
 * 挂载：案件详情 → window.XzCaseQa.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/ask/case'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /ask/case -> XzCaseQa
 *      请求 { case_id, question, history:[{role,content}], limit? }；响应见 c_app/xz_caseqa.h
 * 展示：对话式气泡（用户问题 / 回答）、快捷问题按钮、可核对引用卡片（类型徽章/标题/摘要/相关句）、
 *       可点击 followups（填入输入框）、insufficient 警示「数据不足，需人工核实」、
 *       固定「须人工复核」提示；错误如实展示后端 message；支持清空对话。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：buildPayload / normalizeResult / normalizeCitations / quickQuestions / clipHistory
 *        挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzCaseQa && G.XzCaseQa.attachCaseDetail) return;

  var STYLE_ID = 'xzCaseQaStyle';
  var injected = false;
  var QUICK = [
    '本案关键时间线是什么？',
    '证据是否完整、缺什么？',
    '哪些期限即将到期？',
    '有哪些多模态线索/矛盾？'
  ];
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
  var MAX_HISTORY = 6;
  var HISTORY_CLIP = 380;
  var MAX_LIMIT = 12;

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
  function strArr(v, maxN) {
    var out = [];
    if (!isArr(v)) return out;
    for (var i = 0; i < v.length; i++) {
      if (typeof v[i] === 'string' && v[i]) {
        out.push(v[i]);
        if (maxN && out.length >= maxN) break;
      }
    }
    return out;
  }
  function quickQuestions() {
    var out = [];
    for (var i = 0; i < QUICK.length; i++) out.push(QUICK[i]);
    return out;
  }

  /* 规范化 history：只保留 user/assistant 非空文本；单条截断、最多最近 6 条（保持时间顺序） */
  function clipHistory(history) {
    var arr = isArr(history) ? history : [];
    var msgs = [];
    var total = 0;
    var i, it, role, content;
    for (i = arr.length - 1; i >= 0 && msgs.length < MAX_HISTORY; i--) {
      it = arr[i];
      if (!it || typeof it !== 'object') continue;
      role = str(it.role);
      content = trim(it.content);
      if (role !== 'user' && role !== 'assistant') continue;
      if (!content) continue;
      if (content.length > HISTORY_CLIP) content = content.slice(0, HISTORY_CLIP);
      if (total + content.length > 2200) break;
      total += content.length;
      msgs.push({ role: role, content: content });
    }
    var out = [];
    for (i = msgs.length - 1; i >= 0; i--) out.push(msgs[i]);
    return out;
  }

  /* 构造请求体：{case_id, question, limit?, history?} */
  function buildPayload(question, opts) {
    opts = opts || {};
    var payload = { case_id: trim(opts.caseId != null ? opts.caseId : opts.case_id), question: trim(question) };
    var lim = opts.limit != null ? parseInt(opts.limit, 10) : 6;
    if (isNaN(lim) || lim < 1) lim = 6;
    if (lim > MAX_LIMIT) lim = MAX_LIMIT;
    payload.limit = lim;
    var hist = clipHistory(opts.history);
    if (hist.length) payload.history = hist;
    return payload;
  }

  /* citations 规范化（保持契约；过滤非法条目；type/title/snippet 来自后端真实候选回填） */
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
      var ty = trim(c.type) || 'item';
      out.push({
        ref_id: ref,
        type: ty,
        title: trim(c.title) || ref,
        snippet: str(c.snippet),
        quote: str(c.quote)
      });
      if (out.length >= MAX_LIMIT) break;
    }
    return out;
  }

  /* 规范化后端响应（缺省字段补安全默认值，不做任何伪造） */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'case_qa', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'case_qa'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '案件问答失败')
      };
    }
    return {
      ok: true,
      tool: str(d.tool || 'case_qa'),
      case_id: str(d.case_id),
      question: str(d.question),
      answer: str(d.answer),
      citations: normalizeCitations(d.citations),
      followups: strArr(d.followups, 5),
      insufficient: d.insufficient === true,
      summary: str(d.summary),
      requires_human_review: d.requires_human_review !== false
    };
  }

  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.cqa-root{margin:6px 0 4px;border:1px solid rgba(20,184,166,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(245,252,251,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.cqa-root *{box-sizing:border-box}',
      '.cqa-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.cqa-title{font-size:14px;font-weight:700}',
      '.cqa-sub{font-size:10.5px;color:#7a879f}',
      '.cqa-head .cqa-btn{margin-left:auto}',
      '.cqa-quick{display:flex;gap:6px;flex-wrap:wrap}',
      '.cqa-qbtn{height:26px;font-size:11px;padding:0 9px;border-radius:8px;border:1px solid rgba(20,184,166,.35);background:rgba(20,184,166,.06);color:#0f766e;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.cqa-qbtn:hover{border-color:rgba(20,184,166,.7);background:rgba(20,184,166,.12)}',
      '.cqa-qbtn:disabled{opacity:.55;cursor:not-allowed}',
      '.cqa-log{display:flex;flex-direction:column;gap:8px;max-height:520px;overflow-y:auto;padding-right:2px}',
      '.cqa-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.cqa-msg{display:flex;flex-direction:column;gap:4px;border-radius:11px;padding:8px 10px;max-width:100%;word-break:break-word}',
      '.cqa-msg.user{align-self:flex-end;max-width:88%;background:linear-gradient(120deg,#0d9488,#14b8a6);color:#fff;border-bottom-right-radius:3px}',
      '.cqa-msg.bot{align-self:flex-start;max-width:96%;background:#fff;border:1px solid rgba(23,38,74,.1);border-left:3px solid #14b8a6;border-bottom-left-radius:3px}',
      '.cqa-msg.err{align-self:flex-start;max-width:96%;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);color:#a32857}',
      '.cqa-who{font-size:9.5px;font-weight:700;opacity:.8}',
      '.cqa-text{font-size:12px;white-space:pre-wrap;word-break:break-word}',
      '.cqa-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.cqa-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.cqa-badge.info{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.cqa-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.cqa-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.cqa-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.cqa-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.cqa-warn{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:4px 8px}',
      '.cqa-summary{font-size:11px;color:#0f5f57;background:rgba(20,184,166,.07);border:1px solid rgba(20,184,166,.22);border-radius:8px;padding:4px 8px;word-break:break-word}',
      '.cqa-cits{display:flex;flex-direction:column;gap:5px;margin-top:2px}',
      '.cqa-cits-h{font-size:10.5px;font-weight:700;color:#44506a}',
      '.cqa-cit{border:1px solid rgba(23,38,74,.08);border-left:3px solid #14b8a6;border-radius:8px;background:#fbfefe;padding:6px 8px;display:flex;flex-direction:column;gap:3px}',
      '.cqa-cit-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.cqa-cit-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.cqa-cit-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.cqa-cit-snip{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.cqa-cit-quote{font-size:10.5px;color:#0f766e;background:rgba(20,184,166,.06);border-radius:6px;padding:2px 6px;word-break:break-word}',
      '.cqa-fu{display:flex;gap:5px;flex-wrap:wrap;margin-top:2px}',
      '.cqa-fubtn{font-size:10.5px;padding:2px 8px;border-radius:9px;border:1px solid rgba(20,184,166,.35);background:#fff;color:#0f766e;cursor:pointer;font-family:inherit;text-align:left}',
      '.cqa-fubtn:hover{background:rgba(20,184,166,.08)}',
      '.cqa-composer{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.cqa-input{flex:1 1 260px;min-width:180px;height:32px;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:12px;padding:0 9px;outline:none}',
      '.cqa-input:focus{border-color:rgba(20,184,166,.7);box-shadow:0 0 0 2px rgba(20,184,166,.12)}',
      '.cqa-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.cqa-btn:hover{border-color:rgba(20,184,166,.6);color:#0f766e;background:rgba(20,184,166,.06)}',
      '.cqa-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.cqa-btn.primary{background:linear-gradient(120deg,#0d9488,#14b8a6);border-color:transparent;color:#fff;font-weight:700}',
      '.cqa-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.cqa-status.err{color:#a32857}.cqa-status.ok{color:#1e7d4f}',
      '.cqa-hint{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px}',
      '.cqa-loading{font-size:11px;color:#0f766e}',
      '@media(max-width:760px){.cqa-root{padding:10px}.cqa-log{max-height:420px}}'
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

  /* 调用后端问答：POST /ask/case；返回 Promise<响应对象>（原始 JSON） */
  function ask(question, opts) {
    return new Promise(function (resolve, reject) {
      var payload = buildPayload(question, opts);
      if (!payload.case_id) { reject(new Error('尚未绑定案件：请先 attachCaseDetail(box, caseId) 或传入 opts.caseId')); return; }
      if (!payload.question) { reject(new Error('请输入问题。')); return; }
      var url = String(apiBase()).replace(/\/+$/, '') + '/ask/case';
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

  /* ================= 面板渲染 ================= */
  function renderCitations(box, cits) {
    var wrap = el('div', 'cqa-cits');
    wrap.appendChild(el('div', 'cqa-cits-h', '可核对引用（' + cits.length + ' 条，ref_id 均来自本案真实数据）'));
    for (var i = 0; i < cits.length; i++) {
      (function (c) {
        var card = el('div', 'cqa-cit');
        var top = el('div', 'cqa-cit-top');
        top.appendChild(el('span', 'cqa-badge ' + typeCls(c.type), typeLabel(c.type)));
        top.appendChild(el('span', 'cqa-cit-title', c.title));
        card.appendChild(top);
        card.appendChild(el('div', 'cqa-cit-ref', c.ref_id));
        if (c.snippet) card.appendChild(el('div', 'cqa-cit-snip', c.snippet));
        if (c.quote) card.appendChild(el('div', 'cqa-cit-quote', '相关句：' + c.quote));
        wrap.appendChild(card);
      })(cits[i]);
    }
    box.appendChild(wrap);
  }

  function appendUserBubble(log, text) {
    var b = el('div', 'cqa-msg user');
    b.appendChild(el('div', 'cqa-who', '我'));
    b.appendChild(el('div', 'cqa-text', text));
    log.appendChild(b);
  }

  function appendErrorBubble(log, code, message) {
    var b = el('div', 'cqa-msg err');
    b.appendChild(el('div', 'cqa-who', '问答失败'));
    b.appendChild(el('div', 'cqa-text', message + (code ? '（' + code + '）' : '')));
    log.appendChild(b);
  }

  function appendAnswerBubble(log, d, state) {
    var b = el('div', 'cqa-msg bot');
    b.appendChild(el('div', 'cqa-who', '犀照案件问答助手'));
    if (d.insufficient) {
      b.appendChild(el('div', 'cqa-warn', '数据不足，需人工核实：以下回答未能从本案数据中获得充分依据。'));
    }
    b.appendChild(el('div', 'cqa-text', d.answer || '（模型未返回回答内容）'));
    if (d.summary) b.appendChild(el('div', 'cqa-summary', '一句话结论：' + d.summary));
    var meta = el('div', 'cqa-badges');
    meta.appendChild(el('span', 'cqa-badge ' + (d.insufficient ? 'warn' : 'ok'),
      d.insufficient ? '数据不足' : ('依据 ' + d.citations.length + ' 条库内引用')));
    if (d.requires_human_review) meta.appendChild(el('span', 'cqa-badge warn', '须人工复核'));
    b.appendChild(meta);
    if (d.citations && d.citations.length) renderCitations(b, d.citations);
    if (d.followups && d.followups.length) {
      var fu = el('div', 'cqa-fu');
      for (var i = 0; i < d.followups.length; i++) {
        (function (q) {
          var btn = el('button', 'cqa-fubtn', '追问：' + q);
          btn.type = 'button';
          btn.onclick = function () {
            if (state && state.input) {
              state.input.value = q;
              if (state.input.focus) state.input.focus();
            }
          };
          fu.appendChild(btn);
        })(d.followups[i]);
      }
      b.appendChild(fu);
    }
    log.appendChild(b);
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.cqa-root') : null;
    if (existing && existing.__xzCQA) {
      var old = existing.__xzCQA;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        old.history = [];
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.log);
        old.log.appendChild(el('div', 'cqa-empty', '已切换到案件 ' + cid + '，请重新提问。'));
        old.status.className = 'cqa-status';
        old.status.textContent = '';
      }
      return existing;
    }

    var root = el('div', 'cqa-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, disposed: false,
      history: [], input: null, log: null, status: null, sendBtn: null, qbtns: []
    };

    var head = el('div', 'cqa-head');
    head.appendChild(el('b', 'cqa-title', '案件全知问答（真实案件数据 · 大模型回答 · 可核对引用）'));
    head.appendChild(el('span', 'cqa-sub', '只读汇总本案真实库内数据；引用 ref_id 可回库核对，无依据明确说不知道'));
    var btnClear = el('button', 'cqa-btn', '清空对话');
    btnClear.type = 'button';
    head.appendChild(btnClear);
    root.appendChild(head);

    /* 快捷问题按钮 */
    var qrow = el('div', 'cqa-quick');
    var quickList = quickQuestions();
    for (var qi = 0; qi < quickList.length; qi++) {
      (function (q) {
        var qb = el('button', 'cqa-qbtn', q);
        qb.type = 'button';
        qb.onclick = function () { doAsk(q); };
        st.qbtns.push(qb);
        qrow.appendChild(qb);
      })(quickList[qi]);
    }
    root.appendChild(qrow);

    var log = el('div', 'cqa-log');
    var emptyHint = el('div', 'cqa-empty', '输入问题或点击快捷问题：后端只读汇总本案真实数据交大模型回答，并附可从库中核对的引用。');
    log.appendChild(emptyHint);
    root.appendChild(log);

    /* 输入区 */
    var row = el('div', 'cqa-composer');
    var input = document.createElement('input');
    input.type = 'text';
    input.className = 'cqa-input';
    input.placeholder = '例如：证据是否完整，缺什么？';
    var btnSend = el('button', 'cqa-btn primary', '发送');
    btnSend.type = 'button';
    row.appendChild(input);
    row.appendChild(btnSend);
    root.appendChild(row);

    var status = el('div', 'cqa-status');
    root.appendChild(status);
    root.appendChild(el('div', 'cqa-hint', '固定提示：回答由大模型基于本案真实数据生成，仅作办案辅助，须办案人员人工复核；不输出有罪推定、法律定性或情绪测谎结论。'));

    st.input = input;
    st.log = log;
    st.status = status;
    st.sendBtn = btnSend;

    function setBusy(b) {
      st.busy = b;
      btnSend.disabled = !!b;
      for (var k = 0; k < st.qbtns.length; k++) st.qbtns[k].disabled = !!b;
    }

    function doAsk(text) {
      if (st.busy) return;
      var q = trim(text);
      if (!q) {
        status.className = 'cqa-status err';
        status.textContent = '请输入问题。';
        return;
      }
      if (!st.caseId) {
        status.className = 'cqa-status err';
        status.textContent = '尚未绑定案件：请先 attachCaseDetail(box, caseId)。';
        return;
      }
      if (emptyHint && emptyHint.parentNode === log) log.removeChild(emptyHint);
      setBusy(true);
      input.value = '';
      appendUserBubble(log, q);
      var loading = el('div', 'cqa-msg bot cqa-loading', '思考中…（只读汇总本案真实数据并调用大模型，附可核对引用）');
      log.appendChild(loading);
      log.scrollTop = log.scrollHeight;
      status.className = 'cqa-status';
      status.textContent = '思考中…';
      var hist = st.history.slice(-MAX_HISTORY);
      ask(q, { caseId: st.caseId, history: hist, limit: 6 }).then(function (raw) {
        if (st.disposed) return;
        if (loading.parentNode === log) log.removeChild(loading);
        setBusy(false);
        var d = normalizeResult(raw);
        if (d.ok) {
          appendAnswerBubble(log, d, st);
          st.history.push({ role: 'user', content: q });
          st.history.push({ role: 'assistant', content: d.answer });
          if (st.history.length > MAX_HISTORY) st.history = st.history.slice(-MAX_HISTORY);
          status.className = 'cqa-status ok';
          status.textContent = '回答完成：引用 ' + d.citations.length + ' 条库内条目' +
            (d.insufficient ? '（数据不足，需人工核实）' : '') + '，请人工复核。';
        } else {
          appendErrorBubble(log, d.code, d.message);
          status.className = 'cqa-status err';
          status.textContent = '问答失败：' + d.message;
        }
        log.scrollTop = log.scrollHeight;
      }).catch(function (err) {
        if (st.disposed) return;
        if (loading.parentNode === log) log.removeChild(loading);
        setBusy(false);
        var msg = (err && err.message ? err.message : String(err));
        appendErrorBubble(log, 'NETWORK', msg);
        status.className = 'cqa-status err';
        status.textContent = '问答失败：' + msg;
        log.scrollTop = log.scrollHeight;
      });
    }

    btnSend.onclick = function () { doAsk(input.value); };
    input.onkeydown = function (ev) {
      ev = ev || (typeof event !== 'undefined' ? event : null);
      if (ev && (ev.key === 'Enter' || ev.keyCode === 13)) {
        if (ev.preventDefault) ev.preventDefault();
        doAsk(input.value);
      }
    };
    btnClear.onclick = function () {
      if (st.busy) return;
      clear(log);
      log.appendChild(el('div', 'cqa-empty', '对话已清空，请重新提问。'));
      st.history = [];
      input.value = '';
      status.className = 'cqa-status';
      status.textContent = '';
    };

    root.__xzCQA = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    ask: ask,
    state: function () { return { stylesInjected: injected }; },
    _core: {
      buildPayload: buildPayload,
      normalizeResult: normalizeResult,
      normalizeCitations: normalizeCitations,
      clipHistory: clipHistory,
      quickQuestions: quickQuestions,
      typeLabel: typeLabel,
      typeCls: typeCls
    }
  };
  G.XzCaseQa = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
