/* 犀照 · 实景世界融合渲染引擎（WebGL2 原生实现，无外部依赖）
 * 3DGS 高斯泼溅 + 程序化 Blender-lite 场景 + 动态活体世界 + 照片/视频媒体 + 环境天气 + 指认标注
 * 导出：window.XZWorld（见文件末尾）
 */
(function () {
  'use strict';

  var API = window.__xzApiBase || 'http://127.0.0.1:8766';
  var S = 10;                        // 归一化 1.0 对应的世界单位
  var PI = Math.PI, TAU = Math.PI * 2;
  var SH_C0 = 0.28209479177387814;
  var MAX_PARSE_POINTS = 520000;     // 解析上限，防止超大文件卡死
  var CAP_HIGH = 450000;             // 高清模式渲染点数上限（真实房间保留完整细节）
  var CAP_SMOOTH = 120000;           // 流畅模式渲染点数上限
  var TELEMETRY = { drawCalls: 0, lastFrameMs: 0, fps: 0, frames: 0, errors: [] };

  /* ---------------- 小工具 ---------------- */
  function clamp(v, a, b) { return v < a ? a : (v > b ? b : v); }
  function lerp(a, b, t) { return a + (b - a) * t; }
  function num(v, d) { var n = Number(v); return isFinite(n) ? n : d; }
  function numOr(v, d) { var n = Number(v); return isFinite(n) ? n : (v === undefined || v === null || v === '' ? d : d); }
  function smoothstep(a, b, x) { var t = clamp((x - a) / (b - a), 0, 1); return t * t * (3 - 2 * t); }
  function nowMs() { try { return performance.now(); } catch (e) { return Date.now(); } }
  function errMsg(e) { return e && e.message ? e.message : String(e); }
  function $(id) { try { return document.getElementById(id); } catch (e) { return null; } }
  function safe(fn) { try { return fn(); } catch (e) { logErr(e); return null; } }
  function logErr(e) {
    var m = errMsg(e);
    if (TELEMETRY.errors.length < 40) TELEMETRY.errors.push(m);
    try { console.warn('[XZWorld]', e); } catch (e2) {}
  }
  function hash1(n) { n = (n ^ 61) ^ (n >>> 16); n = n + (n << 3); n = n ^ (n >>> 4); n = Math.imul(n, 0x27d4eb2d); n = n ^ (n >>> 15); return (n >>> 0) / 4294967296; }
  function hash2(x, y) { return hash1((Math.imul(x | 0, 374761393) + Math.imul(y | 0, 668265263)) | 0); }
  function hash3(x, y, z) { return hash1((Math.imul(x | 0, 374761393) + Math.imul(y | 0, 668265263) + Math.imul(z | 0, 2147483647)) | 0); }

  /* ---------------- 颜色 ---------------- */
  function normColor(c) {
    if (Array.isArray(c) || (c && typeof c === 'object' && c.length >= 3)) {
      var r = num(c[0], 0.7), g = num(c[1], 0.7), b = num(c[2], 0.7);
      // 兼容 0~255
      if (r > 1.5 || g > 1.5 || b > 1.5) { r /= 255; g /= 255; b /= 255; }
      return [clamp(r, 0, 1), clamp(g, 0, 1), clamp(b, 0, 1)];
    }
    return [0.7, 0.72, 0.75];
  }
  function hexToRgb(hex) {
    if (typeof hex !== 'string') return null;
    var s = hex.trim().replace(/^#/, '');
    if (s.length === 3) s = s[0] + s[0] + s[1] + s[1] + s[2] + s[2];
    if (s.length !== 6 || /[^0-9a-fA-F]/.test(s)) return null;
    return [parseInt(s.slice(0, 2), 16) / 255, parseInt(s.slice(2, 4), 16) / 255, parseInt(s.slice(4, 6), 16) / 255];
  }
  function mixc(a, b, t) { return [lerp(a[0], b[0], t), lerp(a[1], b[1], t), lerp(a[2], b[2], t)]; }
  function scalec(a, s) { return [a[0] * s, a[1] * s, a[2] * s]; }
  function addc(a, b) { return [a[0] + b[0], a[1] + b[1], a[2] + b[2]]; }
  function rgba(c, a) { return 'rgba(' + Math.round(clamp(c[0], 0, 1) * 255) + ',' + Math.round(clamp(c[1], 0, 1) * 255) + ',' + Math.round(clamp(c[2], 0, 1) * 255) + ',' + clamp(a, 0, 1) + ')'; }

  /* ---------------- 矩阵（列主序，与 WebGL 一致） ---------------- */
  function mI() { return [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]; }
  function mMul(a, b) {
    var o = new Array(16);
    for (var c = 0; c < 4; c++) {
      var b0 = b[c * 4], b1 = b[c * 4 + 1], b2 = b[c * 4 + 2], b3 = b[c * 4 + 3];
      o[c * 4] = a[0] * b0 + a[4] * b1 + a[8] * b2 + a[12] * b3;
      o[c * 4 + 1] = a[1] * b0 + a[5] * b1 + a[9] * b2 + a[13] * b3;
      o[c * 4 + 2] = a[2] * b0 + a[6] * b1 + a[10] * b2 + a[14] * b3;
      o[c * 4 + 3] = a[3] * b0 + a[7] * b1 + a[11] * b2 + a[15] * b3;
    }
    return o;
  }
  function mT(x, y, z) { var m = mI(); m[12] = x; m[13] = y; m[14] = z; return m; }
  function mS(x, y, z) { var m = mI(); m[0] = x; m[5] = y; m[10] = z; return m; }
  function mRy(a) { var c = Math.cos(a), s = Math.sin(a); var m = mI(); m[0] = c; m[2] = -s; m[8] = s; m[10] = c; return m; }
  function mRx(a) { var c = Math.cos(a), s = Math.sin(a); var m = mI(); m[5] = c; m[6] = s; m[9] = -s; m[10] = c; return m; }
  function mRz(a) { var c = Math.cos(a), s = Math.sin(a); var m = mI(); m[0] = c; m[1] = s; m[4] = -s; m[5] = c; return m; }
  /* 组合：T * Ry * Rx * Rz * S */
  function mk(tx, ty, tz, sx, sy, sz, rx, ry, rz) {
    var m = mI();
    var cy = Math.cos(ry || 0), sy2 = Math.sin(ry || 0);
    var cx = Math.cos(rx || 0), sx2 = Math.sin(rx || 0);
    var cz = Math.cos(rz || 0), sz2 = Math.sin(rz || 0);
    // R = Ry * Rx * Rz
    var r00 = cy * cz + sy2 * sx2 * sz2, r01 = -cy * sz2 + sy2 * sx2 * cz, r02 = sy2 * cx;
    var r10 = cx * sz2, r11 = cx * cz, r12 = -sx2;
    var r20 = -sy2 * cz + cy * sx2 * sz2, r21 = sy2 * sz2 + cy * sx2 * cz, r22 = cy * cx;
    m[0] = r00 * sx; m[1] = r10 * sx; m[2] = r20 * sx;
    m[4] = r01 * sy; m[5] = r11 * sy; m[6] = r21 * sy;
    m[8] = r02 * sz; m[9] = r12 * sz; m[10] = r22 * sz;
    m[12] = tx; m[13] = ty; m[14] = tz;
    return m;
  }
  function mPerspective(fovy, aspect, near, far) {
    var f = 1 / Math.tan(fovy / 2), nf = 1 / (near - far);
    return [f / aspect, 0, 0, 0, 0, f, 0, 0, 0, 0, (far + near) * nf, -1, 0, 0, 2 * far * near * nf, 0];
  }
  function mLookAt(eye, tgt, up) {
    var zx = eye[0] - tgt[0], zy = eye[1] - tgt[1], zz = eye[2] - tgt[2];
    var zl = Math.hypot(zx, zy, zz) || 1; zx /= zl; zy /= zl; zz /= zl;
    var xx = up[1] * zz - up[2] * zy, xy = up[2] * zx - up[0] * zz, xz = up[0] * zy - up[1] * zx;
    var xl = Math.hypot(xx, xy, xz) || 1; xx /= xl; xy /= xl; xz /= xl;
    var yx = zy * xz - zz * xy, yy = zz * xx - zx * xz, yz = zx * xy - zy * xx;
    return [xx, yx, zx, 0, xy, yy, zy, 0, xz, yz, zz, 0,
      -(xx * eye[0] + xy * eye[1] + xz * eye[2]), -(yx * eye[0] + yy * eye[1] + yz * eye[2]), -(zx * eye[0] + zy * eye[1] + zz * eye[2]), 1];
  }
  function mInvert(m) {
    var a00 = m[0], a01 = m[1], a02 = m[2], a03 = m[3], a10 = m[4], a11 = m[5], a12 = m[6], a13 = m[7];
    var a20 = m[8], a21 = m[9], a22 = m[10], a23 = m[11], a30 = m[12], a31 = m[13], a32 = m[14], a33 = m[15];
    var b00 = a00 * a11 - a01 * a10, b01 = a00 * a12 - a02 * a10, b02 = a00 * a13 - a03 * a10;
    var b03 = a01 * a12 - a02 * a11, b04 = a01 * a13 - a03 * a11, b05 = a02 * a13 - a03 * a12;
    var b06 = a20 * a31 - a21 * a30, b07 = a20 * a32 - a22 * a30, b08 = a20 * a33 - a23 * a30;
    var b09 = a21 * a32 - a22 * a31, b10 = a21 * a33 - a23 * a31, b11 = a22 * a33 - a23 * a32;
    var det = b00 * b11 - b01 * b10 + b02 * b09 + b03 * b08 - b04 * b07 + b05 * b06;
    if (!det) return mI();
    det = 1 / det;
    return [
      (a11 * b11 - a12 * b10 + a13 * b09) * det, (a02 * b10 - a01 * b11 - a03 * b09) * det,
      (a31 * b05 - a32 * b04 + a33 * b03) * det, (a22 * b04 - a21 * b05 - a23 * b03) * det,
      (a12 * b08 - a10 * b11 - a13 * b07) * det, (a00 * b11 - a02 * b08 + a03 * b07) * det,
      (a32 * b02 - a30 * b05 - a33 * b01) * det, (a20 * b05 - a22 * b02 + a23 * b01) * det,
      (a10 * b10 - a11 * b08 + a13 * b06) * det, (a01 * b08 - a00 * b10 - a03 * b06) * det,
      (a30 * b04 - a31 * b02 + a33 * b00) * det, (a21 * b02 - a20 * b04 - a23 * b00) * det,
      (a11 * b07 - a10 * b09 - a12 * b06) * det, (a00 * b09 - a01 * b07 + a02 * b06) * det,
      (a31 * b01 - a30 * b03 - a32 * b00) * det, (a20 * b03 - a21 * b01 + a22 * b00) * det
    ];
  }
  function mPoint(m, x, y, z) {
    return [m[0] * x + m[4] * y + m[8] * z + m[12], m[1] * x + m[5] * y + m[9] * z + m[13], m[2] * x + m[6] * y + m[10] * z + m[14], m[3] * x + m[7] * y + m[11] * z + m[15]];
  }
  /* 上左 3x3 的逆转置（法线矩阵），列主序 9 元素 */
  function normalM3(m) {
    var a00 = m[0], a10 = m[1], a20 = m[2], a01 = m[4], a11 = m[5], a21 = m[6], a02 = m[8], a12 = m[9], a22 = m[10];
    var b01 = a22 * a11 - a12 * a21, b11 = -a22 * a10 + a12 * a20, b21 = a21 * a10 - a11 * a20;
    var det = a00 * b01 + a01 * b11 + a02 * b21;
    if (!det) return [1, 0, 0, 0, 1, 0, 0, 0, 1];
    det = 1 / det;
    // inverse = adj/det (row-major entries of inverse), transpose for normal matrix
    var i00 = b01 * det, i01 = (-a22 * a01 + a02 * a21) * det, i02 = (a12 * a01 - a02 * a11) * det;
    var i10 = b11 * det, i11 = (a22 * a00 - a02 * a20) * det, i12 = (-a12 * a00 + a02 * a10) * det;
    var i20 = b21 * det, i21 = (-a21 * a00 + a01 * a20) * det, i22 = (a11 * a00 - a01 * a10) * det;
    // inverse 列主序： [i00,i10,i20, i01,i11,i21, i02,i12,i22]; 转置后列主序 = [i00,i01,i02, i10,i11,i12, i20,i21,i22]
    return [i00, i01, i02, i10, i11, i12, i20, i21, i22];
  }

  /* ---------------- 全局状态 ---------------- */
  var state = {
    open: false, ready: false, caseId: '', worldId: '', title: '',
    scene: null, hasWebGL2: false, quality: 'high',
    hour: 21, weather: 'clear', wind: 0.35, fogBase: 0.2, exposure: 1.0,
    initHour: 21, envSkyTop: null, envSkyBot: null, envHour0: 21,
    playing: true, worldT: 0, duration: 30, speed: 1,
    layers: { splats: true, room: false, structures: true, actors: true, media: true, events: true, weather: true },
    splatOpacity: 1.0, cruise: false, fly: false,
    picking: null, hover: null, hoverCtx: null, dirty: true,
    structures: [], actors: [], media: [], anchors: [], markers: [], events: [],
    splat: { count: 0, loaded: false, loading: false, name: '', error: '', cap: 0, cleanInfo: null },
    pointLights: [], lamps: [],
    fps: 0, lastPickAt: 0
  };
  var listeners = {};
  var layerEl = null, canvas = null, overlay = null, overlayCtx = null, wrapEl = null;
  var gestureCtrl = null;
  var rafId = 0, lastFrame = 0, running = false;
  var keyState = {};
  var dpr = 1, cssW = 0, cssH = 0;
  var markerSeq = 0;
  var loadSeq = 0, splatSeq = 0, assetSeq = 0;
  var emptyState = { kind: 'none' }; // none | loading | empty | error
  var assetsCache = {};

  /* ---------------- 事件 ---------------- */
  function on(ev, cb) {
    if (typeof cb !== 'function') return;
    (listeners[ev] = listeners[ev] || []).push(cb);
  }
  function off(ev, cb) {
    var a = listeners[ev];
    if (!a) return;
    for (var i = a.length - 1; i >= 0; i--) if (a[i] === cb) a.splice(i, 1);
  }
  function emit(ev, detail) {
    var a = listeners[ev];
    if (a) {
      for (var i = 0; i < a.length; i++) {
        try { a[i](detail); } catch (e) { logErr(e); }
      }
    }
    if (ev === 'pick' || ev === 'anchorClick' || ev === 'move') {
      try {
        if (canvas) canvas.dispatchEvent(new CustomEvent('xz-world-pick', { detail: detail, bubbles: true }));
      } catch (e2) {}
    }
  }

  /* ---------------- 与后端通信 ---------------- */
  function apiGet(path, timeoutMs) {
    var ctrl = (typeof AbortController !== 'undefined') ? new AbortController() : null;
    var timer = setTimeout(function () { if (ctrl) { try { ctrl.abort(); } catch (e) {} } }, timeoutMs || 20000);
    var o = { cache: 'no-store', method: 'GET' };
    if (ctrl) o.signal = ctrl.signal;
    return fetch(API + path, o).then(function (res) {
      return res.text().then(function (text) {
        clearTimeout(timer);
        var data = null;
        try { data = text ? JSON.parse(text) : null; } catch (e) { data = null; }
        if (!res.ok) throw new Error((data && (data.error || data.message)) || ('HTTP ' + res.status));
        if (data === null) throw new Error('后端返回无法解析');
        return data;
      });
    }, function (err) {
      clearTimeout(timer);
      if (err && err.name === 'AbortError') throw new Error('请求超时');
      throw err;
    });
  }
  function getBridge() {
    try { if (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function') return bridge; } catch (e) {}
    try { if (window.bridge && typeof window.bridge.call === 'function') return window.bridge; } catch (e2) {}
    return null;
  }
  function parseResp(raw) {
    if (raw && typeof raw === 'object') return raw;
    if (typeof raw !== 'string') return { ok: false, message: '后端未返回内容' };
    var s = raw.trim();
    if (!s) return { ok: false, message: '后端未返回内容' };
    try {
      var o = JSON.parse(s);
      return (o && typeof o === 'object') ? o : { ok: false, message: String(raw) };
    } catch (e) {
      return { ok: false, message: /^ERR/i.test(s) ? s.replace(/^ERR[:\s：]*/i, '') : ('后端返回无法解析：' + s.slice(0, 120)) };
    }
  }
  function actionCall(name, args) {
    return new Promise(function (resolve) {
      var b = getBridge();
      if (!b) { resolve({ ok: false, message: '消息桥不可用（请通过犀照桌面端运行）' }); return; }
      var p;
      try { p = b.call('action', name, JSON.stringify(args || {})); }
      catch (e) { resolve({ ok: false, message: '调用失败：' + errMsg(e) }); return; }
      Promise.resolve(p).then(function (raw) { resolve(parseResp(raw)); }, function (e) { resolve({ ok: false, message: '调用失败：' + errMsg(e) }); });
    });
  }

  /* ---------------- 样式与 DOM ---------------- */
  var CSS_TEXT = [
    '#xwLayer{position:fixed;inset:0;z-index:95;display:none;background:#040913;color:#e8f1ff;font-family:"Microsoft YaHei","PingFang SC","HarmonyOS Sans SC",sans-serif;overflow:hidden;user-select:none;-webkit-user-select:none;font-size:12px}',
    '#xwLayer.show{display:block}',
    '#xwCanvas{position:absolute;inset:0;width:100%;height:100%;display:block;touch-action:none;cursor:grab;background:#040913}',
    '#xwCanvas.dragging{cursor:grabbing}',
    '#xwOverlay{position:absolute;inset:0;width:100%;height:100%;pointer-events:none}',
    '.xw-top{position:absolute;left:0;right:0;top:0;z-index:6;display:flex;flex-wrap:wrap;align-items:center;gap:5px;padding:7px 10px 12px;background:linear-gradient(180deg,rgba(3,9,22,.94) 0%,rgba(3,9,22,.72) 62%,rgba(3,9,22,0) 100%);pointer-events:none}',
    '.xw-top>*{pointer-events:auto}',
    '.xw-brand{display:flex;align-items:center;gap:8px;min-width:120px;margin-right:2px}',
    '.xw-logo{width:28px;height:28px;border-radius:8px;display:grid;place-items:center;background:linear-gradient(140deg,#1b4b8f,#29c7e8 55%,#ffcb6b);color:#04101f;font-weight:800;font-size:13px;box-shadow:0 0 16px rgba(79,227,255,.35);flex:none}',
    '.xw-titles{min-width:0;line-height:1.25}',
    '.xw-titles b{display:block;font-size:13.5px;letter-spacing:.4px;color:#f2f8ff;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;max-width:210px}',
    '.xw-titles span{display:block;font-size:9.5px;color:#7fa6cf;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;max-width:225px}',
    '.xw-btn,.xw-sel{height:26px;padding:0 8px;border-radius:8px;border:1px solid rgba(96,170,255,.24);background:rgba(10,24,48,.72);color:#d8e9ff;font-size:11px;font-family:inherit;cursor:pointer;outline:none;transition:.15s;display:inline-flex;align-items:center;gap:4px;white-space:nowrap;backdrop-filter:blur(8px)}',
    '.xw-btn:hover,.xw-sel:hover{border-color:rgba(79,227,255,.6);background:rgba(18,44,82,.88);color:#fff}',
    '.xw-btn.gold{border-color:rgba(255,203,107,.4);color:#ffdd9a;background:rgba(56,38,8,.55)}',
    '.xw-btn.gold:hover{border-color:rgba(255,203,107,.85);background:rgba(86,58,12,.72)}',
    '.xw-btn.cyan{border-color:rgba(79,227,255,.42);color:#a9f1ff;background:rgba(6,42,60,.6)}',
    '.xw-btn.cyan:hover{border-color:rgba(79,227,255,.9)}',
    '.xw-btn.on{background:linear-gradient(140deg,rgba(41,199,232,.34),rgba(58,120,255,.26));border-color:rgba(79,227,255,.9);color:#fff;box-shadow:0 0 12px rgba(79,227,255,.28)}',
    '.xw-btn .dot{width:6px;height:6px;border-radius:50%;background:#5d7899;display:inline-block}',
    '.xw-btn.on .dot{background:#4fe3ff;box-shadow:0 0 6px #4fe3ff}',
    '.xw-sel{padding:0 5px;max-width:118px}',
    '@media (max-width:1380px){.xw-titles span{display:none}.xw-titles b{max-width:170px}.xw-top{gap:4px}}',
    '.xw-sel option{background:#0a1930;color:#e8f1ff}',
    '.xw-sep{width:1px;height:20px;background:rgba(96,170,255,.2);margin:0 2px;flex:none}',
    '.xw-flex{flex:1 1 auto}',
    '.xw-dock{position:absolute;left:12px;bottom:14px;z-index:6;width:min(330px,calc(100vw - 24px));padding:10px 12px;border-radius:12px;background:rgba(5,15,32,.78);border:1px solid rgba(96,170,255,.22);backdrop-filter:blur(12px);box-shadow:0 10px 30px rgba(0,0,0,.4)}',
    '.xw-dock.min .xw-dock-body{display:none}',
    '.xw-dock-head{display:flex;align-items:center;justify-content:space-between;font-size:11px;color:#8fb6dd;letter-spacing:.5px}',
    '.xw-dock-head b{color:#cfe6ff;font-weight:600}',
    '.xw-row{display:flex;align-items:center;gap:8px;margin-top:8px;font-size:11px;color:#9db8d6}',
    '.xw-row label{flex:none;width:62px;color:#8fb6dd}',
    '.xw-row input[type=range]{flex:1;min-width:0;height:4px;accent-color:#4fe3ff;cursor:pointer}',
    '.xw-row .val{flex:none;width:44px;text-align:right;color:#ffe0a3;font-variant-numeric:tabular-nums}',
    '.xw-dock-btns{display:flex;flex-wrap:wrap;gap:6px;margin-top:9px}',
    '.xw-stats{margin-top:8px;padding-top:7px;border-top:1px solid rgba(96,170,255,.14);font-size:10.5px;color:#7f9fbe;line-height:1.65;font-variant-numeric:tabular-nums}',
    '.xw-stats b{color:#a9f1ff;font-weight:500}',
    '.xw-stats .err{color:#ff8aa8}',
    '.xw-hint{position:absolute;right:12px;bottom:14px;z-index:5;max-width:min(46vw,520px);text-align:right;font-size:10.5px;color:#8fb0d2;line-height:1.6;background:rgba(5,15,32,.55);border:1px solid rgba(96,170,255,.14);border-radius:10px;padding:7px 11px;pointer-events:none;backdrop-filter:blur(6px)}',
    '.xw-hint b{color:#ffd88a;font-weight:500}',
    '.xw-status{position:absolute;left:50%;top:50%;transform:translate(-50%,-50%);z-index:8;display:none;max-width:80vw;text-align:center;font-size:12.5px;line-height:1.7;color:#d9ecff;background:rgba(5,16,36,.86);border:1px solid rgba(79,227,255,.35);border-radius:12px;padding:12px 20px;box-shadow:0 12px 40px rgba(0,0,0,.45)}',
    '.xw-status.show{display:block}',
    '.xw-status.err{border-color:rgba(255,120,150,.55);color:#ffc2d2}',
    '.xw-status .spin{display:inline-block;width:12px;height:12px;border:2px solid rgba(79,227,255,.3);border-top-color:#4fe3ff;border-radius:50%;margin-right:8px;vertical-align:-2px;animation:xwspin .8s linear infinite}',
    '@keyframes xwspin{to{transform:rotate(360deg)}}',
    '.xw-empty{position:absolute;inset:0;z-index:7;display:none;place-items:center;background:radial-gradient(60% 55% at 50% 42%,rgba(16,42,84,.72),rgba(4,9,19,.92))}',
    '.xw-empty.show{display:grid}',
    '.xw-empty-card{width:min(440px,88vw);padding:26px 26px 22px;border-radius:18px;text-align:center;background:linear-gradient(165deg,rgba(12,28,56,.95),rgba(6,16,34,.95));border:1px solid rgba(96,170,255,.28);box-shadow:0 28px 70px rgba(0,0,0,.55)}',
    '.xw-empty-card h2{font-size:17px;color:#f0f7ff;margin:0 0 8px;letter-spacing:1px}',
    '.xw-empty-card p{font-size:12px;color:#93b4d6;line-height:1.8;margin:0 0 18px}',
    '.xw-empty-actions{display:flex;gap:10px;justify-content:center;flex-wrap:wrap}',
    '.xw-empty-actions .xw-btn{height:34px;padding:0 16px;font-size:12.5px}',
    '.xw-toast{position:absolute;left:50%;bottom:64px;transform:translate(-50%,12px);z-index:12;opacity:0;pointer-events:none;padding:8px 16px;border-radius:10px;background:rgba(8,22,44,.94);border:1px solid rgba(79,227,255,.4);color:#e6f5ff;font-size:12px;transition:.22s;max-width:76vw;text-align:center}',
    '.xw-toast.show{opacity:1;transform:translate(-50%,0)}',
    '.xw-viewer{position:absolute;inset:0;z-index:14;display:none;place-items:center;background:rgba(2,6,14,.82);backdrop-filter:blur(10px)}',
    '.xw-viewer.show{display:grid}',
    '.xw-viewer-box{position:relative;max-width:90vw;max-height:88vh;display:flex;flex-direction:column;align-items:center;gap:10px}',
    '.xw-viewer-box img,.xw-viewer-box video{max-width:88vw;max-height:78vh;border-radius:10px;border:1px solid rgba(96,170,255,.35);background:#000;box-shadow:0 20px 60px rgba(0,0,0,.6)}',
    '.xw-viewer-cap{font-size:12px;color:#cfe6ff}',
    '.xw-viewer-close{position:absolute;right:-6px;top:-38px;width:30px;height:30px;border-radius:8px;border:1px solid rgba(96,170,255,.35);background:rgba(10,24,48,.85);color:#dbeaff;font-size:16px;cursor:pointer}',
    '.xw-video-pool{position:absolute;left:-9999px;top:-9999px;width:2px;height:2px;overflow:hidden;opacity:0;pointer-events:none}',
    '.xw-album{position:absolute;left:50%;bottom:14px;transform:translateX(-50%);z-index:5;max-width:min(44vw,640px);display:none;align-items:center;gap:6px;overflow-x:auto;padding:6px 8px;border-radius:11px;background:rgba(5,15,32,.74);border:1px solid rgba(96,170,255,.22);backdrop-filter:blur(10px)}',
    '.xw-album.show{display:flex}',
    '.xw-album .hd{flex:none;padding:0 5px 0 2px;font-size:10px;color:#8fb6dd;line-height:1.45;writing-mode:vertical-rl;letter-spacing:2px}',
    '.xw-album .it{flex:none;position:relative;width:84px;height:62px;border-radius:7px;overflow:hidden;border:1px solid rgba(96,170,255,.28);background:#0b1830;cursor:pointer}',
    '.xw-album .it:hover{border-color:rgba(79,227,255,.85)}',
    '.xw-album .it img{width:100%;height:100%;object-fit:cover;display:block}',
    '.xw-album .it .tag{position:absolute;left:0;right:0;bottom:0;padding:2px 4px;font-size:9px;color:#dfefff;background:linear-gradient(0deg,rgba(0,0,0,.78),rgba(0,0,0,0));white-space:nowrap;overflow:hidden;text-overflow:ellipsis}',
    '#btnWorldTop{flex:none;height:30px;cursor:pointer;font-family:inherit;display:inline-flex;align-items:center;gap:6px;padding:0 11px;border-radius:9px;font-size:11px;color:#8a5a10;border:1px solid rgba(255,180,60,.42);background:linear-gradient(140deg,rgba(255,203,107,.26),rgba(79,227,255,.12));transition:.15s}',
    '#btnWorldTop:hover{color:#7a4a00;border-color:rgba(255,180,60,.85);background:linear-gradient(140deg,rgba(255,203,107,.42),rgba(79,227,255,.2));box-shadow:0 4px 14px rgba(255,180,60,.25)}',
    '#btnWorldTop .ic{width:14px;height:14px}'
  ].join('\n');

  function injectStyle() {
    try {
      if (typeof document === 'undefined') return;
      if (document.getElementById('xwStyle')) return;
      var st = document.createElement('style');
      st.id = 'xwStyle';
      st.textContent = CSS_TEXT;
      (document.head || document.documentElement).appendChild(st);
    } catch (e) { logErr(e); }
  }

  var LAYER_HTML = [
    '<canvas id="xwCanvas"></canvas>',
    '<canvas id="xwOverlay"></canvas>',
    '<div class="xw-top" id="xwTop">',
    '  <div class="xw-brand">',
    '    <div class="xw-logo">犀</div>',
    '    <div class="xw-titles"><b id="xwTitle">实景世界</b><span id="xwSub">3DGS · 程序化场景 · 动态活体世界</span></div>',
    '  </div>',
    '  <button class="xw-btn" id="xwBack" title="返回案件界面">← 返回</button>',
    '  <div class="xw-sep"></div>',
    '  <select class="xw-sel" id="xwCase" title="选择案件"><option value="">案件加载中…</option></select>',
    '  <select class="xw-sel" id="xwSceneSel" title="选择已保存的世界"><option value="">当前世界</option></select>',
    '  <select class="xw-sel" id="xwTimeSel" title="环境时刻">',
    '    <option value="night">时刻：夜晚</option><option value="dawn">时刻：清晨</option><option value="day">时刻：白天</option><option value="dusk">时刻：黄昏</option>',
    '  </select>',
    '  <select class="xw-sel" id="xwWeatherSel" title="天气">',
    '    <option value="clear">天气：晴</option><option value="rain">天气：雨</option><option value="snow">天气：雪</option><option value="fog">天气：雾</option>',
    '  </select>',
    '  <div class="xw-sep"></div>',
    '  <button class="xw-btn on" id="xwL_splats" data-layer="splats" title="显示/隐藏 3DGS 高斯泼溅层"><span class="dot"></span>3DGS</button>',
    '  <button class="xw-btn on" id="xwL_room" data-layer="room" title="显示/隐藏多角度照片重建的完整房间（墙面/地面/天花板实拍贴图，已与 3DGS 对齐）"><span class="dot"></span>实拍房间</button>',
    '  <button class="xw-btn on" id="xwL_structures" data-layer="structures" title="显示/隐藏 建筑与结构"><span class="dot"></span>结构</button>',
    '  <button class="xw-btn on" id="xwL_actors" data-layer="actors" title="显示/隐藏 动态角色"><span class="dot"></span>动态</button>',
    '  <button class="xw-btn on" id="xwL_media" data-layer="media" title="显示/隐藏 照片与视频"><span class="dot"></span>媒体</button>',
    '  <button class="xw-btn on" id="xwL_events" data-layer="events" title="显示/隐藏 事件与标注"><span class="dot"></span>标注</button>',
    '  <button class="xw-btn on" id="xwL_weather" data-layer="weather" title="显示/隐藏 雨雪雾粒子"><span class="dot"></span>天气</button>',
    '  <div class="xw-sep"></div>',
    '  <button class="xw-btn cyan" id="xwPlay" title="播放/暂停世界时间">⏸ 暂停</button>',
    '  <button class="xw-btn" id="xwReset" title="相机复位（双击画面也可）">复位</button>',
    '  <button class="xw-btn" id="xwGestureBtn" title="打开/关闭手势控制">手势</button>',
    '  <button class="xw-btn gold" id="xwDeicticBtn" title="打开指认语义标注">指认标注</button>',
    '  <button class="xw-btn gold" id="xwGenBtn" title="重新生成 / 编辑实景世界">重新生成</button>',
    '  <div class="xw-flex"></div>',
    '  <button class="xw-btn" id="xwClose" title="关闭实景世界">✕ 关闭</button>',
    '</div>',
    '<div class="xw-dock" id="xwDock">',
    '  <div class="xw-dock-head"><b>世界控制台</b><button class="xw-btn" id="xwDockMin" style="height:20px;padding:0 7px;font-size:10px">收起</button></div>',
    '  <div class="xw-dock-body">',
    '    <div class="xw-row"><label>时间</label><input type="range" id="xwHour" min="0" max="24" step="0.05" value="21"><span class="val" id="xwHourLbl">21:00</span></div>',
    '    <div class="xw-row"><label>3DGS 透明</label><input type="range" id="xwSplatOp" min="0" max="1" step="0.01" value="1"><span class="val" id="xwSplatOpLbl">100%</span></div>',
    '    <div class="xw-row"><label>雾气浓度</label><input type="range" id="xwFogSl" min="0" max="1" step="0.01" value="0.2"><span class="val" id="xwFogLbl">20%</span></div>',
    '    <div class="xw-dock-btns">',
    '      <button class="xw-btn" id="xwQuality">画质：高清</button>',
    '      <button class="xw-btn" id="xwCruise">自动巡游</button>',
    '      <button class="xw-btn" id="xwFly">自由探索</button>',
    '      <button class="xw-btn" id="xwFull">全屏</button>',
    '    </div>',
    '    <div class="xw-stats" id="xwStats">初始化中…</div>',
    '  </div>',
    '</div>',
    '<div class="xw-hint" id="xwHint">左键拖动旋转 · 右键/Shift 平移 · 滚轮缩放 · 单击拾取 · 双击复位</div>',
    '<div class="xw-status" id="xwStatus"></div>',
    '<div class="xw-empty" id="xwEmpty"><div class="xw-empty-card"><h2 id="xwEmptyTitle">尚未生成实景世界</h2><p id="xwEmptyDesc">当前案件还没有保存的实景世界。可以调用 AI 世界生成器，把 3DGS 扫描、现场照片/视频与程序化场景融合成可自由探索的动态世界。</p><div class="xw-empty-actions"><button class="xw-btn gold" id="xwGenEmpty">✦ AI 生成世界</button><button class="xw-btn cyan" id="xwRefreshEmpty">刷新</button></div></div></div>',
    '<div class="xw-album" id="xwAlbum"></div>',
    '<div class="xw-toast" id="xwToast"></div>',
    '<div class="xw-viewer" id="xwViewer"><div class="xw-viewer-box"><button class="xw-viewer-close" id="xwViewerClose">✕</button><div id="xwViewerBody"></div><div class="xw-viewer-cap" id="xwViewerCap"></div></div></div>',
    '<div class="xw-video-pool" id="xwVideoPool"></div>'
  ].join('\n');

  var uiReady = false;
  function ensureUI() {
    if (uiReady) return true;
    if (typeof document === 'undefined' || !document.body) return false;
    injectStyle();
    try {
      if (!document.getElementById('xwLayer')) {
        var el = document.createElement('div');
        el.id = 'xwLayer';
        el.innerHTML = LAYER_HTML;
        document.body.appendChild(el);
      }
      layerEl = document.getElementById('xwLayer');
      canvas = document.getElementById('xwCanvas');
      overlay = document.getElementById('xwOverlay');
      wrapEl = layerEl;
      overlayCtx = overlay ? overlay.getContext('2d') : null;
      bindUIEvents();
      uiReady = true;
      injectEntryButton();
    } catch (e) { logErr(e); return false; }
    return true;
  }

  /* 现场 3D 工具栏入口按钮「实景世界」（集成到现场，不再放主界面独立按钮） */
  function injectEntryButton() {
    try {
      var oldTop = document.getElementById('btnWorldTop');
      if (oldTop && oldTop.parentNode) oldTop.parentNode.removeChild(oldTop);
      var tools = document.querySelector('#scene3dLayer .s3-tools');
      if (!tools || document.getElementById('s3WorldBtn')) return;
      var btn = document.createElement('button');
      btn.id = 's3WorldBtn';
      btn.className = 'act';
      btn.type = 'button';
      btn.title = '实景世界：3DGS + 房间照片/视频 + 场景结构，自由探索真实现场';
      btn.textContent = '实景世界';
      btn.addEventListener('click', function (ev) {
        ev.preventDefault(); ev.stopPropagation();
        try { open(null); } catch (e) { logErr(e); }
      });
      var closeS3 = document.getElementById('s3Close');
      if (closeS3 && closeS3.parentNode === tools) tools.insertBefore(btn, closeS3);
      else tools.appendChild(btn);
    } catch (e) { logErr(e); }
  }

  /* ---------------- UI 辅助 ---------------- */
  var toastTimer = 0;
  function toast(msg, ms) {
    try {
      var el = $('xwToast');
      if (!el) return;
      el.textContent = String(msg || '');
      el.classList.add('show');
      if (toastTimer) clearTimeout(toastTimer);
      toastTimer = setTimeout(function () { try { el.classList.remove('show'); } catch (e) {} }, ms || 2400);
    } catch (e) {}
  }
  function setStatus(text, isErr, spin) {
    try {
      var el = $('xwStatus');
      if (!el) return;
      if (!text) { el.className = 'xw-status'; el.innerHTML = ''; return; }
      el.className = 'xw-status show' + (isErr ? ' err' : '');
      el.innerHTML = (spin ? '<span class="spin"></span>' : '') + String(text).replace(/[<>&]/g, function (c) { return ({ '<': '&lt;', '>': '&gt;', '&': '&amp;' })[c]; });
    } catch (e) {}
  }
  function showEmpty(kind, title, desc) {
    emptyState.kind = kind;
    try {
      var el = $('xwEmpty');
      if (!el) return;
      if (kind === 'empty' || kind === 'error') {
        var t = $('xwEmptyTitle'), d = $('xwEmptyDesc');
        if (t) t.textContent = title || (kind === 'error' ? '加载实景世界失败' : '尚未生成实景世界');
        if (d) d.textContent = desc || '';
        var ge = $('xwGenEmpty');
        if (ge) ge.style.display = '';
        el.classList.add('show');
      } else {
        el.classList.remove('show');
      }
    } catch (e) {}
  }
  function hourLabel(h) {
    h = ((h % 24) + 24) % 24;
    var hh = Math.floor(h), mm = Math.floor((h - hh) * 60);
    return (hh < 10 ? '0' : '') + hh + ':' + (mm < 10 ? '0' : '') + mm;
  }
  function hourToTimeOfDay(h) {
    if (h >= 20 || h < 5) return 'night';
    if (h < 8) return 'dawn';
    if (h < 17) return 'day';
    return 'dusk';
  }
  function timeOfDayToHour(tod) {
    var t = String(tod || '').toLowerCase();
    if (t === 'dawn' || t === 'morning' || t === 'sunrise') return 6.5;
    if (t === 'day' || t === 'noon' || t === 'afternoon') return 12.6;
    if (t === 'dusk' || t === 'evening' || t === 'sunset') return 17.55;
    return 21.5;
  }
  function syncTimeUI() {
    try {
      var hs = $('xwHour'); if (hs) hs.value = String(state.hour);
      var hl = $('xwHourLbl'); if (hl) hl.textContent = hourLabel(state.hour);
      var ts = $('xwTimeSel'); if (ts) ts.value = hourToTimeOfDay(state.hour);
      var ws = $('xwWeatherSel'); if (ws) ws.value = state.weather;
      var so = $('xwSplatOp'); if (so) so.value = String(state.splatOpacity);
      var sol = $('xwSplatOpLbl'); if (sol) sol.textContent = Math.round(state.splatOpacity * 100) + '%';
      var fs = $('xwFogSl'); if (fs) fs.value = String(state.fogBase);
      var fl = $('xwFogLbl'); if (fl) fl.textContent = Math.round(state.fogBase * 100) + '%';
    } catch (e) {}
  }
  function syncLayerUI() {
    try {
      var btns = document.querySelectorAll('#xwLayers [data-layer], .xw-top [data-layer]');
      for (var i = 0; i < btns.length; i++) {
        var k = btns[i].getAttribute('data-layer');
        btns[i].classList.toggle('on', !!state.layers[k]);
      }
    } catch (e) {}
  }
  function updateModBtn(id, ready, name) {
    try {
      var b = $(id);
      if (!b) return;
      if (ready) { b.style.opacity = ''; b.title = name + '已就绪'; }
      else { b.style.opacity = '.62'; b.title = name + ' 模块尚未就绪（可稍后重试）'; }
    } catch (e) {}
  }
  function syncModuleButtons() {
    updateModBtn('xwGestureBtn', !!(window.XZGesture2 && typeof window.XZGesture2.start === 'function'), '手势控制');
    updateModBtn('xwDeicticBtn', !!(window.XZDeictic && typeof window.XZDeictic.open === 'function'), '指认语义标注');
    updateModBtn('xwGenBtn', !!(window.XZWorldGen && typeof window.XZWorldGen.openPanel === 'function'), '世界生成');
    updateModBtn('xwGenEmpty', !!(window.XZWorldGen && typeof window.XZWorldGen.openPanel === 'function'), '世界生成');
  }

  /* ---------------- 相机 ---------------- */
  var cam = {
    yaw: 0.62, pitch: 0.5, dist: 25, tX: 0, tY: 3.4, tZ: 0, pX: 0, pY: 12, pZ: 22,
    sYaw: 0.62, sPitch: 0.5, sDist: 25, sTX: 0, sTY: 3.4, sTZ: 0, sPX: 0, sPY: 12, sPZ: 22,
    fov: 48 * PI / 180
  };
  var viewInfo = null;
  function resetCamera(instant) {
    var b = getBS();
    var h = b.y;
    var sc0 = state.scene;
    var isRealRoom = !!(sc0 && (sc0.indoor || (sc0.source && sc0.source.mode === 'realroom')));
    if (isRealRoom) {
      // 真实房间：相机放在房间内部一角俯看床/窗帘/床头等实拍主体，默认视角即清晰区域
      cam.yaw = -2.05; cam.pitch = 0.28; cam.dist = Math.min(b.x, b.y, b.z) * 0.50;
      cam.tX = 0; cam.tY = h * 0.52; cam.tZ = 0;
    } else {
      cam.yaw = 0.62; cam.pitch = 0.42; cam.dist = Math.max(12, S * 2.05);
      cam.tX = 0; cam.tY = h * 0.28; cam.tZ = 0;
    }
    // fly 相机初始位于 orbit 相机所在位置
    var cx = cam.tX + cam.dist * Math.sin(cam.yaw) * Math.cos(cam.pitch);
    var cy = cam.tY + cam.dist * Math.sin(cam.pitch);
    var cz = cam.tZ + cam.dist * Math.cos(cam.yaw) * Math.cos(cam.pitch);
    cam.pX = cx; cam.pY = cy; cam.pZ = cz;
    if (instant !== false) {
      cam.sYaw = cam.yaw; cam.sPitch = cam.pitch; cam.sDist = cam.dist;
      cam.sTX = cam.tX; cam.sTY = cam.tY; cam.sTZ = cam.tZ;
      cam.sPX = cam.pX; cam.sPY = cam.pY; cam.sPZ = cam.pZ;
    }
    viewInfo = null;
    state.dirty = true;
  }
  function getBS() {
    if (state.bs) return state.bs;
    var b = (state.scene && state.scene.bounds) || {};
    state.bs = { x: S * clamp(num(b.x, 1), 0.2, 4), y: S * clamp(num(b.y, 1), 0.2, 4), z: S * clamp(num(b.z, 1), 0.2, 4) };
    return state.bs;
  }
  function normToWorld(x, y, z) {
    var b = getBS();
    return [(num(x, 0.5) - 0.5) * b.x, num(y, 0) * b.y, (num(z, 0.5) - 0.5) * b.z];
  }
  function worldToNorm(x, y, z) {
    var b = getBS();
    return { x: x / b.x + 0.5, y: y / b.y, z: z / b.z + 0.5 };
  }
  function updateCamera(dt) {
    dt = clamp(dt || 0.016, 0.001, 0.06);
    // 键盘移动
    if (state.open) {
      var mv = 0, st = 0, up = 0;
      if (keyState['KeyW'] || keyState['ArrowUp']) mv -= 1;
      if (keyState['KeyS'] || keyState['ArrowDown']) mv += 1;
      if (keyState['KeyA'] || keyState['ArrowLeft']) st -= 1;
      if (keyState['KeyD'] || keyState['ArrowRight']) st += 1;
      if (keyState['KeyQ']) up -= 1;
      if (keyState['KeyE'] || keyState['Space']) up += 1;
      if (mv || st || up) {
        var sp = (keyState['ShiftLeft'] || keyState['ShiftRight'] ? 2.2 : 1.0) * (state.fly ? 7.5 : 6.0) * dt * (Math.max(1, cam.sDist / 14));
        var sy = Math.sin(cam.sYaw), cy2 = Math.cos(cam.sYaw), cp = Math.cos(cam.sPitch), spch = Math.sin(cam.sPitch);
        var fx = sy * cp, fz = cy2 * cp, fy = spch;
        var rx = cy2, rz = -sy; // right = (cos(yaw), 0, -sin(yaw))?  cross(forward, up)
        if (state.fly) {
          cam.pX += (fx * -mv + rx * st) * sp;
          cam.pY += (fy * -mv + up) * sp;
          cam.pZ += (fz * -mv + rz * st) * sp;
        } else {
          cam.tX += (fx * -mv + rx * st) * sp;
          cam.tY += (fy * -mv + up) * sp;
          cam.tZ += (fz * -mv + rz * st) * sp;
          cam.tY = clamp(cam.tY, 0.2, getBS().y * 2.2);
        }
      }
    }
    if (state.cruise && !dragState.active) {
      cam.yaw += dt * 0.12;
      cam.pitch = 0.44 + Math.sin(nowMs() * 0.00013) * 0.16;
    }
    var k = 1 - Math.exp(-dt * 9.5);
    cam.sYaw += (cam.yaw - cam.sYaw) * k;
    cam.sPitch += (cam.pitch - cam.sPitch) * k;
    cam.sDist += (cam.dist - cam.sDist) * k;
    cam.sTX += (cam.tX - cam.sTX) * k; cam.sTY += (cam.tY - cam.sTY) * k; cam.sTZ += (cam.tZ - cam.sTZ) * k;
    cam.sPX += (cam.pX - cam.sPX) * k; cam.sPY += (cam.pY - cam.sPY) * k; cam.sPZ += (cam.pZ - cam.sPZ) * k;
    viewInfo = null;
  }
  function getViewInfo() {
    if (viewInfo) return viewInfo;
    var W = Math.max(1, cssW), H = Math.max(1, cssH);
    var eye, target;
    if (state.fly) {
      eye = [cam.sPX, cam.sPY, cam.sPZ];
      var cp = Math.cos(cam.sPitch);
      var dir = [Math.sin(cam.sYaw) * cp, Math.sin(cam.sPitch), Math.cos(cam.sYaw) * cp];
      target = [eye[0] + dir[0] * 10, eye[1] + dir[1] * 10, eye[2] + dir[2] * 10];
    } else {
      var cp2 = Math.cos(cam.sPitch);
      target = [cam.sTX, cam.sTY, cam.sTZ];
      eye = [cam.sTX + cam.sDist * Math.sin(cam.sYaw) * cp2, cam.sTY + cam.sDist * Math.sin(cam.sPitch), cam.sTZ + cam.sDist * Math.cos(cam.sYaw) * cp2];
    }
    if (eye[1] < 0.25) eye[1] = 0.25;
    var view = mLookAt(eye, target, [0, 1, 0]);
    var proj = mPerspective(cam.fov, W / H, 0.1, 400);
    var vp = mMul(proj, view);
    viewInfo = {
      eye: eye, target: target, view: view, proj: proj, vp: vp, invVP: mInvert(vp),
      W: W, H: H, tanHalf: Math.tan(cam.fov / 2), aspect: W / H,
      right: [view[0], view[4], view[8]], up: [view[1], view[5], view[9]], fwd: [-view[2], -view[6], -view[10]]
    };
    return viewInfo;
  }
  function worldToScreen(wx, wy, wz) {
    var vi = getViewInfo();
    var p = mPoint(vi.vp, wx, wy, wz);
    if (p[3] <= 0.0001) return { visible: false, x: 0, y: 0, depth: 0, ndcZ: 2 };
    var nx = p[0] / p[3], ny = p[1] / p[3], nz = p[2] / p[3];
    return {
      visible: nz > -1 && nz < 1 && nx > -1.25 && nx < 1.25 && ny > -1.25 && ny < 1.25,
      x: (nx * 0.5 + 0.5) * vi.W, y: (0.5 - ny * 0.5) * vi.H, depth: p[3], ndcZ: nz
    };
  }
  function screenRay(clientX, clientY) {
    var rect = canvas.getBoundingClientRect();
    if (rect.width <= 0 || rect.height <= 0) return null;
    var nx = (clientX - rect.left) / rect.width, ny = (clientY - rect.top) / rect.height;
    var vi = getViewInfo();
    var ndcX = nx * 2 - 1, ndcY = 1 - ny * 2;
    var p0 = mPoint(vi.invVP, ndcX, ndcY, -1), p1 = mPoint(vi.invVP, ndcX, ndcY, 1);
    if (!p0[3] || !p1[3]) return null;
    var ax = p0[0] / p0[3], ay = p0[1] / p0[3], az = p0[2] / p0[3];
    var bx = p1[0] / p1[3], by = p1[1] / p1[3], bz = p1[2] / p1[3];
    var dx = bx - ax, dy = by - ay, dz = bz - az;
    var l = Math.hypot(dx, dy, dz) || 1;
    return { ox: ax, oy: ay, oz: az, dx: dx / l, dy: dy / l, dz: dz / l, nx: nx, ny: ny, sx: nx * rect.width, sy: ny * rect.height, W: rect.width, H: rect.height };
  }

  /* ---------------- WebGL2 初始化 ---------------- */
  var gl = null, glReady = false;
  var progSky = null, progLit = null, progMedia = null, progSplat = null, progRoom = null, progMesh = null;
  var res = {
    skyVao: null, texArr: null, sOpaque: null, sTrans: null, dActors: null,
    splatVao: null, splatBuf: null, splatCount: 0, splatData: null, splatSorted: null
  };

  function compileShader(type, src) {
    var sh = gl.createShader(type);
    gl.shaderSource(sh, src);
    gl.compileShader(sh);
    if (!gl.getShaderParameter(sh, gl.COMPILE_STATUS)) {
      var log = gl.getShaderInfoLog(sh) || 'shader compile error';
      gl.deleteShader(sh);
      throw new Error('着色器编译失败：' + log);
    }
    return sh;
  }
  function makeProgram(vs, fs, name) {
    var v = compileShader(gl.VERTEX_SHADER, vs), f = compileShader(gl.FRAGMENT_SHADER, fs);
    var p = gl.createProgram();
    gl.attachShader(p, v); gl.attachShader(p, f);
    gl.linkProgram(p);
    gl.deleteShader(v); gl.deleteShader(f);
    if (!gl.getProgramParameter(p, gl.LINK_STATUS)) {
      var log = gl.getProgramInfoLog(p) || 'link error';
      gl.deleteProgram(p);
      throw new Error('着色器链接失败(' + name + ')：' + log);
    }
    var u = {};
    var n = gl.getProgramParameter(p, gl.ACTIVE_UNIFORMS);
    for (var i = 0; i < n; i++) {
      var info = gl.getActiveUniform(p, i);
      if (!info) continue;
      var nm = info.name.replace(/\[0\]$/, '');
      u[nm] = gl.getUniformLocation(p, info.name);
    }
    return { p: p, u: u, name: name };
  }

  var SKY_VS = [
    '#version 300 es',
    'layout(location=0) in vec2 aPos;',
    'out vec2 vNdc;',
    'void main(){ vNdc = aPos; gl_Position = vec4(aPos, 1.0, 1.0); }'
  ].join('\n');
  var SKY_FS = [
    '#version 300 es',
    'precision highp float;',
    'in vec2 vNdc;',
    'uniform vec3 uRight, uUp, uFwd, uSkyTop, uSkyBot, uSunDir, uSunColor, uMoonDir, uFogColor;',
    'uniform float uTanHalf, uAspect, uTime, uNight, uCloud, uWind, uSunI;',
    'out vec4 outColor;',
    'float hash21(vec2 p){ p = fract(p*vec2(123.34,456.21)); p += dot(p,p+45.32); return fract(p.x*p.y); }',
    'float vnoise(vec2 p){ vec2 i=floor(p), f=fract(p); f=f*f*(3.0-2.0*f);',
    '  float a=hash21(i), b=hash21(i+vec2(1.0,0.0)), c=hash21(i+vec2(0.0,1.0)), d=hash21(i+vec2(1.0,1.0));',
    '  return mix(mix(a,b,f.x), mix(c,d,f.x), f.y); }',
    'float fbm(vec2 p){ float v=0.0, a=0.5; for(int i=0;i<4;i++){ v+=a*vnoise(p); p=p*2.03+vec2(17.3,9.1); a*=0.5; } return v; }',
    'void main(){',
    '  vec3 dir = normalize(uFwd + uRight*(vNdc.x*uAspect*uTanHalf) + uUp*(vNdc.y*uTanHalf));',
    '  float h = clamp(dir.y, -1.0, 1.0);',
    '  float t = pow(clamp(1.0 - max(h, 0.0), 0.0, 1.0), 1.7);',
    '  vec3 col = mix(uSkyTop, uSkyBot, t);',
    '  if (h < 0.0) col = mix(uSkyBot, uFogColor * 0.7, clamp(-h * 4.0, 0.0, 1.0));',
    '  if (uNight > 0.05 && h > 0.02) {',
    '    vec2 sp = dir.xz / (dir.y + 0.35) * 46.0;',
    '    vec2 cell = floor(sp); float r = hash21(cell);',
    '    float star = step(0.986, r) * smoothstep(0.6, 0.05, length(fract(sp) - 0.5));',
    '    float tw = 0.6 + 0.4 * sin(uTime * 1.6 + r * 60.0);',
    '    col += vec3(0.82,0.9,1.0) * star * tw * uNight * (1.0 - uCloud * 0.7);',
    '  }',
    '  float sd = max(dot(dir, normalize(uSunDir)), 0.0);',
    '  float disc = smoothstep(0.9991, 0.9997, sd);',
    '  float glow = pow(sd, 90.0) * 0.5 + pow(sd, 8.0) * 0.2;',
    '  col += uSunColor * (disc * 1.5 + glow) * uSunI;',
    '  float md = max(dot(dir, normalize(uMoonDir)), 0.0);',
    '  float mdisc = smoothstep(0.9993, 0.99985, md);',
    '  col += vec3(0.8,0.88,1.0) * (mdisc * 1.25 + pow(md, 140.0) * 0.22) * uNight * (1.0 - uCloud * 0.55);',
    '  if (h > 0.0 && uCloud > 0.02) {',
    '    vec2 cp = dir.xz / (dir.y + 0.22) * 1.35 + vec2(uTime * 0.012 * uWind, uTime * 0.004);',
    '    float n = fbm(cp * 1.6); float n2 = fbm(cp * 3.4 + 5.0);',
    '    float cov = smoothstep(0.74 - uCloud * 0.36, 1.08 - uCloud * 0.36, n * 0.75 + n2 * 0.25);',
    '    float shade = mix(0.52, 1.0, n2);',
    '    vec3 ccol = mix(uSkyBot, vec3(1.0), 0.5) * (0.45 + 0.6 * uSunI) + uSunColor * 0.3 * pow(sd, 3.0);',
    '    ccol *= shade;',
    '    col = mix(col, ccol, cov * smoothstep(0.0, 0.14, dir.y) * 0.84);',
    '  }',
    '  outColor = vec4(col, 1.0);',
    '}'
  ].join('\n');

  var LIT_VS = [
    '#version 300 es',
    'precision highp float;',
    'layout(location=0) in vec3 aPos;',
    'layout(location=1) in vec3 aNrm;',
    'layout(location=2) in vec2 aUV;',
    'layout(location=3) in vec3 aCol;',
    'layout(location=4) in float aMat;',
    'layout(location=5) in float aEmis;',
    'layout(location=6) in float aSpec;',
    'uniform mat4 uVP; uniform float uTime;',
    'out vec3 vPos; out vec3 vNrm; out vec2 vUV; out vec3 vCol; out float vMat; out float vEmis; out float vSpec;',
    'void main(){',
    '  vec3 p = aPos;',
    '  if (aMat > 8.5 && aMat < 9.5) {',
    '    p.y += (sin(p.x * 1.1 + uTime * 1.3) + sin(p.z * 1.6 - uTime * 1.1) + sin((p.x + p.z) * 0.7 + uTime * 0.8)) * 0.05;',
    '  }',
    '  vPos = p; vNrm = aNrm; vUV = aUV; vCol = aCol; vMat = aMat; vEmis = aEmis; vSpec = aSpec;',
    '  gl_Position = uVP * vec4(p, 1.0);',
    '}'
  ].join('\n');
  var LIT_FS = [
    '#version 300 es',
    'precision highp float;',
    'precision highp sampler2DArray;',
    'in vec3 vPos; in vec3 vNrm; in vec2 vUV; in vec3 vCol; in float vMat; in float vEmis; in float vSpec;',
    'uniform sampler2DArray uTex;',
    'uniform vec3 uCamPos, uSunDir, uSunColor, uSkyAmb, uGroundAmb, uFogColor;',
    'uniform float uFogDensity, uExposure, uNight, uTime, uWet, uWindowGlow, uLamp;',
    'uniform vec4 uPL[8];',
    'uniform vec3 uPLC[8];',
    'uniform int uPLCount;',
    'out vec4 outColor;',
    'vec3 tonemap(vec3 c){ return (c * (2.51 * c + 0.03)) / (c * (2.43 * c + 0.59) + 0.14); }',
    'void main(){',
    '  int layer = int(vMat + 0.5);',
    '  vec3 base = texture(uTex, vec3(vUV, float(layer))).rgb * vCol;',
    '  vec3 L = normalize(uSunDir);',
    '  vec3 V = normalize(uCamPos - vPos);',
    '  if (vMat > 8.5 && vMat < 9.5) {',
    '    vec2 wp = vPos.xz; float t = uTime;',
    '    vec3 wn = normalize(vec3(sin(wp.x * 2.3 + t * 1.6) * 0.09 + sin(wp.y * 3.1 - t * 1.2) * 0.05, 1.0, cos(wp.y * 2.7 + t * 1.4) * 0.09 + cos((wp.x + wp.y) * 1.9 + t * 0.9) * 0.05));',
    '    float fres = pow(1.0 - max(dot(wn, V), 0.0), 3.0);',
    '    vec3 R = reflect(-V, wn);',
    '    vec3 skyRef = mix(uSkyAmb * 1.4, uFogColor, clamp(R.y * 0.5 + 0.5, 0.0, 1.0));',
    '    float ndlw = max(dot(wn, L), 0.0);',
    '    vec3 diff = base * (0.42 + 0.5 * max(uNight, 0.0)) * (0.6 + 0.4 * ndlw) + uSkyAmb * 0.22 + uSunColor * ndlw * 0.16;',
    '    diff = mix(diff, skyRef, clamp(fres * 0.85 + 0.12, 0.0, 0.9));',
    '    vec3 H = normalize(L + V);',
    '    vec3 spec = uSunColor * pow(max(dot(wn, H), 0.0), 180.0) * 2.4;',
    '    for (int i = 0; i < 8; i++) {',
    '      if (i >= uPLCount) break;',
    '      vec3 d = uPL[i].xyz - vPos; float dist = length(d);',
    '      float att = clamp(1.0 - dist / uPL[i].w, 0.0, 1.0); att = att * att * uLamp;',
    '      vec3 Ld = d / max(dist, 0.001);',
    '      vec3 H2 = normalize(Ld + V);',
    '      spec += uPLC[i] * pow(max(dot(wn, H2), 0.0), 100.0) * att * 1.8;',
    '      diff += uPLC[i] * att * 0.12 * (max(dot(wn, Ld), 0.0) * 0.6 + 0.4);',
    '    }',
    '    float fd = length(vPos - uCamPos);',
    '    float fogF = clamp(1.0 - exp(-fd * uFogDensity * 0.85), 0.0, 0.94);',
    '    vec3 col = mix(diff + spec, uFogColor, fogF);',
    '    col = 1.0 - exp(-col * uExposure);',
    '    outColor = vec4(col, 0.88);',
    '    return;',
    '  }',
    '  vec3 N = normalize(vNrm);',
    '  float ndl = max(dot(N, L), 0.0);',
    '  vec3 amb = mix(uGroundAmb, uSkyAmb, N.y * 0.5 + 0.5);',
    '  vec3 lit = base * (amb + uSunColor * ndl);',
    '  vec3 H = normalize(L + V);',
    '  float shine = mix(28.0, 150.0, clamp(vSpec, 0.0, 1.0));',
    '  float sf = pow(max(dot(N, H), 0.0), shine) * (0.12 + vSpec) * (1.0 + uWet * 0.9);',
    '  vec3 spec = uSunColor * sf * 0.9;',
    '  for (int i = 0; i < 8; i++) {',
    '    if (i >= uPLCount) break;',
    '    vec3 d = uPL[i].xyz - vPos; float dist = length(d);',
    '    float att = clamp(1.0 - dist / uPL[i].w, 0.0, 1.0); att = att * att * uLamp;',
    '    vec3 Ld = d / max(dist, 0.001);',
    '    float nd = max(dot(N, Ld), 0.0);',
    '    lit += base * uPLC[i] * att * (nd * 0.85 + 0.15);',
    '    vec3 Hp = normalize(Ld + V);',
    '    spec += uPLC[i] * pow(max(dot(N, Hp), 0.0), 48.0) * att * (0.22 + vSpec) * 1.3;',
    '  }',
    '  float emK = clamp(vEmis, 0.0, 1.0);',
    '  vec3 emis = base * vEmis * uWindowGlow;',
    '  vec3 col = lit * (1.0 - emK * 0.3) + spec + emis;',
    '  float fd = length(vPos - uCamPos);',
    '  float fogF = clamp(1.0 - exp(-fd * uFogDensity * 0.85), 0.0, 0.93);',
    '  col = mix(col, uFogColor, fogF);',
    '  col = tonemap(col * uExposure);',
    '  outColor = vec4(clamp(col, 0.0, 1.0), 1.0);',
    '}'
  ].join('\n');

  var MEDIA_VS = [
    '#version 300 es',
    'precision highp float;',
    'layout(location=0) in vec3 aPos;',
    'layout(location=1) in vec2 aUV;',
    'uniform mat4 uVP;',
    'out vec2 vUV; out vec3 vW;',
    'void main(){ vUV = aUV; vW = aPos; gl_Position = uVP * vec4(aPos, 1.0); }'
  ].join('\n');
  var MEDIA_FS = [
    '#version 300 es',
    'precision highp float;',
    'in vec2 vUV; in vec3 vW;',
    'uniform sampler2D uTex;',
    'uniform float uGlow;',
    'uniform vec3 uCamPos, uFogColor;',
    'uniform float uFogDensity;',
    'out vec4 outColor;',
    'void main(){',
    '  if (vUV.x < 0.0 || vUV.x > 1.0 || vUV.y < 0.0 || vUV.y > 1.0) {',
    '    float e = max(max(-vUV.x, vUV.x - 1.0), max(-vUV.y, vUV.y - 1.0));',
    '    float hl = smoothstep(0.035, 0.0, e);',
    '    vec3 c = mix(vec3(0.04, 0.05, 0.07), vec3(0.24, 0.28, 0.34), hl);',
    '    outColor = vec4(c, 1.0); return;',
    '  }',
    '  vec3 t = texture(uTex, vUV).rgb;',
    '  t *= (0.9 + 0.1 * uGlow);',
    '  float fd = length(vW - uCamPos);',
    '  float fogF = clamp(1.0 - exp(-fd * uFogDensity * 0.5), 0.0, 0.5);',
    '  t = mix(t, uFogColor, fogF);',
    '  outColor = vec4(t, 1.0);',
    '}'
  ].join('\n');

  var SPLAT_VS = [
    '#version 300 es',
    'precision highp float;',
    'layout(location=0) in vec3 iPos;',
    'layout(location=1) in vec4 iCol;',
    'layout(location=2) in vec3 iScale;',
    'layout(location=3) in vec4 iRot;',
    'uniform mat4 uView;',
    'uniform mat4 uProj;',
    'uniform vec2 uViewport;',
    'out vec3 vCol; out float vOp; out vec2 vLocal; out float vDepth;',
    'vec3 qrot(vec4 q, vec3 v){ return v + 2.0 * cross(q.xyz, cross(q.xyz, v) + q.w * v); }',
    'void main(){',
    '  vec4 tv = uView * vec4(iPos, 1.0);',
    '  float d = -tv.z;',
    '  if (d < 0.12) {',
    '    gl_Position = vec4(3.0, 3.0, 3.0, 1.0); vCol = vec3(0.0); vOp = 0.0; vLocal = vec2(9.0); vDepth = 1.0; return;',
    '  }',
    '  vec3 ax = qrot(iRot, vec3(iScale.x, 0.0, 0.0));',
    '  vec3 ay = qrot(iRot, vec3(0.0, iScale.y, 0.0));',
    '  vec3 az = qrot(iRot, vec3(0.0, 0.0, iScale.z));',
    '  mat3 Rv = mat3(uView[0].xyz, uView[1].xyz, uView[2].xyz);',
    '  vec3 vx = Rv * ax, vy = Rv * ay, vz = Rv * az;',
    '  mat3 S = mat3(vx, vy, vz);',
    '  mat3 cov3 = S * transpose(S);',
    '  float fx = 0.5 * uViewport.x * uProj[0][0];',
    '  float fy = 0.5 * uViewport.y * uProj[1][1];',
    '  float invd = 1.0 / d;',
    '  vec3 r0 = vec3(fx * invd, 0.0, fx * tv.x * invd * invd);',
    '  vec3 r1 = vec3(0.0, fy * invd, fy * tv.y * invd * invd);',
    '  vec3 sr0 = vec3(dot(cov3[0], r0), dot(cov3[1], r0), dot(cov3[2], r0));',
    '  vec3 sr1 = vec3(dot(cov3[0], r1), dot(cov3[1], r1), dot(cov3[2], r1));',
    '  float cxx = dot(r0, sr0) + 0.3;',
    '  float cxy = dot(r0, sr1);',
    '  float cyy = dot(r1, sr1) + 0.3;',
    '  float mid = 0.5 * (cxx + cyy);',
    '  float det = cxx * cyy - cxy * cxy;',
    '  float disc = sqrt(max(0.0, mid * mid - det));',
    '  float l1 = max(mid + disc, 0.01);',
    '  float l2 = max(mid - disc, 0.004);',
    '  vec2 e1 = abs(cxy) > 1e-7 ? normalize(vec2(cxy, l1 - cxx)) : ((cxx >= cyy) ? vec2(1.0, 0.0) : vec2(0.0, 1.0));',
    '  vec2 e2 = vec2(-e1.y, e1.x);',
    '  float maxR = 0.9 * min(uViewport.x, uViewport.y);',
    '  float sig1 = sqrt(l1), sig2 = sqrt(l2);',
    '  float r1p = min(3.0 * sig1, maxR);',
    '  float r2p = min(3.0 * sig2, r1p);',
    '  vec2 corner = vec2(float(gl_VertexID & 1), float((gl_VertexID >> 1) & 1)) * 2.0 - 1.0;',
    '  vec2 off = e1 * (corner.x * r1p) + e2 * (corner.y * r2p);',
    '  vec4 clip = uProj * tv;',
    '  clip.xy += (off / uViewport) * 2.0 * clip.w;',
    '  gl_Position = clip;',
    '  // 局部坐标以 σ 为单位（半径被 maxR 截断时衰减仍与真实高斯一致，不能固定乘 3）',
    '  vLocal = corner * vec2(r1p / max(sig1, 1e-4), r2p / max(sig2, 1e-4));',
    '  vCol = iCol.rgb; vOp = iCol.a; vDepth = d;',
    '}'
  ].join('\n');
  var SPLAT_FS = [
    '#version 300 es',
    'precision highp float;',
    'in vec3 vCol; in float vOp; in vec2 vLocal; in float vDepth;',
    'uniform float uGlobalOpacity, uFogDensity, uExposure;',
    'uniform vec3 uFogColor, uTint;',
    'out vec4 outColor;',
    'vec3 tonemap(vec3 c){ return (c * (2.51 * c + 0.03)) / (c * (2.43 * c + 0.59) + 0.14); }',
    'void main(){',
    '  float r2 = dot(vLocal, vLocal);',
    '  float a = exp(-0.5 * r2) * vOp * uGlobalOpacity;',
    '  if (a < 0.006) discard;',
    '  float fogF = clamp(1.0 - exp(-vDepth * uFogDensity * 0.85), 0.0, 0.85);',
    '  // 3DGS 颜色本身已按 sRGB 空间训练（与 gsplat 预览一致），直接混合输出，不做 ACES 压暗/提亮',
    '  vec3 c = mix(vCol * uTint, uFogColor, fogF);',
    '  outColor = vec4(clamp(c, 0.0, 1.0), a);',
    '}'
  ].join('\n');


  var ROOM_VS = [
    '#version 300 es',
    'precision highp float;',
    'layout(location=0) in vec3 aPos;',
    'layout(location=1) in vec2 aUV;',
    'layout(location=2) in vec3 aNormal;',
    'uniform mat4 uVP;',
    'out vec2 vUV; out vec3 vN; out vec3 vW;',
    'void main(){ vUV = aUV; vN = aNormal; vW = aPos; gl_Position = uVP * vec4(aPos, 1.0); }'
  ].join('\n');
  var ROOM_FS = [
    '#version 300 es',
    'precision highp float;',
    'in vec2 vUV; in vec3 vN; in vec3 vW;',
    'uniform sampler2D uTex;',
    'uniform vec3 uCamPos, uSunDir, uSunColor, uSkyAmb, uGroundAmb;',
    'uniform float uExposure;',
    'out vec4 outColor;',
    'void main(){',
    '  vec3 t = texture(uTex, vUV).rgb;',
    '  vec3 N = normalize(vN);',
    '  vec3 V = normalize(uCamPos - vW);',
    '  if (dot(N, V) < 0.0) N = -N;',
    '  float ndl = max(dot(N, normalize(uSunDir)), 0.0);',
    '  vec3 amb = mix(uGroundAmb, uSkyAmb, N.y * 0.5 + 0.5);',
    '  vec3 c = t * (0.86 + 0.14 * ndl) * (0.82 + 0.18 * clamp(length(amb), 0.0, 1.2));',
    '  c = c * (uExposure * 1.05);',
    '  outColor = vec4(clamp(c, 0.0, 1.0), 1.0);',
    '}'
  ].join('\n');


  var MESH_VS = [
    '#version 300 es',
    'precision highp float;',
    'layout(location=0) in vec3 aPos;',
    'layout(location=1) in vec2 aUV;',
    'layout(location=2) in vec3 aNormal;',
    'layout(location=3) in vec3 aColor;',
    'uniform mat4 uVP;',
    'out vec2 vUV; out vec3 vN; out vec3 vW; out vec3 vC;',
    'void main(){ vUV = aUV; vN = aNormal; vW = aPos; vC = aColor; gl_Position = uVP * vec4(aPos, 1.0); }'
  ].join('\n');
  var MESH_FS = [
    '#version 300 es',
    'precision highp float;',
    'in vec2 vUV; in vec3 vN; in vec3 vW; in vec3 vC;',
    'uniform sampler2D uTex;',
    'uniform vec3 uCamPos, uSunDir, uSunColor, uSkyAmb, uGroundAmb;',
    'uniform float uExposure;',
    'out vec4 outColor;',
    'void main(){',
    '  vec3 t = texture(uTex, vUV).rgb * vC;',
    '  vec3 N = normalize(vN);',
    '  vec3 V = normalize(uCamPos - vW);',
    '  if (dot(N, V) < 0.0) N = -N;',
    '  float ndl = max(dot(N, normalize(uSunDir)), 0.0);',
    '  float hemi = 0.5 + 0.5 * N.y;',
    '  vec3 amb = mix(uGroundAmb, uSkyAmb, hemi);',
    '  float ao = 0.82 + 0.18 * clamp(vW.y * 0.35 + 0.75, 0.0, 1.0);',
    '  vec3 c = t * (0.68 + 0.16 * clamp(length(amb), 0.0, 1.2) + 0.42 * ndl) * ao;',
    '  c = c * (uExposure * 1.08);',
    '  c = c / (1.0 + c * 0.04);',
    '  outColor = vec4(clamp(c, 0.0, 1.0), 1.0);',
    '}'
  ].join('\n');

  function initGL() {
    if (glReady) return true;
    if (!canvas) return false;
    try {
      gl = canvas.getContext('webgl2', { antialias: true, alpha: false, depth: true, stencil: false, powerPreference: 'high-performance', preserveDrawingBuffer: false });
    } catch (e) { gl = null; }
    if (!gl) {
      state.hasWebGL2 = false;
      setStatus('当前环境不支持 WebGL2，无法渲染实景世界。请升级浏览器/系统 WebView 或开启硬件加速。', true);
      TELEMETRY.errors.push('WebGL2 unavailable');
      return false;
    }
    state.hasWebGL2 = true;
    try {
      progSky = makeProgram(SKY_VS, SKY_FS, 'sky');
      progLit = makeProgram(LIT_VS, LIT_FS, 'lit');
      progMedia = makeProgram(MEDIA_VS, MEDIA_FS, 'media');
      progSplat = makeProgram(SPLAT_VS, SPLAT_FS, 'splat');
      progRoom = makeProgram(ROOM_VS, ROOM_FS, 'room');
      progMesh = makeProgram(MESH_VS, MESH_FS, 'mesh');
    } catch (e) {
      logErr(e);
      setStatus(errMsg(e), true);
      return false;
    }
    // sky VAO
    res.skyVao = gl.createVertexArray();
    gl.bindVertexArray(res.skyVao);
    var sb = gl.createBuffer();
    gl.bindBuffer(gl.ARRAY_BUFFER, sb);
    gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1, -1, 3, -1, -1, 3]), gl.STATIC_DRAW);
    gl.enableVertexAttribArray(0);
    gl.vertexAttribPointer(0, 2, gl.FLOAT, false, 0, 0);
    gl.bindVertexArray(null);
    // 纹理数组
    try { buildTextureArray(); } catch (eT) { logErr(eT); }
    initUnitMeshes();
    glReady = true;
    bindCanvasEvents();
    return true;
  }

  /* ---------------- 程序化纹理（Canvas2D → TEXTURE_2D_ARRAY） ---------------- */
  var TEX = { none: 0, brick: 1, concrete: 2, wood: 3, metal: 4, glass: 5, road: 6, tile: 7, grass: 8, water: 9, roof: 10 };
  var TEX_NAMES = ['none', 'brick', 'concrete', 'wood', 'metal', 'glass', 'road', 'tile', 'grass', 'water', 'roof'];
  function texLayer(name) {
    if (name === undefined || name === null) return 0;
    var k = String(name).toLowerCase();
    if (k === 'none' || k === '') return 0;
    if (TEX[k] !== undefined) return TEX[k];
    if (k.indexOf('brick') >= 0) return TEX.brick;
    if (k.indexOf('conc') >= 0 || k.indexOf('stone') >= 0) return TEX.concrete;
    if (k.indexOf('wood') >= 0) return TEX.wood;
    if (k.indexOf('metal') >= 0 || k.indexOf('steel') >= 0) return TEX.metal;
    if (k.indexOf('glass') >= 0) return TEX.glass;
    if (k.indexOf('road') >= 0 || k.indexOf('asph') >= 0) return TEX.road;
    if (k.indexOf('tile') >= 0) return TEX.tile;
    if (k.indexOf('grass') >= 0 || k.indexOf('grass') >= 0 || k.indexOf('soil') >= 0) return TEX.grass;
    if (k.indexOf('water') >= 0) return TEX.water;
    if (k.indexOf('roof') >= 0) return TEX.roof;
    return 0;
  }
  function makeLayerTex(layerIdx) {
    var sz = 256;
    var c = document.createElement('canvas'); c.width = sz; c.height = sz;
    var g = c.getContext('2d');
    var i, x, y, r;
    var name = TEX_NAMES[layerIdx];
    if (name === 'none') { g.fillStyle = '#f4f4f4'; g.fillRect(0, 0, sz, sz); }
    else if (name === 'brick') {
      g.fillStyle = '#5b544d'; g.fillRect(0, 0, sz, sz);
      var bh = 32, bw = 64;
      for (var row = 0; row < 8; row++) {
        var off = (row % 2) * (bw / 2);
        for (var col = -1; col < 5; col++) {
          var bx = col * bw + off + 2, by = row * bh + 2;
          var rr = 138 + Math.floor(hash2(col + 3, row + 7) * 48), gg = 64 + Math.floor(hash2(col + 11, row + 5) * 30), bb = 48 + Math.floor(hash2(col + 17, row + 3) * 24);
          g.fillStyle = 'rgb(' + rr + ',' + gg + ',' + bb + ')';
          g.fillRect(bx, by, bw - 4, bh - 4);
          g.fillStyle = 'rgba(0,0,0,.12)'; g.fillRect(bx, by + bh - 8, bw - 4, 4);
          g.fillStyle = 'rgba(255,255,255,.06)'; g.fillRect(bx, by, bw - 4, 3);
        }
      }
      for (i = 0; i < 700; i++) { x = Math.floor(hash1(i * 7 + 1) * sz); y = Math.floor(hash1(i * 13 + 5) * sz); g.fillStyle = hash1(i) > 0.5 ? 'rgba(0,0,0,.06)' : 'rgba(255,255,255,.05)'; g.fillRect(x, y, 2, 2); }
    } else if (name === 'concrete') {
      g.fillStyle = '#9b9ea2'; g.fillRect(0, 0, sz, sz);
      for (i = 0; i < 900; i++) {
        x = Math.floor(hash1(i * 3 + 2) * sz); y = Math.floor(hash1(i * 7 + 9) * sz);
        var s = 2 + Math.floor(hash1(i * 11) * 10);
        g.fillStyle = hash1(i * 5) > 0.5 ? 'rgba(255,255,255,.035)' : 'rgba(0,0,0,.045)';
        g.fillRect(x, y, s, s);
      }
      g.strokeStyle = 'rgba(60,60,64,.22)'; g.lineWidth = 1;
      for (i = 0; i < 6; i++) {
        g.beginPath();
        var px = hash1(i * 23 + 1) * sz, py = hash1(i * 29 + 2) * sz;
        g.moveTo(px, py);
        for (var k = 0; k < 5; k++) { px += (hash1(i * 31 + k) - 0.5) * 40; py += (hash1(i * 37 + k) - 0.3) * 30; g.lineTo(px, py); }
        g.stroke();
      }
    } else if (name === 'wood') {
      g.fillStyle = '#8a5a2c'; g.fillRect(0, 0, sz, sz);
      for (var p = 0; p < 6; p++) {
        var py2 = p * 43;
        g.fillStyle = 'rgb(' + (120 + Math.floor(hash1(p * 3) * 34)) + ',' + (76 + Math.floor(hash1(p * 5) * 22)) + ',' + (36 + Math.floor(hash1(p * 7) * 16)) + ')';
        g.fillRect(0, py2, sz, 41);
        g.fillStyle = 'rgba(30,16,4,.55)'; g.fillRect(0, py2 + 41, sz, 2);
        for (i = 0; i < 16; i++) {
          g.strokeStyle = 'rgba(50,26,8,' + (0.08 + hash1(p * 31 + i) * 0.18) + ')';
          g.lineWidth = 1 + hash1(p * 17 + i) * 1.5;
          g.beginPath();
          var wy = py2 + 3 + hash1(p * 41 + i) * 34;
          g.moveTo(0, wy);
          g.bezierCurveTo(80, wy + (hash1(i * 3 + p) - 0.5) * 8, 170, wy + (hash1(i * 5 + p) - 0.5) * 8, sz, wy + (hash1(i * 7 + p) - 0.5) * 5);
          g.stroke();
        }
      }
    } else if (name === 'metal') {
      g.fillStyle = '#7c8794'; g.fillRect(0, 0, sz, sz);
      for (i = 0; i < 500; i++) {
        y = Math.floor(hash1(i * 3 + 1) * sz);
        g.fillStyle = hash1(i) > 0.5 ? 'rgba(255,255,255,.06)' : 'rgba(0,0,0,.06)';
        g.fillRect(0, y, sz, 1);
      }
      for (i = 0; i < 16; i++) {
        x = 12 + (i % 4) * 78; y = 12 + Math.floor(i / 4) * 80;
        g.fillStyle = 'rgba(30,36,44,.55)'; g.beginPath(); g.arc(x, y, 3, 0, TAU); g.fill();
        g.fillStyle = 'rgba(255,255,255,.22)'; g.beginPath(); g.arc(x - 0.8, y - 0.8, 1.4, 0, TAU); g.fill();
      }
      g.strokeStyle = 'rgba(20,26,34,.4)'; g.lineWidth = 2; g.strokeRect(1, 1, sz - 2, sz - 2);
    } else if (name === 'glass') {
      var gr = g.createLinearGradient(0, 0, sz, sz);
      gr.addColorStop(0, '#16283c'); gr.addColorStop(0.5, '#2f587c'); gr.addColorStop(1, '#172b42');
      g.fillStyle = gr; g.fillRect(0, 0, sz, sz);
      for (i = 0; i < 5; i++) {
        g.fillStyle = 'rgba(200,235,255,' + (0.05 + hash1(i * 7) * 0.07) + ')';
        g.beginPath();
        var gx = i * 64 - 20;
        g.moveTo(gx, 0); g.lineTo(gx + 24, 0); g.lineTo(gx + 84, sz); g.lineTo(gx + 60, sz); g.closePath(); g.fill();
      }
    } else if (name === 'road') {
      g.fillStyle = '#2c2e33'; g.fillRect(0, 0, sz, sz);
      for (i = 0; i < 2600; i++) {
        x = Math.floor(hash1(i * 3 + 1) * sz); y = Math.floor(hash1(i * 5 + 2) * sz);
        g.fillStyle = hash1(i * 7) > 0.5 ? 'rgba(255,255,255,.05)' : 'rgba(0,0,0,.12)';
        g.fillRect(x, y, 1 + (i % 2), 1 + (i % 2));
      }
      for (i = 0; i < 8; i++) {
        g.fillStyle = 'rgba(70,72,78,.16)';
        g.beginPath(); g.ellipse(hash1(i * 41) * sz, hash1(i * 43) * sz, 18 + hash1(i) * 26, 8 + hash1(i * 3) * 10, 0, 0, TAU); g.fill();
      }
    } else if (name === 'tile') {
      g.fillStyle = '#c9cdd3'; g.fillRect(0, 0, sz, sz);
      for (var ty = 0; ty < 4; ty++) for (var tx = 0; tx < 4; tx++) {
        var shade = 190 + Math.floor(hash2(tx + 9, ty + 4) * 27);
        g.fillStyle = 'rgb(' + shade + ',' + (shade + 2) + ',' + (shade + 6) + ')';
        g.fillRect(tx * 64 + 1, ty * 64 + 1, 62, 62);
      }
      g.strokeStyle = 'rgba(70,76,86,.55)'; g.lineWidth = 2;
      for (i = 0; i <= 4; i++) { g.beginPath(); g.moveTo(i * 64, 0); g.lineTo(i * 64, sz); g.stroke(); g.beginPath(); g.moveTo(0, i * 64); g.lineTo(sz, i * 64); g.stroke(); }
      for (i = 0; i < 300; i++) { g.fillStyle = 'rgba(0,0,0,.035)'; g.fillRect(hash1(i * 5) * sz, hash1(i * 7) * sz, 3, 3); }
    } else if (name === 'grass') {
      g.fillStyle = '#3d6a2c'; g.fillRect(0, 0, sz, sz);
      for (i = 0; i < 2400; i++) {
        x = Math.floor(hash1(i * 3 + 1) * sz); y = Math.floor(hash1(i * 5 + 3) * sz);
        var gg2 = 88 + Math.floor(hash1(i * 7) * 70), rr2 = 34 + Math.floor(hash1(i * 11) * 34), bb2 = 24 + Math.floor(hash1(i * 13) * 26);
        g.strokeStyle = 'rgba(' + rr2 + ',' + gg2 + ',' + bb2 + ',.75)';
        g.lineWidth = 1.3;
        g.beginPath(); g.moveTo(x, y); g.lineTo(x + (hash1(i * 17) - 0.5) * 5, y - 4 - hash1(i * 19) * 6); g.stroke();
      }
    } else if (name === 'water') {
      var wg = g.createLinearGradient(0, 0, sz, sz);
      wg.addColorStop(0, '#1c4c64'); wg.addColorStop(0.5, '#2b6c84'); wg.addColorStop(1, '#163e54');
      g.fillStyle = wg; g.fillRect(0, 0, sz, sz);
      for (i = 0; i < 46; i++) {
        g.strokeStyle = 'rgba(190,235,255,' + (0.05 + hash1(i * 7) * 0.12) + ')';
        g.lineWidth = 1 + hash1(i) * 1.6;
        var wy2 = hash1(i * 11 + 1) * sz, wx2 = hash1(i * 13 + 2) * sz;
        g.beginPath(); g.moveTo(wx2, wy2);
        g.quadraticCurveTo(wx2 + 14, wy2 - 6 - hash1(i * 17) * 6, wx2 + 30 + hash1(i * 19) * 16, wy2);
        g.stroke();
      }
    } else if (name === 'roof') {
      g.fillStyle = '#5e3a31'; g.fillRect(0, 0, sz, sz);
      for (var rr3 = 0; rr3 < 10; rr3++) {
        for (var cc = 0; cc < 8; cc++) {
          var ox = (rr3 % 2) * 16;
          var sh = hash2(rr3 + 5, cc + 2);
          g.fillStyle = 'rgb(' + (84 + Math.floor(sh * 40)) + ',' + (48 + Math.floor(sh * 22)) + ',' + (40 + Math.floor(sh * 18)) + ')';
          g.fillRect(cc * 32 + ox - 16, rr3 * 26, 30, 24);
        }
        g.fillStyle = 'rgba(0,0,0,.28)'; g.fillRect(0, rr3 * 26 + 24, sz, 2);
      }
    } else { g.fillStyle = '#888'; g.fillRect(0, 0, sz, sz); }
    return g.getImageData(0, 0, sz, sz).data;
  }
  function buildTextureArray() {
    var L = TEX_NAMES.length, sz = 256;
    var all = new Uint8Array(sz * sz * 4 * L);
    for (var i = 0; i < L; i++) {
      var data = makeLayerTex(i);
      all.set(data, i * sz * sz * 4);
    }
    res.texArr = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D_ARRAY, res.texArr);
    gl.texImage3D(gl.TEXTURE_2D_ARRAY, 0, gl.RGBA8, sz, sz, L, 0, gl.RGBA, gl.UNSIGNED_BYTE, all);
    gl.generateMipmap(gl.TEXTURE_2D_ARRAY);
    gl.texParameteri(gl.TEXTURE_2D_ARRAY, gl.TEXTURE_MIN_FILTER, gl.LINEAR_MIPMAP_LINEAR);
    gl.texParameteri(gl.TEXTURE_2D_ARRAY, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D_ARRAY, gl.TEXTURE_WRAP_S, gl.REPEAT);
    gl.texParameteri(gl.TEXTURE_2D_ARRAY, gl.TEXTURE_WRAP_T, gl.REPEAT);
    var ext = gl.getExtension('EXT_texture_filter_anisotropic');
    if (ext) gl.texParameterf(gl.TEXTURE_2D_ARRAY, ext.TEXTURE_MAX_ANISOTROPY_EXT, Math.min(4, gl.getParameter(ext.MAX_TEXTURE_MAX_ANISOTROPY_EXT) || 1));
    gl.bindTexture(gl.TEXTURE_2D_ARRAY, null);
  }

  /* ---------------- 单位网格（非索引，已展开三角形） ---------------- */
  var UNIT = {};
  function mkMesh(pos, nrm, uv) { return { pos: new Float32Array(pos), nrm: new Float32Array(nrm), uv: new Float32Array(uv), count: pos.length / 3 }; }
  function initUnitMeshes() {
    // box
    (function () {
      var pos = [], nrm = [], uv = [];
      var faces = [
        { n: [0, 0, 1], c: [[-0.5, -0.5, 0.5], [0.5, -0.5, 0.5], [0.5, 0.5, 0.5], [-0.5, 0.5, 0.5]] },
        { n: [0, 0, -1], c: [[0.5, -0.5, -0.5], [-0.5, -0.5, -0.5], [-0.5, 0.5, -0.5], [0.5, 0.5, -0.5]] },
        { n: [1, 0, 0], c: [[0.5, -0.5, 0.5], [0.5, -0.5, -0.5], [0.5, 0.5, -0.5], [0.5, 0.5, 0.5]] },
        { n: [-1, 0, 0], c: [[-0.5, -0.5, -0.5], [-0.5, -0.5, 0.5], [-0.5, 0.5, 0.5], [-0.5, 0.5, -0.5]] },
        { n: [0, 1, 0], c: [[-0.5, 0.5, 0.5], [0.5, 0.5, 0.5], [0.5, 0.5, -0.5], [-0.5, 0.5, -0.5]] },
        { n: [0, -1, 0], c: [[-0.5, -0.5, -0.5], [0.5, -0.5, -0.5], [0.5, -0.5, 0.5], [-0.5, -0.5, 0.5]] }
      ];
      var uvs = [[0, 0], [1, 0], [1, 1], [0, 1]];
      for (var f = 0; f < 6; f++) {
        var face = faces[f], order = [0, 1, 2, 0, 2, 3];
        for (var k = 0; k < 6; k++) {
          var ci = order[k];
          pos.push(face.c[ci][0], face.c[ci][1], face.c[ci][2]);
          nrm.push(face.n[0], face.n[1], face.n[2]);
          uv.push(uvs[ci][0], uvs[ci][1]);
        }
      }
      UNIT.box = mkMesh(pos, nrm, uv);
    })();
    // cylinder
    (function () {
      var seg = 14, pos = [], nrm = [], uv = [];
      for (var i = 0; i < seg; i++) {
        var a0 = i / seg * TAU, a1 = (i + 1) / seg * TAU;
        var c0 = Math.cos(a0), s0 = Math.sin(a0), c1 = Math.cos(a1), s1 = Math.sin(a1);
        var p00 = [c0 * 0.5, -0.5, s0 * 0.5], p01 = [c1 * 0.5, -0.5, s1 * 0.5], p10 = [c0 * 0.5, 0.5, s0 * 0.5], p11 = [c1 * 0.5, 0.5, s1 * 0.5];
        var n0 = [c0, 0, s0], n1 = [c1, 0, s1];
        var u0 = i / seg, u1 = (i + 1) / seg;
        var tris = [[p00, n0, [u0, 0]], [p01, n1, [u1, 0]], [p11, n1, [u1, 1]], [p00, n0, [u0, 0]], [p11, n1, [u1, 1]], [p10, n0, [u0, 1]]];
        for (var t = 0; t < 6; t++) { pos.push(tris[t][0][0], tris[t][0][1], tris[t][0][2]); nrm.push(tris[t][1][0], tris[t][1][1], tris[t][1][2]); uv.push(tris[t][2][0], tris[t][2][1]); }
      }
      // caps
      for (var cap = 0; cap < 2; cap++) {
        var yy = cap ? 0.5 : -0.5, ny = cap ? 1 : -1;
        for (var j = 0; j < seg; j++) {
          var b0 = j / seg * TAU, b1 = (j + 1) / seg * TAU;
          var ctr = [0, yy, 0], q0 = [Math.cos(b0) * 0.5, yy, Math.sin(b0) * 0.5], q1 = [Math.cos(b1) * 0.5, yy, Math.sin(b1) * 0.5];
          var arr = cap ? [ctr, q1, q0] : [ctr, q0, q1];
          for (var m = 0; m < 3; m++) { pos.push(arr[m][0], arr[m][1], arr[m][2]); nrm.push(0, ny, 0); uv.push(arr[m][0] + 0.5, arr[m][2] + 0.5); }
        }
      }
      UNIT.cyl = mkMesh(pos, nrm, uv);
    })();
    // sphere
    (function () {
      var lon = 12, lat = 7, pos = [], nrm = [], uv = [];
      function sp(a, b) { var cl = Math.cos(b); return [cl * Math.cos(a) * 0.5, Math.sin(b) * 0.5, cl * Math.sin(a) * 0.5]; }
      for (var j = 0; j < lat; j++) {
        var b0 = -PI / 2 + j / lat * PI, b1 = -PI / 2 + (j + 1) / lat * PI;
        for (var i = 0; i < lon; i++) {
          var a0 = i / lon * TAU, a1 = (i + 1) / lon * TAU;
          var p00 = sp(a0, b0), p01 = sp(a1, b0), p10 = sp(a0, b1), p11 = sp(a1, b1);
          var n00 = [p00[0] * 2, p00[1] * 2, p00[2] * 2], n01 = [p01[0] * 2, p01[1] * 2, p01[2] * 2], n10 = [p10[0] * 2, p10[1] * 2, p10[2] * 2], n11 = [p11[0] * 2, p11[1] * 2, p11[2] * 2];
          var u0 = i / lon, u1 = (i + 1) / lon, v0 = j / lat, v1 = (j + 1) / lat;
          var tris = [[p00, n00, [u0, v0]], [p01, n01, [u1, v0]], [p11, n11, [u1, v1]], [p00, n00, [u0, v0]], [p11, n11, [u1, v1]], [p10, n10, [u0, v1]]];
          for (var t = 0; t < 6; t++) { pos.push(tris[t][0][0], tris[t][0][1], tris[t][0][2]); nrm.push(tris[t][1][0], tris[t][1][1], tris[t][1][2]); uv.push(tris[t][2][0], tris[t][2][1]); }
        }
      }
      UNIT.sphere = mkMesh(pos, nrm, uv);
    })();
    // sphereL：低面数球体（树冠/灌木）
    (function () {
      var lon = 8, lat = 5, pos = [], nrm = [], uv = [];
      function sp(a, b) { var cl = Math.cos(b); return [cl * Math.cos(a) * 0.5, Math.sin(b) * 0.5, cl * Math.sin(a) * 0.5]; }
      for (var j = 0; j < lat; j++) {
        var b0 = -PI / 2 + j / lat * PI, b1 = -PI / 2 + (j + 1) / lat * PI;
        for (var i = 0; i < lon; i++) {
          var a0 = i / lon * TAU, a1 = (i + 1) / lon * TAU;
          var p00 = sp(a0, b0), p01 = sp(a1, b0), p10 = sp(a0, b1), p11 = sp(a1, b1);
          var n00 = [p00[0] * 2, p00[1] * 2, p00[2] * 2], n01 = [p01[0] * 2, p01[1] * 2, p01[2] * 2], n10 = [p10[0] * 2, p10[1] * 2, p10[2] * 2], n11 = [p11[0] * 2, p11[1] * 2, p11[2] * 2];
          var u0 = i / lon, u1 = (i + 1) / lon, v0 = j / lat, v1 = (j + 1) / lat;
          var tris = [[p00, n00, [u0, v0]], [p01, n01, [u1, v0]], [p11, n11, [u1, v1]], [p00, n00, [u0, v0]], [p11, n11, [u1, v1]], [p10, n10, [u0, v1]]];
          for (var t = 0; t < 6; t++) { pos.push(tris[t][0][0], tris[t][0][1], tris[t][0][2]); nrm.push(tris[t][1][0], tris[t][1][1], tris[t][1][2]); uv.push(tris[t][2][0], tris[t][2][1]); }
        }
      }
      UNIT.sphereL = mkMesh(pos, nrm, uv);
    })();
    // cone（底 y=-0.5，尖 y=0.5）
    (function () {
      var seg = 14, pos = [], nrm = [], uv = [];
      var tip = [0, 0.5, 0];
      for (var i = 0; i < seg; i++) {
        var a0 = i / seg * TAU, a1 = (i + 1) / seg * TAU;
        var am = (a0 + a1) / 2;
        var p0 = [Math.cos(a0) * 0.5, -0.5, Math.sin(a0) * 0.5], p1 = [Math.cos(a1) * 0.5, -0.5, Math.sin(a1) * 0.5];
        var n0 = [Math.cos(a0) * 0.7, 0.5, Math.sin(a0) * 0.7], n1 = [Math.cos(a1) * 0.7, 0.5, Math.sin(a1) * 0.7], nm = [Math.cos(am) * 0.7, 0.5, Math.sin(am) * 0.7];
        var u0 = i / seg, u1 = (i + 1) / seg;
        var tris = [[p0, n0, [u0, 0]], [p1, n1, [u1, 0]], [tip, nm, [(u0 + u1) / 2, 1]]];
        for (var t = 0; t < 3; t++) { pos.push(tris[t][0][0], tris[t][0][1], tris[t][0][2]); nrm.push(tris[t][1][0], tris[t][1][1], tris[t][1][2]); uv.push(tris[t][2][0], tris[t][2][1]); }
        // base
        var btri = [[[0, -0.5, 0], [0, -1, 0], [0.5, 0.5]], [p0, [0, -1, 0], [0.5 + p0[0] * 0.5, 0.5 + p0[2] * 0.5]], [p1, [0, -1, 0], [0.5 + p1[0] * 0.5, 0.5 + p1[2] * 0.5]]];
        for (var b = 0; b < 3; b++) { pos.push(btri[b][0][0], btri[b][0][1], btri[b][0][2]); nrm.push(btri[b][1][0], btri[b][1][1], btri[b][1][2]); uv.push(btri[b][2][0], btri[b][2][1]); }
      }
      UNIT.cone = mkMesh(pos, nrm, uv);
    })();
  }

  /* ---------------- 几何构建器 ---------------- */
  function Builder() { this.a = []; this.count = 0; }
  /* push(meshName, M, sx,sy,sz, color, mat, opt) — opt: {emis, spec, tile, uvScale} */
  Builder.prototype.push = function (meshName, M, sx, sy, sz, color, mat, opt) {
    var mesh = UNIT[meshName];
    if (!mesh || !mesh.count) return;
    opt = opt || {};
    var nm = normalM3(M);
    var tile = opt.tile !== undefined ? opt.tile : 2.0;
    var emis = opt.emis || 0, spec = opt.spec || 0;
    var layer = (mat | 0);
    var col = color || [0.7, 0.7, 0.72];
    var a = this.a;
    var mp = mesh.pos, mn = mesh.nrm, mu = mesh.uv;
    var uvOx = opt.uvOff ? opt.uvOff[0] : 0, uvOy = opt.uvOff ? opt.uvOff[1] : 0;
    var uvMx = opt.uvScale ? opt.uvScale[0] : 1, uvMy = opt.uvScale ? opt.uvScale[1] : 1;
    var isBox = meshName === 'box';
    for (var i = 0; i < mesh.count; i++) {
      var lx = mp[i * 3], ly = mp[i * 3 + 1], lz = mp[i * 3 + 2];
      var wx = M[0] * lx + M[4] * ly + M[8] * lz + M[12];
      var wy = M[1] * lx + M[5] * ly + M[9] * lz + M[13];
      var wz = M[2] * lx + M[6] * ly + M[10] * lz + M[14];
      var nx0 = mn[i * 3], ny0 = mn[i * 3 + 1], nz0 = mn[i * 3 + 2];
      var nx = nm[0] * nx0 + nm[3] * ny0 + nm[6] * nz0;
      var ny = nm[1] * nx0 + nm[4] * ny0 + nm[7] * nz0;
      var nz = nm[2] * nx0 + nm[5] * ny0 + nm[8] * nz0;
      var nl = Math.sqrt(nx * nx + ny * ny + nz * nz) || 1;
      nx /= nl; ny /= nl; nz /= nl;
      var u, v;
      if (isBox && tile > 0) {
        if (ny0 > 0.5 || ny0 < -0.5) { u = lx * sx / tile; v = lz * sz / tile; }
        else if (nx0 > 0.5 || nx0 < -0.5) { u = lz * sz / tile; v = ly * sy / tile; }
        else { u = lx * sx / tile; v = ly * sy / tile; }
        u += uvOx; v += uvOy;
      } else if (tile > 0) {
        var uw = Math.max(sx, sz) * 3.14159 / tile;
        u = mu[i * 2] * uw * uvMx + uvOx; v = mu[i * 2 + 1] * (sy / tile) * uvMy + uvOy;
      } else {
        u = mu[i * 2] * uvMx + uvOx; v = mu[i * 2 + 1] * uvMy + uvOy;
      }
      a.push(wx, wy, wz, nx, ny, nz, u, v, col[0], col[1], col[2], layer, emis, spec);
      this.count++;
    }
  };
  /* 便捷添加：pm 父矩阵（可为 null），局部 T*Ry*Rx*Rz*S */
  Builder.prototype.add = function (meshName, pm, px, py, pz, sx, sy, sz, rx, ry, rz, color, mat, opt) {
    var L = mk(px, py, pz, sx, sy, sz, rx || 0, ry || 0, rz || 0);
    var M = pm ? mMul(pm, L) : L;
    this.push(meshName, M, sx, sy, sz, color, mat, opt);
  };
  Builder.prototype.array = function () { return new Float32Array(this.a); };

  /* ---------------- UI 事件绑定 ---------------- */
  function bindUIEvents() {
    function click(id, fn) {
      var e = $(id);
      if (e) e.addEventListener('click', function (ev) { try { fn(ev); } catch (err) { logErr(err); } });
    }
    function change(id, fn) {
      var e = $(id);
      if (e) e.addEventListener('change', function (ev) { try { fn(ev); } catch (err) { logErr(err); } });
    }
    function input(id, fn) {
      var e = $(id);
      if (e) e.addEventListener('input', function (ev) { try { fn(ev); } catch (err) { logErr(err); } });
    }
    click('xwBack', function () { close(); });
    click('xwClose', function () { close(); });
    click('xwPlay', togglePlay);
    click('xwReset', function () { resetCamera(true); toast('相机已复位'); });
    click('xwCruise', toggleCruise);
    click('xwFly', toggleFly);
    click('xwFull', toggleFull);
    click('xwDockMin', toggleDock);
    click('xwQuality', toggleQuality);
    click('xwGestureBtn', function () {
      var g = window.XZGesture2;
      if (g && typeof g.start === 'function') { try { g.start(); } catch (e) { toast('手势模块调用失败：' + errMsg(e)); } }
      else toast('手势控制模块尚未就绪，请稍后重试');
    });
    click('xwDeicticBtn', function () {
      var d = window.XZDeictic;
      if (d && typeof d.open === 'function') { try { d.open(); } catch (e) { toast('指认标注模块调用失败：' + errMsg(e)); } }
      else toast('指认语义标注模块尚未就绪，请稍后重试');
    });
    click('xwGenBtn', openWorldGen);
    click('xwGenEmpty', openWorldGen);
    click('xwRefreshEmpty', function () { refreshWorld(false); });
    click('xwViewerClose', closeViewer);
    var lb = document.querySelectorAll('#xwLayer [data-layer]');
    for (var i = 0; i < lb.length; i++) {
      (function (btn) {
        btn.addEventListener('click', function () {
          var k = btn.getAttribute('data-layer');
          state.layers[k] = !state.layers[k];
          syncLayerUI();
          if (k === 'media') { var alb = $('xwAlbum'); if (alb) alb.classList.toggle('show', !!state.layers.media && alb.childNodes.length > 1); }
          if (k === 'splats' && state.layers.splats && state.splatData) sortSplatsSoon(true);
        });
      })(lb[i]);
    }
    change('xwCase', function (ev) {
      var cid = ev.target.value;
      if (!cid) return;
      state.caseId = cid;
      loadWorldsForCase(cid);
    });
    change('xwSceneSel', function (ev) {
      var id = ev.target.value;
      if (!id) return;
      loadScene(id);
    });
    change('xwTimeSel', function (ev) { setTimeOfDay(ev.target.value); });
    change('xwWeatherSel', function (ev) { setWeather(ev.target.value); });
    input('xwHour', function (ev) {
      state.hour = clamp(num(ev.target.value, 12), 0, 24);
      try { $('xwHourLbl').textContent = hourLabel(state.hour); $('xwTimeSel').value = hourToTimeOfDay(state.hour); } catch (e) {}
    });
    input('xwSplatOp', function (ev) {
      state.splatOpacity = clamp(num(ev.target.value, 1), 0, 1);
      try { $('xwSplatOpLbl').textContent = Math.round(state.splatOpacity * 100) + '%'; } catch (e) {}
    });
    input('xwFogSl', function (ev) {
      state.fogBase = clamp(num(ev.target.value, 0.2), 0, 1);
      try { $('xwFogLbl').textContent = Math.round(state.fogBase * 100) + '%'; } catch (e) {}
    });
    try {
      window.addEventListener('keydown', onWindowKeyDown);
      window.addEventListener('keyup', onWindowKeyUp);
      window.addEventListener('resize', function () { resizeCanvas(false); });
      document.addEventListener('visibilitychange', function () {
        if (document.hidden && state.open) pauseAllVideos();
      });
      window.addEventListener('pagehide', function () { try { stopLoop(); } catch (e) {} });
    } catch (e) {}
  }
  function onWindowKeyDown(e) {
    if (!state.open) return;
    var tag = (e.target && e.target.tagName) ? e.target.tagName.toUpperCase() : '';
    if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT') {
      if (e.key === 'Escape') { try { e.target.blur(); } catch (e2) {} }
      return;
    }
    if (e.key === 'Escape') {
      if ($('xwViewer') && $('xwViewer').classList.contains('show')) { closeViewer(); return; }
      if (state.fly) { toggleFly(); return; }
      close();
      return;
    }
    if (e.code) {
      keyState[e.code] = true;
      if (state.open && (e.code === 'Space' || e.code.indexOf('Arrow') === 0)) {
        try { e.preventDefault(); } catch (e3) {}
      }
    }
  }
  function onWindowKeyUp(e) { if (e.code) keyState[e.code] = false; }

  /* ---------------- UI 动作 ---------------- */
  function togglePlay() {
    state.playing = !state.playing;
    var b = $('xwPlay');
    if (b) { b.textContent = state.playing ? '⏸ 暂停' : '▶ 播放'; b.classList.toggle('on', state.playing); }
    if (state.playing) { resumeAllVideos(); } else { pauseAllVideos(); }
  }
  function toggleCruise() {
    state.cruise = !state.cruise;
    var b = $('xwCruise'); if (b) b.classList.toggle('on', state.cruise);
  }
  function toggleFly() {
    var b = $('xwFly');
    if (!state.fly) {
      var vi = getViewInfo();
      cam.pX = vi.eye[0]; cam.pY = vi.eye[1]; cam.pZ = vi.eye[2];
      cam.sPX = cam.pX; cam.sPY = cam.pY; cam.sPZ = cam.pZ;
      cam.yaw = cam.sYaw; cam.pitch = cam.sPitch;
      state.fly = true;
    } else {
      var cp = Math.cos(cam.sPitch);
      var dist = clamp(cam.sDist, 4, 40);
      cam.tX = cam.sPX + Math.sin(cam.sYaw) * cp * dist;
      cam.tY = Math.max(0.5, cam.sPY + Math.sin(cam.sPitch) * dist);
      cam.tZ = cam.sPZ + Math.cos(cam.sYaw) * cp * dist;
      cam.sTX = cam.tX; cam.sTY = cam.tY; cam.sTZ = cam.tZ;
      cam.dist = dist; cam.sDist = dist;
      state.fly = false;
    }
    if (b) b.classList.toggle('on', state.fly);
    var hint = $('xwHint');
    if (hint) hint.innerHTML = state.fly
      ? '<b>自由探索</b>：WASD 移动 · Q/E 升降 · 鼠标拖动转向 · Shift 加速 · Esc 退出'
      : '左键拖动旋转 · 右键/Shift 平移 · 滚轮缩放 · 单击拾取 · 双击复位';
    viewInfo = null;
  }
  function toggleFull() {
    try {
      if (!document.fullscreenElement) { if (layerEl && layerEl.requestFullscreen) layerEl.requestFullscreen(); }
      else if (document.exitFullscreen) document.exitFullscreen();
    } catch (e) {}
  }
  function toggleDock() {
    var d = $('xwDock'); if (!d) return;
    var min = d.classList.toggle('min');
    var b = $('xwDockMin'); if (b) b.textContent = min ? '展开' : '收起';
  }
  function toggleQuality() {
    state.quality = state.quality === 'high' ? 'smooth' : 'high';
    var b = $('xwQuality'); if (b) b.textContent = state.quality === 'high' ? '画质：高清' : '画质：流畅';
    try { applySplatQuality(); } catch (e) { logErr(e); }
    toast(state.quality === 'high' ? '已切换高清画质（更多高斯泼溅）' : '已切换流畅画质（提升帧率）');
  }
  function toggleLayer(k, on) {
    if (on === undefined) state.layers[k] = !state.layers[k]; else state.layers[k] = !!on;
    syncLayerUI();
  }
  function setTimeOfDay(tod) {
    var h = timeOfDayToHour(tod);
    state.hour = h;
    syncTimeUI();
  }
  function setWeather(w) {
    var ok = { clear: 1, rain: 1, snow: 1, fog: 1 };
    state.weather = ok[w] ? w : 'clear';
    syncTimeUI();
  }
  function refreshHudNow() { updateStatsUI(); }

  /* ---------------- 环境与光照计算 ---------------- */
  var SKY_KEYS = [
    { h: 0.0, top: [0.010, 0.020, 0.060], bot: [0.045, 0.060, 0.135], amb: [0.070, 0.095, 0.165], gnd: [0.030, 0.035, 0.055] },
    { h: 4.8, top: [0.012, 0.024, 0.070], bot: [0.060, 0.070, 0.150], amb: [0.075, 0.098, 0.170], gnd: [0.035, 0.040, 0.060] },
    { h: 6.0, top: [0.110, 0.140, 0.340], bot: [0.780, 0.430, 0.300], amb: [0.230, 0.230, 0.330], gnd: [0.120, 0.100, 0.100] },
    { h: 8.0, top: [0.200, 0.400, 0.780], bot: [0.720, 0.800, 0.900], amb: [0.500, 0.560, 0.680], gnd: [0.240, 0.220, 0.200] },
    { h: 12.5, top: [0.160, 0.380, 0.820], bot: [0.660, 0.800, 0.940], amb: [0.560, 0.640, 0.780], gnd: [0.270, 0.250, 0.220] },
    { h: 16.8, top: [0.200, 0.400, 0.780], bot: [0.780, 0.780, 0.820], amb: [0.520, 0.560, 0.680], gnd: [0.250, 0.220, 0.190] },
    { h: 18.3, top: [0.160, 0.160, 0.400], bot: [0.950, 0.460, 0.260], amb: [0.300, 0.250, 0.320], gnd: [0.140, 0.110, 0.100] },
    { h: 19.6, top: [0.030, 0.050, 0.150], bot: [0.160, 0.150, 0.260], amb: [0.110, 0.120, 0.200], gnd: [0.050, 0.050, 0.080] },
    { h: 21.0, top: [0.010, 0.020, 0.060], bot: [0.050, 0.065, 0.140], amb: [0.070, 0.095, 0.165], gnd: [0.030, 0.035, 0.055] },
    { h: 24.0, top: [0.010, 0.020, 0.060], bot: [0.045, 0.060, 0.135], amb: [0.070, 0.095, 0.165], gnd: [0.030, 0.035, 0.055] }
  ];
  function envAt(hour, weather) {
    hour = ((hour % 24) + 24) % 24;
    var i = 0;
    while (i < SKY_KEYS.length - 2 && hour >= SKY_KEYS[i + 1].h) i++;
    var a = SKY_KEYS[i], b = SKY_KEYS[i + 1];
    var f = clamp((hour - a.h) / Math.max(0.0001, b.h - a.h), 0, 1);
    var top = mixc(a.top, b.top, f), bot = mixc(a.bot, b.bot, f), amb = mixc(a.amb, b.amb, f), gnd = mixc(a.gnd, b.gnd, f);
    // 太阳轨迹
    var tt = (hour - 6) / 12;
    var sinElev = Math.sin(tt * PI);
    var elev = sinElev * 1.05;
    var az = (tt - 0.5) * 2.3 + 0.5;
    var ce = Math.cos(elev);
    var sunDir = [Math.sin(az) * ce, Math.sin(elev), Math.cos(az) * ce];
    if (Math.abs(sunDir[0]) + Math.abs(sunDir[1]) + Math.abs(sunDir[2]) < 0.01) sunDir = [0.3, 0.5, 0.8];
    var night = 1 - smoothstep(-0.06, 0.22, sinElev);
    var splatTint = [1 - 0.46 * night, 1 - 0.38 * night, 1 - 0.14 * night];
    if (weather === 'rain') splatTint = scalec(splatTint, 0.74);
    else if (weather === 'snow' || weather === 'fog') splatTint = scalec(splatTint, 0.88);
    var sunI = smoothstep(0.0, 0.22, sinElev) * (0.52 + 0.78 * clamp(sinElev, 0, 1));
    var sunCol = mixc([1.0, 0.46, 0.20], [1.0, 0.96, 0.88], smoothstep(0.04, 0.5, sinElev));
    // 夜间月光（冷色微弱方向光，让建筑/角色有轮廓层次）
    var moonLight = scalec([0.26, 0.34, 0.52], 0.17 * night * (weather === 'rain' ? 0.35 : (weather === 'fog' ? 0.6 : 1.0)));
    var moonDir = [-sunDir[0], Math.max(0.3, 0.55 + (-sinElev) * 0.4), -sunDir[2] + 0.2];
    var ml = Math.hypot(moonDir[0], moonDir[1], moonDir[2]) || 1;
    moonDir = [moonDir[0] / ml, moonDir[1] / ml, moonDir[2] / ml];
    var cloud = 0.36, sunMul = 1, ambMul = 1, fogAdd = 0.0, wet = 0, windAdd = 0, expMul = 1, fogTint = [0.72, 0.76, 0.82];
    if (weather === 'rain') { cloud = 0.94; sunMul = 0.34; ambMul = 0.70; fogAdd = 0.018; wet = 1; windAdd = 0.28; expMul = 0.94; fogTint = [0.52, 0.58, 0.66]; }
    else if (weather === 'snow') { cloud = 0.84; sunMul = 0.5; ambMul = 0.9; fogAdd = 0.014; wet = 0.15; windAdd = 0.08; expMul = 1.0; fogTint = [0.80, 0.84, 0.90]; }
    else if (weather === 'fog') { cloud = 0.55; sunMul = 0.58; ambMul = 0.82; fogAdd = 0.062; wet = 0.3; windAdd = -0.05; expMul = 0.98; fogTint = [0.66, 0.70, 0.76]; }
    // 天气对天空影响
    if (weather === 'rain') { top = scalec(top, 0.62); bot = scalec(mixc(bot, fogTint, 0.5), 0.8); }
    else if (weather === 'snow') { var snw = mixc(scalec(bot, 0.9), [0.72, 0.78, 0.86], 0.45); top = mixc(scalec(top, 0.85), [0.42, 0.48, 0.58], 0.35); bot = snw; }
    else if (weather === 'fog') { top = mixc(scalec(top, 0.85), [0.45, 0.5, 0.56], 0.4); bot = mixc(scalec(bot, 0.9), fogTint, 0.55); }
    // 场景自带天空色：初始时刻附近按权重混合
    if (state.envSkyTop && state.envSkyBot) {
      var wgt = clamp(1 - Math.abs(hour - state.envHour0) / 2.5, 0, 1) * 0.55;
      if (wgt > 0.001) { top = mixc(top, state.envSkyTop, wgt); bot = mixc(bot, state.envSkyBot, wgt); }
    }
    var fogDensity = (0.0038 + state.fogBase * 0.02 + fogAdd) * (1 - night * 0.15);
    var fogColor = mixc(bot, fogTint, 0.3 + fogAdd * 8);
    if (night > 0.5) fogColor = mixc(fogColor, [0.035, 0.045, 0.085], (night - 0.5) * 0.5);
    var wind = clamp(state.wind + windAdd, 0, 1.5);
    return {
      hour: hour, night: night, sunDir: sunDir, sunColor: addc(scalec(sunCol, sunI * sunMul), moonLight), sunI: sunI * sunMul, sunRawColor: sunCol,
      moonDir: moonDir, skyTop: top, skyBot: bot,
      skyAmb: scalec(amb, ambMul), groundAmb: scalec(gnd, ambMul),
      fogColor: fogColor, fogDensity: fogDensity, exposure: state.exposure * expMul,
      cloud: cloud, wind: wind, wet: wet, splatTint: splatTint,
      windowGlow: 0.22 + night * 3.0, lamp: clamp(0.06 + night * 0.98, 0, 1)
    };
  }

  /* ---------------- 场景加载 ---------------- */
  function extractScene(d) {
    if (!d || typeof d !== 'object') return null;
    if (d.world && typeof d.world === 'object') return d.world;
    if (d.scene && typeof d.scene === 'object') return d.scene;
    if (d.data && typeof d.data === 'object' && (d.data.structures || d.data.actors || d.data.splats || d.data.media)) return d.data;
    if (d.structures || d.actors || d.splats || d.media || d.environment) return d;
    return null;
  }
  function extractList(d) {
    if (!d) return [];
    if (Array.isArray(d)) return d;
    var k = ['worlds', 'items', 'list', 'scenes', 'records'];
    for (var i = 0; i < k.length; i++) if (Array.isArray(d[k[i]])) return d[k[i]];
    return [];
  }
  /* scene.world.get 返回 { ok, id, title, case_id, scene:{...} }，这里补全根字段 */
  function sceneFromGetResponse(d) {
    var sc = extractScene(d);
    if (sc && d && typeof d === 'object' && d.scene === sc) {
      if (!sc.id || !sc.title || !sc.case_id) {
        var copy = {};
        for (var k in sc) if (Object.prototype.hasOwnProperty.call(sc, k)) copy[k] = sc[k];
        if (!copy.id && d.id) copy.id = d.id;
        if (!copy.title && d.title) copy.title = d.title;
        if (!copy.case_id && d.case_id) copy.case_id = d.case_id;
        if (!copy.source && d.source) copy.source = { mode: d.source };
        sc = copy;
      }
    }
    return sc;
  }
  function normalizeScene(raw) {
    raw = raw || {};
    var env = (raw.environment && typeof raw.environment === 'object') ? raw.environment : {};
    var b = (raw.bounds && typeof raw.bounds === 'object') ? raw.bounds : {};
    var sc = {
      version: num(raw.version, 1), id: String(raw.id || raw.world_id || ('world_' + Date.now())),
      case_id: String(raw.case_id || state.caseId || ''),
      title: String(raw.title || '案件现场实景世界'),
      source: (raw.source && typeof raw.source === 'object') ? raw.source : {},
      bounds: { x: clamp(num(b.x, 1), 0.2, 4), y: clamp(num(b.y, 1), 0.2, 4), z: clamp(num(b.z, 1), 0.2, 4) },
      indoor: !!raw.indoor,
      environment: {
        time_of_day: ['night', 'dawn', 'day', 'dusk'].indexOf(String(env.time_of_day || '').toLowerCase()) >= 0 ? String(env.time_of_day).toLowerCase() : 'night',
        weather: ['clear', 'rain', 'snow', 'fog'].indexOf(String(env.weather || '').toLowerCase()) >= 0 ? String(env.weather).toLowerCase() : 'clear',
        wind: clamp(num(env.wind, 0.35), 0, 1.5), fog: clamp(num(env.fog, 0.25), 0, 1), exposure: clamp(num(env.exposure, 1), 0.3, 3),
        sky_top: Array.isArray(env.sky_top) ? normColor(env.sky_top) : null,
        sky_bottom: Array.isArray(env.sky_bottom) ? normColor(env.sky_bottom) : null,
        sun_dir: Array.isArray(env.sun_dir) ? env.sun_dir : null,
        sun_color: Array.isArray(env.sun_color) ? normColor(env.sun_color) : null,
        sun_intensity: num(env.sun_intensity, 1)
      },
      splats: Array.isArray(raw.splats) ? raw.splats : [],
      media: Array.isArray(raw.media) ? raw.media : [],
      structures: Array.isArray(raw.structures) ? raw.structures : [],
      actors: Array.isArray(raw.actors) ? raw.actors : [],
      events: Array.isArray(raw.events) ? raw.events : [],
      anchors: Array.isArray(raw.anchors) ? raw.anchors : [],
      photoRoom: (raw.photoRoom && typeof raw.photoRoom === 'object') ? raw.photoRoom : null,
      roomModel: (raw.roomModel && typeof raw.roomModel === 'object') ? raw.roomModel : null
    };
    return sc;
  }
  function applyEnvFromScene(sc) {
    var env = sc.environment;
    state.hour = timeOfDayToHour(env.time_of_day);
    state.initHour = state.hour; state.envHour0 = state.hour;
    state.weather = env.weather;
    state.wind = env.wind;
    state.fogBase = clamp(env.fog, 0, 1);
    state.exposure = env.exposure;
    state.envSkyTop = env.sky_top;
    state.envSkyBot = env.sky_bottom;
    syncTimeUI();
  }
  function applyScene(raw) {
    var sc = normalizeScene(raw);
    // 释放旧场景资源
    disposePhotoRoom();
    disposeSplats();
    disposeMedia();
    disposeAlbum();
    clearViewer();
    state.scene = sc; state.sceneRaw = raw;
    state.worldId = sc.id; state.title = sc.title;
    if (sc.case_id) state.caseId = sc.case_id;
    state.bs = null;
    var bs = getBS();
    logErrOnce('scene');
    applyEnvFromScene(sc);
    state.markers = [];
    state.anchors = [];
    var arrA = sc.anchors;
    for (var i = 0; i < arrA.length; i++) {
      var a = arrA[i] || {};
      var kind = String(a.kind || 'other').toLowerCase();
      var lbl = String(a.label || a.name || a.title || '');
      state.anchors.push({
        id: String(a.id || ('anchor_' + i)), label: lbl || ('标注 ' + (i + 1)), kind: kind,
        x: clamp(num(a.x, 0.5), -0.5, 1.5), y: clamp(num(a.y, 0.2), -0.5, 1.5), z: clamp(num(a.z, 0.5), -0.5, 1.5),
        note: String(a.note || ''), evidence_id: a.evidence_id ? String(a.evidence_id) : ''
      });
    }
    state.events = [];
    var maxT = 0;
    for (var e = 0; e < sc.events.length; e++) {
      var ev = sc.events[e] || {};
      var pt = vec3n(ev.pos, [0.5, 0.1, 0.5]);
      state.events.push({ t: Math.max(0, num(ev.t, 0)), type: String(ev.type || 'trace').toLowerCase(), x: pt[0], y: pt[1], z: pt[2], label: String(ev.label || ''), evidence_id: ev.evidence_id ? String(ev.evidence_id) : '' });
      if (num(ev.t, 0) > maxT) maxT = num(ev.t, 0);
    }
    state.duration = Math.max(24, maxT + 8);
    state.worldT = 0;
    state.playing = true;
    try { var pb = $('xwPlay'); if (pb) { pb.textContent = '⏸ 暂停'; pb.classList.add('on'); } } catch (e0) {}
    state.picking = null; state.hover = null; state.hoverCtx = null;
    // 相机
    resetCamera(true);
    // 构建静态结构
    setStatus('正在构建场景结构…', false, true);
    buildStatic(sc);
    // 动态角色
    buildActors(sc);
    try { buildActorsGeometry(state.worldT); } catch (eA) { logErr(eA); }
    // 媒体
    buildMedia(sc);
    buildAlbum(sc);
    // 3DGS 异步
    loadSplats(sc);
    // UI
    state.ready = true;
    emptyState.kind = 'none';
    showEmpty('none');
    updateTitleUI();
    syncLayerUI();
    if (state.splat.loading) {
      // 保留 loadSplats 设置的加载提示
    } else if (!sc.splats.length || !splatEntryModelId(sc)) {
      if (sc.structures.length || sc.actors.length || sc.media.length) setStatus('');
      else setStatus('场景为空：未包含结构、角色、媒体或 3DGS 模型', true);
    } else {
      setStatus('');
    }
    refreshHudNow();
    emit('scene', sc);
    emit('ready', { id: sc.id, counts: getCounts() });
  }
  function logErrOnce(k) { logErrOnce[k] = true; }
  function getCounts() {
    return {
      splats: state.splat.count || 0,
      structures: state.structures.length,
      actors: state.actors.length,
      media: state.media.length
    };
  }
  function updateTitleUI() {
    try {
      var t = $('xwTitle'); if (t) t.textContent = state.title || '实景世界';
      var s = $('xwSub'); if (s) {
        var sc = state.scene;
        var modeRaw = sc && sc.source && sc.source.mode ? sc.source.mode : 'procedural';
        var mode = modeRaw === 'realroom' ? '真实房间融合' : (modeRaw === 'hybrid' ? '3DGS 混合' : (modeRaw === 'ai' ? 'AI 辅助' : '程序化'));
        var parts = [];
        if (state.caseId) parts.push('案件 ' + state.caseId);
        parts.push('来源 ' + mode);
        if (sc) parts.push('结构 ' + sc.structures.length + ' · 角色 ' + sc.actors.length + ' · 媒体 ' + sc.media.length + (sc.splats.length ? ' · 3DGS' : ''));
        s.textContent = parts.join(' · ');
      }
    } catch (e) {}
  }
  function openWorldGen() {
    var g = window.XZWorldGen;
    if (g && typeof g.openPanel === 'function') {
      try { g.openPanel(state.caseId || ''); return; } catch (e) { toast('打开世界生成器失败：' + errMsg(e)); return; }
    }
    toast('AI 世界生成模块尚未就绪，请稍后重试');
  }
  function refreshWorld(initial) {
    loadCasesList().then(function () {
      var cid = state.caseId;
      if (!cid) {
        var sel = $('xwCase');
        if (sel && sel.value) { cid = sel.value; state.caseId = cid; }
      }
      if (!cid) {
        emptyState.kind = 'empty';
        showEmpty('empty', '尚未选择案件', '请选择案件，或等待 AI 世界生成器创建实景世界。');
        setStatus('');
        return;
      }
      loadWorldsForCase(cid, initial);
    });
  }
  function loadCasesList() {
    return apiGet('/cases', 5000).then(function (d) {
      var list = Array.isArray(d.cases) ? d.cases : [];
      state.cases = list;
      var sel = $('xwCase');
      if (sel && list.length) {
        sel.innerHTML = '';
        list.forEach(function (c) {
          var o = document.createElement('option');
          o.value = String(c.id);
          o.textContent = (c.case_no ? c.case_no + ' · ' : '') + (c.title || c.id);
          sel.appendChild(o);
        });
        var found = false;
        for (var i = 0; i < sel.options.length; i++) if (sel.options[i].value === String(state.caseId)) found = true;
        if (!found && !state.caseId) state.caseId = String(list[0].id);
        if (state.caseId) sel.value = String(state.caseId);
      }
    }).catch(function (e) {
      // 离线/测试环境：保留当前案件
      var sel = $('xwCase');
      if (sel && (!sel.options.length || (sel.options.length === 1 && !sel.options[0].value))) {
        sel.innerHTML = '';
        var o = document.createElement('option');
        o.value = state.caseId || '';
        o.textContent = state.caseId || '（未连接后端）';
        sel.appendChild(o);
        if (state.caseId) sel.value = state.caseId;
      }
    });
  }
  function loadWorldsForCase(cid, keepStatus) {
    if (!keepStatus) setStatus('正在加载已保存的实景世界…', false, true);
    showEmpty('none');
    return actionCall('scene.world.list', { case_id: cid }).then(function (d) {
      var list = extractList(d);
      var sel = $('xwSceneSel');
      if (list.length) {
        if (sel) {
          sel.innerHTML = '';
          list.forEach(function (w, i) {
            var o = document.createElement('option');
            o.value = String(w.id || w.world_id || i);
            o.textContent = String(w.title || ('实景世界 ' + (i + 1)));
            sel.appendChild(o);
          });
        }
        // 列表项本身就可能包含完整场景（后端摘要列表的 structures 为数字计数，需判断数组）
        var first = list[0];
        var listLooksScene = first && (Array.isArray(first.structures) || Array.isArray(first.actors) || Array.isArray(first.splats) || Array.isArray(first.media) || (first.environment && typeof first.environment === 'object'));
        if (listLooksScene) {
          if (sel) sel.value = String(first.id || first.world_id || 0);
          applyScene(first);
          return;
        }
        var wid = String(first.id || first.world_id || '');
        if (wid) return loadWorldById(wid, true);
      }
      // 无列表：直接按 case_id 取最新
      return actionCall('scene.world.get', { case_id: cid }).then(function (d2) {
        var sc = sceneFromGetResponse(d2);
        if (sc) { applyScene(sc); return; }
        state.ready = false;
        setStatus('');
        showEmpty('empty', '尚未生成实景世界', '当前案件还没有保存的实景世界。可以点击下方「AI 生成世界」，把 3DGS 扫描、现场照片/视频与程序化场景融合成可自由探索的动态世界。');
      });
    }).catch(function (e) {
      state.ready = false;
      setStatus('');
      showEmpty('empty', '尚未生成实景世界', '无法获取世界列表（' + errMsg(e) + '）。可尝试刷新，或使用「AI 生成世界」创建。');
    });
  }
  function loadWorldById(wid, keepStatus) {
    if (!keepStatus) setStatus('正在加载实景世界…', false, true);
    return actionCall('scene.world.get', { id: wid }).then(function (d) {
      var sc = sceneFromGetResponse(d);
      if (!sc) {
        setStatus('未找到该实景世界' + (d && d.message ? '：' + d.message : ''), true);
        return;
      }
      var sel = $('xwSceneSel'); if (sel) sel.value = String(wid);
      applyScene(sc);
    }, function (e) {
      setStatus('加载失败：' + errMsg(e), true);
    });
  }
  function disposeAll() {
    disposePhotoRoom();
    disposeSplats();
    disposeMedia();
    try {
      if (res.sOpaque && res.sOpaque.buf) { gl.deleteBuffer(res.sOpaque.buf); gl.deleteVertexArray(res.sOpaque.vao); }
      if (res.sTrans && res.sTrans.buf) { gl.deleteBuffer(res.sTrans.buf); gl.deleteVertexArray(res.sTrans.vao); }
      if (res.dActors && res.dActors.buf) { gl.deleteBuffer(res.dActors.buf); gl.deleteVertexArray(res.dActors.vao); }
    } catch (e) {}
    res.sOpaque = null; res.sTrans = null; res.dActors = null;
    state.scene = null; state.ready = false; state.structOBB = []; state.structLabels = [];
    state.actors = []; state.media = []; state.anchors = []; state.markers = []; state.events = [];
    state.pointLights = []; state.splat = { count: 0, loaded: false, loading: false, name: '', error: '', cap: 0, cleanInfo: null };
    state.picking = null;
  }

  /* ---------------- 结构场景（Blender-lite 程序化几何） ---------------- */
  var FLAT_KINDS = { floor: 1, road: 1, sidewalk: 1, water: 1, runway: 1 };
  var KIND_ALIAS = {
    house: 'building', block: 'building', room: 'room', wall: 'wall', floor: 'floor', road: 'road', street: 'road', sidewalk: 'sidewalk',
    window: 'window', door: 'door', shelf: 'shelf', bookshelf: 'shelf', crate: 'crate', box: 'crate', table: 'table', desk: 'desk', bed: 'bed',
    container: 'container', dock: 'dock', pier: 'dock', water: 'water', river: 'water', lake: 'water', runway: 'runway', sign: 'sign',
    elevator: 'elevator', lift: 'elevator', stairs: 'stairs', stair: 'stairs', staircase: 'stairs'
  };
  function canonKind(k) {
    var s = String(k || 'other').toLowerCase().replace(/[\s_-]+/g, '');
    if (KIND_ALIAS[s]) return KIND_ALIAS[s];
    if (s.indexOf('build') >= 0) return 'building';
    if (s.indexOf('window') >= 0) return 'window';
    if (s.indexOf('road') >= 0) return 'road';
    if (s.indexOf('water') >= 0) return 'water';
    if (s.indexOf('shelf') >= 0) return 'shelf';
    if (s.indexOf('crate') >= 0 || s.indexOf('box') >= 0) return 'crate';
    if (s.indexOf('table') >= 0) return 'table';
    if (s.indexOf('desk') >= 0) return 'desk';
    if (s.indexOf('stair') >= 0) return 'stairs';
    if (s.indexOf('door') >= 0) return 'door';
    if (s.indexOf('wall') >= 0) return 'wall';
    if (s.indexOf('floor') >= 0) return 'floor';
    if (s.indexOf('container') >= 0) return 'container';
    if (s.indexOf('dock') >= 0 || s.indexOf('pier') >= 0) return 'dock';
    return 'other';
  }
  function normRot3(rot) {
    var r = [0, 0, 0];
    if (Array.isArray(rot)) {
      for (var i = 0; i < 3; i++) {
        var v = num(rot[i], 0);
        if (Math.abs(v) > 6.6) v = v * PI / 180;
        r[i] = v;
      }
    }
    return r;
  }
  function vec3n(v, def) {
    if (Array.isArray(v)) return [num(v[0], def[0]), num(v[1], def[1]), num(v[2], def[2])];
    if (v && typeof v === 'object') return [num(v.x, def[0]), num(v.y, def[1]), num(v.z, def[2])];
    return def.slice();
  }
  function structColor(s, kind) {
    var c = null;
    if (s.color !== undefined) c = normColor(s.color);
    else if (s.color_hex) c = hexToRgb(s.color_hex);
    if (c) return c;
    switch (kind) {
      case 'building': return [0.72, 0.70, 0.66];
      case 'wall': case 'room': return [0.74, 0.72, 0.68];
      case 'floor': return [0.78, 0.78, 0.76];
      case 'road': case 'runway': return [0.62, 0.64, 0.68];
      case 'sidewalk': return [0.80, 0.80, 0.82];
      case 'water': return [0.55, 0.75, 0.85];
      case 'crate': case 'table': case 'desk': case 'bed': case 'dock': case 'shelf': return [0.62, 0.46, 0.30];
      case 'container': return [0.72, 0.30, 0.20];
      case 'door': return [0.45, 0.30, 0.18];
      case 'window': return [1.0, 0.84, 0.58];
      case 'container_': return [0.6, 0.6, 0.62];
      case 'elevator': return [0.55, 0.60, 0.66];
      case 'sign': return [0.18, 0.36, 0.62];
      default: return [0.68, 0.70, 0.73];
    }
  }
  function defaultTexture(kind) {
    switch (kind) {
      case 'floor': return 'tile';
      case 'room': return 'brick';
      case 'wall': return 'concrete';
      case 'building': return 'concrete';
      case 'road': case 'runway': return 'road';
      case 'sidewalk': return 'tile';
      case 'water': return 'water';
      case 'dock': case 'crate': case 'shelf': case 'bed': return 'wood';
      case 'table': case 'desk': return 'wood';
      case 'container': case 'elevator': return 'metal';
      case 'door': return 'wood';
      case 'sign': return 'metal';
      default: return 'none';
    }
  }
  var LIGHT_COLORS = { warm: [1.0, 0.72, 0.38], cool: [0.55, 0.8, 1.0], red: [1.0, 0.22, 0.18], blue: [0.3, 0.5, 1.0] };
  function pushStructOBB(id, kind, label, cx, cy, cz, hx, hy, hz, yaw) {
    state.structOBB.push({ id: id, kind: kind, label: label, cx: cx, cy: cy, cz: cz, hx: hx, hy: hy, hz: hz, yaw: yaw, cs: Math.cos(yaw), sn: Math.sin(yaw) });
  }
  function addPointLight(px, py, pz, color, range, intensity) {
    if (!state.pointLights || state.pointLights.length >= 8) return;
    state.pointLights.push({ pos: [px, py, pz], color: color, range: range, intensity: intensity });
  }

  function buildStatic(sc) {
    if (!gl) return;
    var bO = new Builder(), bT = new Builder();
    state.structOBB = [];
    state.structLabels = [];
    state.pointLights = [];
    state.lamps = [];
    var roads = [];
    var isIndoor = !!(sc && (sc.indoor || (sc.source && sc.source.mode === 'realroom')));
    // 室外远景大地面；室内真实房间使用中性暗色地台，避免草地/天空破坏观感
    if (isIndoor) {
      bO.add('box', null, 0, -0.08, 0, S * 2.4, 0.14, S * 2.4, 0, 0, 0, [0.13, 0.14, 0.17], 0, { tile: 0, spec: 0.06 });
    } else {
      bO.add('box', null, 0, -0.3, 0, S * 38, 0.56, S * 38, 0, 0, 0, [0.46, 0.50, 0.40], TEX.grass, { tile: 6.0, spec: 0.04 });
    }
    var arr = sc.structures;
    for (var i = 0; i < arr.length; i++) {
      try { buildOneStructure(arr[i] || {}, i, bO, bT, roads); } catch (e) { logErr(e); }
    }
    try { buildAutoLamps(roads, bO); } catch (e2) { logErr(e2); }
    state.structures = [];
    for (var s = 0; s < state.structOBB.length; s++) state.structures.push(state.structOBB[s]);
    state.staticOpaque = bO.array(); state.staticOpaqueVerts = bO.count;
    state.staticTrans = bT.array(); state.staticTransVerts = bT.count;
    uploadStaticBuffers();
    uploadPointLights();
  }

  function buildOneStructure(s, idx, bO, bT, roads) {
    var kind = canonKind(s.kind);
    var id = String(s.id || ('st_' + idx));
    var label = String(s.label || '');
    // 程序化云层由天空着色器表现，跳过生成器发出的“云”占位盒体
    if (label === '云' || /^(cloud|云层?)$/i.test(label)) return;
    var p = vec3n(s.pos, [0.5, 0.0, 0.5]);
    var sz = vec3n(s.size, [0.2, 0.2, 0.2]);
    var px = clamp(p[0], -0.5, 1.5), py = clamp(p[1], -0.2, 1.6), pz = clamp(p[2], -0.5, 1.5);
    var w = clamp(sz[0], 0.004, 1.6), h = clamp(sz[1], 0.004, 1.6), d = clamp(sz[2], 0.004, 1.6);
    var rot = normRot3(s.rot);
    var yaw = rot[1];
    var col = structColor(s, kind);
    var texName = (s.texture === undefined || s.texture === null || s.texture === '') ? defaultTexture(kind) : s.texture;
    var layer = texLayer(texName);
    var spec = (texName === 'metal') ? 0.6 : (texName === 'glass' ? 0.85 : (texName === 'wood' ? 0.12 : 0.14));
    if (kind === 'water') spec = 1.0;
    var bs = getBS();
    var cx = (px - 0.5) * bs.x, cz = (pz - 0.5) * bs.z;
    var W = w * bs.x, H = h * bs.y, D = d * bs.z;
    var isFlat = !!FLAT_KINDS[kind];
    var baseMode = !isFlat && (py <= 0.001 || (py + h * 0.5) > 1.03);
    var bottomY;
    if (kind === 'water') { bottomY = py * bs.y - 0.05; }
    else if (baseMode) bottomY = py * bs.y;
    else bottomY = py * bs.y - H * 0.5;
    var cyCenter = bottomY + H * 0.5;
    var P = mk(cx, bottomY, cz, 1, 1, 1, 0, yaw, 0);
    var optBase = { tile: 2.4, spec: spec };
    function A(mesh, lx, ly, lz, sx, sy, sz, rx, ry, rz, c, m, o) { bO.add(mesh, P, lx, ly, lz, sx, sy, sz, rx, ry, rz, c, m, o); }
    var seed = 17 + idx * 13;
    // 拾取 OBB（主体积）
    pushStructOBB(id, kind, label, cx, cyCenter, cz, W * 0.5, H * 0.5, D * 0.5, yaw);
    if (label && (kind === 'sign' || kind === 'building' || kind === 'door' || kind === 'water' || kind === 'runway' || kind === 'dock' || kind === 'elevator')) {
      state.structLabels.push({ x: cx, y: bottomY + H + 0.35, z: cz, text: label, kind: kind, id: id });
    }

    if (kind === 'water') {
      bT.add('box', P, 0, 0, 0, W, 0.1, D, 0, 0, 0, col, TEX.water, { tile: 3.4, spec: 1.0 });
      return;
    }
    if (kind === 'building') {
      A('box', 0, H / 2, 0, W, H, D, 0, 0, 0, col, layer, { tile: 2.6, spec: spec });
      A('box', 0, H + 0.06, 0, W + 0.18, 0.14, D + 0.18, 0, 0, 0, [0.68, 0.58, 0.52], TEX.roof, { tile: 1.8, spec: 0.12 });
      // 窗户
      if (W > 1.8 && H > 1.4 && D > 1.8) {
        var floors = clamp(Math.round(H / 1.6), 1, 5);
        var nx = clamp(Math.round(W / 1.5), 1, 7), nz = clamp(Math.round(D / 1.5), 1, 7);
        while (2 * (nx + nz) * floors > 56 && (nx > 1 || nz > 1 || floors > 1)) {
          if (floors > 1) floors--; else if (nx >= nz && nx > 1) nx--; else if (nz > 1) nz--; else break;
        }
        var ww = clamp(Math.min(0.85, W / (nx * 1.7)), 0.42, 0.9), wh = clamp(H / floors * 0.42, 0.55, 1.0);
        for (var fl = 0; fl < floors; fl++) {
          var wy = (fl + 0.55) * (H / floors) + 0.15;
          for (var i = 0; i < nx; i++) {
            var lx = nx > 1 ? lerp(-W / 2 + ww * 0.95, W / 2 - ww * 0.95, i / (nx - 1)) : 0;
            for (var side = -1; side <= 1; side += 2) {
              var lit = hash3(i * 3 + 1, fl * 5 + 2, side + seed) > 0.36;
              var cw = hash3(i + 7, fl + 11, side + seed + 3) > 0.78;
              var wc = lit ? (cw ? [0.70, 0.84, 1.0] : [1.0, 0.80, 0.48]) : [0.09, 0.13, 0.20];
              A('box', lx, wy, side * (D / 2 + 0.03), ww, wh, 0.06, 0, 0, 0, wc, TEX.glass, { emis: lit ? 1.0 : 0.02, spec: 0.9, tile: 0 });
              A('box', lx, wy - wh / 2 - 0.05, side * (D / 2 + 0.06), ww + 0.16, 0.09, 0.16, 0, 0, 0, [0.78, 0.78, 0.8], 0, { tile: 0 });
            }
          }
          for (var j = 0; j < nz; j++) {
            var lz = nz > 1 ? lerp(-D / 2 + ww * 0.95, D / 2 - ww * 0.95, j / (nz - 1)) : 0;
            for (var side2 = -1; side2 <= 1; side2 += 2) {
              var lit2 = hash3(j * 7 + 4, fl * 3 + 8, side2 + seed + 13) > 0.36;
              var cw2 = hash3(j + 17, fl + 21, side2 + seed + 5) > 0.78;
              var wc2 = lit2 ? (cw2 ? [0.70, 0.84, 1.0] : [1.0, 0.80, 0.48]) : [0.09, 0.13, 0.20];
              A('box', side2 * (W / 2 + 0.03), wy, lz, 0.06, wh, ww, 0, 0, 0, wc2, TEX.glass, { emis: lit2 ? 1.0 : 0.02, spec: 0.9, tile: 0 });
              A('box', side2 * (W / 2 + 0.06), wy - wh / 2 - 0.05, lz, 0.16, 0.09, ww + 0.16, 0, 0, 0, [0.78, 0.78, 0.8], 0, { tile: 0 });
            }
          }
        }
      }
      return;
    }
    if (kind === 'room') {
      var t = 0.16;
      A('box', 0, 0.04, 0, W, 0.08, D, 0, 0, 0, [0.80, 0.78, 0.74], texLayer(s.texture === 'none' ? 'none' : 'tile'), { tile: 1.6, spec: 0.2 });
      A('box', 0, H / 2, D / 2 - t / 2, W, H, t, 0, 0, 0, col, layer, { tile: 2.2, spec: 0.1 });
      A('box', 0, H / 2, -D / 2 + t / 2, W, H, t, 0, 0, 0, col, layer, { tile: 2.2, spec: 0.1 });
      A('box', W / 2 - t / 2, H / 2, 0, t, H, D - t * 2, 0, 0, 0, col, layer, { tile: 2.2, spec: 0.1 });
      A('box', -W / 2 + t / 2, H / 2, 0, t, H, D - t * 2, 0, 0, 0, col, layer, { tile: 2.2, spec: 0.1 });
      return;
    }
    if (kind === 'wall') {
      A('box', 0, H / 2, 0, W, H, D, 0, 0, 0, col, layer, optBase);
      return;
    }
    if (kind === 'floor') {
      A('box', 0, H / 2, 0, W, H, D, 0, 0, 0, col, layer, { tile: 1.8, spec: 0.25 });
      return;
    }
    if (kind === 'sidewalk') {
      A('box', 0, H / 2, 0, W, H, D, 0, 0, 0, col, layer, { tile: 1.5, spec: 0.2 });
      return;
    }
    if (kind === 'road') {
      A('box', 0, H / 2, 0, W, H, D, 0, 0, 0, [0.60, 0.62, 0.66], TEX.road, { tile: 3.2, spec: 0.45 });
      var alongZ = D >= W;
      var len = alongZ ? D : W, wid = alongZ ? W : D;
      if (len > 1.6 && wid > 0.7) {
        var nD = Math.max(2, Math.floor(len / 1.7));
        var dashLen = Math.min(0.9, len / nD * 0.5);
        for (var di = 0; di < nD; di++) {
          var off = -len / 2 + (di + 0.5) * (len / nD);
          if (alongZ) A('box', 0, H + 0.012, off, 0.14, 0.022, dashLen, 0, 0, 0, [0.95, 0.88, 0.55], 0, { tile: 0, emis: 0.08 });
          else A('box', off, H + 0.012, 0, dashLen, 0.022, 0.14, 0, 0, 0, [0.95, 0.88, 0.55], 0, { tile: 0, emis: 0.08 });
        }
        if (alongZ) {
          A('box', -(W / 2 - 0.22), H + 0.011, 0, 0.07, 0.02, len * 0.96, 0, 0, 0, [0.86, 0.88, 0.9], 0, { tile: 0 });
          A('box', (W / 2 - 0.22), H + 0.011, 0, 0.07, 0.02, len * 0.96, 0, 0, 0, [0.86, 0.88, 0.9], 0, { tile: 0 });
        } else {
          A('box', 0, H + 0.011, -(D / 2 - 0.22), len * 0.96, 0.02, 0.07, 0, 0, 0, [0.86, 0.88, 0.9], 0, { tile: 0 });
          A('box', 0, H + 0.011, (D / 2 - 0.22), len * 0.96, 0.02, 0.07, 0, 0, 0, [0.86, 0.88, 0.9], 0, { tile: 0 });
        }
      }
      roads.push({ cx: cx, topY: bottomY + H, cz: cz, yaw: yaw, W: W, D: D });
      return;
    }
    if (kind === 'runway') {
      A('box', 0, H / 2, 0, W, H, D, 0, 0, 0, [0.42, 0.43, 0.46], TEX.road, { tile: 4.0, spec: 0.35 });
      var az = D >= W;
      var rlen = az ? D : W, rwid = az ? W : D;
      if (rlen > 2.5) {
        var nR = Math.max(2, Math.floor(rlen / 2.2));
        for (var ri = 0; ri < nR; ri++) {
          var ro = -rlen / 2 + (ri + 0.5) * (rlen / nR);
          if (az) A('box', 0, H + 0.012, ro, 0.18, 0.02, 1.0, 0, 0, 0, [0.92, 0.94, 0.96], 0, { tile: 0 });
          else A('box', ro, H + 0.012, 0, 1.0, 0.02, 0.18, 0, 0, 0, [0.92, 0.94, 0.96], 0, { tile: 0 });
        }
        for (var e2 = 0; e2 < 4; e2++) {
          var eo = lerp(-rwid * 0.34, rwid * 0.34, e2 / 3);
          if (az) { A('box', eo, H + 0.012, -rlen / 2 + 0.5, 0.22, 0.02, 0.7, 0, 0, 0, [0.92, 0.94, 0.96], 0, { tile: 0 }); A('box', eo, H + 0.012, rlen / 2 - 0.5, 0.22, 0.02, 0.7, 0, 0, 0, [0.92, 0.94, 0.96], 0, { tile: 0 }); }
          else { A('box', -rlen / 2 + 0.5, H + 0.012, eo, 0.7, 0.02, 0.22, 0, 0, 0, [0.92, 0.94, 0.96], 0, { tile: 0 }); A('box', rlen / 2 - 0.5, H + 0.012, eo, 0.7, 0.02, 0.22, 0, 0, 0, [0.92, 0.94, 0.96], 0, { tile: 0 }); }
        }
      }
      return;
    }
    if (kind === 'dock') {
      A('box', 0, H / 2, 0, W, H, D, 0, 0, 0, col, layer, { tile: 1.4, spec: 0.15 });
      var posts = [[-W / 2 + 0.18, -D / 2 + 0.18], [W / 2 - 0.18, -D / 2 + 0.18], [-W / 2 + 0.18, D / 2 - 0.18], [W / 2 - 0.18, D / 2 - 0.18], [0, D / 2 - 0.18]];
      for (var pi = 0; pi < posts.length; pi++) A('cyl', posts[pi][0], (H - 1.6) / 2, posts[pi][1], 0.22, H + 1.6, 0.22, 0, 0, 0, scalec(col, 0.62), TEX.wood, { tile: 1.0, spec: 0.1 });
      for (var sside = -1; sside <= 1; sside += 2) {
        A('box', sside * (W / 2 - 0.1), H + 0.55, 0, 0.07, 0.07, D * 0.94, 0, 0, 0, [0.5, 0.38, 0.24], TEX.wood, { tile: 1.2 });
        for (var rp = 0; rp < 4; rp++) A('box', sside * (W / 2 - 0.1), H + 0.28, lerp(-D * 0.45, D * 0.45, rp / 3), 0.09, 0.56, 0.09, 0, 0, 0, [0.46, 0.34, 0.22], TEX.wood, { tile: 1.2 });
      }
      return;
    }
    if (kind === 'crate') {
      A('box', 0, H / 2, 0, W, H, D, 0, 0, 0, col, layer, { tile: 1.3, spec: 0.12 });
      var dc = scalec(col, 0.62);
      var fw = Math.min(0.12, W * 0.12, H * 0.12, D * 0.12);
      for (var cxs = -1; cxs <= 1; cxs += 2) for (var czs = -1; czs <= 1; czs += 2) A('box', cxs * (W / 2 - fw / 2), H / 2, czs * (D / 2 - fw / 2), fw, H, fw, 0, 0, 0, dc, layer, { tile: 1.3 });
      for (var bnd = 0; bnd < 2; bnd++) {
        var by = H * (bnd ? 0.8 : 0.2);
        A('box', 0, by, 0, W + 0.04, fw, D + 0.04, 0, 0, 0, dc, layer, { tile: 1.3 });
      }
      return;
    }
    if (kind === 'container') {
      A('box', 0, H / 2, 0, W, H, D, 0, 0, 0, col, layer, { tile: 2.2, spec: 0.5 });
      var alongZ2 = D >= W;
      var clen = alongZ2 ? D : W;
      var ribs = clamp(Math.floor(clen / 0.75), 3, 12);
      var rc = scalec(col, 0.78);
      for (var rb = 0; rb < ribs; rb++) {
        var rp2 = -clen / 2 + (rb + 0.5) * (clen / ribs);
        if (alongZ2) {
          A('box', W / 2 + 0.03, H / 2, rp2, 0.05, H * 0.9, 0.12, 0, 0, 0, rc, TEX.metal, { tile: 2.2, spec: 0.5 });
          A('box', -W / 2 - 0.03, H / 2, rp2, 0.05, H * 0.9, 0.12, 0, 0, 0, rc, TEX.metal, { tile: 2.2, spec: 0.5 });
        } else {
          A('box', rp2, H / 2, D / 2 + 0.03, 0.12, H * 0.9, 0.05, 0, 0, 0, rc, TEX.metal, { tile: 2.2, spec: 0.5 });
          A('box', rp2, H / 2, -D / 2 - 0.03, 0.12, H * 0.9, 0.05, 0, 0, 0, rc, TEX.metal, { tile: 2.2, spec: 0.5 });
        }
      }
      var dk = [0.12, 0.13, 0.15];
      A('box', 0, H / 2, D / 2 + 0.05, 0.06, H * 0.9, 0.05, 0, 0, 0, dk, 0, { tile: 0 });
      return;
    }
    if (kind === 'shelf') {
      var mt = texLayer(texName), wc2 = col;
      var st = Math.min(0.1, W * 0.12);
      for (var sx2 = -1; sx2 <= 1; sx2 += 2) A('box', sx2 * (W / 2 - st / 2), H / 2, 0, st, H, D, 0, 0, 0, wc2, mt, { tile: 1.6, spec: 0.15 });
      A('box', 0, H / 2, -D / 2 + st / 2, W, H, st, 0, 0, 0, scalec(wc2, 0.8), mt, { tile: 1.6, spec: 0.15 });
      var nSh = Math.max(2, Math.min(5, Math.round(H / 0.85)));
      var itemCols = [[0.72, 0.36, 0.28], [0.28, 0.46, 0.68], [0.78, 0.66, 0.32], [0.34, 0.58, 0.42], [0.6, 0.42, 0.66], [0.82, 0.78, 0.7]];
      for (var sh = 0; sh < nSh; sh++) {
        var sy2 = 0.12 + sh * ((H - 0.18) / nSh);
        A('box', 0, sy2, 0, W - st * 2, 0.07, D - 0.04, 0, 0, 0, wc2, mt, { tile: 1.6, spec: 0.15 });
        if (sh < nSh - 1) {
          var nIt = clamp(Math.floor((W - 0.3) / 0.55), 1, 3);
          for (var it = 0; it < nIt; it++) {
            var hsh = hash3(sh + 3, it + 5, seed);
            var iw = 0.28 + hash3(sh, it, seed + 1) * 0.22, ih = 0.28 + hsh * 0.34, idp = (D - 0.2) * (0.55 + hash3(sh + 9, it + 7, seed) * 0.3);
            var ix = nIt > 1 ? lerp(-(W / 2 - 0.35), W / 2 - 0.35, it / (nIt - 1)) : 0;
            A('box', ix, sy2 + 0.035 + ih / 2, 0.02, iw, ih, idp, 0, 0, 0, itemCols[Math.floor(hsh * itemCols.length) % itemCols.length], 0, { tile: 0, spec: 0.2 });
          }
        }
      }
      return;
    }
    if (kind === 'table' || kind === 'desk') {
      var mt2 = layer || TEX.wood;
      var topT = 0.09;
      A('box', 0, H - topT / 2, 0, W, topT, D, 0, 0, 0, col, mt2, { tile: 1.4, spec: 0.2 });
      var legT = 0.1;
      for (var lxs = -1; lxs <= 1; lxs += 2) for (var lzs = -1; lzs <= 1; lzs += 2) A('box', lxs * (W / 2 - legT * 0.7), (H - topT) / 2, lzs * (D / 2 - legT * 0.7), legT, H - topT, legT, 0, 0, 0, scalec(col, 0.7), mt2, { tile: 1.4, spec: 0.15 });
      if (kind === 'desk') {
        A('box', 0, H * 0.55, -D / 2 + 0.05, W * 0.94, H * 0.78, 0.06, 0, 0, 0, scalec(col, 0.85), mt2, { tile: 1.4 });
        A('box', W * 0.26, H * 0.32, -D * 0.12, W * 0.3, H * 0.58, D * 0.66, 0, 0, 0, scalec(col, 0.76), mt2, { tile: 1.4 });
        // 显示器
        var mW = Math.min(1.0, W * 0.46), mH = mW * 0.56;
        A('box', 0, H + 0.12, -D * 0.14, 0.08, 0.24, 0.08, 0, 0, 0, [0.15, 0.16, 0.18], 0, { tile: 0 });
        A('box', 0, H + 0.26 + mH / 2, -D * 0.14, mW, mH, 0.06, 0, 0, 0, [0.10, 0.11, 0.13], TEX.metal, { tile: 2, spec: 0.5 });
        A('box', 0, H + 0.26 + mH / 2, -D * 0.14 + 0.04, mW * 0.9, mH * 0.84, 0.02, 0, 0, 0, [0.32, 0.72, 1.0], TEX.glass, { tile: 0, emis: 0.85, spec: 0.9 });
      }
      return;
    }
    if (kind === 'bed') {
      A('box', 0, H * 0.32, 0, W * 0.96, H * 0.64, D * 0.96, 0, 0, 0, scalec(col, 0.72), layer || TEX.wood, { tile: 1.5, spec: 0.12 });
      A('box', 0, H * 0.76, 0, W * 0.92, H * 0.22, D * 0.92, 0, 0, 0, [0.88, 0.87, 0.83], 0, { tile: 0, spec: 0.05 });
      A('box', 0, H * 0.9, D * 0.12, W * 0.9, 0.07, D * 0.62, 0, 0, 0, [0.36, 0.46, 0.64], 0, { tile: 0, spec: 0.05 });
      A('box', 0, H * 0.94, -D * 0.31, W * 0.52, 0.11, D * 0.2, 0, 0, 0, [0.94, 0.94, 0.92], 0, { tile: 0, spec: 0.05 });
      A('box', 0, H * 0.5, -D / 2 + 0.05, W, H, 0.12, 0, 0, 0, scalec(col, 0.6), layer || TEX.wood, { tile: 1.5 });
      return;
    }
    if (kind === 'window') {
      var glob = (s.light && LIGHT_COLORS[s.light]) ? LIGHT_COLORS[s.light] : col;
      A('box', 0, H / 2, 0, W, H, 0.08, 0, 0, 0, [0.16, 0.18, 0.2], TEX.metal, { tile: 1.6, spec: 0.5 });
      A('box', 0, H / 2, 0.045, W * 0.88, H * 0.86, 0.05, 0, 0, 0, glob, TEX.glass, { tile: 0, emis: 0.9, spec: 0.9 });
      A('box', 0, H / 2, 0.075, 0.06, H * 0.9, 0.05, 0, 0, 0, [0.12, 0.13, 0.15], 0, { tile: 0 });
      A('box', 0, H / 2, 0.075, W * 0.9, 0.06, 0.05, 0, 0, 0, [0.12, 0.13, 0.15], 0, { tile: 0 });
      return;
    }
    if (kind === 'door') {
      A('box', 0, H / 2, 0, W, H, 0.08, 0, 0, 0, [0.22, 0.18, 0.15], TEX.wood, { tile: 1.2, spec: 0.2 });
      A('box', 0, H / 2, 0.05, W * 0.84, H * 0.95, 0.09, 0, 0, 0, col, layer || TEX.wood, { tile: 1.2, spec: 0.25 });
      A('sphere', W * 0.3, H * 0.48, 0.12, 0.12, 0.12, 0.12, 0, 0, 0, [0.82, 0.72, 0.42], TEX.metal, { tile: 0, spec: 0.9 });
      return;
    }
    if (kind === 'elevator') {
      A('box', 0, H / 2, 0, W, H, D, 0, 0, 0, col, layer || TEX.metal, { tile: 1.8, spec: 0.6 });
      A('box', -W * 0.16, H * 0.46, D / 2 + 0.02, W * 0.3, H * 0.84, 0.05, 0, 0, 0, [0.68, 0.72, 0.78], TEX.metal, { tile: 1.4, spec: 0.8 });
      A('box', W * 0.16, H * 0.46, D / 2 + 0.02, W * 0.3, H * 0.84, 0.05, 0, 0, 0, [0.68, 0.72, 0.78], TEX.metal, { tile: 1.4, spec: 0.8 });
      A('box', W / 2 + 0.04, H * 0.5, D / 2 + 0.04, 0.09, 0.22, 0.06, 0, 0, 0, [0.35, 0.85, 1.0], TEX.glass, { tile: 0, emis: 0.9, spec: 0.8 });
      return;
    }
    if (kind === 'stairs') {
      var nSt = clamp(Math.round(H / 0.2), 3, 14);
      for (var stI = 0; stI < nSt; stI++) {
        var sh2 = H * (stI + 1) / nSt;
        A('box', 0, sh2 / 2, -D / 2 + (stI + 0.5) * (D / nSt), W, sh2, D / nSt + 0.02, 0, 0, 0, col, layer || TEX.concrete, { tile: 1.8, spec: 0.15 });
      }
      return;
    }
    if (kind === 'sign') {
      A('cyl', 0, H * 0.45, 0, 0.1, H * 0.9, 0.1, 0, 0, 0, [0.5, 0.52, 0.56], TEX.metal, { tile: 1.2, spec: 0.6 });
      A('box', 0, H * 0.86, 0, W, H * 0.28, 0.1, 0, 0, 0, col, layer || TEX.metal, { tile: 1.2, spec: 0.4, emis: 0.35 });
      return;
    }
    // other / 未知：基础盒体
    A('box', 0, H / 2, 0, W, H, D, 0, 0, 0, col, layer, optBase);

    // 显式灯光
    if (s.light && LIGHT_COLORS[s.light]) {
      var lc = LIGHT_COLORS[s.light];
      addPointLight(cx, bottomY + H + 0.25, cz, lc, Math.max(W, D, H) * 1.1 + S * 0.35, 1.25);
      A('sphere', 0, H + 0.12, 0, 0.22, 0.22, 0.22, 0, 0, 0, lc, 0, { tile: 0, emis: 1.0 });
    }
  }

  function buildAutoLamps(roads, bO) {
    if (!roads.length) return;
    var placed = 0;
    for (var r = 0; r < roads.length && placed < 8; r++) {
      var rd = roads[r];
      var alongZ = rd.D >= rd.W;
      var len = alongZ ? rd.D : rd.W, wid = alongZ ? rd.W : rd.D;
      var n = clamp(Math.floor(len / 8.5), 1, 2);
      for (var i = 0; i < n && placed < 8; i++) {
        var side = (placed % 2 === 0) ? 1 : -1;
        var lz = alongZ ? lerp(-len * 0.32, len * 0.32, n > 1 ? i / (n - 1) : 0.5) : side * (wid / 2 + 0.45);
        var lx = alongZ ? side * (wid / 2 + 0.45) : lerp(-len * 0.32, len * 0.32, n > 1 ? i / (n - 1) : 0.5);
        var P = mk(rd.cx, rd.topY, rd.cz, 1, 1, 1, 0, rd.yaw, 0);
        var poleH = 3.4;
        bO.add('cyl', P, lx, poleH / 2, lz, 0.13, poleH, 0.13, 0, 0, 0, [0.20, 0.22, 0.25], TEX.metal, { tile: 1.2, spec: 0.6 });
        var armDx = alongZ ? -side * 0.75 : 0, armDz = alongZ ? 0 : -side * 0.75;
        bO.add('box', P, lx + armDx * 0.5, poleH - 0.1, lz + armDz * 0.5, alongZ ? 0.95 : 0.08, 0.08, alongZ ? 0.08 : 0.95, 0, 0, 0, [0.20, 0.22, 0.25], TEX.metal, { tile: 1.2, spec: 0.6 });
        var hx = lx + armDx, hz = lz + armDz;
        bO.add('sphere', P, hx, poleH - 0.16, hz, 0.36, 0.26, 0.36, 0, 0, 0, [1.0, 0.84, 0.55], 0, { tile: 0, emis: 1.0 });
        var wp = mPoint(P, hx, poleH - 0.16, hz);
        addPointLight(wp[0], wp[1], wp[2], [1.0, 0.74, 0.42], 8.5, 1.2);
        state.lamps.push({ x: wp[0], y: wp[1] - 0.05, z: wp[2] });
        placed++;
      }
    }
  }
  function uploadPointLights() {
    var n = state.pointLights.length;
    state.plPos = new Float32Array(8 * 4);
    state.plCol = new Float32Array(8 * 3);
    for (var i = 0; i < Math.min(8, n); i++) {
      var L = state.pointLights[i];
      state.plPos[i * 4] = L.pos[0]; state.plPos[i * 4 + 1] = L.pos[1]; state.plPos[i * 4 + 2] = L.pos[2]; state.plPos[i * 4 + 3] = L.range;
      state.plCol[i * 3] = L.color[0] * L.intensity; state.plCol[i * 3 + 1] = L.color[1] * L.intensity; state.plCol[i * 3 + 2] = L.color[2] * L.intensity;
    }
    state.plCount = Math.min(8, n);
  }

  /* ---------------- 静态几何上传 ---------------- */
  function setupLitAttribs() {
    var stride = 56;
    gl.enableVertexAttribArray(0); gl.vertexAttribPointer(0, 3, gl.FLOAT, false, stride, 0);
    gl.enableVertexAttribArray(1); gl.vertexAttribPointer(1, 3, gl.FLOAT, false, stride, 12);
    gl.enableVertexAttribArray(2); gl.vertexAttribPointer(2, 2, gl.FLOAT, false, stride, 24);
    gl.enableVertexAttribArray(3); gl.vertexAttribPointer(3, 3, gl.FLOAT, false, stride, 32);
    gl.enableVertexAttribArray(4); gl.vertexAttribPointer(4, 1, gl.FLOAT, false, stride, 44);
    gl.enableVertexAttribArray(5); gl.vertexAttribPointer(5, 1, gl.FLOAT, false, stride, 48);
    gl.enableVertexAttribArray(6); gl.vertexAttribPointer(6, 1, gl.FLOAT, false, stride, 52);
  }
  function makeLitMesh(arr, count) {
    var o = { vao: gl.createVertexArray(), buf: gl.createBuffer(), count: count, cap: arr.length || 14 };
    gl.bindVertexArray(o.vao);
    gl.bindBuffer(gl.ARRAY_BUFFER, o.buf);
    gl.bufferData(gl.ARRAY_BUFFER, arr.length ? arr : new Float32Array(14), gl.STATIC_DRAW);
    setupLitAttribs();
    gl.bindVertexArray(null);
    return o;
  }
  function uploadStaticBuffers() {
    try {
      if (res.sOpaque) { gl.deleteBuffer(res.sOpaque.buf); gl.deleteVertexArray(res.sOpaque.vao); res.sOpaque = null; }
      if (res.sTrans) { gl.deleteBuffer(res.sTrans.buf); gl.deleteVertexArray(res.sTrans.vao); res.sTrans = null; }
    } catch (e) {}
    res.sOpaque = makeLitMesh(state.staticOpaque || new Float32Array(0), state.staticOpaqueVerts || 0);
    res.sTrans = makeLitMesh(state.staticTrans || new Float32Array(0), state.staticTransVerts || 0);
  }
  function uploadActorBuffer(arr, count) {
    if (!gl) return;
    var len = count * 14;
    if (!res.dActors) {
      res.dActors = { vao: gl.createVertexArray(), buf: gl.createBuffer(), count: 0, cap: 0 };
      gl.bindVertexArray(res.dActors.vao);
      gl.bindBuffer(gl.ARRAY_BUFFER, res.dActors.buf);
      res.dActors.cap = Math.max(4096, len * 2);
      gl.bufferData(gl.ARRAY_BUFFER, res.dActors.cap * 4, gl.DYNAMIC_DRAW);
      setupLitAttribs();
      gl.bindVertexArray(null);
    }
    var d = res.dActors;
    gl.bindBuffer(gl.ARRAY_BUFFER, d.buf);
    if (len > d.cap) {
      d.cap = Math.max(4096, len * 2);
      gl.bufferData(gl.ARRAY_BUFFER, d.cap * 4, gl.DYNAMIC_DRAW);
    }
    if (len > 0) {
      var f = (arr.length === len) ? (arr instanceof Float32Array ? arr : new Float32Array(arr)) : new Float32Array(arr.buffer ? arr.buffer : arr, 0, len);
      if (!(f instanceof Float32Array)) f = new Float32Array(f);
      gl.bufferSubData(gl.ARRAY_BUFFER, 0, f);
    }
    d.count = count;
  }

  /* ---------------- 动态角色 ---------------- */
  function canonActorKind(k) {
    var s = String(k || 'human').toLowerCase().replace(/[\s_-]+/g, '');
    if (s === 'person' || s === 'man' || s === 'woman' || s === 'pedestrian' || s === 'people' || s === 'suspect' || s === 'officer') return 'human';
    if (s === 'car' || s === 'sedan' || s === 'suv' || s === 'taxi' || s === 'van' || s === 'bus' || s === 'vehicle') return 'car';
    if (s === 'truck' || s === 'lorry' || s === 'pickup') return 'truck';
    if (s === 'boat' || s === 'yacht' || s === 'speedboat' || s === 'sailboat') return 'boat';
    if (s === 'ship' || s === 'ferry' || s === 'barge' || s === 'vessel') return 'ship';
    if (s === 'plane' || s === 'airplane' || s === 'aircraft' || s === 'jet' || s === 'helicopter') return 'plane';
    if (s === 'bird' || s === 'dove' || s === 'pigeon' || s === 'seagull' || s === 'crow') return 'bird';
    if (s === 'animal' || s === 'dog' || s === 'cat' || s === 'deer' || s === 'horse' || s === 'wolf') return 'animal';
    if (s === 'tree' || s === 'forest') return 'tree';
    if (s === 'plant' || s === 'bush' || s === 'flower' || s === 'grass') return 'plant';
    if (TPL[s]) return s;
    return 'human';
  }
  function defaultSpeedOf(kind) {
    switch (kind) {
      case 'human': return 0.075;
      case 'animal': return 0.12;
      case 'car': case 'truck': return 0.34;
      case 'boat': case 'ship': return 0.12;
      case 'plane': return 0.3;
      case 'bird': return 0.22;
      default: return 0.05;
    }
  }
  function defaultAnimOf(kind) {
    switch (kind) {
      case 'human': case 'animal': return 'walk';
      case 'car': case 'truck': return 'drive';
      case 'boat': case 'ship': return 'sail';
      case 'plane': case 'bird': return 'fly';
      case 'tree': case 'plant': return 'sway';
      default: return 'idle';
    }
  }
  function defaultActorColor(kind, i) {
    var h = hash1(i * 91 + 17);
    switch (kind) {
      case 'human': {
        var pal = [[0.20, 0.32, 0.58], [0.55, 0.22, 0.22], [0.22, 0.42, 0.36], [0.30, 0.30, 0.36], [0.62, 0.50, 0.24], [0.16, 0.18, 0.24]];
        return pal[Math.floor(h * pal.length) % pal.length];
      }
      case 'car': {
        var pal2 = [[0.72, 0.20, 0.18], [0.86, 0.86, 0.88], [0.18, 0.28, 0.48], [0.16, 0.17, 0.19], [0.78, 0.66, 0.22], [0.30, 0.42, 0.36]];
        return pal2[Math.floor(h * pal2.length) % pal2.length];
      }
      case 'truck': return [0.78, 0.80, 0.82];
      case 'boat': return [0.88, 0.90, 0.92];
      case 'ship': return [0.82, 0.84, 0.88];
      case 'plane': return [0.90, 0.92, 0.95];
      case 'bird': return [0.88, 0.89, 0.92];
      case 'animal': return [0.46, 0.32, 0.20];
      case 'tree': return [0.17, 0.40, 0.16];
      case 'plant': return [0.22, 0.46, 0.20];
      default: return [0.6, 0.65, 0.72];
    }
  }
  function buildActors(sc) {
    state.actors = [];
    var bs = getBS();
    var arr = sc.actors || [];
    for (var i = 0; i < arr.length; i++) {
      try {
        var a = arr[i] || {};
        var kind = canonActorKind(a.kind);
        var pos = vec3n(a.pos, [0.5, 0, 0.5]);
        var wpos = [(clamp(pos[0], -0.5, 1.5) - 0.5) * bs.x, clamp(pos[1], -0.1, 1.5) * bs.y, (clamp(pos[2], -0.5, 1.5) - 0.5) * bs.z];
        var pts = [];
        if (Array.isArray(a.path)) {
          for (var j = 0; j < a.path.length; j++) {
            var pp = a.path[j];
            if (Array.isArray(pp) && pp.length >= 2) pts.push([(num(pp[0], 0.5) - 0.5) * bs.x, (num(pp[1], 0.5) - 0.5) * bs.z]);
            else if (pp && typeof pp === 'object') pts.push([(num(pp.x, 0.5) - 0.5) * bs.x, (num(pp.z, 0.5) - 0.5) * bs.z]);
          }
        }
        var loop = a.loop !== false;
        var clean = [];
        for (j = 0; j < pts.length; j++) {
          if (!clean.length || Math.hypot(pts[j][0] - clean[clean.length - 1][0], pts[j][1] - clean[clean.length - 1][1]) > 0.05) clean.push(pts[j]);
        }
        if (loop && clean.length >= 3) {
          var dEnd = Math.hypot(clean[0][0] - clean[clean.length - 1][0], clean[0][1] - clean[clean.length - 1][1]);
          if (dEnd > 0.08) clean.push([clean[0][0], clean[0][1]]);
        }
        var cum = [0], total = 0;
        for (j = 1; j < clean.length; j++) {
          total += Math.hypot(clean[j][0] - clean[j - 1][0], clean[j][1] - clean[j - 1][1]);
          cum.push(total);
        }
        var color = null;
        if (a.color !== undefined && a.color !== null) color = normColor(a.color);
        else if (a.color_hex) color = hexToRgb(a.color_hex);
        var anim = String(a.anim || '').toLowerCase();
        if (['walk', 'drive', 'sail', 'fly', 'sway', 'idle', 'orbit'].indexOf(anim) < 0) anim = defaultAnimOf(kind);
        var rt = {
          id: String(a.id || ('actor_' + i)), kind: kind, name: String(a.name || a.label || ''), label: String(a.label || a.name || ''),
          pos: wpos, path: clean, cum: cum, pathLen: total,
          speed: clamp(num(a.speed, defaultSpeedOf(kind)), 0.005, 2.5) * S,
          loop: loop, scale: clamp(num(a.scale, 1), 0.15, 8),
          color: color || defaultActorColor(kind, i), anim: anim,
          altitude: clamp(num(a.altitude, kind === 'plane' || kind === 'bird' ? 0.3 : 0), -0.5, 1.6),
          seed: hash1(i * 37 + 11) * 10,
          phase0: hash1(i * 53 + 7) * Math.min(1.4, Math.max(0.1, total * 0.12)),
          yaw0: normRot3(a.rot)[1], _pose: null
        };
        state.actors.push(rt);
      } catch (e) { logErr(e); }
    }
    res.dynBuilder = new Builder();
    res.dynDirty = true;
  }
  function actorPose(rt, t) {
    var bs = getBS();
    var px = rt.pos[0], py = rt.pos[1], pz = rt.pos[2], yaw = rt.yaw0, dist = 0, moving = false;
    var isFly = rt.kind === 'plane' || rt.kind === 'bird';
    var isWater = rt.kind === 'boat' || rt.kind === 'ship';
    if (rt.path.length >= 2 && rt.pathLen > 0.01 && rt.anim !== 'sway' && rt.anim !== 'idle') {
      moving = true;
      var travel = rt.speed * t + rt.phase0;
      if (rt.loop) { travel = travel % rt.pathLen; if (travel < 0) travel += rt.pathLen; }
      else if (travel > rt.pathLen) { travel = rt.pathLen; moving = false; }
      dist = travel;
      var k = 1;
      while (k < rt.cum.length - 1 && rt.cum[k] < travel) k++;
      var a = rt.path[k - 1], b = rt.path[k];
      var segLen = Math.max(1e-5, rt.cum[k] - rt.cum[k - 1]);
      var f = clamp((travel - rt.cum[k - 1]) / segLen, 0, 1);
      px = lerp(a[0], b[0], f); pz = lerp(a[1], b[1], f);
      yaw = Math.atan2(b[0] - a[0], b[1] - a[1]);
    } else if (rt.anim === 'orbit' || (rt.anim === 'fly' && (rt.kind === 'bird' || rt.kind === 'plane') && rt.path.length < 2)) {
      moving = true;
      var rad = rt.kind === 'bird' ? (1.8 + rt.scale * 1.2) : (3.0 * rt.scale + 1.0);
      var ang = t * (0.32 + rt.speed * 0.22) + rt.seed;
      px = rt.pos[0] + Math.cos(ang) * rad;
      pz = rt.pos[2] + Math.sin(ang) * rad;
      yaw = Math.atan2(-Math.sin(ang), Math.cos(ang));
      dist = t * rt.speed;
    } else {
      dist = rt.speed * t;
    }
    if (isFly) {
      var alt = rt.altitude;
      if (alt <= 0.001) alt = 0.32;
      py = rt.pos[1] + alt * bs.y;
      if (rt.kind === 'bird') py += Math.sin(t * 0.8 + rt.seed) * 0.35;
      if (rt.kind === 'plane') py += Math.sin(t * 0.5 + rt.seed) * 0.2;
    }
    if (isWater) py = Math.max(0.05, py);
    if (rt.kind === 'tree' || rt.kind === 'plant') py = rt.pos[1];
    return { x: px, y: py, z: pz, yaw: yaw, dist: dist, moving: moving };
  }
  function buildActorsGeometry(t) {
    var B = res.dynBuilder;
    if (!B) { B = res.dynBuilder = new Builder(); }
    B.a.length = 0; B.count = 0;
    var list = state.actors;
    for (var i = 0; i < list.length; i++) {
      var rt = list[i];
      var pose = actorPose(rt, t);
      rt._pose = pose;
      var bobY = 0, rx = 0, rz = 0;
      if (rt.kind === 'boat' || rt.kind === 'ship') {
        bobY = Math.sin(t * 1.6 + rt.seed) * 0.07;
        rx = Math.sin(t * 1.15 + rt.seed) * 0.03;
        rz = Math.sin(t * 1.35 + rt.seed) * 0.05;
      }
      if (rt.kind === 'plane') { rz = Math.sin(t * 0.5 + rt.seed) * 0.24; rx = -0.03; }
      if (rt.kind === 'bird') { rz = Math.sin(t * 0.6 + rt.seed) * 0.18; }
      var sc = rt.scale;
      var M = mk(pose.x, pose.y + bobY * sc, pose.z, sc, sc, sc, rx, pose.yaw, rz);
      try { (TPL[rt.kind] || TPL.human)(B, M, rt, t, pose); } catch (e) { logErr(e); }
    }
    res.dynVerts = B.count;
    uploadActorBuffer(B.a, B.count);
    res.dynDirty = false;
  }

  var SKIN = [0.86, 0.66, 0.52];
  function darken(c, k) { return [c[0] * k, c[1] * k, c[2] * k]; }
  function lighten(c, k) { return [clamp(c[0] + (1 - c[0]) * k, 0, 1), clamp(c[1] + (1 - c[1]) * k, 0, 1), clamp(c[2] + (1 - c[2]) * k, 0, 1)]; }
  function normalOpt(spec, emis, tile) { return { spec: spec || 0.12, emis: emis || 0, tile: tile === undefined ? 0 : tile }; }
  var TPL = {
    human: function (B, M, rt, t, pose) {
      var cloth = rt.color, pants = mixc(cloth, [0.07, 0.08, 0.11], 0.62), skin = SKIN, hair = [0.11, 0.09, 0.08], shoe = [0.07, 0.07, 0.08];
      var walking = pose.moving || rt.anim === 'walk';
      var movingNow = walking && pose.moving !== false;
      var phase = t * (4.6 + rt.speed * 0.15) + rt.seed * 3;
      var swing = movingNow ? Math.sin(phase) * 0.58 : Math.sin(t * 1.2 + rt.seed) * 0.04;
      var bob = movingNow ? Math.abs(Math.sin(phase)) * 0.045 : Math.sin(t * 1.4 + rt.seed) * 0.012;
      var Mu = mMul(M, mT(0, bob, 0));
      var hipY = 0.88, legLen = 0.84;
      for (var side = -1; side <= 1; side += 2) {
        var ang = swing * side;
        var Lp = mMul(M, mk(side * 0.115, hipY, 0, 1, 1, 1, ang, 0, 0));
        B.add('box', Lp, 0, -legLen / 2, 0, 0.165, legLen, 0.185, 0, 0, 0, pants, 0, normalOpt(0.05));
        B.add('box', Lp, 0, -legLen + 0.04, 0.05, 0.185, 0.09, 0.3, 0, 0, 0, shoe, 0, normalOpt(0.25));
        // 手臂
        var armAng = -swing * side * 0.75 + (movingNow ? 0 : Math.sin(t * 1.1 + side) * 0.04);
        var Ap = mMul(Mu, mk(side * 0.29, 1.44, 0, 1, 1, 1, armAng, 0, side * 0.07));
        B.add('box', Ap, 0, -0.29, 0, 0.125, 0.58, 0.135, 0, 0, 0, cloth, 0, normalOpt(0.08));
        B.add('sphere', Ap, 0, -0.62, 0, 0.115, 0.13, 0.115, 0, 0, 0, skin, 0, normalOpt(0.08));
      }
      B.add('box', Mu, 0, 0.92, 0, 0.36, 0.2, 0.24, 0, 0, 0, pants, 0, normalOpt(0.06));
      B.add('box', Mu, 0, 1.26, 0, 0.43, 0.58, 0.255, 0, 0, 0, cloth, 0, normalOpt(0.08));
      // 衣领/胸前细节
      B.add('box', Mu, 0, 1.38, 0.135, 0.2, 0.09, 0.02, 0, 0, 0, lighten(cloth, 0.22), 0, normalOpt(0.05));
      B.add('cyl', Mu, 0, 1.58, 0, 0.13, 0.12, 0.13, 0, 0, 0, skin, 0, normalOpt(0.05));
      B.add('sphere', Mu, 0, 1.70, 0, 0.265, 0.3, 0.27, 0, 0, 0, skin, 0, normalOpt(0.12));
      B.add('sphere', Mu, 0, 1.77, -0.025, 0.285, 0.21, 0.28, 0, 0, 0, hair, 0, normalOpt(0.15));
      B.add('box', Mu, 0, 1.69, -0.125, 0.27, 0.2, 0.08, 0, 0, 0, hair, 0, normalOpt(0.1));
    },
    car: function (B, M, rt, t, pose) {
      var col = rt.color, dark = [0.07, 0.08, 0.1], glassC = [0.68, 0.80, 0.92];
      var wheelRot = (pose.dist || 0) / 0.34;
      var body = col;
      B.add('box', M, 0, 0.62, 0, 1.82, 0.54, 4.2, 0, 0, 0, body, TEX.metal, { tile: 2.4, spec: 0.65 });
      B.add('box', M, 0, 0.88, 1.15, 1.72, 0.14, 1.75, 0, 0, 0, body, TEX.metal, { tile: 2.4, spec: 0.65 });
      B.add('box', M, 0, 1.07, -0.18, 1.6, 0.46, 2.1, 0, 0, 0, glassC, TEX.glass, { tile: 0, spec: 0.95, emis: 0.02 });
      B.add('box', M, 0, 1.33, -0.22, 1.46, 0.09, 1.78, 0, 0, 0, body, TEX.metal, { tile: 2.4, spec: 0.65 });
      // 车柱
      for (var s = -1; s <= 1; s += 2) {
        B.add('box', M, s * 0.78, 1.06, 0.72, 0.075, 0.44, 0.11, 0, 0, 0, body, 0, normalOpt(0.4));
        B.add('box', M, s * 0.78, 1.06, -1.02, 0.075, 0.44, 0.11, 0, 0, 0, body, 0, normalOpt(0.4));
      }
      B.add('box', M, 0, 0.42, 2.1, 1.86, 0.22, 0.16, 0, 0, 0, dark, 0, normalOpt(0.3));
      B.add('box', M, 0, 0.42, -2.1, 1.86, 0.22, 0.16, 0, 0, 0, dark, 0, normalOpt(0.3));
      // 车灯
      for (var sx = -1; sx <= 1; sx += 2) {
        B.add('box', M, sx * 0.62, 0.68, 2.11, 0.34, 0.15, 0.06, 0, 0, 0, [1.0, 0.95, 0.82], 0, { tile: 0, emis: 1.0, spec: 0.8 });
        B.add('box', M, sx * 0.66, 0.70, -2.11, 0.32, 0.13, 0.05, 0, 0, 0, [1.0, 0.14, 0.10], 0, { tile: 0, emis: 0.95, spec: 0.6 });
      }
      // 车轮
      for (var wx = -1; wx <= 1; wx += 2) for (var wz = -1; wz <= 1; wz += 2) {
        var Wm = mMul(M, mk(wx * 0.86, 0.34, wz * 1.34, 1, 1, 1, 0, 0, 0));
        B.add('cyl', Wm, 0, 0, 0, 0.68, 0.27, 0.68, wheelRot, 0, PI / 2, [0.055, 0.055, 0.065], 0, normalOpt(0.08));
        B.add('cyl', Wm, 0, 0, 0, 0.4, 0.285, 0.4, wheelRot, 0, PI / 2, [0.62, 0.65, 0.7], TEX.metal, { tile: 0.8, spec: 0.7 });
      }
    },
    truck: function (B, M, rt, t, pose) {
      var col = rt.color, dark = [0.07, 0.08, 0.1], glassC = [0.68, 0.80, 0.92];
      var wheelRot = (pose.dist || 0) / 0.45;
      // 驾驶室
      B.add('box', M, 0, 1.42, 1.95, 2.24, 2.05, 2.0, 0, 0, 0, col, TEX.metal, { tile: 2.4, spec: 0.55 });
      B.add('box', M, 0, 1.92, 2.96, 1.9, 0.62, 0.06, 0, 0, 0, glassC, TEX.glass, { tile: 0, spec: 0.95, emis: 0.02 });
      B.add('box', M, 0, 0.5, 3.02, 2.3, 0.34, 0.18, 0, 0, 0, dark, 0, normalOpt(0.3));
      // 货厢
      B.add('box', M, 0, 1.72, -1.05, 2.4, 2.5, 4.15, 0, 0, 0, col, TEX.metal, { tile: 2.4, spec: 0.5 });
      B.add('box', M, 0, 0.42, -1.05, 2.46, 0.2, 4.2, 0, 0, 0, dark, 0, normalOpt(0.2));
      // 车灯
      for (var sx = -1; sx <= 1; sx += 2) {
        B.add('box', M, sx * 0.78, 0.82, 3.04, 0.36, 0.17, 0.06, 0, 0, 0, [1.0, 0.95, 0.82], 0, { tile: 0, emis: 1.0, spec: 0.8 });
        B.add('box', M, sx * 0.9, 0.72, -3.16, 0.3, 0.16, 0.05, 0, 0, 0, [1.0, 0.14, 0.10], 0, { tile: 0, emis: 0.95 });
      }
      var zs = [2.0, -1.75, -2.55];
      for (var wz = 0; wz < zs.length; wz++) for (var wx = -1; wx <= 1; wx += 2) {
        var Wm = mMul(M, mk(wx * 1.04, 0.45, zs[wz], 1, 1, 1, 0, 0, 0));
        B.add('cyl', Wm, 0, 0, 0, 0.9, 0.34, 0.9, wheelRot, 0, PI / 2, [0.055, 0.055, 0.065], 0, normalOpt(0.08));
        B.add('cyl', Wm, 0, 0, 0, 0.52, 0.36, 0.52, wheelRot, 0, PI / 2, [0.6, 0.63, 0.68], TEX.metal, { tile: 0.8, spec: 0.7 });
      }
    },
    boat: function (B, M, rt, t, pose) { TPL._vessel(B, M, rt, t, pose, false); },
    ship: function (B, M, rt, t, pose) { TPL._vessel(B, M, rt, t, pose, true); },
    _vessel: function (B, M, rt, t, pose, big) {
      var col = rt.color || [0.88, 0.9, 0.92];
      var L = big ? 7.6 : 4.2, Wd = big ? 2.5 : 1.5, H = big ? 1.15 : 0.55;
      var Mb = mMul(M, mT(0, -0.12, 0));
      var white = col, stripe = [0.14, 0.20, 0.32];
      // 船体
      B.add('box', Mb, 0, H * 0.5, 0, Wd, H, L, 0, 0, 0, white, TEX.metal, { tile: 2.6, spec: 0.45 });
      B.add('box', Mb, 0, H * 0.28, 0, Wd + 0.03, H * 0.3, L * 0.995, 0, 0, 0, stripe, 0, normalOpt(0.35));
      // 船头楔形
      B.add('box', Mb, 0, H * 0.5, L * 0.44, Wd * 0.62, H * 0.88, L * 0.2, 0, 0.5, 0, white, TEX.metal, { tile: 2.6, spec: 0.45 });
      B.add('box', Mb, 0, H * 0.5, L * 0.44, Wd * 0.62, H * 0.88, L * 0.2, 0, -0.5, 0, white, TEX.metal, { tile: 2.6, spec: 0.45 });
      // 甲板
      B.add('box', Mb, 0, H + 0.04, -L * 0.04, Wd * 0.92, 0.08, L * 0.84, 0, 0, 0, [0.78, 0.68, 0.54], TEX.wood, { tile: 1.4, spec: 0.15 });
      // 舱室
      var cabZ = big ? -L * 0.12 : -L * 0.14, cabW = Wd * (big ? 0.68 : 0.62), cabH = big ? 1.5 : 0.74, cabL = L * (big ? 0.3 : 0.24);
      B.add('box', Mb, 0, H + 0.08 + cabH / 2, cabZ, cabW, cabH, cabL, 0, 0, 0, [0.92, 0.93, 0.95], TEX.metal, { tile: 2.0, spec: 0.35 });
      for (var s = -1; s <= 1; s += 2) {
        B.add('box', Mb, s * (cabW / 2 + 0.015), H + 0.08 + cabH * 0.62, cabZ, 0.04, cabH * 0.3, cabL * 0.72, 0, 0, 0, [1.0, 0.86, 0.58], TEX.glass, { tile: 0, emis: 0.8, spec: 0.9 });
      }
      B.add('box', Mb, 0, H + 0.08 + cabH * 0.62, cabZ + cabL / 2 + 0.02, cabW * 0.8, cabH * 0.3, 0.05, 0, 0, 0, [1.0, 0.86, 0.58], TEX.glass, { tile: 0, emis: 0.8, spec: 0.9 });
      if (big) {
        // 驾驶台与集装箱
        B.add('box', Mb, 0, H + 0.08 + cabH + 0.32, cabZ - 0.1, cabW * 0.7, 0.64, cabL * 0.7, 0, 0, 0, [0.9, 0.92, 0.95], TEX.metal, { tile: 2.0, spec: 0.35 });
        B.add('box', Mb, 0, H + 0.08 + cabH + 0.38, cabZ + cabL * 0.3, cabW * 0.55, 0.26, 0.05, 0, 0, 0, [0.65, 0.85, 1.0], TEX.glass, { tile: 0, emis: 0.85, spec: 0.9 });
        var cc = [[0.75, 0.3, 0.2], [0.2, 0.42, 0.7], [0.78, 0.64, 0.24]];
        for (var ci = 0; ci < 3; ci++) {
          B.add('box', Mb, (ci - 1) * Wd * 0.3, H + 0.08 + 0.62, L * 0.18, Wd * 0.27, 1.1, L * 0.26, 0, 0, 0, cc[ci], TEX.metal, { tile: 1.8, spec: 0.45 });
        }
      }
      // 桅杆与灯
      var mastH = big ? 3.2 : 2.1, mastZ = cabZ - cabL * 0.3;
      B.add('cyl', Mb, 0, H + 0.08 + cabH + mastH / 2, mastZ, 0.7, mastH, 0.7, 0, 0, 0, [0.78, 0.7, 0.5], TEX.metal, { tile: 1.2, spec: 0.4 });
      B.add('box', Mb, 0, H + 0.08 + cabH + mastH * 0.82, mastZ + 0.25, 0.03, 0.24, 0.5, 0, 0, 0, [0.86, 0.2, 0.16], 0, { tile: 0, emis: 0.2 });
      var lightY = H + 0.08 + cabH + mastH + 0.05;
      B.add('sphere', Mb, 0, lightY, mastZ, 0.12, 0.12, 0.12, 0, 0, 0, [1.0, 0.9, 0.6], 0, { tile: 0, emis: 1.0 });
      // 栏杆
      for (var s2 = -1; s2 <= 1; s2 += 2) {
        B.add('box', Mb, s2 * Wd * 0.44, H + 0.28, -L * 0.02, 0.04, 0.04, L * 0.8, 0, 0, 0, [0.82, 0.84, 0.88], 0, normalOpt(0.5));
        for (var rp = 0; rp < 4; rp++) B.add('box', Mb, s2 * Wd * 0.44, H + 0.16, lerp(-L * 0.4, L * 0.36, rp / 3), 0.055, 0.3, 0.055, 0, 0, 0, [0.78, 0.8, 0.84], 0, normalOpt(0.5));
      }
    },
    plane: function (B, M, rt, t, pose) {
      var col = rt.color || [0.9, 0.92, 0.95];
      var spin = t * 16 + rt.seed;
      var accent = [0.88, 0.24, 0.2];
      // 机身（圆柱轴 Y → 旋转到 Z）
      B.add('cyl', M, 0, 0, 0, 0.34, 2.9, 0.34, PI / 2, 0, 0, col, TEX.metal, { tile: 2.2, spec: 0.55 });
      B.add('cone', M, 0, 0, 1.65, 0.34, 0.55, 0.34, PI / 2, 0, 0, col, TEX.metal, { tile: 2.2, spec: 0.55 });
      // 机翼
      B.add('box', M, 0, 0.02, -0.18, 3.9, 0.075, 0.62, 0, 0, 0, col, TEX.metal, { tile: 2.2, spec: 0.5 });
      B.add('box', M, 0, 0.03, -0.18, 3.95, 0.02, 0.5, 0, 0, 0, accent, 0, normalOpt(0.4));
      // 尾翼
      B.add('box', M, 0, 0.1, -1.22, 1.55, 0.055, 0.36, 0, 0, 0, col, TEX.metal, { tile: 2.2, spec: 0.5 });
      B.add('box', M, 0, 0.4, -1.22, 0.065, 0.56, 0.44, 0, 0, 0, col, TEX.metal, { tile: 2.2, spec: 0.5 });
      B.add('box', M, 0, 0.56, -1.24, 0.075, 0.16, 0.34, 0, 0, 0, accent, 0, normalOpt(0.4));
      // 座舱
      B.add('sphere', M, 0, 0.17, 0.52, 0.28, 0.24, 0.68, 0, 0, 0, [0.68, 0.84, 1.0], TEX.glass, { tile: 0, spec: 0.95, emis: 0.05 });
      // 螺旋桨
      B.add('box', M, 0, 0, 1.95, 2.05, 0.075, 0.045, 0, 0, spin, [0.18, 0.19, 0.21], 0, normalOpt(0.4));
      B.add('sphere', M, 0, 0, 1.96, 0.14, 0.14, 0.2, 0, 0, 0, accent, 0, normalOpt(0.5));
      // 航行灯
      B.add('sphere', M, -1.95, 0.04, -0.18, 0.1, 0.1, 0.1, 0, 0, 0, [1.0, 0.16, 0.12], 0, { tile: 0, emis: 1.0 });
      B.add('sphere', M, 1.95, 0.04, -0.18, 0.1, 0.1, 0.1, 0, 0, 0, [0.2, 1.0, 0.35], 0, { tile: 0, emis: 1.0 });
      B.add('sphere', M, 0, 0.45, -1.44, 0.09, 0.09, 0.09, 0, 0, 0, [1.0, 0.96, 0.9], 0, { tile: 0, emis: 1.0 });
    },
    bird: function (B, M, rt, t, pose) {
      var col = rt.color || [0.9, 0.91, 0.94];
      var n = 5;
      for (var k = 0; k < n; k++) {
        var h = k - (n - 1) / 2;
        var dx = h * 0.55 + Math.sin(t * 0.7 + k * 1.9 + rt.seed) * 0.25;
        var dy = (k % 2 ? 0.22 : -0.14) + Math.sin(t * 1.3 + k * 1.7 + rt.seed) * 0.14;
        var dz = h * 0.35 + Math.cos(t * 0.6 + k * 1.3) * 0.25;
        var Mk = mMul(M, mk(dx, dy, dz, 1, 1, 1, 0, Math.sin(t * 0.5 + k) * 0.25, 0));
        var bcol = k % 3 === 0 ? darken(col, 0.72) : col;
        var flap = Math.sin(t * (7.5 + (k % 3) * 0.9) + k * 1.4 + rt.seed) * 0.85;
        B.add('sphere', Mk, 0, 0, 0, 0.15, 0.13, 0.36, 0, 0, 0, bcol, 0, normalOpt(0.1));
        B.add('sphere', Mk, 0, 0.045, 0.2, 0.11, 0.11, 0.12, 0, 0, 0, bcol, 0, normalOpt(0.1));
        B.add('box', Mk, 0, 0.02, 0.28, 0.045, 0.04, 0.09, 0, 0, 0, [0.95, 0.66, 0.2], 0, normalOpt(0.2));
        var WR = mMul(Mk, mk(0.055, 0.025, 0, 1, 1, 1, 0, 0, flap));
        B.add('box', WR, 0.3, 0, 0, 0.6, 0.028, 0.25, 0, 0, 0, bcol, 0, normalOpt(0.1));
        var WL = mMul(Mk, mk(-0.055, 0.025, 0, 1, 1, 1, 0, 0, -flap));
        B.add('box', WL, -0.3, 0, 0, 0.6, 0.028, 0.25, 0, 0, 0, bcol, 0, normalOpt(0.1));
        B.add('box', Mk, 0, 0.01, -0.22, 0.14, 0.02, 0.2, 0, 0, 0, bcol, 0, normalOpt(0.1));
      }
    },
    animal: function (B, M, rt, t, pose) {
      var col = rt.color || [0.46, 0.32, 0.20], dark = darken(col, 0.62), nose = [0.08, 0.07, 0.07];
      var movingNow = pose.moving !== false;
      var phase = t * (6.0 + rt.seed * 0.3) + rt.seed;
      var swing = movingNow ? Math.sin(phase) * 0.6 : 0;
      var bob = movingNow ? Math.abs(Math.sin(phase * 2)) * 0.025 : 0;
      var Mu = mMul(M, mT(0, bob, 0));
      var legs = [[-0.14, 0.32, 1], [0.14, 0.32, -1], [-0.14, -0.32, -1], [0.14, -0.32, 1]];
      for (var i = 0; i < 4; i++) {
        var lx = legs[i][0], lz = legs[i][1], sgn = legs[i][2];
        var Lp = mMul(M, mk(lx, 0.44, lz, 1, 1, 1, swing * sgn * 0.65, 0, 0));
        B.add('box', Lp, 0, -0.22, 0, 0.105, 0.44, 0.115, 0, 0, 0, dark, 0, normalOpt(0.06));
      }
      B.add('box', Mu, 0, 0.6, 0, 0.36, 0.36, 0.92, 0, 0, 0, col, 0, normalOpt(0.1));
      B.add('box', Mu, 0, 0.74, 0.44, 0.21, 0.28, 0.22, 0, 0, 0, col, 0, normalOpt(0.1));
      B.add('box', Mu, 0, 0.86, 0.6, 0.27, 0.25, 0.32, 0, 0, 0, col, 0, normalOpt(0.1));
      B.add('box', Mu, 0, 0.8, 0.79, 0.15, 0.13, 0.18, 0, 0, 0, dark, 0, normalOpt(0.15));
      B.add('box', Mu, 0, 0.81, 0.885, 0.07, 0.06, 0.03, 0, 0, 0, nose, 0, normalOpt(0.4));
      B.add('cone', Mu, -0.1, 1.03, 0.57, 0.1, 0.16, 0.09, 0, 0, 0, dark, 0, normalOpt(0.05));
      B.add('cone', Mu, 0.1, 1.03, 0.57, 0.1, 0.16, 0.09, 0, 0, 0, dark, 0, normalOpt(0.05));
      var wag = Math.sin(t * 5.5 + rt.seed) * 0.28;
      var Tp = mMul(Mu, mk(0, 0.68, -0.46, 1, 1, 1, -0.75, 0, wag));
      B.add('box', Tp, 0, 0.16, 0, 0.07, 0.34, 0.07, 0, 0, 0, col, 0, normalOpt(0.08));
    },
    tree: function (B, M, rt, t, pose) {
      var green = rt.color || [0.17, 0.40, 0.16];
      var sway = Math.sin(t * 1.1 + rt.seed) * 0.035 * (0.5 + state.wind);
      var sway2 = Math.cos(t * 0.9 + rt.seed * 1.3) * 0.025 * (0.5 + state.wind);
      var h = 2.3 + hash1(rt.seed * 7 + 1) * 0.8;
      B.add('cyl', M, 0, h * 0.5, 0, 0.3, h, 0.3, 0, 0, 0, [0.36, 0.25, 0.15], TEX.wood, { tile: 1.1, spec: 0.05 });
      var crown = mMul(M, mk(0, h, 0, 1, 1, 1, sway2, 0, sway));
      var g2 = lighten(green, 0.14), g3 = darken(green, 0.72);
      B.add('sphereL', crown, 0, 0.85, 0, 2.1, 1.7, 2.1, 0, 0, 0, green, 0, normalOpt(0.05));
      B.add('sphereL', crown, 0.62, 0.55, 0.32, 1.45, 1.2, 1.45, 0, 0, 0, g2, 0, normalOpt(0.05));
      B.add('sphereL', crown, -0.6, 0.6, -0.3, 1.4, 1.15, 1.4, 0, 0, 0, g3, 0, normalOpt(0.05));
      B.add('sphereL', crown, 0.1, 1.25, -0.15, 1.35, 1.2, 1.35, 0, 0, 0, lighten(g2, 0.08), 0, normalOpt(0.05));
    },
    plant: function (B, M, rt, t, pose) {
      var green = rt.color || [0.22, 0.46, 0.20];
      var sway = Math.sin(t * 1.5 + rt.seed) * 0.06 * (0.5 + state.wind);
      var crown = mMul(M, mk(0, 0.15, 0, 1, 1, 1, 0, 0, sway));
      B.add('sphereL', crown, 0, 0.34, 0, 0.75, 0.62, 0.75, 0, 0, 0, green, 0, normalOpt(0.05));
      B.add('sphereL', crown, 0.28, 0.22, 0.1, 0.52, 0.45, 0.52, 0, 0, 0, lighten(green, 0.12), 0, normalOpt(0.05));
      B.add('sphereL', crown, -0.26, 0.26, -0.12, 0.56, 0.5, 0.56, 0, 0, 0, darken(green, 0.78), 0, normalOpt(0.05));
      B.add('cyl', crown, 0, 0.14, 0, 0.1, 0.3, 0.1, 0, 0, 0, [0.32, 0.24, 0.14], 0, normalOpt(0.05));
    }
  };

  /* ---------------- 照片 / 视频媒体 ---------------- */
  function disposeMedia() {
    var list = state.media || [];
    for (var i = 0; i < list.length; i++) {
      var m = list[i];
      try {
        if (gl) {
          if (m.tex) gl.deleteTexture(m.tex);
          if (m.glBuf) gl.deleteBuffer(m.glBuf);
          if (m.glVao) gl.deleteVertexArray(m.glVao);
        }
        if (m.video) {
          m.video.pause();
          try { m.video.removeAttribute('src'); m.video.load(); } catch (e) {}
          if (m.video.parentNode) m.video.parentNode.removeChild(m.video);
        }
        if (m.blobUrl && typeof URL !== 'undefined' && URL.revokeObjectURL) { try { URL.revokeObjectURL(m.blobUrl); } catch (e2) {} }
      } catch (e3) {}
    }
    state.media = [];
  }
  function publishState() { /* reserved */ }
  function mediaPlaceholderCanvas(m) {
    var c = document.createElement('canvas'); c.width = 320; c.height = 200;
    var g = c.getContext('2d');
    var gr = g.createLinearGradient(0, 0, 320, 200);
    gr.addColorStop(0, '#0d2140'); gr.addColorStop(0.55, '#123a5c'); gr.addColorStop(1, '#0b1830');
    g.fillStyle = gr; g.fillRect(0, 0, 320, 200);
    g.strokeStyle = 'rgba(120,190,255,.35)'; g.lineWidth = 2; g.strokeRect(6, 6, 308, 188);
    g.fillStyle = 'rgba(160,215,255,.55)';
    g.beginPath(); g.arc(160, 84, 26, 0, TAU); g.fill();
    if (m.type === 'video') { g.fillStyle = '#0d2140'; g.beginPath(); g.moveTo(152, 70); g.lineTo(152, 98); g.lineTo(176, 84); g.closePath(); g.fill(); }
    else { g.fillStyle = '#0d2140'; g.fillRect(146, 74, 28, 20); g.beginPath(); g.arc(160, 84, 7, 0, TAU); g.fillStyle = 'rgba(160,215,255,.55)'; g.fill(); }
    g.fillStyle = 'rgba(210,235,255,.85)'; g.font = '600 15px "Microsoft YaHei",sans-serif'; g.textAlign = 'center';
    g.fillText(m.label || (m.type === 'video' ? '视频媒体' : '照片媒体'), 160, 138, 280);
    g.fillStyle = 'rgba(130,180,230,.65)'; g.font = '11px "Microsoft YaHei",sans-serif';
    g.fillText(m.failed ? '资源加载失败（占位）' : (m.type === 'video' ? 'VIDEO · 等待视频流' : 'PHOTO · 等待图像'), 160, 162, 280);
    return c;
  }
  function createMediaTexture() {
    var tex = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, tex);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    return tex;
  }
  function uploadCanvasToMedia(m, canvas) {
    try {
      gl.bindTexture(gl.TEXTURE_2D, m.tex);
      gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, true);
      gl.pixelStorei(gl.UNPACK_PREMULTIPLY_ALPHA_WEBGL, false);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, canvas);
      gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, false);
    } catch (e) { logErr(e); }
  }
  function refreshMediaPlaceholder(m) { if (m && m.tex && gl) uploadCanvasToMedia(m, mediaPlaceholderCanvas(m)); }
  function uploadImageToMedia(m, img) {
    try {
      var maxS = 1024, iw = img.naturalWidth || img.width || 512, ih = img.naturalHeight || img.height || 512;
      var sc = Math.min(1, maxS / Math.max(iw, ih));
      var cw = Math.max(2, Math.round(iw * sc)), ch = Math.max(2, Math.round(ih * sc));
      var c = document.createElement('canvas'); c.width = cw; c.height = ch;
      c.getContext('2d').drawImage(img, 0, 0, cw, ch);
      uploadCanvasToMedia(m, c);
      m.hasTex = true;
    } catch (e) { logErr(e); }
  }
  function uploadVideoFrame(m, force) {
    var v = m.video;
    if (!v || !m.tex || v.readyState < 2 || !v.videoWidth || !v.videoHeight) return false;
    try {
      gl.bindTexture(gl.TEXTURE_2D, m.tex);
      gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, true);
      if (force || m.vidW !== v.videoWidth || m.vidH !== v.videoHeight) {
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, v);
        m.vidW = v.videoWidth; m.vidH = v.videoHeight; m.hasTex = true;
      } else {
        gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, gl.RGBA, gl.UNSIGNED_BYTE, v);
      }
      gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, false);
      return true;
    } catch (e) { gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, false); logErr(e); return false; }
  }
  function parseAssetResponse(d) {
    if (!d || d.ok === false) return null;
    var data = d.data || d.base64 || d.content || d.b64 || '';
    var mime = d.mime || d.content_type || 'application/octet-stream';
    if (typeof data === 'string' && /^data:/i.test(data)) return { url: data, blob: false };
    if (!data) { if (d.url) return { url: String(d.url), blob: false }; return null; }
    try {
      if (typeof atob === 'function' && typeof Blob !== 'undefined' && typeof URL !== 'undefined' && URL.createObjectURL) {
        var bin = atob(String(data).replace(/\s+/g, ''));
        var len = bin.length, u8 = new Uint8Array(len);
        for (var i = 0; i < len; i++) u8[i] = bin.charCodeAt(i);
        var blob = new Blob([u8], { type: mime });
        return { url: URL.createObjectURL(blob), blob: true };
      }
    } catch (e) {}
    return { url: 'data:' + mime + ';base64,' + data, blob: false };
  }
  function resolveMediaSrc(src) {
    return new Promise(function (resolve) {
      if (!src) { resolve(null); return; }
      var s = String(src).trim();
      if (/^data:/i.test(s) || /^blob:/i.test(s)) { resolve({ url: s, blob: false }); return; }
      if (/^asset:/i.test(s)) {
        var id = s.slice(6);
        if (assetsCache[id]) { resolve(assetsCache[id]); return; }
        actionCall('scene.world.asset_get', { id: id }).then(function (d) {
          var out = parseAssetResponse(d);
          if (out) { assetsCache[id] = out; resolve(out); return; }
          apiGet('/scene/world/asset_get?id=' + encodeURIComponent(id), 20000).then(function (d2) {
            var out2 = parseAssetResponse(d2);
            if (out2) assetsCache[id] = out2;
            resolve(out2);
          }).catch(function () { resolve(null); });
        });
        return;
      }
      resolve({ url: s, blob: false });
    });
  }
  function disposeAlbum() {
    try {
      var a = $('xwAlbum');
      if (a) { a.innerHTML = ''; a.classList.remove('show'); }
    } catch (e) {}
  }
  /* 真实房间模式底部的实拍照片/视频缩略图条：随时点开原始照片 */
  function buildAlbum(sc) {
    disposeAlbum();
    var a = $('xwAlbum');
    if (!a) return;
    var isReal = !!(sc && (sc.indoor || (sc.source && sc.source.mode === 'realroom')));
    var arr = (sc && Array.isArray(sc.media)) ? sc.media : [];
    if (!isReal || !arr.length) return;
    var hd = document.createElement('div');
    hd.className = 'hd';
    hd.textContent = '实拍资料';
    a.appendChild(hd);
    for (var i = 0; i < arr.length && i < 16; i++) {
      (function (raw, idx) {
        var r = raw || {};
        var type = String(r.type || 'photo').toLowerCase() === 'video' ? 'video' : 'photo';
        var it = document.createElement('div');
        it.className = 'it';
        it.title = (r.label || '') + (r.note ? ' · ' + r.note : '');
        var tag = document.createElement('div');
        tag.className = 'tag';
        tag.textContent = r.label || (type === 'video' ? '视频' : '照片') + (idx + 1);
        if (type === 'photo' && r.src) {
          resolveMediaSrc(r.src).then(function (rs) {
            if (!rs || !rs.url) return;
            if (!a.contains(it)) return;
            var im = document.createElement('img');
            im.src = rs.url; im.alt = r.label || '';
            it.insertBefore(im, it.firstChild);
          }).catch(function () {});
        } else {
          it.style.display = 'grid'; it.style.placeItems = 'center';
          it.style.color = '#9dc4e8'; it.style.fontSize = '11px';
          var vh = document.createElement('div');
          vh.textContent = type === 'video' ? '▶ 视频' : '—';
          it.appendChild(vh);
        }
        it.appendChild(tag);
        it.addEventListener('click', function () {
          var live = state.media[idx] || null;
          if (live) { openViewer(live); return; }
          openRawViewer(r);
        });
        a.appendChild(it);
      })(arr[i], i);
    }
    a.classList.toggle('show', !!state.layers.media);
  }
  function buildMedia(sc) {
    disposeMedia();
    state.media = [];
    if (!gl) return;
    var scRM = state.scene;
    if (scRM && (scRM.indoor || (scRM.source && scRM.source.mode === 'realroom'))) return; // 真实房间：照片不贴墙/不悬浮，进相册条
    var bs = getBS();
    var arr = sc.media || [];
    var pool = $('xwVideoPool');
    for (var i = 0; i < arr.length; i++) {
      try {
        var r = arr[i] || {};
        var type = String(r.type || 'photo').toLowerCase() === 'video' ? 'video' : 'photo';
        var pos = vec3n(r.pos, [0.5, 0.5, 0.55]);
        var c = normToWorld(clamp(pos[0], -0.5, 1.5), clamp(pos[1], 0, 1.5), clamp(pos[2], -0.5, 1.5));
        var szArr = Array.isArray(r.size) ? r.size : [0.3, num(r.size && r.size[0], 0.3) ? 0.21 : 0.21];
        if (r.size && typeof r.size === 'object' && !Array.isArray(r.size)) szArr = [r.size.w, r.size.h];
        var wN = clamp(num(szArr[0], 0.3), 0.04, 1.2), hN = clamp(num(szArr[1], 0.21), 0.04, 1.2);
        var halfW = wN * bs.x * 0.5, halfH = hN * bs.y * 0.5;
        var right, up, normal;
        if (Array.isArray(r.facing) && r.facing.length >= 3) {
          normal = [num(r.facing[0], 0), num(r.facing[1], 0), num(r.facing[2], 1)];
          var nl = Math.hypot(normal[0], normal[1], normal[2]) || 1;
          normal = [normal[0] / nl, normal[1] / nl, normal[2] / nl];
          if (Math.abs(normal[1]) > 0.92) right = [1, 0, 0];
          else { var rl = Math.hypot(normal[2], normal[0]) || 1; right = [normal[2] / rl, 0, -normal[0] / rl]; }
          up = [normal[1] * right[2] - normal[2] * right[1], normal[2] * right[0] - normal[0] * right[2], normal[0] * right[1] - normal[1] * right[0]];
        } else {
          var rot = normRot3(r.rot);
          var R = mk(0, 0, 0, 1, 1, 1, rot[0], rot[1], rot[2]);
          right = [R[0], R[1], R[2]]; up = [R[4], R[5], R[6]]; normal = [R[8], R[9], R[10]];
        }
        var m = {
          id: String(r.id || ('media_' + i)), type: type, label: String(r.label || ''), note: String(r.note || ''),
          src: r.src || '', loop: r.loop !== false, muted: r.muted !== false,
          cx: c[0], cy: c[1], cz: c[2], right: right, up: up, normal: normal,
          halfW: halfW, halfH: halfH, failed: false, hasTex: false, tex: null, video: null, img: null, blobUrl: '', srcUrl: ''
        };
        // 四边带边框的公告板几何（1.08 倍，uv -0.04..1.04）
        var Qw = halfW * 1.08, Qh = halfH * 1.08;
        var vx = [], vy = [], vz = [], uu = [], vv = [];
        var corners = [[-1, -1], [1, -1], [1, 1], [-1, 1]];
        var order = [0, 1, 2, 0, 2, 3];
        for (var k = 0; k < 6; k++) {
          var cr = corners[order[k]];
          vx.push(c[0] + right[0] * cr[0] * Qw + up[0] * cr[1] * Qh);
          vy.push(c[1] + right[1] * cr[0] * Qw + up[1] * cr[1] * Qh);
          vz.push(c[2] + right[2] * cr[0] * Qw + up[2] * cr[1] * Qh);
          uu.push(0.5 + cr[0] * 0.54); vv.push(0.5 + cr[1] * 0.54);
        }
        var verts = new Float32Array(6 * 5);
        for (k = 0; k < 6; k++) { verts[k * 5] = vx[k]; verts[k * 5 + 1] = vy[k]; verts[k * 5 + 2] = vz[k]; verts[k * 5 + 3] = uu[k]; verts[k * 5 + 4] = vv[k]; }
        m.glBuf = gl.createBuffer();
        gl.bindBuffer(gl.ARRAY_BUFFER, m.glBuf);
        gl.bufferData(gl.ARRAY_BUFFER, verts, gl.STATIC_DRAW);
        m.glVao = gl.createVertexArray();
        gl.bindVertexArray(m.glVao);
        gl.bindBuffer(gl.ARRAY_BUFFER, m.glBuf);
        gl.enableVertexAttribArray(0); gl.vertexAttribPointer(0, 3, gl.FLOAT, false, 20, 0);
        gl.enableVertexAttribArray(1); gl.vertexAttribPointer(1, 2, gl.FLOAT, false, 20, 12);
        gl.bindVertexArray(null);
        m.tex = createMediaTexture();
        refreshMediaPlaceholder(m);
        state.media.push(m);
        // 异步加载真实资源
        (function (mm, raw) {
          var srcStr = raw.src;
          if (!srcStr) { mm.failed = true; refreshMediaPlaceholder(mm); return; }
          resolveMediaSrc(srcStr).then(function (rs) {
            if (!rs || !rs.url) { mm.failed = true; refreshMediaPlaceholder(mm); return; }
            if (state.media.indexOf(mm) < 0) { if (rs.blob) { try { URL.revokeObjectURL(rs.url); } catch (e0) {} } return; }
            mm.srcUrl = rs.url;
            if (rs.blob) mm.blobUrl = rs.url;
            if (mm.type === 'photo') {
              var img = new Image();
              img.onload = function () { if (state.media.indexOf(mm) >= 0) uploadImageToMedia(mm, img); mm.img = img; };
              img.onerror = function () { mm.failed = true; refreshMediaPlaceholder(mm); };
              img.src = rs.url;
            } else {
              var v = document.createElement('video');
              v.muted = true; v.loop = mm.loop; v.playsInline = true; v.setAttribute('playsinline', ''); v.preload = 'auto'; v.controls = false;
              v.style.width = '2px'; v.style.height = '2px';
              v.src = rs.url;
              if (pool) pool.appendChild(v); else document.body.appendChild(v);
              mm.video = v;
              v.addEventListener('loadeddata', function () {
                try { uploadVideoFrame(mm, true); if (state.playing && state.open) { var p1 = v.play(); if (p1 && p1.catch) p1.catch(function () {}); } } catch (e1) {}
              });
              v.addEventListener('canplay', function () {
                if (state.playing && state.open && v.paused) { try { var p2 = v.play(); if (p2 && p2.catch) p2.catch(function () {}); } catch (e2) {} }
              });
              v.addEventListener('error', function () { mm.failed = true; refreshMediaPlaceholder(mm); });
              try { var p0 = v.play(); if (p0 && p0.catch) p0.catch(function () {}); } catch (e3) {}
            }
          });
        })(m, r);
      } catch (e) { logErr(e); }
    }
  }
  function updateMediaTextures() {
    if (!state.layers.media) return;
    var list = state.media;
    for (var i = 0; i < list.length; i++) {
      var m = list[i];
      if (m.type === 'video' && m.video && !m.failed && !m.video.paused) uploadVideoFrame(m, false);
    }
  }
  function pauseAllVideos() {
    var list = state.media || [];
    for (var i = 0; i < list.length; i++) if (list[i].video) { try { list[i].video.pause(); } catch (e) {} }
  }
  function resumeAllVideos() {
    if (!state.open || !state.playing) return;
    var list = state.media || [];
    for (var i = 0; i < list.length; i++) if (list[i].video) { try { var p = list[i].video.play(); if (p && p.catch) p.catch(function () {}); } catch (e) {} }
  }
  function openViewer(m) {
    try {
      var v = $('xwViewer'), body = $('xwViewerBody'), cap = $('xwViewerCap');
      if (!v || !body) return;
      body.innerHTML = '';
      cap.textContent = (m.label || (m.type === 'video' ? '视频' : '照片')) + (m.note ? ' · ' + m.note : '');
      if (m.type === 'video' && m.srcUrl) {
        var vd = document.createElement('video');
        vd.src = m.srcUrl; vd.controls = true; vd.autoplay = true; vd.loop = m.loop; vd.playsInline = true; vd.muted = !!m.muted;
        body.appendChild(vd);
        try { var p = vd.play(); if (p && p.catch) p.catch(function () {}); } catch (e) {}
      } else if (m.srcUrl) {
        var im = document.createElement('img');
        im.src = m.srcUrl; im.alt = m.label || '';
        body.appendChild(im);
      } else {
        var d = document.createElement('div');
        d.textContent = '媒体资源不可用';
        d.style.cssText = 'padding:40px 60px;color:#9db8d6;font-size:13px';
        body.appendChild(d);
      }
      v.classList.add('show');
    } catch (e) { logErr(e); }
  }
  function openRawViewer(r) {
    if (!r || !r.src) return;
    var type = String(r.type || 'photo').toLowerCase() === 'video' ? 'video' : 'photo';
    resolveMediaSrc(r.src).then(function (rs) {
      if (!rs || !rs.url) return;
      openViewer({ type: type, label: r.label || '', note: r.note || '', srcUrl: rs.url, loop: r.loop !== false, muted: r.muted !== false });
      if (rs.blob) { try { setTimeout(function () { URL.revokeObjectURL(rs.url); }, 60000); } catch (e) {} }
    }).catch(function () {});
  }
  function closeViewer() {
    try {
      var v = $('xwViewer'), body = $('xwViewerBody');
      if (body) {
        var vs = body.querySelectorAll('video');
        for (var i = 0; i < vs.length; i++) { try { vs[i].pause(); vs[i].removeAttribute('src'); } catch (e) {} }
        body.innerHTML = '';
      }
      if (v) v.classList.remove('show');
    } catch (e2) {}
  }
  function clearViewer() { closeViewer(); }

  /* ---------------- 3DGS：PLY 解析 + 去絮状清理 + 上传 ---------------- */
  function typeSize(t) {
    t = String(t || '').toLowerCase();
    if (t === 'char' || t === 'int8' || t === 'uchar' || t === 'uint8') return 1;
    if (t === 'short' || t === 'int16' || t === 'ushort' || t === 'uint16') return 2;
    if (t === 'int' || t === 'int32' || t === 'uint' || t === 'uint32' || t === 'float' || t === 'float32') return 4;
    if (t === 'double' || t === 'float64') return 8;
    return 4;
  }
  function readScalar(dv, off, t, le) {
    t = String(t || '').toLowerCase();
    if (t === 'char' || t === 'int8') return dv.getInt8(off);
    if (t === 'uchar' || t === 'uint8') return dv.getUint8(off);
    if (t === 'short' || t === 'int16') return dv.getInt16(off, le);
    if (t === 'ushort' || t === 'uint16') return dv.getUint16(off, le);
    if (t === 'int' || t === 'int32') return dv.getInt32(off, le);
    if (t === 'uint' || t === 'uint32') return dv.getUint32(off, le);
    if (t === 'double' || t === 'float64') return dv.getFloat64(off, le);
    return dv.getFloat32(off, le);
  }
  function parsePLY(input) {
    var bytes = input instanceof Uint8Array ? input : new Uint8Array(input);
    var needle = 'end_header';
    var scanLimit = Math.min(bytes.length, 2 * 1024 * 1024);
    var idx = -1, i, j;
    for (i = 0; i <= scanLimit - needle.length; i++) {
      var ok = true;
      for (j = 0; j < needle.length; j++) { if (bytes[i + j] !== needle.charCodeAt(j)) { ok = false; break; } }
      if (ok) { idx = i; break; }
    }
    if (idx < 0) throw new Error('不是有效的 PLY（未找到 end_header）');
    var dataStart = idx + needle.length;
    while (dataStart < bytes.length && (bytes[dataStart] === 10 || bytes[dataStart] === 13)) dataStart++;
    var decoder = new TextDecoder('utf-8');
    var header = decoder.decode(bytes.subarray(0, dataStart));
    var lines = header.split(/\r?\n/);
    var format = '', elements = [], cur = null;
    for (var li = 0; li < lines.length; li++) {
      var line = lines[li].trim();
      if (!line) continue;
      var parts = line.split(/\s+/);
      var key = parts[0].toLowerCase();
      if (li === 0) { if (key !== 'ply') throw new Error('不是有效的 PLY 文件'); continue; }
      if (key === 'format') format = (parts[1] || '').toLowerCase();
      else if (key === 'element') {
        cur = { name: (parts[1] || '').toLowerCase(), count: parseInt(parts[2], 10) || 0, props: [] };
        elements.push(cur);
      } else if (key === 'property' && cur) {
        if ((parts[1] || '').toLowerCase() === 'list') cur.props.push({ list: true, countType: parts[2], itemType: parts[3], name: (parts[4] || '').toLowerCase() });
        else cur.props.push({ list: false, type: parts[1], name: (parts[2] || '').toLowerCase() });
      }
    }
    var vEl = null, vIdx = -1;
    for (var e = 0; e < elements.length; e++) if (elements[e].name === 'vertex') { vEl = elements[e]; vIdx = e; break; }
    if (!vEl || !vEl.count) throw new Error('PLY 缺少顶点数据（element vertex）');
    var props = vEl.props;
    var map = {}, hasListProp = false;
    for (i = 0; i < props.length; i++) {
      if (props[i].list) hasListProp = true;
      map[props[i].name] = i;
    }
    if (hasListProp) throw new Error('不支持的 PLY 顶点列表属性');
    function findIdx(names) { for (var n = 0; n < names.length; n++) if (map[names[n]] !== undefined) return map[names[n]]; return -1; }
    var xi = map['x'], yi = map['y'], zi = map['z'];
    if (xi === undefined || yi === undefined || zi === undefined) throw new Error('PLY 顶点缺少 x/y/z 属性');
    var dcIdx = [map['f_dc_0'], map['f_dc_1'], map['f_dc_2']];
    if (dcIdx[0] === undefined || dcIdx[1] === undefined || dcIdx[2] === undefined) dcIdx = null;
    var rgbIdx = [findIdx(['red', 'r', 'diffuse_red']), findIdx(['green', 'g', 'diffuse_green']), findIdx(['blue', 'b', 'diffuse_blue'])];
    if (rgbIdx[0] < 0 || rgbIdx[1] < 0 || rgbIdx[2] < 0) rgbIdx = null;
    var opIdx = findIdx(['opacity', 'alpha']);
    var scIdx = [map['scale_0'], map['scale_1'], map['scale_2']];
    if (scIdx[0] === undefined || scIdx[1] === undefined || scIdx[2] === undefined) scIdx = null;
    var rotIdx = [map['rot_0'], map['rot_1'], map['rot_2'], map['rot_3']];
    if (rotIdx[0] === undefined || rotIdx[1] === undefined || rotIdx[2] === undefined || rotIdx[3] === undefined) rotIdx = null;
    var limit = Math.min(vEl.count, MAX_PARSE_POINTS);
    var pos = new Float32Array(limit * 3);
    var dc = dcIdx ? new Float32Array(limit * 3) : null;
    var rgb = rgbIdx ? new Float32Array(limit * 3) : null;
    var rgbInt = false, rgbMax = 255;
    if (rgbIdx) {
      var rt = String(props[rgbIdx[0]].type || '').toLowerCase();
      if (rt !== 'float' && rt !== 'float32' && rt !== 'double' && rt !== 'float64') { rgbInt = true; rgbMax = typeSize(rt) === 1 ? 255 : (typeSize(rt) === 2 ? 65535 : 1); }
    }
    var ops = opIdx !== undefined ? new Float32Array(limit) : null;
    var scales = scIdx ? new Float32Array(limit * 3) : null;
    var rots = rotIdx ? new Float32Array(limit * 4) : null;
    var stored = 0, gaussian = !!(ops && scales);
    var isAscii = format.indexOf('ascii') >= 0;
    var isBinLE = format.indexOf('binary_little_endian') >= 0;
    var isBinBE = format.indexOf('binary_big_endian') >= 0;
    if (!isAscii && !isBinLE && !isBinBE) throw new Error('不支持的 PLY 格式：' + (format || '未知'));

    if (isAscii) {
      var text = decoder.decode(bytes.subarray(dataStart));
      var rows = text.split(/\r?\n/);
      var rp = 0;
      // 跳过顶点之前元素的行
      for (var pre = 0; pre < vIdx; pre++) {
        var need = elements[pre].count;
        while (need > 0 && rp < rows.length) { if (rows[rp].trim()) need--; rp++; }
      }
      for (var r = 0; r < vEl.count && rp < rows.length; r++) {
        var ln = rows[rp++];
        if (!ln || !ln.trim()) { r--; continue; }
        var tk = ln.trim().split(/\s+/);
        if (tk.length < props.length) continue;
        if (stored >= limit) continue;
        var x = parseFloat(tk[xi]), y = parseFloat(tk[yi]), z = parseFloat(tk[zi]);
        var o = stored * 3;
        pos[o] = isFinite(x) ? x : 0; pos[o + 1] = isFinite(y) ? y : 0; pos[o + 2] = isFinite(z) ? z : 0;
        if (dc) { dc[o] = parseFloat(tk[dcIdx[0]]) || 0; dc[o + 1] = parseFloat(tk[dcIdx[1]]) || 0; dc[o + 2] = parseFloat(tk[dcIdx[2]]) || 0; }
        if (rgb) { rgb[o] = parseFloat(tk[rgbIdx[0]]) || 0; rgb[o + 1] = parseFloat(tk[rgbIdx[1]]) || 0; rgb[o + 2] = parseFloat(tk[rgbIdx[2]]) || 0; }
        if (ops) ops[stored] = parseFloat(tk[opIdx]) || 0;
        if (scales) { scales[o] = parseFloat(tk[scIdx[0]]) || 0; scales[o + 1] = parseFloat(tk[scIdx[1]]) || 0; scales[o + 2] = parseFloat(tk[scIdx[2]]) || 0; }
        if (rots) { var ro = stored * 4; rots[ro] = parseFloat(tk[rotIdx[0]]) || 0; rots[ro + 1] = parseFloat(tk[rotIdx[1]]) || 0; rots[ro + 2] = parseFloat(tk[rotIdx[2]]) || 0; rots[ro + 3] = parseFloat(tk[rotIdx[3]]) || 0; }
        stored++;
      }
    } else {
      var le = isBinLE;
      var dv = new DataView(bytes.buffer, bytes.byteOffset + dataStart, bytes.byteLength - dataStart);
      var off = 0;
      // 跳过前置元素
      for (var pre2 = 0; pre2 < vIdx; pre2++) {
        var el = elements[pre2];
        var hasL = false, rsz = 0;
        for (var q = 0; q < el.props.length; q++) { if (el.props[q].list) hasL = true; else rsz += typeSize(el.props[q].type); }
        if (!hasL) off += rsz * el.count;
        else { for (var rr = 0; rr < el.count; rr++) { for (var sp = 0; sp < el.props.length; sp++) { var ep = el.props[sp]; if (ep.list) { var cnt = readScalar(dv, off, ep.countType, le); off += typeSize(ep.countType) + Math.max(0, cnt) * typeSize(ep.itemType); } else off += typeSize(ep.type); } } }
      }
      var propOff = new Array(props.length), rowSize = 0;
      for (i = 0; i < props.length; i++) { propOff[i] = rowSize; rowSize += typeSize(props[i].type); }
      var xo = propOff[xi], yo = propOff[yi], zo = propOff[zi], xT = props[xi].type, yT = props[yi].type, zT = props[zi].type;
      var maxRows = Math.min(vEl.count, limit, rowSize > 0 ? Math.floor((dv.byteLength - off) / rowSize) : 0);
      for (var r2 = 0; r2 < maxRows; r2++) {
        var b0 = off + r2 * rowSize, o3 = r2 * 3;
        pos[o3] = readScalar(dv, b0 + xo, xT, le); pos[o3 + 1] = readScalar(dv, b0 + yo, yT, le); pos[o3 + 2] = readScalar(dv, b0 + zo, zT, le);
        if (dc) {
          dc[o3] = readScalar(dv, b0 + propOff[dcIdx[0]], props[dcIdx[0]].type, le);
          dc[o3 + 1] = readScalar(dv, b0 + propOff[dcIdx[1]], props[dcIdx[1]].type, le);
          dc[o3 + 2] = readScalar(dv, b0 + propOff[dcIdx[2]], props[dcIdx[2]].type, le);
        }
        if (rgb) {
          rgb[o3] = readScalar(dv, b0 + propOff[rgbIdx[0]], props[rgbIdx[0]].type, le);
          rgb[o3 + 1] = readScalar(dv, b0 + propOff[rgbIdx[1]], props[rgbIdx[1]].type, le);
          rgb[o3 + 2] = readScalar(dv, b0 + propOff[rgbIdx[2]], props[rgbIdx[2]].type, le);
        }
        if (ops) ops[r2] = readScalar(dv, b0 + propOff[opIdx], props[opIdx].type, le);
        if (scales) {
          scales[o3] = readScalar(dv, b0 + propOff[scIdx[0]], props[scIdx[0]].type, le);
          scales[o3 + 1] = readScalar(dv, b0 + propOff[scIdx[1]], props[scIdx[1]].type, le);
          scales[o3 + 2] = readScalar(dv, b0 + propOff[scIdx[2]], props[scIdx[2]].type, le);
        }
        if (rots) {
          var o4 = r2 * 4;
          rots[o4] = readScalar(dv, b0 + propOff[rotIdx[0]], props[rotIdx[0]].type, le);
          rots[o4 + 1] = readScalar(dv, b0 + propOff[rotIdx[1]], props[rotIdx[1]].type, le);
          rots[o4 + 2] = readScalar(dv, b0 + propOff[rotIdx[2]], props[rotIdx[2]].type, le);
          rots[o4 + 3] = readScalar(dv, b0 + propOff[rotIdx[3]], props[rotIdx[3]].type, le);
        }
        stored++;
      }
    }
    if (stored < 1) throw new Error('PLY 未解析到有效顶点');
    return {
      count: stored, total: vEl.count, positions: pos, dc: dc, rgb: rgb, rgbInt: rgbInt, rgbMax: rgbMax,
      opacities: ops, scales: scales, rots: rots, gaussian: gaussian && !!rots
    };
  }

  function qtl(sorted, p) { var k = Math.round(p * (sorted.length - 1)); return sorted[clamp(k, 0, sorted.length - 1)]; }
  function robustBoundsXYZ(pos, n, kMul) {
    // 分层随机抽样：避免等间隔抽样与周期分布混叠导致包围盒偏斜
    var S = Math.min(n, 24000);
    var stepN = n / Math.max(1, S);
    var rngS = 2463534242;
    var xs = [], ys = [], zs = [];
    for (var k = 0; k < S; k++) {
      rngS = (Math.imul(rngS, 1664525) + 1013904223) >>> 0;
      var i = Math.floor((k + rngS / 4294967296) * stepN);
      if (i >= n) i = n - 1; if (i < 0) i = 0;
      xs.push(pos[i * 3]); ys.push(pos[i * 3 + 1]); zs.push(pos[i * 3 + 2]);
    }
    xs.sort(function (a, b) { return a - b; }); ys.sort(function (a, b) { return a - b; }); zs.sort(function (a, b) { return a - b; });
    function rng(arr) {
      // 3DGS 导出常带 ±100 级离群背景点（约 4%）；用 5%-95% 分位 + 3% 余量锁定真实房间包络
      var lo = qtl(arr, 0.05), hi = qtl(arr, 0.95);
      var pad = Math.max(1e-9, (hi - lo) * 0.03);
      lo -= pad; hi += pad;
      if (lo < arr[0]) lo = arr[0];
      if (hi > arr[arr.length - 1]) hi = arr[arr.length - 1];
      if (!(hi > lo)) { lo = arr[0]; hi = arr[arr.length - 1]; }
      return [lo, hi];
    }
    var rx = rng(xs), ry = rng(ys), rz = rng(zs);
    function wide(arr) {
      var a = qtl(arr, 0.05), b = qtl(arr, 0.95), med = qtl(arr, 0.5);
      var sp = Math.max(1e-9, b - a);
      return [med - 4 * sp, med + 4 * sp];
    }
    var wx = wide(xs), wy = wide(ys), wz = wide(zs);
    return {
      minX: rx[0], maxX: rx[1], minY: ry[0], maxY: ry[1], minZ: rz[0], maxZ: rz[1],
      fMinX: wx[0], fMaxX: wx[1], fMinY: wy[0], fMaxY: wy[1], fMinZ: wz[0], fMaxZ: wz[1],
      fullX: xs[0], fullX1: xs[xs.length - 1], fullY: ys[0], fullY1: ys[ys.length - 1], fullZ: zs[0], fullZ1: zs[zs.length - 1]
    };
  }

  function cleanSplats(parsed, clean, cap) {
    clean = clean || {};
    var enabled = clean.enabled !== false;
    var n = parsed.count;
    var pos = parsed.positions;
    var kMul = clamp(num(clean.outlier_k, 2.5), 1.2, 6);
    var rb = robustBoundsXYZ(pos, n, kMul);
    var spanX = Math.max(1e-7, rb.maxX - rb.minX), spanY = Math.max(1e-7, rb.maxY - rb.minY), spanZ = Math.max(1e-7, rb.maxZ - rb.minZ);
    var bs = getBS();
    var fx = bs.x / spanX, fy = bs.y / spanY, fz = bs.z / spanZ, fAvg = (fx + fy + fz) / 3;
    var avgExtWorld = (bs.x + bs.y + bs.z) / 3;
    var scNow = state.scene;
    var roomUniform = !!(scNow && (scNow.indoor || (scNow.source && scNow.source.mode === 'realroom')));
    var rbCx = (rb.minX + rb.maxX) * 0.5, rbCy = (rb.minY + rb.maxY) * 0.5, rbCz = (rb.minZ + rb.maxZ) * 0.5;
    var roomUnitF = Math.min(bs.x, bs.y, bs.z) / Math.max(1e-7, Math.max(spanX, spanY, spanZ));
    // 高斯线性尺度与世界位置使用同一缩放系数，保证 3DGS 几何/视角完全一致
    var sizeF = roomUniform ? roomUnitF : fAvg;
    // 检测 opacity / scale 编码
    var gaussian = !!parsed.gaussian && !!parsed.opacities && !!parsed.scales && !!parsed.rots;
    var opLogits = false, scLog = gaussian;
    if (gaussian) {
      var Senc = Math.min(n, 3000), stepEnc = n / Math.max(1, Senc), rngE = 987654321;
      var sMin = 1e9, sMax = -1e9, oMin = 1e9, oMax = -1e9, negS = 0, cntS = 0;
      for (var ie = 0; ie < Senc; ie++) {
        rngE = (Math.imul(rngE, 1664525) + 1013904223) >>> 0;
        var idxE = Math.floor((ie + rngE / 4294967296) * stepEnc); if (idxE >= n) idxE = n - 1;
        var sv0 = parsed.scales[idxE * 3], sv1 = parsed.scales[idxE * 3 + 1], sv2 = parsed.scales[idxE * 3 + 2];
        if (sv0 < sMin) sMin = sv0; if (sv0 > sMax) sMax = sv0;
        if (sv1 < sMin) sMin = sv1; if (sv1 > sMax) sMax = sv1;
        if (sv2 < sMin) sMin = sv2; if (sv2 > sMax) sMax = sv2;
        if (sv0 < -0.02 || sv1 < -0.02 || sv2 < -0.02) negS++;
        cntS++;
        var ov = parsed.opacities[idxE];
        if (ov < oMin) oMin = ov; if (ov > oMax) oMax = ov;
      }
      opLogits = (oMin < -0.001 || oMax > 1.001);
      // scale：出现负值→对数编码；全部位于 (0,1] → 线性；否则对数
      if (negS > 0) scLog = true;
      else if (sMin >= -0.001 && sMax <= 1.02) scLog = false;
      else scLog = true;
    }
    var minOp = gaussian ? clamp(num(clean.min_opacity, enabled ? 0.10 : 0.0), 0.0, 0.95) : 0.0;
    var maxSigWorld = gaussian ? clamp(num(clean.max_splat_size, enabled ? 0.06 : 0.3), 0.003, 0.5) * avgExtWorld : 0.03;
    if (maxSigWorld > avgExtWorld * 0.3) maxSigWorld = avgExtWorld * 0.3;
    // RGB 归一化因子
    var rgbDiv = 1;
    if (parsed.rgb && parsed.rgbInt) rgbDiv = parsed.rgbMax || 255;
    else if (parsed.rgb) {
      var mx = 0;
      for (var s0 = 0; s0 < Math.min(n, 500); s0++) { var vv = Math.max(parsed.rgb[s0 * 3], parsed.rgb[s0 * 3 + 1], parsed.rgb[s0 * 3 + 2]); if (vv > mx) mx = vv; }
      if (mx > 1.5) rgbDiv = 255;
    }
    // 第一遍：统计网格密度（仅统计通过边界/透明度/尺寸过滤的点）
    var G = 34, G2 = G * G, G3 = G * G * G;
    var counts = new Int32Array(G3);
    var cand = new Int32Array(n), candCell = new Int32Array(n), m = 0;
    var droppedBounds = 0, droppedOp = 0, droppedSize = 0, droppedNaN = 0, droppedEnc = 0;
    var slackX = spanX * 0.02, slackY = spanY * 0.02, slackZ = spanZ * 0.02;
    var fMinX = (rb.fMinX !== undefined ? rb.fMinX : rb.minX) - slackX, fMaxX = (rb.fMaxX !== undefined ? rb.fMaxX : rb.maxX) + slackX;
    var fMinY = (rb.fMinY !== undefined ? rb.fMinY : rb.minY) - slackY, fMaxY = (rb.fMaxY !== undefined ? rb.fMaxY : rb.maxY) + slackY;
    var fMinZ = (rb.fMinZ !== undefined ? rb.fMinZ : rb.minZ) - slackZ, fMaxZ = (rb.fMaxZ !== undefined ? rb.fMaxZ : rb.maxZ) + slackZ;
    var invSX = 1 / spanX, invSY = 1 / spanY, invSZ = 1 / spanZ;
    var logSMax = Math.log(Math.max(1e-6, maxSigWorld / Math.max(1e-6, sizeF)));
    for (var pi = 0; pi < n; pi++) {
      var x = pos[pi * 3], y = pos[pi * 3 + 1], z = pos[pi * 3 + 2];
      if (!isFinite(x) || !isFinite(y) || !isFinite(z)) { droppedNaN++; continue; }
      if (x < fMinX || x > fMaxX || y < fMinY || y > fMaxY || z < fMinZ || z > fMaxZ) { droppedBounds++; continue; }
      if (gaussian) {
        var ov2 = parsed.opacities[pi];
        var p2 = opLogits ? (1 / (1 + Math.exp(-ov2))) : ov2;
        if (!isFinite(p2)) p2 = 0;
        if (p2 < minOp) { droppedOp++; continue; }
        var s0v = parsed.scales[pi * 3], s1v = parsed.scales[pi * 3 + 1], s2v = parsed.scales[pi * 3 + 2];
        if (!isFinite(s0v) || !isFinite(s1v) || !isFinite(s2v)) { droppedNaN++; continue; }
        var lx = scLog ? Math.exp(clamp(s0v, -30, 30)) : s0v;
        var ly = scLog ? Math.exp(clamp(s1v, -30, 30)) : s1v;
        var lz = scLog ? Math.exp(clamp(s2v, -30, 30)) : s2v;
        var msx = Math.max(lx, ly, lz);
        if (!(msx > 0) || msx * sizeF > maxSigWorld * 1.0001) { droppedSize++; continue; }
      }
      var nx = (x - rb.minX) * invSX, ny = (y - rb.minY) * invSY, nz = (z - rb.minZ) * invSZ;
      var gx = clamp(Math.floor(nx * G), 0, G - 1), gy = clamp(Math.floor(ny * G), 0, G - 1), gz = clamp(Math.floor(nz * G), 0, G - 1);
      var ci = gx + gy * G + gz * G2;
      cand[m] = pi; candCell[m] = ci; m++;
      counts[ci]++;
    }
    if (m === 0) throw new Error('清理后没有可用的高斯点（可能是空模型或过滤阈值过高）');
    // 第二遍：邻域孤立点剔除 + 生成世界空间数据
    var kpos = new Float32Array(m * 3), kcol = new Float32Array(m * 4), kscl = new Float32Array(m * 3), krot = new Float32Array(m * 4), kcell = new Int32Array(m);
    var kCount = 0, droppedGrid = 0;
    var minNeigh = enabled ? 2 : 1;
    var SH0 = SH_C0;
    var defaultSig = 0.0035 * avgExtWorld;
    for (var c2 = 0; c2 < m; c2++) {
      var idx = cand[c2], cell = candCell[c2];
      if (enabled && m > 60) {
        var gx0 = cell % G, gy0 = Math.floor(cell / G) % G, gz0 = Math.floor(cell / G2);
        var sum = 0;
        for (var dzI = -1; dzI <= 1; dzI++) {
          var zz = gz0 + dzI; if (zz < 0 || zz >= G) continue;
          for (var dyI = -1; dyI <= 1; dyI++) {
            var yy = gy0 + dyI; if (yy < 0 || yy >= G) continue;
            for (var dxI = -1; dxI <= 1; dxI++) {
              var xx2 = gx0 + dxI; if (xx2 < 0 || xx2 >= G) continue;
              sum += counts[xx2 + yy * G + zz * G2];
            }
          }
        }
        if (sum < minNeigh) { droppedGrid++; continue; }
      }
      var s3 = idx * 3, d3 = kCount * 3, d4 = kCount * 4;
      var pxr = pos[s3], pyr = pos[s3 + 1], pzr = pos[s3 + 2];
      var nxw = (pxr - rb.minX) * invSX, nyw = (pyr - rb.minY) * invSY, nzw = (pzr - rb.minZ) * invSZ;
      if (roomUniform) {
        // 真实房间：按最长轴统一缩放，保持扫描房间的真实长宽高比例（避免各轴拉伸成正方体）
        var uf = roomUnitF;
        kpos[d3] = (pxr - rbCx) * uf;
        kpos[d3 + 1] = bs.y * 0.5 + (pyr - rbCy) * uf;
        kpos[d3 + 2] = (pzr - rbCz) * uf;
      } else {
        kpos[d3] = (nxw - 0.5) * bs.x; kpos[d3 + 1] = nyw * bs.y; kpos[d3 + 2] = (nzw - 0.5) * bs.z;
      }
      // 颜色
      var cr = 0.7, cg = 0.7, cb = 0.72;
      if (parsed.dc) {
        cr = clamp(0.5 + SH0 * parsed.dc[s3], 0, 1); cg = clamp(0.5 + SH0 * parsed.dc[s3 + 1], 0, 1); cb = clamp(0.5 + SH0 * parsed.dc[s3 + 2], 0, 1);
      } else if (parsed.rgb) {
        cr = clamp(parsed.rgb[s3] / rgbDiv, 0, 1); cg = clamp(parsed.rgb[s3 + 1] / rgbDiv, 0, 1); cb = clamp(parsed.rgb[s3 + 2] / rgbDiv, 0, 1);
      }
      var alpha = 0.94, sA = 0, sB = 1, sC = defaultSig, sD = defaultSig;
      if (gaussian) {
        var ov3 = parsed.opacities[idx];
        alpha = opLogits ? (1 / (1 + Math.exp(-ov3))) : clamp(ov3, 0, 1);
        var a0 = parsed.scales[idx * 3], a1 = parsed.scales[idx * 3 + 1], a2 = parsed.scales[idx * 3 + 2];
        sA = (scLog ? Math.exp(clamp(a0, -30, 30)) : a0) * sizeF;
        sB = (scLog ? Math.exp(clamp(a1, -30, 30)) : a1) * sizeF;
        sC = (scLog ? Math.exp(clamp(a2, -30, 30)) : a2) * sizeF;
        // 尺寸夹紧：各轴独立裁剪，保留真实各向异性（不能把薄高斯短轴放大成长轴/8，否则会糊成白雾）
        var loS = Math.max(1e-7, 0.00002 * avgExtWorld);
        sA = clamp(sA, loS, maxSigWorld); sB = clamp(sB, loS, maxSigWorld); sC = clamp(sC, loS, maxSigWorld);
        var q0 = parsed.rots[idx * 4], q1 = parsed.rots[idx * 4 + 1], q2 = parsed.rots[idx * 4 + 2], q3 = parsed.rots[idx * 4 + 3];
        var ql = Math.sqrt(q0 * q0 + q1 * q1 + q2 * q2 + q3 * q3);
        if (ql > 1e-6 && isFinite(ql)) { sD = 1 / ql; krot[d4] = q0 * sD; krot[d4 + 1] = q1 * sD; krot[d4 + 2] = q2 * sD; krot[d4 + 3] = q3 * sD; }
        else { krot[d4] = 1; krot[d4 + 1] = 0; krot[d4 + 2] = 0; krot[d4 + 3] = 0; }
      } else {
        if (!isFinite(cr)) cr = 0.7; if (!isFinite(cg)) cg = 0.7; if (!isFinite(cb)) cb = 0.72;
        krot[d4] = 1; krot[d4 + 1] = 0; krot[d4 + 2] = 0; krot[d4 + 3] = 0;
      }
      kpos[d3] = kpos[d3]; // no-op（保持清晰）
      kcol[d4] = cr; kcol[d4 + 1] = cg; kcol[d4 + 2] = cb; kcol[d4 + 3] = alpha;
      kscl[d3] = sA; kscl[d3 + 1] = sB; kscl[d3 + 2] = isFinite(sC) ? (gaussian ? sC : sC) : defaultSig;
      if (gaussian) kcell[kCount] = cell;
      else kcell[kCount] = -1;
      kCount++;
    }
    if (kCount < 1) throw new Error('清理后没有可用的高斯点（孤立点过滤过多）');
    // 第三遍：按网格配额分层降采样（保结构）
    var outN = kCount;
    var sel = null;
    if (kCount > cap) {
      var keptCellCount = new Int32Array(G3);
      var cI;
      for (cI = 0; cI < kCount; cI++) if (kcell[cI] >= 0) keptCellCount[kcell[cI]]++;
      var quota = new Int32Array(G3), rem = new Float64Array(G3), sumQ = 0;
      for (cI = 0; cI < G3; cI++) {
        if (!keptCellCount[cI]) continue;
        var qf = keptCellCount[cI] * cap / kCount;
        quota[cI] = Math.floor(qf); rem[cI] = qf - quota[cI]; sumQ += quota[cI];
      }
      var budget = cap - sumQ;
      for (cI = 0; cI < G3 && budget > 0; cI++) if (rem[cI] > 0.5 && quota[cI] < keptCellCount[cI]) { quota[cI]++; budget--; }
      for (cI = 0; cI < G3 && budget > 0; cI++) if (rem[cI] > 1e-6 && quota[cI] < keptCellCount[cI]) { quota[cI]++; budget--; }
      sel = new Uint8Array(kCount);
      var used = new Int32Array(G3);
      outN = 0;
      for (cI = 0; cI < kCount; cI++) {
        var cc = kcell[cI];
        if (cc < 0) { // 非网格路径（点云）：均匀抽取
          if (cI % Math.max(1, Math.ceil(kCount / cap)) === 0 && outN < cap) { sel[cI] = 1; outN++; }
        } else if (used[cc] < quota[cc]) { used[cc]++; sel[cI] = 1; outN++; }
      }
      if (outN < 1) { sel = null; outN = kCount; }
    }
    var fpos = new Float32Array(outN * 3), fcol = new Float32Array(outN * 4), fscl = new Float32Array(outN * 3), frot = new Float32Array(outN * 4);
    var w = 0;
    for (var i3 = 0; i3 < kCount; i3++) {
      if (sel && !sel[i3]) continue;
      fpos[w * 3] = kpos[i3 * 3]; fpos[w * 3 + 1] = kpos[i3 * 3 + 1]; fpos[w * 3 + 2] = kpos[i3 * 3 + 2];
      fcol[w * 4] = kcol[i3 * 4]; fcol[w * 4 + 1] = kcol[i3 * 4 + 1]; fcol[w * 4 + 2] = kcol[i3 * 4 + 2]; fcol[w * 4 + 3] = kcol[i3 * 4 + 3];
      fscl[w * 3] = kscl[i3 * 3]; fscl[w * 3 + 1] = kscl[i3 * 3 + 1]; fscl[w * 3 + 2] = kscl[i3 * 3 + 2];
      frot[w * 4] = krot[i3 * 4]; frot[w * 4 + 1] = krot[i3 * 4 + 1]; frot[w * 4 + 2] = krot[i3 * 4 + 2]; frot[w * 4 + 3] = krot[i3 * 4 + 3];
      w++;
    }
    return {
      positions: fpos, colors: fcol, scales: fscl, rots: frot, count: outN,
      stats: {
        total: parsed.total || n, parsed: n, kept: outN, gaussian: gaussian, opacityLogits: opLogits, scaleLog: scLog,
        droppedBounds: droppedBounds, droppedOpacity: droppedOp, droppedSize: droppedSize, droppedGrid: droppedGrid, droppedNaN: droppedNaN,
        downsampledFrom: kCount, maxSigmaWorld: maxSigWorld,
        spanX: spanX, spanY: spanY, spanZ: spanZ,
        mapping: roomUniform ? { cx: rbCx, cy: rbCy, cz: rbCz, f: roomUnitF, bsy: bs.y } : null
      }
    };
  }
  function splatEntryModelId(sc) {
    var arr = (sc && sc.splats) || [];
    for (var i = 0; i < arr.length; i++) { var s = arr[i] || {}; if (s.model_id) return String(s.model_id); if (s.src) return String(s.src); }
    return '';
  }
  function disposeRoomModel() {
    var rm = state.roomModelMesh;
    if (!rm) return;
    try {
      if (gl) {
        if (rm.tex) gl.deleteTexture(rm.tex);
        for (var i = 0; i < rm.bufs.length; i++) gl.deleteBuffer(rm.bufs[i]);
        if (rm.vao) gl.deleteVertexArray(rm.vao);
      }
    } catch (e) {}
    state.roomModelMesh = null;
  }
  /* 语义化 3D 房间模型（几何+照片材质图集）：与 3DGS 同一 raw->world 映射 */
  function buildRoomModel(sc, cleaned) {
    disposeRoomModel();
    if (!gl || !sc || !sc.roomModel) return;
    var sm = cleaned && cleaned.stats && cleaned.stats.mapping;
    if (!sm || !sm.f) return;
    var mdl = sc.roomModel;
    var srcV = mdl.vertices, srcN = mdl.normals, srcU = mdl.uvs, srcC = mdl.colors, srcI = mdl.indices;
    if (!srcV || !srcU || !srcI) return;
    var nv = Math.floor(srcV.length / 3), nidx = srcI.length;
    var vp = new Float32Array(nv * 3), vn = new Float32Array((srcN ? srcN.length : 0)), vu = new Float32Array(srcU), vc = new Float32Array(srcC ? srcC.length : nv * 3);
    for (var i = 0; i < nv; i++) {
      vp[i * 3] = (srcV[i * 3] - sm.cx) * sm.f;
      vp[i * 3 + 1] = sm.bsy * 0.5 + (srcV[i * 3 + 1] - sm.cy) * sm.f;
      vp[i * 3 + 2] = (srcV[i * 3 + 2] - sm.cz) * sm.f;
    }
    if (srcN) vn.set(srcN); else { for (var j = 0; j < nv * 3; j++) vn[j] = 0; }
    if (srcC) vc.set(srcC); else { for (var k = 0; k < nv * 3; k++) vc[k] = 1; }
    var idx = new Uint32Array(nidx);
    for (var q = 0; q < nidx; q++) idx[q] = srcI[q] | 0;
    function mkBuf(data, target) {
      var b = gl.createBuffer();
      gl.bindBuffer(target || gl.ARRAY_BUFFER, b);
      gl.bufferData(target || gl.ARRAY_BUFFER, data, gl.STATIC_DRAW);
      return b;
    }
    var bufs = [mkBuf(vp), mkBuf(vn), mkBuf(vu), mkBuf(vc), mkBuf(idx, gl.ELEMENT_ARRAY_BUFFER)];
    var vao = gl.createVertexArray();
    gl.bindVertexArray(vao);
    gl.bindBuffer(gl.ARRAY_BUFFER, bufs[0]); gl.enableVertexAttribArray(0); gl.vertexAttribPointer(0, 3, gl.FLOAT, false, 0, 0);
    gl.bindBuffer(gl.ARRAY_BUFFER, bufs[1]); gl.enableVertexAttribArray(2); gl.vertexAttribPointer(2, 3, gl.FLOAT, false, 0, 0);
    gl.bindBuffer(gl.ARRAY_BUFFER, bufs[2]); gl.enableVertexAttribArray(1); gl.vertexAttribPointer(1, 2, gl.FLOAT, false, 0, 0);
    gl.bindBuffer(gl.ARRAY_BUFFER, bufs[3]); gl.enableVertexAttribArray(3); gl.vertexAttribPointer(3, 3, gl.FLOAT, false, 0, 0);
    gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, bufs[4]);
    gl.bindVertexArray(null);
    var tex = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, tex);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 1, 1, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array([128,128,128,255]));
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    var rmRef = { vao: vao, bufs: bufs, idxCount: nidx, tex: tex, ready: false, vertCount: nv };
    state.roomModelMesh = rmRef;
    if (mdl.tex) {
      resolveMediaSrc(mdl.tex).then(function (rs) {
        if (!rs || !rs.url || state.roomModelMesh !== rmRef) return;
        var im = new Image();
        im.onload = function () {
          try {
            gl.bindTexture(gl.TEXTURE_2D, rmRef.tex);
            gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, false);
            gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, im);
            gl.generateMipmap(gl.TEXTURE_2D);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR_MIPMAP_LINEAR);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
            gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
            rmRef.ready = true;
            // 房间模型清晰完整，默认把 3DGS 叠加改为 35% 供查看真实空间细节（可调回 100%）
            if (false && typeof state.splatOpacity === 'number' && state.splatOpacity > 0.35) {
              state.splatOpacity = 0.35;
              try { syncTimeUI(); } catch (eOp) {}
            }
            state.dirty = true;
          } catch (e) { logErr(e); }
          if (rs.blob) { try { URL.revokeObjectURL(rs.url); } catch (e2) {} }
        };
        im.onerror = function () {};
        im.src = rs.url;
      }).catch(function () {});
    }
    state.dirty = true;
  }
  function disposePhotoRoom() {
    disposeRoomModel();
    var pr = state.photoRoom;
    if (!pr) return;
    try {
      if (gl) {
        for (var i = 0; i < pr.planes.length; i++) {
          var p = pr.planes[i];
          if (p.tex) gl.deleteTexture(p.tex);
          if (p.buf) gl.deleteBuffer(p.buf);
          if (p.vao) gl.deleteVertexArray(p.vao);
        }
      }
    } catch (e) {}
    state.photoRoom = null;
  }
  /* 多角度照片重建的完整房间：6 个带实拍贴图的平面，按 3DGS 同一 raw->world 映射对齐 */
  function buildPhotoRoom(sc, cleaned) {
    disposePhotoRoom();
    if (!gl || !sc || !sc.photoRoom || !sc.photoRoom.planes) return;
    var sm = cleaned && cleaned.stats && cleaned.stats.mapping;
    if (!sm || !sm.f) return;
    var rawPlanes = sc.photoRoom.planes;
    var planes = [];
    function toWorld(c) { return [(c[0] - sm.cx) * sm.f, sm.bsy * 0.5 + (c[1] - sm.cy) * sm.f, (c[2] - sm.cz) * sm.f]; }
    for (var i = 0; i < rawPlanes.length; i++) {
      var rp = rawPlanes[i] || {};
      var cs = rp.quad_corners_3dgs || rp.quad_corners || rp.corners;
      if (!Array.isArray(cs) || cs.length < 4) continue;
      var c0 = toWorld(cs[0]), c1 = toWorld(cs[1]), c2 = toWorld(cs[2]), c3 = toWorld(cs[3]);
      var e1 = [c1[0] - c0[0], c1[1] - c0[1], c1[2] - c0[2]];
      var e2 = [c3[0] - c0[0], c3[1] - c0[1], c3[2] - c0[2]];
      var nx = e1[1] * e2[2] - e1[2] * e2[1], ny = e1[2] * e2[0] - e1[0] * e2[2], nz = e1[0] * e2[1] - e1[1] * e2[0];
      var nl = Math.hypot(nx, ny, nz) || 1; nx /= nl; ny /= nl; nz /= nl;
      var corners = [c0, c1, c2, c3];
      var uvs = [[0, 0], [1, 0], [1, 1], [0, 1]];
      var order = [0, 1, 2, 0, 2, 3];
      var verts = new Float32Array(6 * 8);
      for (var k = 0; k < 6; k++) {
        var oi = order[k], cc = corners[oi], uv = uvs[oi];
        verts[k * 8] = cc[0]; verts[k * 8 + 1] = cc[1]; verts[k * 8 + 2] = cc[2];
        verts[k * 8 + 3] = uv[0]; verts[k * 8 + 4] = uv[1];
        verts[k * 8 + 5] = nx; verts[k * 8 + 6] = ny; verts[k * 8 + 7] = nz;
      }
      var buf = gl.createBuffer();
      gl.bindBuffer(gl.ARRAY_BUFFER, buf);
      gl.bufferData(gl.ARRAY_BUFFER, verts, gl.STATIC_DRAW);
      var vao = gl.createVertexArray();
      gl.bindVertexArray(vao);
      gl.bindBuffer(gl.ARRAY_BUFFER, buf);
      gl.enableVertexAttribArray(0); gl.vertexAttribPointer(0, 3, gl.FLOAT, false, 32, 0);
      gl.enableVertexAttribArray(1); gl.vertexAttribPointer(1, 2, gl.FLOAT, false, 32, 12);
      gl.enableVertexAttribArray(2); gl.vertexAttribPointer(2, 3, gl.FLOAT, false, 32, 20);
      gl.bindVertexArray(null);
      var tex = gl.createTexture();
      gl.bindTexture(gl.TEXTURE_2D, tex);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 1, 1, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array([40, 44, 52, 255]));
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
      var obj = { id: String(rp.id || ('room_' + i)), label: String(rp.label || rp.id || ''), buf: buf, vao: vao, tex: tex, ready: false, src: rp.tex || '' };
      planes.push(obj);
      (function (pp, src) {
        if (!src) return;
        resolveMediaSrc(src).then(function (rs) {
          if (!rs || !rs.url || state.photoRoom !== prRef) return;
          var im = new Image();
          im.onload = function () {
            try {
              gl.bindTexture(gl.TEXTURE_2D, pp.tex);
              gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, false);
              gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, im);
              gl.generateMipmap(gl.TEXTURE_2D);
              gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR_MIPMAP_LINEAR);
              gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
              gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
              gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
              pp.ready = true;
              if (state.photoRoom) state.photoRoom.readyCount = (state.photoRoom.readyCount || 0) + 1;
              state.dirty = true;
            } catch (e) { logErr(e); }
            if (rs.blob) { try { URL.revokeObjectURL(rs.url); } catch (e2) {} }
          };
          im.onerror = function () {};
          im.src = rs.url;
        }).catch(function () {});
      })(obj, obj.src);
    }
    var prRef = { planes: planes, readyCount: 0 };
    state.photoRoom = prRef;
    // 照片重建房间 + 3DGS 叠加时默认 60% 透明，既能看到实拍纹理又保留 3DGS 空间细节（可在控制台调回 100%）
    if (false && typeof state.splatOpacity === 'number' && state.splatOpacity > 0.6) {
      state.splatOpacity = 0.6;
      try { syncTimeUI(); } catch (eOp) {}
    }
    state.dirty = true;
  }
  function disposeSplats() {
    try {
      if (gl) {
        if (res.splatBuf) gl.deleteBuffer(res.splatBuf);
        if (res.splatVao) gl.deleteVertexArray(res.splatVao);
      }
    } catch (e) {}
    res.splatBuf = null; res.splatVao = null;
    res.splatCount = 0; res.splatInst = null; res.splatSorted = null; res.splatOrder = null; res.splatDepth = null; res.splatSortAt = 0;
    state.splatData = null;
    state.splat = { count: 0, loaded: false, loading: false, name: '', error: '', cap: 0, cleanInfo: null };
  }
  function loadSplats(sc) {
    disposeSplats();
    var entry = (sc.splats && sc.splats.length) ? (sc.splats[0] || {}) : null;
    var modelId = entry ? splatEntryModelId({ splats: [entry] }) : '';
    if (!entry || !modelId) return;
    var seq = ++splatSeq;
    state.splat.loading = true;
    state.splat.name = String(entry.name || modelId);
    state.splat.entryOpacity = clamp(num(entry.opacity, 0.85), 0, 1);
    setStatus('正在加载 3DGS 高斯模型…', false, true);
    var clean = (entry.clean && typeof entry.clean === 'object') ? entry.clean : {};
    {
      var scNow0 = state.scene;
      var isReal0 = !!(scNow0 && (scNow0.indoor || (scNow0.source && scNow0.source.mode === 'realroom')));
      if (isReal0) {
        clean = Object.assign({}, clean);
        // 真实房间 3DGS（扫描或照片训练）统一按标准 3DGS 语义保留全部高斯：
        // 只剔除远离房间的离群背景（robustBounds 的宽边界），不做透明度/尺寸换算或缩放系数修正
        if (clean.enabled === undefined) clean.enabled = false;
        if (clean.min_opacity === undefined) clean.min_opacity = clean.enabled ? 0.05 : 0.0;
        if (clean.max_splat_size === undefined) clean.max_splat_size = 0.3;
        if (clean.max_points === undefined) clean.max_points = 450000;
      }
    }
    state.splat.cleanOpts = clean;
    var p;
    if (/^data:/i.test(modelId) || /^file:/i.test(modelId)) {
      p = Promise.resolve({ ok: true, _url: modelId });
    } else {
      p = apiGet('/scene/model_file?id=' + encodeURIComponent(modelId), 90000);
    }
    p.then(function (d) {
      if (seq !== splatSeq) return null;
      if (!d || d.ok === false) throw new Error((d && (d.error || d.message)) || '模型接口返回失败');
      state.splat.apiName = (d && d.name) ? String(d.name) : '';
      setStatus('正在解码 3DGS 模型…', false, true);
      var bytes;
      if (d._url) {
        return fetch(d._url).then(function (r) { return r.arrayBuffer(); }).then(function (buf) { return new Uint8Array(buf); });
      }
      var b64 = d.base64 || d.data || d.ply || '';
      if (!b64) throw new Error('返回缺少 PLY 数据');
      if (typeof b64 !== 'string') throw new Error('模型数据格式异常');
      if (b64.length > 110 * 1024 * 1024) throw new Error('模型文件过大（>80MB），已跳过 3DGS 层');
      var bin = atob(b64.replace(/\s+/g, ''));
      var u8 = new Uint8Array(bin.length);
      for (var i = 0; i < bin.length; i++) u8[i] = bin.charCodeAt(i);
      return u8;
    }).then(function (bytes) {
      if (!bytes || seq !== splatSeq) return;
      if (bytes.length > 130 * 1024 * 1024) throw new Error('PLY 文件过大（>120MB），已跳过 3DGS 层');
      setStatus('正在解析并清理 3DGS（去絮状）…', false, true);
      setTimeout(function () {
        if (seq !== splatSeq) return;
        try {
          var parsed = parsePLY(bytes);
          // 标准 3DGS PLY 四元数顺序为 (w,x,y,z)（gsplat/Inria/opensplat 均如此），本渲染器需 (x,y,z,w)
          if (parsed.rots) {
            var rr0 = parsed.rots;
            for (var qi = 0; qi < rr0.length; qi += 4) {
              var qw0 = rr0[qi], qx0 = rr0[qi + 1], qy0 = rr0[qi + 2], qz0 = rr0[qi + 3];
              rr0[qi] = qx0; rr0[qi + 1] = qy0; rr0[qi + 2] = qz0; rr0[qi + 3] = qw0;
            }
          }
          var cap = Math.min(clamp(num(clean.max_points, 350000), 1000, 500000), Math.max(CAP_HIGH, clamp(num(clean.max_points, 350000), 1000, 500000)));
          var cleaned = cleanSplats(parsed, clean, cap);
          if (seq !== splatSeq) return;
          state.splatData = cleaned;
          state.splat.cleanInfo = cleaned.stats;
          try { if (state.scene && state.scene.roomModel) buildRoomModel(state.scene, cleaned); else buildPhotoRoom(state.scene, cleaned); } catch (ePR) { logErr(ePR); }
          state.splat.name = String(entry.name || state.splat.apiName || state.splat.name || modelId);
          state.splat.loading = false;
          state.splat.loaded = true;
          state.splat.error = '';
          applySplatQuality();
          setStatus('');
          toast('3DGS 加载完成：' + cleaned.count.toLocaleString() + ' 个高斯（已去絮状）', 2000);
          updateTitleUI();
          refreshHudNow();
          emit('splats', { count: cleaned.count, stats: cleaned.stats });
        } catch (e) {
          if (seq !== splatSeq) return;
          state.splat.loading = false; state.splat.loaded = false; state.splat.error = errMsg(e);
          logErr(e);
          setStatus('');
          toast('3DGS 模型加载失败：' + errMsg(e) + '（已显示程序化场景）', 3200);
        }
      }, 30);
    }).catch(function (e) {
      if (seq !== splatSeq) return;
      state.splat.loading = false; state.splat.loaded = false; state.splat.error = errMsg(e);
      setStatus('');
      toast('3DGS 模型加载失败：' + errMsg(e) + '（已显示程序化场景）', 3200);
      refreshHudNow();
    });
  }
  function applySplatQuality() {
    var sd = state.splatData;
    if (!sd || !sd.count || !gl) { return; }
    var target = state.quality === 'smooth' ? CAP_SMOOTH : CAP_HIGH;
    var n = sd.count;
    var chosen = n;
    var step = 1;
    if (n > target) { chosen = target; step = n / target; }
    var count = chosen;
    // 重建实例数据
    var inst = new Float32Array(count * 14);
    for (var i = 0; i < count; i++) {
      var si = (n > target) ? Math.min(n - 1, Math.floor(i * step)) : i;
      var o = i * 14, p = si * 3, c = si * 4;
      inst[o] = sd.positions[p]; inst[o + 1] = sd.positions[p + 1]; inst[o + 2] = sd.positions[p + 2];
      inst[o + 3] = sd.colors[c]; inst[o + 4] = sd.colors[c + 1]; inst[o + 5] = sd.colors[c + 2]; inst[o + 6] = sd.colors[c + 3];
      inst[o + 7] = sd.scales[p]; inst[o + 8] = sd.scales[p + 1]; inst[o + 9] = sd.scales[p + 2];
      inst[o + 10] = sd.rots[c]; inst[o + 11] = sd.rots[c + 1]; inst[o + 12] = sd.rots[c + 2]; inst[o + 13] = sd.rots[c + 3];
    }
    disposeSplatGL();
    res.splatInst = inst; res.splatCount = count;
    res.splatSorted = new Float32Array(count * 14);
    res.splatOrder = new Uint32Array(count);
    res.splatDepth = new Float32Array(count);
    res.sortIdx = new Uint32Array(count);
    res.splatBuf = gl.createBuffer();
    gl.bindBuffer(gl.ARRAY_BUFFER, res.splatBuf);
    gl.bufferData(gl.ARRAY_BUFFER, inst, gl.DYNAMIC_DRAW);
    res.splatVao = gl.createVertexArray();
    gl.bindVertexArray(res.splatVao);
    gl.bindBuffer(gl.ARRAY_BUFFER, res.splatBuf);
    var stride = 56;
    gl.enableVertexAttribArray(0); gl.vertexAttribPointer(0, 3, gl.FLOAT, false, stride, 0); gl.vertexAttribDivisor(0, 1);
    gl.enableVertexAttribArray(1); gl.vertexAttribPointer(1, 4, gl.FLOAT, false, stride, 12); gl.vertexAttribDivisor(1, 1);
    gl.enableVertexAttribArray(2); gl.vertexAttribPointer(2, 3, gl.FLOAT, false, stride, 28); gl.vertexAttribDivisor(2, 1);
    gl.enableVertexAttribArray(3); gl.vertexAttribPointer(3, 4, gl.FLOAT, false, stride, 40); gl.vertexAttribDivisor(3, 1);
    gl.bindVertexArray(null);
    state.splat.count = count;
    res.splatSortAt = 0;
    sortSplats();
  }
  function disposeSplatGL() {
    try {
      if (res.splatBuf) gl.deleteBuffer(res.splatBuf);
      if (res.splatVao) gl.deleteVertexArray(res.splatVao);
    } catch (e) {}
    res.splatBuf = null; res.splatVao = null; res.splatCount = 0;
  }
  function sortSplatsSoon(force) { res.splatSortAt = 0; res.splatForceSort = true; }
  function sortSplats() {
    if (!gl || !res.splatCount || !res.splatInst || !res.splatBuf) return;
    var vi = getViewInfo(), view = vi.view;
    var inst = res.splatInst, n = res.splatCount, order = res.splatOrder, depth = res.splatDepth;
    var m2 = view[2], m6 = view[6], m10 = view[10], m14 = view[14];
    var minD = 1e9, maxD = -1e9;
    for (var i = 0; i < n; i++) {
      var o = i * 14;
      var d = -(m2 * inst[o] + m6 * inst[o + 1] + m10 * inst[o + 2] + m14);
      depth[i] = d;
      if (d < minD) minD = d; if (d > maxD) maxD = d;
    }
    if (!(maxD > minD)) return;
    var B = 4096, counts = res.sortCounts || (res.sortCounts = new Uint32Array(B + 1));
    counts.fill(0);
    var inv = B / (maxD - minD + 1e-6);
    for (i = 0; i < n; i++) {
      var b = Math.floor((maxD - depth[i]) * inv);
      if (b < 0) b = 0; else if (b >= B) b = B - 1;
      order[i] = b; counts[b + 1]++;
    }
    for (var k = 1; k <= B; k++) counts[k] += counts[k - 1];
    var cur = res.sortCur || (res.sortCur = new Uint32Array(B));
    cur.set(counts.subarray(0, B));
    var sortedIdx = res.sortIdx || (res.sortIdx = new Uint32Array(n));
    for (i = 0; i < n; i++) { var bb = order[i]; sortedIdx[cur[bb]++] = i; }
    var out = res.splatSorted;
    for (i = 0; i < n; i++) {
      var si = sortedIdx[i] * 14, di = i * 14;
      out[di] = inst[si]; out[di + 1] = inst[si + 1]; out[di + 2] = inst[si + 2]; out[di + 3] = inst[si + 3];
      out[di + 4] = inst[si + 4]; out[di + 5] = inst[si + 5]; out[di + 6] = inst[si + 6]; out[di + 7] = inst[si + 7];
      out[di + 8] = inst[si + 8]; out[di + 9] = inst[si + 9]; out[di + 10] = inst[si + 10]; out[di + 11] = inst[si + 11];
      out[di + 12] = inst[si + 12]; out[di + 13] = inst[si + 13];
    }
    gl.bindBuffer(gl.ARRAY_BUFFER, res.splatBuf);
    gl.bufferSubData(gl.ARRAY_BUFFER, 0, out);
    res.splatSortAt = nowMs();
    res.splatForceSort = false;
    res.lastSortView = view.slice(0, 12);
    try {
      var viS = getViewInfo();
      res.lastSortSig = viS.eye[0].toFixed(2) + ',' + viS.eye[1].toFixed(2) + ',' + viS.eye[2].toFixed(2);
      res.lastSortRot = viS.fwd[0].toFixed(2) + ',' + viS.fwd[1].toFixed(2) + ',' + viS.fwd[2].toFixed(2);
    } catch (eSig) {}
  }

  /* ---------------- 循环 / 尺寸 ---------------- */
  function resizeCanvas(force) {
    if (!canvas) return;
    var w = Math.max(1, window.innerWidth || (document.documentElement && document.documentElement.clientWidth) || 1280);
    var h = Math.max(1, window.innerHeight || (document.documentElement && document.documentElement.clientHeight) || 720);
    var ndpr = Math.min(window.devicePixelRatio || 1, 1.75);
    var pw = Math.round(w * ndpr), ph = Math.round(h * ndpr);
    if (force || canvas.width !== pw || canvas.height !== ph || cssW !== w || cssH !== h) {
      cssW = w; cssH = h; dpr = ndpr;
      canvas.width = pw; canvas.height = ph;
      if (overlay) { overlay.width = pw; overlay.height = ph; }
      viewInfo = null;
    }
  }
  function startLoop() {
    if (running) return;
    running = true; lastFrame = nowMs();
    try { rafId = requestAnimationFrame(loopFrame); } catch (e) { logErr(e); }
  }
  function stopLoop() {
    running = false;
    if (rafId) { try { cancelAnimationFrame(rafId); } catch (e) {} }
    rafId = 0;
  }
  function loopFrame(ts) {
    if (!running) return;
    ridSchedule();
    var now = (typeof ts === 'number' && ts > 0) ? ts : nowMs();
    var dt = (now - lastFrame) / 1000;
    if (!(dt > 0)) dt = 0.016;
    if (dt > 0.1) dt = 0.1;
    lastFrame = now;
    var t0 = nowMs();
    try { tick(dt, now); } catch (e) { logErr(e); }
    TELEMETRY.lastFrameMs = Math.round((nowMs() - t0) * 100) / 100;
    var inst = 1 / Math.max(0.0001, dt);
    state.fps = state.fps ? (state.fps * 0.9 + inst * 0.1) : inst;
    TELEMETRY.fps = state.fps;
    state.frameCount = (state.frameCount || 0) + 1;
    if (!state._hudAt || now - state._hudAt > 320) { state._hudAt = now; updateStatsUI(); }
  }
  function ridSchedule() {
    try { rafId = requestAnimationFrame(loopFrame); } catch (e) { rafId = 0; }
  }
  function tick(dt, now) {
    if (state.playing) {
      state.worldT += dt * state.speed;
      if (state.worldT > state.duration) state.worldT = state.worldT % state.duration;
      if (state.layers.actors && state.actors.length) {
        try { buildActorsGeometry(state.worldT); } catch (e) { logErr(e); }
      }
    } else if (res.dynDirty && state.layers.actors && state.actors.length) {
      try { buildActorsGeometry(state.worldT); } catch (e2) { logErr(e2); }
    }
    updateMediaTextures();
    updateCamera(dt);
    resizeCanvas(false);
    renderGL(now);
    drawOverlay(dt, now);
  }

  /* ---------------- WebGL 渲染 ---------------- */
  function setSkyUniforms(env, vi) {
    var u = progSky.u;
    gl.uniform3fv(u.uRight, vi.right); gl.uniform3fv(u.uUp, vi.up); gl.uniform3fv(u.uFwd, vi.fwd);
    gl.uniform3fv(u.uSkyTop, env.skyTop); gl.uniform3fv(u.uSkyBot, env.skyBot);
    gl.uniform3fv(u.uSunDir, env.sunDir); gl.uniform3fv(u.uSunColor, env.sunRawColor);
    gl.uniform3fv(u.uMoonDir, env.moonDir); gl.uniform3fv(u.uFogColor, env.fogColor);
    gl.uniform1f(u.uTanHalf, vi.tanHalf); gl.uniform1f(u.uAspect, vi.aspect);
    gl.uniform1f(u.uTime, state.worldT); gl.uniform1f(u.uNight, env.night);
    gl.uniform1f(u.uCloud, env.cloud); gl.uniform1f(u.uWind, env.wind);
    gl.uniform1f(u.uSunI, env.sunI);
  }
  function setLitUniforms(env, vi) {
    var u = progLit.u;
    gl.uniformMatrix4fv(u.uVP, false, vi.vp);
    gl.uniform3fv(u.uCamPos, vi.eye);
    gl.uniform1f(u.uTime, state.worldT);
    var L = env.night > 0.55 ? env.moonDir : env.sunDir;
    gl.uniform3fv(u.uSunDir, L);
    gl.uniform3fv(u.uSunColor, env.sunColor);
    gl.uniform3fv(u.uSkyAmb, env.skyAmb);
    gl.uniform3fv(u.uGroundAmb, env.groundAmb);
    gl.uniform3fv(u.uFogColor, env.fogColor);
    gl.uniform1f(u.uFogDensity, env.fogDensity);
    gl.uniform1f(u.uExposure, env.exposure);
    gl.uniform1f(u.uNight, env.night);
    gl.uniform1f(u.uWet, env.wet);
    gl.uniform1f(u.uWindowGlow, env.windowGlow);
    gl.uniform1f(u.uLamp, env.lamp);
    if (res.texArr) { gl.activeTexture(gl.TEXTURE0); gl.bindTexture(gl.TEXTURE_2D_ARRAY, res.texArr); gl.uniform1i(u.uTex, 0); }
    if (state.plPos && state.plCol) {
      gl.uniform4fv(u.uPL, state.plPos);
      gl.uniform3fv(u.uPLC, state.plCol);
      gl.uniform1i(u.uPLCount, state.plCount || 0);
    } else {
      gl.uniform1i(u.uPLCount, 0);
    }
  }
  function renderGL(now) {
    if (!gl || !glReady || !canvas) return;
    var W = canvas.width, H = canvas.height;
    if (W <= 0 || H <= 0) return;
    gl.viewport(0, 0, W, H);
    var env = envAt(state.hour, state.weather);
    state.envNow = env;
    var vi = getViewInfo();
    var dc = 0;
    gl.clearColor(env.fogColor[0], env.fogColor[1], env.fogColor[2], 1);
    gl.depthMask(true);
    gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT);
    gl.disable(gl.CULL_FACE);
    gl.disable(gl.BLEND);

    // 1) 天空
    gl.disable(gl.DEPTH_TEST);
    gl.depthMask(false);
    gl.useProgram(progSky.p);
    setSkyUniforms(env, vi);
    gl.bindVertexArray(res.skyVao);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    dc++;
    gl.depthMask(true);

    // 2) 不透明结构 / 动态角色
    gl.enable(gl.DEPTH_TEST);
    gl.depthFunc(gl.LEQUAL);
    gl.useProgram(progLit.p);
    setLitUniforms(env, vi);
    if (state.layers.structures && res.sOpaque && res.sOpaque.count > 0) {
      gl.bindVertexArray(res.sOpaque.vao);
      gl.drawArrays(gl.TRIANGLES, 0, res.sOpaque.count);
      dc++;
    }
    if (state.layers.actors && res.dActors && res.dActors.count > 0) {
      gl.bindVertexArray(res.dActors.vao);
      gl.drawArrays(gl.TRIANGLES, 0, res.dActors.count);
      dc++;
    }

    // 2.5) 语义化 3D 房间模型（几何 + 照片材质图集）优先；否则回退到照片平面房间
    if (state.layers.room && state.roomModelMesh && state.roomModelMesh.ready) {
      gl.useProgram(progMesh.p);
      var mu2 = progMesh.u;
      gl.uniformMatrix4fv(mu2.uVP, false, vi.vp);
      gl.uniform3fv(mu2.uCamPos, vi.eye);
      var mL = env.night > 0.55 ? env.moonDir : env.sunDir;
      gl.uniform3fv(mu2.uSunDir, mL);
      gl.uniform3fv(mu2.uSunColor, env.sunColor);
      gl.uniform3fv(mu2.uSkyAmb, env.skyAmb);
      gl.uniform3fv(mu2.uGroundAmb, env.groundAmb);
      gl.uniform1f(mu2.uExposure, env.exposure);
      gl.uniform1i(mu2.uTex, 0);
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, state.roomModelMesh.tex);
      gl.bindVertexArray(state.roomModelMesh.vao);
      gl.drawElements(gl.TRIANGLES, state.roomModelMesh.idxCount, gl.UNSIGNED_INT, 0);
      dc++;
    } else if (state.layers.room && state.photoRoom && state.photoRoom.planes.length) {
      gl.useProgram(progRoom.p);
      var ru = progRoom.u;
      gl.uniformMatrix4fv(ru.uVP, false, vi.vp);
      gl.uniform3fv(ru.uCamPos, vi.eye);
      var rL = env.night > 0.55 ? env.moonDir : env.sunDir;
      gl.uniform3fv(ru.uSunDir, rL);
      gl.uniform3fv(ru.uSunColor, env.sunColor);
      gl.uniform3fv(ru.uSkyAmb, env.skyAmb);
      gl.uniform3fv(ru.uGroundAmb, env.groundAmb);
      gl.uniform1f(ru.uExposure, env.exposure);
      gl.uniform1i(ru.uTex, 0);
      for (var ri = 0; ri < state.photoRoom.planes.length; ri++) {
        var rp2 = state.photoRoom.planes[ri];
        if (!rp2.ready || !rp2.vao) continue;
        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D, rp2.tex);
        gl.bindVertexArray(rp2.vao);
        gl.drawArrays(gl.TRIANGLES, 0, 6);
        dc++;
      }
    }

    // 3) 媒体面板
    if (state.layers.media && state.media.length) {
      gl.useProgram(progMedia.p);
      var mu = progMedia.u;
      gl.uniformMatrix4fv(mu.uVP, false, vi.vp);
      gl.uniform3fv(mu.uCamPos, vi.eye);
      gl.uniform3fv(mu.uFogColor, env.fogColor);
      gl.uniform1f(mu.uFogDensity, env.fogDensity);
      gl.uniform1f(mu.uGlow, 0.55 + env.night * 0.75);
      gl.uniform1i(mu.uTex, 0);
      for (var mi = 0; mi < state.media.length; mi++) {
        var mm = state.media[mi];
        if (!mm.glVao || !mm.tex) continue;
        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D, mm.tex);
        gl.bindVertexArray(mm.glVao);
        gl.drawArrays(gl.TRIANGLES, 0, 6);
        dc++;
      }
    }

    // 4) 3DGS（透明，深度测试开启，后绘制；按深度桶排序）
    if (state.layers.splats && res.splatCount > 0 && res.splatVao) {
      var sig = vi.eye[0].toFixed(2) + ',' + vi.eye[1].toFixed(2) + ',' + vi.eye[2].toFixed(2);
      var rotSig = vi.fwd[0].toFixed(2) + ',' + vi.fwd[1].toFixed(2) + ',' + vi.fwd[2].toFixed(2);
      var needSort = res.splatForceSort || !res.lastSortView || sig !== res.lastSortSig || rotSig !== res.lastSortRot;
      // 相机静止时立即重排（避免换视角后短暂沿用旧顺序）；拖拽过程中限制在 ~120ms 一次以保证流畅
      if (needSort && (res.splatForceSort || !dragState.active || (nowMs() - (res.splatSortAt || 0)) > 120)) {
        res.lastSortSig = sig; res.lastSortRot = rotSig;
        try { sortSplats(); } catch (eS) { logErr(eS); }
      }
      gl.useProgram(progSplat.p);
      var su = progSplat.u;
      gl.uniformMatrix4fv(su.uView, false, vi.view);
      gl.uniformMatrix4fv(su.uProj, false, vi.proj);
      gl.uniform2f(su.uViewport, W, H);
      var entryOp = (state.splat.entryOpacity !== undefined) ? state.splat.entryOpacity : 0.9;
      gl.uniform1f(su.uGlobalOpacity, state.splatOpacity * entryOp);
      gl.uniform3fv(su.uFogColor, env.fogColor);
      gl.uniform3fv(su.uTint, env.splatTint || [1, 1, 1]);
      gl.uniform1f(su.uFogDensity, env.fogDensity);
      gl.uniform1f(su.uExposure, env.exposure);
      gl.enable(gl.BLEND);
      gl.blendFunc(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA);
      gl.depthMask(false);
      gl.bindVertexArray(res.splatVao);
      gl.bindBuffer(gl.ARRAY_BUFFER, res.splatBuf);
      gl.drawArraysInstanced(gl.TRIANGLE_STRIP, 0, 4, res.splatCount);
      dc++;
      gl.depthMask(true);
      gl.disable(gl.BLEND);
    }

    // 5) 透明结构（水面）
    if (state.layers.structures && res.sTrans && res.sTrans.count > 0) {
      gl.useProgram(progLit.p);
      setLitUniforms(env, vi);
      gl.enable(gl.BLEND);
      gl.blendFunc(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA);
      gl.depthMask(false);
      gl.bindVertexArray(res.sTrans.vao);
      gl.drawArrays(gl.TRIANGLES, 0, res.sTrans.count);
      dc++;
      gl.depthMask(true);
      gl.disable(gl.BLEND);
    }
    gl.bindVertexArray(null);
    TELEMETRY.drawCalls = dc;
  }

  /* ---------------- 2D 叠加层：锚点 / 事件 / 标签 / 雨雪 ---------------- */
  var ANCHOR_COLORS = {
    evidence: [1.0, 0.76, 0.25], footprint: [0.3, 0.86, 1.0], blood: [1.0, 0.26, 0.3], trace: [1.0, 0.62, 0.22],
    camera: [0.45, 0.66, 1.0], other: [1.0, 0.76, 0.25], marker: [0.35, 0.92, 1.0]
  };
  var EVENT_COLORS = {
    strike: [1.0, 0.35, 0.3], collision: [1.0, 0.66, 0.22], blood: [0.9, 0.12, 0.16], drop: [0.3, 0.82, 1.0],
    trace: [1.0, 0.82, 0.32], movement: [0.42, 0.72, 1.0]
  };
  var rainSeed = null, snowSeed = null;
  function ensureParticles() {
    if (!rainSeed) {
      rainSeed = new Float32Array(420 * 4);
      for (var i = 0; i < 420; i++) { rainSeed[i * 4] = hash1(i * 7 + 1); rainSeed[i * 4 + 1] = hash1(i * 11 + 3); rainSeed[i * 4 + 2] = 1.6 + hash1(i * 13 + 5) * 1.4; rainSeed[i * 4 + 3] = 10 + hash1(i * 17 + 7) * 20; }
    }
    if (!snowSeed) {
      snowSeed = new Float32Array(320 * 4);
      for (var j = 0; j < 320; j++) { snowSeed[j * 4] = hash1(j * 19 + 2); snowSeed[j * 4 + 1] = hash1(j * 23 + 4); snowSeed[j * 4 + 2] = 0.05 + hash1(j * 29 + 6) * 0.09; snowSeed[j * 4 + 3] = 1.0 + hash1(j * 31 + 8) * 2.0; }
    }
  }
  function drawPill(ctx, x, y, text, col, sub) {
    if (!text) return;
    ctx.font = '600 12px "Microsoft YaHei","PingFang SC",sans-serif';
    var tw = ctx.measureText(text).width;
    var subW = 0;
    if (sub) { ctx.font = '10px "Microsoft YaHei",sans-serif'; subW = ctx.measureText(sub).width + 8; ctx.font = '600 12px "Microsoft YaHei","PingFang SC",sans-serif'; }
    var w = tw + subW + 18, h = 22;
    var px = x - w / 2, py = y - h / 2;
    ctx.fillStyle = 'rgba(4,12,26,.78)';
    rrPath(ctx, px, py, w, h, 7); ctx.fill();
    ctx.strokeStyle = rgba(col, 0.7); ctx.lineWidth = 1; ctx.stroke();
    ctx.fillStyle = 'rgba(255,255,255,.95)';
    ctx.textBaseline = 'middle'; ctx.textAlign = 'left';
    ctx.fillText(text, px + 8 + subW, y + 0.5);
    if (sub) {
      ctx.font = '10px "Microsoft YaHei",sans-serif';
      ctx.fillStyle = rgba(col, 0.95);
      ctx.fillText(sub, px + 7, y + 1);
    }
  }
  function rrPath(ctx, x, y, w, h, r) {
    ctx.beginPath();
    ctx.moveTo(x + r, y); ctx.lineTo(x + w - r, y); ctx.quadraticCurveTo(x + w, y, x + w, y + r);
    ctx.lineTo(x + w, y + h - r); ctx.quadraticCurveTo(x + w, y + h, x + w - r, y + h);
    ctx.lineTo(x + r, y + h); ctx.quadraticCurveTo(x, y + h, x, y + h - r);
    ctx.lineTo(x, y + r); ctx.quadraticCurveTo(x, y, x + r, y); ctx.closePath();
  }
  function drawPin(ctx, x, y, col, label, sub, pulse, selected) {
    var t = ((pulse % 1) + 1) % 1;
    var pr = 7 + t * 15;
    ctx.strokeStyle = rgba(col, (1 - t) * 0.75); ctx.lineWidth = 2;
    ctx.beginPath(); ctx.arc(x, y, pr, 0, TAU); ctx.stroke();
    if (selected) { ctx.strokeStyle = rgba(col, 0.95); ctx.lineWidth = 2; ctx.beginPath(); ctx.arc(x, y, 13, 0, TAU); ctx.stroke(); }
    // 立杆
    ctx.strokeStyle = rgba(col, 0.9); ctx.lineWidth = 2;
    ctx.beginPath(); ctx.moveTo(x, y); ctx.lineTo(x, y - 26); ctx.stroke();
    // 菱形头
    ctx.fillStyle = rgba(col, 0.95);
    ctx.beginPath(); ctx.moveTo(x, y - 38); ctx.lineTo(x + 8, y - 27); ctx.lineTo(x, y - 16); ctx.lineTo(x - 8, y - 27); ctx.closePath(); ctx.fill();
    ctx.strokeStyle = 'rgba(5,14,28,.9)'; ctx.lineWidth = 1.5; ctx.stroke();
    // 地面圆点
    ctx.fillStyle = rgba(col, 0.85); ctx.beginPath(); ctx.arc(x, y, 3, 0, TAU); ctx.fill();
    if (label) drawPill(ctx, x, y - 52, label, col, sub);
  }
  function drawOverlay(dt, now) {
    var ctx = overlayCtx;
    if (!ctx || !overlay) return;
    ctx.setTransform(1, 0, 0, 1, 0, 0);
    ctx.clearRect(0, 0, overlay.width, overlay.height);
    if (!state.open) return;
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    var vi = getViewInfo(), W = vi.W, H = vi.H;
    var tSec = now / 1000;
    var env = state.envNow || envAt(state.hour, state.weather);

    // 雨 / 雪
    if (state.layers.weather && state.weather === 'rain') {
      ensureParticles();
      var wind = clamp(state.wind, 0, 1.5);
      var count = state.layers.weather ? 300 : 0;
      ctx.strokeStyle = 'rgba(176,208,250,.38)'; ctx.lineWidth = 1.1;
      ctx.beginPath();
      for (var i = 0; i < count; i++) {
        var x0 = rainSeed[i * 4], y0 = rainSeed[i * 4 + 1], sp = rainSeed[i * 4 + 2], ln = rainSeed[i * 4 + 3];
        var yy = ((y0 + state.worldT * sp) % 1.08) - 0.04;
        var xx = ((x0 + state.worldT * sp * 0.035 * wind + yy * wind * 0.12) % 1.04) - 0.02;
        var sx = xx * W, sy = yy * H;
        var dxl = ln * (0.18 + wind * 0.5), dyl = ln;
        ctx.moveTo(sx, sy); ctx.lineTo(sx - dxl, sy + dyl);
      }
      ctx.stroke();
    } else if (state.layers.weather && state.weather === 'snow') {
      ensureParticles();
      var sw = state.layers.weather ? 240 : 0;
      ctx.fillStyle = 'rgba(240,248,255,.82)';
      for (var j = 0; j < sw; j++) {
        var sx0 = snowSeed[j * 4], sy0 = snowSeed[j * 4 + 1], sp2 = snowSeed[j * 4 + 2], rr = snowSeed[j * 4 + 3];
        var y2 = ((sy0 + state.worldT * sp2) % 1.06) - 0.03;
        var x2 = (((sx0 + state.worldT * 0.012 * state.wind + Math.sin(state.worldT * 0.9 + j * 1.7) * 0.02) % 1.06) + 1.06) % 1.06 - 0.03;
        ctx.beginPath(); ctx.arc(x2 * W, y2 * H, rr, 0, TAU); ctx.fill();
      }
    }

    // 船尾浪
    if (state.layers.actors && state.actors.length) {
      for (var ai = 0; ai < state.actors.length; ai++) {
        var ar = state.actors[ai];
        if ((ar.kind === 'boat' || ar.kind === 'ship') && ar._pose && ar._pose.moving) {
          var p = ar._pose;
          var L = (ar.kind === 'ship' ? 7.6 : 4.2) * ar.scale;
          var fx2 = Math.sin(p.yaw), fz2 = Math.cos(p.yaw);
          for (var wk = 0; wk < 3; wk++) {
            var back = L * (0.42 + wk * 0.16);
            var wp = worldToScreen(p.x - fx2 * back, 0.12, p.z - fz2 * back);
            if (!wp.visible) continue;
            var rad = (wk + 1) * 9 * Math.min(1.4, ar.scale);
            ctx.strokeStyle = 'rgba(220,240,255,' + (0.32 - wk * 0.09) + ')';
            ctx.lineWidth = 1.6;
            ctx.beginPath(); ctx.ellipse(wp.x, wp.y, rad * 1.5, rad * 0.45, 0, 0, TAU); ctx.stroke();
          }
        }
      }
    }

    // 动态角色标签
    if (state.layers.actors) {
      for (var al = 0; al < state.actors.length; al++) {
        var at = state.actors[al];
        if (!at.label || !at._pose) continue;
        if (at.kind === 'tree' || at.kind === 'plant') continue;
        var topH = (at.kind === 'human' ? 2.1 : at.kind === 'animal' ? 1.3 : at.kind === 'car' ? 1.8 : at.kind === 'truck' ? 3.2 : at.kind === 'plane' ? 1.2 : at.kind === 'bird' ? 0.6 : 2.8) * at.scale;
        var sp2p = worldToScreen(at._pose.x, at._pose.y + topH, at._pose.z);
        if (sp2p.visible) drawPill(ctx, sp2p.x, sp2p.y, at.label, [0.45, 0.9, 1.0], '');
      }
    }
    // 媒体标签（真实房间模式照片墙不叠加文件名标签，底部相册条可查看）
    var hideMediaLabels = !!(state.scene && (state.scene.indoor || (state.scene.source && state.scene.source.mode === 'realroom')));
    if (state.layers.media && !hideMediaLabels) {
      for (var mi = 0; mi < state.media.length; mi++) {
        var md = state.media[mi];
        if (!md.label) continue;
        var mp = worldToScreen(md.cx - md.up[0] * (md.halfH + 0.3), md.cy - md.up[1] * (md.halfH + 0.3), md.cz - md.up[2] * (md.halfH + 0.3));
        if (mp.visible) drawPill(ctx, mp.x, mp.y, md.label, [1.0, 0.78, 0.32], md.type === 'video' ? '▶' : '');
      }
    }
    // 结构标签
    if (state.layers.structures && state.structLabels && state.structLabels.length) {
      for (var sl = 0; sl < state.structLabels.length; sl++) {
        var stL = state.structLabels[sl];
        var stp = worldToScreen(stL.x, stL.y, stL.z);
        if (stp.visible) drawPill(ctx, stp.x, stp.y, stL.text, [0.72, 0.82, 0.95], '');
      }
    }
    // 锚点 + 外部标记
    if (state.layers.events) {
      var selId = state.picking && (state.picking.anchorId || state.picking.markerId) ? (state.picking.anchorId || state.picking.markerId) : '';
      var ra = state.anchors;
      for (var k = 0; k < ra.length; k++) {
        var a = ra[k];
        var w = normToWorld(a.x, a.y, a.z);
        var sc2 = worldToScreen(w[0], w[1], w[2]);
        if (!sc2.visible) continue;
        var ac = ANCHOR_COLORS[a.kind] || ANCHOR_COLORS.other;
        drawPin(ctx, sc2.x, sc2.y, ac, a.label, a.kind === 'other' ? '' : a.kind, tSec * 0.7 + k * 0.31, selId === a.id);
      }
      var rm = state.markers;
      for (var k2 = 0; k2 < rm.length; k2++) {
        var mk = rm[k2];
        var w2 = normToWorld(mk.x, mk.y, mk.z);
        var sc3 = worldToScreen(w2[0], w2[1], w2[2]);
        if (!sc3.visible) continue;
        var mc = mk.color || ANCHOR_COLORS[mk.kind] || ANCHOR_COLORS.marker;
        drawPin(ctx, sc3.x, sc3.y, mc, mk.label || ('标记 ' + (k2 + 1)), mk.kind && mk.kind !== 'marker' && mk.kind !== 'other' ? mk.kind : '', tSec * 0.8 + k2 * 0.37, selId === mk.id);
      }
    }
    // 事件（按世界时间触发）
    if (state.layers.events && state.events.length) {
      for (var ei = 0; ei < state.events.length; ei++) {
        var ev = state.events[ei];
        var dtEv = state.worldT - ev.t;
        if (dtEv < -0.1 || dtEv > 6.5) continue;
        var alpha = dtEv < 0.25 ? clamp((dtEv + 0.1) / 0.35, 0, 1) : clamp(1 - (dtEv - 0.25) / 6.0, 0, 1);
        if (alpha <= 0.01) continue;
        var ew = normToWorld(ev.x, ev.y, ev.z);
        var esp = worldToScreen(ew[0], ew[1], ew[2]);
        if (!esp.visible) continue;
        var ec = EVENT_COLORS[ev.type] || EVENT_COLORS.trace;
        var pulse = (state.worldT * 1.1) % 1;
        // 光晕
        var grd = ctx.createRadialGradient(esp.x, esp.y, 0, esp.x, esp.y, 26);
        grd.addColorStop(0, rgba(ec, 0.55 * alpha));
        grd.addColorStop(0.5, rgba(ec, 0.22 * alpha));
        grd.addColorStop(1, rgba(ec, 0));
        ctx.fillStyle = grd;
        ctx.beginPath(); ctx.arc(esp.x, esp.y, 26, 0, TAU); ctx.fill();
        // 扩散环
        ctx.strokeStyle = rgba(ec, (1 - pulse) * 0.85 * alpha); ctx.lineWidth = 2;
        ctx.beginPath(); ctx.arc(esp.x, esp.y, 5 + pulse * 24, 0, TAU); ctx.stroke();
        ctx.fillStyle = rgba(ec, 0.95 * alpha);
        ctx.beginPath(); ctx.arc(esp.x, esp.y, 4.5, 0, TAU); ctx.fill();
        var evName = ({ strike: '打击', collision: '碰撞', blood: '血迹', drop: '滴落', trace: '痕迹', movement: '移动' })[ev.type] || ev.type;
        var evLabel = ev.label || evName;
        ctx.globalAlpha = alpha;
        drawPill(ctx, esp.x, esp.y - 26, evLabel, ec, evName + ' ' + ev.t.toFixed(1) + 's');
        ctx.globalAlpha = 1;
      }
    }
    // 自由探索准星
    if (state.fly) {
      ctx.strokeStyle = 'rgba(180,230,255,.75)'; ctx.lineWidth = 1.2;
      ctx.beginPath(); ctx.arc(W / 2, H / 2, 8, 0, TAU); ctx.moveTo(W / 2 - 14, H / 2); ctx.lineTo(W / 2 + 14, H / 2); ctx.moveTo(W / 2, H / 2 - 14); ctx.lineTo(W / 2, H / 2 + 14); ctx.stroke();
    }
  }
  function updateStatsUI() {
    try {
      var el = $('xwStats');
      if (!el) return;
      var c = getCounts();
      var pickTxt = '';
      if (state.picking) {
        var p = state.picking;
        pickTxt = '<br>拾取：<b>' + escapeHtml((p.label || p.objectType || p.objectId || '对象')) + '</b> · 归一化(' + p.norm.x.toFixed(3) + ', ' + p.norm.y.toFixed(3) + ', ' + p.norm.z.toFixed(3) + ')';
      }
      var splatTxt = '';
      if (state.splat.loading) splatTxt = ' · 3DGS 加载中…';
      else if (state.splat.error) splatTxt = ' · <span class="err">3DGS 失败</span>';
      else if (state.splat.count) splatTxt = ' · 3DGS <b>' + state.splat.count.toLocaleString() + '</b>';
      el.innerHTML = '帧率 <b>' + Math.round(state.fps || 0) + '</b> fps · 绘制 <b>' + TELEMETRY.drawCalls + '</b> · 三角面 <b>' +
        Math.round(((state.staticOpaqueVerts || 0) + (state.staticTransVerts || 0) + (res.dynVerts || 0)) / 3).toLocaleString() + '</b>' +
        '<br>结构 <b>' + c.structures + '</b> · 角色 <b>' + c.actors + '</b> · 媒体 <b>' + c.media + '</b> · 标注 <b>' + (state.anchors.length + state.markers.length) + '</b> · 事件 <b>' + state.events.length + '</b>' + splatTxt +
        '<br>世界时间 <b>' + state.worldT.toFixed(1) + 's</b> · ' + hourLabel(state.hour) + ' · ' + escapeHtml(state.weather) + (state.layers.splats ? '' : ' · 3DGS 已隐藏') + pickTxt;
    } catch (e) {}
  }
  function escapeHtml(s) { return String(s).replace(/[&<>"']/g, function (c) { return ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[c]; }); }

  /* ---------------- 相机手势接口 & 交互 ---------------- */
  function zoomBy(f) {
    f = clamp(num(f, 1), 0.2, 5);
    if (state.fly) {
      var vi = getViewInfo();
      var d = (f - 1) * 3.0;
      cam.pX += vi.fwd[0] * d; cam.pY += vi.fwd[1] * d; cam.pZ += vi.fwd[2] * d;
    } else {
      cam.dist = clamp(cam.dist / f, 1.5, 130);
    }
    viewInfo = null;
  }
  /* 指针拖动：dx/dy 为像素 */
  function rotateBy(dx, dy) {
    dx = num(dx, 0); dy = num(dy, 0);
    cam.yaw -= dx * 0.0058;
    cam.pitch = clamp(cam.pitch + dy * 0.0048, state.fly ? -1.25 : -0.06, state.fly ? 1.35 : 1.42);
    viewInfo = null;
    if (state.cruise) state.cruise = false, syncCruiseBtn();
  }
  /* 外部手势角度：dxDeg/dyDeg 为角度（度） */
  function rotateByDeg(dxDeg, dyDeg) {
    dxDeg = num(dxDeg, 0); dyDeg = num(dyDeg, 0);
    cam.yaw -= dxDeg * PI / 180;
    cam.pitch = clamp(cam.pitch + dyDeg * PI / 180 * 0.8, state.fly ? -1.25 : -0.06, state.fly ? 1.35 : 1.42);
    viewInfo = null;
    if (state.cruise) state.cruise = false, syncCruiseBtn();
  }
  function panBy(dxPix, dyPix) {
    dxPix = num(dxPix, 0); dyPix = num(dyPix, 0);
    var vi = getViewInfo();
    var wpp = (state.fly ? 8 : cam.sDist) * Math.tan(cam.fov / 2) * 2 / Math.max(1, cssH);
    var mx = -dxPix * wpp, my = -dyPix * wpp;
    var rx = vi.right[0] * mx + vi.up[0] * my, ry = vi.right[1] * mx + vi.up[1] * my, rz = vi.right[2] * mx + vi.up[2] * my;
    if (state.fly) { cam.pX += rx; cam.pY += ry; cam.pZ += rz; }
    else { cam.tX += rx; cam.tY += ry; cam.tZ += rz; cam.tY = clamp(cam.tY, 0.1, getBS().y * 2.4); }
    viewInfo = null;
  }
  function syncCruiseBtn() { var b = $('xwCruise'); if (b) b.classList.toggle('on', state.cruise); }
  var gestureApi = { zoomBy: zoomBy, rotateBy: rotateByDeg, panBy: panBy, reset: function () { resetCamera(true); }, orbit: rotateByDeg, pan: panBy, zoom: zoomBy };
  function setCameraGesture(ctrl) {
    if (ctrl && typeof ctrl === 'object') gestureCtrl = ctrl;
    else if (ctrl === null) gestureCtrl = null;
    return gestureApi;
  }

  var dragState = { active: false, mode: 'rotate', pointers: {}, count: 0, lastX: 0, lastY: 0, startX: 0, startY: 0, moved: 0, pinchDist: 0, pinchX: 0, pinchY: 0, downAt: 0, lastMoveEmit: 0 };
  var lastHoverAt = 0;
  function ptrList() { var out = []; for (var k in dragState.pointers) if (dragState.pointers.hasOwnProperty(k)) out.push(dragState.pointers[k]); return out; }
  function bindCanvasEvents() {
    if (!canvas || canvas._xwBound) return;
    canvas._xwBound = true;
    if (canvas.addEventListener) {
      canvas.addEventListener('pointerdown', onPointerDown);
      canvas.addEventListener('pointermove', onPointerMove);
      canvas.addEventListener('pointerup', onPointerUp);
      canvas.addEventListener('pointercancel', onPointerUp);
      canvas.addEventListener('pointerleave', function () { if (!dragState.active) { state.hover = null; try { canvas.style.cursor = 'grab'; } catch (e) {} } });
      canvas.addEventListener('wheel', onWheel, { passive: false });
      canvas.addEventListener('dblclick', function () { resetCamera(true); toast('相机已复位'); });
      canvas.addEventListener('contextmenu', function (e) { try { e.preventDefault(); } catch (e2) {} });
      canvas.addEventListener('webglcontextlost', function (e) { try { e.preventDefault(); } catch (e0) {} glReady = false; stopLoop(); toast('WebGL 上下文丢失，正在尝试恢复…', 3000); }, false);
      canvas.addEventListener('webglcontextrestored', function () {
        try {
          glReady = false;
          if (initGL()) {
            if (state.sceneRaw) applyScene(state.sceneRaw);
            if (state.open) startLoop();
          }
        } catch (e1) { logErr(e1); }
      }, false);
    }
  }
  function onPointerDown(e) {
    if (!state.open) return;
    try { if (e.target && e.target.setPointerCapture) e.target.setPointerCapture(e.pointerId); } catch (e0) {}
    var panBtn = (e.button === 2) || (e.button === 1) || keyState['ShiftLeft'] || keyState['ShiftRight'];
    dragState.pointers[e.pointerId] = { x: e.clientX, y: e.clientY };
    dragState.count = ptrList().length;
    if (dragState.count === 2) {
      var ps = ptrList();
      dragState.mode = 'pinch';
      dragState.pinchDist = Math.hypot(ps[0].x - ps[1].x, ps[0].y - ps[1].y) || 1;
      dragState.pinchX = (ps[0].x + ps[1].x) / 2; dragState.pinchY = (ps[0].y + ps[1].y) / 2;
    } else {
      dragState.mode = panBtn ? 'pan' : 'rotate';
    }
    dragState.active = true; dragState.moved = 0;
    dragState.startX = dragState.lastX = e.clientX; dragState.startY = dragState.lastY = e.clientY;
    dragState.downAt = nowMs();
    try { canvas.classList.add('dragging'); } catch (e1) {}
    try { if (e.preventDefault) e.preventDefault(); } catch (e2) {}
  }
  function onPointerMove(e) {
    var p = dragState.pointers[e.pointerId];
    if (!dragState.active || !p) {
      // 悬停拾取（节流）
      if (state.open && !dragState.active) {
        var now = nowMs();
        if (now - lastHoverAt > 110) {
          lastHoverAt = now;
          var hp = pickAt(e.clientX, e.clientY, false);
          state.hover = hp;
          try { canvas.style.cursor = hp ? 'pointer' : 'grab'; } catch (eC) {}
          if (hp) emit('move', { pick: hp, camera: camSummary() });
        }
      }
      return;
    }
    var px = p.x, py = p.y;
    p.x = e.clientX; p.y = e.clientY;
    if (dragState.mode === 'pinch' && dragState.count >= 2) {
      var ps = ptrList();
      var dist = Math.hypot(ps[0].x - ps[1].x, ps[0].y - ps[1].y) || 1;
      var cx = (ps[0].x + ps[1].x) / 2, cy = (ps[0].y + ps[1].y) / 2;
      if (dragState.pinchDist > 0) zoomBy(dist / dragState.pinchDist);
      panBy(cx - dragState.pinchX, cy - dragState.pinchY);
      dragState.pinchDist = dist; dragState.pinchX = cx; dragState.pinchY = cy;
      dragState.moved += 2;
    } else {
      // 拖动期间指针可能已不唯一，使用当前指针增量
      var dx = p.x - px, dy = p.y - py;
      dragState.moved += Math.abs(dx) + Math.abs(dy);
      if (dragState.mode === 'pan' || (state.fly && (e.buttons & 2))) panBy(dx, dy);
      else rotateBy(dx, dy);
    }
    var now2 = nowMs();
    if (now2 - dragState.lastMoveEmit > 120) {
      dragState.lastMoveEmit = now2;
      emit('move', { camera: camSummary(), pick: state.hover });
    }
    try { if (e.preventDefault) e.preventDefault(); } catch (e3) {}
  }
  function onPointerUp(e) {
    if (!dragState.pointers[e.pointerId]) return;
    var wasActive = dragState.active;
    var moved = dragState.moved, dtClick = nowMs() - dragState.downAt;
    delete dragState.pointers[e.pointerId];
    dragState.count = ptrList().length;
    if (dragState.count === 1) {
      var rest = ptrList()[0];
      dragState.mode = 'rotate'; dragState.lastX = rest.x; dragState.lastY = rest.y;
    } else if (dragState.count === 0) {
      dragState.active = false;
      try { canvas.classList.remove('dragging'); } catch (e1) {}
      if (wasActive && moved < 6 && dtClick < 450) {
        var pk = pickAt(e.clientX, e.clientY, true);
        if (pk) state.hover = pk;
      }
    }
  }
  function onWheel(e) {
    if (!state.open) return;
    try { e.preventDefault(); } catch (e0) {}
    var dy = e.deltaY;
    if (e.deltaMode === 1) dy *= 32; else if (e.deltaMode === 2) dy *= 400;
    zoomBy(Math.exp(-dy * 0.0012));
  }

  /* ---------------- 拾取 ---------------- */
  var ACTOR_BOX = {
    human: [0.62, 1.92, 0.55], car: [1.95, 1.5, 4.3], truck: [2.55, 3.05, 6.3], boat: [1.65, 1.25, 4.4],
    ship: [2.7, 2.8, 7.9], plane: [4.1, 0.9, 3.4], bird: [1.8, 0.7, 1.6], animal: [0.5, 1.05, 1.05], tree: [1.9, 3.6, 1.9], plant: [0.85, 0.8, 0.85]
  };
  var KIND_LABELS = {
    building: '建筑', room: '房间', wall: '墙体', floor: '地面', road: '道路', sidewalk: '人行道', window: '窗户', door: '门',
    shelf: '货架', crate: '箱子', table: '桌子', desk: '办公桌', bed: '床', container: '集装箱', dock: '码头', water: '水面',
    runway: '跑道', sign: '标识', elevator: '电梯', stairs: '楼梯', other: '物体', human: '人物', car: '轿车', truck: '货车',
    boat: '小船', ship: '船只', plane: '飞机', bird: '飞鸟', animal: '动物', tree: '树木', plant: '植物'
  };
  function slabTest(o, d, h) {
    var tmin = -1e9, tmax = 1e9, axisH = -1, signH = 0, axisX = -1, signX = 0;
    for (var a = 0; a < 3; a++) {
      var oo = o[a], dd = d[a], hh = h[a];
      if (Math.abs(dd) < 1e-8) {
        if (oo < -hh || oo > hh) return null;
      } else {
        var inv = 1 / dd, t1 = (-hh - oo) * inv, t2 = (hh - oo) * inv;
        var sgn = dd > 0 ? -1 : 1;
        if (t1 > t2) { var tmp = t1; t1 = t2; t2 = tmp; }
        if (t1 > tmin) { tmin = t1; axisH = a; signH = sgn; }
        if (t2 < tmax) { tmax = t2; axisX = a; signX = -sgn; }
        if (tmin > tmax) return null;
      }
    }
    if (tmax < 0) return null;
    var t = tmin >= 0 ? tmin : tmax;
    if (t < 0) return null;
    var ax = tmin >= 0 ? axisH : axisX, sg = tmin >= 0 ? signH : signX;
    if (ax < 0) { ax = 1; sg = 1; }
    return { t: t, axis: ax, sign: sg };
  }
  function pickSplatScreen(ray, clientX, clientY) {
    var inst = res.splatInst, n = res.splatCount;
    if (!inst || !n) return null;
    var vi = getViewInfo(), vp = vi.vp;
    var best = -1, bestD = 15 * 15, bestT = 0;
    var step = n > 70000 ? Math.ceil(n / 70000) : 1;
    var m0 = vp[0], m1 = vp[1], m3 = vp[3], m4 = vp[4], m5 = vp[5], m7 = vp[7], m8 = vp[8], m9 = vp[9], m11 = vp[11], m12 = vp[12], m13 = vp[13], m15 = vp[15];
    for (var i = 0; i < n; i += step) {
      var o = i * 14, x = inst[o], y = inst[o + 1], z = inst[o + 2];
      var cw = m3 * x + m7 * y + m11 * z + m15;
      if (cw <= 0.05) continue;
      var cx = m0 * x + m4 * y + m8 * z + m12, cy = m1 * x + m5 * y + m9 * z + m13;
      var sx = (cx / cw * 0.5 + 0.5) * vi.W, sy = (0.5 - cy / cw * 0.5) * vi.H;
      var dx = sx - ray.sx, dy = sy - ray.sy, d2 = dx * dx + dy * dy;
      if (d2 < bestD) { bestD = d2; best = i; bestT = cw; }
    }
    if (best < 0) return null;
    var o2 = best * 14, wx = inst[o2], wy = inst[o2 + 1], wz = inst[o2 + 2];
    var nh = worldToNorm(wx, wy, wz);
    var nx = clamp(nh.x, 0, 1), ny = clamp(nh.y, 0, 1), nz = clamp(nh.z, 0, 1);
    return { x: nx, y: ny, z: nz, norm: { x: nx, y: ny, z: nz }, nx: 0, ny: 1, nz: 0, objectId: 'splat_main', objectType: 'splat', label: '3DGS 点云', world: { x: wx, y: wy, z: wz }, distance: bestT, screen: { x: ray.sx, y: ray.sy }, clientX: clientX, clientY: clientY };
  }
  function finishPick(res, doEvents, mediaObj) {
    if (doEvents) {
      state.picking = res;
      emit('pick', res);
      if (res.objectType === 'anchor') emit('anchorClick', res);
      if (res.objectType === 'media' && mediaObj) openViewer(mediaObj);
      updateStatsUI();
    }
    return res;
  }
  function pickAt(clientX, clientY, doEvents) {
    if (!canvas || !state.scene) return null;
    var ray = screenRay(clientX, clientY);
    if (!ray) return null;
    // 1) 锚点 / 外部标记（屏幕空间）
    var list = state.anchors.concat(state.markers);
    var bestA = null, bestAD = 24 * 24;
    for (var i = 0; i < list.length; i++) {
      var a = list[i];
      var wA = normToWorld(a.x, a.y, a.z);
      var sA = worldToScreen(wA[0], wA[1], wA[2]);
      if (!sA.visible) continue;
      var ddx = sA.x - ray.sx, pdy = ray.sy - sA.y;
      var hdx = ddx, hdy = pdy + 28;
      var d2 = hdx * hdx + hdy * hdy;
      // 立杆与底座点击容差
      if (Math.abs(ddx) <= 14 && pdy >= -46 && pdy <= 8) d2 = Math.min(d2, 30);
      if (d2 < bestAD) { bestAD = d2; bestA = a; }
    }
    if (bestA) {
      var wB = normToWorld(bestA.x, bestA.y, bestA.z);
      var isMk = state.markers.indexOf(bestA) >= 0;
      var axn = clamp(bestA.x, 0, 1), ayn = clamp(bestA.y, 0, 1), azn = clamp(bestA.z, 0, 1);
      var resA = {
        x: axn, y: ayn, z: azn, nx: 0, ny: 1, nz: 0,
        norm: { x: axn, y: ayn, z: azn }, objectId: bestA.id, objectType: 'anchor',
        label: bestA.label || '', kind: bestA.kind, world: { x: wB[0], y: wB[1], z: wB[2] }, distance: 0,
        screen: { x: ray.sx, y: ray.sy }, clientX: clientX, clientY: clientY,
        anchor: { id: bestA.id, kind: bestA.kind || '', label: bestA.label || '', note: bestA.note || '', evidence_id: bestA.evidence_id || '', evidenceId: bestA.evidence_id || '', x: axn, y: ayn, z: azn }
      };
      if (isMk) resA.markerId = bestA.id; else resA.anchorId = bestA.id;
      return finishPick(resA, doEvents, null);
    }
    var bestT = 1e9, bestType = '', bestData = null, bestN = [0, 1, 0];
    // 2) 结构 OBB
    var obbs = state.layers.structures ? (state.structOBB || []) : [];
    for (var sI = 0; sI < obbs.length; sI++) {
      var o = obbs[sI];
      var lo = [ray.ox - o.cx, ray.oy - o.cy, ray.oz - o.cz];
      var cs = o.cs, sn = o.sn;
      var lox = cs * lo[0] - sn * lo[2], loz = sn * lo[0] + cs * lo[2];
      var ldx = cs * ray.dx - sn * ray.dz, ldz = sn * ray.dx + cs * ray.dz;
      var hit = slabTest([lox, lo[1], loz], [ldx, ray.dy, ldz], [o.hx, o.hy, o.hz]);
      if (hit && hit.t < bestT) {
        bestT = hit.t; bestType = 'structure'; bestData = o;
        var sg = hit.sign;
        if (hit.axis === 0) bestN = [cs * sg, 0, -sn * sg]; else if (hit.axis === 1) bestN = [0, sg, 0]; else bestN = [sn * sg, 0, cs * sg];
      }
    }
    // 3) 动态角色
    var actorsPick = state.layers.actors ? state.actors : [];
    for (var aI = 0; aI < actorsPick.length; aI++) {
      var at = actorsPick[aI];
      if (!at._pose) continue;
      var dims = ACTOR_BOX[at.kind] || [0.6, 1.8, 0.6];
      var sc = at.scale;
      var acs = Math.cos(at._pose.yaw), asn = Math.sin(at._pose.yaw);
      var acx = at._pose.x, acy = at._pose.y + dims[1] * 0.5 * sc, acz = at._pose.z;
      var alo = [ray.ox - acx, ray.oy - acy, ray.oz - acz];
      var lox2 = acs * alo[0] - asn * alo[2], loz2 = asn * alo[0] + acs * alo[2];
      var ldx2 = acs * ray.dx - asn * ray.dz, ldz2 = asn * ray.dx + acs * ray.dz;
      var hitA = slabTest([lox2, alo[1], loz2], [ldx2, ray.dy, ldz2], [dims[0] * 0.5 * sc, dims[1] * 0.5 * sc, dims[2] * 0.5 * sc]);
      if (hitA && hitA.t < bestT) {
        bestT = hitA.t; bestType = 'actor'; bestData = at;
        var sg2 = hitA.sign;
        if (hitA.axis === 0) bestN = [acs * sg2, 0, -asn * sg2]; else if (hitA.axis === 1) bestN = [0, sg2, 0]; else bestN = [asn * sg2, 0, acs * sg2];
      }
    }
    // 4) 媒体面板
    var mediaPick = state.layers.media ? state.media : [];
    for (var mI = 0; mI < mediaPick.length; mI++) {
      var md = mediaPick[mI];
      var mo = [ray.ox - md.cx, ray.oy - md.cy, ray.oz - md.cz];
      var R = md.right, U = md.up, Nn = md.normal;
      var lo3 = [mo[0] * R[0] + mo[1] * R[1] + mo[2] * R[2], mo[0] * U[0] + mo[1] * U[1] + mo[2] * U[2], mo[0] * Nn[0] + mo[1] * Nn[1] + mo[2] * Nn[2]];
      var ld3 = [ray.dx * R[0] + ray.dy * R[1] + ray.dz * R[2], ray.dx * U[0] + ray.dy * U[1] + ray.dz * U[2], ray.dx * Nn[0] + ray.dy * Nn[1] + ray.dz * Nn[2]];
      var hitM = slabTest(lo3, ld3, [md.halfW, md.halfH, 0.12]);
      if (hitM && hitM.t < bestT) {
        bestT = hitM.t; bestType = 'media'; bestData = md;
        var axv = hitM.axis === 0 ? R : hitM.axis === 1 ? U : Nn;
        bestN = [axv[0] * hitM.sign, axv[1] * hitM.sign, axv[2] * hitM.sign];
      }
    }
    if (bestData) {
      var hx = ray.ox + ray.dx * bestT, hy = ray.oy + ray.dy * bestT, hz = ray.oz + ray.dz * bestT;
      var nh = worldToNorm(hx, hy, hz);
      var pres;
      if (bestType === 'structure') pres = { objectId: bestData.id, objectType: 'structure', label: bestData.label || KIND_LABELS[bestData.kind] || bestData.kind || '结构', kind: bestData.kind };
      else if (bestType === 'actor') pres = { objectId: bestData.id, objectType: 'actor', actorId: bestData.id, label: bestData.label || bestData.name || KIND_LABELS[bestData.kind] || bestData.kind, kind: bestData.kind };
      else pres = { objectId: bestData.id, objectType: 'media', mediaId: bestData.id, label: bestData.label || (bestData.type === 'video' ? '视频' : '照片'), kind: bestData.type };
      var nxC = clamp(nh.x, 0, 1), nyC = clamp(nh.y, 0, 1), nzC = clamp(nh.z, 0, 1);
      pres.x = nxC; pres.y = nyC; pres.z = nzC; pres.norm = { x: nxC, y: nyC, z: nzC };
      pres.nx = bestN[0]; pres.ny = bestN[1]; pres.nz = bestN[2];
      pres.world = { x: hx, y: hy, z: hz }; pres.distance = bestT; pres.screen = { x: ray.sx, y: ray.sy }; pres.clientX = clientX; pres.clientY = clientY;
      return finishPick(pres, doEvents, bestType === 'media' ? bestData : null);
    }
    // 5) 3DGS 点云近似（有模型时优先于地面）
    if (state.layers.splats && res.splatCount > 0 && res.splatInst) {
      var sh = pickSplatScreen(ray, clientX, clientY);
      if (sh) return finishPick(sh, doEvents, null);
    }
    // 6) 地面
    if (Math.abs(ray.dy) > 1e-4) {
      var tg = -ray.oy / ray.dy;
      if (tg > 0) {
        var gx = ray.ox + ray.dx * tg, gz = ray.oz + ray.dz * tg;
        var ng = worldToNorm(gx, 0, gz);
        if (ng.x >= -0.4 && ng.x <= 1.4 && ng.z >= -0.4 && ng.z <= 1.4) {
          var nxg = clamp(ng.x, 0, 1), nzg = clamp(ng.z, 0, 1);
          return finishPick({
            x: nxg, y: 0, z: nzg, norm: { x: nxg, y: 0, z: nzg }, nx: 0, ny: 1, nz: 0,
            objectId: 'ground', objectType: 'ground', label: '地面', world: { x: gx, y: 0, z: gz }, distance: tg,
            screen: { x: ray.sx, y: ray.sy }, clientX: clientX, clientY: clientY
          }, doEvents, null);
        }
      }
    }
    if (doEvents) { state.picking = null; updateStatsUI(); }
    return null;
  }

  function getPickContext() {
    var vi = getViewInfo();
    var pick = state.picking || state.hover || null;
    var anchorsAll = state.anchors.concat(state.markers);
    var pn = pick && pick.norm ? pick.norm : null;
    function distN(x, y, z) { if (!pn) return 0; return Math.hypot(x - pn.x, y - pn.y, z - pn.z); }
    var anchors = [];
    var near = [];
    for (var i = 0; i < anchorsAll.length; i++) {
      var a = anchorsAll[i];
      var o = { id: a.id, label: a.label || '', kind: a.kind || '', x: a.x, y: a.y, z: a.z, norm: { x: a.x, y: a.y, z: a.z }, note: a.note || '', evidence_id: a.evidence_id || '', isMarker: state.markers.indexOf(a) >= 0 };
      anchors.push(o);
      var d = distN(a.x, a.y, a.z);
      if (!pn || d < 0.45) near.push({ type: 'anchor', id: a.id, label: a.label || '', kind: a.kind || '', norm: { x: a.x, y: a.y, z: a.z }, dist: +d.toFixed(4) });
    }
    var sts = state.structOBB || [];
    for (var s = 0; s < sts.length; s++) {
      var st = sts[s];
      if (!st.label) continue;
      var sn = worldToNorm(st.cx, st.cy, st.cz);
      var dd = distN(sn.x, sn.y, sn.z);
      if (!pn || dd < 0.45) near.push({ type: 'structure', id: st.id, label: st.label, kind: st.kind, norm: { x: sn.x, y: sn.y, z: sn.z }, dist: +dd.toFixed(4) });
    }
    for (var k = 0; k < state.actors.length; k++) {
      var at = state.actors[k];
      if (!at.label || !at._pose) continue;
      var an = worldToNorm(at._pose.x, at._pose.y + 0.9, at._pose.z);
      var da = distN(an.x, an.y, an.z);
      if (!pn || da < 0.45) near.push({ type: 'actor', id: at.id, label: at.label, kind: at.kind, norm: { x: clamp(an.x, 0, 1), y: clamp(an.y, 0, 1), z: clamp(an.z, 0, 1) }, dist: +da.toFixed(4) });
    }
    for (var m = 0; m < state.media.length; m++) {
      var md = state.media[m];
      var mn = worldToNorm(md.cx, md.cy, md.cz);
      var dm = distN(mn.x, mn.y, mn.z);
      if (!pn || dm < 0.45) near.push({ type: 'media', id: md.id, label: md.label || '', kind: md.type, norm: { x: clamp(mn.x, 0, 1), y: clamp(mn.y, 0, 1), z: clamp(mn.z, 0, 1) }, dist: +dm.toFixed(4) });
    }
    near.sort(function (a, b) { return a.dist - b.dist; });
    var tgtN = worldToNorm(vi.target[0], vi.target[1], vi.target[2]);
    // 兼容指认模块（XZDeictic）读取的顶层字段
    var topAnchor = null, topAnchorId = '';
    if (pick && pick.objectType === 'anchor') {
      topAnchorId = pick.anchorId || pick.markerId || pick.objectId || '';
      if (pick.anchor) topAnchor = pick.anchor;
      else {
        for (var ai2 = 0; ai2 < anchorsAll.length; ai2++) {
          if (String(anchorsAll[ai2].id) === String(topAnchorId)) {
            var aa = anchorsAll[ai2];
            topAnchor = { id: aa.id, kind: aa.kind || '', label: aa.label || '', note: aa.note || '', evidence_id: aa.evidence_id || '', evidenceId: aa.evidence_id || '', x: aa.x, y: aa.y, z: aa.z };
            break;
          }
        }
      }
    }
    return {
      pick: pick, hover: state.hover || null, selected: topAnchor, anchor: topAnchor, anchorId: topAnchorId,
      point: pick ? { x: pick.x, y: pick.y, z: pick.z, norm: pick.norm, world: pick.world || null, label: pick.label || '', objectId: pick.objectId || '', objectType: pick.objectType || '' } : null,
      norm: pick ? pick.norm : null, label: pick ? (pick.label || '') : '', kind: pick ? (pick.kind || '') : '',
      evidenceId: topAnchor ? (topAnchor.evidence_id || '') : '',
      viewport: { w: cssW, h: cssH, dpr: dpr },
      camera: {
        yaw: cam.sYaw, pitch: cam.sPitch, dist: cam.sDist, mode: state.fly ? 'fly' : 'orbit',
        eye: { x: vi.eye[0], y: vi.eye[1], z: vi.eye[2] },
        target: { x: tgtN.x, y: tgtN.y, z: tgtN.z }, targetWorld: { x: vi.target[0], y: vi.target[1], z: vi.target[2] },
        fov: cam.fov
      },
      scene: { id: state.worldId, caseId: state.caseId, title: state.title, bounds: state.scene ? state.scene.bounds : null },
      env: { time_of_day: hourToTimeOfDay(state.hour), weather: state.weather, hour: state.hour },
      worldTime: state.worldT, counts: getCounts(),
      anchors: anchors,
      nearby: { anchors: near.filter(function (x) { return x.type === 'anchor'; }).slice(0, 12), labels: near.filter(function (x) { return x.type !== 'anchor'; }).slice(0, 12) }
    };
  }

  /* ---------------- 外部标记 ---------------- */
  function normalizePointInput(point) {
    if (Array.isArray(point)) return [num(point[0], 0.5), num(point[1], 0.5), num(point[2], 0.5)];
    if (point && typeof point === 'object') {
      if (point.norm && typeof point.norm === 'object') return [num(point.norm.x, 0.5), num(point.norm.y, 0.5), num(point.norm.z, 0.5)];
      return [num(point.x, 0.5), num(point.y, 0.5), num(point.z, 0.5)];
    }
    return [0.5, 0.5, 0.5];
  }
  function addMarker(point, label, kind, opts) {
    var p = normalizePointInput(point);
    opts = opts || {};
    var id = (opts.id !== undefined && opts.id !== null && opts.id !== '') ? String(opts.id) : ('mk_' + (++markerSeq) + '_' + Date.now().toString(36));
    if (opts.id !== undefined && opts.id !== null && opts.id !== '') removeMarker(id);
    var m = {
      id: id, label: String(label === undefined || label === null ? '' : label), kind: String(kind || 'marker'),
      x: clamp(p[0], -1, 2), y: clamp(p[1], -1, 2), z: clamp(p[2], -1, 2), note: opts.note ? String(opts.note) : '',
      color: opts.color !== undefined ? normColor(opts.color) : (opts.color_hex ? hexToRgb(opts.color_hex) : null),
      evidence_id: opts.evidence_id ? String(opts.evidence_id) : '', createdAt: Date.now(), temporary: !!opts.temporary
    };
    state.markers.push(m);
    emit('marker', m);
    return id;
  }
  function removeMarker(id) {
    for (var i = state.markers.length - 1; i >= 0; i--) if (String(state.markers[i].id) === String(id)) { state.markers.splice(i, 1); return true; }
    return false;
  }
  function clearMarkers() { state.markers = []; return true; }

  /* ---------------- 公共接口实现 ---------------- */
  function camSummary() {
    var vi = getViewInfo();
    var tw;
    if (state.fly) {
      var cp = Math.cos(cam.pitch);
      tw = [cam.pX + Math.sin(cam.yaw) * cp * 10, cam.pY + Math.sin(cam.pitch) * 10, cam.pZ + Math.cos(cam.yaw) * cp * 10];
    } else {
      tw = [cam.tX, cam.tY, cam.tZ];
    }
    var tn = worldToNorm(tw[0], tw[1], tw[2]);
    return {
      yaw: cam.yaw, pitch: cam.pitch, dist: cam.dist, panX: 0, panY: 0,
      target: { x: tn.x, y: tn.y, z: tn.z },
      targetWorld: { x: tw[0], y: tw[1], z: tw[2] },
      eye: { x: vi.eye[0], y: vi.eye[1], z: vi.eye[2] },
      mode: state.fly ? 'fly' : 'orbit'
    };
  }
  function setCamera(c) {
    if (!c || typeof c !== 'object') return camSummary();
    if (c.mode === 'fly' || c.mode === 'orbit') {
      var wantFly = c.mode === 'fly';
      if (wantFly !== state.fly) toggleFly();
    }
    if (c.yaw !== undefined) cam.yaw = num(c.yaw, cam.yaw);
    if (c.pitch !== undefined) cam.pitch = clamp(num(c.pitch, cam.pitch), state.fly ? -1.25 : -0.06, state.fly ? 1.35 : 1.42);
    if (c.dist !== undefined) cam.dist = clamp(num(c.dist, cam.dist), 1.5, 130);
    if (c.target) {
      var t = c.target;
      var arr = Array.isArray(t) ? t : [num(t.x, 0.5), num(t.y, 0.3), num(t.z, 0.5)];
      var isNorm = c.targetWorld !== true && Math.abs(num(arr[0], 0)) <= 1.3 && Math.abs(num(arr[1], 0)) <= 1.3 && Math.abs(num(arr[2], 0)) <= 1.3;
      if (isNorm) { var w = normToWorld(num(arr[0], 0.5), num(arr[1], 0), num(arr[2], 0.5)); cam.tX = w[0]; cam.tY = w[1]; cam.tZ = w[2]; }
      else { cam.tX = num(arr[0], 0); cam.tY = num(arr[1], 3); cam.tZ = num(arr[2], 0); }
    }
    if (c.panX !== undefined || c.panY !== undefined) {
      var vi = getViewInfo(), wpp = cam.dist * Math.tan(cam.fov / 2) * 2 / Math.max(1, cssH);
      var ox = num(c.panX, 0) * 0.25, oy = num(c.panY, 0) * -0.25;
      cam.tX += vi.right[0] * ox + vi.up[0] * oy; cam.tY += vi.right[1] * ox + vi.up[1] * oy; cam.tZ += vi.right[2] * ox + vi.up[2] * oy;
    }
    if (state.fly) {
      var vi2 = getViewInfo();
      if (c.eye) { var e = c.eye; cam.pX = num(e.x, cam.pX); cam.pY = num(e.y, cam.pY); cam.pZ = num(e.z, cam.pZ); }
      else if (c.dist !== undefined || c.yaw !== undefined || c.pitch !== undefined || c.target !== undefined) {
        var cp = Math.cos(cam.pitch), d = Math.max(0.5, cam.sDist || 4);
        cam.pX = cam.tX - Math.sin(cam.yaw) * cp * d; cam.pY = cam.tY - Math.sin(cam.pitch) * d; cam.pZ = cam.tZ - Math.cos(cam.yaw) * cp * d;
      }
      if (c.instant !== false) { cam.sPX = cam.pX; cam.sPY = cam.pY; cam.sPZ = cam.pZ; }
    } else if (c.instant !== false) {
      cam.sDist = cam.dist; cam.sTX = cam.tX; cam.sTY = cam.tY; cam.sTZ = cam.tZ;
      cam.sPX = cam.tX + cam.dist * Math.sin(cam.yaw) * Math.cos(cam.pitch);
      cam.sPY = cam.tY + cam.dist * Math.sin(cam.pitch);
      cam.sPZ = cam.tZ + cam.dist * Math.cos(cam.yaw) * Math.cos(cam.pitch);
    }
    if (c.instant !== false) { cam.sYaw = cam.yaw; cam.sPitch = cam.pitch; }
    viewInfo = null;
    return camSummary();
  }
  function getState() {
    return {
      open: state.open, ready: state.ready, caseId: state.caseId, worldId: state.worldId, title: state.title,
      cam: camSummary(),
      counts: { splats: state.splat.count || 0, structures: state.structures.length, actors: state.actors.length, media: state.media.length, photoRoom: state.photoRoom ? state.photoRoom.readyCount || 0 : 0, roomModel: state.roomModelMesh && state.roomModelMesh.ready ? 1 : 0 },
      env: { time_of_day: hourToTimeOfDay(state.hour), weather: state.weather, hour: Math.round(state.hour * 100) / 100 },
      picking: state.picking, hasWebGL2: state.hasWebGL2, fps: Math.round(state.fps || 0),
      quality: state.quality, layers: { splats: state.layers.splats, room: state.layers.room, structures: state.layers.structures, actors: state.layers.actors, media: state.layers.media, events: state.layers.events, weather: state.layers.weather },
      playing: state.playing, worldTime: Math.round(state.worldT * 100) / 100, splatOpacity: state.splatOpacity,
      splat: { loading: state.splat.loading, loaded: state.splat.loaded, error: state.splat.error, clean: state.splat.cleanInfo },
      anchors: state.anchors.length, markers: state.markers.length, events: state.events.length,
      hasBridge: !!getBridge(), hasWorldGen: !!(window.XZWorldGen && typeof window.XZWorldGen.openPanel === 'function')
    };
  }
  function open(caseIdOrScene) {
    if (!ensureUI()) return false;
    // 现场 3D 打开时会进入浏览器全屏顶层（top layer），会覆盖一切 z-index；打开实景世界前先退出全屏
    try {
      if (document.fullscreenElement && document.exitFullscreen) {
        var xf = document.exitFullscreen();
        if (xf && xf.catch) xf.catch(function () {});
      }
    } catch (eFs) {}
    try { if (document.body) document.body.classList.add('xz-world-open'); } catch (e) {}
    layerEl.classList.add('show');
    state.open = true;
    if (!glReady) { try { initGL(); } catch (e2) { logErr(e2); } }
    resizeCanvas(true);
    startLoop();
    syncModuleButtons(); syncLayerUI(); syncTimeUI();
    try { var pb = $('xwPlay'); if (pb) { pb.textContent = state.playing ? '⏸ 暂停' : '▶ 播放'; pb.classList.toggle('on', state.playing); } } catch (e3) {}
    if (caseIdOrScene && typeof caseIdOrScene === 'object') {
      loadScene(caseIdOrScene);
      loadCasesList();
    } else {
      if (caseIdOrScene !== undefined && caseIdOrScene !== null && caseIdOrScene !== '') state.caseId = String(caseIdOrScene);
      refreshWorld(true);
    }
    emit('open', { caseId: state.caseId });
    return true;
  }
  function close() {
    state.open = false;
    try { if (layerEl) layerEl.classList.remove('show'); } catch (e) {}
    try { if (document.body) document.body.classList.remove('xz-world-open'); } catch (e2) {}
    stopLoop();
    pauseAllVideos();
    closeViewer();
    keyState = {};
    dragState.active = false; dragState.pointers = {}; dragState.count = 0;
    safe(function () { disposeAll(); });
    viewInfo = null;
    emit('close', {});
    return true;
  }
  function loadScene(sceneOrId) {
    if (sceneOrId && typeof sceneOrId === 'object') { applyScene(sceneOrId); return true; }
    if (typeof sceneOrId === 'string' && sceneOrId) {
      loadWorldById(sceneOrId, false);
      return true;
    }
    return false;
  }
  function runSelfTest() {
    try {
      if (!ensureUI()) return { ok: false, error: 'UI 不可用', webgl2: false, errors: TELEMETRY.errors.slice() };
      if (!glReady) initGL();
      resizeCanvas(true);
      if (glReady && state.scene) {
        updateCamera(0.016);
        try { tick(0.016, nowMs()); } catch (e) { logErr(e); }
      }
      var ok = state.hasWebGL2 && TELEMETRY.errors.length === 0;
      return {
        ok: ok, webgl2: state.hasWebGL2, errors: TELEMETRY.errors.slice(),
        drawCalls: TELEMETRY.drawCalls, lastFrameMs: TELEMETRY.lastFrameMs, fps: Math.round(state.fps || 0),
        triangles: {
          static: Math.round(((state.staticOpaqueVerts || 0) + (state.staticTransVerts || 0)) / 3),
          actors: Math.round((res.dynVerts || 0) / 3), media: state.media.length * 2
        },
        counts: getCounts(), splats: state.splat.count || 0, splatStats: state.splat.cleanInfo,
        anchors: state.anchors.length, markers: state.markers.length, events: state.events.length,
        camera: camSummary(), canvas: canvas ? [canvas.width, canvas.height] : [0, 0],
        renderer: (function () { try { var dbg = gl && gl.getExtension('WEBGL_debug_renderer_info'); return dbg ? gl.getParameter(dbg.UNMASKED_RENDERER_WEBGL) : (gl ? gl.getParameter(gl.RENDERER) : ''); } catch (e) { return ''; } })(),
        quality: state.quality, title: state.title, sceneId: state.worldId, errorsFound: TELEMETRY.errors.length
      };
    } catch (e) {
      return { ok: false, error: errMsg(e), webgl2: state.hasWebGL2, errors: TELEMETRY.errors.slice() };
    }
  }
  function setEnvironment(o) {
    if (o && typeof o === 'object') {
      if (o.hour !== undefined && isFinite(Number(o.hour))) state.hour = clamp(Number(o.hour), 0, 24);
      else if (o.time_of_day) state.hour = timeOfDayToHour(o.time_of_day);
      if (o.weather) setWeather(o.weather);
      if (o.wind !== undefined) state.wind = clamp(num(o.wind, state.wind), 0, 1.5);
      if (o.fog !== undefined) state.fogBase = clamp(num(o.fog, state.fogBase), 0, 1);
      if (o.exposure !== undefined) state.exposure = clamp(num(o.exposure, 1), 0.3, 3);
      syncTimeUI();
    }
    return { hour: state.hour, weather: state.weather };
  }

  /* ---------------- 导出 ---------------- */
  try {
    if (typeof window !== 'undefined') {
      window.XZWorld = {
        version: '1.0.0',
        open: open, close: close, loadScene: loadScene,
        getScene: function () { return state.scene; },
        getState: getState, pick: function (x, y) { return pickAt(x, y, true); },
        getPickContext: getPickContext,
        addMarker: addMarker, removeMarker: removeMarker, clearMarkers: clearMarkers,
        setCamera: setCamera, setCameraGesture: setCameraGesture,
        zoomBy: zoomBy, rotateBy: rotateByDeg, panBy: panBy, resetCamera: function () { resetCamera(true); },
        getCanvas: function () { return canvas; },
        runSelfTest: runSelfTest, on: on, off: off,
        setEnvironment: setEnvironment,
        setLayers: function (o) { if (o && typeof o === 'object') { for (var k in o) if (o.hasOwnProperty(k) && state.layers.hasOwnProperty(k)) state.layers[k] = !!o[k]; syncLayerUI(); } return state.layers; },
        setSplatOpacity: function (v) { state.splatOpacity = clamp(num(v, 1), 0, 1); syncTimeUI(); return state.splatOpacity; },
        refresh: function () { refreshWorld(false); },
        _internals: {
          parsePLY: parsePLY, cleanSplats: cleanSplats, envAt: envAt, cam: cam, state: state, gesture: gestureApi,
          _res: res, _getViewInfo: getViewInfo, _sortSplats: sortSplats, _renderGL: renderGL,
          pickAt: pickAt, resize: function () { resizeCanvas(true); },
          setTime: function (t) { state.worldT = num(t, 0); try { buildActorsGeometry(state.worldT); } catch (e) {} return state.worldT; },
          poses: function () { return state.actors.map(function (a) { return { id: a.id, kind: a.kind, pose: a._pose ? { x: +a._pose.x.toFixed(3), y: +a._pose.y.toFixed(3), z: +a._pose.z.toFixed(3), yaw: +a._pose.yaw.toFixed(3) } : null }; }); }
        }
      };
    }
  } catch (e) { logErr(e); }

  function initWorldDom() {
    try { injectStyle(); injectEntryButton(); } catch (e) { logErr(e); }
  }
  if (typeof document !== 'undefined') {
    if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', initWorldDom);
    else initWorldDom();
  }
})();
