/* 犀照 · 全能自主中枢前端模块（双端共享：桌面 WebView2 / 鸿蒙 ArkWeb）
 * 能力：统一入口条（今日简报/我该做什么/全案问答/一键联动/历史/急停状态）+ 可编辑计划卡
 *      + 并行专家状态 + 结果卡（发现/矛盾/引用/置信度/可点溯源/确认/取消/重试/撤销/转待办/导出）
 *      + 主动建议/推送去重建议条 + 历史/恢复 + 语音统一入口 + 案件详情「全能中枢」面板。
 * 后端：omni.turn / omni.confirm / omni.cancel / omni.retry / omni.undo / omni.plan.update /
 *      omni.run.get / omni.runs / omni.context.get / omni.brief.today / omni.pushes.list /
 *      omni.settings / omni.pause / omni.resume / omni.estop / omni.voice.turn 等（xz_omni.c）。
 * 所有文本均通过 textContent 渲染；真实数据与不可用状态如实展示；不改动核心 workspace/command_bus。 */
(function () {
  'use strict';
  if (window.__xzOmniLoaded) return;
  window.__xzOmniLoaded = true;

  var root = window;
  var SESSION_KEY = 'xzOmniSessionV1';
  var DISMISS_KEY = 'xzOmniPushDismissV1';
  var PENDING_KEY = 'xzOmniPendingV1';
  var state = {
    caseId: '', caseTitle: '', sessionId: '', lastRunId: '', lastPendingRunId: '',
    pushes: [], dismissed: {}, busy: false, histOpen: false, status: null
  };
  var statusTimer = null, pushTimer = null;
  var uiInstalled = false, askInstalled = false;

  function el(tag, cls, text) {
    var d = document.createElement(tag);
    if (cls) d.className = cls;
    if (text !== undefined && text !== null) d.textContent = String(text);
    return d;
  }
  function clear(n) { if (!n) return; while (n.firstChild) n.removeChild(n.firstChild); }
  function clip(s, n) { s = String(s == null ? '' : s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function shortId(s) { s = String(s || ''); return s.length > 14 ? s.slice(0, 12) + '…' : s; }
  function fmtTime(s) { return s ? String(s).replace('T', ' ').slice(0, 19) : ''; }
  function sleep(ms) { return new Promise(function (r) { setTimeout(r, ms); }); }
  function toastSafe(msg) {
    try { if (typeof toast === 'function') { toast(msg); return; } } catch (e) {}
    try { if (root.toast) { root.toast(msg); return; } } catch (e2) {}
    var old = document.getElementById('xzOmniToast');
    if (old) old.remove();
    var t = el('div', 'omni-toast', msg);
    t.id = 'xzOmniToast';
    document.body.appendChild(t);
    setTimeout(function () { try { t.remove(); } catch (e) {} }, 3200);
  }
  function getBridge() {
    try { if (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function') return bridge; } catch (e) {}
    try { if (root.bridge && typeof root.bridge.call === 'function') return root.bridge; } catch (e2) {}
    return null;
  }
  function actionCall(name, args) {
    var b = getBridge();
    if (!b) return Promise.reject(new Error('未连接本机后端'));
    return Promise.resolve(b.call('action', name, JSON.stringify(args || {}))).then(function (raw) {
      if (raw && typeof raw === 'object') return raw;
      if (typeof raw !== 'string') throw new Error('后端未返回结果');
      var t = raw.replace(/^\s+|\s+$/g, '');
      if (!t || t.indexOf('ERR') === 0) throw new Error(t || '后端未返回结果');
      try { return JSON.parse(t); } catch (e) { throw new Error('后端返回不是有效 JSON'); }
    });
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
    var s = '';
    try { s = localStorage.getItem(SESSION_KEY) || ''; } catch (e) {}
    if (!s) s = 'omni-' + Date.now().toString(36) + '-' + Math.random().toString(36).slice(2, 8);
    state.sessionId = s;
    try { localStorage.setItem(SESSION_KEY, s); } catch (e2) {}
    return s;
  }
  function setSession(s) {
    if (!s) return;
    state.sessionId = String(s);
    try { localStorage.setItem(SESSION_KEY, state.sessionId); } catch (e) {}
  }
  function currentCase() {
    var d = root.__xzDetail;
    if (d) {
      if (d.case_id) return String(d.case_id);
      if (d.key === 'cases' && d.id) return String(d.id);
    }
    try { if (root.XZAssist && root.XZAssist.state && root.XZAssist.state.caseId) return String(root.XZAssist.state.caseId); } catch (e) {}
    return state.caseId || '';
  }
  function currentCaseTitle() {
    try { if (root.XZAssist && root.XZAssist.state && root.XZAssist.state.caseTitle) return String(root.XZAssist.state.caseTitle); } catch (e) {}
    return state.caseTitle || '';
  }
  function activePageLabel() {
    var b = document.querySelector('.rail-btn.active');
    return (b && b.dataset && b.dataset.mod) ? b.dataset.mod : '助手';
  }
  function buildUiCtx(source) {
    var ctx = {
      page: activePageLabel(), source: source || 'text', case_id: currentCase(),
      case_title: currentCaseTitle(), object_label: ''
    };
    var d = root.__xzDetail;
    if (d) {
      ctx.module = String(d.key || '');
      ctx.object_type = String(d.key || '');
      ctx.object_id = String(d.id || '');
    }
    return ctx;
  }
  function loadDismissed() {
    try { var o = JSON.parse(localStorage.getItem(DISMISS_KEY) || '{}'); if (o && typeof o === 'object') state.dismissed = o; } catch (e) {}
  }
  function saveDismissed() {
    try { localStorage.setItem(DISMISS_KEY, JSON.stringify(state.dismissed)); } catch (e) {}
  }

  /* ---------------- 样式 ---------------- */
  function injectStyle() {
    if (document.getElementById('xzOmniStyle')) return;
    var css = [
      '.omni-bar{display:flex;align-items:center;gap:6px;flex-wrap:wrap;padding:6px 10px;margin:0 0 6px;border-radius:10px;background:linear-gradient(90deg,rgba(124,92,255,.12),rgba(56,225,255,.06));border:1px solid rgba(124,92,255,.28);font-size:11.5px;color:#d7ecff;line-height:1.35}',
      '.omni-bar .omni-brand{display:inline-flex;align-items:center;gap:5px;font-weight:700;color:#c9c2ff;white-space:nowrap}',
      '.omni-bar .omni-dot{width:7px;height:7px;border-radius:50%;background:#4ade80;box-shadow:0 0 6px rgba(74,222,128,.7);display:inline-block}',
      '.omni-bar .omni-dot.paused{background:#ffc466;box-shadow:0 0 6px rgba(255,196,102,.7)}.omni-bar .omni-dot.estop{background:#ff5da2;box-shadow:0 0 6px rgba(255,93,162,.8)}',
      '.omni-bar .omni-case{max-width:220px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;color:#8fe9ff;font-size:11px}',
      '.omni-bar .omni-sp{flex:1}',
      '.omni-bar .omni-chip{display:inline-flex;align-items:center;gap:4px;border:1px solid rgba(56,225,255,.28);background:rgba(56,225,255,.08);color:#cfefff;border-radius:7px;padding:3px 8px;font-size:11px;cursor:pointer;white-space:nowrap;font-family:inherit}',
      '.omni-bar .omni-chip:hover{background:rgba(56,225,255,.18)}',
      '.omni-bar .omni-chip.kb{border-color:rgba(124,92,255,.35);background:rgba(124,92,255,.12);color:#d9d2ff}',
      '.omni-bar .omni-chip.warn{border-color:rgba(255,196,102,.45);color:#ffe2a8;background:rgba(255,196,102,.12)}',
      '.omni-bar .omni-chip.danger{border-color:rgba(255,93,162,.45);color:#ffb3d2;background:rgba(255,93,162,.1)}',
      '.omni-bar .omni-chip[disabled]{opacity:.45;cursor:default}',
      '.omni-bar .omni-kbd{font-size:9px;opacity:.55;border:1px solid rgba(255,255,255,.18);border-radius:4px;padding:0 3px}',
      '.omni-sug{display:flex;align-items:center;gap:7px;flex-wrap:wrap;padding:5px 10px;margin:0 0 6px;border-radius:10px;background:rgba(255,196,102,.07);border:1px dashed rgba(255,196,102,.35);font-size:11.5px;color:#ffe6bd}',
      '.omni-sug[hidden]{display:none}',
      '.omni-sug .omni-sug-lab{font-weight:700;color:#ffc466;white-space:nowrap}',
      '.omni-sug .omni-sug-item{display:inline-flex;align-items:center;gap:5px;max-width:100%;background:rgba(255,196,102,.12);border:1px solid rgba(255,196,102,.3);border-radius:999px;padding:2px 4px 2px 10px;cursor:pointer}',
      '.omni-sug .omni-sug-item:hover{background:rgba(255,196,102,.22)}',
      '.omni-sug .omni-sug-t{max-width:360px;display:-webkit-box;-webkit-line-clamp:2;-webkit-box-orient:vertical;overflow:hidden;white-space:normal;line-height:1.35}',
      '.omni-sug .omni-sug-x{border:0;background:transparent;color:#ffc466;cursor:pointer;font-size:13px;padding:0 4px;line-height:1}',
      '.omni-card{margin:8px 0 10px;border-radius:12px;border:1px solid rgba(124,92,255,.32);background:rgba(10,20,36,.82);padding:9px 11px;font-size:12.5px;color:#d7ecff;box-shadow:0 4px 18px rgba(0,0,0,.18)}',
      '.omni-card[data-status="awaiting_confirm"]{border-color:rgba(255,196,102,.55)}.omni-card[data-status="failed"]{border-color:rgba(255,93,162,.55)}.omni-card[data-status="done"]{border-color:rgba(74,222,128,.35)}.omni-card[data-status="denied"]{border-color:rgba(255,120,120,.5)}',
      '.omni-card *, .omni-panel *{box-sizing:border-box}',
      '.omni-card .omni-head{display:flex;align-items:center;gap:7px;flex-wrap:wrap;margin-bottom:6px}',
      '.omni-card .omni-badge{font-size:10.5px;padding:1px 7px;border-radius:999px;border:1px solid rgba(255,255,255,.2);font-weight:700;white-space:nowrap}',
      '.omni-badge.done{color:#8ff0b0;border-color:rgba(74,222,128,.5);background:rgba(74,222,128,.1)}',
      '.omni-badge.confirm{color:#ffd27a;border-color:rgba(255,196,102,.55);background:rgba(255,196,102,.1)}',
      '.omni-badge.fail{color:#ff9cc4;border-color:rgba(255,93,162,.55);background:rgba(255,93,162,.1)}',
      '.omni-badge.deny{color:#ff9c9c;border-color:rgba(255,120,120,.55);background:rgba(255,120,120,.1)}',
      '.omni-badge.info{color:#bfeaff;border-color:rgba(56,225,255,.45);background:rgba(56,225,255,.1)}',
      '.omni-badge.risk{color:#ffd27a;border-color:rgba(255,196,102,.45);background:rgba(255,196,102,.08)}',
      '.omni-badge.danger{color:#ff9cc4;border-color:rgba(255,93,162,.55);background:rgba(255,93,162,.12)}',
      '.omni-card .omni-title{font-weight:700;color:#cfe9ff;flex:1 1 180px}',
      '.omni-card .omni-under{font-size:11px;opacity:.78;margin-bottom:4px;line-height:1.5}',
      '.omni-card .omni-reply{white-space:pre-wrap;word-break:break-word;line-height:1.65;font-size:12.5px;margin:4px 0 6px}',
      '.omni-card .omni-sec{border-top:1px dashed rgba(255,255,255,.1);padding-top:6px;margin-top:6px}',
      '.omni-card .omni-sec-t{font-size:11px;font-weight:700;color:#9feaff;margin-bottom:4px;display:flex;align-items:center;gap:6px}',
      '.omni-card .omni-steps{list-style:none;margin:2px 0 4px;padding:0;display:flex;flex-direction:column;gap:4px}',
      '.omni-card .omni-step{display:flex;flex-wrap:wrap;align-items:baseline;gap:6px;padding:4px 6px;border-radius:7px;background:rgba(255,255,255,.03)}',
      '.omni-step .omni-dot{width:7px;height:7px;border-radius:50%;flex:none;background:#5b738c;display:inline-block}',
      '.omni-step .omni-dot.done{background:#4ade80}.omni-step .omni-dot.failed{background:#ff5da2}.omni-step .omni-dot.awaiting_confirm{background:#ffc466}',
      '.omni-step .omni-dot.running{background:#38e1ff}.omni-step .omni-dot.unsupported,.omni-step .omni-dot.skipped{background:#8b5cf6}',
      '.omni-step .omni-role{font-size:9.5px;padding:0 5px;border-radius:5px;border:1px solid rgba(124,92,255,.35);color:#cfc6ff;white-space:nowrap}',
      '.omni-step .omni-stitle{font-weight:600;color:#e6f4ff}',
      '.omni-step .omni-tool{font-size:9.5px;opacity:.55;border:1px solid rgba(255,255,255,.14);border-radius:5px;padding:0 4px}',
      '.omni-step .omni-tag{font-size:9.5px;padding:0 5px;border-radius:5px;border:1px solid rgba(255,255,255,.16);opacity:.85}',
      '.omni-step .omni-tag.w{color:#ffd27a;border-color:rgba(255,196,102,.45)}.omni-step .omni-tag.d{color:#ff9cc4;border-color:rgba(255,93,162,.5)}.omni-step .omni-tag.ok{color:#8ff0b0;border-color:rgba(74,222,128,.4)}',
      '.omni-step .omni-stext{flex-basis:100%;padding-left:13px;opacity:.88;font-size:11.5px;white-space:pre-wrap;word-break:break-word}',
      '.omni-step.failed .omni-stext,.omni-step.unsupported .omni-stext{color:#ff9cc4}.omni-step.awaiting_confirm .omni-stext{color:#ffd27a}',
      '.omni-step .omni-editbtn{font-size:10px;border:1px solid rgba(56,225,255,.3);background:transparent;color:#8fe9ff;border-radius:5px;padding:0 5px;cursor:pointer}',
      '.omni-step .omni-editor{flex-basis:100%;display:flex;flex-direction:column;gap:4px;margin:3px 0 0 13px;padding:6px;border-radius:7px;background:rgba(0,0,0,.25)}',
      '.omni-step .omni-editor input,.omni-step .omni-editor textarea{width:100%;border-radius:6px;border:1px solid rgba(56,225,255,.25);background:rgba(4,12,22,.85);color:#d7ecff;font-size:11.5px;padding:4px 6px;font-family:Consolas,Menlo,monospace}',
      '.omni-step .omni-editor textarea{min-height:54px;resize:vertical}',
      '.omni-card .omni-items{display:flex;flex-direction:column;gap:5px}',
      '.omni-item{border:1px solid rgba(255,255,255,.08);border-left:3px solid #38bdf8;border-radius:8px;padding:5px 7px;background:rgba(255,255,255,.025)}',
      '.omni-item.high,.omni-item.critical{border-left-color:#ff5da2}.omni-item.medium{border-left-color:#ffc466}.omni-item.low{border-left-color:#94a3b8}',
      '.omni-item .omni-it-t{font-weight:700;font-size:12px;color:#e6f4ff}',
      '.omni-item .omni-it-d{font-size:11px;opacity:.86;white-space:pre-wrap;word-break:break-word;margin-top:2px}',
      '.omni-item .omni-it-s{font-size:11px;color:#bfeaff;margin-top:2px}',
      '.omni-card .omni-refs{display:flex;flex-wrap:wrap;gap:4px;margin-top:3px}',
      '.omni-ref{display:inline-flex;align-items:center;gap:3px;border:1px solid rgba(56,225,255,.25);background:rgba(56,225,255,.06);color:#9feaff;border-radius:999px;padding:0 7px;font-size:10px;cursor:pointer;max-width:100%;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;font-family:Consolas,Menlo,monospace}',
      '.omni-ref:hover{background:rgba(56,225,255,.16)}',
      '.omni-card .omni-pre{white-space:pre-wrap;word-break:break-word;background:rgba(0,0,0,.25);border-radius:7px;padding:6px 8px;margin:4px 0;font-size:11.5px;max-height:260px;overflow:auto;line-height:1.65}',
      '.omni-card .omni-experts{display:grid;grid-template-columns:repeat(auto-fill,minmax(170px,1fr));gap:5px}',
      '.omni-expert{border:1px solid rgba(124,92,255,.22);border-radius:8px;padding:5px 7px;background:rgba(124,92,255,.05);font-size:10.5px;line-height:1.5}',
      '.omni-expert b{color:#d9d2ff}.omni-expert .st{float:right;opacity:.8}',
      '.omni-expert .tx{opacity:.8;word-break:break-word;margin-top:2px;max-height:52px;overflow:hidden}',
      '.omni-card .omni-conf-line{font-size:10.5px;opacity:.75;margin-top:3px}',
      '.omni-card .omni-actions{display:flex;gap:6px;flex-wrap:wrap;margin-top:8px}',
      '.omni-btn{border:1px solid rgba(56,225,255,.35);background:rgba(56,225,255,.08);color:#cfefff;border-radius:8px;padding:4px 11px;font-size:12px;cursor:pointer;min-height:28px}',
      '.omni-btn:hover{background:rgba(56,225,255,.16)}',
      '.omni-btn.primary{border-color:rgba(255,196,102,.6);background:rgba(255,196,102,.18);color:#ffe2a8;font-weight:700}',
      '.omni-btn.danger{border-color:rgba(255,93,162,.5);color:#ffb3d2}',
      '.omni-btn[disabled]{opacity:.45;cursor:default}',
      '.omni-card .omni-note{font-size:11px;color:#8ff0b0;margin-top:5px}',
      '.omni-hist-panel{position:fixed;right:16px;bottom:84px;z-index:9998;width:min(460px,94vw);max-height:64vh;overflow:auto;border-radius:12px;background:rgba(8,18,30,.97);border:1px solid rgba(124,92,255,.4);box-shadow:0 10px 34px rgba(0,0,0,.5);padding:10px 12px;font-size:12px;color:#d7ecff}',
      '.omni-hist-panel[hidden]{display:none}',
      '.omni-hist-panel .omni-hh{display:flex;align-items:center;gap:8px;margin-bottom:6px;font-weight:700;color:#c9c2ff}',
      '.omni-hist-panel .omni-hh button{margin-left:auto;background:transparent;border:1px solid rgba(124,92,255,.35);color:#cfefff;border-radius:6px;padding:1px 8px;cursor:pointer}',
      '.omni-hist-item{border:1px solid rgba(255,255,255,.08);border-radius:9px;padding:6px 8px;margin-bottom:6px;background:rgba(255,255,255,.03);cursor:pointer}',
      '.omni-hist-item:hover{border-color:rgba(124,92,255,.45)}',
      '.omni-hist-meta{font-size:10.5px;opacity:.7;display:flex;gap:6px;flex-wrap:wrap}',
      '.omni-hist-raw{font-weight:600;word-break:break-word;margin-top:2px}',
      '.omni-hist-reply{opacity:.82;font-size:11.5px;margin-top:2px;white-space:pre-wrap;max-height:52px;overflow:hidden}',
      '.omni-panel{border:1px solid rgba(124,92,255,.25);border-radius:12px;background:rgba(255,255,255,.55);padding:10px 12px;display:flex;flex-direction:column;gap:8px;font-size:12px;color:#1b2436}',
      '.omni-panel .op-head{display:flex;align-items:center;gap:7px;flex-wrap:wrap}',
      '.omni-panel .op-title{font-size:13.5px;font-weight:700;color:#1b2436}',
      '.omni-panel .op-chips{display:flex;gap:5px;flex-wrap:wrap;margin-left:auto}',
      '.omni-panel .op-chip{font-size:10px;padding:1px 7px;border-radius:999px;border:1px solid rgba(23,38,74,.14);background:rgba(124,92,255,.07);color:#44506a;white-space:nowrap}',
      '.omni-panel .op-chip.ok{color:#1e7d4f;border-color:rgba(74,222,128,.4);background:rgba(74,222,128,.12)}',
      '.omni-panel .op-chip.warn{color:#8a6415;border-color:rgba(255,196,102,.45);background:rgba(255,196,102,.16)}',
      '.omni-panel .op-chip.err{color:#a32857;border-color:rgba(255,93,162,.4);background:rgba(255,93,162,.1)}',
      '.omni-panel .op-actions{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.omni-panel .op-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.14);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.omni-panel .op-btn:hover{border-color:rgba(124,92,255,.55);color:#4a53c0}',
      '.omni-panel .op-btn.primary{background:linear-gradient(120deg,#7c5cff,#38bdf8);border-color:transparent;color:#fff;font-weight:700}',
      '.omni-panel .op-btn.danger{color:#a32857;border-color:rgba(255,93,162,.4)}',
      '.omni-panel .op-btn[disabled]{opacity:.5;cursor:not-allowed}',
      '.omni-panel .op-result{display:flex;flex-direction:column;gap:6px}',
      '.omni-panel .op-context{border:1px solid rgba(23,38,74,.09);border-radius:10px;background:#fff;padding:7px 9px;font-size:11px;color:#33405c;line-height:1.65;max-height:240px;overflow:auto}',
      '.omni-panel .op-context pre{white-space:pre-wrap;word-break:break-word;margin:3px 0;font-family:inherit}',
      '.omni-panel .op-experts{display:flex;gap:5px;flex-wrap:wrap}',
      '.omni-panel .op-exp{font-size:10px;border:1px solid rgba(23,38,74,.1);border-radius:7px;padding:2px 6px;background:#fff;color:#44506a}',
      '.omni-panel .op-runs{display:flex;flex-direction:column;gap:4px}',
      '.omni-panel .op-run{font-size:10.5px;border:1px dashed rgba(23,38,74,.12);border-radius:7px;padding:4px 7px;cursor:pointer;display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.omni-panel .op-run:hover{border-color:rgba(124,92,255,.45);background:rgba(124,92,255,.04)}',
      '.omni-toast{position:fixed;left:50%;bottom:42px;transform:translateX(-50%);z-index:99999;background:rgba(8,18,30,.94);border:1px solid rgba(124,92,255,.4);color:#d7ecff;border-radius:9px;padding:7px 14px;font-size:12.5px;max-width:82vw;text-align:center}',
      '@media (max-width:760px){.omni-bar{font-size:10.5px;padding:5px 7px;gap:4px}.omni-bar .omni-chip{padding:3px 6px;font-size:10.5px}.omni-bar .omni-case{max-width:130px}.omni-card{padding:7px 8px;font-size:12px}.omni-hist-panel{right:6px;left:6px;width:auto;bottom:70px}.omni-btn{min-height:38px}.omni-sug .omni-sug-t{max-width:180px}}',
      '@media (prefers-reduced-motion: reduce){.omni-card,.omni-btn,.omni-sug .omni-sug-item{transition:none!important;scroll-behavior:auto!important}}'
    ].join('\n');
    var st = document.createElement('style');
    st.id = 'xzOmniStyle';
    st.textContent = css;
    document.head.appendChild(st);
  }

  /* ---------------- UI 注入 ---------------- */
  function injectUi() {
    injectStyle();
    var chat = document.querySelector('.chat');
    if (!chat) return;
    if (!document.getElementById('xzOmniBar')) {
      var bar = el('div', 'omni-bar');
      bar.id = 'xzOmniBar';
      bar.setAttribute('data-testid', 'omni-bar');
      var brand = el('span', 'omni-brand');
      var dot = el('i', 'omni-dot'); dot.id = 'omniDot';
      brand.appendChild(dot);
      brand.appendChild(document.createTextNode('全能中枢'));
      bar.appendChild(brand);
      var caseEl = el('span', 'omni-case', '案件：—');
      caseEl.id = 'omniCase';
      bar.appendChild(caseEl);
      bar.appendChild(el('span', 'omni-sp'));
      function chip(id, label, title, cls) {
        var b = el('button', 'omni-chip' + (cls ? ' ' + cls : ''), label);
        b.type = 'button'; b.id = id; b.title = title || label;
        bar.appendChild(b);
        return b;
      }
      var bBrief = chip('omniBtnBrief', '今日简报', '今日案件简报（Alt+J）');
      var bWhat = chip('omniBtnWhat', '我该做什么', '梳理我该做什么：超期期限/缺口/待办/空缺（Alt+W）');
      var bQa = chip('omniBtnQa', '全案问答', '全案问答：聚焦输入框后输入问题（Alt+Q）', 'kb');
      var bChain = chip('omniBtnChain', '一键联动', '一键联动：监控分析→口供时间线矛盾比对→今日简报（Alt+L）');
      var bHist = chip('omniBtnHist', '历史', '查看中枢历史计划/运行，可恢复（Alt+H）');
      var bEstop = chip('omniBtnEstop', '急停', '立即急停后台自主调度（仅管理员）；恢复请说“恢复自主中枢”', 'danger');
      bBrief.onclick = function () { omniShortcut('生成今日案件简报'); };
      bWhat.onclick = function () { omniShortcut('我该做什么'); };
      bQa.onclick = function () { focusQaInput(); };
      bChain.onclick = function () { omniShortcut('分析最近上传监控，和口供时间线比对，再生成今日简报'); };
      bHist.onclick = function () { toggleHistory(); };
      bEstop.onclick = function () {
        if (!isLogged()) { toastSafe('请先登录'); return; }
        if (typeof confirm === 'function' && !confirm('确认立即急停后台自主调度与专家协同？')) return;
        actionCall('omni.estop', { role: getRole() }).then(function (r) {
          if (r && r.ok) { toastSafe(r.message || '已急停'); refreshStatus(true); }
          else toastSafe('急停失败：' + ((r && r.message) || '权限不足'));
        }).catch(function (e) { toastSafe('急停失败：' + (e && e.message ? e.message : e)); });
      };
      var ctxBar = document.getElementById('xzAssistCtx');
      if (ctxBar && ctxBar.parentNode) ctxBar.parentNode.insertBefore(bar, ctxBar.nextSibling);
      else if (chat.firstChild) chat.insertBefore(bar, chat.firstChild);
      else chat.appendChild(bar);
    }
    if (!document.getElementById('xzOmniSug')) {
      var sug = el('div', 'omni-sug');
      sug.id = 'xzOmniSug';
      sug.hidden = true;
      sug.setAttribute('role', 'status');
      var bar2 = document.getElementById('xzOmniBar');
      if (bar2 && bar2.parentNode) bar2.parentNode.insertBefore(sug, bar2.nextSibling);
      else chat.insertBefore(sug, chat.firstChild);
    }
    if (!document.getElementById('xzOmniHistoryPanel')) {
      var hp = el('div', 'omni-hist-panel');
      hp.id = 'xzOmniHistoryPanel';
      hp.hidden = true;
      document.body.appendChild(hp);
    }
  }
  function updateCaseBar() {
    var c = document.getElementById('omniCase');
    if (!c) return;
    var cid = currentCase(), ct = currentCaseTitle();
    c.textContent = '案件：' + (ct || cid || '未指定');
    c.title = cid || '';
  }
  function refreshStatus(force) {
    if (!isLogged()) return Promise.resolve(null);
    return actionCall('omni.status', {}).then(function (st) {
      if (!st || !st.ok) return null;
      state.status = st;
      var dot = document.getElementById('omniDot');
      if (dot) {
        dot.className = 'omni-dot' + (st.estop ? ' estop' : (st.paused ? ' paused' : ''));
        dot.title = st.estop ? '急停中' : (st.paused ? '已暂停' : '运行中');
      }
      var bEstop = document.getElementById('omniBtnEstop');
      if (bEstop) bEstop.disabled = (getRole() !== 'admin');
      updateCaseBar();
      return st;
    }).catch(function () { return null; });
  }

  function focusQaInput() {
    var inp = document.getElementById('chatInput');
    try {
      var dl = document.getElementById('detailLayer');
      if (dl && dl.classList && dl.classList.contains('show') && root.XZCaseDetailV2 && typeof root.XZCaseDetailV2.closeDetail === 'function') {
        root.XZCaseDetailV2.closeDetail();
      }
    } catch (e0) {}
    var rail = document.querySelector('.rail-btn[data-mod="助手"]');
    if (rail && rail.classList && !rail.classList.contains('active')) { try { rail.click(); } catch (e) {} }
    setTimeout(function () { if (inp) { try { inp.focus(); } catch (e1) {} } }, 160);
    updateCaseBar();
    if (inp) {
      inp.placeholder = '全案问答：输入问题，例如“这个案有哪些证据？有没有矛盾？”';
      try { inp.focus(); } catch (e2) {}
      toastSafe('全案问答：请在输入框输入问题（会对案件/证据/记忆/蜂群/监控综合回答并给出引用）');
    }
  }
  function omniShortcut(text) {
    if (!isLogged()) { toastSafe('请先登录'); return; }
    var rail = document.querySelector('.rail-btn[data-mod="助手"]');
    if (rail && rail.classList && !rail.classList.contains('active')) {
      try { rail.click(); } catch (e) {}
    }
    updateCaseBar();
    setTimeout(function () {
      try {
        if (typeof root.sendChat === 'function') {
          root.sendChat(text);
        } else {
          var inp = document.getElementById('chatInput');
          if (inp) { inp.value = text; var btn = document.getElementById('btnSend'); if (btn) btn.click(); }
        }
      } catch (e) { toastSafe('发送失败：' + (e && e.message ? e.message : e)); }
    }, 60);
  }

  /* ---------------- 对话入口包装 ---------------- */
  function omniTurnCall(text, source, extra) {
    var payload = {
      text: text, source: source || 'text', case_id: currentCase(), session_id: getSession(),
      role: getRole(), page: activePageLabel(), ui_context: JSON.stringify(buildUiCtx(source || 'text'))
    };
    if (extra) Object.keys(extra).forEach(function (k) { if (extra[k] !== undefined && extra[k] !== null && extra[k] !== '') payload[k] = extra[k]; });
    return actionCall('omni.turn', payload).catch(function (e) {
      return { __err: (e && e.message) ? e.message : String(e) };
    });
  }
  function installAskWrapper() {
    var orig = root.xzSemanticAsk;
    root.__xzOmniOrigAsk = orig;
    root.xzSemanticAsk = async function (text, source) {
      var raw = String(text == null ? '' : text).trim();
      if (!raw) return { handled: false, reply: '' };
      var src = (source === 'voice' || source === 'gesture') ? source : 'text';
      var resp = await omniTurnCall(raw, src, {});
      if (resp && resp.defer) {
        if (typeof orig === 'function') { try { return await orig.call(this, raw, source); } catch (e) {} }
        return { handled: false, reply: '' };
      }
      if (!resp || resp.__err) {
        if (typeof orig === 'function') { try { return await orig.call(this, raw, source); } catch (e2) {} }
        return { handled: true, reply: '全能中枢处理失败：' + ((resp && resp.__err) || '后端未返回结果') };
      }
      if (resp.ok === false && resp.message && !resp.steps) {
        /* 例如无案件等前置失败：回退既有助手，保持兼容 */
        if (typeof orig === 'function') {
          try { var o = await orig.call(this, raw, source); if (o && (o.handled || o.reply)) return o; } catch (e3) {}
        }
      }
      handleOmniResponse(resp, { noUserBubble: true, source: src });
      return {
        handled: true, executed: resp.status === 'done', needConfirm: resp.status === 'awaiting_confirm',
        reply: resp.reply || resp.message || '', via: 'omni', resp: resp
      };
    };
  }
  function installVoiceHook() {
    if (root.XZOmni && typeof root.XZOmni.voiceTurn === 'function') return;
  }

  /* ---------------- 响应渲染 ---------------- */
  function statusMeta(st) {
    switch (st) {
      case 'done': return { cls: 'done', label: '已完成' };
      case 'awaiting_confirm': return { cls: 'confirm', label: '待确认' };
      case 'failed': return { cls: 'fail', label: '失败' };
      case 'denied': return { cls: 'deny', label: '已拒绝' };
      case 'cancelled': return { cls: 'info', label: '已取消' };
      case 'planned': return { cls: 'info', label: '已生成计划' };
      default: return { cls: 'info', label: st || '—' };
    }
  }
  var INTENT_LABEL = {
    brief: '今日简报', ask: '全案问答', todo: '待办', chain: '跨模块链式任务', swarm: '蜂群研判',
    health: '健康度体检', link: '跨案串并', sandbox: '假设推演', memory: '记忆检索',
    contradiction: '矛盾比对', report: '报告导出', host_photo3d: '宿主/照片重建', what_todo: '我该做什么', surveil: '监控分析', modify: '修改计划',
    control: '控制指令', undo: '撤销', auto_brief: '自动简报', 'swarm.cooperate': '蜂群协同'
  };
  var STEP_STATUS_LABEL = { pending: '等待', running: '执行中', done: '完成', failed: '失败', unsupported: '不支持/不可用', skipped: '跳过', awaiting_confirm: '待确认', cancelled: '已取消', denied: '已拒绝' };
  function confBadge(conf) {
    if (!conf || !conf.level) return null;
    var lv = conf.level, b = el('span', 'omni-badge ' + (lv === 'high' ? 'done' : (lv === 'medium' ? 'confirm' : 'fail')), '置信 ' + lv);
    b.title = (conf.reason || '') + (conf.score != null ? ('（分数 ' + Number(conf.score).toFixed(2) + '）') : '');
    return b;
  }
  function refChips(refs, resp) {
    var box = el('div', 'omni-refs');
    (Array.isArray(refs) ? refs : []).forEach(function (r) {
      var ref = typeof r === 'string' ? r : (r && r.ref ? r.ref : '');
      if (!ref) return;
      var b = el('span', 'omni-ref', ref);
      b.title = (r && r.label ? r.label + ' · ' : '') + (r && r.detail ? r.detail : '') + '（点击溯源）';
      b.onclick = function (ev) { ev.stopPropagation(); traceRef(ref, resp); };
      box.appendChild(b);
    });
    return box;
  }
  function buildSteps(steps, resp, card) {
    var ol = el('ul', 'omni-steps');
    (Array.isArray(steps) ? steps : []).forEach(function (s) {
      var st = String(s.status || 'pending');
      var li = el('li', 'omni-step' + (st === 'failed' || st === 'unsupported' || st === 'awaiting_confirm' ? ' ' + st : ''));
      li.appendChild(el('i', 'omni-dot ' + st));
      li.appendChild(el('span', 'omni-role', s.role || '专家'));
      li.appendChild(el('span', 'omni-stitle', s.title || s.action || '步骤'));
      if (s.expert) li.appendChild(el('span', 'omni-tool', s.expert));
      if (s.action) li.appendChild(el('span', 'omni-tool', shortId(s.action)));
      if (s.risk === 'write') li.appendChild(el('span', 'omni-tag w', '写'));
      else if (s.risk === 'danger') li.appendChild(el('span', 'omni-tag d', '危险'));
      if (s.verified) li.appendChild(el('span', 'omni-tag ok', '已校验'));
      if (s.retry_count > 0) li.appendChild(el('span', 'omni-tag', '重试 ' + s.retry_count));
      li.appendChild(el('span', 'omni-tool', STEP_STATUS_LABEL[st] || st));
      if ((st === 'pending' || st === 'awaiting_confirm') && s.action && s.action.indexOf('omni.internal.') === 0) {
        var eb = el('button', 'omni-editbtn', '编辑');
        eb.type = 'button';
        eb.onclick = function (ev) { ev.stopPropagation(); openStepEditor(li, s, resp, card); };
        li.appendChild(eb);
      }
      var txt = s.result_text || '';
      if (st === 'awaiting_confirm' && !txt) txt = '写操作等待确认后执行';
      if (txt && txt !== (s.title || '')) li.appendChild(el('div', 'omni-stext', txt));
      if (s.error && st !== 'failed' && s.error !== txt) li.appendChild(el('div', 'omni-stext', '错误：' + s.error));
      if (s.elapsed_ms > 0) {
        var em = el('span', 'omni-tool', (Number(s.elapsed_ms) / 1000).toFixed(2) + 's');
        li.appendChild(em);
      }
      ol.appendChild(li);
    });
    return ol;
  }
  function openStepEditor(li, step, resp, card) {
    var old = li.querySelector('.omni-editor');
    if (old) { old.remove(); return; }
    var ed = el('div', 'omni-editor');
    var ti = document.createElement('input');
    ti.type = 'text'; ti.value = step.title || ''; ti.placeholder = '步骤标题';
    var ta = document.createElement('textarea');
    try { ta.value = JSON.stringify(step.args || {}, null, 2); } catch (e) { ta.value = '{}'; }
    ta.placeholder = '参数 JSON（可编辑）';
    var row = el('div', 'omni-actions');
    var save = el('button', 'omni-btn primary', '保存修改'); save.type = 'button';
    var cancel = el('button', 'omni-btn', '取消'); cancel.type = 'button';
    cancel.onclick = function () { ed.remove(); };
    save.onclick = function () {
      var argsObj;
      try { argsObj = JSON.parse(ta.value || '{}'); }
      catch (e) { toastSafe('参数不是有效 JSON，未保存'); return; }
      if (!argsObj || typeof argsObj !== 'object') { toastSafe('参数必须为 JSON 对象'); return; }
      save.disabled = true;
      actionCall('omni.plan.update', { run_id: resp.run_id, step_id: step.id, title: ti.value, args: argsObj }).then(function (r2) {
        if (r2 && r2.ok !== false && r2.run_id) {
          handleOmniResponse(r2, { replace: true });
          toastSafe('计划已更新，请重新确认执行');
        } else {
          save.disabled = false;
          toastSafe('保存失败：' + ((r2 && r2.message) || '后端拒绝'));
        }
      }).catch(function (e) { save.disabled = false; toastSafe('保存失败：' + (e && e.message ? e.message : e)); });
    };
    row.appendChild(save); row.appendChild(cancel);
    ed.appendChild(ti); ed.appendChild(ta); ed.appendChild(row);
    li.appendChild(ed);
  }
  function buildItemsSection(items, resp) {
    if (!Array.isArray(items) || !items.length) return null;
    var sec = el('div', 'omni-sec');
    sec.appendChild(el('div', 'omni-sec-t', '关键发现 / 缺口 / 矛盾（' + items.length + '）'));
    var list = el('div', 'omni-items');
    var shown = 0, seen = {};
    items.forEach(function (it) {
      if (!it || shown >= 10) return;
      var title = String(it.title || '');
      if (!title || seen[title]) return;
      seen[title] = 1; shown++;
      var box = el('div', 'omni-item ' + (it.severity || 'medium'));
      var row = el('div', 'omni-row');
      if (it.severity) box.appendChild(el('span', 'omni-badge ' + (/critical|high/.test(it.severity) ? 'fail' : (/medium/.test(it.severity) ? 'confirm' : 'info')), it.severity));
      box.appendChild(el('div', 'omni-it-t', title));
      if (it.detail) box.appendChild(el('div', 'omni-it-d', it.detail));
      if (it.suggestion) box.appendChild(el('div', 'omni-it-s', '建议：' + it.suggestion));
      var refs = [];
      if (it.ref) refs.push(it.ref);
      if (Array.isArray(it.refs)) it.refs.forEach(function (r) { if (r && refs.indexOf(r) < 0) refs.push(r); });
      if (refs.length) box.appendChild(refChips(refs, resp));
      list.appendChild(box);
    });
    if (!shown) return null;
    sec.appendChild(list);
    return sec;
  }
  function buildExpertsSection(experts) {
    if (!Array.isArray(experts) || !experts.length) return null;
    var sec = el('div', 'omni-sec');
    sec.appendChild(el('div', 'omni-sec-t', '并行专家状态（' + experts.length + '）'));
    var grid = el('div', 'omni-experts');
    experts.forEach(function (e) {
      var box = el('div', 'omni-expert');
      var st = String(e.status || '');
      var head = el('div', '');
      var b = el('b', '', (e.role || '专家') + ' · ' + (e.title || e.expert || ''));
      head.appendChild(b);
      head.appendChild(el('span', 'st', (STEP_STATUS_LABEL[st] || st || '') + (e.elapsed_ms > 0 ? (' ' + (Number(e.elapsed_ms) / 1000).toFixed(2) + 's') : '')));
      box.appendChild(head);
      var tx = e.text || e.result_text || '';
      if (tx) box.appendChild(el('div', 'tx', clip(tx, 120)));
      box.title = tx || '';
      grid.appendChild(box);
    });
    sec.appendChild(grid);
    return sec;
  }
  function buildCard(resp, opts) {
    opts = opts || {};
    var card = el('div', 'omni-card');
    card.setAttribute('data-omni-run', resp.run_id || '');
    card.setAttribute('data-status', resp.status || '');
    card.setAttribute('data-testid', 'omni-card');
    var sm = statusMeta(resp.status);
    var head = el('div', 'omni-head');
    head.appendChild(el('span', 'omni-badge ' + sm.cls, sm.label));
    head.appendChild(el('span', 'omni-title', (resp.plan && resp.plan.title) || INTENT_LABEL[resp.intent] || resp.intent || '全能中枢'));
    var cb = confBadge(resp.confidence);
    if (cb) head.appendChild(cb);
    if (resp.risk && resp.risk !== 'read' && resp.risk !== 'compute') head.appendChild(el('span', 'omni-badge ' + (resp.risk === 'danger' ? 'danger' : 'risk'), resp.risk === 'danger' ? '危险操作' : '写操作'));
    head.appendChild(el('span', 'omni-badge info', INTENT_LABEL[resp.intent] || resp.intent || '中枢'));
    card.appendChild(head);
    var under = [];
    if (resp.case_title) under.push('案件：' + resp.case_title);
    if (resp.run_id) under.push('运行 ' + shortId(resp.run_id));
    if (resp.elapsed_ms != null) under.push('耗时 ' + (Number(resp.elapsed_ms) / 1000).toFixed(2) + 's');
    if (resp.method) under.push(resp.method === 'local-rule' ? '本地规则' : (resp.method === 'local-experts' ? '本地专家协同' : resp.method));
    if (resp.ai_used === false && resp.degraded) under.push('无大模型·已如实降级');
    if (resp.utterance) under.push('“' + clip(resp.utterance, 48) + '”');
    if (under.length) card.appendChild(el('div', 'omni-under', under.join(' · ')));
    /* 回复 / 回答 */
    var answerText = resp.answer ? String(resp.answer) : '';
    var replyText = resp.reply ? String(resp.reply) : (resp.message ? String(resp.message) : '');
    if (answerText && resp.intent === 'ask') {
      card.appendChild(el('div', 'omni-reply', answerText));
    } else if (replyText) {
      card.appendChild(el('div', 'omni-reply', replyText));
    }
    /* 步骤 */
    if (Array.isArray(resp.steps) && resp.steps.length) {
      var secS = el('div', 'omni-sec');
      secS.appendChild(el('div', 'omni-sec-t', '执行计划（' + resp.steps.length + ' 步，可点原始动作查看/编辑待确认步骤）'));
      secS.appendChild(buildSteps(resp.steps, resp, card));
      card.appendChild(secS);
    }
    /* 专家 */
    var hostUnsupported = false;
    if (Array.isArray(resp.steps)) resp.steps.forEach(function (hs) { if (String(hs.action || '').indexOf('host.') === 0 && hs.status === 'unsupported') hostUnsupported = true; });
    var exSec = buildExpertsSection(resp.experts);
    if (exSec) card.appendChild(exSec);
    /* 草稿/简报 */
    if (resp.brief && resp.brief.content_md) {
      var secB = el('div', 'omni-sec');
      secB.appendChild(el('div', 'omni-sec-t', '今日案件简报 · ' + (resp.brief.title || '') + '（' + (resp.brief.chars || resp.brief.content_md.length) + ' 字）'));
      var preB = el('pre', 'omni-pre', resp.brief.content_md);
      secB.appendChild(preB);
      card.appendChild(secB);
    }
    if (answerText && resp.intent !== 'ask') {
      var secA = el('div', 'omni-sec');
      secA.appendChild(el('div', 'omni-sec-t', '回答'));
      secA.appendChild(el('pre', 'omni-pre', answerText));
      card.appendChild(secA);
    }
    /* 发现/矛盾 */
    var items = Array.isArray(resp.items) && resp.items.length ? resp.items : (Array.isArray(resp.contradictions) ? resp.contradictions : []);
    var itemSec = buildItemsSection(items, resp);
    if (itemSec) card.appendChild(itemSec);
    /* 待办 */
    if (Array.isArray(resp.todos) && resp.todos.length) {
      var secT = el('div', 'omni-sec');
      secT.appendChild(el('div', 'omni-sec-t', '已创建待办（' + resp.todos.length + '）'));
      var ul = el('ul', 'omni-steps');
      resp.todos.forEach(function (t) {
        var li = el('li', 'omni-step');
        li.appendChild(el('i', 'omni-dot done'));
        li.appendChild(el('span', 'omni-stitle', t.title || t.id || ''));
        if (t.id) li.appendChild(el('span', 'omni-tool', shortId(t.id)));
        ul.appendChild(li);
      });
      secT.appendChild(ul);
      card.appendChild(secT);
    }
    /* 报告 */
    if (resp.report && resp.report.path) {
      var secR = el('div', 'omni-sec');
      secR.appendChild(el('div', 'omni-sec-t', '报告导出'));
      secR.appendChild(el('div', 'omni-under', '文件：' + resp.report.path + ' · ' + (resp.report.chars || 0) + ' 字 · SHA-256 ' + clip(resp.report.sha256 || '', 16) + '…'));
      var rowR = el('div', 'omni-actions');
      var dl = el('button', 'omni-btn', '下载报告'); dl.type = 'button';
      dl.onclick = function () {
        try {
          var blob = new Blob([resp.report.content || ''], { type: 'text/markdown;charset=utf-8' });
          var a = document.createElement('a');
          a.href = URL.createObjectURL(blob); a.download = resp.report.filename || 'omni_report.md';
          document.body.appendChild(a); a.click();
          setTimeout(function () { try { URL.revokeObjectURL(a.href); a.remove(); } catch (e) {} }, 1200);
          toastSafe('已下载报告文件');
        } catch (e) { toastSafe('下载失败：' + (e && e.message ? e.message : e)); }
      };
      var cp = el('button', 'omni-btn', '复制报告内容'); cp.type = 'button';
      cp.onclick = function () {
        try { navigator.clipboard.writeText(resp.report.content || ''); toastSafe('已复制报告 Markdown'); } catch (e2) { toastSafe('复制失败'); }
      };
      rowR.appendChild(dl); rowR.appendChild(cp);
      secR.appendChild(rowR);
      card.appendChild(secR);
    }
    /* 照片3D */
    if (resp.photo3d && resp.photo3d.job_id) {
      var secP = el('div', 'omni-sec');
      secP.appendChild(el('div', 'omni-sec-t', '照片重建'));
      var p3 = '任务 ' + resp.photo3d.job_id + ' · 状态 ' + (resp.photo3d.status || '');
      if (resp.photo3d.world_id) p3 += ' · 实景世界 ' + resp.photo3d.world_id;
      if (resp.photo3d.model_id) p3 += ' · 模型 ' + resp.photo3d.model_id;
      secP.appendChild(el('div', 'omni-under', p3));
      card.appendChild(secP);
    }
    /* 引用 */
    if (Array.isArray(resp.citations) && resp.citations.length) {
      var secC = el('div', 'omni-sec');
      secC.appendChild(el('div', 'omni-sec-t', '来源引用（' + resp.citations.length + '，可点击溯源）'));
      secC.appendChild(refChips(resp.citations, resp));
      card.appendChild(secC);
    } else if (Array.isArray(resp.refs) && resp.refs.length) {
      var secC2 = el('div', 'omni-sec');
      secC2.appendChild(el('div', 'omni-sec-t', '引用'));
      secC2.appendChild(refChips(resp.refs, resp));
      card.appendChild(secC2);
    }
    /* 置信/降级说明 */
    if (resp.confidence && resp.confidence.reason) {
      card.appendChild(el('div', 'omni-conf-line', '置信依据：' + resp.confidence.reason + (resp.degrade_reason ? ('；降级原因：' + resp.degrade_reason) : '')));
    } else if (resp.degrade_reason) {
      card.appendChild(el('div', 'omni-conf-line', '降级原因：' + resp.degrade_reason));
    }
    /* 操作按钮 */
    var acts = el('div', 'omni-actions');
    if (hostUnsupported && root.XZHost && typeof root.XZHost.open === 'function') {
      mkb('打开主机操控面板（鸿蒙原生宿主桥）', '', function () { try { root.XZHost.open(); } catch (e) {} });
    }
    function mkb(label, cls, fn) {
      var b = el('button', 'omni-btn' + (cls ? ' ' + cls : ''), label);
      b.type = 'button';
      b.onclick = function () {
        if (b.disabled) return;
        b.disabled = true;
        Promise.resolve().then(fn).catch(function (e) { b.disabled = false; toastSafe('操作失败：' + (e && e.message ? e.message : e)); });
      };
      acts.appendChild(b);
      return b;
    }
    if (resp.status === 'awaiting_confirm') {
      mkb('确认执行', 'primary', function () {
        return actionCall('omni.confirm', { run_id: resp.run_id }).then(function (r) {
          if (r && r.__err) throw new Error(r.__err);
          if (r && r.ok === false && r.status !== 'failed') { toastSafe((r && r.message) || '确认失败'); return; }
          handleOmniResponse(r, { replace: true });
          toastSafe(r && r.status === 'done' ? '已执行完成' : (r && r.status === 'failed' ? '执行失败，可重试' : '已处理'));
        });
      });
      mkb('取消', 'danger', function () {
        return actionCall('omni.cancel', { run_id: resp.run_id }).then(function (r) {
          handleOmniResponse(r, { replace: true });
          toastSafe('已取消计划');
        });
      });
    } else if (resp.status === 'failed') {
      mkb('重试', 'primary', function () {
        return actionCall('omni.retry', { run_id: resp.run_id }).then(function (r) {
          handleOmniResponse(r, { replace: true });
          toastSafe(r && r.status === 'awaiting_confirm' ? '已重试，写操作待确认' : '已重试：' + (r && r.status === 'done' ? '完成' : '仍未成功'));
        });
      });
    } else if (resp.status === 'done') {
      var hasUndo = false;
      if (resp.undo && resp.undo.kind && resp.undo.kind !== 'multi') hasUndo = true;
      if (resp.undo && resp.undo.kind === 'multi' && Array.isArray(resp.undo.items) && resp.undo.items.length) hasUndo = true;
      if (!hasUndo && Array.isArray(resp.steps)) resp.steps.forEach(function (s) { if (s.undo && s.undo.kind) hasUndo = true; });
      if (hasUndo) {
        mkb('撤销本次写操作', '', function () {
          return actionCall('omni.undo', { run_id: resp.run_id }).then(function (r) {
            if (r && r.ok) {
              var n = document.createElement('div');
              n.className = 'omni-note';
              n.textContent = '已撤销：' + (r.message || '');
              card.appendChild(n);
              toastSafe(r.message || '已撤销');
            } else toastSafe((r && (r.message || r.reply)) || '没有可撤销的写操作');
          });
        });
      }
      if ((items && items.length) || (Array.isArray(resp.contradictions) && resp.contradictions.length)) {
        mkb('转待办', '', function () {
          return omniTurnCall('把刚才那个结果里的前三条转成待办', 'text', { prev_run_id: resp.run_id, case_id: resp.case_id }).then(function (r2) {
            if (r2 && r2.__err) throw new Error(r2.__err);
            handleOmniResponse(r2, { replace: false });
            if (r2 && r2.session_id) setSession(r2.session_id);
          });
        });
      }
      mkb('导出报告', '', function () {
        return omniTurnCall('导出报告', 'text', { prev_run_id: resp.run_id, case_id: resp.case_id }).then(function (r2) {
          if (r2 && r2.__err) throw new Error(r2.__err);
          handleOmniResponse(r2, { replace: false });
        });
      });
    }
    if (acts.childNodes.length) card.appendChild(acts);
    return card;
  }

  function appendCardTo(target, card) {
    if (!target) return;
    target.appendChild(card);
    try { target.scrollTop = target.scrollHeight; } catch (e) {}
    if (typeof root.announce === 'function') { try { root.announce('全能中枢已生成计划/结果'); } catch (e2) {} }
  }
  function handleOmniResponse(resp, opts) {
    opts = opts || {};
    if (!resp || resp.__err) { toastSafe('全能中枢：' + ((resp && resp.__err) || '无返回')); return false; }
    if (resp.defer) return false;
    if (resp.session_id) setSession(resp.session_id);
    if (resp.run_id) state.lastRunId = String(resp.run_id);
    if (resp.case_id) { state.caseId = String(resp.case_id); if (resp.case_title) state.caseTitle = String(resp.case_title); }
    if (resp.status === 'awaiting_confirm' && resp.run_id) {
      state.lastPendingRunId = String(resp.run_id);
      try { sessionStorage.setItem(PENDING_KEY, state.lastPendingRunId); } catch (e) {}
    } else if (resp.run_id && state.lastPendingRunId === resp.run_id && resp.status !== 'awaiting_confirm') {
      state.lastPendingRunId = '';
      try { sessionStorage.removeItem(PENDING_KEY); } catch (e2) {}
    }
    var target = opts.container || document.getElementById('chatScroll') || document.querySelector('.chat');
    var card = buildCard(resp, opts);
    var existing = null;
    if (resp.run_id && target) existing = target.querySelector('.omni-card[data-omni-run="' + String(resp.run_id).replace(/"/g, '') + '"]');
    if (existing && existing.parentNode) existing.parentNode.replaceChild(card, existing);
    else appendCardTo(target, card);
    if (card) { try { card.scrollIntoView({ block: 'nearest', behavior: 'smooth' }); } catch (e3) {} }
    handleUiActions(resp.ui, resp);
    updateCaseBar();
    refreshSuggestionStrip();
    refreshStatus(false);
    return true;
  }
  function handleUiActions(list, resp) {
    if (!Array.isArray(list) || !list.length) return;
    list.forEach(function (u) {
      if (!u || u.type !== 'open_page') return;
      var page = String(u.page || '');
      var cid = u.case_id || (resp && resp.case_id) || currentCase();
      if (page === 'world') {
        if (root.XZWorld && typeof root.XZWorld.open === 'function') {
          try { root.XZWorld.open(cid || ''); toastSafe('已打开照片重建结果（实景世界）'); } catch (e) { toastSafe('打开实景世界失败：' + (e && e.message ? e.message : e)); }
        } else toastSafe('实景世界模块未加载');
      } else if (page === 'host') {
        if (root.XZHost && typeof root.XZHost.open === 'function') { try { root.XZHost.open(); } catch (e2) {} }
        else toastSafe('宿主面板未加载');
      } else if (page === 'cases' || page === 'case') {
        openCaseDetail(cid);
      } else if (root.XZAssist && typeof root.XZAssist.openPage === 'function') {
        root.XZAssist.openPage(u);
      }
    });
  }
  function openCaseDetail(cid) {
    if (!cid) return;
    try {
      var rail = document.querySelector('.rail-btn[data-mod="案件"]');
      if (rail) {
        document.querySelectorAll('.rail-btn').forEach(function (x) { x.classList.remove('active'); });
        rail.classList.add('active');
      }
      var p = (typeof root.xloadModule === 'function') ? root.xloadModule('cases', '案件') : Promise.resolve();
      Promise.resolve(p).catch(function () {}).then(function () {
        setTimeout(function () { try { if (typeof root.xopenDetail === 'function') root.xopenDetail(cid); } catch (e) {} }, 260);
      });
    } catch (e2) {}
  }
  function openCaseIntel(cid) {
    openCaseDetail(cid);
    setTimeout(function () { try { if (root.XZCaseDetailV2 && root.XZCaseDetailV2.showTab) root.XZCaseDetailV2.showTab('intel'); } catch (e) {} }, 900);
  }
  function traceRef(ref, resp) {
    var refS = String(ref || '');
    var i = refS.indexOf(':');
    var kind = i > 0 ? refS.slice(0, i) : '';
    var id = i > 0 ? refS.slice(i + 1) : refS;
    var cid = (resp && resp.case_id) || currentCase();
    try {
      if (kind === 'case') { openCaseDetail(id); toastSafe('已定位案件 ' + shortId(id)); return; }
      if (kind === 'ev') { root.xloadModule && root.xloadModule('evidence', '证据').then(function () { setTimeout(function () { try { if (root.xopenDetail) root.xopenDetail(id); } catch (e) {} }, 260); }); toastSafe('已定位证据 ' + shortId(id)); return; }
      if (kind === 'doc') { root.xloadModule && root.xloadModule('documents', '文书').then(function () { setTimeout(function () { try { if (root.xopenDetail) root.xopenDetail(id); } catch (e) {} }, 260); }); toastSafe('已定位文书 ' + shortId(id)); return; }
      if (kind === 'dl') { root.xloadModule && root.xloadModule('deadlines', '期限').then(function () { setTimeout(function () { try { if (root.xopenDetail) root.xopenDetail(id); } catch (e) {} }, 260); }); toastSafe('已定位期限 ' + shortId(id)); return; }
      if (kind === 'person') { root.xloadModule && root.xloadModule('persons', '人员').then(function () { setTimeout(function () { try { if (root.xopenDetail) root.xopenDetail(id); } catch (e) {} }, 260); }); toastSafe('已定位人员 ' + shortId(id)); return; }
      if (kind === 'prop') { root.xloadModule && root.xloadModule('properties', '财物').then(function () { setTimeout(function () { try { if (root.xopenDetail) root.xopenDetail(id); } catch (e) {} }, 260); }); toastSafe('已定位财物 ' + shortId(id)); return; }
      if (kind === 'world') {
        if (root.XZWorld && root.XZWorld.open) { try { root.XZWorld.open(cid || ''); } catch (e2) {} }
        else openCaseDetail(cid);
        toastSafe('已打开实景世界 ' + shortId(id)); return;
      }
      if (kind === 'hostfile') { toastSafe('宿主文件：' + id); return; }
      if (kind === 'mem' || kind === 'issue' || kind === 'health' || kind === 'swarm' || kind === 'surveil' || kind === 'surveil_event' || kind === 'sevt' || kind === 'sandbox' || kind === 'link' || kind === 'brief' || kind === 'todo' || kind === 'report' || kind === 'photo3d' || kind === 'event' || kind === 'utt' || kind === 'sevt') {
        openCaseIntel(cid);
        toastSafe('已定位案件智能研判：' + refS);
        return;
      }
      toastSafe('引用：' + refS);
    } catch (e) { toastSafe('溯源失败：' + (e && e.message ? e.message : e)); }
  }

  /* ---------------- 历史 / 恢复 ---------------- */
  function toggleHistory() {
    var p = document.getElementById('xzOmniHistoryPanel');
    if (!p) return;
    if (!p.hidden) { p.hidden = true; state.histOpen = false; return; }
    p.hidden = false; state.histOpen = true;
    clear(p);
    var h = el('div', 'omni-hh');
    h.appendChild(el('span', '', '全能中枢 · 历史运行 / 恢复'));
    var x = el('button', '', '关闭'); x.type = 'button';
    x.onclick = function () { p.hidden = true; state.histOpen = false; };
    h.appendChild(x);
    p.appendChild(h);
    p.appendChild(el('div', 'omni-hist-meta', '加载中…'));
    actionCall('omni.runs', { case_id: currentCase(), limit: 30 }).then(function (r) {
      clear(p); p.appendChild(h);
      var runs = (r && Array.isArray(r.runs)) ? r.runs : [];
      if (!runs.length) { p.appendChild(el('div', 'omni-hist-meta', '暂无历史运行')); return; }
      runs.forEach(function (run) {
        var it = el('div', 'omni-hist-item');
        var meta = el('div', 'omni-hist-meta');
        meta.appendChild(el('span', 'omni-badge ' + statusMeta(run.status).cls, statusMeta(run.status).label));
        meta.appendChild(el('span', '', INTENT_LABEL[run.intent] || run.intent || run.kind || ''));
        meta.appendChild(el('span', '', fmtTime(run.at || run.created_at || '')));
        meta.appendChild(el('span', '', shortId(run.id)));
        it.appendChild(meta);
        it.appendChild(el('div', 'omni-hist-raw', run.utterance || '（自动/简报）'));
        if (run.reply) it.appendChild(el('div', 'omni-hist-reply', clip(run.reply, 140)));
        it.onclick = function () {
          p.hidden = true; state.histOpen = false;
          actionCall('omni.run.get', { run_id: run.id }).then(function (full) {
            if (full && full.ok !== undefined) {
              handleOmniResponse(full, { replace: false });
              toastSafe('已恢复历史运行 ' + shortId(run.id));
            } else toastSafe('读取历史失败');
          }).catch(function (e) { toastSafe('读取失败：' + (e && e.message ? e.message : e)); });
        };
        p.appendChild(it);
      });
    }).catch(function (e) {
      clear(p); p.appendChild(h);
      p.appendChild(el('div', 'omni-hist-meta', '历史加载失败：' + (e && e.message ? e.message : e)));
    });
  }

  /* ---------------- 建议条 / 推送 ---------------- */
  function loadPushes() {
    if (!isLogged()) return Promise.resolve([]);
    return actionCall('omni.pushes.list', { limit: 8 }).then(function (r) {
      state.pushes = (r && Array.isArray(r.pushes)) ? r.pushes : [];
      return state.pushes;
    }).catch(function () { return []; });
  }
  function refreshSuggestionStrip() {
    var box = document.getElementById('xzOmniSug');
    if (!box) return;
    var items = [];
    if (state.lastPendingRunId) {
      items.push({ kind: 'pending', title: '待确认计划', text: '有一个计划等待确认执行（点击查看/确认）', run_id: state.lastPendingRunId });
    }
    (state.pushes || []).forEach(function (p) {
      if (!p) return;
      var key = p.hash || p.id || '';
      if (key && state.dismissed[key]) return;
      if (p.status && p.status !== 'new' && p.status !== 'shown') return;
      if (!p.title) return;
      items.push({ kind: 'push', title: p.title, text: clip(p.message || p.title, 90), case_id: p.case_id, push: p, key: key });
    });
    clear(box);
    /* 去重：相同标题/内容只保留一条，避免重复提醒占满空间 */
    var seenSug = {};
    items = items.filter(function (it) {
      var k = (it.title || '') + '|' + (it.text || '');
      if (seenSug[k]) return false;
      seenSug[k] = 1;
      return true;
    });
    if (!items.length) { box.hidden = true; return; }
    box.hidden = false;
    box.appendChild(el('span', 'omni-sug-lab', '主动建议'));
    items.slice(0, 3).forEach(function (it) {
      var chip = el('span', 'omni-sug-item');
      var fullText = (it.text && it.title && it.text.indexOf(it.title) === 0) ? it.text : ((it.title ? it.title + '：' : '') + it.text);
      var chipT = el('span', 'omni-sug-t', clip(fullText, 80));
      chipT.title = fullText;
      chip.appendChild(chipT);
      var x = el('button', 'omni-sug-x', '×'); x.type = 'button';
      x.title = '忽略';
      x.onclick = function (ev) {
        ev.stopPropagation();
        if (it.kind === 'pending') { state.lastPendingRunId = ''; try { sessionStorage.removeItem(PENDING_KEY); } catch (e) {} }
        else if (it.key) { state.dismissed[it.key] = 1; saveDismissed(); }
        refreshSuggestionStrip();
      };
      chip.appendChild(x);
      chip.onclick = function () {
        if (it.kind === 'pending') {
          actionCall('omni.run.get', { run_id: it.run_id }).then(function (full) {
            if (full && full.run_id) handleOmniResponse(full, { replace: false });
          }).catch(function () {});
        } else {
          var cid = it.case_id || currentCase();
          if (cid) { state.caseId = cid; }
          omniShortcut('生成今日案件简报');
        }
      };
      box.appendChild(chip);
    });
  }

  /* ---------------- 语音统一入口 ---------------- */
  function voiceTurn(payload) {
    return new Promise(function (resolve) {
      if (!isLogged()) { resolve(false); return; }
      var req = {
        audio: payload.audio, text: payload.text, corrected_from: payload.corrected_from,
        source: 'voice', session_id: getSession(), role: getRole(), case_id: currentCase(),
        page: activePageLabel(), ui_context: JSON.stringify(buildUiCtx('voice')), tts: false /* 禁用服务端 TTS */
      };
      if (payload.mode) req.mode = payload.mode;
      if (!req.audio && !req.text) { resolve(false); return; }
      actionCall('omni.voice.turn', req).then(function (resp) {
        if (!resp) { resolve(false); return; }
        if (resp.defer) { resolve(false); return; }
        if (resp.ok === false && resp.code === 'ASR_FAILED') {
          toastSafe(resp.message || '语音识别失败，请重试'); resolve(true); return;
        }
        if (resp.ok === false && !resp.run_id && resp.message) {
          toastSafe('语音指令失败：' + resp.message); resolve(true); return;
        }
        try { if (root.XZAssist && root.XZAssist.stopAudio) root.XZAssist.stopAudio(); } catch (e) {}
        try {
          if (resp.transcript) {
            var scroll = document.getElementById('chatScroll') || document.querySelector('.chat');
            if (scroll) {
              var m = el('div', 'msg user');
              var b = el('div', 'bubble');
              b.appendChild(el('span', 'omni-under', '语音识别 · '));
              b.appendChild(document.createTextNode(resp.transcript));
              m.appendChild(b); scroll.appendChild(m); scroll.scrollTop = scroll.scrollHeight;
            }
          }
        } catch (e2) {}
        handleOmniResponse(resp, { noUserBubble: true, voice: true });
        /* 禁止 TTS：不播放服务端 TTS 音频；有全双工实时语音时播报回复摘要 */
        if (resp.reply && root.XZDuplexVoice && typeof root.XZDuplexVoice.speak === 'function') {
          try { root.XZDuplexVoice.speak(String(resp.reply).slice(0, 360)); } catch (e3) {}
        }
        resolve(true);
      }).catch(function (e) {
        toastSafe('语音指令失败：' + (e && e.message ? e.message : e));
        resolve(true);
      });
    });
  }

  /* ---------------- 案件详情「全能中枢」面板 ---------------- */
  function attachCaseDetail(box, caseId) {
    if (!box) return null;
    state.caseId = String(caseId || '');
    var panel = el('div', 'omni-panel');
    panel.setAttribute('data-testid', 'omni-panel');
    var head = el('div', 'op-head');
    head.appendChild(el('span', 'op-title', '全能中枢'));
    var chips = el('div', 'op-chips');
    var chipState = el('span', 'op-chip', '状态加载中…');
    chips.appendChild(chipState);
    head.appendChild(chips);
    panel.appendChild(head);
    panel.appendChild(el('div', 'omni-under', '统一事件总线 + 案件全景上下文 + 全能语义路由 + 自主蜂群专家协同；所有步骤/引用可追溯，写操作需确认、可撤销。'));
    var acts = el('div', 'op-actions');
    function pbtn(label, cls, fn) {
      var b = el('button', 'op-btn' + (cls ? ' ' + cls : ''), label); b.type = 'button';
      b.onclick = function () { if (b.disabled) return; b.disabled = true; Promise.resolve().then(fn).catch(function (e) { toastSafe('操作失败：' + (e && e.message ? e.message : e)); }).then(function () { b.disabled = false; }); };
      acts.appendChild(b); return b;
    }
    var resultBox = el('div', 'op-result');
    function panelAsk(text) {
      clear(resultBox);
      var loading = el('div', 'omni-under', '正在理解并执行：' + text + ' …');
      resultBox.appendChild(loading);
      return omniTurnCall(text, 'text', { case_id: caseId }).then(function (resp) {
        clear(resultBox);
        if (!resp || resp.__err) { resultBox.appendChild(el('div', 'omni-under', '调用失败：' + ((resp && resp.__err) || '无返回'))); return; }
        if (resp.defer) {
          var o = root.__xzOmniOrigAsk || root.xzSemanticAsk;
          if (typeof o === 'function') return o.call(root, text, 'text').then(function (r) { resultBox.appendChild(el('div', 'omni-under', (r && r.reply) || '已交由助手处理')); });
          return;
        }
        if (resp.run_id) state.lastRunId = String(resp.run_id);
        if (resp.status === 'awaiting_confirm' && resp.run_id) state.lastPendingRunId = String(resp.run_id);
        var card = buildCard(resp, {});
        resultBox.appendChild(card);
        handleUiActions(resp.ui, resp);
        refreshSuggestionStrip();
        refreshStatus(false);
      });
    }
    pbtn('今日简报', 'primary', function () { return panelAsk('生成今日案件简报'); });
    pbtn('我该做什么', '', function () { return panelAsk('我该做什么'); });
    pbtn('一键联动', '', function () { return panelAsk('分析最近上传监控，和口供时间线比对，再生成今日简报'); });
    pbtn('全案问答', '', function () { focusQaInput(); });
    var bPause = pbtn('暂停', '', function () {
      actionCall('omni.pause', { role: getRole(), case_id: caseId }).then(function (r) { toastSafe((r && (r.message || r.reply)) || '已暂停'); refreshStatus(true); loadPanel(); });
    });
    pbtn('恢复', '', function () {
      actionCall('omni.resume', { role: getRole(), case_id: caseId }).then(function (r) { toastSafe((r && (r.message || r.reply)) || '已恢复'); refreshStatus(true); loadPanel(); });
    });
    pbtn('急停', 'danger', function () {
      if (typeof confirm === 'function' && !confirm('确认立即急停后台自主调度与专家协同？')) return;
      actionCall('omni.estop', { role: getRole(), case_id: caseId }).then(function (r) { toastSafe((r && r.message) || '已急停'); refreshStatus(true); loadPanel(); });
    });
    panel.appendChild(acts);
    var ctxBox = el('div', 'op-context', '加载案件全景上下文…');
    panel.appendChild(ctxBox);
    var briefBox = el('div', 'op-context', '加载今日简报…');
    panel.appendChild(briefBox);
    var expBox = el('div', 'op-experts');
    panel.appendChild(expBox);
    var runsBox = el('div', 'op-runs');
    panel.appendChild(runsBox);
    panel.appendChild(resultBox);

    function loadPanel() {
      actionCall('omni.status', {}).then(function (st) {
        if (!st || !st.ok) return;
        clear(chips);
        var pa = el('span', 'op-chip ' + (st.estop ? 'err' : (st.paused ? 'warn' : 'ok')), st.estop ? '已急停' : (st.paused ? '已暂停' : '自主运行中'));
        chips.appendChild(pa);
        chips.appendChild(el('span', 'op-chip', '事件 ' + (st.events_total || 0) + '（未处理 ' + (st.events_unprocessed || 0) + '）'));
        chips.appendChild(el('span', 'op-chip', '运行 ' + (st.runs_total || 0) + ' · 简报 ' + (st.briefs_total || 0)));
        chips.appendChild(el('span', 'op-chip', '大模型 ' + (st.ai_available ? '已配置（失败自动本地降级）' : '未配置·本地规则')));
        bPause.disabled = (getRole() !== 'admin');
        clear(expBox);
        (st.experts || []).forEach(function (e) {
          var c = el('span', 'op-exp', (e.role || '') + '·' + (e.name || e.key || '') + ' ' + (e.status === 'ok' ? '运行正常' : (e.status === 'failed' ? '有失败' : '待命')) + (e.runs ? (' ×' + e.runs) : ''));
          c.title = (e.capabilities || '') + ' 平均耗时 ' + (Number(e.avg_ms || 0)).toFixed(0) + 'ms';
          expBox.appendChild(c);
        });
        updateCaseBar();
      }).catch(function () {});
      actionCall('omni.context.get', { case_id: caseId, budget: 1600 }).then(function (c) {
        clear(ctxBox);
        if (!c || !c.ok) { ctxBox.textContent = '上下文加载失败：' + ((c && c.message) || ''); return; }
        ctxBox.appendChild(el('div', '', '案件全景上下文：' + (c.chars_used || 0) + ' / ' + (c.budget_chars || 0) + ' 字 · 引用 ' + ((c.refs || []).length) + ' 条' + (c.truncated ? '（已按预算截断）' : '')));
        var det = document.createElement('details');
        var sum = document.createElement('summary'); sum.textContent = '展开上下文与可溯源引用'; sum.style.cursor = 'pointer';
        det.appendChild(sum);
        det.appendChild(el('pre', '', c.context_text || ''));
        det.appendChild(refChips(c.refs || [], { case_id: caseId }));
        ctxBox.appendChild(det);
      }).catch(function (e) { clear(ctxBox); ctxBox.textContent = '上下文加载失败：' + (e && e.message ? e.message : e); });
      actionCall('omni.brief.today', { case_id: caseId, push: 0 }).then(function (b) {
        clear(briefBox);
        if (!b || !b.ok) { briefBox.textContent = '简报生成失败：' + ((b && b.message) || ''); return; }
        briefBox.appendChild(el('div', '', '最新今日简报：' + (b.title || '') + ' · ' + (b.chars || 0) + ' 字 · ' + (b.trigger || 'manual')));
        var det = document.createElement('details');
        var sum = document.createElement('summary'); sum.textContent = '展开简报正文'; sum.style.cursor = 'pointer';
        det.appendChild(sum);
        det.appendChild(el('pre', '', b.content_md || ''));
        briefBox.appendChild(det);
      }).catch(function (e) { clear(briefBox); briefBox.textContent = '简报加载失败：' + (e && e.message ? e.message : e); });
      actionCall('omni.runs', { case_id: caseId, limit: 5 }).then(function (r) {
        clear(runsBox);
        var runs = (r && Array.isArray(r.runs)) ? r.runs : [];
        if (!runs.length) { runsBox.appendChild(el('div', 'omni-under', '暂无中枢运行记录')); return; }
        runsBox.appendChild(el('div', 'omni-under', '最近中枢运行（点击恢复查看/操作）'));
        runs.forEach(function (run) {
          var row = el('div', 'op-run');
          row.appendChild(el('span', 'omni-badge ' + statusMeta(run.status).cls, statusMeta(run.status).label));
          row.appendChild(el('span', '', (INTENT_LABEL[run.intent] || run.intent || run.kind || '')));
          row.appendChild(el('span', '', clip(run.utterance || run.reply || '', 46)));
          row.appendChild(el('span', '', fmtTime(run.at || '')));
          row.onclick = function () {
            clear(resultBox);
            actionCall('omni.run.get', { run_id: run.id }).then(function (full) {
              if (full && full.run_id) { resultBox.appendChild(buildCard(full, {})); handleUiActions(full.ui, full); }
              else resultBox.appendChild(el('div', 'omni-under', '读取运行失败'));
            }).catch(function (e) { resultBox.appendChild(el('div', 'omni-under', '读取失败：' + (e && e.message ? e.message : e))); });
          };
          runsBox.appendChild(row);
        });
      }).catch(function () {});
    }
    loadPanel();
    if (typeof root.xregisterDetailCleanup === 'function') {
      root.xregisterDetailCleanup(function () { try { panel.remove(); } catch (e) {} });
    }
    box.appendChild(panel);
    return panel;
  }

  /* ---------------- 事件与初始化 ---------------- */
  function initEvents() {
    document.addEventListener('keydown', function (ev) {
      if (!ev.altKey || ev.ctrlKey || ev.metaKey) return;
      var k = (ev.key || '').toLowerCase();
      if (k === 'j') { ev.preventDefault(); omniShortcut('生成今日案件简报'); }
      else if (k === 'w') { ev.preventDefault(); omniShortcut('我该做什么'); }
      else if (k === 'q') { ev.preventDefault(); focusQaInput(); }
      else if (k === 'l') { ev.preventDefault(); omniShortcut('分析最近上传监控，和口供时间线比对，再生成今日简报'); }
      else if (k === 'h') { ev.preventDefault(); toggleHistory(); }
      else if (ev.key === 'Escape') {
        var p = document.getElementById('xzOmniHistoryPanel');
        if (p && !p.hidden) { p.hidden = true; state.histOpen = false; }
      }
    });
    document.querySelectorAll('.rail-btn[data-mod]').forEach(function (b) {
      b.addEventListener('click', function () { setTimeout(updateCaseBar, 120); });
    });
    document.addEventListener('click', function (ev) {
      try {
        var t = ev.target;
        if (t && t.closest && (t.closest('tbody tr') || t.closest('.detail-close'))) setTimeout(updateCaseBar, 200);
      } catch (e) {}
    }, true);
  }
  function boot() {
    injectUi();
    loadDismissed();
    try { state.lastPendingRunId = sessionStorage.getItem(PENDING_KEY) || ''; } catch (e) {}
    installAskWrapper();
    installVoiceHook();
    initEvents();
    updateCaseBar();
    var tries = 0;
    var t = setInterval(function () {
      tries++;
      if (isLogged()) {
        clearInterval(t);
        refreshStatus(true);
        loadPushes().then(refreshSuggestionStrip);
        statusTimer = setInterval(function () { if (isLogged()) { refreshStatus(false); updateCaseBar(); } }, 25000);
        pushTimer = setInterval(function () { if (isLogged()) loadPushes().then(refreshSuggestionStrip); }, 30000);
      } else if (tries > 180) clearInterval(t);
    }, 1000);
  }
  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', boot);
  else boot();

  root.XZOmni = {
    version: '1.0.0',
    ask: function (text, source) { return omniTurnCall(text, source || 'text', {}); },
    runShortcut: omniShortcut,
    openHistory: toggleHistory,
    attachCaseDetail: attachCaseDetail,
    voiceTurn: voiceTurn,
    traceRef: traceRef,
    handleResponse: handleOmniResponse,
    state: state,
    refreshStatus: refreshStatus
  };
})();
