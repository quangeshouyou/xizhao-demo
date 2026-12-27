/* 犀照 · 宿主电脑感知与操控前端模块（独立文件，不改核心 UI；契约见 research_lab/host_contract.md）
 * 入口：标题栏「主机」按钮 / 命令面板 Ctrl+K 搜索「主机操控」/ window.XZHost.open()
 * 能力：状态卡、感知快照（可点选坐标操作）、自然语言目标 + 蜂群步骤卡、历史任务/审计/导出、
 *       主动监控、权限模式切换与说明、急停、语音经现有 ASR。
 * 后端：默认 POST http://127.0.0.1:8766/host/action（WebView2 自动注入令牌）；失败回退消息桥 action。
 */
(function () {
  'use strict';
  if (window.__xzHostLoaded) return;
  window.__xzHostLoaded = true;

  var root = window;
  var S = {
    open: false, tab: 'snap',
    sense: null, pick: null, targetHwnd: 0, targetTitle: '',
    plan: null, planGoal: '',
    activeTask: '', activeTaskData: null,
    cfg: null, effective: null,
    watches: [], watchEvents: [],
    lastAct: null, lastConfirm: null,
    shotsCache: {},
    busy: false,
    history: [], histDetail: null, audit: [],
    snapPoll: 0
  };
  var statusTimer = null, taskTimer = null;
  var apiOverride = ''; /* 仅测试注入：window.XZ_HOST_API */

  function el(tag, cls, text) {
    var d = document.createElement(tag);
    if (cls) d.className = cls;
    if (text !== undefined && text !== null) d.textContent = String(text);
    return d;
  }
  function $(id) { return document.getElementById(id); }
  function toastHost(msg, ok) {
    try { if (typeof toast === 'function') { toast(msg); return; } } catch (e) {}
    var t = $('hzToast');
    if (!t) {
      t = el('div', 'hz-toast'); t.id = 'hzToast';
      document.body.appendChild(t);
    }
    t.textContent = String(msg || '');
    t.className = 'hz-toast show' + (ok === false ? ' bad' : '');
    clearTimeout(t._tm);
    t._tm = setTimeout(function () { t.className = 'hz-toast'; }, 3000);
  }
  function apiUrl() { return apiOverride || root.XZ_HOST_API || ((root.__xzApiBase || 'http://127.0.0.1:8766') + '/host/action'); }

  function parseBridgeRaw(raw) {
    if (raw && typeof raw === 'object') return raw;
    var t = String(raw == null ? '' : raw).trim();
    if (!t || t.indexOf('ERR') === 0) throw new Error(t || '后端未返回结果');
    try { return JSON.parse(t); } catch (e) { throw new Error('后端返回不是有效 JSON'); }
  }
  function fetchHost(name, args, timeoutMs) {
    args = args || {};
    var body = JSON.stringify({ name: name, args: args });
    var ctrl = null, to = null;
    var opts = { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: body };
    try {
      if (typeof AbortController !== 'undefined') {
        ctrl = new AbortController(); opts.signal = ctrl.signal;
        to = setTimeout(function () { try { ctrl.abort(); } catch (e) {} }, timeoutMs || 60000);
      }
    } catch (e) {}
    return fetch(apiUrl(), opts).then(function (r) {
      if (to) clearTimeout(to);
      return r.json();
    }, function (err) {
      if (to) clearTimeout(to);
      throw err;
    });
  }
  function callHost(name, args, timeoutMs) {
    args = args || {};
    /* 优先走 WebView2 原生消息桥：使用当前登录会话角色执行 RBAC（viewer 只读等），
     * 且不依赖端口/令牌；仅在无桥环境（纯浏览器调试）回退 HTTP /host/action。 */
    try {
      if (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function') {
        return Promise.resolve(bridge.call('action', name, JSON.stringify(args))).then(parseBridgeRaw);
      }
    } catch (e) {}
    return fetchHost(name, args, timeoutMs);
  }

  /* ---------------- 样式 ---------------- */
  function injectStyle() {
    if ($('hzStyle')) return;
    var css = ''
      + '.hz-chip{display:inline-flex;align-items:center;gap:5px;padding:5px 10px;border-radius:9px;border:1px solid rgba(56,225,255,.28);'
      + 'background:rgba(14,111,154,.10);color:#0e6f9a;border-color:rgba(14,111,154,.38);font-size:12px;cursor:pointer;margin-right:6px;white-space:nowrap}'
      + '.hz-chip:hover{background:rgba(14,111,154,.18);color:#0a5478}'
      + '.hz-overlay{position:fixed;inset:0;background:rgba(4,10,20,.45);z-index:9500;display:none}'
      + '.hz-overlay.show{display:block}'
      + '.hz-panel{position:fixed;top:0;right:0;bottom:0;width:500px;max-width:96vw;z-index:9600;display:none;flex-direction:column;'
      + 'background:linear-gradient(180deg,#0d1626f5,#0a1220fa);color:#e6f1ff;border-left:1px solid rgba(56,225,255,.28);'
      + 'box-shadow:-12px 0 40px rgba(0,0,0,.45);font-size:12px;font-family:inherit}'
      + '.hz-panel.show{display:flex}'
      + '.hz-head{display:flex;align-items:center;justify-content:space-between;gap:8px;padding:10px 12px;border-bottom:1px solid rgba(255,255,255,.08)}'
      + '.hz-head b{font-size:14px;color:#9feaff;letter-spacing:.5px}'
      + '.hz-head .sub{font-size:10px;color:#8fa4c4;margin-left:6px}'
      + '.hz-head-ctl{display:flex;align-items:center;gap:5px;flex-wrap:wrap;justify-content:flex-end}'
      + '.hz-panel button{background:rgba(255,255,255,.07);border:1px solid rgba(255,255,255,.14);color:#dbe8fb;border-radius:7px;'
      + 'padding:4px 9px;font-size:11px;cursor:pointer;line-height:1.35}'
      + '.hz-panel button:hover{background:rgba(255,255,255,.14)}'
      + '.hz-panel button:disabled{opacity:.42;cursor:not-allowed}'
      + '.hz-panel button.pri{background:linear-gradient(120deg,#1c7ed6,#22b8cf);border:0;color:#fff;font-weight:600}'
      + '.hz-panel button.danger{background:rgba(255,77,109,.18);border-color:rgba(255,77,109,.5);color:#ffb3c2;font-weight:700}'
      + '.hz-panel button.mini{padding:2px 7px;font-size:10.5px;border-radius:6px}'
      + '.hz-panel select,.hz-panel input,.hz-panel textarea{background:#0a1424;border:1px solid rgba(255,255,255,.16);color:#e6f1ff;'
      + 'border-radius:6px;padding:4px 7px;font-size:11.5px;outline:none;font-family:inherit}'
      + '.hz-panel input:focus,.hz-panel textarea:focus,.hz-panel select:focus{border-color:#38e1ff}'
      + '.hz-panel select{padding:3px 5px}'
      + '.hz-status{display:flex;flex-wrap:wrap;gap:6px 10px;padding:8px 12px;border-bottom:1px solid rgba(255,255,255,.07);'
      + 'background:rgba(56,225,255,.045);font-size:11px;color:#c6d8ef;align-items:center}'
      + '.hz-status .k{color:#8fa4c4}'
      + '.hz-status .v{color:#dff3ff;max-width:200px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}'
      + '.hz-status .badge{padding:1px 7px;border-radius:999px;font-size:10px;font-weight:700}'
      + '.hz-badge-low{background:rgba(74,222,128,.16);color:#8ff0b4;border:1px solid rgba(74,222,128,.35)}'
      + '.hz-badge-mid{background:rgba(255,196,102,.16);color:#ffd694;border:1px solid rgba(255,196,102,.35)}'
      + '.hz-badge-high{background:rgba(255,93,162,.16);color:#ff9dc2;border:1px solid rgba(255,93,162,.4)}'
      + '.hz-badge-blk{background:rgba(255,60,60,.2);color:#ff9b9b;border:1px solid rgba(255,60,60,.5)}'
      + '.hz-badge-ok{background:rgba(74,222,128,.16);color:#8ff0b4}'
      + '.hz-badge-err{background:rgba(255,93,162,.16);color:#ff9dc2}'
      + '.hz-tabs{display:flex;gap:4px;padding:7px 10px 0;border-bottom:1px solid rgba(255,255,255,.07)}'
      + '.hz-tab{padding:5px 12px;border-radius:8px 8px 0 0;cursor:pointer;color:#9db2d0;font-size:11.5px;border:1px solid transparent;border-bottom:0}'
      + '.hz-tab.on{background:rgba(56,225,255,.1);color:#9feaff;border-color:rgba(56,225,255,.24)}'
      + '.hz-body{flex:1;overflow:auto;padding:10px 12px 24px}'
      + '.hz-sec{margin-bottom:10px;border:1px solid rgba(255,255,255,.08);border-radius:10px;background:rgba(255,255,255,.025);padding:8px 9px}'
      + '.hz-sec h4{margin:0 0 6px;font-size:11.5px;color:#8fe9ff;font-weight:700;display:flex;align-items:center;gap:6px;justify-content:space-between}'
      + '.hz-row{display:flex;gap:6px;align-items:center;flex-wrap:wrap;margin-bottom:6px}'
      + '.hz-row:last-child{margin-bottom:0}'
      + '.hz-row label{color:#9db2d0;font-size:11px;white-space:nowrap}'
      + '.hz-row input{min-width:0;flex:1}'
      + '.hz-row input.n{width:64px;flex:none}'
      + '.hz-snap-wrap{position:relative;border-radius:8px;overflow:hidden;border:1px solid rgba(255,255,255,.12);background:#02060c;cursor:crosshair;min-height:80px}'
      + '.hz-snap-wrap img{display:block;width:100%;height:auto}'
      + '.hz-pick{position:absolute;width:14px;height:14px;margin:-7px 0 0 -7px;border-radius:50%;border:2px solid #ffd166;box-shadow:0 0 0 2px rgba(0,0,0,.5);pointer-events:none}'
      + '.hz-list{max-height:170px;overflow:auto;display:flex;flex-direction:column;gap:4px}'
      + '.hz-item{display:flex;align-items:center;gap:6px;padding:4px 6px;border-radius:7px;background:rgba(255,255,255,.04);font-size:11px}'
      + '.hz-item .t{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}'
      + '.hz-item .s{color:#8fa4c4;font-size:10px;white-space:nowrap}'
      + '.hz-item.sel{outline:1px solid rgba(56,225,255,.5)}'
      + '.hz-mono{font-family:Consolas,monospace;font-size:10.5px;color:#a9c0dd}'
      + '.hz-pre{margin:0;white-space:pre-wrap;word-break:break-all;max-height:150px;overflow:auto;background:#060e1a;border-radius:7px;padding:6px 7px;font-family:Consolas,monospace;font-size:10.5px;color:#b7cbe6;border:1px solid rgba(255,255,255,.07)}'
      + '.hz-step{border:1px solid rgba(255,255,255,.1);border-radius:9px;padding:7px 8px;margin-bottom:6px;background:rgba(255,255,255,.03)}'
      + '.hz-step.running{border-color:rgba(56,225,255,.5);background:rgba(56,225,255,.06)}'
      + '.hz-step.done{border-color:rgba(74,222,128,.35)}'
      + '.hz-step.failed{border-color:rgba(255,93,162,.5);background:rgba(255,93,162,.05)}'
      + '.hz-step.awaiting_confirm{border-color:rgba(255,196,102,.5)}'
      + '.hz-step-head{display:flex;align-items:center;gap:6px;flex-wrap:wrap}'
      + '.hz-step-num{width:18px;height:18px;border-radius:50%;background:rgba(56,225,255,.18);color:#9feaff;display:inline-flex;'
      + 'align-items:center;justify-content:center;font-size:10px;font-weight:700;flex:none}'
      + '.hz-step-title{font-weight:600;color:#e9f4ff;flex:1;min-width:80px}'
      + '.hz-step-args{width:100%;margin-top:5px;min-height:44px;resize:vertical;font-family:Consolas,monospace;font-size:10.5px}'
      + '.hz-thumbs{display:flex;gap:5px;flex-wrap:wrap;margin-top:5px;align-items:flex-start}'
      + '.hz-thumb{width:128px;border-radius:6px;border:1px solid rgba(255,255,255,.14);background:#000;cursor:zoom-in}'
      + '.hz-thumb-l{font-size:9.5px;color:#8fa4c4;margin-bottom:1px}'
      + '.hz-t1{font-size:10.5px;color:#8fa4c4;line-height:1.5}'
      + '.hz-goal{width:100%;min-height:54px;resize:vertical}'
      + '.hz-actions{display:flex;gap:6px;flex-wrap:wrap;margin-top:6px}'
      + '.hz-chipg{display:inline-block;padding:2px 8px;border-radius:999px;background:rgba(56,225,255,.1);color:#a8e6ff;font-size:10px;margin:2px 4px 0 0}'
      + '.hz-warn{background:rgba(255,196,102,.1);border:1px solid rgba(255,196,102,.35);color:#ffe0ae;border-radius:8px;padding:6px 8px;font-size:11px;margin-top:5px}'
      + '.hz-err{background:rgba(255,93,162,.1);border:1px solid rgba(255,93,162,.4);color:#ffb7d0;border-radius:8px;padding:6px 8px;font-size:11px;margin-top:5px}'
      + '.hz-ok{background:rgba(74,222,128,.1);border:1px solid rgba(74,222,128,.35);color:#a8f0c2;border-radius:8px;padding:6px 8px;font-size:11px;margin-top:5px}'
      + '.hz-details summary{cursor:pointer;color:#9feaff;font-size:11.5px;margin-bottom:4px;outline:none}'
      + '.hz-log{max-height:110px;overflow:auto;font-family:Consolas,monospace;font-size:10px;color:#9db2d0;white-space:pre-wrap}'
      + '.hz-toast{position:fixed;left:50%;bottom:34px;transform:translate(-50%,10px);background:#10233a;color:#dff3ff;border:1px solid rgba(56,225,255,.45);'
      + 'padding:8px 16px;border-radius:10px;font-size:12px;z-index:9800;opacity:0;pointer-events:none;transition:.2s}'
      + '.hz-toast.show{opacity:1;transform:translate(-50%,0)}'
      + '.hz-toast.bad{border-color:rgba(255,93,162,.6);color:#ffc0d6}'
      + '.hz-progress{height:5px;border-radius:4px;background:rgba(255,255,255,.08);overflow:hidden;margin:5px 0}'
      + '.hz-progress i{display:block;height:100%;background:linear-gradient(90deg,#38e1ff,#4ade80);width:0}'
      + '.hz-hidden{display:none !important}'
      + '@media (max-width:640px){.hz-panel{width:100%;max-width:100%}}';
    var st = document.createElement('style'); st.id = 'hzStyle'; st.textContent = css;
    document.head.appendChild(st);
  }

  /* ---------------- 面板骨架 ---------------- */
  var PANEL_HTML = ''
    + '<div class="hz-overlay" id="hzOverlay"></div>'
    + '<aside class="hz-panel" id="hzPanel" aria-label="主机操控面板">'
    + '  <header class="hz-head">'
    + '    <div><b>主机操控</b><span class="sub">宿主感知 · 蜂群操控</span></div>'
    + '    <div class="hz-head-ctl">'
    + '      <select id="hzMode" title="权限模式"><option value="readonly">只读</option><option value="standard">标准</option><option value="full">完全</option></select>'
    + '      <button id="hzStop" class="danger" title="取消所有运行/排队任务">急停</button>'
    + '      <button id="hzRefresh" title="刷新状态与快照">刷新</button>'
    + '      <button id="hzClose" title="关闭面板 (Esc)">×</button>'
    + '    </div>'
    + '  </header>'
    + '  <div class="hz-status" id="hzStatus"><span class="t1">加载宿主状态…</span></div>'
    + '  <nav class="hz-tabs" id="hzTabs">'
    + '    <div class="hz-tab on" data-tab="snap">快照</div>'
    + '    <div class="hz-tab" data-tab="task">任务</div>'
    + '    <div class="hz-tab" data-tab="hist">历史</div>'
    + '    <div class="hz-tab" data-tab="watch">监控</div>'
    + '  </nav>'
    + '  <div class="hz-body">'
    + '    <section data-pane="snap" id="hzPaneSnap"></section>'
    + '    <section data-pane="task" id="hzPaneTask" class="hz-hidden"></section>'
    + '    <section data-pane="hist" id="hzPaneHist" class="hz-hidden"></section>'
    + '    <section data-pane="watch" id="hzPaneWatch" class="hz-hidden"></section>'
    + '  </div>'
    + '</aside>';

  function buildPanel() {
    if ($('hzPanel')) return;
    var wrap = document.createElement('div');
    wrap.innerHTML = PANEL_HTML;
    while (wrap.firstChild) document.body.appendChild(wrap.firstChild);
    $('hzOverlay').addEventListener('click', closePanel);
    $('hzClose').addEventListener('click', closePanel);
    $('hzRefresh').addEventListener('click', function () { refreshStatus(true); refreshCurrentTab(true); });
    $('hzStop').addEventListener('click', doEstop);
    $('hzMode').addEventListener('change', function () { setMode($('hzMode').value); });
    var tabs = $('hzTabs').querySelectorAll('.hz-tab');
    Array.prototype.forEach.call(tabs, function (tb) {
      tb.addEventListener('click', function () { switchTab(tb.dataset.tab); });
    });
    document.addEventListener('keydown', function (ev) {
      if (ev.key === 'Escape' && S.open) closePanel();
    });
    buildSnapPane();
    buildTaskPane();
    buildHistPane();
    buildWatchPane();
  }

  function switchTab(tab) {
    S.tab = tab;
    Array.prototype.forEach.call($('hzTabs').querySelectorAll('.hz-tab'), function (tb) {
      tb.classList.toggle('on', tb.dataset.tab === tab);
    });
    ['snap', 'task', 'hist', 'watch'].forEach(function (t) {
      var p = $('hzPane' + t.charAt(0).toUpperCase() + t.slice(1));
      if (p) p.classList.toggle('hz-hidden', t !== tab);
    });
    refreshCurrentTab(false);
  }
  function refreshCurrentTab(force) {
    if (!S.open) return;
    if (S.tab === 'snap') { loadSnapshot(force); refreshConfig(); }
    else if (S.tab === 'task') { refreshConfig(); }
    else if (S.tab === 'hist') { loadHistory(); loadAudit(); }
    else if (S.tab === 'watch') { loadWatches(); loadWatchEvents(); refreshConfig(); }
  }

  function openPanel() {
    injectStyle();
    buildPanel();
    S.open = true;
    $('hzOverlay').classList.add('show');
    $('hzPanel').classList.add('show');
    refreshConfig();
    refreshStatus(true);
    refreshCurrentTab(true);
    refreshInputCap(false);
    if (!statusTimer) statusTimer = setInterval(function () { if (S.open && !document.hidden) refreshStatus(false); }, 4500);
    if (!taskTimer) taskTimer = setInterval(function () { if (S.open && S.activeTask && !document.hidden) pollActiveTask(); }, 700);
  }
  function closePanel() {
    S.open = false;
    var p = $('hzPanel'); if (p) p.classList.remove('show');
    var o = $('hzOverlay'); if (o) o.classList.remove('show');
  }
  function togglePanel() { if (S.open) closePanel(); else openPanel(); }

  /* ---------------- 配置/权限 ---------------- */
  function refreshConfig() {
    callHost('host.config', { action: 'get' }).then(function (r) {
      if (!r || !r.ok) return;
      var cfg = (r.result || {}).config || {};
      S.cfg = cfg;
      S.effective = (r.result || {}).effective || {};
      var sel = $('hzMode');
      if (sel) {
        var m = S.effective.configured_mode || cfg.mode || 'standard';
        sel.value = m;
        var eff = S.effective.effective || m;
        sel.title = '当前角色：' + (S.effective.role || '') + '，生效模式：' + eff + '。只读=仅感知；标准=安全操作自动+高风险确认；完全=管理员（Shell/路径扩展，仍需确认且黑名单永久拒绝）';
        sel.disabled = (S.effective.role !== 'admin');
      }
      var noteEl = $('hzPermNote');
      if (noteEl) {
        noteEl.textContent = '权限：角色 ' + ((S.effective && S.effective.role) || '-') +
          ' · 配置 ' + ((S.effective && S.effective.configured_mode) || '-') +
          ' · 生效 ' + ((S.effective && S.effective.effective) || '-') + '。' +
          '只读仅感知；标准安全操作自动、高风险需确认；完全仅管理员，危险黑名单始终拒绝。';
      }
    }).catch(function () {});
  }
  function setMode(mode) {
    if (S.effective && S.effective.role !== 'admin') { toastHost('仅管理员可切换权限模式', false); refreshConfig(); return; }
    callHost('host.config', { action: 'set', mode: mode }).then(function (r) {
      if (r && r.ok) { toastHost('权限模式已切换为：' + mode, true); refreshConfig(); refreshStatus(true); }
      else { toastHost('模式切换失败：' + ((r && r.message) || ''), false); refreshConfig(); }
    }).catch(function (e) { toastHost('模式切换失败：' + e.message, false); refreshConfig(); });
  }
  function doEstop() {
    callHost('host.task.estop', {}).then(function (r) {
      toastHost((r && r.message) || '已急停', !!(r && r.ok));
      refreshStatus(true);
      if (S.activeTask) pollActiveTask();
    }).catch(function (e) { toastHost('急停失败：' + e.message, false); });
  }

  /* ---------------- 状态卡 ---------------- */
  function renderStatus(res) {
    var box = $('hzStatus');
    if (!box) return;
    box.innerHTML = '';
    try {
      var win = res.windows || {};
      var fg = win.foreground || {};
      var sys = res.system || {};
      var mem = sys.memory || {};
      var disks = sys.disks || [];
      var c0 = disks.length ? disks[0] : null;
      var fgText = fg.title ? (fg.title + '（' + (fg.process || fg.pid || '') + '）') : '无';
      box.appendChild(mk('span', 'k', '前台窗口'));
      var fv = mk('span', 'v', fgText); fv.title = fgText; box.appendChild(fv);
      box.appendChild(mk('span', 'k', '内存'));
      box.appendChild(mk('span', 'v', (mem.mem_percent != null ? mem.mem_percent + '%' : '—')));
      if (c0) {
        box.appendChild(mk('span', 'k', '磁盘' + c0.drive));
        box.appendChild(mk('span', 'v', c0.free_mb + 'MB 可用'));
      }
      if (sys.battery && sys.battery.present) {
        box.appendChild(mk('span', 'k', '电量'));
        box.appendChild(mk('span', 'v', (sys.battery.percent >= 0 ? sys.battery.percent + '%' : '—') + (sys.battery.charging ? ' 充电' : '')));
      }
      if (sys.volume) {
        box.appendChild(mk('span', 'k', '音量'));
        box.appendChild(mk('span', 'v', (sys.volume.percent != null ? sys.volume.percent + '%' : '—') + (sys.volume.muted ? ' 静音' : '')));
      }
      var eff = (S.effective && S.effective.effective) || '';
      if (eff) {
        var b = mk('span', 'badge ' + (eff === 'readonly' ? 'hz-badge-mid' : 'hz-badge-ok'), '权限:' + eff);
        box.appendChild(b);
      }
      if (win.count != null) box.appendChild(mk('span', 'k', '窗口 ' + win.count));
    } catch (e) { box.appendChild(mk('span', 't1', '状态解析失败')); }
    function mk(tag, cls, tx) { return el(tag, cls, tx); }
  }
  function refreshStatus(fullScreen) {
    if (!S.open) return;
    callHost('host.sense', { what: ['windows', 'system'], force: true }).then(function (r) {
      if (r && r.ok) { renderStatus(r.result || {}); }
    }).catch(function () {});
    if (fullScreen) loadSnapshot(true);
  }

  /* ---------------- 快照面板 ---------------- */
  function buildSnapPane() {
    var p = $('hzPaneSnap');
    p.innerHTML = '';
    var confirmBar = el('div', 'hz-confirm'); confirmBar.id = 'hzConfirmBar'; confirmBar.style.display = 'none';
    p.appendChild(confirmBar);

    var secSnap = el('div', 'hz-sec');
    secSnap.appendChild(el('h4', '', '屏幕快照（点击图片选择坐标）'));
    var wrap = el('div', 'hz-snap-wrap'); wrap.id = 'hzSnapWrap';
    var img = el('img'); img.id = 'hzSnapImg'; img.alt = '屏幕快照';
    var pick = el('div', 'hz-pick'); pick.id = 'hzPickDot'; pick.style.display = 'none';
    wrap.appendChild(img); wrap.appendChild(pick);
    wrap.addEventListener('click', function (ev) {
      var r = wrap.getBoundingClientRect();
      if (!r.width || !r.height) return;
      var fx = (ev.clientX - r.left) / r.width;
      var fy = (ev.clientY - r.top) / r.height;
      var s = S.sense && S.sense.screen;
      if (!s || !s.capture_rect) { toastHost('请先刷新快照'); return; }
      var rect = s.capture_rect;
      var x = Math.round(rect.x + fx * rect.w);
      var y = Math.round(rect.y + fy * rect.h);
      S.pick = { x: x, y: y };
      pick.style.left = (fx * 100) + '%';
      pick.style.top = (fy * 100) + '%';
      pick.style.display = 'block';
      var xi = $('hzActX'), yi = $('hzActY');
      if (xi) xi.value = x;
      if (yi) yi.value = y;
      updatePickLabel();
      updateTargetLabel();
    });
    secSnap.appendChild(wrap);
    var pickLab = el('div', 'hz-t1', '坐标：(未选择)'); pickLab.id = 'hzPickLab';
    secSnap.appendChild(pickLab);
    var row1 = el('div', 'hz-row');
    row1.appendChild(el('label', '', 'X'));
    var xi = el('input', 'n'); xi.id = 'hzActX'; xi.type = 'number'; xi.placeholder = 'x'; row1.appendChild(xi);
    row1.appendChild(el('label', '', 'Y'));
    var yi = el('input', 'n'); yi.id = 'hzActY'; yi.type = 'number'; yi.placeholder = 'y'; row1.appendChild(yi);
    secSnap.appendChild(row1);
    var rowA = el('div', 'hz-actions');
    rowA.appendChild(btn('点击', 'pri', function () { doAct('click', pickXY()); }));
    rowA.appendChild(btn('双击', '', function () { doAct('double_click', pickXY()); }));
    rowA.appendChild(btn('右键', '', function () { doAct('right_click', pickXY()); }));
    rowA.appendChild(btn('移动鼠标', '', function () { doAct('move', pickXY()); }));
    rowA.appendChild(btn('滚轮下', '', function () { doAct('scroll', { dy: -3 }); }));
    secSnap.appendChild(rowA);
    var rowT = el('div', 'hz-row');
    var ti = el('input'); ti.id = 'hzTypeText'; ti.placeholder = '要输入到当前焦点窗口的文本';
    rowT.appendChild(ti);
    rowT.appendChild(btn('输入', '', function () { var t = ti.value; if (!t) { toastHost('请输入文本'); return; } doAct('type', { text: t }); }));
    rowT.appendChild(btn('回车', '', function () { doAct('key', { key: 'enter' }); }));
    secSnap.appendChild(rowT);
    var rowH = el('div', 'hz-row');
    var hi = el('input'); hi.id = 'hzHotkey'; hi.placeholder = '组合键，如 ctrl+s / alt+tab / ctrl+shift+esc';
    rowH.appendChild(hi);
    rowH.appendChild(btn('发送热键', '', function () { var k = hi.value.trim(); if (!k) { toastHost('请输入组合键'); return; } doAct('hotkey', { keys: k }); }));
    secSnap.appendChild(rowH);
    var rowC = el('div', 'hz-actions');
    rowC.appendChild(btn('截图并保存', '', function () { doAct('screenshot', { save: 'host_screenshots' }, true); }));
    rowC.appendChild(btn('读取剪贴板', '', function () { doAct('clipboard_get', {}); }));
    rowC.appendChild(btn('读取音量', '', function () { doAct('volume_get', {}); }));
    rowC.appendChild(btn('物理截图验证', '', function () { doAct('window_state', {}, true); }));
    secSnap.appendChild(rowC);
    p.appendChild(secSnap);

    /* 窗口 */
    var secWin = el('div', 'hz-sec');
    var h4 = el('h4', '', '窗口');
    var targetLab = el('span', 't1', '目标：前台窗口'); targetLab.id = 'hzTargetLab';
    h4.appendChild(targetLab);
    secWin.appendChild(h4);
    var wrow = el('div', 'hz-actions');
    wrow.appendChild(btn('激活目标', '', function () { doAct('window_activate', { target: currentTarget() }); }));
    wrow.appendChild(btn('最大化', '', function () { doAct('window_maximize', { target: currentTarget() }); }));
    wrow.appendChild(btn('最小化', '', function () { doAct('window_minimize', { target: currentTarget() }); }));
    wrow.appendChild(btn('还原', '', function () { doAct('window_restore', { target: currentTarget() }); }));
    wrow.appendChild(btn('关闭窗口', '', function () { doAct('window_close', { target: currentTarget() }); }));
    wrow.appendChild(btn('最小化无关窗口', '', function () { doAct('window_arrange', { mode: 'minimize_others' }); }));
    secWin.appendChild(wrow);
    var wlist = el('div', 'hz-list'); wlist.id = 'hzWinList';
    secWin.appendChild(wlist);
    var wd = el('details'); wd.className = 'hz-details';
    wd.appendChild(el('summary', '', '进程 Top / 系统信息 / 视觉 OCR'));
    var plist = el('div', 'hz-list'); plist.id = 'hzProcList'; wd.appendChild(plist);
    var sysbox = el('div', 'hz-t1'); sysbox.id = 'hzSysBox'; wd.appendChild(sysbox);
    var vrow = el('div', 'hz-row');
    var vmode = el('select');
    var o1 = el('option', '', '文字 OCR'); o1.value = 'ocr'; var o2 = el('option', '', '界面场景理解'); o2.value = 'scene';
    vmode.appendChild(o1); vmode.appendChild(o2); vmode.id = 'hzVisionMode';
    vrow.appendChild(vmode);
    vrow.appendChild(btn('视觉理解当前快照', '', doVision));
    vrow.appendChild(btn('读取剪贴板', '', function () { doAct('clipboard_get', {}); }));
    wd.appendChild(vrow);
    secSnap.appendChild(wd);
    p.appendChild(secWin);

    /* 应用/URL/工具 */
    var secApp = el('div', 'hz-sec');
    secApp.appendChild(el('h4', '', '启动与系统'));
    var rowApp = el('div', 'hz-row');
    var appSel = el('select'); appSel.id = 'hzAppSel';
    [['notepad', '记事本'], ['calc', '计算器'], ['explorer', '资源管理器'], ['mspaint', '画图'], ['settings', '系统设置'], ['snipping', '截图工具'], ['browser', '默认浏览器'], ['taskmgr', '任务管理器']].forEach(function (a) {
      var op = el('option', '', a[1]); op.value = a[0]; appSel.appendChild(op);
    });
    rowApp.appendChild(appSel);
    rowApp.appendChild(btn('启动应用', 'pri', function () { doAct('open_app', { app: appSel.value }); }));
    secApp.appendChild(rowApp);
    var rowUrl = el('div', 'hz-row');
    var urlIn = el('input'); urlIn.id = 'hzUrl'; urlIn.placeholder = 'https://...（仅 http/https）';
    rowUrl.appendChild(urlIn);
    rowUrl.appendChild(btn('打开 URL', '', function () { var u = urlIn.value.trim(); if (!u) { toastHost('请输入 URL'); return; } doAct('open_url', { url: u }); }));
    secApp.appendChild(rowUrl);
    var rowPath = el('div', 'hz-row');
    var pathIn = el('input'); pathIn.id = 'hzPath'; pathIn.placeholder = '允许目录内的文件/文件夹路径';
    rowPath.appendChild(pathIn);
    rowPath.appendChild(btn('打开路径', '', function () { var pth = pathIn.value.trim(); if (!pth) { toastHost('请输入路径'); return; } doAct('open_path', { path: pth }); }));
    secApp.appendChild(rowPath);
    var rowSh = el('div', 'hz-row');
    var shIn = el('input'); shIn.id = 'hzShell'; shIn.placeholder = '只读命令白名单：dir / whoami / ipconfig / systeminfo / tasklist ...';
    rowSh.appendChild(shIn);
    rowSh.appendChild(btn('执行 Shell', '', function () {
      var c = shIn.value.trim(); if (!c) { toastHost('请输入命令'); return; }
      doAct('shell', { cmd: c }, true);
    }));
    secApp.appendChild(rowSh);
    p.appendChild(secApp);

    /* 鸿蒙宿主输入注入授权（仅鸿蒙端显示：window.xzNative 为 ArkWeb 原生桥） */
    if (root.xzNative && typeof root.xzNative.hostCall === 'function') {
      var secIn = el('div', 'hz-sec');
      secIn.appendChild(el('h4', '', '鼠键输入注入（鸿蒙全局操控）'));
      var inStat = el('div', 'hz-t1'); inStat.id = 'hzInputCap'; inStat.textContent = '点击“探测输入能力”查看输入注入授权状态';
      secIn.appendChild(inStat);
      var inRow = el('div', 'hz-actions');
      inRow.appendChild(btn('探测输入能力', '', function () { refreshInputCap(true); }));
      inRow.appendChild(btn('授权鼠键控制', 'pri', function () { doAct('input_authorize', {}); setTimeout(function () { refreshInputCap(false); }, 600); }));
      inRow.appendChild(btn('撤销授权', '', function () { doAct('input_revoke', {}); setTimeout(function () { refreshInputCap(false); }, 400); }));
      secIn.appendChild(inRow);
      secIn.appendChild(el('div', 'hz-t1', '首次使用鼠键/文本/滚动操控时，系统会弹出“允许使用您的屏幕”授权框，点击“允许”后即可跨应用全局点击、输入、按键与滚动（运行时用户授权，无需受限 ACL 权限；同一时间仅一个应用可持有授权）。'));
      p.appendChild(secIn);
    }

    /* 动作结果 */
    var secRes = el('div', 'hz-sec');
    secRes.appendChild(el('h4', '', '最近操作结果'));
    var rb = el('div', 'hz-t1'); rb.id = 'hzActResult'; rb.textContent = '尚未执行操作';
    secRes.appendChild(rb);
    p.appendChild(secRes);
  }
  function refreshInputCap(notify) {
    var box = $('hzInputCap');
    if (!box) return;
    callHost('host.act', { op: 'capabilities' }).then(function (r) {
      if (!r || !r.ok || !(r.result && r.result.input)) {
        box.textContent = '能力探测失败：' + ((r && r.message) || '不支持');
        return;
      }
      var inp = r.result.input || {};
      var win = r.result.windows || {};
      var clip = r.result.clipboard || {};
      var stName = inp.auth_status_name || 'unknown';
      var line = '输入后端：' + (inp.backend || 'none') + ' · 可用：' + (inp.available ? '是' : '否') + ' · 授权状态：' + stName +
        '（' + (inp.auth_status != null ? inp.auth_status : -1) + '）' +
        '\n窗口感知：' + (win.list_source || '?') + '（' + (win.list_count != null ? win.list_count : 0) + ' 个，仅标签级）· 其他应用窗口可控：' + (win.other_control ? '是' : '否') +
        '\n剪贴板：写 ' + (clip.write ? '可用' : '不可用') + ' · 读 ' + (clip.read ? '可用' : '受限') + ' · Shell：不可用（沙箱）';
      if (inp.error) line += '\n' + inp.error;
      box.textContent = line;
      box.style.whiteSpace = 'pre-wrap';
      if (notify) toastHost(inp.available ? ('输入注入可用（' + (inp.backend || '') + '）') : '输入注入未授权/不可用', !!inp.available);
    }).catch(function (e) { box.textContent = '能力探测异常：' + e.message; });
  }
  function needsInputAuth(text) {
    var t = String(text || '');
    return t.indexOf('输入注入') >= 0 || t.indexOf('input_authorize') >= 0 || t.indexOf('CONTROL_DEVICE') >= 0;
  }
  function authHintButton() {
    if (!(root.xzNative && typeof root.xzNative.hostCall === 'function')) return null;
    return btn('授权鼠键控制', 'pri mini', function (ev) {
      if (ev && ev.stopPropagation) ev.stopPropagation();
      doAct('input_authorize', {});
      setTimeout(function () { refreshInputCap(false); }, 600);
    });
  }
  function mk(tag, cls, tx) { return el(tag, cls, tx); }
  function btn(text, cls, fn) {
    var b = el('button', cls || '', text); b.type = 'button'; b.onclick = fn; return b;
  }
  function pickXY() {
    var xi = $('hzActX'), yi = $('hzActY');
    var x = parseInt(xi && xi.value, 10), y = parseInt(yi && yi.value, 10);
    if (isNaN(x) || isNaN(y)) return { useCurrent: true };
    return { x: x, y: y };
  }
  function currentTarget() {
    if (S.targetHwnd) return { hwnd: S.targetHwnd };
    return 'foreground';
  }
  function updatePickLabel() {
    var l = $('hzPickLab');
    if (l) l.textContent = S.pick ? ('已选坐标：(' + S.pick.x + ', ' + S.pick.y + ')') : '坐标：(未选择)';
  }
  function updateTargetLabel() {
    var t = $('hzTargetLab');
    if (!t) return;
    t.textContent = '目标：' + (S.targetHwnd ? (S.targetTitle || ('hwnd ' + S.targetHwnd)) : '前台窗口');
    var sl = $('hzWinList');
    if (sl) Array.prototype.forEach.call(sl.querySelectorAll('.hz-item'), function (it) {
      it.classList.toggle('sel', String(it.dataset.hwnd) === String(S.targetHwnd || ''));
    });
  }
  function loadSnapshot(force) {
    callHost('host.sense', {
      what: ['screen', 'windows', 'processes', 'system'],
      force: true,
      screen: { thumbnail: true, save: false, thumb_width: 900 },
      processes: { limit: 9, cpu_sample: false }
    }, 45000).then(function (r) {
      if (!r || !r.ok) { toastHost('快照失败：' + ((r && r.message) || ''), false); return; }
      S.sense = r.result || {};
      renderSnapshot();
    }).catch(function (e) { toastHost('快照失败：' + e.message, false); });
  }
  function renderSnapshot() {
    var res = S.sense || {};
    var scr = res.screen || {};
    var img = $('hzSnapImg');
    if (img && scr.thumbnail && scr.thumbnail.base64) {
      img.src = 'data:' + (scr.thumbnail.mime || 'image/png') + ';base64,' + scr.thumbnail.base64;
    }
    var pick = $('hzPickDot');
    if (pick) {
      if (S.pick && scr.capture_rect) {
        var rect = scr.capture_rect;
        var fx = rect.w ? (S.pick.x - rect.x) / rect.w : 0, fy = rect.h ? (S.pick.y - rect.y) / rect.h : 0;
        pick.style.left = (fx * 100) + '%'; pick.style.top = (fy * 100) + '%'; pick.style.display = 'block';
      } else pick.style.display = 'none';
    }
    renderStatus(res);
    /* 窗口列表 */
    var wl = $('hzWinList');
    if (wl) {
      wl.innerHTML = '';
      var items = (res.windows && res.windows.items) || [];
      if (!items.length) wl.appendChild(el('div', 'hz-t1', '暂无窗口'));
      items.slice(0, 16).forEach(function (w) {
        var it = el('div', 'hz-item'); it.dataset.hwnd = w.hwnd;
        var t = el('span', 't', (w.title || '(无标题)'));
        t.title = (w.title || '') + ' | ' + (w.process || '') + ' | pid ' + w.pid;
        it.appendChild(t);
        it.appendChild(el('span', 's', (w.process || '') + (w.minimized ? ' 最小化' : '') + (w.foreground ? ' · 前台' : '')));
        it.appendChild(btn('选中', 'mini', function (ev) {
          ev.stopPropagation(); S.targetHwnd = w.hwnd; S.targetTitle = w.title || ''; updateTargetLabel();
        }));
        it.addEventListener('click', function () { S.targetHwnd = w.hwnd; S.targetTitle = w.title || ''; updateTargetLabel(); });
        wl.appendChild(it);
      });
      updateTargetLabel();
    }
    /* 进程 */
    var pl = $('hzProcList');
    if (pl) {
      pl.innerHTML = '';
      var ps = (res.processes && res.processes.top) || [];
      ps.forEach(function (p) {
        var it = el('div', 'hz-item');
        it.appendChild(el('span', 't', p.name + ' · pid ' + p.pid));
        it.appendChild(el('span', 's', (p.memory_mb != null ? p.memory_mb + ' MB' : '')));
        pl.appendChild(it);
      });
    }
    /* 系统 */
    var sb = $('hzSysBox');
    if (sb) {
      var sy = res.system || {};
      var lines = [];
      lines.push((sy.os || '') + ' · ' + (sy.hostname || '') + ' · ' + (sy.time || ''));
      if (sy.screen) lines.push('屏幕 ' + sy.screen.width + '×' + sy.screen.height + ' @' + (sy.screen.dpi || 96) + 'dpi，显示器 ' + (sy.screen.monitor_count || 1));
      if (sy.cpu_name) lines.push('CPU：' + sy.cpu_name);
      if (sy.volume) lines.push('音量：' + sy.volume.percent + '%' + (sy.volume.muted ? '（静音）' : '') + ' [' + (sy.volume.source || '') + ']');
      if (sy.memory) lines.push('内存：' + sy.memory.mem_used_mb + ' / ' + sy.memory.mem_total_mb + ' MB（' + sy.memory.mem_percent + '%）');
      if (sy.disks && sy.disks.length) lines.push('磁盘：' + sy.disks.map(function (d) { return d.drive + ' 剩余' + d.free_mb + 'MB/' + d.total_mb + 'MB'; }).join('；'));
      if (sy.battery) lines.push('电源：' + (sy.battery.present ? (sy.battery.percent + '%' + (sy.battery.charging ? ' 充电中' : '')) : '无电池'));
      if (sy.gpu && sy.gpu.length) lines.push('GPU：' + sy.gpu.map(function (g) { return g.name; }).join(' / '));
      if (sy.network && sy.network.length) lines.push('网络：' + sy.network.slice(0, 3).map(function (n) { return n.ip; }).join(' / '));
      sb.textContent = lines.join('\n');
      sb.style.whiteSpace = 'pre-wrap';
    }
  }
  function doVision() {
    var s = S.sense && S.sense.screen;
    if (!s) { toastHost('请先刷新快照'); return; }
    var mode = ($('hzVisionMode') && $('hzVisionMode').value) || 'ocr';
    var hwnd = S.targetHwnd;
    var screenArgs = hwnd ? { scope: 'window', window: { hwnd: hwnd }, thumbnail: true, thumb_width: 900 }
                          : { scope: 'full', thumbnail: true, thumb_width: 900 };
    toastHost(mode === 'ocr' ? '正在识别屏幕文字（本地 OCR / 视觉模型）…' : '正在理解当前界面…');
    callHost('host.sense', {
      what: ['vision'], force: true, screen: screenArgs,
      vision: { mode: mode, engine: 'auto' }
    }, 90000).then(function (r) {
      if (!r || !r.ok) { toastHost('视觉理解失败：' + ((r && r.message) || ''), false); return; }
      var v = (r.result || {}).vision || {};
      var box = $('hzActResult');
      if (box) {
        box.innerHTML = '';
        var head = el('div', '', '视觉理解 · ' + (v.mode || mode) + ' · 来源 ' + (v.source || '?') + ' · ' + (v.ok ? '成功' : '失败'));
        box.appendChild(head);
        if (v.confidence != null) box.appendChild(el('div', 'hz-t1', '置信度：' + v.confidence + (v.confidence_reported ? '（引擎报告）' : '（模型未提供逐元素置信度）')));
        else if (v.ok) box.appendChild(el('div', 'hz-t1', '置信度：未提供（' + (v.note || '自由文本结果，请人工核对') + '）'));
        if (v.error) box.appendChild(el('div', 'hz-err', v.error));
        var pre = el('pre', 'hz-pre', v.text || v.raw || v.scene_text || '（无文本）');
        box.appendChild(pre);
      }
      if (v.ok) toastHost('视觉理解完成（' + (v.source || '') + '）', true); else toastHost('视觉理解不可用：' + (v.error || ''), false);
    }).catch(function (e) { toastHost('视觉理解失败：' + e.message, false); });
  }

  /* 通用执行动作 + 确认条 */
  function pickXYArgs() {
    var xy = pickXY();
    if (xy.useCurrent) return {};
    return { x: xy.x, y: xy.y };
  }
  function mergeArgs(a, b) { var o = {}; Object.keys(a || {}).forEach(function (k) { o[k] = a[k]; }); Object.keys(b || {}).forEach(function (k) { o[k] = b[k]; }); return o; }
  function doAct(op, extra, evidence) {
    var args = mergeArgs({ op: op }, extra || {});
    if (evidence) args.evidence = true;
    executeAct(args);
  }
  function executeAct(args, confirmToken) {
    var runArgs = mergeArgs({}, args);
    if (confirmToken) runArgs.confirm = confirmToken;
    setBusy(true);
    callHost('host.act', runArgs, 60000).then(function (r) {
      setBusy(false);
      S.lastAct = { args: args, resp: r };
      renderActResult(r);
      if (r && r.need_confirm && r.confirm_token) {
        showConfirmBar('高风险操作需要二次确认：' + ((r.result && r.result.preview && r.result.preview.reason) || r.message || ''),
          function () { hideConfirmBar(); executeAct(args, r.confirm_token); },
          function () { hideConfirmBar(); toastHost('已取消本次高风险操作'); });
        toastHost('需要确认：' + ((r.message) || ''), false);
      } else if (r && r.ok) {
        toastHost((r.message || '执行成功'), true);
        if (S.open && (S.tab === 'snap')) loadSnapshot(false);
        refreshStatus(false);
        if (args && args.op && String(args.op).indexOf('input_') === 0) refreshInputCap(false);
      } else {
        toastHost('失败：' + ((r && r.message) || '未知错误'), false);
      }
    }).catch(function (e) {
      setBusy(false); toastHost('请求失败：' + e.message, false);
    });
  }
  function setBusy(b) {
    S.busy = b;
    ['hzActX', 'hzTypeText', 'hzHotkey', 'hzShell'].forEach(function (id) { var e = $(id); if (e) e.disabled = false; });
  }
  function renderActResult(r) {
    var box = $('hzActResult');
    if (!box) return;
    box.innerHTML = '';
    if (!r) { box.textContent = '无结果'; return; }
    if (r.ok) box.appendChild(el('div', 'hz-ok', (r.message || '成功') + ' · 风险 ' + (r.risk || 'low')));
    else if (r.need_confirm) box.appendChild(el('div', 'hz-warn', '需要确认：' + (r.message || '')));
    else box.appendChild(el('div', 'hz-err', (r.code || '') + ' ' + (r.message || '失败')));
    if (r && !r.ok && needsInputAuth((r.message || '') + ' ' + JSON.stringify(r.error || {}))) {
      var ab = authHintButton();
      if (ab) box.appendChild(ab);
    }
    if (r.result) {
      var txt = JSON.stringify(r.result, null, 2);
      if (txt.length > 1800) txt = txt.slice(0, 1800) + '…';
      box.appendChild(el('pre', 'hz-pre', txt));
    }
    if (r.evidence && r.evidence.verify) {
      var v = r.evidence.verify;
      box.appendChild(el('div', v.ok ? 'hz-ok' : 'hz-warn', '验证 ' + (v.type || '') + '：' + (v.ok ? '通过' : '未通过') + ' · ' + (v.detail || '')));
    }
    if (r.evidence && r.evidence.diff_percent != null) box.appendChild(el('div', 'hz-t1', '前后画面差异：' + r.evidence.diff_percent + '%'));
  }
  function showConfirmBar(text, onOk, onCancel) {
    var bar = $('hzConfirmBar');
    if (!bar) return;
    bar.innerHTML = '';
    bar.appendChild(el('div', 'hz-warn', text));
    var row = el('div', 'hz-actions');
    row.appendChild(btn('确认执行', 'primary pri', onOk));
    row.appendChild(btn('取消', '', onCancel));
    bar.appendChild(row);
    bar.style.display = 'block';
  }
  function hideConfirmBar() { var b = $('hzConfirmBar'); if (b) { b.style.display = 'none'; b.innerHTML = ''; } }

  /* ---------------- 任务面板 ---------------- */
  function buildTaskPane() {
    var p = $('hzPaneTask');
    p.innerHTML = '';
    var secGoal = el('div', 'hz-sec');
    var h = el('h4', '', '自然语言目标'); h.appendChild(el('span', 't1', '蜂群规划 → 确认 → 感知/操作/验证闭环'));
    secGoal.appendChild(h);
    var ta = el('textarea', 'hz-goal'); ta.id = 'hzGoal'; ta.placeholder = '例如：打开记事本输入测试文本并截图保存到 tests 目录并关闭记事本';
    secGoal.appendChild(ta);
    var row = el('div', 'hz-actions');
    row.appendChild(btn('生成计划', 'pri', function () { planGoal(false); }));
    row.appendChild(btn('规划并执行', '', function () { planGoal(true); }));
    row.appendChild(btn('语音输入', '', toggleGoalVoice));
    var llmLab = el('label', 'hz-t1'); llmLab.style.marginLeft = '4px';
    var llmCb = el('input'); llmCb.type = 'checkbox'; llmCb.id = 'hzUseLlm'; llmCb.checked = true; llmCb.style.width = 'auto'; llmCb.style.marginRight = '3px';
    llmLab.appendChild(llmCb); llmLab.appendChild(document.createTextNode('规则未命中时用大模型'));
    row.appendChild(llmLab);
    secGoal.appendChild(row);
    var ex = el('div', 'hz-actions');
    ['打开记事本输入测试文本并截图保存到 tests 目录并关闭记事本',
     '在桌面找到并打开最新现场照片文件夹',
     '把当前窗口最大化并截图保存到 案件证据',
     '关闭无关窗口并整理桌面窗口',
     '打开计算器',
     '执行只读命令 ipconfig'].forEach(function (g) {
      var c = el('span', 'hz-chipg', g); c.style.cursor = 'pointer';
      c.onclick = function () { ta.value = g; };
      ex.appendChild(c);
    });
    secGoal.appendChild(ex);
    var goalRec = el('div', 'hz-t1', ''); goalRec.id = 'hzGoalVoiceState';
    secGoal.appendChild(goalRec);
    p.appendChild(secGoal);

    var secPlan = el('div', 'hz-sec'); secPlan.id = 'hzPlanSec';
    secPlan.appendChild(el('h4', '', '蜂群计划（可编辑/跳过步骤）'));
    var planBox = el('div'); planBox.id = 'hzPlanBox';
    planBox.appendChild(el('div', 'hz-t1', '输入目标后点击「生成计划」；步骤可编辑 JSON 参数或跳过，再执行。高风险步骤二次确认。'));
    secPlan.appendChild(planBox);
    p.appendChild(secPlan);

    var secTask = el('div', 'hz-sec'); secTask.id = 'hzActiveSec';
    secTask.appendChild(el('h4', '', '当前任务'));
    var taskBox = el('div'); taskBox.id = 'hzActiveBox';
    taskBox.appendChild(el('div', 'hz-t1', '暂无运行中的任务。'));
    secTask.appendChild(taskBox);
    p.appendChild(secTask);
  }
  function currentGoal() { var ta = $('hzGoal'); return ta ? ta.value.trim() : ''; }
  function planGoal(runAfter) {
    var goal = currentGoal();
    if (!goal) { toastHost('请输入自然语言目标'); return; }
    var useLlm = !!($('hzUseLlm') && $('hzUseLlm').checked);
    var planBox = $('hzPlanBox');
    if (planBox) planBox.innerHTML = '<div class="hz-t1">蜂群规划中（规划/感知/执行/验证/安全审查）…</div>';
    callHost('host.plan', { goal: goal, use_llm: useLlm }, 60000).then(function (r) {
      if (!r) { toastHost('规划失败'); return; }
      var plan = (r.result && r.result.plan) || r.result || {};
      S.plan = plan; S.planGoal = goal;
      renderPlan(r, plan);
      if (runAfter) {
        if (!r.ok) { toastHost('无法执行：' + (r.message || ''), false); return; }
        runPlan(runAfter);
      }
    }).catch(function (e) {
      if (planBox) { planBox.innerHTML = ''; var pe = document.createElement('div'); pe.className = 'hz-err'; pe.textContent = '规划失败：' + ((e && e.message) || e); planBox.appendChild(pe); }
      toastHost('规划失败：' + e.message, false);
    });
  }
  function riskBadge(risk) {
    var m = { low: ['低风险', 'hz-badge-low'], medium: ['中风险', 'hz-badge-mid'], high: ['高风险', 'hz-badge-high'], blocked: ['已拒绝', 'hz-badge-blk'] };
    var a = m[risk] || ['未知', 'hz-badge-mid'];
    return el('span', 'badge ' + a[1], a[0]);
  }
  function statusBadge(st) {
    var map = { pending: ['待执行', 'hz-badge-mid'], running: ['执行中', 'hz-badge-mid'], done: ['完成', 'hz-badge-ok'], failed: ['失败', 'hz-badge-err'],
      skipped: ['跳过', 'hz-badge-mid'], awaiting_confirm: ['待确认', 'hz-badge-high'], paused: ['暂停', 'hz-badge-mid'], canceled: ['已取消', 'hz-badge-err'],
      planned: ['已计划', 'hz-badge-mid'], queued: ['排队中', 'hz-badge-mid'], rejected: ['已拒绝', 'hz-badge-err'] };
    var x = map[st] || [st || '-', 'hz-badge-mid'];
    return el('span', 'badge ' + x[1], x[0]);
  }
  function renderPlan(r, plan) {
    var box = $('hzPlanBox');
    if (!box) return;
    box.innerHTML = '';
    if (r && !r.ok && !(plan && plan.steps && plan.steps.length)) {
      box.appendChild(el('div', 'hz-err', (r.message || '规划失败')));
    }
    var head = el('div', 'hz-row');
    head.appendChild(el('span', 'hz-chipg', '规划方式：' + (plan.planner === 'llm' ? '大模型' : (plan.planner === 'user' ? '用户计划' : '本地规则'))));
    if (plan.risk) head.appendChild(riskBadge(plan.risk));
    if (plan.needs_confirm) head.appendChild(el('span', 'badge hz-badge-high', '含高风险需确认'));
    head.appendChild(el('span', 'hz-t1', '共 ' + ((plan.steps || []).length) + ' 步'));
    box.appendChild(head);
    if (plan.summary) box.appendChild(el('div', 'hz-t1', '摘要：' + plan.summary));
    (plan.experts || []).forEach(function (e) {
      box.appendChild(el('span', 'hz-chipg', e.role + ':' + e.status + (e.elapsed_ms != null ? ' ' + e.elapsed_ms + 'ms' : '')));
    });
    (plan.warnings || []).forEach(function (w) { box.appendChild(el('div', 'hz-warn', '⚠ ' + w)); });
    if (plan.risk === 'blocked' || !r.ok) return;
    (plan.steps || []).forEach(function (s, idx) {
      var card = el('div', 'hz-step'); card.dataset.idx = idx;
      var hd = el('div', 'hz-step-head');
      hd.appendChild(el('span', 'hz-step-num', idx + 1));
      hd.appendChild(el('span', 'hz-step-title', s.title || s.op));
      hd.appendChild(el('span', 'hz-chipg', s.op || ''));
      hd.appendChild(riskBadge(s.risk));
      if (s.confirm === 'required') hd.appendChild(el('span', 'badge hz-badge-high', '需确认'));
      if (s.skip) hd.appendChild(el('span', 'badge hz-badge-mid', '已跳过'));
      var editBtn = btn('编辑', 'mini', function () {
        var ta = card.querySelector('.hz-step-args');
        if (ta.classList.contains('hz-hidden')) { ta.classList.remove('hz-hidden'); editBtn.textContent = '保存'; }
        else {
          try {
            var parsed = JSON.parse(ta.value || '{}');
            if (typeof parsed !== 'object' || parsed === null || Array.isArray(parsed)) throw new Error('需为 JSON 对象');
            s.args = parsed; if (!s.args.op) s.args.op = s.op;
            toastHost('步骤 ' + (idx + 1) + ' 参数已更新', true);
          } catch (e) { toastHost('JSON 无效：' + e.message, false); return; }
          ta.classList.add('hz-hidden'); editBtn.textContent = '编辑';
        }
      });
      var skipBtn = btn(s.skip ? '恢复' : '跳过', 'mini', function () {
        s.skip = !s.skip; if (s.skip) s.status = 'skipped';
        renderPlan(r, plan);
      });
      hd.appendChild(editBtn); hd.appendChild(skipBtn);
      card.appendChild(hd);
      card.appendChild(el('div', 'hz-t1', '验证：' + ((s.verify && s.verify.type) || '-') + (s.op ? ' · ' + s.op : '')));
      var ta = el('textarea', 'hz-step-args hz-hidden');
      ta.value = JSON.stringify(s.args || {}, null, 2);
      card.appendChild(ta);
      box.appendChild(card);
    });
    var act = el('div', 'hz-actions');
    act.appendChild(btn('确认并执行计划', 'pri', function () { runPlan(true); }));
    box.appendChild(act);
    var note = el('div', 'hz-t1', '说明：键盘/鼠标事件一旦发送不可撤回；窗口/音量/剪贴板可再次操作回退。');
    box.appendChild(note);
  }
  function runPlan() {
    if (!S.plan || !S.plan.steps || !S.plan.steps.length) { toastHost('请先生成计划'); return; }
    var useLlm = !!($('hzUseLlm') && $('hzUseLlm').checked);
    var steps = S.plan.steps.map(function (s) {
      var o = { title: s.title, op: s.op, args: s.args, skip: !!s.skip };
      if (s.verify) o.verify = s.verify;
      return o;
    });
    callHost('host.run', { goal: S.plan.goal || S.planGoal, plan: { goal: S.plan.goal || S.planGoal, steps: steps }, use_llm: useLlm, sync: false }, 60000).then(function (r) {
      if (!r) { toastHost('执行请求失败'); return; }
      var tid = r.result && r.result.task_id;
      if (tid) {
        S.activeTask = tid; pollActiveTask(true);
        if (r.need_confirm || (r.result && r.result.needs_confirm)) toastHost('任务含高风险步骤，请在当前任务中确认', false);
        else if (r.ok) toastHost('任务已提交执行', true);
        else toastHost('任务提交失败：' + (r.message || ''), false);
      } else {
        toastHost('执行失败：' + ((r && r.message) || ''), false);
      }
    }).catch(function (e) { toastHost('执行请求失败：' + e.message, false); });
  }
  function pollActiveTask(forceDetail) {
    if (!S.activeTask) return;
    callHost('host.task.status', { task_id: S.activeTask }).then(function (r) {
      if (!r || !r.ok) return;
      var res = r.result || {};
      S.activeTaskData = res;
      renderActiveTask(res);
      var st = res.status || (res.task && res.task.status);
      if (st !== 'queued' && st !== 'running' && st !== 'paused' && st !== 'awaiting_confirm') {
        /* 终态：加载完整详情与证据 */
        loadActiveDetail();
      }
      if (st === 'awaiting_confirm') { /* 保持轮询以获知外部确认 */ }
    }).catch(function () {});
    if (forceDetail) loadActiveDetail();
  }
  function loadActiveDetail() {
    if (!S.activeTask) return;
    callHost('host.task.get', { task_id: S.activeTask }).then(function (r) {
      if (!r || !r.ok) return;
      var res = r.result || {};
      S.activeTaskData = res;
      renderActiveTask(res);
    }).catch(function () {});
  }
  function renderActiveTask(res) {
    var box = $('hzActiveBox');
    if (!box) return;
    box.innerHTML = '';
    var task = res.task || (res.result && res.result.detail && res.result.detail.task) || {};
    var steps = res.steps || (res.result && res.result.detail && res.result.detail.steps) || [];
    var tid = task.id || S.activeTask;
    var status = task.status || res.status || '';
    var head = el('div', 'hz-row');
    head.appendChild(el('span', 'hz-mono', tid || ''));
    head.appendChild(statusBadge(status));
    if (task.planner) head.appendChild(el('span', 'hz-chipg', '规划:' + task.planner));
    if (task.risk) head.appendChild(riskBadge(task.risk));
    box.appendChild(head);
    if (task.goal || S.planGoal) box.appendChild(el('div', 'hz-t1', '目标：' + (task.goal || S.planGoal)));
    var total = task.steps_total || steps.length || 0, done = task.steps_done || 0;
    var pr = el('div', 'hz-progress'); var pi = el('i'); pi.style.width = (total ? Math.round(done * 100 / total) : 0) + '%'; pr.appendChild(pi);
    box.appendChild(pr);
    box.appendChild(el('div', 'hz-t1', '进度 ' + done + '/' + total + (task.duration_ms ? ' · ' + task.duration_ms + 'ms' : '') + (task.error ? ' · ' + task.error : '')));
    var row = el('div', 'hz-actions');
    if (status === 'awaiting_confirm') {
      row.appendChild(btn('确认执行', 'pri', function () {
        callHost('host.task.confirm', { task_id: tid, approve: true, sync: false }).then(function (rr) {
          if (rr && rr.ok) { toastHost('已确认，继续执行', true); pollActiveTask(true); }
          else toastHost('确认失败：' + ((rr && rr.message) || ''), false);
        }).catch(function (e) { toastHost('确认失败：' + e.message, false); });
      }));
      row.appendChild(btn('拒绝', 'danger', function () {
        callHost('host.task.confirm', { task_id: tid, approve: false }).then(function (rr) {
          toastHost((rr && rr.message) || '已拒绝', !!(rr && rr.ok)); pollActiveTask(true);
        }).catch(function (e) { toastHost('拒绝失败：' + e.message, false); });
      }));
    }
    if (status === 'running' || status === 'queued') {
      row.appendChild(btn('暂停', '', function () { taskOp('host.task.pause', tid); }));
      row.appendChild(btn('取消', '', function () { taskOp('host.task.cancel', tid); }));
    }
    if (status === 'paused') row.appendChild(btn('恢复', '', function () { taskOp('host.task.resume', tid); }));
    if (status === 'failed' || status === 'canceled') row.appendChild(btn('重试失败步骤', '', function () { taskOp('host.task.retry', tid); }));
    row.appendChild(btn('刷新详情', '', function () { loadActiveDetail(); }));
    box.appendChild(row);
    /* 步骤卡 */
    steps.forEach(function (s, idx) {
      var st = s.status || 'pending';
      var card = el('div', 'hz-step ' + st);
      var hd = el('div', 'hz-step-head');
      hd.appendChild(el('span', 'hz-step-num', s.idx || (idx + 1)));
      hd.appendChild(el('span', 'hz-step-title', s.title || s.op || ''));
      if (s.op) hd.appendChild(el('span', 'hz-chipg', s.op));
      hd.appendChild(statusBadge(st));
      if (s.risk) hd.appendChild(riskBadge(s.risk));
      if (s.attempts > 1) hd.appendChild(el('span', 'hz-chipg', '尝试 ' + s.attempts));
      card.appendChild(hd);
      var vf = (s.evidence && s.evidence.step_verify) || null;
      if (vf) card.appendChild(el('div', 'hz-t1', '验证：' + (vf.ok ? '通过' : '未通过') + ' · ' + (vf.detail || '')));
      var ev = s.evidence || {};
      if (ev.diff_percent != null) card.appendChild(el('div', 'hz-t1', '前后差异：' + ev.diff_percent + '%'));
      if (s.error) card.appendChild(el('div', 'hz-err', '错误：' + s.error));
      if (s.error && needsInputAuth(s.error)) {
        var hb3 = authHintButton();
        if (hb3) card.appendChild(hb3);
      }
      if (s.result && s.result.message && s.op === 'open_latest') card.appendChild(el('div', 'hz-t1', s.result.message));
      /* 证据缩略图 */
      var shots = [];
      if (ev.before && ev.before.shot && ev.before.shot.id) shots.push({ id: ev.before.shot.id, label: '操作前' });
      if (ev.after && ev.after.shot && ev.after.shot.id) shots.push({ id: ev.after.shot.id, label: '操作后' });
      (ev.shots || []).forEach(function (sh) { if (sh && sh.id) shots.push({ id: sh.id, label: sh.kind || '截图' }); });
      if (shots.length) {
        var tw = el('div', 'hz-thumbs');
        var seen = {};
        shots.slice(0, 4).forEach(function (sh) {
          if (seen[sh.id]) return; seen[sh.id] = 1;
          var w = el('div');
          var l = el('div', 'hz-thumb-l', sh.label); w.appendChild(l);
          var im = el('img', 'hz-thumb'); im.dataset.shot = sh.id; im.alt = sh.label;
          im.onclick = function () { openShotPreview(sh.id, im); };
          w.appendChild(im);
          tw.appendChild(w);
          loadThumb(sh.id, im);
        });
        card.appendChild(tw);
      }
      box.appendChild(card);
    });
  }
  function taskOp(name, tid, extra) {
    var a = mergeArgs({ task_id: tid }, extra || {});
    callHost(name, a).then(function (r) {
      toastHost((r && r.message) || '已提交', !!(r && r.ok));
      pollActiveTask(true);
    }).catch(function (e) { toastHost('操作失败：' + e.message, false); });
  }
  function loadThumb(shotId, imgEl) {
    if (!shotId || !imgEl) return;
    var cache = S.shotsCache[shotId];
    if (cache) { imgEl.src = cache; return; }
    callHost('host.shot', { id: shotId, thumb: true }, 30000).then(function (r) {
      if (r && r.ok && r.result && r.result.base64) {
        var url = 'data:' + (r.result.mime || 'image/png') + ';base64,' + r.result.base64;
        S.shotsCache[shotId] = url; imgEl.src = url;
      }
    }).catch(function () {});
  }
  function openShotPreview(shotId, imgEl) {
    if (imgEl && imgEl.src && imgEl.dataset.full === '1') {
      /* 点击已加载缩略图：尝试加载原图并新窗口显示 */
      callHost('host.shot', { id: shotId, thumb: false }, 30000).then(function (r) {
        if (r && r.ok && r.result && r.result.base64) {
          var w = window.open('', '_blank');
          if (w) {
            w.document.title = '犀照截图';
            var i = w.document.createElement('img');
            i.src = 'data:' + (r.result.mime || 'image/png') + ';base64,' + r.result.base64;
            i.style.maxWidth = '100%'; w.document.body.style.margin = '0'; w.document.body.appendChild(i);
          } else toastHost('弹窗被拦截');
        }
      }).catch(function () {});
    }
  }

  /* 语音输入（复用现有 ASR 命令 'asr'） */
  var rec = null, recStopping = false;
  function toggleGoalVoice() {
    if (rec) { stopGoalRec(true); return; }
    if (!navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) { toastHost('当前环境不支持麦克风录音', false); return; }
    navigator.mediaDevices.getUserMedia({ audio: { channelCount: 1, echoCancellation: true, noiseSuppression: true, autoGainControl: true } }).then(function (stream) {
      var AC = root.AudioContext || root.webkitAudioContext;
      if (!AC) { stream.getTracks().forEach(function (t) { t.stop(); }); toastHost('不支持音频采集', false); return; }
      var ctx = new AC();
      var src = ctx.createMediaStreamSource(stream);
      var node = ctx.createScriptProcessor(4096, 1, 1);
      rec = { stream: stream, ctx: ctx, src: src, node: node, chunks: [], hasSpeech: false, lastLoud: 0, start: performance.now(), sr: ctx.sampleRate };
      recStopping = false;
      node.onaudioprocess = function (ev) {
        if (!rec) return;
        var d = ev.inputBuffer.getChannelData(0);
        var cp = new Float32Array(d.length); cp.set(d); rec.chunks.push(cp);
        var sum = 0; for (var i = 0; i < d.length; i++) sum += d[i] * d[i];
        var rms = Math.sqrt(sum / d.length), now = performance.now();
        if (rms > 0.012) { rec.hasSpeech = true; rec.lastLoud = now; }
        if (rec.hasSpeech && rec.lastLoud && now - rec.lastLoud > 950 && rec.chunks.length > 8) stopGoalRec(true);
        else if (now - rec.start > 12000) stopGoalRec(true);
      };
      src.connect(node); node.connect(ctx.destination);
      var st = $('hzGoalVoiceState'); if (st) st.textContent = '正在聆听，请说出目标（停顿自动结束）…';
    }).catch(function (e) { toastHost('无法开启麦克风：' + (e && e.message ? e.message : e), false); });
  }
  function stopGoalRec(submit) {
    if (!rec || recStopping) return;
    recStopping = true;
    var st = rec; rec = null;
    try { st.node.disconnect(); } catch (e) {}
    try { st.src.disconnect(); } catch (e2) {}
    try { st.stream.getTracks().forEach(function (t) { t.stop(); }); } catch (e3) {}
    try { st.ctx.close(); } catch (e4) {}
    var lab = $('hzGoalVoiceState');
    if (!submit) { if (lab) lab.textContent = '已取消语音输入'; return; }
    if (!st.hasSpeech) { if (lab) lab.textContent = '未检测到清晰语音'; toastHost('未检测到清晰语音', false); return; }
    var total = 0; st.chunks.forEach(function (c) { total += c.length; });
    if (total < 1600) { if (lab) lab.textContent = '录音太短'; return; }
    var merged = new Float32Array(total), off = 0;
    st.chunks.forEach(function (c) { merged.set(c, off); off += c.length; });
    var pcm16 = resample16k(merged, st.sr);
    var wav = encodeWav(pcm16);
    var b64 = b64Buf(wav);
    if (lab) lab.textContent = '正在识别语音…';
    var done = function (txt) {
      txt = String(txt || '').trim();
      if (!txt || txt.indexOf('ERR') === 0) { if (lab) lab.textContent = '语音识别失败：' + (txt || '无结果'); toastHost('语音识别失败', false); return; }
      var ta = $('hzGoal'); if (ta) ta.value = txt;
      if (lab) lab.textContent = '已识别：' + txt;
      toastHost('语音已转写，可生成计划', true);
    };
    try {
      if (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function') {
        Promise.resolve(bridge.call('asr', b64)).then(function (raw) {
          var t = String(raw == null ? '' : raw).trim();
          if (t && t.indexOf('ERR') !== 0) { done(t); return; }
          /* 回退 HTTP /voice/asr（失败时如实报错，不把后端错误信息当识别文本） */
          fetch((window.__xzApiBase || 'http://127.0.0.1:8766') + '/voice/asr', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ audio: b64 }) })
            .then(function (r) {
              return r.text().then(function (tx) {
                var j = null; try { j = JSON.parse(tx); } catch (e) { j = null; }
                if (!r.ok || !j || j.ok === false) { done('ERR: ' + ((j && (j.message || j.error)) || ('HTTP ' + r.status))); return; }
                done(j.text || '');
              });
            }).catch(function (e2) { done('ERR: ' + ((e2 && e2.message) || '语音识别服务不可达')); });
        }).catch(function (e) { done('ERR: ' + e.message); });
      } else done('ERR: 未连接本机语音服务');
    } catch (e) { done('ERR: ' + e.message); }
  }
  function resample16k(input, inRate) {
    if (!inRate || inRate === 16000) return input;
    var ratio = inRate / 16000;
    var outLen = Math.max(1, Math.floor(input.length / ratio));
    var out = new Float32Array(outLen);
    for (var i = 0; i < outLen; i++) {
      var pos = i * ratio, i0 = Math.floor(pos), i1 = Math.min(input.length - 1, i0 + 1), f = pos - i0;
      out[i] = input[i0] * (1 - f) + input[i1] * f;
    }
    return out;
  }
  function encodeWav(pcm) {
    var buf = new ArrayBuffer(44 + pcm.length * 2);
    var dv = new DataView(buf);
    function ws(o, s) { for (var i = 0; i < s.length; i++) dv.setUint8(o + i, s.charCodeAt(i)); }
    ws(0, 'RIFF'); dv.setUint32(4, 36 + pcm.length * 2, true); ws(8, 'WAVE'); ws(12, 'fmt ');
    dv.setUint32(16, 16, true); dv.setUint16(20, 1, true); dv.setUint16(22, 1, true);
    dv.setUint32(24, 16000, true); dv.setUint32(28, 32000, true); dv.setUint16(32, 2, true); dv.setUint16(34, 16, true);
    ws(36, 'data'); dv.setUint32(40, pcm.length * 2, true);
    var o = 44;
    for (var i = 0; i < pcm.length; i++) {
      var s = Math.max(-1, Math.min(1, pcm[i]));
      dv.setInt16(o, s < 0 ? s * 0x8000 : s * 0x7FFF, true); o += 2;
    }
    return buf;
  }
  function b64Buf(buf) {
    var b = new Uint8Array(buf), s = '';
    for (var i = 0; i < b.length; i += 0x8000) s += String.fromCharCode.apply(null, b.subarray(i, i + 0x8000));
    return btoa(s);
  }

  /* ---------------- 历史/审计面板 ---------------- */
  function buildHistPane() {
    var p = $('hzPaneHist');
    p.innerHTML = '';
    var sec = el('div', 'hz-sec');
    var h = el('h4', '', '历史任务'); h.appendChild(btn('刷新', 'mini', loadHistory));
    sec.appendChild(h);
    var list = el('div'); list.id = 'hzHistList';
    list.appendChild(el('div', 'hz-t1', '加载中…'));
    sec.appendChild(list);
    p.appendChild(sec);
    var secD = el('div', 'hz-sec');
    secD.appendChild(el('h4', '', '任务详情 / 重放'));
    var det = el('div'); det.id = 'hzHistDetail';
    det.appendChild(el('div', 'hz-t1', '点击上方任务查看步骤、证据与重放。'));
    secD.appendChild(det);
    p.appendChild(secD);
    var secA = el('div', 'hz-sec');
    var ha = el('h4', '', '宿主审计');
    var hb = el('div', 'hz-actions'); hb.style.margin = '0 0 6px';
    hb.appendChild(btn('刷新审计', 'mini', loadAudit));
    hb.appendChild(btn('导出任务与审计 JSON', 'mini', doExport));
    ha.appendChild(hb);
    secA.appendChild(ha);
    var al = el('div', 'hz-log'); al.id = 'hzAuditList'; al.textContent = '点击刷新加载';
    secA.appendChild(al);
    p.appendChild(secA);
    var secNote = el('div', 'hz-sec');
    secNote.appendChild(el('h4', '', '权限模式说明'));
    var pn = el('div', 'hz-t1'); pn.id = 'hzPermNote'; pn.textContent = '只读=仅感知/查询；标准=安全操作自动+高风险确认；完全=管理员（更多 Shell/路径能力，破坏性操作仍需确认，黑名单永久拒绝）。viewer 强制只读，operator 最高标准。';
    secNote.appendChild(pn);
    p.appendChild(secNote);
  }
  function loadHistory() {
    callHost('host.task.list', { limit: 30 }).then(function (r) {
      var box = $('hzHistList');
      if (!box) return;
      box.innerHTML = '';
      var tasks = (r && r.ok && r.result && r.result.tasks) || [];
      S.history = tasks;
      if (!tasks.length) { box.appendChild(el('div', 'hz-t1', '暂无宿主任务记录')); return; }
      tasks.forEach(function (t) {
        var card = el('div', 'hz-item'); card.style.cursor = 'pointer';
        card.appendChild(el('span', 'hz-mono', t.id.slice(0, 14)));
        var mid = el('span', 't', t.goal || t.title || '');
        mid.title = t.goal || '';
        card.appendChild(mid);
        card.appendChild(statusBadge(t.status));
        card.appendChild(el('span', 's', t.steps_done + '/' + t.steps_total + ' · ' + (t.created_at || '').slice(5, 16)));
        card.onclick = function () { loadHistDetail(t.id); };
        box.appendChild(card);
      });
    }).catch(function () {});
  }
  function loadHistDetail(tid) {
    var det = $('hzHistDetail');
    if (!det) return;
    det.innerHTML = '<div class="hz-t1">加载中…</div>';
    callHost('host.task.get', { task_id: tid }).then(function (r) {
      if (!r || !r.ok) { det.innerHTML = ''; var de = document.createElement('div'); de.className = 'hz-err'; de.textContent = '读取失败：' + ((r && r.message) || ''); det.appendChild(de); return; }
      var res = r.result || {};
      S.histDetail = res;
      renderHistDetail(res);
    }).catch(function (e) { det.innerHTML = ''; var de2 = document.createElement('div'); de2.className = 'hz-err'; de2.textContent = '读取失败：' + ((e && e.message) || e); det.appendChild(de2); });
  }
  function renderHistDetail(res) {
    var det = $('hzHistDetail');
    if (!det) return;
    det.innerHTML = '';
    var task = res.task || {};
    var steps = res.steps || [];
    var head = el('div', 'hz-row');
    head.appendChild(el('span', 'hz-mono', task.id || ''));
    head.appendChild(statusBadge(task.status));
    if (task.risk) head.appendChild(riskBadge(task.risk));
    if (task.planner) head.appendChild(el('span', 'hz-chipg', '规划:' + task.planner));
    det.appendChild(head);
    det.appendChild(el('div', 'hz-t1', '目标：' + (task.goal || '')));
    det.appendChild(el('div', 'hz-t1', '创建 ' + (task.created_at || '') + ' · 耗时 ' + (task.duration_ms || 0) + 'ms · 权限 ' + (task.permission || '') + ' · 操作人 ' + (task.actor || '') + (task.error ? ' · 错误：' + task.error : '')));
    var row = el('div', 'hz-actions');
    if (task.status === 'awaiting_confirm' || task.status === 'planned') {
      row.appendChild(btn('确认执行', 'pri', function () { callHost('host.task.confirm', { task_id: task.id, approve: true }).then(function (rr) { toastHost((rr && rr.message) || '', !!(rr && rr.ok)); S.activeTask = task.id; pollActiveTask(true); }); }));
    }
    row.appendChild(btn('重放记录（仅展示）', '', function () { callHost('host.task.replay', { task_id: task.id }).then(function () { toastHost('已展示记录（重放不执行）', true); }); }));
    row.appendChild(btn('重新执行', '', function () {
      callHost('host.task.rerun', { task_id: task.id }).then(function (rr) {
        if (rr && rr.ok) { toastHost('已创建重跑任务 ' + ((rr.result && rr.result.task_id) || ''), true); loadHistory(); }
        else toastHost('重跑失败：' + ((rr && rr.message) || ''), false);
      }).catch(function (e) { toastHost('重跑失败：' + e.message, false); });
    }));
    if (task.status !== 'running' && task.status !== 'queued') row.appendChild(btn('删除任务', 'danger', function () {
      callHost('host.task.delete', { task_id: task.id }).then(function (rr) { toastHost((rr && rr.message) || '', !!(rr && rr.ok)); loadHistory(); det.innerHTML = ''; });
    }));
    det.appendChild(row);
    steps.forEach(function (s, idx) {
      var card = el('div', 'hz-step ' + (s.status || ''));
      var hd = el('div', 'hz-step-head');
      hd.appendChild(el('span', 'hz-step-num', s.idx || (idx + 1)));
      hd.appendChild(el('span', 'hz-step-title', s.title || s.op || ''));
      if (s.op) hd.appendChild(el('span', 'hz-chipg', s.op));
      hd.appendChild(statusBadge(s.status));
      if (s.risk) hd.appendChild(riskBadge(s.risk));
      if (s.duration_ms != null) hd.appendChild(el('span', 'hz-t1', s.duration_ms + 'ms'));
      card.appendChild(hd);
      if (s.error) card.appendChild(el('div', 'hz-err', s.error));
      if (s.error && needsInputAuth(s.error)) {
        var hb2 = authHintButton();
        if (hb2) card.appendChild(hb2);
      }
      var ev = s.evidence || {};
      if (ev.step_verify) card.appendChild(el('div', 'hz-t1', '验证 ' + (ev.step_verify.ok ? '通过' : '未通过') + ' · ' + (ev.step_verify.detail || '')));
      if (ev.diff_percent != null) card.appendChild(el('div', 'hz-t1', '前后差异：' + ev.diff_percent + '%'));
      var shots = [];
      if (ev.before && ev.before.shot && ev.before.shot.id) shots.push({ id: ev.before.shot.id, label: '操作前' });
      if (ev.after && ev.after.shot && ev.after.shot.id) shots.push({ id: ev.after.shot.id, label: '操作后' });
      (ev.shots || []).forEach(function (sh) { if (sh && sh.id) shots.push({ id: sh.id, label: sh.kind || '截图' }); });
      if (shots.length) {
        var tw = el('div', 'hz-thumbs'); var seen = {};
        shots.slice(0, 4).forEach(function (sh) {
          if (seen[sh.id]) return; seen[sh.id] = 1;
          var w = el('div'); w.appendChild(el('div', 'hz-thumb-l', sh.label));
          var im = el('img', 'hz-thumb'); im.onclick = function () { openShotPreview(sh.id, im); };
          w.appendChild(im); tw.appendChild(w); loadThumb(sh.id, im);
        });
        card.appendChild(tw);
      }
      if (s.args && s.args.op === 'screenshot') {
        var sp = s.result && s.result.shot && s.result.shot.path;
        if (sp) card.appendChild(el('div', 'hz-t1', '截图：' + sp));
      }
      det.appendChild(card);
    });
  }
  function loadAudit() {
    callHost('host.audit', { limit: 40 }).then(function (r) {
      var box = $('hzAuditList');
      if (!box) return;
      if (!r || !r.ok) { box.textContent = '审计读取失败'; return; }
      var ev = (r.result && r.result.events) || [];
      S.audit = ev;
      if (!ev.length) { box.textContent = '暂无宿主审计记录'; return; }
      box.innerHTML = '';
      ev.forEach(function (e) {
        var line = el('div', 'hz-item');
        line.appendChild(el('span', 's', (e.at || '').slice(11)));
        line.appendChild(el('span', 'hz-mono', e.action + (e.op ? ':' + e.op : '')));
        line.appendChild(el('span', 't', (e.actor || '') + ' ' + (e.code || '') + ' · ' + (e.result || e.params || '')));
        line.appendChild(el('span', 's', e.risk || ''));
        box.appendChild(line);
      });
    }).catch(function () {});
  }
  function doExport() {
    callHost('host.export', { limit: 50 }).then(function (r) {
      if (r && r.ok) toastHost('已导出：' + ((r.result && r.result.path) || ''), true);
      else toastHost('导出失败：' + ((r && r.message) || ''), false);
    }).catch(function (e) { toastHost('导出失败：' + e.message, false); });
  }

  /* ---------------- 监控面板 ---------------- */
  function buildWatchPane() {
    var p = $('hzPaneWatch');
    p.innerHTML = '';
    var secNew = el('div', 'hz-sec');
    secNew.appendChild(el('h4', '', '新建主动监控'));
    var r1 = el('div', 'hz-row');
    var kind = el('select'); kind.id = 'hzWatchKind';
    [['resource', '资源异常'], ['window', '窗口出现/消失'], ['file', '文件变化'], ['reminder', '定时提醒']].forEach(function (k) {
      var o = el('option', '', k[1]); o.value = k[0]; kind.appendChild(o);
    });
    r1.appendChild(kind);
    var wn = el('input'); wn.id = 'hzWatchName'; wn.placeholder = '名称（可选）'; r1.appendChild(wn);
    secNew.appendChild(r1);
    var cfgBox = el('div'); cfgBox.id = 'hzWatchCfg';
    secNew.appendChild(cfgBox);
    function renderWatchCfg() {
      cfgBox.innerHTML = '';
      var k = kind.value;
      if (k === 'resource') {
        var r = el('div', 'hz-row');
        r.appendChild(el('label', '', 'CPU> %')); var a = el('input', 'n'); a.id = 'hzWCpu'; a.type = 'number'; a.value = '85'; r.appendChild(a);
        r.appendChild(el('label', '', '内存> %')); var b = el('input', 'n'); b.id = 'hzWMem'; b.type = 'number'; b.value = '90'; r.appendChild(b);
        r.appendChild(el('label', '', '磁盘< MB')); var c = el('input', 'n'); c.id = 'hzWDisk'; c.type = 'number'; c.value = '512'; r.appendChild(c);
        cfgBox.appendChild(r);
      } else if (k === 'window') {
        var r = el('div', 'hz-row');
        var t = el('input'); t.id = 'hzWWinTitle'; t.placeholder = '窗口标题包含'; r.appendChild(t);
        var pr = el('input'); pr.id = 'hzWWinProc'; pr.placeholder = '进程名包含（如 notepad）'; r.appendChild(pr);
        var sel = el('select'); sel.id = 'hzWWinPresent';
        var o1 = el('option', '', '出现时提醒'); o1.value = '1'; var o2 = el('option', '', '消失时提醒'); o2.value = '0';
        sel.appendChild(o1); sel.appendChild(o2); r.appendChild(sel);
        cfgBox.appendChild(r);
      } else if (k === 'file') {
        var r = el('div', 'hz-row');
        var d = el('input'); d.id = 'hzWFileDir'; d.placeholder = '监控目录（需在允许目录范围，如桌面/文档/下载/图片）'; r.appendChild(d);
        cfgBox.appendChild(r);
      } else {
        var r = el('div', 'hz-row');
        var tx = el('input'); tx.id = 'hzWRemText'; tx.placeholder = '提醒内容'; r.appendChild(tx);
        var at = el('input'); at.id = 'hzWRemAt'; at.placeholder = '时间 YYYY-MM-DD HH:MM:SS（可空）'; r.appendChild(at);
        var ev = el('input', 'n'); ev.id = 'hzWRemEvery'; ev.type = 'number'; ev.placeholder = '间隔秒'; r.appendChild(ev);
        cfgBox.appendChild(r);
      }
      var ri = el('div', 'hz-row');
      var iv = el('input', 'n'); iv.id = 'hzWInterval'; iv.type = 'number'; iv.value = '30'; ri.appendChild(el('label', '', '检查间隔秒'));
      ri.appendChild(iv);
      var cd = el('input', 'n'); cd.id = 'hzWCooldown'; cd.type = 'number'; cd.value = '120'; ri.appendChild(el('label', '', '冷却秒'));
      ri.appendChild(cd);
      cfgBox.appendChild(ri);
    }
    kind.onchange = renderWatchCfg;
    renderWatchCfg();
    var act = el('div', 'hz-actions');
    act.appendChild(btn('保存监控', 'pri', function () {
      var a = { kind: kind.value, name: wn.value.trim(), interval_s: parseInt(($('hzWInterval') || {}).value || '30', 10), cooldown_s: parseInt(($('hzWCooldown') || {}).value || '120', 10), config: {}, enabled: true };
      var k = kind.value;
      if (k === 'resource') {
        a.config.cpu_gt = parseFloat(($('hzWCpu') || {}).value || '0') || 0;
        a.config.mem_percent_gt = parseFloat(($('hzWMem') || {}).value || '0') || 0;
        a.config.disk_free_mb_lt = parseFloat(($('hzWDisk') || {}).value || '0') || 0;
      } else if (k === 'window') {
        a.config.title = ($('hzWWinTitle') || {}).value || '';
        a.config.process = ($('hzWWinProc') || {}).value || '';
        a.config.present = (($('hzWWinPresent') || {}).value || '1') === '1';
        if (!a.config.title && !a.config.process) { toastHost('请填写窗口标题或进程名'); return; }
      } else if (k === 'file') {
        a.config.dir = ($('hzWFileDir') || {}).value || '';
        a.config.event = 'new';
        if (!a.config.dir) { toastHost('请填写监控目录'); return; }
      } else {
        a.config.text = ($('hzWRemText') || {}).value || '提醒';
        a.config.at = ($('hzWRemAt') || {}).value || '';
        var evv = parseInt(($('hzWRemEvery') || {}).value || '0', 10);
        if (evv >= 5) a.config.every_s = evv;
        if (!a.config.at && evv < 5) { toastHost('请填写提醒时间或间隔秒（>=5）'); return; }
      }
      callHost('host.watch.set', a).then(function (r) {
        if (r && r.ok) { toastHost('监控已保存', true); loadWatches(); }
        else toastHost('保存失败：' + ((r && r.message) || ''), false);
      }).catch(function (e) { toastHost('保存失败：' + e.message, false); });
    }));
    secNew.appendChild(act);
    p.appendChild(secNew);

    var secList = el('div', 'hz-sec');
    var hl = el('h4', '', '监控项'); hl.appendChild(btn('刷新', 'mini', function () { loadWatches(); loadWatchEvents(); }));
    secList.appendChild(hl);
    var wl = el('div'); wl.id = 'hzWatchList'; wl.appendChild(el('div', 'hz-t1', '加载中…'));
    secList.appendChild(wl);
    p.appendChild(secList);

    var secEv = el('div', 'hz-sec');
    secEv.appendChild(el('h4', '', '监控事件（防刷屏：状态变化 + 冷却）'));
    var evl = el('div', 'hz-list'); evl.id = 'hzWatchEvents'; evl.appendChild(el('div', 'hz-t1', '暂无事件'));
    secEv.appendChild(evl);
    p.appendChild(secEv);
  }
  function loadWatches() {
    callHost('host.watch.list', {}).then(function (r) {
      var box = $('hzWatchList');
      if (!box) return;
      box.innerHTML = '';
      var ws = (r && r.ok && r.result && r.result.watches) || [];
      S.watches = ws;
      if (!ws.length) { box.appendChild(el('div', 'hz-t1', '暂无监控项')); return; }
      ws.forEach(function (w) {
        var it = el('div', 'hz-item');
        var t = el('span', 't', (w.name || w.kind) + ' · ' + w.kind + ' · ' + JSON.stringify(w.config || {}));
        t.title = t.textContent;
        it.appendChild(t);
        it.appendChild(el('span', 's', (w.enabled ? '启用' : '停用') + ' · ' + w.interval_s + 's'));
        it.appendChild(btn('停用/启用', 'mini', function () {
          var cfg = mergeArgs({}, w.config || {});
          callHost('host.watch.set', { id: w.id, name: w.name, kind: w.kind, config: cfg, enabled: !w.enabled, interval_s: w.interval_s, cooldown_s: w.cooldown_s })
            .then(function (rr) { toastHost((rr && rr.message) || '', !!(rr && rr.ok)); loadWatches(); });
        }));
        it.appendChild(btn('删除', 'mini', function () {
          callHost('host.watch.delete', { id: w.id }).then(function (rr) { toastHost((rr && rr.message) || '', !!(rr && rr.ok)); loadWatches(); });
        }));
        box.appendChild(it);
      });
    }).catch(function () {});
  }
  function loadWatchEvents() {
    callHost('host.watch.events', { limit: 20 }).then(function (r) {
      var box = $('hzWatchEvents');
      if (!box) return;
      box.innerHTML = '';
      var evs = (r && r.ok && r.result && r.result.events) || [];
      S.watchEvents = evs;
      if (!evs.length) { box.appendChild(el('div', 'hz-t1', '暂无监控事件')); return; }
      evs.forEach(function (e) {
        var it = el('div', 'hz-item');
        it.appendChild(el('span', 's', (e.at || '').slice(5, 19)));
        it.appendChild(el('span', 't', (e.title || '') + ' · ' + (e.detail || '')));
        box.appendChild(it);
      });
    }).catch(function () {});
  }

  /* ---------------- 标题栏按钮 / 命令面板 / 初始化 ---------------- */
  function addChip() {
    if ($('btnHostPanel')) return;
    var anchor = $('btnScene3DTop');
    var b = el('button', 'chip hz-chip', '主机');
    b.id = 'btnHostPanel'; b.title = '宿主电脑感知与操控（Ctrl+K 可搜索「主机操控」）';
    b.type = 'button';
    b.onclick = function (ev) { ev.stopPropagation(); togglePanel(); };
    if (anchor && anchor.parentNode) anchor.parentNode.insertBefore(b, anchor);
    else {
      var tb = document.querySelector('.titlebar .win-actions');
      if (tb && tb.parentNode) tb.parentNode.insertBefore(b, tb);
    }
  }
  function registerCommands() {
    try {
      if (root.XZCmd && typeof root.XZCmd.register === 'function') {
        root.XZCmd.register({
          id: 'host.panel', title: '主机操控面板', group: '主机操控',
          aliases: ['主机', '主机操控', '宿主', '宿主感知', '桌面操控', '电脑操控', '打开主机', '主机面板', '屏幕截图'],
          keywords: ['host', 'screen', 'desktop', 'window', 'sense', 'act'],
          perm: 'navigate', example: '打开主机操控',
          run: function () { openPanel(); return { ok: true, reply: '已打开主机操控面板（感知快照 / 任务规划 / 历史 / 监控）。' }; }
        });
        root.XZCmd.register({
          id: 'host.snapshot.get', title: '主机感知快照', group: '主机操控',
          aliases: ['主机快照', '感知快照', '宿主快照', '电脑快照'],
          keywords: ['snapshot', 'sense', 'host'],
          perm: 'navigate', example: '主机快照',
          run: function () { openPanel(); switchTab('snap'); loadSnapshot(true); return '正在刷新宿主感知快照。'; }
        });
      }
    } catch (e) {}
  }
  function boot() {
    injectStyle();
    addChip();
    registerCommands();
    root.XZHost = {
      open: openPanel, close: closePanel, toggle: togglePanel,
      api: callHost, state: S,
      act: doAct,
      refresh: function () { refreshStatus(true); refreshCurrentTab(true); },
      switchTab: switchTab
    };
  }
  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', boot);
  else boot();
})();
