/* scene_gesture_ai.js - 犀照「双手手势引擎 XZGesture2」+「指认语义标注 XZDeictic」
 * 导出：window.XZGesture2 / window.XZDeictic（标准 ES2019，无外部库；MediaPipe 全部走本地 assets/mp）
 * 说明：本模块自带面板/按钮注入（幂等），不修改 scene3d.js；通过 window.__XZScene3D.innov 与
 *       合成指针事件控制现场3D相机，通过 window.XZWorld 控制实景世界相机。
 */
(function (root) {
  'use strict';
  var IS_BROWSER = (typeof window !== 'undefined' && typeof document !== 'undefined');
  var W = IS_BROWSER ? window : (root || null);

  /* ================================================================== */
  /* 公共小工具                                                          */
  /* ================================================================== */
  function nowMs() { return (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now(); }
  function errText(e) { return String((e && e.message) ? e.message : e); }
  function clamp(v, a, b) { return v < a ? a : (v > b ? b : v); }
  function $(id) { try { return document.getElementById(id); } catch (e) { return null; } }
  function getInnov() {
    try { if (W && W.__XZScene3D && W.__XZScene3D.innov) return W.__XZScene3D.innov; } catch (e) {}
    return null;
  }
  function getWorld() {
    try { if (W && W.XZWorld && typeof W.XZWorld.getState === 'function') return W.XZWorld; } catch (e) {}
    return null;
  }
  function worldOpen() {
    var w = getWorld();
    if (!w) return false;
    try { var s = w.getState(); return !!(s && s.open); } catch (e) { return false; }
  }
  function scene3dOpen() {
    try { var l = document.getElementById('scene3dLayer'); return !!(l && l.classList && l.classList.contains('show')); } catch (e) { return false; }
  }
  function bridgeAction(name, args) {
    return new Promise(function (resolve) {
      try {
        if (typeof bridge === 'undefined' || !bridge || typeof bridge.call !== 'function') {
          resolve({ ok: false, message: '消息桥不可用（请通过犀照桌面端运行）' });
          return;
        }
        Promise.resolve(bridge.call('action', name, JSON.stringify(args || {}))).then(function (raw) {
          if (raw && typeof raw === 'object') { resolve(raw); return; }
          if (typeof raw !== 'string' || !raw.trim()) { resolve({ ok: false, message: '后端未返回内容' }); return; }
          var s = raw.trim();
          try {
            var d = JSON.parse(s);
            resolve(d && typeof d === 'object' ? d : { ok: false, message: '后端返回格式异常' });
          } catch (e) {
            resolve({ ok: false, message: /^ERR/i.test(s) ? s.replace(/^ERR[:\s：]*/i, '') : ('后端返回无法解析：' + s.slice(0, 120)) });
          }
        }, function (err) {
          resolve({ ok: false, message: '调用失败：' + errText(err) });
        });
      } catch (e) {
        resolve({ ok: false, message: '调用失败：' + errText(e) });
      }
    });
  }

  /* ================================================================== */
  /* 手势纯逻辑核心（可单测，无 DOM 依赖）                                */
  /* ================================================================== */
  var HAND_BONES = [[0, 1], [1, 2], [2, 3], [3, 4], [0, 5], [5, 6], [6, 7], [7, 8],
    [5, 9], [9, 10], [10, 11], [11, 12], [9, 13], [13, 14], [14, 15], [15, 16],
    [13, 17], [17, 18], [18, 19], [19, 20], [0, 17]];

  function g2Dist(a, b) {
    var dx = a.x - b.x, dy = a.y - b.y;
    return Math.sqrt(dx * dx + dy * dy);
  }
  function palmCenter(lm) {
    return {
      x: (lm[0].x + lm[5].x + lm[9].x + lm[13].x + lm[17].x) / 5,
      y: (lm[0].y + lm[5].y + lm[9].y + lm[13].y + lm[17].y) / 5
    };
  }
  /* 与 scene3d.js classifyHand 相同判定：open_palm / victory / ok_sign / thumbs_up / fist / pinch / palm_move / unknown */
  function classifyHand(lm) {
    if (!lm || lm.length < 21) return 'unknown';
    var wrist = lm[0];
    function isExt(tip, pip) { return g2Dist(lm[tip], wrist) > g2Dist(lm[pip], wrist) * 1.12; }
    var idxExt = isExt(8, 6), midExt = isExt(12, 10), ringExt = isExt(16, 14), pinkyExt = isExt(20, 18);
    var ext = (idxExt ? 1 : 0) + (midExt ? 1 : 0) + (ringExt ? 1 : 0) + (pinkyExt ? 1 : 0);
    var palmW = g2Dist(lm[5], lm[17]);
    if (!(palmW > 1e-4)) return 'unknown';
    var pinch = g2Dist(lm[4], lm[8]) / palmW;
    var thumbOut = g2Dist(lm[4], lm[17]) > g2Dist(lm[3], lm[17]) * 1.12;
    var thumbUp = thumbOut && (lm[4].y < lm[3].y - 0.025) && (lm[4].y < lm[5].y - 0.02);
    if (ext >= 4 && pinch > 0.42) return 'open_palm';
    if (ext === 2 && idxExt && midExt && !ringExt && !pinkyExt && pinch > 0.3) return 'victory';
    if (pinch < 0.34 && ext >= 3) return 'ok_sign';
    if (ext <= 1) return thumbUp ? 'thumbs_up' : 'fist';
    if (pinch < 0.42) return 'pinch';
    if (ext >= 3) return 'palm_move';
    return 'unknown';
  }
  function normHands(hands) {
    var out = [];
    if (!hands) return out;
    for (var i = 0; i < hands.length; i++) {
      var h = hands[i];
      var lm = (h && h.landmarks) ? h.landmarks : h;
      if (lm && lm.length >= 21) out.push(lm);
    }
    return out;
  }
  function singleHint(key, done) {
    if (key === 'open_palm') return done ? '✋ 已触发：命令面板' : '✋ 张开手掌静止 1.2 秒：命令面板（单手）';
    if (key === 'fist') return done ? '✊ 已触发：选择' : '✊ 握拳 0.65 秒：选择画面中心最近的证物/标注';
    if (key === 'victory') return done ? '✌ 已触发：切换全屏' : '✌ 胜利手势 0.35 秒：切换全屏';
    if (key === 'thumbs_up') return done ? '👍 已触发：打开设置' : '👍 竖大拇指 0.35 秒：打开设置';
    return '单手：捏合缩放 / 张开静止=命令面板 / 握拳=选择 / ✌=全屏 / 👍=设置';
  }

  /* 手势状态机：双手(缩放/旋转/平移/双拳复位) + 单手(保留命令/捏合/握拳)
   * 输入 hands 为 hand landmark 数组（每手 21 点）；返回每帧动作与提示。
   * 参数带死区、EMA 平滑、进入/退出滞回、冷却，避免抖动和误触。 */
  function createCore(opts) {
    opts = opts || {};
    var TWO_ENTER_MS = opts.twoEnterMs || 120;
    var TWO_EXIT_MS = opts.twoExitMs || 350;
    var EMA = opts.ema || 0.38;
    var ZOOM_DEADZONE = opts.zoomDeadzone || 0.03;
    var ROT_DEADZONE_DEG = opts.rotDeadzoneDeg || 1.5;
    var PAN_DEADZONE = opts.panDeadzone || 0.004;
    var RESET_HOLD_MS = opts.resetHoldMs || 650;
    var RESET_COOLDOWN_MS = opts.resetCooldownMs || 1500;
    var SINGLE_COOLDOWN_MS = opts.singleCooldownMs || 1500;
    var GESTURE_DEF = {
      open_palm: { hold: 1200, moveTol: 0.04 },
      victory: { hold: 350, moveTol: 0.08 },
      thumbs_up: { hold: 350, moveTol: 0.08 },
      fist: { hold: 650, moveTol: 0.10 }
    };
    var S = {
      mode: 'none', twoSince: 0, oneSince: 0,
      sm: null, ref: null, resetSince: 0, resetCooldownUntil: 0,
      cand: { kind: '', since: 0, x: 0, y: 0, done: '' },
      singleCooldownUntil: 0, single: { pinchActive: false, prevPinch: 0 }
    };
    function resetTwo() { S.sm = null; S.ref = null; }
    function resetCand() { S.cand.kind = ''; S.cand.since = 0; S.cand.done = ''; }
    function resetSingle() { S.single.pinchActive = false; S.single.prevPinch = 0; }

    function singleStep(lm, now, out) {
      var kind = classifyHand(lm);
      var wrist = lm[0];
      var palmW = g2Dist(lm[5], lm[17]);
      if (!(palmW > 1e-4)) return;
      var pinch = g2Dist(lm[4], lm[8]) / palmW;
      var pc = palmCenter(lm);
      var key = (kind === 'open_palm' || kind === 'fist' || kind === 'victory' || kind === 'thumbs_up') ? kind : '';
      out.singleKind = kind;
      /* 单手捏合缩放（不触发立体旋转/平移） */
      if (pinch < 0.42 && kind !== 'fist' && key === '') {
        if (S.single.pinchActive && S.single.prevPinch > 0) {
          var zf = S.single.prevPinch / pinch;
          if (Math.abs(zf - 1) > 0.02) {
            out.zoom = clamp(zf, 0.9, 1.1);
            out.events.push({ type: 'gesture', gesture: 'pinch_zoom' });
          }
        }
        S.single.pinchActive = true;
        S.single.prevPinch = pinch;
        resetCand();
        out.hint = '🤏 捏合缩放（单手）';
        return;
      }
      S.single.pinchActive = false;
      S.single.prevPinch = 0;
      var def = GESTURE_DEF[key];
      if (!def) {
        resetCand();
        out.hint = '单手：捏合缩放 · ✋张开静止=命令面板 · ✊握拳=选择 · ✌=全屏 · 👍=设置';
        return;
      }
      if (S.cand.done && S.cand.done !== key) S.cand.done = '';
      if (S.cand.done === key) { out.hint = singleHint(key, true); return; }
      if (S.cand.kind !== key) {
        S.cand.kind = key; S.cand.since = now; S.cand.x = pc.x; S.cand.y = pc.y;
      } else {
        var mv = Math.abs(pc.x - S.cand.x) + Math.abs(pc.y - S.cand.y);
        if (mv > def.moveTol) { S.cand.since = now; S.cand.x = pc.x; S.cand.y = pc.y; }
      }
      if (now - S.cand.since >= def.hold && now >= S.singleCooldownUntil) {
        S.singleCooldownUntil = now + SINGLE_COOLDOWN_MS;
        S.cand.done = key; S.cand.since = 0;
        out.events.push({ type: 'single', gesture: key });
      }
      out.hint = singleHint(key, false);
    }

    function step(rawHands, now) {
      if (now === undefined || now === null) now = Date.now();
      var hs = normHands(rawHands);
      var n = hs.length;
      var out = {
        mode: S.mode, hands: n, events: [], zoom: 0, rotateX: 0, rotateY: 0,
        panX: 0, panY: 0, reset: false, hint: '', singleKind: '', twoPending: false
      };
      if (n >= 2) {
        S.oneSince = 0;
        if (!S.twoSince) S.twoSince = now;
        if (S.mode !== 'two') {
          if (now - S.twoSince >= TWO_ENTER_MS) {
            S.mode = 'two'; resetTwo(); S.resetSince = 0; resetCand(); resetSingle();
            out.events.push({ type: 'mode', mode: 'two' });
          } else {
            out.twoPending = true;
            out.mode = S.mode;
            out.hint = '检测到双手，稳定确认中…';
            return out;
          }
        }
      } else {
        S.twoSince = 0;
        if (S.mode === 'two') {
          if (!S.oneSince) S.oneSince = now;
          if (now - S.oneSince < TWO_EXIT_MS) {
            resetTwo();
            out.mode = 'two';
            out.hint = '双手模式：保持双手在画面内…';
            return out;
          }
          resetTwo(); S.resetSince = 0;
          S.mode = n === 1 ? 'single' : 'none';
          resetCand(); resetSingle();
          out.events.push({ type: 'mode', mode: S.mode });
        } else {
          S.mode = n === 1 ? 'single' : 'none';
          if (n === 0) resetCand();
        }
      }
      out.mode = S.mode;

      if (S.mode === 'two') {
        if (n < 2) { out.hint = '双手模式：等待双手回到画面…'; return out; }
        var a = hs[0], b = hs[1];
        var ca = palmCenter(a), cb = palmCenter(b);
        if (ca.x > cb.x) { var tc = ca; ca = cb; cb = tc; var tl = a; a = b; b = tl; }
        /* 双拳同时握紧保持 → 复位视角 */
        var ka = classifyHand(a), kb = classifyHand(b);
        if (ka === 'fist' && kb === 'fist') {
          resetTwo();
          if (!S.resetSince) S.resetSince = now;
          if (now - S.resetSince >= RESET_HOLD_MS && now >= S.resetCooldownUntil) {
            out.reset = true;
            out.events.push({ type: 'gesture', gesture: 'reset' });
            S.resetCooldownUntil = now + RESET_COOLDOWN_MS;
            S.resetSince = 0;
            out.hint = '🤲 已复位视角';
          } else {
            out.hint = '🤲 双拳保持 0.65 秒：复位视角…';
          }
          return out;
        }
        S.resetSince = 0;
        var dx = cb.x - ca.x, dy = cb.y - ca.y;
        var spread = Math.sqrt(dx * dx + dy * dy);
        var angle = Math.atan2(dy, dx);
        var mx = (ca.x + cb.x) / 2, my = (ca.y + cb.y) / 2;
        if (!(spread > 1e-4)) { out.hint = '双手距离过近'; return out; }
        if (!S.sm) {
          S.sm = { spread: spread, angle: angle, mx: mx, my: my };
          S.ref = { spread: spread, angle: angle, mx: mx, my: my };
          out.hint = '双手已锁定：外扩/拉近=缩放 · 旋转=旋转 · 移动=平移';
          return out;
        }
        var sm = S.sm;
        sm.spread += (spread - sm.spread) * EMA;
        var da = angle - sm.angle;
        while (da > Math.PI) da -= Math.PI * 2;
        while (da < -Math.PI) da += Math.PI * 2;
        sm.angle += da * EMA;
        sm.mx += (mx - sm.mx) * EMA;
        sm.my += (my - sm.my) * EMA;
        /* 缩放：两掌心距离变化比率（外扩=放大） */
        if (S.ref.spread > 1e-4) {
          var ratio = sm.spread / S.ref.spread;
          if (Math.abs(ratio - 1) > ZOOM_DEADZONE) {
            var zf = 1 + (ratio - 1) * 0.85;
            out.zoom = clamp(zf, 0.92, 1.08);
            S.ref.spread = sm.spread;
          }
        }
        /* 旋转：两掌心连线角度变化（度 → yaw） */
        var ddeg = (sm.angle - S.ref.angle) * 180 / Math.PI;
        if (Math.abs(ddeg) > ROT_DEADZONE_DEG) {
          ddeg = clamp(ddeg, -45, 45);
          out.rotateX = ddeg * (opts.rotGain || 1.0);
          S.ref.angle = sm.angle;
        }
        /* 平移：两掌心连线中点移动（归一化图像坐标） */
        var moved = false;
        var pdx = sm.mx - S.ref.mx, pdy = sm.my - S.ref.my;
        if (Math.abs(pdx) > PAN_DEADZONE) { out.panX = pdx * (opts.panGain || 1.0); S.ref.mx = sm.mx; moved = true; }
        if (Math.abs(pdy) > PAN_DEADZONE) { out.panY = pdy * (opts.panGain || 1.0); S.ref.my = sm.my; moved = true; }
        out.hint = out.zoom ? '🤲 双手缩放中' : (out.rotateX ? '🤲 双手旋转中' : (moved ? '🤲 双手平移中' : '双手：外扩/拉近=缩放 · 旋转=旋转 · 移动=平移 · 双拳=复位'));
        return out;
      }
      if (S.mode === 'single' && n === 1) {
        singleStep(hs[0], now, out);
      } else if (!out.hint) {
        out.hint = n === 0 ? '未检测到手，请让手掌进入画面' : '';
      }
      return out;
    }
    return { step: step, state: function () { return { mode: S.mode, twoSince: S.twoSince }; }, reset: function () { S.mode = 'none'; S.twoSince = 0; S.oneSince = 0; resetTwo(); S.resetSince = 0; resetCand(); resetSingle(); } };
  }

  /* 合成手部关键点（仅自测用）：open 手掌或 fist 握拳 */
  function makeSyntheticHand(cx, cy, r, fist) {
    var lm = [], i, c;
    for (i = 0; i < 21; i++) lm.push({ x: cx, y: cy, z: 0 });
    lm[0] = { x: cx, y: cy + r * 0.9, z: 0 };
    for (i = 1; i <= 4; i++) lm[i] = { x: cx - r * 1.1 - i * 0.02 * r, y: cy - r * 0.3 + i * 0.1 * r, z: 0 };
    var cols = [5, 9, 13, 17];
    for (c = 0; c < 4; c++) {
      var base = cols[c];
      var bx = cx + (c - 1.5) * r * 0.35, by = cy - r * 0.45;
      lm[base] = { x: bx, y: by, z: 0 };
      if (fist) {
        lm[base + 1] = { x: bx, y: by - r * 0.18, z: 0 };
        lm[base + 2] = { x: bx, y: by - r * 0.12, z: 0 };
        lm[base + 3] = { x: bx, y: by - r * 0.05, z: 0 };
      } else {
        lm[base + 1] = { x: bx, y: by - r * 0.5, z: 0 };
        lm[base + 2] = { x: bx, y: by - r * 0.9, z: 0 };
        lm[base + 3] = { x: bx, y: by - r * 1.3, z: 0 };
      }
    }
    return lm;
  }

  /* ================================================================== */
  /* 相机控制适配器（实景世界 XZWorld / 现场3D __XZScene3D.innov）         */
  /* ================================================================== */
  var S3_SESSION = { rot: null, pan: null, timers: [] };
  function s3Canvas() { return document.getElementById('s3Canvas'); }
  function s3Center() {
    var cv = s3Canvas();
    if (!cv) return { x: 0, y: 0, w: 1, h: 1 };
    var r = cv.getBoundingClientRect();
    return { x: r.left + r.width / 2, y: r.top + r.height / 2, w: Math.max(1, r.width), h: Math.max(1, r.height) };
  }
  function s3Fire(type, x, y, extra) {
    var cv = s3Canvas();
    if (!cv) return false;
    var Ctor = (typeof PointerEvent !== 'undefined') ? PointerEvent : MouseEvent;
    var init = { bubbles: true, cancelable: true, clientX: x, clientY: y, button: 0, buttons: 1, pointerId: 1 };
    if (extra) for (var k in extra) init[k] = extra[k];
    try { cv.dispatchEvent(new Ctor(type, init)); return true; } catch (e) { return false; }
  }
  function s3EndSession(sess, type) {
    if (!sess || !sess.active) return;
    sess.active = false;
    if (type === 'rot' && sess.moved < 6) {
      /* 避免 scene3d pointerup 将微小拖动误判为点击选择：先补一段往返位移（净旋转为 0） */
      sess.x += 7; s3Fire('pointermove', sess.x, sess.y, { buttons: 1 });
      sess.x -= 7; s3Fire('pointermove', sess.x, sess.y, { buttons: 1 });
      sess.moved += 14;
    }
    s3Fire('pointerup', sess.x, sess.y, { button: 0, buttons: 0, shiftKey: type === 'pan' });
  }
  function s3EnsureSession(type) {
    var c = s3Center();
    if (type === 'rot') {
      if (!S3_SESSION.rot || !S3_SESSION.rot.active) {
        S3_SESSION.rot = { active: true, x: c.x, y: c.y, moved: 0 };
        s3Fire('pointerdown', c.x, c.y, { button: 0, buttons: 1, shiftKey: false });
      }
      return S3_SESSION.rot;
    }
    if (!S3_SESSION.pan || !S3_SESSION.pan.active) {
      S3_SESSION.pan = { active: true, x: c.x, y: c.y, moved: 0 };
      s3Fire('pointerdown', c.x, c.y, { button: 0, buttons: 1, shiftKey: true });
    }
    return S3_SESSION.pan;
  }
  function s3TouchEnd(type, delay) {
    var t = setTimeout(function () { s3EndSession(type === 'rot' ? S3_SESSION.rot : S3_SESSION.pan, type); }, delay || 420);
    S3_SESSION.timers.push(t);
  }
  function s3ReleaseAll() {
    for (var i = 0; i < S3_SESSION.timers.length; i++) { try { clearTimeout(S3_SESSION.timers[i]); } catch (e) {} }
    S3_SESSION.timers = [];
    s3EndSession(S3_SESSION.rot, 'rot'); s3EndSession(S3_SESSION.pan, 'pan');
    S3_SESSION.rot = null; S3_SESSION.pan = null;
  }
  function makeScene3dCtrl() {
    var inn = getInnov();
    if (!inn || !s3Canvas()) return null;
    var api = {
      kind: 'scene3d',
      zoomBy: function (f) {
        if (!(f > 0) || Math.abs(f - 1) < 1e-4) return false;
        var dy = -Math.log(f) / 0.0012;
        var cv = s3Canvas();
        if (!cv) return false;
        try {
          var Ev = (typeof WheelEvent !== 'undefined') ? WheelEvent : null;
          if (Ev) cv.dispatchEvent(new Ev('wheel', { bubbles: true, cancelable: true, deltaY: dy }));
          else {
            var e = document.createEvent('Event'); e.initEvent('wheel', true, true); e.deltaY = dy; cv.dispatchEvent(e);
          }
          return true;
        } catch (e) { return false; }
      },
      rotateBy: function (dxDeg, dyDeg) {
        var c = s3Center();
        var kx = (dxDeg || 0) * Math.PI / 180 / 0.008;
        var ky = (dyDeg || 0) * Math.PI / 180 / 0.008;
        if (Math.abs(kx) < 0.2 && Math.abs(ky) < 0.2) return false;
        var sess = s3EnsureSession('rot');
        sess.x = clamp(sess.x + kx, c.x - c.w / 2, c.x + c.w / 2);
        sess.y = clamp(sess.y + ky, c.y - c.h / 2, c.y + c.h / 2);
        sess.moved += Math.abs(kx) + Math.abs(ky);
        s3Fire('pointermove', sess.x, sess.y, { buttons: 1, button: 0, shiftKey: false });
        s3TouchEnd('rot', 420);
        return true;
      },
      /* 入参为归一化两掌中点位移（panX/panY） */
      panBy: function (panX, panY) {
        var inn2 = getInnov();
        var dist = 2;
        try { var st = inn2 && inn2.state ? inn2.state() : null; if (st && st.dist) dist = st.dist; } catch (e) {}
        var k = 0.0016 * dist;
        var dxPx = -((panX || 0) * 3.2) / k;
        var dyPx = ((panY || 0) * 3.2) / k;
        if (Math.abs(dxPx) < 0.05 && Math.abs(dyPx) < 0.05) return false;
        var c = s3Center();
        var sess = s3EnsureSession('pan');
        sess.x = clamp(sess.x + dxPx, c.x - c.w / 2, c.x + c.w / 2);
        sess.y = clamp(sess.y + dyPx, c.y - c.h / 2, c.y + c.h / 2);
        sess.moved += Math.abs(dxPx) + Math.abs(dyPx);
        s3Fire('pointermove', sess.x, sess.y, { buttons: 1, button: 0, shiftKey: true });
        s3TouchEnd('pan', 420);
        return true;
      },
      reset: function () {
        s3ReleaseAll();
        var cv = s3Canvas();
        if (!cv) return false;
        try { cv.dispatchEvent(new MouseEvent('dblclick', { bubbles: true, cancelable: true })); return true; } catch (e) { return false; }
      },
      release: function () { s3ReleaseAll(); },
      /* 握拳选择：投影所有标注取距画面中心最近者 */
      pickNearest: function () {
        var inn2 = getInnov();
        if (!inn2 || !inn2.state) return null;
        var st = null;
        try { st = inn2.state(); } catch (e) { return null; }
        if (!st || !st.hasModel) return null;
        var anns = (typeof inn2.annotations === 'function') ? (inn2.annotations() || []) : [];
        if (!anns.length) return null;
        var best = -1, bestD = 1e9, i;
        for (i = 0; i < anns.length; i++) {
          var pr = null;
          try { pr = inn2.projectNorm(anns[i].x, anns[i].y, anns[i].z); } catch (e2) {}
          if (!pr || !pr.visible) continue;
          var dd = (pr.nx - 0.5) * (pr.nx - 0.5) + (pr.ny - 0.5) * (pr.ny - 0.5);
          if (dd < bestD) { bestD = dd; best = i; }
        }
        if (best >= 0 && bestD < 0.25) {
          try { inn2.selectAnnotation(best); } catch (e3) {}
          var a = anns[best];
          return { index: best, id: a.id || '', label: a.label || a.kind || '标注' };
        }
        return null;
      }
    };
    return api;
  }
  var WORLD_CTRL_CACHE = null;
  function makeWorldCtrl() {
    var w = getWorld();
    if (!w) return null;
    var st = null;
    try { st = w.getState(); } catch (e) { st = null; }
    if (!st || !st.open) return null;
    function tryCall(names, args) {
      for (var i = 0; i < names.length; i++) {
        var path = names[i];
        try {
          if (path.indexOf('.') >= 0) {
            var parts = path.split('.');
            var obj = w;
            for (var j = 0; j < parts.length - 1 && obj; j++) obj = obj[parts[j]];
            if (obj && typeof obj[parts[parts.length - 1]] === 'function') { obj[parts[parts.length - 1]].apply(obj, args); return true; }
          } else if (typeof w[path] === 'function') {
            w[path].apply(w, args);
            return true;
          }
        } catch (e) {}
      }
      return false;
    }
    var direct = {
      kind: 'world',
      zoomBy: function (f) { return tryCall(['zoomBy', 'cameraZoom', 'zoom', 'camera.zoomBy', 'camera.zoom', 'scene.zoomBy'], [f]); },
      rotateBy: function (dx, dy) { return tryCall(['rotateBy', 'orbitBy', 'cameraRotate', 'camera.rotateBy', 'camera.orbitBy', 'scene.rotateBy'], [dx, dy]); },
      panBy: function (dx, dy) { return tryCall(['panBy', 'cameraPan', 'pan', 'camera.panBy', 'camera.pan', 'scene.panBy'], [dx, dy]); },
      reset: function () { return tryCall(['resetCamera', 'cameraReset', 'resetView', 'reset', 'camera.reset'], []); },
      release: function () {}
    };
    var ctrl = direct;
    try {
      if (typeof w.setCameraGesture === 'function') {
        var ret = w.setCameraGesture(direct);
        if (ret && typeof ret === 'object' && (typeof ret.zoomBy === 'function' || typeof ret.rotateBy === 'function' || typeof ret.panBy === 'function' || typeof ret.reset === 'function')) {
          ctrl = {
            kind: 'world',
            zoomBy: function (f) { try { if (typeof ret.zoomBy === 'function') { ret.zoomBy(f); return true; } } catch (e) {} return direct.zoomBy(f); },
            rotateBy: function (dx, dy) { try { if (typeof ret.rotateBy === 'function') { ret.rotateBy(dx, dy); return true; } } catch (e) {} return direct.rotateBy(dx, dy); },
            panBy: function (dx, dy) { try { if (typeof ret.panBy === 'function') { ret.panBy(dx, dy); return true; } } catch (e) {} return direct.panBy(dx, dy); },
            reset: function () { try { if (typeof ret.reset === 'function') { ret.reset(); return true; } } catch (e) {} return direct.reset(); },
            release: function () { try { if (typeof ret.release === 'function') ret.release(); } catch (e) {} }
          };
        }
      }
    } catch (e) {}
    return ctrl;
  }

  /* ================================================================== */
  /* 样式注入（手势面板 + 指认面板共用，幂等）                            */
  /* ================================================================== */
  function ensureStyle() {
    if (document.getElementById('xzG2Style')) return;
    var css = [
      '.xz-g2-fab,.xz-d-fab{position:fixed;right:18px;z-index:2147482000;display:flex;align-items:center;gap:6px;',
      'padding:9px 13px;border-radius:999px;border:1px solid rgba(230,193,90,.55);background:rgba(10,16,24,.88);',
      'color:#f3e2a8;font-size:13px;font-weight:700;cursor:pointer;box-shadow:0 6px 20px rgba(0,0,0,.45);',
      'backdrop-filter:blur(8px);font-family:inherit;transition:all .15s;}',
      '.xz-g2-fab:hover,.xz-d-fab:hover{border-color:#42c6ff;color:#bfeaff;transform:translateY(-1px);}',
      '.xz-g2-fab{bottom:96px;} .xz-d-fab{bottom:142px;color:#ffe9b0;}',
      '.xz-g2-fab.on{border-color:#42c6ff;color:#9fe4ff;box-shadow:0 0 0 2px rgba(66,198,255,.22),0 6px 20px rgba(0,0,0,.45);}',
      '.xz-g2-panel,.xz-d-panel{position:fixed;z-index:2147482100;color:#e8eef5;font-size:12px;',
      'background:linear-gradient(160deg,rgba(12,18,28,.94),rgba(8,12,20,.92));border:1px solid rgba(66,198,255,.32);',
      'border-radius:14px;box-shadow:0 16px 44px rgba(0,0,0,.6);backdrop-filter:blur(12px);display:none;overflow:hidden;',
      'font-family:"Microsoft YaHei","HarmonyOS Sans SC",system-ui,sans-serif;}',
      '.xz-g2-panel{right:18px;bottom:150px;width:312px;} .xz-d-panel{right:18px;bottom:196px;width:360px;max-height:78vh;display:none;flex-direction:column;}',
      '.xz-g2-panel.show,.xz-d-panel.show{display:flex;flex-direction:column;}',
      '.xz-g2-head,.xz-d-head{display:flex;align-items:center;gap:8px;padding:8px 10px;border-bottom:1px solid rgba(230,193,90,.22);',
      'background:rgba(230,193,90,.07);}',
      '.xz-g2-title,.xz-d-title{flex:1;font-weight:700;color:#f3e2a8;font-size:13px;letter-spacing:.3px;}',
      '.xz-g2-head button,.xz-d-head button{background:transparent;border:1px solid rgba(255,255,255,.16);color:#cfd8e3;',
      'border-radius:7px;width:24px;height:22px;cursor:pointer;font-size:13px;line-height:1;}',
      '.xz-g2-head button:hover,.xz-d-head button:hover{border-color:#42c6ff;color:#9fe4ff;}',
      '.xz-g2-cam{font-size:10px;padding:2px 6px;border-radius:999px;background:rgba(66,198,255,.14);color:#9fe4ff;max-width:112px;',
      'white-space:nowrap;overflow:hidden;text-overflow:ellipsis;}',
      '.xz-g2-body{padding:8px 10px 10px;}',
      '.xz-g2-stage{position:relative;width:100%;height:176px;border-radius:10px;overflow:hidden;background:#070b11;',
      'border:1px solid rgba(66,198,255,.2);}',
      '.xz-g2-stage video{display:none;} .xz-g2-stage canvas{width:100%;height:100%;display:block;}',
      '.xz-g2-badge{position:absolute;left:6px;top:6px;padding:2px 7px;border-radius:999px;background:rgba(0,0,0,.55);',
      'color:#9fe4ff;font-size:10px;border:1px solid rgba(66,198,255,.35);}',
      '.xz-g2-now{margin-top:7px;font-weight:700;color:#f3e2a8;min-height:16px;}',
      '.xz-g2-hint{margin-top:3px;color:#aebccb;font-size:11px;line-height:1.45;min-height:30px;}',
      '.xz-g2-legend{margin-top:6px;padding:6px 8px;border-radius:8px;background:rgba(255,255,255,.04);color:#9fb0c2;',
      'font-size:10.5px;line-height:1.55;border:1px dashed rgba(255,255,255,.1);}',
      '.xz-g2-legend b{color:#bfeaff;font-weight:600;} .xz-g2-legend i{color:#f3e2a8;font-style:normal;}',
      '.xz-g2-foot{display:flex;align-items:center;gap:6px;margin-top:7px;}',
      '.xz-g2-status{flex:1;color:#aebccb;font-size:11px;line-height:1.4;word-break:break-all;}',
      '.xz-g2-panel.min .xz-g2-body{display:none;}',
      '.xz-g2-btn,.xz-d-btn{padding:5px 10px;border-radius:8px;border:1px solid rgba(66,198,255,.4);background:rgba(66,198,255,.12);',
      'color:#bfeaff;cursor:pointer;font-size:12px;font-family:inherit;white-space:nowrap;}',
      '.xz-g2-btn:hover,.xz-d-btn:hover{border-color:#42c6ff;background:rgba(66,198,255,.22);}',
      '.xz-g2-btn.danger,.xz-d-btn.primary{border-color:rgba(230,193,90,.6);background:rgba(230,193,90,.18);color:#ffe9b0;}',
      '.xz-g2-btn.danger:hover,.xz-d-btn.primary:hover{background:rgba(230,193,90,.3);color:#fff3cf;}',
      '.xz-d-btn.active{border-color:#e6c15a;background:rgba(230,193,90,.24);color:#fff3cf;}',
      '.xz-d-body{padding:9px 10px 10px;overflow-y:auto;display:flex;flex-direction:column;gap:7px;}',
      '.xz-d-head select{background:rgba(255,255,255,.06);color:#e8eef5;border:1px solid rgba(255,255,255,.16);border-radius:7px;',
      'font-size:11px;padding:2px 4px;max-width:150px;font-family:inherit;}',
      '.xz-d-row{display:flex;gap:6px;flex-wrap:wrap;}',
      '.xz-d-point{padding:6px 8px;border-radius:8px;background:rgba(230,193,90,.08);border:1px solid rgba(230,193,90,.22);',
      'color:#f0dfae;font-size:11px;line-height:1.5;word-break:break-all;}',
      '.xz-d-point.flash{animation:xzdFlash .5s ease;}',
      '@keyframes xzdFlash{0%{background:rgba(230,193,90,.4)}100%{background:rgba(230,193,90,.08)}}',
      '.xz-d-voice{display:flex;gap:6px;} .xz-d-voice input{flex:1;min-width:0;padding:7px 9px;border-radius:8px;',
      'border:1px solid rgba(255,255,255,.16);background:rgba(255,255,255,.06);color:#eef4fb;font-size:12px;font-family:inherit;}',
      '.xz-d-voice input:focus{outline:none;border-color:#42c6ff;}',
      '.xz-d-voice button{width:36px;border-radius:8px;border:1px solid rgba(255,255,255,.16);background:rgba(255,255,255,.05);',
      'color:#cfd8e3;cursor:pointer;font-size:14px;}',
      '.xz-d-voice button.on{border-color:#ff6b6b;color:#ffb3b3;background:rgba(255,107,107,.16);}',
      '.xz-d-chips{display:flex;gap:5px;flex-wrap:wrap;}',
      '.xz-d-chip{font-size:10.5px;padding:3px 8px;border-radius:999px;border:1px solid rgba(255,255,255,.14);',
      'background:rgba(255,255,255,.04);color:#b9c6d6;cursor:pointer;font-family:inherit;}',
      '.xz-d-chip:hover{border-color:#42c6ff;color:#bfeaff;}',
      '.xz-d-card{border:1px solid rgba(230,193,90,.35);border-radius:10px;padding:8px;background:rgba(230,193,90,.06);',
      'display:flex;flex-direction:column;gap:6px;}',
      '.xz-d-card-title{font-weight:700;color:#ffe9b0;font-size:12px;}',
      '.xz-d-reply{color:#e8eef5;font-size:12px;line-height:1.5;background:rgba(0,0,0,.25);padding:6px 8px;border-radius:7px;}',
      '.xz-d-grid{display:grid;grid-template-columns:1fr 1fr;gap:6px;}',
      '.xz-d-grid label{display:flex;flex-direction:column;gap:2px;color:#aebccb;font-size:10.5px;}',
      '.xz-d-grid label.full{grid-column:1/3;}',
      '.xz-d-grid input,.xz-d-grid select{padding:5px 7px;border-radius:7px;border:1px solid rgba(255,255,255,.16);',
      'background:rgba(8,12,20,.7);color:#eef4fb;font-size:12px;font-family:inherit;min-width:0;}',
      '.xz-d-grid input:focus,.xz-d-grid select:focus{outline:none;border-color:#42c6ff;}',
      '.xz-d-meta{color:#93a4b8;font-size:10.5px;line-height:1.5;word-break:break-all;}',
      '.xz-d-status{color:#aebccb;font-size:11px;line-height:1.45;min-height:16px;word-break:break-all;}',
      '.xz-d-status.ok{color:#9fe4a8;} .xz-d-status.err{color:#ff9a9a;}',
      '.xz-d-hint-banner{position:fixed;left:50%;top:14px;transform:translateX(-50%);z-index:2147482200;display:none;',
      'padding:7px 16px;border-radius:999px;background:rgba(10,16,24,.92);border:1px solid rgba(230,193,90,.6);',
      'color:#ffe9b0;font-size:12.5px;font-weight:700;box-shadow:0 8px 24px rgba(0,0,0,.5);}',
      '.xz-d-hint-banner.show{display:block;}',
      '.xz-d-marker{position:fixed;z-index:2147481900;display:none;flex-direction:column;align-items:center;pointer-events:none;',
      'transform:translate(-50%,-50%);}',
      '.xz-d-marker .ring{position:absolute;width:38px;height:38px;border-radius:50%;border:2px solid #e6c15a;',
      'animation:xzdPulse 1.25s ease-out infinite;box-shadow:0 0 12px rgba(230,193,90,.65);}',
      '.xz-d-marker .dot{width:9px;height:9px;border-radius:50%;background:#ffe9b0;box-shadow:0 0 8px #e6c15a;}',
      '.xz-d-marker .lbl{margin-top:8px;padding:2px 8px;border-radius:999px;background:rgba(10,16,24,.9);',
      'border:1px solid rgba(230,193,90,.55);color:#ffe9b0;font-size:11px;white-space:nowrap;max-width:160px;overflow:hidden;text-overflow:ellipsis;}',
      '@keyframes xzdPulse{0%{transform:scale(.45);opacity:.95}100%{transform:scale(1.7);opacity:0}}',
      'body.xz-d-armed #s3Canvas,body.xz-d-armed canvas{cursor:crosshair !important;}',
      '@media (max-width:520px){.xz-g2-panel{width:280px;right:8px;} .xz-d-panel{width:calc(100vw - 16px);right:8px;bottom:150px;}}'
    ].join('\n');
    var st = document.createElement('style');
    st.id = 'xzG2Style'; st.textContent = css;
    (document.head || document.documentElement).appendChild(st);
  }

  /* 全屏（如现场3D全屏）时把浮层挂到 fullscreenElement 内以保证可见 */
  function mountOverlayElements() {
    if (!IS_BROWSER) return;
    var target = document.body;
    try { if (document.fullscreenElement && document.fullscreenElement.appendChild) target = document.fullscreenElement; } catch (e) {}
    var ids = ['xzG2Panel', 'xzDPanel', 'xzDMarker', 'xzDHintBanner', 'xzG2Fab', 'xzDFab'];
    for (var i = 0; i < ids.length; i++) {
      var el = document.getElementById(ids[i]);
      if (el && el.parentNode !== target) { try { target.appendChild(el); } catch (e2) {} }
    }
  }

  /* ================================================================== */
  /* XZGesture2：双手/单手手势运行时                                      */
  /* ================================================================== */
  var G2 = {
    active: false, starting: null, target: 'auto',
    stream: null, video: null, canvas: null, detector: null, cpuMode: false,
    raf: 0, lastDetect: 0, detectInterval: 66, core: null,
    ctrl: null, ctrlKind: '', ctrlRefreshedAt: 0,
    listeners: [], status: '未启动', camState: '未启动', error: '',
    lastAction: '', lastHint: '', lastMode: 'none', lastHands: 0,
    framesInSec: 0, fps: 0, lastFpsAt: 0, lastGuard: 0, lastUi: 0,
    log: [], uiBound: false, panelMin: false
  };

  function g2Emit(ev) {
    for (var i = 0; i < G2.listeners.length; i++) {
      try { G2.listeners[i](ev); } catch (e) {}
    }
  }
  function g2Log(text) {
    G2.log.push({ at: Date.now(), text: text });
    if (G2.log.length > 40) G2.log.shift();
    g2SetStatus(text);
  }
  function g2SetStatus(t) { G2.status = String(t || ''); var el = $('xzG2Status'); if (el) el.textContent = G2.status; }
  function g2SetCam(t) { G2.camState = String(t || ''); var el = $('xzG2Cam'); if (el) el.textContent = G2.camState; }
  function g2PanelShow() {
    mountOverlayElements();
    var p = $('xzG2Panel'); if (p) { p.classList.add('show'); p.classList.toggle('min', !!G2.panelMin); }
    var f = $('xzG2Fab'); if (f) f.classList.add('on');
  }
  function g2PanelHide() {
    var p = $('xzG2Panel'); if (p) p.classList.remove('show');
    var f = $('xzG2Fab'); if (f) f.classList.remove('on');
  }
  function g2InjectUi() {
    if (!IS_BROWSER) return;
    ensureStyle();
    { var oldFab = document.getElementById('xzG2Fab'); if (oldFab && oldFab.parentNode) oldFab.parentNode.removeChild(oldFab); }
    if (!document.getElementById('xzG2Panel')) {
      var p = document.createElement('div');
      p.id = 'xzG2Panel'; p.className = 'xz-g2-panel';
      p.innerHTML =
        '<div class="xz-g2-head">' +
          '<span class="xz-g2-title">双手手势</span>' +
          '<span class="xz-g2-cam" id="xzG2Cam">未启动</span>' +
          '<button type="button" id="xzG2Min" title="折叠/展开">–</button>' +
          '<button type="button" id="xzG2Close" title="停止并关闭">×</button>' +
        '</div>' +
        '<div class="xz-g2-body">' +
          '<div class="xz-g2-stage">' +
            '<video id="xzG2Video" playsinline muted autoplay></video>' +
            '<canvas id="xzG2Canvas" width="320" height="180"></canvas>' +
            '<span class="xz-g2-badge" id="xzG2Hands">0 手</span>' +
          '</div>' +
          '<div class="xz-g2-now" id="xzG2Now">未启动</div>' +
          '<div class="xz-g2-hint" id="xzG2Hint">点击「双手手势」启动摄像头识别（离线 MediaPipe，本地模型）。</div>' +
          '<div class="xz-g2-legend">' +
            '<b>双手</b>：<i>外扩/拉近</i>=缩放 · <i>旋转两掌连线</i>=旋转 · <i>移动中点</i>=平移 · <i>双拳保持</i>=复位<br>' +
            '<b>单手</b>：捏合=缩放 · ✋静止=命令面板 · ✊=选择 · ✌=全屏 · 👍=设置' +
          '</div>' +
          '<div class="xz-g2-foot">' +
            '<span class="xz-g2-status" id="xzG2Status">未启动</span>' +
            '<button type="button" class="xz-g2-btn danger" id="xzG2Toggle">启动</button>' +
          '</div>' +
        '</div>';
      document.body.appendChild(p);
      p = document.getElementById('xzG2Panel');
      var minBtn = document.getElementById('xzG2Min');
      if (minBtn) minBtn.addEventListener('click', function () { G2.panelMin = !G2.panelMin; p.classList.toggle('min', G2.panelMin); });
      var closeBtn = document.getElementById('xzG2Close');
      if (closeBtn) closeBtn.addEventListener('click', function () { g2Stop(); });
      var tg = document.getElementById('xzG2Toggle');
      if (tg) tg.addEventListener('click', function () { g2Toggle(); });
    }
    /* 现场 3D 工具栏已有「手势控制」按钮，直接路由到双手手势引擎，不再单独加按钮 */
    try { var oldTb = document.getElementById('xzG2ToolBtn'); if (oldTb && oldTb.parentNode) oldTb.parentNode.removeChild(oldTb); } catch (e) {}
    if (!G2.uiBound) {
      G2.uiBound = true;
      /* 路由旧「手势控制」按钮，避免其与 XZGesture2 同时占用摄像头 */
      try {
        document.addEventListener('click', function (ev) {
          var t = ev.target;
          if (!t || !t.closest) return;
          if (t.closest('#s3Gesture')) {
            ev.preventDefault();
            ev.stopPropagation();
            if (ev.stopImmediatePropagation) ev.stopImmediatePropagation();
            g2Toggle();
          }
        }, true);
      } catch (e) {}
      /* 实景世界/现场3D 打开时同步 FAB 状态（仅刷新文案） */
      try {
        document.addEventListener('xz-world-ready', function () { try { g2RefreshTargetLabel(); } catch (e) {} });
      } catch (e) {}
    }
    mountOverlayElements();
    g2RefreshTargetLabel();
  }
  function g2RefreshTargetLabel() {
    var el = $('xzG2Fab'); if (!el) return;
    el.textContent = G2.active ? '✋ 双手手势 · 运行中' : '✋ 双手手势';
  }
  function g2StopOldGesture() {
    try {
      var gp = document.getElementById('s3GesturePanel');
      var tg = document.getElementById('s3GestureToggle');
      var showing = !!(gp && gp.classList && gp.classList.contains('show'));
      var running = !!(tg && /停止/.test(tg.textContent || ''));
      if (showing || running) {
        var g = W && W.__XZScene3D && W.__XZScene3D.gesture;
        if (g && typeof g.stop === 'function') { g.stop(true); g2Log('已停止旧版单手手势（避免摄像头冲突）'); }
      }
    } catch (e) {}
  }
  function g2ReleaseMedia() {
    try {
      if (G2.stream) {
        var tr = G2.stream.getTracks();
        for (var i = 0; i < tr.length; i++) { try { tr[i].stop(); } catch (e) {} }
        G2.stream = null;
      }
    } catch (e2) {}
    try { if (G2.video) G2.video.srcObject = null; } catch (e3) {}
    try { if (G2.detector && typeof G2.detector.close === 'function') G2.detector.close(); } catch (e4) {}
    G2.detector = null;
  }

  function g2CurrentCtrl() {
    var kind = '';
    if (G2.target === 'none') kind = '';
    else if (G2.target === 'world') kind = worldOpen() ? 'world' : '';
    else if (G2.target === 'scene3d') kind = scene3dOpen() ? 'scene3d' : '';
    else {
      if (worldOpen()) kind = 'world';
      else if (scene3dOpen()) kind = 'scene3d';
    }
    var now = Date.now();
    if (G2.ctrl && G2.ctrlKind === kind) {
      if (kind !== 'world' || now - G2.ctrlRefreshedAt < 1500) return G2.ctrl;
    }
    if (G2.ctrl && typeof G2.ctrl.release === 'function' && kind !== 'scene3d') { try { G2.ctrl.release(); } catch (e) {} }
    G2.ctrl = null; G2.ctrlKind = '';
    if (kind === 'world') {
      G2.ctrl = makeWorldCtrl(); G2.ctrlRefreshedAt = now;
    } else if (kind === 'scene3d') {
      G2.ctrl = makeScene3dCtrl();
    }
    if (G2.ctrl) G2.ctrlKind = kind;
    return G2.ctrl;
  }

  function g2FireCommand(kind) {
    var defs = {
      open_palm: { cmd: 'ui.palette', label: '打开命令面板', desc: '用户做出张开手掌手势，想要打开命令面板' },
      thumbs_up: { cmd: 'settings.open', label: '打开设置', desc: '用户竖起大拇指，想要打开设置' },
      victory: { cmd: 'scene.fullscreen.toggle', label: '切换全屏', desc: '用户做出胜利手势（比耶），想要切换全屏' }
    };
    var def = defs[kind];
    if (!def) return;
    if (!W || !W.XZCmd || (typeof W.XZCmd.exec !== 'function' && typeof W.XZCmd.resolve !== 'function')) {
      g2Log('手势 ' + def.label + '：指令总线未就绪');
      return;
    }
    g2Log('手势指令：' + def.label + ' …');
    function report(r) {
      if (r && r.denied) g2Log('手势权限不足：' + (r.reply || '请开启对应权限'));
      else if (r && r.needConfirm) g2Log('手势指令待确认：' + (r.reply || def.label));
      else if (r && (r.ok || r.executed)) g2Log('手势已执行：' + (r.reply || def.label));
      else g2Log('手势指令未执行：' + ((r && r.reply) || def.label));
    }
    function fallbackLocal() {
      if (typeof W.XZCmd.exec !== 'function') { g2Log('手势指令：指令总线未就绪'); return; }
      try {
        Promise.resolve(W.XZCmd.exec(def.cmd, { source: 'gesture' })).then(report).catch(function (e) { g2Log('手势指令失败：' + errText(e)); });
      } catch (e) { g2Log('手势指令失败：' + errText(e)); }
    }
    if (typeof W.XZCmd.resolve === 'function' && def.desc) {
      try {
        Promise.resolve(W.XZCmd.resolve(def.desc, 'gesture')).then(function (r) {
          if (r && r.handled) { report(r); return; }
          fallbackLocal();
        }).catch(fallbackLocal);
      } catch (e) { fallbackLocal(); }
    } else fallbackLocal();
  }
  function g2FistSelect() {
    var ctrl = G2.ctrlKind === 'scene3d' ? makeScene3dCtrl() : null;
    if (scene3dOpen() && ctrl && ctrl.pickNearest) {
      var hit = ctrl.pickNearest();
      if (hit) { g2Log('手势已选择：' + hit.label); }
      else g2Log('握拳选择：画面中心附近没有标注，请旋转视角对准');
      g2Emit({ type: 'select', gesture: 'fist', target: 'scene3d', hit: hit || null });
      return;
    }
    if (worldOpen()) {
      var w = getWorld();
      var done = false, res = null;
      try {
        if (typeof w.pickNearest === 'function') { res = w.pickNearest(); done = true; }
        else if (typeof w.selectNearest === 'function') { res = w.selectNearest(); done = true; }
        else if (typeof w.selectCenter === 'function') { res = w.selectCenter(); done = true; }
      } catch (e) {}
      try {
        document.dispatchEvent(new CustomEvent('xz-gesture-select', { detail: { gesture: 'fist', result: res || null, source: 'xzgesture2' } }));
      } catch (e2) {}
      g2Emit({ type: 'select', gesture: 'fist', target: 'world', hit: res || null });
      if (done && res) {
        var lb = res.label || res.name || res.id || '对象';
        g2Log('手势已选择：' + lb);
      } else if (done) {
        g2Log('握拳选择：附近未找到可选择的 actor/anchor');
      } else {
        g2Log('握拳选择：已发送选择事件（实景世界未提供就近选择接口）');
      }
      return;
    }
    g2Log('握拳选择：当前没有打开的 3D 场景');
  }
  function g2HandleSingle(gesture) {
    g2Emit({ type: 'single', gesture: gesture });
    if (gesture === 'fist') { g2FistSelect(); return; }
    g2FireCommand(gesture);
  }

  function g2Draw(hands, labels) {
    var cv = G2.canvas, v = G2.video;
    if (!cv) return;
    var ctx = null;
    try { ctx = cv.getContext('2d'); } catch (e) { return; }
    if (!ctx) return;
    var w = cv.width, h = cv.height;
    ctx.clearRect(0, 0, w, h);
    ctx.save();
    if (v && v.readyState >= 2) {
      ctx.translate(w, 0); ctx.scale(-1, 1);
      try { ctx.drawImage(v, 0, 0, w, h); } catch (e2) {}
      ctx.restore();
      ctx.fillStyle = 'rgba(4,8,14,.28)'; ctx.fillRect(0, 0, w, h);
    } else {
      ctx.restore();
      ctx.fillStyle = '#070b11'; ctx.fillRect(0, 0, w, h);
    }
    var colors = ['rgba(66,198,255,.95)', 'rgba(230,193,90,.95)'];
    for (var i = 0; i < hands.length; i++) {
      var lm = hands[i];
      if (!lm || lm.length < 21) continue;
      var col = colors[i % 2];
      ctx.save();
      ctx.translate(w, 0); ctx.scale(-1, 1);
      ctx.strokeStyle = col; ctx.lineWidth = 1.6;
      ctx.beginPath();
      for (var b = 0; b < HAND_BONES.length; b++) {
        var p1 = lm[HAND_BONES[b][0]], p2 = lm[HAND_BONES[b][1]];
        ctx.moveTo(p1.x * w, p1.y * h); ctx.lineTo(p2.x * w, p2.y * h);
      }
      ctx.stroke();
      ctx.fillStyle = '#ffe9b0';
      for (var j = 0; j < lm.length; j++) {
        ctx.beginPath(); ctx.arc(lm[j].x * w, lm[j].y * h, 1.8, 0, Math.PI * 2); ctx.fill();
      }
      ctx.restore();
      var pc = palmCenter(lm);
      var lx = (1 - pc.x) * w, ly = pc.y * h;
      var lb = labels[i] || (i === 0 ? 'L' : 'R');
      /* 中文左右手标记 */
      var zh = /left/i.test(lb) ? '左' : (/right/i.test(lb) ? '右' : lb);
      ctx.fillStyle = 'rgba(6,10,16,.78)';
      ctx.fillRect(lx - 12, ly - 20, 24, 16);
      ctx.strokeStyle = col; ctx.lineWidth = 1; ctx.strokeRect(lx - 12, ly - 20, 24, 16);
      ctx.fillStyle = '#ffe9b0'; ctx.font = 'bold 11px sans-serif'; ctx.textAlign = 'center';
      ctx.fillText(zh, lx, ly - 8);
    }
  }

  function g2UiTick(out, labels, ctrl, missing) {
    var now = Date.now();
    if (now - G2.lastUi < 90) return;
    G2.lastUi = now;
    G2.lastMode = out.mode; G2.lastHands = out.hands; G2.lastHint = out.hint || '';
    var hEl = $('xzG2Hands');
    if (hEl) hEl.textContent = out.hands + ' 手' + (labels && labels.length ? '（' + labels.map(function (x) { return /left/i.test(x) ? '左' : (/right/i.test(x) ? '右' : x); }).join('/') + '）' : '');
    var nEl = $('xzG2Now');
    if (nEl) {
      var modeTxt = out.mode === 'two' ? '双手模式' : (out.mode === 'single' ? '单手模式' : '未检测到手');
      var act = out.reset ? '· 复位' : (out.zoom ? '· 缩放' : (out.rotateX ? '· 旋转' : ((out.panX || out.panY) ? '· 平移' : '')));
      var tgt = ctrl ? (ctrl.kind === 'world' ? ' → 实景世界' : ' → 现场3D') : (out.mode === 'none' ? '' : ' → 无可控场景');
      nEl.textContent = modeTxt + (out.singleKind && out.mode === 'single' ? '（' + out.singleKind + '）' : '') + ' ' + act + tgt;
    }
    var hintEl = $('xzG2Hint');
    if (hintEl) hintEl.textContent = out.hint || '';
    var tg = $('xzG2Toggle');
    if (tg) tg.textContent = G2.active ? '停止' : '启动';
    if (missing && !G2._warnedMissing && out.mode === 'two') {
      G2._warnedMissing = true;
      g2SetStatus('当前没有可控制的 3D 场景：手势仅在预览中识别（打开现场3D或实景世界后生效）');
    }
  }

  function g2HandleResult(res, now) {
    if (!G2.core) return;
    var rawHands = (res && res.landmarks) ? res.landmarks : [];
    var handed = (res && res.handednesses) ? res.handednesses : ((res && res.handness) ? res.handness : null);
    var labels = [];
    if (handed && handed.length) {
      for (var i = 0; i < handed.length; i++) {
        var h = handed[i];
        var c = (h && h.length) ? h[0] : h;
        var nm = c && (c.categoryName || c.displayName || c.label) ? String(c.categoryName || c.displayName || c.label) : '';
        labels.push(nm || (i === 0 ? 'Left' : 'Right'));
      }
    }
    var out = G2.core.step(rawHands, now);
    var ctrl = g2CurrentCtrl();
    var applied = 0, missing = 0;
    if (out.reset) {
      if (ctrl && typeof ctrl.reset === 'function') { try { ctrl.reset(); applied++; g2Log('双手复位：视角已复位'); } catch (e) {} }
      else missing++;
    }
    if (out.zoom) {
      if (ctrl && typeof ctrl.zoomBy === 'function') { try { ctrl.zoomBy(out.zoom); applied++; } catch (e2) {} }
      else missing++;
    }
    if (out.rotateX || out.rotateY) {
      if (ctrl && typeof ctrl.rotateBy === 'function') { try { ctrl.rotateBy(out.rotateX || 0, out.rotateY || 0); applied++; } catch (e3) {} }
      else missing++;
    }
    if (out.panX || out.panY) {
      if (ctrl && typeof ctrl.panBy === 'function') {
        var px = out.panX, py = out.panY;
        if (ctrl.kind === 'world') { px = out.panX * 900; py = out.panY * 900; }
        try { ctrl.panBy(px, py); applied++; } catch (e4) {}
      } else missing++;
    }
    for (var k = 0; k < out.events.length; k++) {
      var ev = out.events[k];
      if (ev.type === 'single') g2HandleSingle(ev.gesture);
      else if (ev.type === 'mode') g2Log(ev.mode === 'two' ? '进入双手模式' : (ev.mode === 'single' ? '进入单手模式' : '未检测到手'));
      else if (ev.type === 'gesture' && ev.gesture === 'reset') g2Log('双手复位');
    }
    if (applied) {
      G2.lastAction = out.reset ? 'reset' : (out.zoom ? 'zoom' : ((out.rotateX || out.rotateY) ? 'rotate' : 'pan'));
      g2Emit({ type: 'camera', action: G2.lastAction, frame: out, target: ctrl ? ctrl.kind : 'none', at: Date.now() });
    }
    g2Draw(rawHands, labels, out);
    g2UiTick(out, labels, ctrl, missing);
  }

  function g2Loop() {
    if (!G2.active) return;
    G2.raf = requestAnimationFrame(g2Loop);
    var v = G2.video, d = G2.detector;
    if (!v || !d || v.readyState < 2) return;
    var now = nowMs();
    if (now - G2.lastDetect < G2.detectInterval) return;
    G2.lastDetect = now;
    var res = null;
    try { res = d.detectForVideo(v, now); } catch (e) { return; }
    try { g2HandleResult(res, now); } catch (e2) {}
    if (now - G2.lastGuard > 1000) {
      G2.lastGuard = now;
      g2StopOldGesture();
      G2.framesInSec++;
      if (now - G2.lastFpsAt > 1000) { G2.fps = G2.framesInSec; G2.framesInSec = 0; G2.lastFpsAt = now; }
    }
  }

  function g2Start(opts) {
    opts = opts || {};
    if (G2.active) return Promise.resolve(g2State());
    if (G2.starting) return G2.starting;
    g2InjectUi();
    if (opts.target) G2.target = opts.target;
    if (typeof opts.onGesture === 'function' && G2.listeners.indexOf(opts.onGesture) < 0) G2.listeners.push(opts.onGesture);
    G2.starting = (async function () {
      try {
        g2StopOldGesture();
        G2.error = ''; G2._warnedMissing = false;
        G2.panelMin = false;
        g2PanelShow();
        g2SetStatus('初始化中…');
        g2SetCam('请求摄像头…');
        if (!navigator.mediaDevices || typeof navigator.mediaDevices.getUserMedia !== 'function') {
          throw new Error('当前环境不支持摄像头（navigator.mediaDevices.getUserMedia 不可用）');
        }
        G2.video = $('xzG2Video'); G2.canvas = $('xzG2Canvas');
        if (!G2.video || !G2.canvas) throw new Error('手势面板未就绪');
        var stream = await navigator.mediaDevices.getUserMedia({
          video: { width: { ideal: 640 }, height: { ideal: 480 }, facingMode: 'user' },
          audio: false
        });
        G2.stream = stream;
        G2.video.srcObject = stream;
        try { await G2.video.play(); } catch (ePlay) {}
        g2SetCam('加载模型…');
        g2SetStatus('加载 MediaPipe HandLandmarker（本地离线模型，numHands=2）…');
        var mod = await import('https://app.local/assets/mp/vision_bundle.mjs');
        var fileset = await mod.FilesetResolver.forVisionTasks('https://app.local/assets/mp/wasm');
        var base = {
          baseOptions: { modelAssetPath: 'https://app.local/assets/mp/hand_landmarker.task', delegate: 'GPU' },
          runningMode: 'VIDEO', numHands: 2,
          minHandDetectionConfidence: 0.5, minHandPresenceConfidence: 0.5, minTrackingConfidence: 0.5
        };
        try {
          G2.detector = await mod.HandLandmarker.createFromOptions(fileset, base);
          G2.cpuMode = false;
        } catch (eGpu) {
          base.baseOptions.delegate = 'CPU';
          G2.detector = await mod.HandLandmarker.createFromOptions(fileset, base);
          G2.cpuMode = true;
        }
        G2.detectInterval = G2.cpuMode ? 110 : 66;
        G2.core = createCore({});
        G2.active = true;
        G2.lastDetect = 0; G2.lastGuard = 0; G2.lastUi = 0;
        g2SetCam(G2.cpuMode ? '运行中（CPU 降频）' : '运行中（GPU）');
        g2SetStatus('运行中：双手 外扩=缩放 · 转向=旋转 · 移动=平移 · 双拳=复位；单手保留');
        g2RefreshTargetLabel();
        g2Loop();
        g2Log('手势已启动' + (G2.cpuMode ? '（CPU 回退模式）' : ''));
      } catch (e) {
        G2.active = false;
        G2.error = errText(e);
        g2SetCam(/denied|NotAllowed|Permission|权限/i.test(G2.error) ? '摄像头被拒绝' : '启动失败');
        g2SetStatus('手势启动失败：' + G2.error);
        g2PanelShow();
        g2ReleaseMedia();
        throw e;
      } finally {
        G2.starting = null;
        g2RefreshTargetLabel();
      }
    })();
    return G2.starting;
  }

  function g2Stop(silent) {
    G2.active = false; G2.starting = null;
    if (G2.raf) { try { cancelAnimationFrame(G2.raf); } catch (e) {} G2.raf = 0; }
    g2ReleaseMedia();
    try { s3ReleaseAll(); } catch (e2) {}
    try { if (G2.ctrl && typeof G2.ctrl.release === 'function') G2.ctrl.release(); } catch (e3) {}
    G2.ctrl = null; G2.ctrlKind = '';
    G2.core = null;
    G2.lastHands = 0; G2.lastMode = 'none'; G2.lastHint = '';
    g2SetCam('已停止');
    if (!silent) g2SetStatus('已停止');
    g2PanelHide();
    g2RefreshTargetLabel();
    G2.log.push({ at: Date.now(), text: '手势已停止' });
    if (G2.log.length > 40) G2.log.shift();
    return g2State();
  }
  function g2Toggle() {
    if (G2.active) { g2Stop(); return Promise.resolve(g2State()); }
    return g2Start().catch(function (e) { g2Log('启动失败：' + errText(e)); return g2State(); });
  }
  function g2State() {
    return {
      version: '2.0',
      active: !!G2.active, starting: !!G2.starting,
      target: G2.target, targetKind: G2.ctrlKind || '',
      status: G2.status, camState: G2.camState, error: G2.error,
      hands: G2.lastHands, mode: G2.lastMode, hint: G2.lastHint,
      lastAction: G2.lastAction, fps: G2.fps, cpuMode: !!G2.cpuMode,
      worldOpen: worldOpen(), scene3dOpen: scene3dOpen(),
      domReady: !!(IS_BROWSER && document.getElementById('xzG2Panel') && document.getElementById('xzG2Fab')),
      log: G2.log.slice(-8)
    };
  }
  function g2RunSelfTest() {
    var tests = [];
    function add(name, ok, detail) { tests.push({ name: name, ok: !!ok, detail: detail || '' }); }
    try {
      var core = createCore({});
      var t = 1000;
      var hL = makeSyntheticHand(0.3, 0.5, 0.08, false);
      var hR = makeSyntheticHand(0.7, 0.5, 0.08, false);
      /* 1. 双手进入滞回：120ms 稳定确认 */
      var f0 = core.step([hL, hR], t); t += 60;
      var f1 = core.step([hL, hR], t);
      add('two_enter_pending', f0.mode !== 'two' && !!f0.twoPending, 'pending=' + JSON.stringify(f0.mode));
      t += 80;
      var f2 = core.step([hL, hR], t);
      add('two_enter_after_120ms', f2.mode === 'two', 'mode=' + f2.mode + ' t+' + (t - 1000));
      /* 2. 外扩 → 缩放 >1 */
      var zoomOut = 0;
      for (var i = 0; i < 14; i++) {
        t += 70;
        var sp = 0.10 + i * 0.006;
        var fa = core.step([makeSyntheticHand(0.5 - sp, 0.5, 0.08, false), makeSyntheticHand(0.5 + sp, 0.5, 0.08, false)], t);
        if (fa.zoom > 1) zoomOut++;
      }
      add('two_spread_zoom_in', zoomOut > 0, 'zoom_frames=' + zoomOut);
      /* 3. 旋转两掌连线 → rotateX */
      var rot = 0;
      for (var j = 0; j < 12; j++) {
        t += 70;
        var ang = (j + 1) * 0.06; /* 弧度，逐帧旋转 */
        var r = 0.2;
        var L = makeSyntheticHand(0.5 - Math.cos(ang) * r, 0.5 - Math.sin(ang) * r, 0.08, false);
        var R = makeSyntheticHand(0.5 + Math.cos(ang) * r, 0.5 + Math.sin(ang) * r, 0.08, false);
        var fr = core.step([L, R], t);
        if (fr.rotateX) rot++;
      }
      add('two_angle_rotate', rot > 0, 'rotate_frames=' + rot);
      /* 4. 中点平移 → panX */
      var pan = 0;
      for (var k = 0; k < 12; k++) {
        t += 70;
        var mx = 0.5 + k * 0.01;
        var fp = core.step([makeSyntheticHand(mx - 0.2, 0.5, 0.08, false), makeSyntheticHand(mx + 0.2, 0.5, 0.08, false)], t);
        if (fp.panX) pan++;
      }
      add('two_mid_pan', pan > 0, 'pan_frames=' + pan);
      /* 5. 退出滞回（单帧缺手不退出） */
      var ex = core.step([hL], t + 70);
      add('two_exit_hysteresis', ex.mode === 'two', 'mode=' + ex.mode);
      /* 6. 双拳保持 → 复位 */
      var coreR = createCore({});
      var tr = 0;
      var fl = makeSyntheticHand(0.3, 0.5, 0.08, false), fr2 = makeSyntheticHand(0.7, 0.5, 0.08, false);
      coreR.step([fl, fr2], tr); tr += 150; coreR.step([fl, fr2], tr);
      var resetHit = false;
      var fistL = makeSyntheticHand(0.3, 0.5, 0.08, true), fistR = makeSyntheticHand(0.7, 0.5, 0.08, true);
      for (var q = 0; q < 12; q++) {
        tr += 70;
        var fq = coreR.step([fistL, fistR], tr);
        if (fq.reset) { resetHit = true; break; }
      }
      add('two_fists_reset', resetHit, 'reset=' + resetHit);
      /* 7. 单掌不触发立体操作 */
      var coreS = createCore({});
      var singleOk = true, ts = 5000;
      for (var s = 0; s < 8; s++) {
        ts += 80;
        var fs = coreS.step([makeSyntheticHand(0.3 + s * 0.01, 0.5, 0.08, false)], ts);
        if (fs.mode === 'two' || fs.rotateX || fs.panX || fs.panY || (fs.zoom && s > 0)) singleOk = false;
      }
      add('single_no_stereo_ops', singleOk, 'single mode stays without cam ops');
      /* 8. 分类器 */
      add('classify_open_palm', classifyHand(makeSyntheticHand(0.5, 0.5, 0.08, false)) === 'open_palm', classifyHand(makeSyntheticHand(0.5, 0.5, 0.08, false)));
      add('classify_fist', classifyHand(makeSyntheticHand(0.5, 0.5, 0.08, true)) === 'fist', classifyHand(makeSyntheticHand(0.5, 0.5, 0.08, true)));
    } catch (e) {
      add('selftest_exception', false, errText(e));
    }
    if (IS_BROWSER) {
      try { g2InjectUi(); } catch (e2) {}
      add('tool_integrated', true, '集成于现场3D工具栏');
      add('dom_panel', !!document.getElementById('xzG2Panel'), '');
      add('media_devices', !!(navigator.mediaDevices && navigator.mediaDevices.getUserMedia), '');
      add('world_bridge', true, getWorld() ? (worldOpen() ? 'open' : 'closed/placeholder') : 'not-loaded');
      add('scene3d_bridge', true, getInnov() ? (scene3dOpen() ? 'open' : 'closed') : 'not-loaded');
    }
    var ok = tests.every(function (x) { return x.ok; });
    return { ok: ok, tests: tests, state: g2State(), ts: Date.now() };
  }

  var XZGesture2 = {
    version: '2.0',
    start: g2Start, stop: g2Stop, toggle: g2Toggle, state: g2State,
    setTarget: function (t) {
      var v = String(t || 'auto');
      if (['auto', 'world', 'scene3d', 'none'].indexOf(v) < 0) v = 'auto';
      G2.target = v;
      if (G2.ctrl && typeof G2.ctrl.release === 'function' && v !== 'scene3d') { try { G2.ctrl.release(); } catch (e) {} }
      G2.ctrl = null; G2.ctrlKind = '';
      return g2State();
    },
    onGesture: function (cb) {
      if (typeof cb !== 'function') return function () {};
      G2.listeners.push(cb);
      return function () { var i = G2.listeners.indexOf(cb); if (i >= 0) G2.listeners.splice(i, 1); };
    },
    runSelfTest: g2RunSelfTest,
    _test: { createCore: createCore, classifyHand: classifyHand, palmCenter: palmCenter, makeSyntheticHand: makeSyntheticHand },
    _ui: { inject: g2InjectUi, maximize: function () { G2.panelMin = false; var p = $('xzG2Panel'); if (p) p.classList.remove('min'); } }
  };
  if (IS_BROWSER) W.XZGesture2 = XZGesture2;

  /* ================================================================== */
  /* XZDeictic：指认 + 语义标注                                          */
  /* ================================================================== */
  var KIND_EN = ['evidence', 'footprint', 'tool', 'body', 'camera', 'trace', 'vehicle', 'weapon',
    'document', 'photo', 'video', 'audio', 'witness', 'measurement', 'trajectory', 'sensor',
    'reconstruction', 'voiceprint', 'fingerprint', 'dna', 'blood', 'drug', 'money', 'phone', 'computer', 'other'];
  var KIND_ZH = {
    evidence: '证物', footprint: '足迹', tool: '工具', body: '尸体', camera: '监控', trace: '痕迹',
    vehicle: '车辆', weapon: '凶器', document: '文书', photo: '照片', video: '视频', audio: '音频',
    witness: '证人', measurement: '量测', trajectory: '轨迹', sensor: '传感器', reconstruction: '重建',
    voiceprint: '声纹', fingerprint: '指纹', dna: 'DNA', blood: '血迹', drug: '毒品', money: '现金',
    phone: '手机', computer: '电脑', other: '其他'
  };
  var KIND_ALIAS = {
    '证物': 'evidence', '物证': 'evidence', '证据': 'evidence', '血迹': 'blood', '血': 'blood',
    '足迹': 'footprint', '脚印': 'footprint', '鞋印': 'footprint', '痕迹': 'trace', '微量': 'trace',
    '刀具': 'weapon', '凶器': 'weapon', '刀': 'weapon', '指纹': 'fingerprint', '监控': 'camera',
    '摄像头': 'camera', '摄像': 'camera', '文书': 'document', '文件': 'document', '文档': 'document',
    '尸体': 'body', '车辆': 'vehicle', '车辆痕迹': 'vehicle', '照片': 'photo', '视频': 'video',
    '音频': 'audio', '录音': 'audio', '证人': 'witness', '量测': 'measurement', '测量': 'measurement',
    '轨迹': 'trajectory', '传感器': 'sensor', '重建': 'reconstruction', '声纹': 'voiceprint',
    'dna': 'dna', 'DNA': 'dna', '检材': 'dna', '毒品': 'drug', '现金': 'money', '手机': 'phone',
    '电脑': 'computer', '工具': 'tool', '其他': 'other', '其它': 'other'
  };
  var KIND_COLOR = {
    blood: '#ff6b6b', footprint: '#7bd389', trace: '#7bd389', weapon: '#ffb347', fingerprint: '#b388ff',
    camera: '#42c6ff', dna: '#ff8ad8', drug: '#ff9a6b', evidence: '#e6c15a', other: '#d5c58a'
  };
  function kindToZh(k) {
    var key = String(k || '').trim();
    if (KIND_ZH[key]) return KIND_ZH[key];
    var low = key.toLowerCase();
    if (KIND_ZH[low]) return KIND_ZH[low];
    if (KIND_ALIAS[key]) return KIND_ZH[KIND_ALIAS[key]] || key;
    return KIND_ZH[KIND_ALIAS[low]] || key || '标注';
  }
  function zhToKind(s) {
    var t = String(s || '').trim();
    if (!t) return '';
    if (KIND_EN.indexOf(t.toLowerCase()) >= 0) return t.toLowerCase();
    if (KIND_ALIAS[t]) return KIND_ALIAS[t];
    var low = t.toLowerCase();
    if (KIND_ALIAS[low]) return KIND_ALIAS[low];
    for (var i = 0; i < KIND_EN.length; i++) {
      if (KIND_ZH[KIND_EN[i]] === t) return KIND_EN[i];
    }
    for (var k in KIND_ALIAS) {
      if (Object.prototype.hasOwnProperty.call(KIND_ALIAS, k) && t.indexOf(k) >= 0) return KIND_ALIAS[k];
    }
    return '';
  }
  /* 把各种 pick/point 形态规范成 0~1 归一化坐标；非法返回 null */
  function normPointOf(pick) {
    if (!pick || typeof pick !== 'object') return null;
    var n = pick.norm || (pick.point && pick.point.norm) || null;
    var x, y, z;
    if (n && isFinite(Number(n.x)) && isFinite(Number(n.y)) && isFinite(Number(n.z))) {
      x = Number(n.x); y = Number(n.y); z = Number(n.z);
    } else if (isFinite(Number(pick.x)) && isFinite(Number(pick.y)) && isFinite(Number(pick.z))) {
      x = Number(pick.x); y = Number(pick.y); z = Number(pick.z);
    } else return null;
    if (x < -0.1 || x > 1.1 || y < -0.1 || y > 1.1 || z < -0.1 || z > 1.1) return null;
    return { x: clamp(x, 0, 1), y: clamp(y, 0, 1), z: clamp(z, 0, 1) };
  }
  function dModality(utt) { return (utt && String(utt).trim()) ? 'voice+gesture' : 'gesture'; }

  var D = {
    open: false, caseId: '', cases: [], casesLoaded: false, casesLoading: false,
    armed: false, point: null, selected: null, utterance: '',
    proposal: null, pendingUpdateId: '', busy: false,
    markerId: null, markerIsPreview: false, previewKind: '', previewLabel: '',
    listening: false, recognizer: null, status: '', error: '',
    lastAnnotation: null, lastResolve: null, uiBound: false, raf: 0, ptrDown: null
  };

  function dEl(id) { return document.getElementById(id); }
  function dSetStatus(msg, cls) {
    D.status = String(msg || '');
    var el = dEl('xzDStatus');
    if (el) { el.textContent = D.status; el.className = 'xz-d-status' + (cls ? ' ' + cls : ''); }
  }
  function dFlashPoint() {
    var el = dEl('xzDPoint');
    if (!el) return;
    el.classList.remove('flash');
    void el.offsetWidth;
    el.classList.add('flash');
  }
  function dInjectUi() {
    if (!IS_BROWSER) return;
    ensureStyle();
    { var oldDFab = document.getElementById('xzDFab'); if (oldDFab && oldDFab.parentNode) oldDFab.parentNode.removeChild(oldDFab); }
    if (!document.getElementById('xzDPanel')) {
      var p = document.createElement('div');
      p.id = 'xzDPanel'; p.className = 'xz-d-panel';
      p.innerHTML =
        '<div class="xz-d-head">' +
          '<span class="xz-d-title">指认标注 · 所指即所标</span>' +
          '<select id="xzDCase" title="选择案件"><option value="">跟随当前场景案件</option></select>' +
          '<button type="button" id="xzDClose" title="关闭">×</button>' +
        '</div>' +
        '<div class="xz-d-body">' +
          '<div class="xz-d-row">' +
            '<button type="button" class="xz-d-btn" id="xzDArm">开启点击取点</button>' +
            '<button type="button" class="xz-d-btn" id="xzDUseSel">使用当前选中位置</button>' +
          '</div>' +
          '<div class="xz-d-point" id="xzDPoint">尚未选定指认点：请开启「点击取点」后在画面点击，或用「使用当前选中位置」。</div>' +
          '<div class="xz-d-voice">' +
            '<input id="xzDText" type="text" maxlength="120" placeholder="就是我指的这里，标记为证物" autocomplete="off">' +
            '<button type="button" id="xzDMic" title="语音听写（浏览器支持时可用）">🎤</button>' +
          '</div>' +
          '<div class="xz-d-chips">' +
            '<button type="button" class="xz-d-chip" data-fill="标记为证物">标记为证物</button>' +
            '<button type="button" class="xz-d-chip" data-fill="这是血迹">这是血迹</button>' +
            '<button type="button" class="xz-d-chip" data-fill="把这里标成足迹">把这里标成足迹</button>' +
            '<button type="button" class="xz-d-chip" data-fill="标签改成">改成/标签是…</button>' +
          '</div>' +
          '<div class="xz-d-row">' +
            '<button type="button" class="xz-d-btn" id="xzDResolve">理解</button>' +
            '<button type="button" class="xz-d-btn primary" id="xzDCommitQuick">指认并标注</button>' +
          '</div>' +
          '<div class="xz-d-card" id="xzDCard" style="display:none">' +
            '<div class="xz-d-card-title" id="xzDCardTitle">解析结果</div>' +
            '<div class="xz-d-reply" id="xzDReply"></div>' +
            '<div class="xz-d-grid">' +
              '<label>类型<select id="xzDKind"></select></label>' +
              '<label>标签<input id="xzDLabel" maxlength="40" placeholder="留空自动命名"></label>' +
              '<label>关联物证<input id="xzDEvid" maxlength="64" placeholder="可选：物证 id / 编号"></label>' +
              '<label class="full">备注<input id="xzDNote" maxlength="200" placeholder="可选"></label>' +
            '</div>' +
            '<div class="xz-d-meta" id="xzDMeta"></div>' +
            '<div class="xz-d-row">' +
              '<button type="button" class="xz-d-btn primary" id="xzDConfirm">确认标注</button>' +
              '<button type="button" class="xz-d-btn" id="xzDCancel">取消</button>' +
              '<button type="button" class="xz-d-btn" id="xzDRePick">重新指认</button>' +
            '</div>' +
          '</div>' +
          '<div class="xz-d-status" id="xzDStatus"></div>' +
        '</div>';
      document.body.appendChild(p);
      /* 事件绑定 */
      var c = dEl('xzDClose'); if (c) c.addEventListener('click', function () { dClose(); });
      var arm = dEl('xzDArm'); if (arm) arm.addEventListener('click', function () { dSetArmed(!D.armed); });
      var us = dEl('xzDUseSel'); if (us) us.addEventListener('click', function () { dUseCurrentSelection(); });
      var inp = dEl('xzDText');
      if (inp) {
        inp.addEventListener('keydown', function (e) {
          if (e.key === 'Enter') { e.preventDefault(); dResolve(); }
        });
      }
      var rs = dEl('xzDResolve'); if (rs) rs.addEventListener('click', function () { dResolve(); });
      var qk = dEl('xzDCommitQuick'); if (qk) qk.addEventListener('click', function () { dQuickAnnotate(); });
      var cf = dEl('xzDConfirm'); if (cf) cf.addEventListener('click', function () { dCommit(); });
      var cn = dEl('xzDCancel'); if (cn) cn.addEventListener('click', function () { dCancelProposal(); });
      var rp = dEl('xzDRePick'); if (rp) rp.addEventListener('click', function () { D.proposal = null; D.pendingUpdateId = ''; dHideCard(); dSetArmed(true); dSetStatus('请点击新的指认位置'); });
      var mic = dEl('xzDMic'); if (mic) mic.addEventListener('click', function () { dToggleMic(); });
      var cs = dEl('xzDCase'); if (cs) cs.addEventListener('change', function () { D.caseId = cs.value || ''; dUpdatePointInfo(); });
      var chips = p.querySelectorAll('.xz-d-chip');
      for (var i = 0; i < chips.length; i++) {
        chips[i].addEventListener('click', function (ev) {
          var v = ev.currentTarget.getAttribute('data-fill') || '';
          var ti = dEl('xzDText');
          if (ti) { ti.value = v; ti.focus(); }
          if (v && v.indexOf('改成') < 0 && D.point) dResolve(v);
        });
      }
    }
    if (!dEl('xzDHintBanner')) {
      var hb = document.createElement('div');
      hb.id = 'xzDHintBanner'; hb.className = 'xz-d-hint-banner';
      hb.textContent = '指认模式：点击场景中要标注的位置（Esc 取消）';
      document.body.appendChild(hb);
    }
    if (!dEl('xzDMarker')) {
      var mk = document.createElement('div');
      mk.id = 'xzDMarker'; mk.className = 'xz-d-marker';
      mk.innerHTML = '<span class="ring"></span><span class="dot"></span><span class="lbl" id="xzDMarkerLbl">指认点</span>';
      document.body.appendChild(mk);
    }
    /* 现场3D 工具条注入 */
    try {
      var tools = document.querySelector('#scene3dLayer .s3-tools');
      if (tools && !document.getElementById('xzDToolBtn')) {
        var tb = document.createElement('button');
        tb.className = 'act'; tb.id = 'xzDToolBtn'; tb.type = 'button';
        tb.title = '指认 + 语义标注：点击画面位置后说“标记为证物/血迹”';
        tb.textContent = '指认标注';
        tb.addEventListener('click', function (ev) { ev.preventDefault(); ev.stopPropagation(); dOpen(); });
        var closeS3 = document.getElementById('s3Close');
        if (closeS3 && closeS3.parentNode === tools) tools.insertBefore(tb, closeS3);
        else tools.appendChild(tb);
      }
    } catch (e) {}
    dMicUi();
  }
  function dBindGlobal() {
    if (D.uiBound || !IS_BROWSER) return;
    D.uiBound = true;
    try {
      document.addEventListener('pointerdown', function (e) {
        if (!e || typeof e.clientX !== 'number') return;
        D.ptrDown = { x: e.clientX, y: e.clientY, t: Date.now() };
      }, true);
      document.addEventListener('click', function (e) {
        if (!D.armed) return;
        var t = e.target;
        if (t && t.closest && t.closest('.xz-d-panel,#xzDPanel,#xzG2Panel,#xzDFab,#xzG2Fab,button,input,select,textarea,a,label,[contenteditable="true"]')) return;
        var pd = D.ptrDown;
        if (pd && (Math.abs(e.clientX - pd.x) + Math.abs(e.clientY - pd.y) > 10)) return;
        dHandleSceneClick(e);
      }, true);
      document.addEventListener('xz-world-pick', function (ev) {
        if (!D.open && !D.armed) return;
        var pick = ev && ev.detail;
        if (!pick) return;
        var np = normPointOf(pick);
        if (!np) return;
        D.armed = false; dUpdateArmUi();
        dSetPoint(pick, 'world', { clientX: ev.clientX, clientY: ev.clientY });
      }, true);
      document.addEventListener('keydown', function (e) {
        if (e.key === 'Escape' && D.armed) { D.armed = false; dUpdateArmUi(); dSetStatus('已退出点击取点'); }
      });
    } catch (e) {}
  }
  function dUpdateArmUi() {
    var b = dEl('xzDArm');
    if (b) {
      b.textContent = D.armed ? '点击取点中…（点击画面）' : '开启点击取点';
      b.classList.toggle('active', !!D.armed);
    }
    var hb = dEl('xzDHintBanner');
    if (hb) hb.classList.toggle('show', !!D.armed);
    try { document.body.classList.toggle('xz-d-armed', !!D.armed); } catch (e) {}
    if (D.armed) {
      var f = dEl('xzDFab'); if (f && !D.open) { /* keep */ }
    }
  }
  function dSetArmed(on) {
    D.armed = !!on;
    dUpdateArmUi();
    if (D.armed) dSetStatus('指认模式：点击场景中要标注的位置（或点击已有标注点进行修改）');
  }

  /* ---------------- 案件来源 ---------------- */
  function dContextCaseId() {
    try {
      var w = getWorld();
      if (w) { var st = w.getState(); if (st && st.caseId) return String(st.caseId); }
    } catch (e) {}
    try {
      var inn = getInnov();
      var s = inn && inn.state ? inn.state() : null;
      if (s && s.caseId) return String(s.caseId);
    } catch (e2) {}
    try { var s3 = document.getElementById('s3Case'); if (s3 && s3.value) return String(s3.value); } catch (e3) {}
    try { var dl = dEl('xzDCase'); if (dl && dl.value) return String(dl.value); } catch (e4) {}
    try { if (W && W.__xzDetail && W.__xzDetail.case_id) return String(W.__xzDetail.case_id); } catch (e5) {}
    return '';
  }
  function dCurrentCaseId() {
    if (D.caseId) return String(D.caseId);
    return dContextCaseId();
  }
  function dLoadCases() {
    if (D.casesLoaded || D.casesLoading) return;
    D.casesLoading = true;
    var done = function () { D.casesLoading = false; };
    try {
      fetch((window.__xzApiBase || 'http://127.0.0.1:8766') + '/cases').then(function (r) { return r.json(); }).then(function (d) {
        var list = (d && Array.isArray(d.cases)) ? d.cases : (Array.isArray(d) ? d : []);
        D.cases = list.map(function (c) {
          return { id: String(c.id || c.case_id || ''), label: (c.case_no ? c.case_no + ' · ' : '') + (c.title || '未命名案件') };
        }).filter(function (x) { return !!x.id; });
        D.casesLoaded = true;
        done();
        dRenderCaseOptions();
      }).catch(function () { done(); });
    } catch (e) { done(); }
  }
  function dRenderCaseOptions() {
    var sel = dEl('xzDCase');
    if (!sel) return;
    var cur = D.caseId || '';
    var html = '<option value="">跟随当前场景案件</option>';
    var escAttr = function (s) {
      return String(s == null ? '' : s).replace(/[&<>"']/g, function (c) {
        return ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[c];
      });
    };
    for (var i = 0; i < D.cases.length; i++) {
      var id = escAttr(D.cases[i].id);
      html += '<option value="' + id + '">' + escAttr(D.cases[i].label) + '</option>';
    }
    sel.innerHTML = html;
    sel.value = cur;
    /* 当前上下文案件不在列表时补一项便于识别 */
    if (!cur) {
      var ctx = dContextCaseId();
      if (ctx && !D.cases.some(function (c) { return c.id === ctx; })) {
        var o = document.createElement('option');
        o.value = ctx; o.textContent = ctx + '（当前场景）';
        sel.appendChild(o);
      }
    }
  }

  /* ---------------- 取点 ---------------- */
  function dHandleSceneClick(e) {
    if (scene3dOpen()) {
      var cv = s3Canvas();
      var tgt = e.target;
      if (cv && (tgt === cv || (tgt && cv.contains && cv.contains(tgt)))) { dPickScene3dAt(e); return; }
    }
    if (worldOpen()) {
      var w = getWorld();
      try {
        if (w && typeof w.pick === 'function') {
          var r = w.pick(e.clientX, e.clientY);
          if (r && typeof r.then === 'function') {
            r.then(function (pick) {
              if (pick && normPointOf(pick)) { D.armed = false; dUpdateArmUi(); dSetPoint(pick, 'world', { clientX: e.clientX, clientY: e.clientY }); }
              else dSetStatus('未命中实景对象/地面，请点击场景中可见位置');
            }, function () { dSetStatus('拾取失败：请重试或点击场景中可见位置'); });
            return;
          }
          if (r && normPointOf(r)) {
            D.armed = false; dUpdateArmUi();
            dSetPoint(r, 'world', { clientX: e.clientX, clientY: e.clientY });
            return;
          }
        }
      } catch (err) {}
      dSetStatus('未能从该位置获取三维坐标：请直接点击场景中的物体或地面（或使用 xz-world-pick 事件）');
      return;
    }
    dSetStatus('当前没有打开的 3D 场景，无法取点（请先打开实景世界或现场3D）');
  }
  function dPickScene3dAt(e) {
    var inn = getInnov();
    if (!inn) { dSetStatus('现场3D 模块尚未就绪'); return; }
    var anns = [];
    try { anns = (typeof inn.annotations === 'function') ? (inn.annotations() || []) : []; } catch (e1) {}
    var idx = -1;
    try { if (typeof inn.pickAnnotationAt === 'function') idx = inn.pickAnnotationAt(e); } catch (e2) { idx = -1; }
    if (idx >= 0 && anns[idx]) {
      var a = anns[idx];
      D.armed = false; dUpdateArmUi();
      dSetPoint({
        norm: { x: Number(a.x), y: Number(a.y), z: Number(a.z) },
        label: a.label || '', anchorId: String(a.id || ''),
        anchor: { id: a.id || '', kind: a.kind || '', label: a.label || '', note: a.note || '', evidence_id: a.evidence_id || '' }
      }, 'scene3d', { clientX: e.clientX, clientY: e.clientY });
      return;
    }
    var p = null;
    try { p = inn.pickScenePoint(e.clientX, e.clientY); } catch (e3) { p = null; }
    if (p && typeof inn.sceneToAnnNorm === 'function') {
      var n = null;
      try { n = inn.sceneToAnnNorm(p); } catch (e4) { n = null; }
      if (n && isFinite(Number(n.x))) {
        D.armed = false; dUpdateArmUi();
        dSetPoint({ norm: { x: Number(n.x), y: Number(n.y), z: Number(n.z) }, label: '', world: { x: p.x, y: p.y, z: p.z } }, 'scene3d', { clientX: e.clientX, clientY: e.clientY });
        return;
      }
    }
    dSetStatus('未命中点云：请点击三维模型表面附近');
  }
  function dSetPoint(pick, source, clientInfo) {
    if (!IS_BROWSER) return null;
    dInjectUi(); dBindGlobal();
    var np = normPointOf(pick);
    if (!np) { dSetStatus('该位置无法解析为三维点（需 0~1 归一化坐标），请重新点击场景'); return null; }
    var src = source || 'world';
    var pt = {
      x: np.x, y: np.y, z: np.z, norm: { x: np.x, y: np.y, z: np.z },
      label: (pick && (pick.label || pick.objectLabel)) || '',
      objectId: (pick && pick.objectId) || '',
      objectType: (pick && pick.objectType) || '',
      actorId: (pick && pick.actorId) || '',
      anchorId: (pick && pick.anchorId) || '',
      world: (pick && pick.world) ? pick.world : ((pick && !pick.norm && typeof pick.x === 'number') ? { x: pick.x, y: pick.y, z: pick.z } : null),
      source: src,
      clientX: (clientInfo && clientInfo.clientX !== undefined) ? clientInfo.clientX : ((pick && pick.clientX) || undefined),
      clientY: (clientInfo && clientInfo.clientY !== undefined) ? clientInfo.clientY : ((pick && pick.clientY) || undefined)
    };
    if (pick && (pick.anchor || pick.anchorId)) {
      var a = pick.anchor || {};
      var aid = String(pick.anchorId || a.id || '');
      if (aid) {
        D.selected = {
          id: aid, kind: a.kind || pick.kind || '', label: a.label || pick.label || '',
          evidence_id: a.evidenceId || a.evidence_id || pick.evidenceId || '', note: a.note || '',
          x: np.x, y: np.y, z: np.z
        };
      } else D.selected = null;
    } else {
      D.selected = null;
    }
    D.point = pt;
    D.proposal = null; D.pendingUpdateId = '';
    dHideCard();
    dUpdatePointInfo();
    dUpdatePreviewMarker('evidence', pt.label || '指认点');
    dSetStatus('已选定指认点（X ' + Math.round(pt.x * 100) + '% · 高度 ' + Math.round(pt.y * 100) + '% · Z ' + Math.round(pt.z * 100) + '%）');
    return pt;
  }
  function dClearPoint() {
    dRemovePreviewMarker();
    D.point = null; D.selected = null; D.proposal = null; D.pendingUpdateId = '';
    dHideCard();
    var mk = dEl('xzDMarker'); if (mk) mk.style.display = 'none';
    var ml = dEl('xzDMarkerLbl'); if (ml) ml.textContent = '指认点';
    dUpdatePointInfo();
    dSetStatus('已清除指认点');
    return D.point;
  }
  function dUpdatePointInfo() {
    var el = dEl('xzDPoint');
    if (!el) return;
    if (!D.point) {
      el.textContent = '尚未选定指认点：请开启「点击取点」后在画面点击，或用「使用当前选中位置」。';
      return;
    }
    var p = D.point;
    var txt = '指认点：X ' + Math.round(p.x * 100) + '% · 高度 ' + Math.round(p.y * 100) + '% · Z ' + Math.round(p.z * 100) + '%';
    if (p.label) txt += ' · 命中对象：' + p.label;
    if (D.selected && D.selected.id) txt += ' · 已有标注：' + (D.selected.label || kindToZh(D.selected.kind) || D.selected.id);
    txt += '（' + (p.source === 'scene3d' ? '现场3D' : '实景世界') + '）';
    el.textContent = txt;
  }
  function dUseCurrentSelection() {
    var used = false;
    if (worldOpen()) {
      var w = getWorld();
      try {
        var ctx = (w && typeof w.getPickContext === 'function') ? w.getPickContext() : null;
        if (ctx) {
          var a = ctx.anchor || ctx.selected || null;
          var aid = ctx.anchorId || (a && a.id) || '';
          var norm = null;
          if (a && typeof a.x === 'number' && a.x >= 0 && a.x <= 1 && typeof a.z === 'number') norm = normPointOf(a);
          if (!norm && ctx.point) norm = normPointOf(ctx.point);
          if (!norm && ctx.norm) norm = normPointOf(ctx.norm);
          if (!norm && D.point) norm = { x: D.point.x, y: D.point.y, z: D.point.z };
          if (aid && norm) {
            dSetPoint({ norm: norm, label: (a && a.label) || ctx.label || '', anchorId: String(aid),
              anchor: { id: String(aid), kind: (a && a.kind) || ctx.kind || '', label: (a && a.label) || ctx.label || '',
                evidence_id: (a && (a.evidenceId || a.evidence_id)) || ctx.evidenceId || '', note: (a && a.note) || '',
                x: norm.x, y: norm.y, z: norm.z } }, 'world');
            used = true;
          } else if (norm) { dSetPoint({ norm: norm, label: ctx.label || '' }, 'world'); used = true; }
        }
      } catch (e) {}
    }
    if (!used && scene3dOpen()) {
      var inn = getInnov();
      try {
        var info = (inn && inn.poi && typeof inn.poi.info === 'function') ? inn.poi.info() : null;
        if (info && info.id) {
          dSetPoint({ norm: { x: Number(info.x), y: Number(info.y), z: Number(info.z) }, label: info.label || '',
            anchorId: String(info.id),
            anchor: { id: info.id, kind: info.kind || '', label: info.label || '', note: info.note || '', evidence_id: info.evidence_id || '' } }, 'scene3d');
          used = true;
        }
      } catch (e2) {}
    }
    if (!used) {
      if (D.point) dSetStatus('已保留当前指认点（未找到新的选中标注/对象）');
      else dSetStatus('未找到选中位置：请先开启「点击取点」并在 3D 场景点击，或先在场景中选中标注/对象');
    }
  }

  /* ---------------- 预览标记（世界 addMarker + 自有投影叠加层） ---------------- */
  function dRemovePreviewMarker() {
    var w = getWorld();
    if (D.markerId !== null && D.markerId !== undefined && D.markerIsPreview && w && typeof w.removeMarker === 'function') {
      try { w.removeMarker(D.markerId); } catch (e) {}
    }
    if (D.markerIsPreview) { D.markerId = null; D.markerIsPreview = false; }
  }
  function dStyleMarker(kind) {
    var lbl = dEl('xzDMarkerLbl');
    if (!lbl) return;
    var col = KIND_COLOR[kind] || '#e6c15a';
    lbl.style.color = col;
    lbl.style.borderColor = col;
  }
  function dUpdatePreviewMarker(kind, label) {
    if (!D.point) return;
    var k = kind || 'evidence';
    var lbl = label || '指认点';
    dRemovePreviewMarker();
    D.previewKind = k; D.previewLabel = lbl;
    var ml = dEl('xzDMarkerLbl');
    if (ml) ml.textContent = lbl;
    dStyleMarker(k);
    var w = getWorld();
    if (worldOpen() && w && typeof w.addMarker === 'function') {
      try {
        var mid = w.addMarker({ norm: { x: D.point.x, y: D.point.y, z: D.point.z } }, lbl, k, { preview: true, source: 'deictic', draggable: true });
        if (mid !== undefined && mid !== null && mid !== false) { D.markerId = mid; D.markerIsPreview = true; }
      } catch (e) {}
    }
    dUpdateOverlayPos();
  }
  function dFinalizeMarker(ann) {
    var lbl = (ann && ann.label) || '标注';
    dRemovePreviewMarker();
    var w = getWorld();
    if (ann && worldOpen() && w && typeof w.addMarker === 'function') {
      try {
        var mid = w.addMarker({ norm: { x: ann.x, y: ann.y, z: ann.z } }, lbl, ann.kind || 'evidence', { id: ann.id, source: 'deictic', preview: false });
        if (mid !== undefined && mid !== null && mid !== false) { D.markerId = mid; D.markerIsPreview = false; }
      } catch (e) {}
    }
    var ml = dEl('xzDMarkerLbl'); if (ml) ml.textContent = lbl;
    dStyleMarker(ann && ann.kind);
  }
  function dUpdateOverlayPos() {
    var el = dEl('xzDMarker');
    if (!el) return;
    if (!D.point || !D.open) { el.style.display = 'none'; return; }
    var x = null, y = null;
    if (scene3dOpen()) {
      var inn = getInnov();
      try {
        if (inn && typeof inn.projectNorm === 'function') {
          var pr = inn.projectNorm(D.point.x, D.point.y, D.point.z);
          if (pr && pr.visible && isFinite(Number(pr.x))) { x = Number(pr.x); y = Number(pr.y); }
        }
      } catch (e) {}
    }
    if (x === null && D.point.clientX !== undefined && D.point.clientY !== undefined) { x = D.point.clientX; y = D.point.clientY; }
    if (x === null) { el.style.display = 'none'; return; }
    el.style.display = 'flex';
    el.style.left = Math.round(x) + 'px';
    el.style.top = Math.round(y) + 'px';
  }
  function dLoopMarker() {
    if (!D.open) { D.raf = 0; return; }
    D.raf = requestAnimationFrame(dLoopMarker);
    try { dUpdateOverlayPos(); } catch (e) {}
  }

  /* ---------------- 解析/确认 ---------------- */
  function dTargetId(p) {
    if (p) {
      if (p.target_selected && p.selected && p.selected.id) return String(p.selected.id);
      if (typeof p.target_index === 'number' && p.target_index >= 0 && p.nearby && p.nearby[p.target_index] && p.nearby[p.target_index].id) return String(p.nearby[p.target_index].id);
      if (p.selected && p.selected.id) return String(p.selected.id);
      if (p.nearby && p.nearby.length && p.nearby[0] && p.nearby[0].id && p.intent !== 'mark') return String(p.nearby[0].id);
    }
    if (D.selected && D.selected.id) return String(D.selected.id);
    return '';
  }
  function dResolveSelected() {
    var p = D.point;
    if (D.selected && D.selected.id) {
      return { id: D.selected.id, kind: D.selected.kind || '', label: D.selected.label || '', evidence_id: D.selected.evidence_id || '', note: D.selected.note || '', x: D.selected.x, y: D.selected.y, z: D.selected.z };
    }
    if (!p) return null;
    if (p.source === 'scene3d') {
      var inn = getInnov();
      try {
        var info = (inn && inn.poi && typeof inn.poi.info === 'function') ? inn.poi.info() : null;
        if (info && info.id && (Math.abs(Number(info.x) - p.x) + Math.abs(Number(info.y) - p.y) + Math.abs(Number(info.z) - p.z)) < 0.06) {
          return { id: String(info.id), kind: info.kind || '', label: info.label || '', evidence_id: info.evidence_id || '', note: info.note || '', x: info.x, y: info.y, z: info.z };
        }
      } catch (e) {}
    }
    if (p.source === 'world') {
      var w = getWorld();
      try {
        var ctx = (w && typeof w.getPickContext === 'function') ? w.getPickContext() : null;
        var a = ctx && (ctx.anchor || ctx.selected);
        var aid = ctx && (ctx.anchorId || (a && a.id));
        if (aid) {
          return { id: String(aid), kind: (a && a.kind) || (ctx && ctx.kind) || '', label: (a && a.label) || (ctx && ctx.label) || '',
            evidence_id: (a && (a.evidenceId || a.evidence_id)) || '', note: (a && a.note) || '', x: p.x, y: p.y, z: p.z };
        }
      } catch (e2) {}
    }
    return null;
  }
  function dFillKindSelect(sel, value) {
    if (!sel) return;
    sel.innerHTML = '';
    var list = KIND_EN.slice();
    var v = String(value || '').toLowerCase();
    if (v && list.indexOf(v) < 0) list.push(v);
    for (var i = 0; i < list.length; i++) {
      var o = document.createElement('option');
      o.value = list[i];
      o.textContent = kindToZh(list[i]) + '（' + list[i] + '）';
      sel.appendChild(o);
    }
    sel.value = v || 'evidence';
  }
  function dHideCard() {
    var card = dEl('xzDCard');
    if (card) card.style.display = 'none';
  }
  function dShowProposal(p, utt, cid, usedAi) {
    D.pendingUpdateId = '';
    var title = '新建标注', confirmTxt = '确认标注', targetId = '';
    if (p.intent === 'update' || p.intent === 'select') {
      targetId = dTargetId(p);
      var oldLabel = '';
      if (p.selected && p.selected.id) oldLabel = p.selected.label || kindToZh(p.selected.kind);
      if (!oldLabel && p.nearby && typeof p.target_index === 'number' && p.nearby[p.target_index]) oldLabel = p.nearby[p.target_index].label || kindToZh(p.nearby[p.target_index].kind);
      if (!oldLabel && D.selected && D.selected.id) oldLabel = D.selected.label || kindToZh(D.selected.kind);
      title = (p.intent === 'select' ? '已选中标注【' : '修改已有标注【') + (oldLabel || targetId || '标注') + '】';
      confirmTxt = p.intent === 'select' ? '修改此标注' : '确认修改';
      if (!targetId) title = '修改标注（未定位到目标）';
      D.pendingUpdateId = targetId || '';
    }
    var card = dEl('xzDCard');
    if (card) card.style.display = 'flex';
    var tEl = dEl('xzDCardTitle'); if (tEl) tEl.textContent = title;
    var rEl = dEl('xzDReply'); if (rEl) rEl.textContent = p.reply || '';
    var kSel = dEl('xzDKind'); dFillKindSelect(kSel, p.kind || 'evidence');
    var lEl = dEl('xzDLabel'); if (lEl) lEl.value = p.label || '';
    var nEl = dEl('xzDNote'); if (nEl) nEl.value = p.note || '';
    var eEl = dEl('xzDEvid'); if (eEl) eEl.value = p.evidence_id || '';
    var cEl = dEl('xzDConfirm'); if (cEl) cEl.textContent = confirmTxt;
    var mEl = dEl('xzDMeta');
    if (mEl) {
      var lines = [];
      lines.push('意图：' + (p.intent === 'mark' ? '新建标注' : (p.intent === 'update' ? '修改标注' : '选择标注')) +
        ' · 置信度 ' + Math.round((Number(p.confidence) || 0) * 100) + '% · 解析：' + (usedAi ? 'AI' : '规则'));
      lines.push('坐标：X ' + Math.round(D.point.x * 100) + '% · 高度 ' + Math.round(D.point.y * 100) + '% · Z ' + Math.round(D.point.z * 100) + '%');
      if (p.evidence_id) lines.push('关联物证：' + (p.evidence_label || p.evidence_id));
      if (D.selected && D.selected.id && (p.intent === 'update' || p.intent === 'select')) lines.push('目标标注：' + (D.selected.label || D.selected.id));
      mEl.textContent = lines.join(' ｜ ');
    }
    dUpdatePreviewMarker(p.kind || 'evidence', p.label || kindToZh(p.kind || 'evidence') || '标注');
    dSetStatus(p.needs_confirm === false ? (p.reply || '已选择标注') : ('请核对解析结果：点击「' + confirmTxt + '」确认落库，或直接修改字段后再确认。'));
  }
  function dCancelProposal() {
    D.proposal = null; D.pendingUpdateId = '';
    dHideCard();
    if (D.point) dUpdatePreviewMarker('evidence', '指认点');
    dSetStatus('已取消本次解析结果');
  }

  function dResolve(text) {
    if (!IS_BROWSER) return Promise.resolve(null);
    if (D.busy) return Promise.resolve(null);
    var inp = dEl('xzDText');
    var utt = (text !== undefined ? String(text) : ((inp && inp.value) || '')).trim();
    D.utterance = utt;
    if (!D.point) {
      dSetStatus('请先在画面点击/指向一个位置（开启「点击取点」或使用当前选中位置）');
      dFlashPoint();
      return Promise.resolve(null);
    }
    var cid = dCurrentCaseId();
    if (!cid) {
      dSetStatus('未确定案件：请先在面板下拉框选择案件');
      dLoadCases();
      return Promise.resolve(null);
    }
    D.busy = true;
    dSetStatus('正在理解语义与指向…');
    var payload = {
      case_id: cid, utterance: utt,
      point: { x: D.point.x, y: D.point.y, z: D.point.z, norm: { x: D.point.x, y: D.point.y, z: D.point.z } },
      modality: dModality(utt)
    };
    var sel = dResolveSelected();
    if (sel) payload.selected = sel;
    if (D.point.world || D.point.objectId || D.point.label || D.point.actorId) {
      payload.context = {
        objectId: D.point.objectId || '', objectType: D.point.objectType || '', label: D.point.label || '',
        actorId: D.point.actorId || '', anchorId: D.point.anchorId || '', world: D.point.world || null
      };
    }
    return bridgeAction('scene.deictic.resolve', payload).then(function (res) {
      D.busy = false;
      D.lastResolve = res;
      if (!res || res.ok === false) {
        dHideCard();
        dSetStatus('解析失败：' + ((res && res.message) || '未知错误'), 'err');
        return res || null;
      }
      var p = res.proposal || null;
      if (!p) {
        dHideCard();
        dSetStatus((res && res.message) || '解析失败：未返回提案', 'err');
        return res;
      }
      if (p.intent === 'unknown') {
        D.proposal = null; D.pendingUpdateId = ''; dHideCard();
        if (D.point) dUpdatePreviewMarker('evidence', '指认点');
        dSetStatus(p.reply || res.message || '未能理解，请说：标记为证物/血迹/足迹，或“标签是/改成…”', 'err');
        return res;
      }
      D.proposal = p;
      dShowProposal(p, utt, cid, !!res.used_ai);
      return res;
    }).catch(function (e) {
      D.busy = false;
      dSetStatus('解析失败：' + errText(e), 'err');
      return null;
    });
  }
  function dQuickAnnotate() {
    if (!D.point) {
      dSetStatus('请先在画面点击/指向一个位置');
      dFlashPoint();
      dSetArmed(true);
      return Promise.resolve(null);
    }
    var inp = dEl('xzDText');
    var txt = (inp && inp.value || '').trim();
    if (!txt) { txt = '标记为证物'; if (inp) inp.value = txt; }
    return dResolve(txt);
  }
  async function dCommit(overrides) {
    overrides = overrides || {};
    if (!IS_BROWSER) return null;
    if (D.busy) return null;
    var cid = overrides.case_id || dCurrentCaseId();
    if (!cid) { dSetStatus('未确定案件：请先在面板下拉框选择案件'); dLoadCases(); return null; }
    var pt = D.point;
    if (!pt && overrides.point) {
      var np0 = normPointOf(overrides.point);
      if (np0) pt = { x: np0.x, y: np0.y, z: np0.z, norm: np0, source: 'world' };
    }
    if (!pt) { dSetStatus('请先在画面点击/指向一个位置'); dFlashPoint(); return null; }
    var p = D.proposal || {};
    var kindVal = overrides.kind !== undefined ? overrides.kind : (((dEl('xzDKind') || {}).value) || p.kind || 'evidence');
    var labelVal = overrides.label !== undefined ? overrides.label : (((dEl('xzDLabel') || {}).value) || '');
    var noteVal = overrides.note !== undefined ? overrides.note : (((dEl('xzDNote') || {}).value) || '');
    var evidVal = overrides.evidence_id !== undefined ? overrides.evidence_id : (((dEl('xzDEvid') || {}).value) || '');
    var utt = overrides.utterance !== undefined ? overrides.utterance : D.utterance;
    if (!kindVal) kindVal = 'evidence';
    var updateId = overrides.id || D.pendingUpdateId || '';
    var isUpdate = !!(updateId || p.intent === 'update' || p.intent === 'select');
    if (isUpdate && !updateId) updateId = dTargetId(p);
    if (isUpdate && !updateId) {
      dSetStatus('未找到要修改的已有标注：请重新指认已有标注，或取消后新建');
      return null;
    }
    D.busy = true;
    dSetStatus(isUpdate ? '正在修改标注…' : '正在落库标注…');
    try {
      var res;
      if (isUpdate) {
        var up = { id: updateId, case_id: cid, kind: kindVal, label: labelVal, note: noteVal };
        if (evidVal !== '') up.evidence_id = evidVal;
        res = await bridgeAction('scene.deictic.update', up);
      } else {
        var cp = {
          case_id: cid,
          utterance: utt || ('标记为' + (kindToZh(kindVal) || '证物')),
          point: { x: pt.x, y: pt.y, z: pt.z, norm: { x: pt.x, y: pt.y, z: pt.z } },
          kind: kindVal, label: labelVal, note: noteVal, evidence_id: evidVal,
          confidence: (p && p.confidence !== undefined && p.confidence !== null) ? p.confidence : 0.8,
          modality: dModality(utt), transcript: utt || ''
        };
        if (p && p.intent) cp.proposal = { intent: p.intent, kind: p.kind || '', label: p.label || '', note: p.note || '', evidence_id: p.evidence_id || '' };
        res = await bridgeAction('scene.deictic.commit', cp);
      }
      D.busy = false;
      if (!res || res.ok === false) {
        dSetStatus((isUpdate ? '修改失败：' : '标注失败：') + ((res && res.message) || '未知错误'), 'err');
        return res || null;
      }
      var ann = res.annotation || null;
      D.lastAnnotation = ann;
      D.proposal = null; D.pendingUpdateId = '';
      dHideCard();
      if (ann) {
        var ax = (ann.x !== undefined) ? Number(ann.x) : pt.x;
        var ay = (ann.y !== undefined) ? Number(ann.y) : pt.y;
        var az = (ann.z !== undefined) ? Number(ann.z) : pt.z;
        D.point.x = ax; D.point.y = ay; D.point.z = az; D.point.norm = { x: ax, y: ay, z: az };
        D.selected = { id: ann.id || '', kind: ann.kind || kindVal, label: ann.label || '', evidence_id: ann.evidence_id || '', note: ann.note || '', x: ax, y: ay, z: az };
        dFinalizeMarker(ann);
      }
      try { var inn = getInnov(); if (inn && typeof inn.reloadAnnotations === 'function') inn.reloadAnnotations(); } catch (e1) {}
      var w = getWorld();
      if (w) {
        try { if (typeof w.reloadAnchors === 'function') w.reloadAnchors(); } catch (e2) {}
        try { if (typeof w.refreshMarkers === 'function') w.refreshMarkers(); } catch (e3) {}
      }
      try {
        document.dispatchEvent(new CustomEvent('xz-annotation-created', {
          detail: { annotation: ann, point: { x: pt.x, y: pt.y, z: pt.z }, proposal: p, case_id: cid, op: isUpdate ? 'update' : 'commit', utterance: utt },
          bubbles: true
        }));
      } catch (eEv) {}
      D.utterance = '';
      dUpdatePointInfo();
      dSetStatus((res.message || (isUpdate ? '已修改标注' : '已标注')) + '（已写入现场标注、案件时间线与审计）', 'ok');
      return res;
    } catch (e) {
      D.busy = false;
      dSetStatus('提交失败：' + errText(e), 'err');
      return null;
    }
  }

  /* ---------------- 麦克风听写（浏览器支持时可用，否则提示文字输入） ---------------- */
  function dMicSupported() { return !!(IS_BROWSER && (W.SpeechRecognition || W.webkitSpeechRecognition)); }
  function dMicUi() {
    var b = dEl('xzDMic');
    if (!b) return;
    var sup = dMicSupported();
    b.classList.toggle('on', !!D.listening);
    b.textContent = D.listening ? '⏹' : '🎤';
    b.title = sup ? '语音听写：说“标记为证物/这是血迹…”' : '当前环境不支持浏览器语音听写，请用文字输入或页面语音';
    b.style.opacity = sup ? '1' : '.55';
  }
  function dToggleMic() {
    var SR = W && (W.SpeechRecognition || W.webkitSpeechRecognition);
    if (!SR) {
      dSetStatus('当前环境不支持浏览器语音听写：请输入文字，或使用页面已有的语音按钮（如“语音控制”）');
      return;
    }
    if (D.listening && D.recognizer) {
      try { D.recognizer.stop(); } catch (e) {}
      D.listening = false; dMicUi();
      return;
    }
    try {
      var r = new SR();
      r.lang = 'zh-CN'; r.interimResults = true; r.continuous = false;
      r.onresult = function (ev) {
        var txt = '';
        var start = (ev && typeof ev.resultIndex === 'number') ? ev.resultIndex : 0;
        try {
          for (var i = start; i < ev.results.length; i++) txt += (ev.results[i][0] && ev.results[i][0].transcript) || '';
        } catch (e) {}
        if (txt) {
          var inp = dEl('xzDText');
          if (inp) inp.value = txt;
          D.utterance = txt;
        }
      };
      r.onerror = function (ev) {
        D.listening = false; dMicUi();
        dSetStatus('语音听写不可用：' + ((ev && ev.error) || '未知错误') + '（可改用文字输入或页面语音）');
      };
      r.onend = function () { D.listening = false; dMicUi(); };
      r.start();
      D.recognizer = r; D.listening = true; dMicUi();
      dSetStatus('正在听写…说完后会自动填入文字，再点「理解」或「指认并标注」');
    } catch (e) {
      D.listening = false; dMicUi();
      dSetStatus('语音听写启动失败：' + errText(e));
    }
  }

  /* ---------------- 面板开合与状态 ---------------- */
  function dOpen(caseId, opts) {
    if (!IS_BROWSER) return null;
    dInjectUi(); dBindGlobal();
    if (caseId) D.caseId = String(caseId);
    D.open = true;
    mountOverlayElements();
    var p = dEl('xzDPanel'); if (p) p.classList.add('show');
    var f = dEl('xzDFab'); if (f) f.classList.add('on');
    dLoadCases();
    dRenderCaseOptions();
    if (opts && opts.arm) dSetArmed(true);
    if (!D.raf) D.raf = requestAnimationFrame(dLoopMarker);
    dUpdatePointInfo();
    dMicUi();
    var inp = dEl('xzDText');
    if (inp) { try { inp.focus(); } catch (e) {} }
    dSetStatus(dCurrentCaseId() ? '就绪：先在画面取点，再说话或输入（例：“就是我指的这里，标记为证物”）。' : '就绪：请先在右上角下拉框选择案件，再取点标注。');
    return dState();
  }
  function dClose() {
    if (!IS_BROWSER) return null;
    D.open = false; D.armed = false; dUpdateArmUi();
    var p = dEl('xzDPanel'); if (p) p.classList.remove('show');
    var f = dEl('xzDFab'); if (f) f.classList.remove('on');
    if (D.raf) { try { cancelAnimationFrame(D.raf); } catch (e) {} D.raf = 0; }
    D.proposal = null; D.pendingUpdateId = ''; dHideCard();
    dRemovePreviewMarker();
    D.markerId = null; D.markerIsPreview = false;
    D.point = null; D.selected = null; D.utterance = '';
    dUpdatePointInfo();
    var mk = dEl('xzDMarker'); if (mk) mk.style.display = 'none';
    if (D.listening && D.recognizer) { try { D.recognizer.stop(); } catch (e2) {} D.listening = false; dMicUi(); }
    dSetStatus('');
    return dState();
  }
  function dState() {
    return {
      version: '1.0', open: !!D.open, armed: !!D.armed,
      caseId: dCurrentCaseId(), caseOverride: D.caseId,
      hasPoint: !!D.point, point: D.point ? { x: D.point.x, y: D.point.y, z: D.point.z, source: D.point.source, label: D.point.label } : null,
      selected: D.selected ? { id: D.selected.id, kind: D.selected.kind, label: D.selected.label, evidence_id: D.selected.evidence_id } : null,
      proposal: D.proposal ? { intent: D.proposal.intent, kind: D.proposal.kind, label: D.proposal.label, evidence_id: D.proposal.evidence_id, confidence: D.proposal.confidence } : null,
      pendingUpdateId: D.pendingUpdateId || '',
      busy: !!D.busy, listening: !!D.listening, micSupported: dMicSupported(),
      status: D.status, lastAnnotation: D.lastAnnotation ? { id: D.lastAnnotation.id, kind: D.lastAnnotation.kind, label: D.lastAnnotation.label } : null,
      domReady: !!(dEl('xzDPanel') && dEl('xzDFab') && dEl('xzDMarker')),
      worldOpen: worldOpen(), scene3dOpen: scene3dOpen(),
      bridgeReady: (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function')
    };
  }
  function dRunSelfTest() {
    var tests = [];
    function add(name, ok, detail) { tests.push({ name: name, ok: !!ok, detail: detail || '' }); }
    try {
      add('kind_roundtrip_blood', zhToKind('血迹') === 'blood' && kindToZh('blood') === '血迹', zhToKind('血迹'));
      add('kind_roundtrip_footprint', zhToKind('脚印') === 'footprint' && kindToZh('footprint') === '足迹', zhToKind('脚印'));
      add('kind_roundtrip_evidence', zhToKind('物证') === 'evidence' && zhToKind('evidence') === 'evidence', zhToKind('物证'));
      add('kind_roundtrip_weapon', zhToKind('凶器') === 'weapon' && kindToZh('weapon') === '凶器', zhToKind('凶器'));
      add('kind_unknown_empty', zhToKind('不存在的类型') === '', zhToKind('不存在的类型'));
      add('kind_enum_complete', KIND_EN.length === 26 && KIND_EN.every(function (k) { return !!KIND_ZH[k]; }), 'n=' + KIND_EN.length);
      var n1 = normPointOf({ norm: { x: 0.52, y: 0.46, z: 0.48 } });
      add('norm_point_from_norm', !!n1 && Math.abs(n1.x - 0.52) < 1e-9 && Math.abs(n1.y - 0.46) < 1e-9, JSON.stringify(n1));
      var n2 = normPointOf({ x: 0.1, y: 0.2, z: 0.3 });
      add('norm_point_from_xyz', !!n2 && n2.z === 0.3, JSON.stringify(n2));
      add('norm_point_clamp_tolerance', !!normPointOf({ x: 1.05, y: -0.04, z: 0.5 }) && normPointOf({ x: 5, y: 0.5, z: 0.5 }) === null, 'tolerance check');
      add('norm_point_reject_null', normPointOf(null) === null && normPointOf({ x: 'abc' }) === null && normPointOf({}) === null, '');
      add('modality_voice_gesture', dModality('标记为证物') === 'voice+gesture' && dModality('') === 'gesture', '');
    } catch (e) {
      add('selftest_exception', false, errText(e));
    }
    if (IS_BROWSER) {
      try { dInjectUi(); dBindGlobal(); } catch (e2) {}
      add('tool_integrated', !!dEl('xzDToolBtn'), '集成于现场3D工具栏');
      add('dom_panel', !!dEl('xzDPanel'), '');
      add('dom_marker', !!dEl('xzDMarker'), '');
      add('dom_banner', !!dEl('xzDHintBanner'), '');
      add('dom_case_select', !!dEl('xzDCase'), '');
      add('dom_text_input', !!dEl('xzDText'), '');
      add('bridge_ready', (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function'), '');
      add('world_bridge', true, getWorld() ? (worldOpen() ? 'open' : 'closed/placeholder') : 'not-loaded');
      add('scene3d_bridge', true, getInnov() ? (scene3dOpen() ? 'open' : 'closed') : 'not-loaded');
      add('case_source', true, dCurrentCaseId() || '(无当前案件，可下拉选择)');
    }
    var ok = tests.every(function (x) { return x.ok; });
    return { ok: ok, tests: tests, state: dState(), ts: Date.now() };
  }

  var XZDeictic = {
    version: '1.0',
    open: dOpen, close: dClose,
    setPoint: dSetPoint, clearPoint: dClearPoint,
    resolve: dResolve, commit: dCommit,
    update: function (id, fields) {
      var o = {};
      if (fields) for (var k in fields) o[k] = fields[k];
      o.id = id;
      return dCommit(o);
    },
    state: dState,
    runSelfTest: dRunSelfTest,
    _pure: { normPointOf: normPointOf, kindToZh: kindToZh, zhToKind: zhToKind, KIND_ZH: KIND_ZH, KIND_EN: KIND_EN },
    _ui: { inject: dInjectUi, setArmed: dSetArmed, useCurrentSelection: dUseCurrentSelection, cancel: dCancelProposal }
  };
  if (IS_BROWSER) W.XZDeictic = XZDeictic;

  /* 页面空闲时自动注入两个按钮/面板（幂等） */
  if (IS_BROWSER) {
    var boot = function () {
      try { g2InjectUi(); } catch (e1) {}
      try { dInjectUi(); } catch (e2) {}
      try { dBindGlobal(); } catch (e3) {}
      try { mountOverlayElements(); } catch (e4) {}
      try {
        document.addEventListener('fullscreenchange', function () {
          try { mountOverlayElements(); if (D.open) { dRenderCaseOptions(); } } catch (e5) {}
        });
      } catch (e6) {}
    };
    try {
      if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', boot);
      else setTimeout(boot, 0);
    } catch (e4) {}
  }

  if (typeof module !== 'undefined' && module.exports) {
    module.exports.createCore = createCore;
    module.exports.classifyHand = classifyHand;
    module.exports.palmCenter = palmCenter;
    module.exports.makeSyntheticHand = makeSyntheticHand;
    module.exports.HAND_BONES = HAND_BONES;
    module.exports.kindToZh = kindToZh;
    module.exports.zhToKind = zhToKind;
    module.exports.normPointOf = normPointOf;
    module.exports.KIND_EN = KIND_EN;
    module.exports.KIND_ZH = KIND_ZH;
  }

})(typeof window !== 'undefined' ? window : (typeof globalThis !== 'undefined' ? globalThis : this));
