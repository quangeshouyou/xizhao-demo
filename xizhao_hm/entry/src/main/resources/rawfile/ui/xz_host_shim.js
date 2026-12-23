/* 犀照鸿蒙 ArkWeb 宿主桥注入脚本（文档开始阶段注入，早于页面任何脚本执行）。
 * 与 Windows 版 WebView2 宿主（c_app/webui.cpp）等价：
 * 1) 定义 window.chrome.webview.postMessage，将制表符分隔的 [id, cmd, a1, a2] 交给 ArkTS 原生桥，
 *    后端命令结果由宿主异步调用 window.__xzResolve(id, payload) 回传。
 * 2) 包装 window.fetch / XMLHttpRequest，为本机 876x 后端请求自动附加 X-Sync-Token
 *    （令牌由 ArkTS 经 NAPI 调用 XzGetSyncToken 读取，等价于桌面端 TokenHeaderHandler）。
 */
(function () {
  'use strict';
  if (window.__xzHostShimInstalled) return;
  window.__xzHostShimInstalled = true;

  var NATIVE_NAME = 'xzNative';

  function nativeProxy() {
    try { return window[NATIVE_NAME]; } catch (e) { return undefined; }
  }

  /* 异步回调到页面：与 WebView2 的异步消息语义保持一致 */
  function resolveLater(id, payload) {
    setTimeout(function () {
      try {
        if (typeof window.__xzResolve === 'function') window.__xzResolve(String(id), payload);
      } catch (e) {}
    }, 0);
  }

  /* ---------- 宿主消息桥 ---------- */
  var listeners = [];
  var webview = {
    postMessage: function (message) {
      var s = message == null ? '' : String(message);
      var t1 = s.indexOf('\t');
      if (t1 < 0) { resolveLater(s, ''); return; }
      var id = s.substring(0, t1);
      var t2 = s.indexOf('\t', t1 + 1);
      var cmd = t2 < 0 ? s.substring(t1 + 1) : s.substring(t1 + 1, t2);
      var a1 = '';
      var a2 = '';
      if (t2 >= 0) {
        var t3 = s.indexOf('\t', t2 + 1);
        a1 = t3 < 0 ? s.substring(t2 + 1) : s.substring(t2 + 1, t3);
        if (t3 >= 0) a2 = s.substring(t3 + 1);
      }
      /* 宿主操控（host.*）：拦截并路由到 ArkTS 原生桥 xzNative.hostCall，
       * 支持 bridge.call('action','host.xxx',args) 与 bridge.call('host.xxx',args) 两种调用形态；
       * 原生桥不可用时回退交给 C 消息桥（与桌面端契约路径一致）。 */
      var isHost = false, hostAction = '', hostArgs = '';
      if (cmd === 'action' && a1.indexOf('host.') === 0) {
        isHost = true; hostAction = a1; hostArgs = a2 || '{}';
      } else if (cmd.indexOf('host.') === 0) {
        isHost = true; hostAction = cmd; hostArgs = a1 || '{}';
      }
      if (isHost) {
        var apiH = nativeProxy();
        if (apiH && typeof apiH.hostCall === 'function') {
          try {
            apiH.hostCall(String(id), hostAction, hostArgs);
          } catch (eH) {
            resolveLater(id, JSON.stringify({ ok: false, action: hostAction, code: 'E_INTERNAL',
              message: '宿主原生桥调用失败：' + (eH && eH.message ? eH.message : eH), risk: 'low',
              result: {}, evidence: {}, error: { code: 'E_INTERNAL', message: 'hostCall error' },
              need_confirm: false, confirm_token: '' }));
          }
        } else if (apiH && typeof apiH.postHostMessage === 'function') {
          try { apiH.postHostMessage(s); } catch (eH2) { resolveLater(id, ''); }
        } else {
          resolveLater(id, JSON.stringify({ ok: false, action: hostAction, code: 'E_UNSUPPORTED',
            message: '宿主桥不可用（非犀照客户端环境）', risk: 'low', result: {}, evidence: {},
            error: { code: 'E_UNSUPPORTED', message: 'host bridge unavailable' }, need_confirm: false, confirm_token: '' }));
        }
        return;
      }
      /* 窗口控制：最大化 / 还原 / 最小化交给 ArkTS 原生窗口处理；打开外链直接以空串回复 */
      if (cmd === 'window') {
        var api0 = nativeProxy();
        if (api0 && typeof api0.setWindowMode === 'function') {
          try { api0.setWindowMode(a1); } catch (e0) {}
        }
        resolveLater(id, '');
        return;
      }
      if (cmd === 'openurl') {
        /* 对应桌面端 ShellExecuteW：交给 ArkTS 原生层用系统浏览器打开 */
        var api1 = nativeProxy();
        if (api1 && typeof api1.openUrl === 'function') {
          try { api1.openUrl(a1); } catch (e1) {}
        }
        resolveLater(id, '');
        return;
      }
      var api = nativeProxy();
      if (!api || typeof api.postHostMessage !== 'function') {
        resolveLater(id, 'ERR: 宿主消息桥不可用');
        return;
      }
      try {
        api.postHostMessage(s);
      } catch (e) {
        resolveLater(id, 'ERR: ' + (e && e.message ? e.message : e));
      }
    },
    addEventListener: function (type, listener) {
      if (type === 'message' && typeof listener === 'function') listeners.push(listener);
    },
    removeEventListener: function (type, listener) {
      if (type !== 'message') return;
      var i = listeners.indexOf(listener);
      if (i >= 0) listeners.splice(i, 1);
    },
    /* 与 WebView2 对齐的只读占位字段 */
    hostObjects: {}
  };

  /* ---------- 鸿蒙端界面/性能适配 ----------
   * 1) 原生窗口已提供最小化/最大化/关闭按钮，隐藏页面内重复的窗口控制区；
   * 2) 背景光晕大图层常驻 infinite 动画与数字人卡片的 xfloat 在鸿蒙合成下空耗 GPU，
   *    冻结环境动画（保留静态渐变观感），交互态动画（消息入场、录音脉冲等）不受影响；
   * 3) 噪声混合层（mix-blend-mode）在 2in1 高分屏上逐帧混合代价高，鸿蒙端关闭。 */
  function applyHmPerfCss() {
    try {
      if (document.getElementById('xz-hm-perf-css')) return;
      var st = document.createElement('style');
      st.id = 'xz-hm-perf-css';
      st.textContent =
        '.aurora .blob{animation:none!important;transform:none!important}' +
        '.aurora .noise{display:none!important}' +
        '.human-card,.human-card .human-halo{animation:none!important}' +
        '.human-card *{animation:none!important;transition:none!important}' +
        '.human-card{backdrop-filter:none!important;-webkit-backdrop-filter:none!important;box-shadow:none!important}' +
        '.win-actions{display:none!important}' +
        '.titlebar{padding-right:16px!important}';
      (document.head || document.documentElement).appendChild(st);
    } catch (e) {}
  }
  if (document.readyState === 'loading') {
    try { document.addEventListener('DOMContentLoaded', applyHmPerfCss, { once: true }); } catch (e) {}
  }
  applyHmPerfCss();

  try {
    if (!window.chrome || typeof window.chrome !== 'object') window.chrome = {};
    window.chrome.webview = webview;
  } catch (e) {
    try {
      Object.defineProperty(window, 'chrome', {
        value: { webview: webview },
        configurable: true,
        writable: true
      });
    } catch (e2) {}
  }

  /* ---------- 同步令牌注入（本机 876x 后端） ---------- */
  function getSyncToken() {
    var api = nativeProxy();
    if (!api || typeof api.getSyncToken !== 'function') return '';
    try {
      var t = api.getSyncToken();
      return typeof t === 'string' ? t : '';
    } catch (e) {
      return '';
    }
  }

  function isLocalBackendUrl(url) {
    try {
      var u = new URL(String(url), location.href);
      if (u.protocol !== 'http:') return false;
      if (u.hostname !== '127.0.0.1' && u.hostname !== 'localhost') return false;
      return /^876\d$/.test(u.port);
    } catch (e) {
      return false;
    }
  }

  function headerHasToken(headers) {
    try {
      return new Headers(headers).has('X-Sync-Token');
    } catch (e) {
      return false;
    }
  }

  function mergeTokenHeaders(headers, token) {
    var h;
    try { h = new Headers(headers); } catch (e) { h = new Headers(); }
    if (!h.has('X-Sync-Token')) h.set('X-Sync-Token', token);
    return h;
  }

  /* fetch 包装：覆盖 Headers 对象 / 普通对象 / 数组三种 headers 形式，以及 Request 作为入参的情况 */
  if (typeof window.fetch === 'function') {
    var origFetch = window.fetch.bind(window);
    window.fetch = function (input, init) {
      var token = '';
      try {
        var url = '';
        if (typeof input === 'string') url = input;
        else if (typeof URL !== 'undefined' && input instanceof URL) url = input.href;
        else if (input && typeof input === 'object' && typeof input.url === 'string') url = input.url;
        if (url && isLocalBackendUrl(url)) token = getSyncToken();
      } catch (e) {
        token = '';
      }
      if (!token) return origFetch(input, init);
      try {
        if (init && init.headers !== undefined) {
          if (headerHasToken(init.headers)) return origFetch(input, init);
          var ni = {};
          for (var k in init) {
            if (Object.prototype.hasOwnProperty.call(init, k)) ni[k] = init[k];
          }
          ni.headers = mergeTokenHeaders(init.headers, token);
          return origFetch(input, ni);
        }
        if (input && typeof input === 'object' && typeof Request !== 'undefined' && input instanceof Request) {
          var h = new Headers(input.headers);
          if (h.has('X-Sync-Token')) return origFetch(input, init);
          h.set('X-Sync-Token', token);
          var ri = {};
          if (init) {
            for (var k2 in init) {
              if (Object.prototype.hasOwnProperty.call(init, k2)) ri[k2] = init[k2];
            }
          }
          ri.headers = h;
          return origFetch(input, ri);
        }
        return origFetch(input, { headers: mergeTokenHeaders(undefined, token) });
      } catch (e) {
        return origFetch(input, init);
      }
    };
  }

  /* XMLHttpRequest 包装：同样只为未显式携带令牌的本机 876x 请求补充 X-Sync-Token */
  var XHR = window.XMLHttpRequest;
  if (XHR && XHR.prototype && typeof XHR.prototype.open === 'function' &&
      typeof XHR.prototype.send === 'function' && typeof XHR.prototype.setRequestHeader === 'function') {
    var origOpen = XHR.prototype.open;
    var origSend = XHR.prototype.send;
    var origSetRequestHeader = XHR.prototype.setRequestHeader;
    XHR.prototype.open = function (method, url) {
      try {
        this.__xzRequestUrl = String(url);
        this.__xzHasSyncToken = false;
      } catch (e) {}
      return origOpen.apply(this, arguments);
    };
    XHR.prototype.setRequestHeader = function (name, value) {
      try {
        if (String(name).toLowerCase() === 'x-sync-token') this.__xzHasSyncToken = true;
      } catch (e) {}
      return origSetRequestHeader.apply(this, arguments);
    };
    XHR.prototype.send = function () {
      try {
        if (!this.__xzHasSyncToken && this.__xzRequestUrl && isLocalBackendUrl(this.__xzRequestUrl)) {
          var tok = getSyncToken();
          if (tok) origSetRequestHeader.call(this, 'X-Sync-Token', tok);
        }
      } catch (e) {}
      return origSend.apply(this, arguments);
    };
  }
})();
