/* 犀照 · 智能体交互升级（前端独立模块，不改动核心 workspace/command_bus）
 * 能力：统一语义入口 assist.turn（上下文+多步计划+确认/撤销/重试/编辑）
 *      任务步骤卡（含完整操作记录展开）、上下文状态条、主动建议（一键/关闭）、
 *      语音指令（录音→ASR→同一计划执行→TTS，可纠错/打断/撤销）、页面打开并高亮对象。
 * 双端共享：桌面 WebView2 与鸿蒙 ArkWeb 均通过宿主桥 bridge.call('action', ...) 调同一后端。 */
(function () {
  'use strict';
  if (window.__xzInnovAssistLoaded) return;
  window.__xzInnovAssistLoaded = true;

  var root = window;
  var SESSION_KEY = 'xzAssistSessionV1';
  var state = { caseId: '', caseTitle: '', page: '', objectLabel: '', lastSummary: '', sessionId: '', lastPlanId: '' };
  var reqSeq = 0;
  var busyCount = 0;
  var audioEl = null;
  var recState = null;
  var recStopping = false;
  var sugCache = [];
  var portraitSig = '';
  var lastSugAt = 0;
  var lastCtxSig = '';
  var ctxPollTimer = null;
  var ctxReportTimer = null;
  var initialized = false;

  /* ---------------- 基础工具 ---------------- */
  function el(tag, cls, text) {
    var d = document.createElement(tag);
    if (cls) d.className = cls;
    if (text !== undefined && text !== null) d.textContent = String(text);
    return d;
  }
  function toastSafe(msg) {
    try { if (typeof toast === 'function') { toast(msg); return; } } catch (e) {}
    try { if (root.toast) { root.toast(msg); return; } } catch (e2) {}
    var old = document.getElementById('xzAssistToast');
    if (old) old.remove();
    var t = el('div', 'xz-toast', msg);
    t.id = 'xzAssistToast';
    document.body.appendChild(t);
    setTimeout(function () { try { t.remove(); } catch (e) {} }, 3200);
  }
  function getBridge() {
    try { if (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function') return bridge; } catch (e) {}
    return null;
  }
  function isLogged() {
    try { return typeof loggedIn !== 'undefined' && loggedIn === true; } catch (e) { return false; }
  }
  function getRole() {
    var r = root.__xzRole || 'admin';
    return String(r);
  }
  function getSession() {
    if (state.sessionId) return state.sessionId;
    try { state.sessionId = localStorage.getItem(SESSION_KEY) || ''; } catch (e) {}
    return state.sessionId;
  }
  function setSession(sid) {
    if (!sid) return;
    state.sessionId = String(sid);
    try { localStorage.setItem(SESSION_KEY, state.sessionId); } catch (e) {}
  }
  function getCurrentCase() {
    var d = root.__xzDetail;
    if (d) {
      if (d.case_id) return String(d.case_id);
      if (d.key === 'cases' && d.id) return String(d.id);
    }
    return state.caseId || '';
  }
  function activePageLabel() {
    var b = document.querySelector('.rail-btn.active');
    return (b && b.dataset && b.dataset.mod) ? b.dataset.mod : '助手';
  }
  function sleep(ms) { return new Promise(function (r) { setTimeout(r, ms); }); }
  function shortId(s) { s = String(s || ''); return s.length > 14 ? s.slice(0, 12) + '…' : s; }
  function clip(s, n) { s = String(s || ''); return s.length > n ? s.slice(0, n) + '…' : s; }
  function actionCall(name, args) {
    var b = getBridge();
    if (!b) return Promise.reject(new Error('未连接本机后端'));
    return Promise.resolve(b.call('action', name, JSON.stringify(args || {}))).then(function (raw) {
      if (typeof raw !== 'string') return null;
      var t = raw.replace(/^\s+|\s+$/g, '');
      if (!t || t.indexOf('ERR') === 0) throw new Error(t || '后端未返回结果');
      try { return JSON.parse(t); } catch (e) { throw new Error('后端返回不是有效 JSON'); }
    });
  }

  /* ---------------- 样式 ---------------- */
  function injectStyle() {
    if (document.getElementById('xzAssistStyle')) return;
    var css = ''
      + '.xz-acb{display:flex;align-items:center;gap:8px;flex-wrap:wrap;padding:7px 14px;margin:0 0 6px;border-radius:10px;'
      + 'background:rgba(56,225,255,.06);border:1px solid rgba(56,225,255,.18);font-size:12px;color:#cfe9ff;line-height:1.4}'
      + '.xz-acb .xz-acb-case{font-weight:700;color:#8fe9ff}'
      + '.xz-acb .xz-acb-last{opacity:.85;max-width:340px;display:-webkit-box;-webkit-line-clamp:2;-webkit-box-orient:vertical;overflow:hidden;white-space:normal;line-height:1.3}'
      + '.xz-acb .xz-acb-sp{flex:1}'
      + '.xz-acb button{background:rgba(56,225,255,.12);border:1px solid rgba(56,225,255,.3);color:#bfeaff;border-radius:7px;'
      + 'padding:2px 9px;font-size:11px;cursor:pointer}'
      + '.xz-acb .xz-acb-busy{color:#ffc466;font-weight:600}'
      + '.xz-asug{display:flex;align-items:center;gap:8px;flex-wrap:wrap;padding:6px 10px;margin:0 0 6px;border-radius:10px;'
      + 'background:rgba(255,196,102,.07);border:1px dashed rgba(255,196,102,.35);font-size:12px}'
      + '.xz-asug[hidden]{display:none}'
      + '.xz-asug .xz-sug-lab{color:#ffc466;font-weight:700;flex:none}'
      + '.xz-asug .xz-sug{display:inline-flex;align-items:center;gap:6px;max-width:100%;background:rgba(255,196,102,.12);'
      + 'border:1px solid rgba(255,196,102,.32);border-radius:999px;padding:3px 4px 3px 11px;color:#ffe6bd;cursor:pointer}'
      + '.xz-asug .xz-sug:hover{background:rgba(255,196,102,.22)}'
      + '.xz-asug .xz-sug-t{max-width:320px;display:-webkit-box;-webkit-line-clamp:2;-webkit-box-orient:vertical;overflow:hidden;white-space:normal;line-height:1.35}'
      + '.xz-asug .xz-sug-x{border:0;background:transparent;color:#ffc466;cursor:pointer;font-size:14px;padding:0 5px;line-height:1}'
      + '.xz-card{margin:8px 0 10px;border-radius:12px;border:1px solid rgba(56,225,255,.22);background:rgba(10,22,38,.72);'
      + 'padding:9px 11px;font-size:12.5px;color:#d7ecff;box-shadow:0 4px 18px rgba(0,0,0,.18)}'
      + '.xz-card[data-status="awaiting_confirm"]{border-color:rgba(255,196,102,.5)}'
      + '.xz-card[data-status="failed"]{border-color:rgba(255,93,162,.55)}'
      + '.xz-card[data-status="done"]{border-color:rgba(74,222,128,.35)}'
      + '.xz-card .xz-card-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap;margin-bottom:6px}'
      + '.xz-card .xz-badge{font-size:10.5px;padding:1px 7px;border-radius:999px;border:1px solid rgba(255,255,255,.2);font-weight:700}'
      + '.xz-card .xz-badge.done{color:#8ff0b0;border-color:rgba(74,222,128,.5);background:rgba(74,222,128,.1)}'
      + '.xz-card .xz-badge.confirm{color:#ffd27a;border-color:rgba(255,196,102,.55);background:rgba(255,196,102,.1)}'
      + '.xz-card .xz-badge.fail{color:#ff9cc4;border-color:rgba(255,93,162,.55);background:rgba(255,93,162,.1)}'
      + '.xz-card .xz-badge.deny{color:#ff9c9c;border-color:rgba(255,120,120,.55);background:rgba(255,120,120,.1)}'
      + '.xz-card .xz-card-title{font-weight:700;color:#bfeaff}'
      + '.xz-card .xz-card-under{opacity:.8;font-size:11.5px;flex:1 1 200px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}'
      + '.xz-card .xz-steps{list-style:none;margin:2px 0 6px;padding:0;display:flex;flex-direction:column;gap:4px}'
      + '.xz-card .xz-step{display:flex;flex-wrap:wrap;align-items:baseline;gap:6px;padding:3px 6px;border-radius:7px;background:rgba(255,255,255,.03)}'
      + '.xz-card .xz-dot{width:7px;height:7px;border-radius:50%;flex:none;background:#5b738c;display:inline-block}'
      + '.xz-card .xz-dot.done{background:#4ade80}.xz-card .xz-dot.failed{background:#ff5da2}.xz-card .xz-dot.pending_confirm{background:#ffc466}'
      + '.xz-card .xz-dot.running{background:#38e1ff}.xz-card .xz-dot.denied{background:#ff7a7a}.xz-card .xz-dot.undone{background:#8b5cf6}'
      + '.xz-card .xz-step-title{font-weight:600;color:#e6f4ff}'
      + '.xz-card .xz-step-tool{font-size:10.5px;opacity:.55;border:1px solid rgba(255,255,255,.14);border-radius:5px;padding:0 4px}'
      + '.xz-card .xz-step-text{flex-basis:100%;padding-left:13px;opacity:.86;font-size:12px;white-space:pre-wrap;word-break:break-word}'
      + '.xz-card .xz-step.failed .xz-step-text{color:#ff9cc4}.xz-card .xz-step.pending_confirm .xz-step-text{color:#ffd27a}'
      + '.xz-card .xz-actions{display:flex;gap:6px;flex-wrap:wrap;margin-top:6px}'
      + '.xz-card .xz-btn{border:1px solid rgba(56,225,255,.35);background:rgba(56,225,255,.08);color:#cfefff;border-radius:8px;'
      + 'padding:4px 11px;font-size:12px;cursor:pointer}'
      + '.xz-card .xz-btn:hover{background:rgba(56,225,255,.16)}'
      + '.xz-card .xz-btn.primary{border-color:rgba(255,196,102,.6);background:rgba(255,196,102,.18);color:#ffe2a8;font-weight:700}'
      + '.xz-card .xz-btn.danger{border-color:rgba(255,93,162,.5);color:#ffb3d2}'
      + '.xz-card .xz-btn[disabled]{opacity:.45;cursor:default}'
      + '.xz-card .xz-edit{margin-top:7px;padding:7px;border-radius:8px;background:rgba(0,0,0,.22);display:flex;flex-direction:column;gap:6px}'
      + '.xz-card .xz-edit textarea,.xz-card .xz-edit input{width:100%;box-sizing:border-box;border-radius:7px;border:1px solid rgba(56,225,255,.25);'
      + 'background:rgba(4,12,22,.85);color:#d7ecff;font-size:12px;padding:5px 7px;font-family:Consolas,Menlo,monospace}'
      + '.xz-card .xz-edit label{font-size:11px;opacity:.8}'
      + '.xz-card details.xz-detail{margin-top:6px;font-size:11.5px;opacity:.85}'
      + '.xz-card details.xz-detail summary{cursor:pointer;color:#8fe9ff;user-select:none}'
      + '.xz-card details.xz-detail pre{white-space:pre-wrap;word-break:break-word;max-height:220px;overflow:auto;'
      + 'background:rgba(0,0,0,.28);border-radius:7px;padding:6px 8px;margin:5px 0;font-size:11px}'
      + '.xz-card .xz-card-reply{margin-top:6px;padding-top:6px;border-top:1px dashed rgba(255,255,255,.12);white-space:pre-wrap;font-size:12px}'
      + '.xz-voice-user{display:flex;flex-direction:column;gap:4px}'
      + '.xz-voice-user .xz-voice-line{display:flex;align-items:center;gap:6px;flex-wrap:wrap}'
      + '.xz-voice-user .xz-link{background:transparent;border:0;color:#8fe9ff;cursor:pointer;font-size:11px;text-decoration:underline;padding:0}'
      + '.xz-voice-user input{border-radius:7px;border:1px solid rgba(56,225,255,.35);background:rgba(4,12,22,.85);color:#d7ecff;'
      + 'padding:3px 7px;font-size:12px;min-width:200px}'
      + '.xz-voice-user .xz-voice-tag{font-size:10px;opacity:.6}'
      + '.xz-hl-row{background:rgba(255,196,102,.16)!important;outline:1px solid rgba(255,196,102,.45)}'
      + '.xz-voice-btn.rec{color:#ff7aa8;border-color:rgba(255,93,162,.6);background:rgba(255,93,162,.16)}'
      + '.xz-toast{position:fixed;left:50%;bottom:42px;transform:translateX(-50%);z-index:99999;background:rgba(8,18,30,.94);'
      + 'border:1px solid rgba(56,225,255,.35);color:#d7ecff;border-radius:9px;padding:7px 14px;font-size:12.5px}'
      + '@media (max-width:760px){.xz-acb{font-size:11px;padding:6px 9px}.xz-acb .xz-acb-last{max-width:160px}'
      + '.xz-card{padding:7px 8px;font-size:12px}.xz-asug .xz-sug-t{max-width:180px}}'
      /* 依据/置信度/澄清/历史计划 样式 */
      + '.xz-card .xz-conf{display:inline-flex;align-items:center;gap:3px;font-size:10.5px;padding:1px 7px;border-radius:999px;border:1px solid rgba(255,255,255,.18);font-weight:700}'
      + '.xz-card .xz-conf.high{color:#8ff0b0;border-color:rgba(74,222,128,.5);background:rgba(74,222,128,.09)}'
      + '.xz-card .xz-conf.medium{color:#ffd27a;border-color:rgba(255,196,102,.5);background:rgba(255,196,102,.09)}'
      + '.xz-card .xz-conf.low{color:#ff9cc4;border-color:rgba(255,93,162,.5);background:rgba(255,93,162,.09)}'
      + '.xz-card .xz-step-ev{flex-basis:100%;margin:2px 0 0 13px;padding:5px 8px;border-radius:7px;background:rgba(56,225,255,.05);border:1px solid rgba(56,225,255,.14);font-size:11.5px;line-height:1.55;color:#bfe0f5}'
      + '.xz-card .xz-step-ev .xz-ev-row{margin:1px 0;word-break:break-word}'
      + '.xz-card .xz-step-ev .xz-ev-k{color:#8fe9ff;font-weight:600;margin-right:4px}'
      + '.xz-card .xz-step-ev .xz-ev-basis{margin:0;padding-left:16px}'
      + '.xz-card .xz-tag-ok{color:#8ff0b0;font-size:10.5px;border:1px solid rgba(74,222,128,.4);border-radius:5px;padding:0 5px}'
      + '.xz-card .xz-tag-fix{color:#ffd27a;font-size:10.5px;border:1px solid rgba(255,196,102,.45);border-radius:5px;padding:0 5px;cursor:help}'
      + '.xz-card .xz-riskline{margin:4px 0;padding:5px 8px;border-radius:8px;background:rgba(255,196,102,.07);border:1px dashed rgba(255,196,102,.3);font-size:11.5px;color:#ffe2a8}'
      + '.xz-card .xz-rollback{margin:4px 0;padding:5px 8px;border-radius:8px;background:rgba(255,93,162,.09);border:1px solid rgba(255,93,162,.35);font-size:11.5px;color:#ffb3d2;white-space:pre-wrap}'
      + '.xz-card .xz-clarify{margin:6px 0;padding:7px 9px;border-radius:9px;background:rgba(255,196,102,.09);border:1px solid rgba(255,196,102,.35);font-size:12px;color:#ffe6bd}'
      + '.xz-card .xz-clarify-opts{display:flex;gap:6px;flex-wrap:wrap;margin-top:6px}'
      + '.xz-card .xz-clarify-opt{border:1px solid rgba(255,196,102,.5);background:rgba(255,196,102,.14);color:#ffe2a8;border-radius:999px;padding:4px 12px;font-size:12px;cursor:pointer;min-height:28px}'
      + '.xz-card .xz-clarify-opt:hover{background:rgba(255,196,102,.26)}'
      + '.xz-card button:focus-visible,.xz-asug .xz-sug:focus-visible,.xz-hist-panel button:focus-visible{outline:2px solid #38e1ff;outline-offset:2px}'
      + '.xz-card button{min-height:28px}'
      + '.xz-hist-panel{position:fixed;right:18px;bottom:84px;z-index:9998;width:min(420px,92vw);max-height:62vh;overflow:auto;border-radius:12px;'
      + 'background:rgba(8,18,30,.97);border:1px solid rgba(56,225,255,.35);box-shadow:0 10px 34px rgba(0,0,0,.45);padding:10px 12px;font-size:12px;color:#d7ecff}'
      + '.xz-hist-panel[hidden]{display:none}'
      + '.xz-hist-panel .xz-hist-head{display:flex;align-items:center;gap:8px;margin-bottom:6px;font-weight:700;color:#bfeaff}'
      + '.xz-hist-panel .xz-hist-head button{margin-left:auto;background:transparent;border:1px solid rgba(56,225,255,.3);color:#bfeaff;border-radius:7px;padding:2px 8px;cursor:pointer}'
      + '.xz-hist-panel .xz-hist-item{border:1px solid rgba(255,255,255,.08);border-radius:9px;padding:6px 8px;margin-bottom:6px;background:rgba(255,255,255,.03)}'
      + '.xz-hist-panel .xz-hist-meta{font-size:10.5px;opacity:.7;margin-bottom:2px}'
      + '.xz-hist-panel .xz-hist-raw{font-weight:600;word-break:break-word}'
      + '.xz-hist-panel .xz-hist-reply{opacity:.85;font-size:11.5px;margin-top:2px;white-space:pre-wrap;max-height:64px;overflow:hidden}'
      + '.xz-hist-panel .xz-hist-acts{display:flex;gap:6px;margin-top:5px}'
      + '.xz-hist-panel .xz-hist-acts button{border:1px solid rgba(56,225,255,.32);background:rgba(56,225,255,.08);color:#cfefff;border-radius:7px;padding:2px 10px;font-size:11.5px;cursor:pointer}'
      + '@media (prefers-reduced-motion: reduce){.xz-card,.xz-asug .xz-sug,.xz-hist-panel{transition:none!important;scroll-behavior:auto!important}}'
      + '@media (max-width:760px){.xz-hist-panel{right:6px;left:6px;width:auto;bottom:70px}.xz-card .xz-clarify-opt{min-height:40px}.xz-card button{min-height:40px}}';
    var st = document.createElement('style');
    st.id = 'xzAssistStyle';
    st.textContent = css;
    document.head.appendChild(st);
  }

  /* ---------------- DOM 注入 ---------------- */
  function injectUi() {
    injectStyle();
    var chat = document.querySelector('.chat');
    if (!chat) return;
    if (!document.getElementById('xzAssistCtx')) {
      var head = chat.querySelector('.chat-head');
      var bar = el('div', 'xz-acb');
      bar.id = 'xzAssistCtx';
      bar.setAttribute('data-testid', 'assist-context-bar');
      if (head && head.parentNode) head.parentNode.insertBefore(bar, head.nextSibling);
      else chat.insertBefore(bar, chat.firstChild);
      renderCtxBar();
    }
    if (!document.getElementById('xzAssistSug')) {
      var quick = chat.querySelector('.quick-row');
      var sug = el('div', 'xz-asug');
      sug.id = 'xzAssistSug';
      sug.hidden = true;
      if (quick && quick.parentNode) quick.parentNode.insertBefore(sug, quick);
      else {
        var comp0 = chat.querySelector('.composer');
        if (comp0 && comp0.parentNode) comp0.parentNode.insertBefore(sug, comp0);
      }
    }
    if (!document.getElementById('xzAssistPortrait')) {
      var pt = el('div', 'xz-apt');
      pt.id = 'xzAssistPortrait';
      pt.hidden = true;
      pt.setAttribute('data-testid', 'assist-portrait-strip');
      var quickP = chat.querySelector('.quick-row');
      if (quickP && quickP.parentNode) quickP.parentNode.insertBefore(pt, quickP);
      else {
        var compP = chat.querySelector('.composer');
        if (compP && compP.parentNode) compP.parentNode.insertBefore(pt, compP);
      }
      renderPortraitStrip(false);
    }
    var comp = chat.querySelector('.composer');
    if (comp && !document.getElementById('xzVoiceBtn')) {
      var vb = el('button', 'mic xz-voice-btn');
      vb.id = 'xzVoiceBtn';
      vb.type = 'button';
      vb.title = '语音指令：说需求 → 自动理解并执行 → 语音+文字反馈';
      vb.setAttribute('aria-label', '语音指令');
      vb.setAttribute('data-testid', 'assist-voice-btn');
      try {
        vb.innerHTML = '<svg class="ic"><use href="#i-mic"></use></svg>';
      } catch (e) { vb.textContent = '语音'; }
      vb.onclick = function () { toggleVoiceCmd(); };
      var send = comp.querySelector('#btnSend');
      if (send && send.parentNode) send.parentNode.insertBefore(vb, send);
      else comp.appendChild(vb);
    }
  }

  /* ---------------- 上下文状态条 / 上报 ---------------- */
  function setBarBusy(on) {
    busyCount += on ? 1 : -1;
    if (busyCount < 0) busyCount = 0;
    renderCtxBar();
  }
  function renderCtxBar() {
    var bar = document.getElementById('xzAssistCtx');
    if (!bar) return;
    /* 保留已合并进案件条的全能中枢按钮区（由 innov_remind.js 注入，重绘时不销毁） */
    var keepOmni = bar.querySelector('.xz-acb-omni');
    if (keepOmni) bar.removeChild(keepOmni);
    bar.innerHTML = '';
    var c1 = el('span', 'xz-acb-case', '案件：' + (state.caseTitle || state.caseId ? (state.caseTitle || state.caseId) : '未指定'));
    bar.appendChild(c1);
    bar.appendChild(el('span', '', '·'));
    bar.appendChild(el('span', '', '页面：' + (state.page || activePageLabel())));
    if (state.objectLabel) {
      bar.appendChild(el('span', '', '·'));
      bar.appendChild(el('span', '', '对象：' + state.objectLabel));
    }
    if (busyCount > 0) bar.appendChild(el('span', 'xz-acb-busy', '正在理解并执行…'));
    var sp = el('span', 'xz-acb-sp');
    if (keepOmni) bar.appendChild(keepOmni);
    bar.appendChild(sp);
    if (state.lastSummary) {
      var ls = el('span', 'xz-acb-last', '最近：' + state.lastSummary);
      if (ls && state.lastSummary) { try { ls.title = state.lastSummary; } catch (eT) {} }
      ls.title = state.lastSummary;
      bar.appendChild(ls);
    }
    if (state.sessionId) {
      var ss = el('span', '', '会话 ' + shortId(state.sessionId));
      ss.title = state.sessionId;
      bar.appendChild(ss);
    }
    var hb = el('button', '', '最近计划');
    hb.type = 'button';
    hb.id = 'xzAssistHistBtn';
    hb.title = '查看最近计划并一键复用（Alt+K 聚焦输入，Esc 关闭面板；Ctrl+K 为全局命令面板）';
    hb.setAttribute('aria-label', '最近计划');
    hb.onclick = function () { toggleHistory(); };
    bar.appendChild(hb);
    var nb = el('button', '', '新会话');
    nb.type = 'button';
    nb.id = 'xzAssistNewSession';
    nb.title = '开始新的对话会话（保留案件上下文）';
    nb.onclick = function () { newSession(); };
    bar.appendChild(nb);
    renderPortraitStrip(false);
  }
  /* ---------------- 本案模拟画像成果条（真实后端数据，联动言景核验/动态还原/推演沙盘） ---------------- */
  function injectPortraitStyle() {
    if (document.getElementById('xzAssistPortraitStyle')) return;
    var st = document.createElement('style');
    st.id = 'xzAssistPortraitStyle';
    st.textContent = '.xz-apt{margin:2px 0 6px;padding:6px 8px;border-radius:10px;border:1px solid rgba(124,92,255,.32);background:rgba(124,92,255,.08);display:flex;flex-direction:column;gap:5px;font-size:11px;color:#dbe4f5}'
      + '.xz-apt[hidden]{display:none}'
      + '.xz-apt .xz-apt-head{display:flex;align-items:center;gap:6px;flex-wrap:wrap}'
      + '.xz-apt .xz-apt-title{font-weight:700;color:#eef2ff}'
      + '.xz-apt .xz-apt-btn{border:1px solid rgba(124,92,255,.45);background:rgba(124,92,255,.16);color:#e6e9ff;border-radius:7px;padding:2px 8px;font-size:10.5px;cursor:pointer;font-family:inherit}'
      + '.xz-apt .xz-apt-btn:hover{background:rgba(124,92,255,.28)}'
      + '.xz-apt .xz-apt-row{display:flex;gap:6px;flex-wrap:wrap}'
      + '.xz-apt .xz-apt-item{display:flex;align-items:center;gap:5px;padding:3px 6px;border-radius:8px;border:1px solid rgba(255,255,255,.12);background:rgba(255,255,255,.05);cursor:pointer;max-width:190px}'
      + '.xz-apt .xz-apt-item img{width:30px;height:30px;object-fit:cover;border-radius:6px;flex:none;background:#1e293b}'
      + '.xz-apt .xz-apt-name{white-space:nowrap;overflow:hidden;text-overflow:ellipsis;max-width:120px;color:#e8eeff}'
      + '.xz-apt .xz-apt-meta{font-size:10px;color:#9fb0cc}';
    document.head.appendChild(st);
  }
  function openCaseCardFromAssist(cardId, caseId) {
    function show() {
      var v2b = root.XZCaseDetailV2;
      var c2 = (v2b && typeof v2b.getController === 'function') ? v2b.getController() : null;
      if (!c2) return false;
      if (typeof v2b.showTab === 'function') v2b.showTab('intel');
      if (typeof c2.expandCard === 'function') c2.expandCard(cardId, true);
      try {
        var node = document.querySelector('.cd2-card[data-cd2-card="' + cardId + '"]');
        if (node && node.scrollIntoView) node.scrollIntoView({ block: 'start', behavior: 'smooth' });
      } catch (e) {}
      return true;
    }
    var v2 = root.XZCaseDetailV2;
    var ctl = (v2 && typeof v2.getController === 'function') ? v2.getController() : null;
    if (ctl && (!caseId || String(ctl.caseId) === String(caseId))) return show();
    if (caseId && typeof root.xopenDetail === 'function') {
      try {
        return Promise.resolve(root.xopenDetail(caseId)).then(function () { setTimeout(show, 280); return true; }).catch(function () { return false; });
      } catch (e) {}
    }
    return !!ctl && show();
  }
  function openCase3DFromAssist(caseId, withDynPanel) {
    function go() {
      var v2 = root.XZCaseDetailV2;
      var ctl = (v2 && typeof v2.getController === 'function') ? v2.getController() : null;
      if (ctl && typeof ctl.openScene3D === 'function') ctl.openScene3D();
      else if (root.__XZScene3D && typeof root.__XZScene3D.open === 'function') root.__XZScene3D.open();
      if (withDynPanel) {
        setTimeout(function () {
          try {
            var b = document.getElementById('s3DynBtn');
            if (b) b.click();
            if (root.XzInnovReenact && typeof root.XzInnovReenact.refresh === 'function') root.XzInnovReenact.refresh();
          } catch (e) {}
        }, 1000);
      }
    }
    var v2 = root.XZCaseDetailV2;
    var ctl0 = (v2 && typeof v2.getController === 'function') ? v2.getController() : null;
    if (ctl0 && (!caseId || String(ctl0.caseId) === String(caseId))) { go(); return; }
    if (caseId && typeof root.xopenDetail === 'function') {
      try { Promise.resolve(root.xopenDetail(caseId)).then(function () { setTimeout(go, 320); }).catch(function () { go(); }); return; } catch (e) {}
    }
    go();
  }
  function renderPortraitStrip(force) {
    var box = document.getElementById('xzAssistPortrait');
    if (!box) return;
    var cid = getCurrentCase();
    if (!cid) { box.hidden = true; box.innerHTML = ''; portraitSig = ''; return; }
    if (!force && portraitSig === cid) return;
    portraitSig = cid;
    injectPortraitStyle();
    var base = String(root.__xzApiBase || 'http://127.0.0.1:8766').replace(/\/+$/, '');
    fetch(base + '/portrait/list?case_id=' + encodeURIComponent(cid) + '&limit=5&with_png=1', { cache: 'no-store' }).then(function (r) { return r.json(); }).then(function (res) {
      if (portraitSig !== cid) return;
      var arr = (res && res.portraits) || [];
      box.innerHTML = '';
      if (!arr.length) { box.hidden = true; return; }
      var TC = { suspect: '嫌疑人', vehicle: '车辆', evidence: '物证', object: '物证', scene: '现场还原' };
      var head = el('div', 'xz-apt-head');
      head.appendChild(el('span', 'xz-apt-title', '本案模拟画像成果（' + arr.length + ' 张）'));
      function mkB(label, fn) {
        var b = el('button', 'xz-apt-btn', label);
        b.type = 'button';
        b.onclick = function (ev) { ev.stopPropagation(); try { fn(); } catch (e) {} };
        return b;
      }
      head.appendChild(mkB('画像室', function () { if (root.XzPortrait && typeof root.XzPortrait.open === 'function') root.XzPortrait.open(cid); }));
      head.appendChild(mkB('言景核验', function () { openCaseCardFromAssist('testimony', cid); }));
      head.appendChild(mkB('动态还原', function () { openCase3DFromAssist(cid, true); }));
      head.appendChild(mkB('推演沙盘', function () { openCaseCardFromAssist('sandbox', cid); }));
      box.appendChild(head);
      var row = el('div', 'xz-apt-row');
      arr.forEach(function (it) {
        if (!it || typeof it !== 'object') return;
        var item = el('div', 'xz-apt-item');
        item.title = (it.note || it.name || '') + '（点击继续编辑画像）';
        if (it.png_b64) {
          var img = document.createElement('img');
          img.alt = it.name || '画像';
          img.src = 'data:image/png;base64,' + it.png_b64;
          item.appendChild(img);
        }
        var info = el('div', '');
        info.appendChild(el('div', 'xz-apt-name', it.name || '未命名'));
        info.appendChild(el('div', 'xz-apt-meta', (TC[it.target_type] || it.target_type || '画像') + (it.ai_generated ? ' · AI 辅助' : '')));
        item.appendChild(info);
        item.onclick = function (ev) {
          ev.stopPropagation();
          if (root.XzPortrait && typeof root.XzPortrait.open === 'function') root.XzPortrait.open(cid);
        };
        row.appendChild(item);
      });
      box.appendChild(row);
      box.hidden = false;
    }).catch(function () { /* 失败静默：不显示、不造假 */ });
  }
  function buildUiContext(source) {
    var ctx = {
      page: activePageLabel(),
      module: '',
      source: source || 'text',
      case_id: getCurrentCase(),
      case_title: state.caseTitle || '',
      object_type: '',
      object_id: '',
      object_label: state.objectLabel || ''
    };
    try { if (typeof currentKey !== 'undefined' && currentKey) ctx.module = String(currentKey); } catch (e) {}
    var d = root.__xzDetail;
    if (d) {
      ctx.detail = { key: String(d.key || ''), id: String(d.id || '') };
      if (d.case_id) ctx.case_id = String(d.case_id);
      if (d.key === 'cases' && d.id) ctx.case_id = String(d.id);
      ctx.object_type = String(d.key || '');
      ctx.object_id = String(d.id || '');
    }
    try {
      if (typeof root.__xzUiContext === 'function') {
        var snap = root.__xzUiContext();
        if (snap) {
          var sj = typeof snap === 'string' ? JSON.parse(snap) : snap;
          if (sj && typeof sj === 'object') {
            ctx.scene3d = sj;
            if (!ctx.case_id && sj.case_id) ctx.case_id = String(sj.case_id);
            if (!state.page && sj.panel) ctx.page = String(sj.panel);
          }
        }
      }
    } catch (e2) {}
    return ctx;
  }
  function applyContext(ctx) {
    if (!ctx || typeof ctx !== 'object') return;
    if (ctx.case_id) { state.caseId = String(ctx.case_id); }
    if (ctx.case_title) { state.caseTitle = String(ctx.case_title); }
    if (ctx.page) state.page = String(ctx.page);
    if (ctx.object_label) state.objectLabel = String(ctx.object_label);
    if (ctx.session_id) setSession(ctx.session_id);
    renderCtxBar();
  }
  function updateCtxBar(ctx, resp) {
    if (ctx) applyContext(ctx);
    if (!ctx) state.page = activePageLabel();
    if (resp) {
      var u = resp.understanding || resp.reply || '';
      state.lastSummary = clip(String(u).replace(/\s+/g, ' '), 70);
    }
    renderCtxBar();
  }
  function reportContext() {
    if (!isLogged()) return Promise.resolve(null);
    var ctx = buildUiContext('context');
    var payload = {
      page: ctx.page, module: ctx.module, case_id: ctx.case_id, case_title: ctx.case_title,
      object_type: ctx.object_type, object_id: ctx.object_id, object_label: ctx.object_label,
      session_id: getSession(), role: getRole()
    };
    if (ctx.detail) { payload.object_type = ctx.detail.key; payload.object_id = ctx.detail.id; }
    return actionCall('assist.ctx.report', payload).then(function (r) {
      if (r && r.context) applyContext(r.context);
      return r;
    }).catch(function () { return null; });
  }

  /* ---------------- 计划卡片 ---------------- */
  var PLAN_STATUS = {
    done: ['已完成', 'done'], awaiting_confirm: ['待确认执行', 'confirm'], failed: ['执行失败', 'fail'],
    denied: ['权限不足', 'deny'], cancelled: ['已取消', ''], pending: ['执行中', 'confirm'], blocked: ['已拦截', 'fail'],
    clarifying: ['待补充信息', 'confirm']
  };
  var STEP_STATUS = {
    done: '完成', failed: '失败', pending_confirm: '待确认', pending: '等待中', running: '执行中',
    denied: '已拒绝', undone: '已撤销'
  };
  var CONF_LABEL = { high: '高', medium: '中', low: '低' };
  var STEP_STATUS_EXTRA = { done: ['完成', 'done'], failed: ['失败', 'fail'], pending_confirm: ['待确认', 'confirm'],
    pending: ['等待中', ''], running: ['执行中', 'confirm'], denied: ['已拒绝', 'deny'], undone: ['已撤销', ''], clarifying: ['待补充', 'confirm'] };
  var MODE_LABEL = { llm: '大模型规划', fallback: '离线规则规划', clarify: '澄清补全', correction: '纠正继承', reuse: '复用历史计划', suggestion: '主动建议', guard: '安全护栏' };
  function findPlanCard(planId) {
    var cards = document.querySelectorAll('.xz-card[data-plan-id]');
    for (var i = 0; i < cards.length; i++) {
      if (cards[i].getAttribute('data-plan-id') === String(planId)) return cards[i];
    }
    return null;
  }
  function buildStepEl(step) {
    var undone = !!step.undone;
    var cls = undone ? 'undone' : (step.status || '');
    var li = el('li', 'xz-step ' + cls);
    li.setAttribute('data-tool', step.tool || '');
    li.appendChild(el('span', 'xz-dot ' + cls));
    li.appendChild(el('span', 'xz-step-title', step.title || step.tool || '步骤'));
    li.appendChild(el('span', 'xz-step-tool', step.tool || ''));
    var statusTxt = undone ? '已撤销' : (STEP_STATUS[step.status] || step.status || '');
    li.appendChild(el('span', 'xz-step-tool', statusTxt));
    if (step.verified) { var vf = el('span', 'xz-tag-ok', '✓ 已核验'); vf.title = '执行后已核对数据库记录/状态'; li.appendChild(vf); }
    if (step.auto_fixed) { var fx = el('span', 'xz-tag-fix', '已自动修复'); fx.title = step.auto_fix_note || '参数修复后重试成功'; li.appendChild(fx); }
    var txt = '';
    if (undone) txt = '已撤销（原结果：' + clip(step.result_text || '', 90) + '）';
    else if (step.status === 'failed') txt = step.error || step.result_text || '执行失败';
    else if (step.status === 'pending_confirm') txt = '等待确认后执行';
    else if (step.status === 'denied') txt = step.error || '权限不足';
    else if (step.status === 'undone') txt = '已撤销';
    else txt = step.result_text || '';
    if (txt) {
      var st = el('div', 'xz-step-text', txt);
      st.setAttribute('role', 'status');
      li.appendChild(st);
    }
    /* 依据 / 影响 / 预计结果 / 置信度（可核对，不编造） */
    var ev = step.evidence;
    if (ev && typeof ev === 'object') {
      var box = el('div', 'xz-step-ev');
      var head = el('div', 'xz-ev-row');
      if (ev.confidence) {
        var cb = el('span', 'xz-conf ' + ev.confidence, '置信度 ' + (CONF_LABEL[ev.confidence] || ev.confidence));
        cb.title = ev.confidence_reason || '';
        head.appendChild(cb);
      }
      if (ev.expected) {
        var ex = el('span', '', ' 预计：' + ev.expected);
        head.appendChild(ex);
      }
      box.appendChild(head);
      if (ev.impact) box.appendChild(el('div', 'xz-ev-row', '影响：' + ev.impact));
      if (Array.isArray(ev.basis) && ev.basis.length) {
        var bl = el('ul', 'xz-ev-basis');
        ev.basis.forEach(function (b) { if (b) bl.appendChild(el('li', '', b)); });
        box.appendChild(bl);
      }
      if (ev.confidence_reason) box.appendChild(el('div', 'xz-ev-row', '依据说明：' + ev.confidence_reason));
      li.appendChild(box);
    }
    return li;
  }
  function buildDetail(step) {
    var d = el('div', 'xz-detail-item');
    d.appendChild(el('div', 'xz-step-title', '[' + (step.idx) + '] ' + (step.title || '') + ' · ' + (step.tool || '') + ' · ' + (step.status || '')
      + (step.verified ? ' · 已核验' : '') + (step.auto_fixed ? ' · 自动修复：' + (step.auto_fix_note || '') : '')));
    if (step.evidence && Array.isArray(step.evidence.basis) && step.evidence.basis.length) {
      d.appendChild(el('div', '', '依据：' + step.evidence.basis.join('；')));
    }
    if (step.args && Object.keys(step.args).length) {
      d.appendChild(el('div', '', '参数：'));
      try { d.appendChild(el('pre', '', JSON.stringify(step.args, null, 2))); } catch (e) {}
    }
    if (step.result_text) d.appendChild(el('pre', '', step.result_text));
    else if (step.error) d.appendChild(el('pre', '', '错误：' + step.error));
    if (step.result && step.result.items && step.result.items.length) {
      try { d.appendChild(el('pre', '', JSON.stringify(step.result, null, 2))); } catch (e2) {}
    }
    return d;
  }
  function renderPlanCard(resp, opts) {
    opts = opts || {};
    if (!resp || !resp.plan_id) return null;
    var planId = String(resp.plan_id);
    var card = findPlanCard(planId);
    var isNew = !card;
    if (!card) card = el('div', 'xz-card');
    card.setAttribute('data-plan-id', planId);
    card.setAttribute('data-status', resp.status || '');
    card.setAttribute('role', 'region');
    card.setAttribute('aria-label', '执行计划 ' + (resp.intent || ''));
    card.__resp = resp;
    card.innerHTML = '';
    var stInfo = PLAN_STATUS[resp.status] || [resp.status || '', ''];
    var head = el('div', 'xz-card-head');
    head.appendChild(el('span', 'xz-badge ' + stInfo[1], stInfo[0]));
    head.appendChild(el('span', 'xz-card-title', resp.source === 'suggestion' ? '建议已执行' : (resp.status === 'clarifying' ? '待补充信息' : '执行计划')));
    if (resp.mode) head.appendChild(el('span', 'xz-step-tool', MODE_LABEL[resp.mode] || resp.mode));
    if (resp.intent) head.appendChild(el('span', 'xz-step-tool', resp.intent));
    if (resp.confidence && resp.confidence.level) {
      var pcb = el('span', 'xz-conf ' + resp.confidence.level, '置信度 ' + (resp.confidence.label || CONF_LABEL[resp.confidence.level] || ''));
      pcb.title = resp.confidence.reason || '';
      head.appendChild(pcb);
    }
    if (resp.corrected_from) head.appendChild(el('span', 'xz-step-tool', '已继承上一轮计划'));
    if (resp.reused_from) head.appendChild(el('span', 'xz-step-tool', '复用历史计划'));
    if (resp.understanding) {
      var un = el('span', 'xz-card-under', resp.understanding);
      un.title = resp.understanding;
      head.appendChild(un);
    }
    card.appendChild(head);
    var steps = Array.isArray(resp.steps) ? resp.steps : [];
    if (steps.length) {
      var ol = el('ol', 'xz-steps');
      ol.setAttribute('role', 'list');
      steps.forEach(function (s) { ol.appendChild(buildStepEl(s)); });
      card.appendChild(ol);
    }
    /* 待补充信息：展示问题与快捷选项（一键回复继续原计划） */
    if (resp.clarify && typeof resp.clarify === 'object' && resp.status === 'clarifying') {
      var cbox = el('div', 'xz-clarify');
      cbox.setAttribute('role', 'status');
      cbox.appendChild(el('div', '', '需要补充：' + (resp.clarify.question || '请补充必要信息')));
      var opts = Array.isArray(resp.clarify.options) ? resp.clarify.options : [];
      if (opts.length) {
        var orow = el('div', 'xz-clarify-opts');
        opts.forEach(function (o) {
          if (!o) return;
          var ob = el('button', 'xz-clarify-opt', String(o));
          ob.type = 'button';
          ob.setAttribute('aria-label', '补充：' + o);
          ob.onclick = function () { askText(String(o)); };
          orow.appendChild(ob);
        });
        cbox.appendChild(orow);
      }
      card.appendChild(cbox);
    }
    /* 风险摘要 / 自动回滚提示 */
    if (resp.risk_summary && resp.risk_summary.summary) {
      var rl = el('div', 'xz-riskline', '执行前自检：' + resp.risk_summary.summary
        + (resp.risk_summary.irreversible ? '（含不可撤销步骤，请重点核对）' : ''));
      card.appendChild(rl);
    }
    if (resp.auto_rolled_back) {
      card.appendChild(el('div', 'xz-rollback', '已自动回滚本次已完成的写操作，避免留下半成品：\n' + (resp.auto_rollback_notes || '')));
    }
    /* 操作按钮 */
    var actions = el('div', 'xz-actions');
    function btn(label, cls, fn) {
      var b = el('button', 'xz-btn ' + (cls || ''), label);
      b.type = 'button';
      b.onclick = function () {
        if (b.disabled) return;
        b.disabled = true;
        Promise.resolve().then(fn).catch(function (e) { toastSafe('操作失败：' + (e && e.message ? e.message : e)); })
          .then(function () { try { b.disabled = false; } catch (e2) {} });
      };
      actions.appendChild(b);
      return b;
    }
    if (resp.confirmable) {
      btn('确认执行', 'primary', function () { return planAction('confirm', planId); });
      btn('编辑计划', '', function () { toggleEdit(card, resp); });
      btn('取消', 'danger', function () { return planAction('cancel', planId); });
    }
    if (resp.status === 'failed') {
      btn('重试', 'primary', function () { return planAction('retry', planId); });
    }
    if (resp.undoable) {
      btn('撤销本次写操作', '', function () { return planAction('undo', planId); });
    }
    if (actions.childNodes.length) card.appendChild(actions);
    /* 编辑区（按钮触发显示） */
    var edit = el('div', 'xz-edit');
    edit.hidden = true;
    edit.__built = false;
    card.appendChild(edit);
    /* 可展开的完整理解与操作记录 */
    var det = el('details', 'xz-detail');
    det.appendChild(el('summary', '', '查看理解与操作记录'));
    var info = el('div', '', '意图：' + (resp.intent || '') + ' · 模式：' + (resp.mode || '') + ' · 计划：' + planId
      + (resp.session_id ? ' · 会话：' + resp.session_id : '') + ' · 状态：' + (resp.status || ''));
    det.appendChild(info);
    if (resp.understanding) det.appendChild(el('div', '', '理解：' + resp.understanding));
    steps.forEach(function (s) { det.appendChild(buildDetail(s)); });
    if (resp.reply) det.appendChild(el('pre', '', '回复：' + resp.reply));
    card.appendChild(det);
    if (resp.source === 'suggestion' || opts.appendReply) {
      if (resp.reply) card.appendChild(el('div', 'xz-card-reply', resp.reply));
    }
    if (opts.voice) {
      var vmeta = el('div', 'xz-step-tool', '语音指令：ASR=' + (opts.asr ? '是' : '否') + ' · 回复已由全双工实时语音播报');
      card.appendChild(vmeta);
    }
    if (isNew) {
      var scroll = document.getElementById('chatScroll');
      if (scroll) { scroll.appendChild(card); scroll.scrollTop = scroll.scrollHeight; }
      else {
        var chat = document.querySelector('.chat');
        if (chat) chat.appendChild(card);
      }
      announce((PLAN_STATUS[resp.status] || [resp.status || ''])[0] + '：' + (resp.understanding || resp.reply || ''));
    }
    if (isNew && (resp.source === 'suggestion' || opts.appendReply) && resp.reply && typeof appendMsg === 'function') {
      /* 卡片已含回复，避免再重复气泡；此处不额外追加 */
    }
    return card;
  }
  function toggleEdit(card, resp) {
    var edit = card.querySelector('.xz-edit');
    if (!edit) return;
    if (!edit.hidden) { edit.hidden = true; return; }
    if (!edit.__built) {
      edit.innerHTML = '';
      edit.appendChild(el('div', 'xz-step-tool', '编辑待执行步骤参数（JSON），保存后可再确认执行；已执行步骤不可编辑'));
      var steps = Array.isArray(resp.steps) ? resp.steps : [];
      steps.forEach(function (s) {
        if (s.status === 'done' || s.status === 'undone') return;
        var wrap = el('div', 'xz-edit-step');
        wrap.setAttribute('data-idx', String(s.idx));
        wrap.appendChild(el('label', '', '步骤 ' + s.idx + '：' + (s.title || s.tool || '') + '（' + (s.tool || '') + '）'));
        var ta = el('textarea');
        ta.rows = 4;
        try { ta.value = JSON.stringify(s.args || {}, null, 2); } catch (e) { ta.value = '{}'; }
        wrap.appendChild(ta);
        edit.appendChild(wrap);
      });
      var saveBtn = el('button', 'xz-btn primary', '保存修改');
      saveBtn.type = 'button';
      saveBtn.onclick = function () {
        var list = [];
        var nodes = edit.querySelectorAll('.xz-edit-step');
        for (var i = 0; i < nodes.length; i++) {
          var idx = Number(nodes[i].getAttribute('data-idx'));
          var ta = nodes[i].querySelector('textarea');
          var args = {};
          try { args = JSON.parse(ta.value || '{}'); } catch (e3) { toastSafe('步骤 ' + idx + ' 参数不是有效 JSON'); return; }
          list.push({ idx: idx, args: args });
        }
        edit.hidden = true;
        planAction('update', resp.plan_id, { steps: list });
      };
      edit.appendChild(saveBtn);
      edit.__built = true;
    }
    edit.hidden = false;
  }
  function planAction(kind, planId, extra) {
    var args = { plan_id: planId, role: getRole() };
    if (extra) Object.keys(extra).forEach(function (k) { args[k] = extra[k]; });
    return actionCall('assist.plan.' + kind, args).then(function (resp) {
      if (!resp || resp.ok === false) {
        toastSafe((resp && resp.message) || '操作失败');
        return;
      }
      renderPlanCard(resp, { voice: false, appendReply: true });
      executeUiActions(resp.ui);
      renderSuggestions(resp.suggestions);
      updateCtxBar(resp.context, resp);
      return resp;
    }).catch(function (e) {
      toastSafe('操作失败：' + (e && e.message ? e.message : e));
    });
  }
  function appendBubble(role, text) {
    if (!text) return;
    try { if (typeof appendMsg === 'function') { appendMsg(role, String(text)); return; } } catch (e) {}
    var scroll = document.getElementById('chatScroll');
    if (!scroll) return;
    var msg = el('div', 'msg ' + (role === 'user' ? 'user' : 'ai'));
    var b = el('div', 'bubble');
    String(text).split(/\n{2,}/).forEach(function (p) { b.appendChild(el('p', '', p)); });
    msg.appendChild(b);
    scroll.appendChild(msg);
    scroll.scrollTop = scroll.scrollHeight;
  }
  /* 从卡片/建议/历史面板主动发起一轮文本指令（澄清选项、历史复用等） */
  function askText(text) {
    var t = String(text == null ? '' : text).trim();
    if (!t) return Promise.resolve(null);
    appendBubble('user', t);
    if (typeof root.xzSemanticAsk !== 'function') { toastSafe('助手尚未就绪，请稍后重试'); return Promise.resolve(null); }
    return Promise.resolve(root.xzSemanticAsk(t, 'text')).then(function (r) {
      if (r && r.stale) return r;
      if (r && !r.resp && r.reply) appendBubble('ai', r.reply);
      return r;
    }).catch(function (e) { toastSafe('操作失败：' + (e && e.message ? e.message : e)); return null; });
  }

  /* ---------------- 打开页面并高亮 ---------------- */
  var PAGE_LABEL = {
    cases: '案件', persons: '人员', evidence: '证据', documents: '文书', deadlines: '期限',
    properties: '财物', agents: '编排', meetings: '会议', audit: '审计', assistant: '助手', equip: '警用装备', portrait: '模拟画像'
  };
  function openModuleByPage(u) {
    var key = String(u.page || '');
    var label = PAGE_LABEL[key] || u.page_label || '案件';
    if (key === 'portrait') {
      try {
        if (root.XzPortrait && typeof root.XzPortrait.open === 'function') { root.XzPortrait.open(); return Promise.resolve(); }
      } catch (ePt0) {}
      return Promise.resolve();
    }
    if (key === 'equip') {
      try {
        if (root.XZEquipHub && typeof root.XZEquipHub.open === 'function') { root.XZEquipHub.open(); return Promise.resolve(); }
        var fab = document.getElementById('xzDevFab');
        if (fab) { fab.click(); return Promise.resolve(); }
      } catch (eEq0) {}
      return Promise.resolve();
    }
    if (label === '助手' || key === 'assistant') {
      var br = document.querySelector('.rail-btn[data-mod="助手"]');
      if (br) { try { br.click(); } catch (e0) {} }
      return Promise.resolve();
    }
    var rail = null;
    try {
      var railBtns = document.querySelectorAll('.rail-btn[data-mod]');
      for (var rb = 0; rb < railBtns.length; rb++) {
        if (railBtns[rb].getAttribute('data-mod') === String(label)) { rail = railBtns[rb]; break; }
      }
    } catch (eSel) {}
    if (rail) {
      try {
        document.querySelectorAll('.rail-btn').forEach(function (x) { x.classList.remove('active'); });
        rail.classList.add('active');
        var pt = document.getElementById('pageTitle');
        if (pt) {
          pt.textContent = label + ' ';
          var ptTag = document.createElement('span'); ptTag.className = 'tag'; ptTag.textContent = 'LOCAL DATA';
          pt.appendChild(ptTag);
        }
      } catch (e1) {}
    }
    try {
      if (typeof xloadModule === 'function') {
        return Promise.resolve(xloadModule(key, label)).catch(function () {});
      }
    } catch (e2) {}
    if (rail) { try { rail.click(); } catch (e3) {} }
    return sleep(400);
  }
  function highlightRow(u) {
    var key = String(u.page || '');
    var label = PAGE_LABEL[key] || u.page_label || '';
    var hid = u.highlight_id ? String(u.highlight_id) : '';
    var hlabel = u.highlight_label ? String(u.highlight_label) : '';
    var rows = [];
    try { if (typeof currentRows !== 'undefined' && Array.isArray(currentRows)) rows = currentRows; } catch (e) {}
    var idx = -1;
    if (hid) {
      for (var i = 0; i < rows.length; i++) if (rows[i] && String(rows[i].id) === hid) { idx = i; break; }
    }
    var trs = document.querySelectorAll('#workspace tbody tr');
    var target = null;
    if (idx >= 0 && idx < trs.length) target = trs[idx];
    if (!target && hlabel && trs.length) {
      for (var j = 0; j < trs.length; j++) {
        if (trs[j].textContent && trs[j].textContent.indexOf(hlabel) >= 0) { target = trs[j]; break; }
      }
    }
    if (target) {
      try {
        target.classList.add('xz-hl-row');
        target.scrollIntoView({ block: 'center', behavior: 'smooth' });
        target.style.transition = 'background .2s';
        setTimeout(function () { try { target.classList.remove('xz-hl-row'); } catch (e) {} }, 4200);
      } catch (e2) {}
      toastSafe('已打开' + label + '并定位：' + (hlabel || hid));
    } else if (!hid && !hlabel && trs.length && (u.case_no || u.case_title)) {
      var matched = [];
      for (var k = 0; k < trs.length; k++) {
        var tx = trs[k].textContent || '';
        if ((u.case_no && tx.indexOf(u.case_no) >= 0) || (u.case_title && tx.indexOf(u.case_title) >= 0)) matched.push(trs[k]);
      }
      if (matched.length) {
        matched.forEach(function (tr) {
          try {
            tr.classList.add('xz-hl-row');
            setTimeout(function () { try { tr.classList.remove('xz-hl-row'); } catch (e) {} }, 5200);
          } catch (e) {}
        });
        try { matched[0].scrollIntoView({ block: 'center', behavior: 'smooth' }); } catch (e) {}
        toastSafe('已打开' + label + '，高亮「' + (u.case_title || u.case_no) + '」相关 ' + matched.length + ' 条');
      } else {
        toastSafe('已打开' + label + (u.case_title ? '（案件：' + u.case_title + '）' : ''));
      }
    } else {
      toastSafe('已打开' + label + (u.case_title ? '（案件：' + u.case_title + '）' : ''));
    }
    if (u.case_id) { state.caseId = String(u.case_id); if (u.case_title) state.caseTitle = String(u.case_title); }
    state.page = label;
    if (hlabel) state.objectLabel = hlabel;
    renderCtxBar();
  }
  function executeUiActions(uiList) {
    if (!Array.isArray(uiList) || !uiList.length) return Promise.resolve();
    var chain = Promise.resolve();
    uiList.forEach(function (u) {
      if (!u || u.type !== 'open_page') return;
      chain = chain.then(function () { return openModuleByPage(u); }).then(function () {
        return sleep(120);
      }).then(function () { highlightRow(u); }).catch(function () {});
    });
    return chain.then(function () { reportContext(); });
  }

  /* ---------------- 主动建议 ---------------- */
  function renderSuggestions(list) {
    var box = document.getElementById('xzAssistSug');
    if (!box) return;
    if (!Array.isArray(list)) list = [];
    /* 去重：相同建议文案只保留一条 */
    var seenA = {};
    list = list.filter(function (s) {
      var k = ((s && (s.title || '')) + '|' + (s && (s.text || '')));
      if (seenA[k]) return false;
      seenA[k] = 1;
      return true;
    });
    sugCache = list.slice(0, 3);
    box.innerHTML = '';
    if (!sugCache.length) { box.hidden = true; return; }
    box.hidden = false;
    box.setAttribute('role', 'status');
    box.appendChild(el('span', 'xz-sug-lab', '主动建议'));
    sugCache.forEach(function (s) {
      var chip = el('span', 'xz-sug');
      chip.setAttribute('role', 'button');
      chip.setAttribute('tabindex', '0');
      chip.setAttribute('aria-label', '采纳建议：' + (s.title || s.text || ''));
      chip.setAttribute('data-sug-id', s.id || '');
      chip.setAttribute('data-sug-key', s.key || '');
      var t = el('span', 'xz-sug-t', s.text || s.title || '');
      var why = (s.title ? s.title + '：' : '') + (s.text || '');
      if (s.reason) why += '\n依据：' + s.reason;
      if (s.has_history) why += '\n历史采纳率：' + Math.round((s.adoption_rate || 0) * 100) + '%';
      t.title = why;
      chip.appendChild(t);
      chip.onclick = function () { acceptSuggestion(s); };
      chip.onkeydown = function (ev) { if (ev.key === 'Enter' || ev.key === ' ') { ev.preventDefault(); acceptSuggestion(s); } };
      var x = el('button', 'xz-sug-x', '×');
      x.type = 'button';
      x.title = '关闭该建议（4 小时内不再提示）';
      x.setAttribute('aria-label', '关闭建议');
      x.onclick = function (ev) { ev.stopPropagation(); dismissSuggestion(s, chip); };
      chip.appendChild(x);
      box.appendChild(chip);
    });
  }
  function refreshSuggestions(force) {
    if (!isLogged()) return Promise.resolve();
    var now = Date.now();
    if (!force && now - lastSugAt < 15000) return Promise.resolve();
    lastSugAt = now;
    var rid = (window.__xzSugSeq = (window.__xzSugSeq || 0) + 1);
    var ctx = buildUiContext('suggest');
    var args = { session_id: getSession(), case_id: getCurrentCase(), role: getRole(), ui_context: JSON.stringify(ctx) };
    return actionCall('assist.suggest', args).then(function (resp) {
      if (rid !== window.__xzSugSeq) return;
      if (resp && resp.ok) {
        if (resp.context) applyContext(resp.context);
        renderSuggestions(resp.suggestions || []);
      }
    }).catch(function () {});
  }
  function dismissSuggestion(s, chip) {
    if (chip) { try { chip.style.opacity = '.4'; } catch (e) {} }
    actionCall('assist.suggest.dismiss', { id: s.id, key: s.key, role: getRole(), session_id: getSession() }).then(function (resp) {
      if (resp && resp.ok) {
        toastSafe('已关闭该建议，4 小时内不再提示');
        var idx = sugCache.indexOf(s);
        if (idx >= 0) sugCache.splice(idx, 1);
        renderSuggestions(sugCache);
      }
    }).catch(function (e) { toastSafe('操作失败：' + (e && e.message ? e.message : e)); });
  }
  function acceptSuggestion(s) {
    if (!s || !s.id) { toastSafe('建议已失效，请刷新'); return; }
    toastSafe('正在执行建议：' + (s.title || ''));
    actionCall('assist.suggest.accept', { id: s.id, role: getRole(), session_id: getSession() }).then(function (resp) {
      if (!resp || resp.ok === false) { toastSafe((resp && resp.message) || '建议执行失败'); return; }
      renderPlanCard(resp, { voice: false, appendReply: true });
      executeUiActions(resp.ui);
      updateCtxBar(resp.context, resp);
      lastSugAt = 0;
      setTimeout(function () { refreshSuggestions(true); }, 600);
    }).catch(function (e) { toastSafe('建议执行失败：' + (e && e.message ? e.message : e)); });
  }

  /* ---------------- 无障碍播报 / 最近计划与复用 ---------------- */
  function ensureLive() {
    var lv = document.getElementById('xzAssistLive');
    if (!lv) {
      lv = el('div', '');
      lv.id = 'xzAssistLive';
      lv.setAttribute('aria-live', 'polite');
      lv.setAttribute('role', 'status');
      lv.style.cssText = 'position:absolute;width:1px;height:1px;overflow:hidden;clip:rect(0 0 0 0);white-space:nowrap;';
      document.body.appendChild(lv);
    }
    return lv;
  }
  function announce(msg) {
    try { ensureLive().textContent = String(msg || '').slice(0, 300); } catch (e) {}
  }
  function ensureHistoryPanel() {
    var p = document.getElementById('xzAssistHistory');
    if (p) return p;
    p = el('div', 'xz-hist-panel');
    p.id = 'xzAssistHistory';
    p.hidden = true;
    p.setAttribute('role', 'dialog');
    p.setAttribute('aria-label', '最近计划');
    document.body.appendChild(p);
    return p;
  }
  function toggleHistory() {
    var p = ensureHistoryPanel();
    if (!p.hidden) { p.hidden = true; return; }
    p.hidden = false;
    loadHistory();
  }
  function loadHistory() {
    var p = ensureHistoryPanel();
    var h = el('div', 'xz-hist-head');
    h.appendChild(el('span', '', '最近计划（可一键复用）'));
    var cl = el('button', '', '关闭');
    cl.type = 'button';
    cl.setAttribute('aria-label', '关闭最近计划面板');
    cl.onclick = function () { p.hidden = true; };
    h.appendChild(cl);
    p.innerHTML = '';
    p.appendChild(h);
    p.appendChild(el('div', 'xz-hist-meta', '正在加载…'));
    actionCall('assist.plan.list', { case_id: getCurrentCase(), limit: 8, session_id: getSession() }).then(function (resp) {
      p.innerHTML = '';
      p.appendChild(h);
      var plans = (resp && Array.isArray(resp.plans)) ? resp.plans : [];
      if (!plans.length) { p.appendChild(el('div', 'xz-hist-meta', '暂无历史计划')); return; }
      plans.forEach(function (pl) {
        var it = el('div', 'xz-hist-item');
        it.appendChild(el('div', 'xz-hist-meta', (pl.created_at || '') + ' · ' + (pl.intent || '') + ' · ' + (pl.status || '') + (pl.mode ? ' · ' + (MODE_LABEL[pl.mode] || pl.mode) : '')));
        it.appendChild(el('div', 'xz-hist-raw', pl.raw_text || '(无原始指令)'));
        if (pl.reply) it.appendChild(el('div', 'xz-hist-reply', clip(String(pl.reply).replace(/\s+/g, ' '), 140)));
        var acts = el('div', 'xz-hist-acts');
        var rb = el('button', '', '复用此计划');
        rb.type = 'button';
        rb.setAttribute('aria-label', '复用计划：' + (pl.raw_text || ''));
        rb.onclick = function () { reusePlan(pl.id, p); };
        acts.appendChild(rb);
        if (pl.status === 'awaiting_confirm') {
          var cb = el('button', '', '确认执行');
          cb.type = 'button';
          cb.onclick = function () { planAction('confirm', pl.id); p.hidden = true; };
          acts.appendChild(cb);
        }
        it.appendChild(acts);
        p.appendChild(it);
      });
    }).catch(function (e) {
      p.innerHTML = '';
      p.appendChild(h);
      p.appendChild(el('div', 'xz-hist-meta', '加载失败：' + (e && e.message ? e.message : e)));
    });
  }
  function reusePlan(planId, panel) {
    if (!planId) return;
    toastSafe('正在复用历史计划…');
    actionCall('assist.plan.reuse', { plan_id: planId, role: getRole(), session_id: getSession(), case_id: getCurrentCase() }).then(function (resp) {
      if (!resp || resp.ok === false) { toastSafe((resp && resp.message) || '复用失败'); return; }
      if (panel) panel.hidden = true;
      if (resp.session_id) setSession(resp.session_id);
      renderPlanCard(resp, { voice: false, appendReply: true });
      executeUiActions(resp.ui);
      renderSuggestions(resp.suggestions);
      updateCtxBar(resp.context, resp);
      toastSafe(resp.status === 'awaiting_confirm' ? '已生成待确认计划，请核对后确认执行' : '已复用历史计划');
    }).catch(function (e) { toastSafe('复用失败：' + (e && e.message ? e.message : e)); });
  }

  /* ---------------- 语音指令 ---------------- */
  function updateVoiceBtn(on) {
    var vb = document.getElementById('xzVoiceBtn');
    if (vb) vb.classList.toggle('rec', !!on);
  }
  /* 已无任何 TTS/音频合成播放：语音输出统一由全双工实时语音（XZDuplexVoice）负责。
   * 保留 stopAudio 作为兼容空操作（其他模块可能调用以停止旧播放）。 */
  function stopAudio() { if (audioEl) { try { audioEl.pause(); } catch (e) {} audioEl = null; } }
  function encodeWav16(pcm) {
    var len = pcm.length;
    var buf = new ArrayBuffer(44 + len * 2);
    var v = new DataView(buf);
    function ws(o, s) { for (var i = 0; i < s.length; i++) v.setUint8(o + i, s.charCodeAt(i)); }
    ws(0, 'RIFF'); v.setUint32(4, 36 + len * 2, true); ws(8, 'WAVEfmt ');
    v.setUint32(16, 16, true); v.setUint16(20, 1, true); v.setUint16(22, 1, true);
    v.setUint32(24, 16000, true); v.setUint32(28, 32000, true); v.setUint16(32, 2, true);
    v.setUint16(34, 16, true); ws(36, 'data'); v.setUint32(40, len * 2, true);
    var o = 44;
    for (var i = 0; i < len; i++) {
      var s = Math.max(-1, Math.min(1, pcm[i]));
      v.setInt16(o, s < 0 ? s * 0x8000 : s * 0x7fff, true);
      o += 2;
    }
    return buf;
  }
  function b64FromBuf(buf) {
    var bytes = new Uint8Array(buf);
    var bin = '';
    for (var i = 0; i < bytes.length; i += 8192) {
      bin += String.fromCharCode.apply(null, bytes.subarray(i, i + 8192));
    }
    return btoa(bin);
  }
  function resampleTo16k(merged, sr) {
    if (!sr || Math.abs(sr - 16000) < 1) return merged;
    var ratio = sr / 16000;
    var outLen = Math.max(1, Math.floor(merged.length / ratio));
    var out = new Float32Array(outLen);
    for (var i = 0; i < outLen; i++) {
      var pos = i * ratio;
      var i0 = Math.floor(pos);
      var i1 = Math.min(merged.length - 1, i0 + 1);
      var frac = pos - i0;
      out[i] = merged[i0] * (1 - frac) + merged[i1] * frac;
    }
    return out;
  }
  function toggleVoiceCmd() {
    if (recState) { stopRecording(true); return; }
    stopAudio();
    if (!isLogged()) { toastSafe('请先登录'); return; }
    if (!navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) { toastSafe('当前环境不支持麦克风录音'); return; }
    navigator.mediaDevices.getUserMedia({ audio: { channelCount: 1, echoCancellation: true, noiseSuppression: true, autoGainControl: true } })
      .then(function (stream) {
        var AC = root.AudioContext || root.webkitAudioContext;
        if (!AC) { stream.getTracks().forEach(function (t) { t.stop(); }); toastSafe('当前环境不支持音频采集'); return; }
        var ctx = new AC();
        var src = ctx.createMediaStreamSource(stream);
        var node = ctx.createScriptProcessor(4096, 1, 1);
        recState = { stream: stream, ctx: ctx, src: src, node: node, chunks: [], hasSpeech: false, lastLoud: 0, start: performance.now(), sr: ctx.sampleRate };
        recStopping = false;
        node.onaudioprocess = function (ev) {
          if (!recState) return;
          var d = ev.inputBuffer.getChannelData(0);
          var copy = new Float32Array(d.length);
          copy.set(d);
          recState.chunks.push(copy);
          var sum = 0;
          for (var i = 0; i < d.length; i++) sum += d[i] * d[i];
          var rms = Math.sqrt(sum / d.length);
          var now = performance.now();
          if (rms > 0.012) { recState.hasSpeech = true; recState.lastLoud = now; }
          if (recState.hasSpeech && recState.lastLoud && now - recState.lastLoud > 950 && recState.chunks.length > 8) {
            stopRecording(true);
          } else if (now - recState.start > 12000) {
            stopRecording(true);
          }
        };
        src.connect(node);
        node.connect(ctx.destination);
        updateVoiceBtn(true);
        toastSafe('正在聆听，请说出指令（停顿自动结束）…');
      }).catch(function (e) {
        toastSafe('无法开启麦克风：' + (e && e.message ? e.message : e));
      });
  }
  function stopRecording(submit) {
    if (!recState || recStopping) return;
    recStopping = true;
    var st = recState;
    recState = null;
    updateVoiceBtn(false);
    try { st.node.disconnect(); } catch (e) {}
    try { st.src.disconnect(); } catch (e2) {}
    try { st.stream.getTracks().forEach(function (t) { t.stop(); }); } catch (e3) {}
    try { st.ctx.close(); } catch (e4) {}
    if (!submit) { toastSafe('已取消语音输入'); return; }
    if (!st.hasSpeech) { toastSafe('未检测到清晰语音，请靠近麦克风重试'); return; }
    var total = 0;
    st.chunks.forEach(function (c) { total += c.length; });
    if (total < 1600) { toastSafe('录音太短，请完整说出指令'); return; }
    var merged = new Float32Array(total);
    var off = 0;
    st.chunks.forEach(function (c) { merged.set(c, off); off += c.length; });
    var pcm = resampleTo16k(merged, st.sr);
    var wav = encodeWav16(pcm);
    var b64 = b64FromBuf(wav);
    submitVoicePayload({ audio: b64 });
  }
  function submitVoicePayload(payload, skipOmni) {
    /* 全能中枢优先：语音统一入口（识别 -> 意图/计划 -> 执行 -> 卡片/播报）；未处理则回退既有助手 */
    if (!skipOmni && root.XZOmni && typeof root.XZOmni.voiceTurn === 'function' && payload && (payload.audio || payload.text)) {
      Promise.resolve(root.XZOmni.voiceTurn(payload)).then(function (handled) {
        if (!handled) submitVoicePayload(payload, true);
      }).catch(function () { submitVoicePayload(payload, true); });
      return;
    }
    var seq = ++reqSeq;
    stopAudio();
    setBarBusy(true);
    toastSafe('正在识别并执行…');
    var ctx = buildUiContext('voice');
    var req = {
      source: 'voice', session_id: getSession(), role: getRole(),
      ui_context: JSON.stringify(ctx), case_id: getCurrentCase() || ''
    };
    if (payload.audio) req.audio = payload.audio;
    if (payload.text) req.text = payload.text;
    if (payload.corrected_from) req.corrected_from = payload.corrected_from;
    req.tts = false; /* 禁用服务端 TTS（全双工实时语音由前端 XZDuplexVoice 负责） */
    if (payload.mode) req.mode = payload.mode;
    actionCall('assist.voice.turn', req).then(function (resp) {
      setBarBusy(false);
      if (seq !== reqSeq) return;
      if (!resp) { appendBubble('ai', '语音指令处理失败：后端未返回结果'); return; }
      if (resp.defer) {
        var tr = resp.transcript || payload.text || '';
        if (tr && typeof root.__xzAssistOrigAsk === 'function') {
          Promise.resolve(root.__xzAssistOrigAsk(tr, 'voice')).then(function (ask) {
            if (seq !== reqSeq) return;
            if (ask && ask.reply) appendBubble('ai', ask.reply);
            else appendBubble('ai', '该指令已交由界面指令总线处理。');
          }).catch(function () { appendBubble('ai', '该指令需由界面处理，请重试。'); });
        } else {
          appendBubble('ai', resp.message || '该语音指令需由前端界面指令总线处理。');
        }
        return;
      }
      if (resp.ok === false) {
        if (resp.code === 'ASR_FAILED') {
          var msg = document.getElementById('chatScroll') || document.querySelector('.chat');
          if (msg) {
            var card = el('div', 'xz-card');
            card.setAttribute('data-status', 'failed');
            var h = el('div', 'xz-card-head');
            h.appendChild(el('span', 'xz-badge fail', '语音识别失败'));
            h.appendChild(el('span', 'xz-card-under', resp.message || '请重试'));
            card.appendChild(h);
            var acts = el('div', 'xz-actions');
            var b = el('button', 'xz-btn primary', '重新说');
            b.type = 'button';
            b.onclick = function () { try { card.remove(); } catch (e) {} toggleVoiceCmd(); };
            acts.appendChild(b);
            card.appendChild(acts);
            msg.appendChild(card);
            msg.scrollTop = msg.scrollHeight;
          }
        } else {
          appendBubble('ai', '语音指令失败：' + (resp.message || '未知错误'));
        }
        return;
      }
      if (resp.session_id) setSession(resp.session_id);
      renderVoiceTranscript(resp);
      renderPlanCard(resp, {
        voice: true, appendReply: true, asr: !!resp.asr, tts: false, ttsError: ''
      });
      /* 禁止 TTS：不播放服务端 TTS 音频；优先用全双工实时语音播报回复摘要 */
      if (resp.reply && typeof window !== 'undefined' && window.XZDuplexVoice && typeof window.XZDuplexVoice.speak === 'function') {
        try { window.XZDuplexVoice.speak(String(resp.reply).slice(0, 360)); } catch (eTts) {}
      }
      executeUiActions(resp.ui);
      renderSuggestions(resp.suggestions);
      updateCtxBar(resp.context, resp);
    }).catch(function (e) {
      setBarBusy(false);
      if (seq !== reqSeq) return;
      appendBubble('ai', '语音指令处理失败：' + (e && e.message ? e.message : e));
    });
  }
  function renderVoiceTranscript(resp) {
    var scroll = document.getElementById('chatScroll') || document.querySelector('.chat');
    if (!scroll) return;
    var msg = el('div', 'msg user xz-voice-user');
    var b = el('div', 'bubble');
    var line = el('div', 'xz-voice-line');
    var tag = el('span', 'xz-voice-tag', resp.asr ? '语音识别' : '语音指令');
    line.appendChild(tag);
    var txt = el('span', 'xz-voice-text', resp.transcript || '');
    line.appendChild(txt);
    var corr = el('button', 'xz-link', '纠正');
    corr.type = 'button';
    corr.title = '识别有误？修改文字后重新执行';
    corr.onclick = function () {
      var old = line.innerHTML;
      line.innerHTML = '';
      var inp = el('input', '');
      inp.type = 'text';
      inp.value = resp.transcript || '';
      line.appendChild(inp);
      var go = el('button', 'xz-link', '重新执行');
      go.type = 'button';
      var cancel = el('button', 'xz-link', '取消');
      cancel.type = 'button';
      cancel.onclick = function () { line.innerHTML = old; };
      go.onclick = function () {
        var v = String(inp.value || '').trim();
        if (!v) { toastSafe('请输入纠正后的指令'); return; }
        line.innerHTML = '';
        line.appendChild(el('span', 'xz-voice-tag', '已纠正'));
        line.appendChild(el('span', 'xz-voice-text', v));
        submitVoicePayload({ text: v, corrected_from: resp.plan_id });
      };
      inp.onkeydown = function (ev) { if (ev.key === 'Enter') go.click(); };
      line.appendChild(go);
      line.appendChild(cancel);
      try { inp.focus(); } catch (e) {}
    };
    line.appendChild(corr);
    b.appendChild(line);
    msg.appendChild(b);
    scroll.appendChild(msg);
    scroll.scrollTop = scroll.scrollHeight;
  }

  /* ---------------- 对话入口：包装 xzSemanticAsk ---------------- */
  function askAssist(raw, source, extra) {
    var seq = ++reqSeq;
    stopAudio();
    setBarBusy(true);
    var ctx = buildUiContext(source);
    var payload = {
      text: raw, source: (source === 'voice' ? 'voice' : 'text'),
      session_id: getSession(), role: getRole(), ui_context: JSON.stringify(ctx)
    };
    var cid = getCurrentCase();
    if (cid) payload.case_id = cid;
    if (extra) Object.keys(extra).forEach(function (k) { payload[k] = extra[k]; });
    return actionCall('assist.turn', payload).then(function (resp) {
      setBarBusy(false);
      if (seq !== reqSeq) return { stale: true };
      return { resp: resp };
    }).catch(function (e) {
      setBarBusy(false);
      if (seq !== reqSeq) return { stale: true };
      return { error: (e && e.message) ? e.message : String(e) };
    });
  }
  function handleAssistResponse(resp, opts) {
    opts = opts || {};
    if (!resp || resp.ok === false) {
      if (opts.fallbackToOrig && typeof opts.origAsk === 'function') return null;
      return { handled: true, reply: (resp && (resp.reply || resp.message)) || '助手处理失败' };
    }
    if (resp.defer) return null;
    if (resp.session_id) setSession(resp.session_id);
    if (resp.plan_id) state.lastPlanId = String(resp.plan_id);
    if (resp.blocked) {
      return { handled: true, reply: resp.reply || '该请求触发办案安全护栏，已拒绝执行。' };
    }
    if (opts.voice) {
      /* 语音路径由 submitVoicePayload 处理，这里仅兜底 */
    }
    renderPlanCard(resp, { voice: !!opts.voice, appendReply: false });
    executeUiActions(resp.ui);
    renderSuggestions(resp.suggestions);
    updateCtxBar(resp.context, resp);
    return { handled: true, reply: resp.reply || '已处理。', executed: resp.status === 'done', resp: resp };
  }
  function installAskWrapper() {
    var origAsk = root.xzSemanticAsk;
    root.__xzAssistOrigAsk = origAsk;
    if (typeof origAsk !== 'function') return;
    root.xzSemanticAsk = async function (text, source) {
      var raw = String(text == null ? '' : text).trim();
      if (!raw) return { handled: false, reply: '' };
      var r = await askAssist(raw, source || 'text', {});
      if (r && r.stale) return { handled: true, reply: '', stale: true };
      if (r && r.resp && typeof r.resp === 'object') {
        var resp = r.resp;
        if (resp.ok === false) {
          return { handled: true, reply: resp.reply || resp.message || '助手处理失败', executed: false };
        }
        if (resp.defer) {
          if (origAsk) {
            try { return await origAsk.call(this, raw, source); } catch (e) {}
          }
          return { handled: false, reply: '' };
        }
        var out = handleAssistResponse(resp, {});
        return out || { handled: false, reply: '' };
      }
      /* 调用失败：尝试原有语义链路（界面指令/原有对话），避免破坏既有能力 */
      if (origAsk) {
        try {
          var o = await origAsk.call(this, raw, source);
          if (o && (o.handled || o.reply)) return o;
        } catch (e2) {}
      }
      return { handled: true, reply: '助手处理失败：' + ((r && r.error) || '后端未返回结果') };
    };
  }

  /* ---------------- 会话管理 ---------------- */
  function newSession() {
    return actionCall('assist.session.new', { role: getRole(), case_id: getCurrentCase() }).then(function (resp) {
      if (resp && resp.ok) {
        if (resp.context) {
          state.sessionId = resp.context.session_id || '';
          try { if (state.sessionId) localStorage.setItem(SESSION_KEY, state.sessionId); } catch (e) {}
          applyContext(resp.context);
        }
        state.lastSummary = '';
        renderCtxBar();
        renderSuggestions([]);
        toastSafe('已开始新会话');
      }
    }).catch(function (e) { toastSafe('新会话失败：' + (e && e.message ? e.message : e)); });
  }
  function loadContext() {
    if (!isLogged()) return;
    actionCall('assist.context.get', { session_id: getSession(), role: getRole() }).then(function (resp) {
      if (!resp || !resp.ok) return;
      if (resp.session && resp.session.id) setSession(resp.session.id);
      if (resp.context) applyContext(resp.context);
      if (resp.last_plan && resp.last_plan.reply) {
        state.lastSummary = clip(String(resp.last_plan.reply).replace(/\s+/g, ' '), 70);
      }
      initialized = true;
      renderCtxBar();
      refreshSuggestions(true);
    }).catch(function () {});
  }

  /* ---------------- 上下文轮询与事件 ---------------- */
  function ctxSignature() {
    var d = root.__xzDetail;
    return [activePageLabel(), getCurrentCase(), (d && d.key) || '', (d && d.id) || ''].join('|');
  }
  function scheduleCtxReport() {
    if (ctxReportTimer) return;
    ctxReportTimer = setTimeout(function () {
      ctxReportTimer = null;
      if (!isLogged()) return;
      reportContext();
      refreshSuggestions(false);
    }, 450);
  }
  function initEvents() {
    document.addEventListener('keydown', function (ev) {
      if (ev.altKey && !ev.ctrlKey && !ev.metaKey && (ev.key === 'k' || ev.key === 'K')) {
        var inp = document.getElementById('chatInput');
        if (inp) {
          ev.preventDefault();
          try { inp.focus(); if (inp.select) inp.select(); } catch (e) {}
          announce('已聚焦助手输入框');
        }
      } else if (ev.key === 'Escape') {
        var p = document.getElementById('xzAssistHistory');
        if (p && !p.hidden) p.hidden = true;
        var edits = document.querySelectorAll('.xz-card .xz-edit');
        for (var i = 0; i < edits.length; i++) edits[i].hidden = true;
      }
    });
    document.querySelectorAll('.rail-btn[data-mod]').forEach(function (b) {
      b.addEventListener('click', function () {
        setTimeout(function () { scheduleCtxReport(); }, 120);
      });
    });
    document.addEventListener('click', function (ev) {
      try {
        var t = ev.target;
        if (t && t.closest && (t.closest('tbody tr') || t.closest('.detail-close') || t.closest('#detailLayer .close'))) {
          setTimeout(function () { scheduleCtxReport(); }, 250);
        }
      } catch (e) {}
    }, true);
    ctxPollTimer = setInterval(function () {
      if (!isLogged()) return;
      var sig = ctxSignature();
      if (sig !== lastCtxSig) {
        lastCtxSig = sig;
        state.page = activePageLabel();
        if (!ctxReportTimer) renderCtxBar();
        scheduleCtxReport();
      }
      if (!initialized) loadContext();
    }, 2500);
  }

  /* ---------------- 初始化 ---------------- */
  function boot() {
    injectUi();
    installAskWrapper();
    initEvents();
    renderCtxBar();
    /* 登录后恢复上下文与主动建议 */
    var tries = 0;
    var t = setInterval(function () {
      tries++;
      if (isLogged()) {
        if (!initialized) loadContext();
        clearInterval(t);
      } else if (tries > 120) {
        clearInterval(t);
      }
    }, 1000);
  }
  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', boot);
  else boot();

  root.XZAssist = {
    ask: function (text, source) { return root.xzSemanticAsk(text, source || 'text'); },
    refreshContext: reportContext,
    refreshPortraits: function () { return renderPortraitStrip(true); },
    refreshSuggestions: function () { return refreshSuggestions(true); },
    newSession: newSession,
    openPage: function (u) { return executeUiActions([{ type: 'open_page', page: u.page, case_id: u.case_id, case_title: u.case_title, highlight_id: u.highlight_id, highlight_label: u.highlight_label }]); },
    voiceStart: toggleVoiceCmd,
    voiceStop: function () { stopRecording(true); },
    stopAudio: stopAudio,
    history: toggleHistory,
    reusePlan: reusePlan,
    askText: askText,
    state: state,
    submitVoicePayload: submitVoicePayload
  };
})();
