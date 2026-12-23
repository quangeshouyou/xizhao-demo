/* multimodal_face.js - 犀照「多模态表情 · 唇动 · 唇语线索」本地自研引擎（纯 JS，无外部网络）
 * 定位：纯本地启发式线索引擎，不使用人脸关键点模型（不依赖 mesh/landmark）。
 *       浏览器可选尝试加载本地 MediaPipe FaceDetector（assets/mp/blaze_face_short_range.tflite）
 *       只用于「人脸框」，不可用时降级为 detectBox（亮度/肤色+方差+中心先验）或人工拖框。
 * 重要声明：本模块输出的 blink/brow/mouth/smile/micro_expression_candidate/silent_speech_candidate/
 *           唇语匹配词等均为「观察辅助线索」，基于灰度帧差分与简化口型几何启发式，
 *           不构成情绪判断、测谎结论或事实认定，必须人工复核。
 * 使用：
 *   Node:   var F = require('./multimodal_face.js');
 *   Browser: window.XZMultimodalFace
 */
(function (root, factory) {
  if (typeof module === 'object' && module.exports) module.exports = factory();
  else root.XZMultimodalFace = factory();
})(typeof self !== 'undefined' ? self : this, function () {
  'use strict';

  /* ===================== 常量与默认配置 ===================== */
  var DEFAULTS = {
    GW: 40, GH: 30,              /* 下采样网格：宽 40 × 高 30 */
    DIV: 64,                     /* 帧差归一化基准（经验增益） */
    baseAlpha: 0.02,             /* 中性基线 EMA 系数 */
    motionGate: 0.06,            /* 全图平均运动低于该值才更新基线（防拖影） */
    darkDelta: 20,               /* 口型暗区阈值：低于参考亮度 20 视为暗区 */
    minContrast: 26,             /* 嘴区对比度不足则不测口型几何 */
    /* 各区域为 box 内相对坐标 [x0,y0,x1,y1] */
    rels: {
      EYE_L: [0.16, 0.25, 0.46, 0.45], EYE_R: [0.54, 0.25, 0.84, 0.45],
      BROW_L: [0.16, 0.13, 0.46, 0.33], BROW_R: [0.54, 0.13, 0.84, 0.33],
      BROW_UP: [0.18, 0.13, 0.82, 0.235], BROW_LO: [0.18, 0.235, 0.82, 0.335],
      MOUTH: [0.28, 0.62, 0.72, 0.92], MOUTH_CT: [0.42, 0.62, 0.58, 0.92],
      MOUTH_CL: [0.28, 0.64, 0.40, 0.90], MOUTH_CR: [0.60, 0.64, 0.72, 0.90],
      CHEEK_L: [0.18, 0.45, 0.42, 0.65], CHEEK_R: [0.58, 0.45, 0.82, 0.65]
    },
    blink: { on: 0.13, off: 0.065, minDur: 30, maxDur: 400 },
    brow: { on: 0.10, off: 0.05, sustain: 2 },
    mouthOpen: { on: 0.32, off: 0.20 },
    mouthWide: { on: 0.14, off: 0.06, sustain: 2 },
    smile: { on: 0.35, off: 0.18, sustain: 2 },
    /* 微表情候选：弱短脉冲（3-12 帧内升至基线阈值以上且幅度弱，随后回落，局部性） */
    micro: {
      on: 0.085, off: 0.045, weakMin: 0.10, weakMax: 0.32,
      minFrames: 3, maxFrames: 12, maxFall: 12,
      localityAbs: 0.08, localityRatio: 0.55
    },
    /* 静音说话：滑动窗口内规律开合周期 */
    silent: { windowMs: 2500, minCycles: 2, ampMin: 0.18, audioLow: 0.05 },
    templateThreshold: 0.15,     /* 唇语 DTW 距离阈值，高于此值返回 word:null 不猜 */
    eventMinGap: {
      blink: 120, brow_move: 250, mouth_open: 220, mouth_close: 220,
      mouth_wide: 400, mouth_corner_up: 300, micro_expression_candidate: 600,
      silent_speech_candidate: 1800, lip_active: 1800
    }
  };

  /* ===================== 通用小工具 ===================== */
  function clamp(v, a, b) { v = +v; if (!isFinite(v)) return a; return v < a ? a : (v > b ? b : v); }
  function r3(v) { return Math.round(clampNum(v) * 1000) / 1000; }
  function r4(v) { return Math.round(clampNum(v) * 10000) / 10000; }
  function clampNum(v) { v = +v; return isFinite(v) ? v : 0; }
  function pct(arr, p) {
    if (!arr || !arr.length) return 0;
    var a = arr.slice().sort(function (x, y) { return x - y; });
    var i = Math.max(0, Math.min(a.length - 1, Math.floor(p * (a.length - 1))));
    return a[i];
  }
  function mergeCfg(user) {
    /* 浅合并 + rels / micro / blink 等子对象合并，避免覆盖默认值 */
    var out = {}, k;
    for (k in DEFAULTS) if (Object.prototype.hasOwnProperty.call(DEFAULTS, k)) out[k] = DEFAULTS[k];
    user = user || {};
    for (k in user) {
      if (!Object.prototype.hasOwnProperty.call(user, k)) continue;
      var dv = DEFAULTS[k];
      if (dv && typeof dv === 'object' && !Array.isArray(dv) && user[k] && typeof user[k] === 'object' && !Array.isArray(user[k])) {
        var m = {}, kk;
        for (kk in dv) if (Object.prototype.hasOwnProperty.call(dv, kk)) m[kk] = dv[kk];
        for (kk in user[k]) if (Object.prototype.hasOwnProperty.call(user[k], kk)) m[kk] = user[k][kk];
        out[k] = m;
      } else out[k] = user[k];
    }
    out._raw = user;
    return out;
  }

  /* ===================== 网格采样与矩形映射 ===================== */
  function sampleGrid(gray, w, h, box, GW, GH) {
    var bx = box.x, by = box.y, bw = box.w, bh = box.h;
    if (!(bw > 2) || !(bh > 2)) return null;
    var grid = new Float32Array(GW * GH);
    var gy, gx;
    for (gy = 0; gy < GH; gy++) {
      var sy0 = by + (gy / GH) * bh, sy1 = by + ((gy + 1) / GH) * bh;
      var y0 = Math.floor(sy0), y1 = Math.ceil(sy1);
      if (y0 < 0) y0 = 0; if (y1 > h) y1 = h;
      if (y1 <= y0) y1 = Math.min(h, y0 + 1);
      if (y0 >= h || y1 <= 0) { y0 = Math.max(0, Math.min(h - 1, y0)); y1 = Math.min(h, y0 + 1); }
      for (gx = 0; gx < GW; gx++) {
        var sx0 = bx + (gx / GW) * bw, sx1 = bx + ((gx + 1) / GW) * bw;
        var x0 = Math.floor(sx0), x1 = Math.ceil(sx1);
        if (x0 < 0) x0 = 0; if (x1 > w) x1 = w;
        if (x1 <= x0) x1 = Math.min(w, x0 + 1);
        if (x0 >= w || x1 <= 0) { x0 = Math.max(0, Math.min(w - 1, x0)); x1 = Math.min(w, x0 + 1); }
        var s = 0, n = 0, y, x;
        for (y = y0; y < y1; y++) {
          var row = y * w;
          for (x = x0; x < x1; x++) { s += gray[row + x]; n++; }
        }
        grid[gy * GW + gx] = n ? (s / n) : 0;
      }
    }
    return grid;
  }

  function gridRect(rel, GW, GH) {
    var gx0 = Math.max(0, Math.min(GW - 1, Math.floor(rel[0] * GW)));
    var gx1 = Math.max(gx0 + 1, Math.min(GW, Math.ceil(rel[2] * GW)));
    var gy0 = Math.max(0, Math.min(GH - 1, Math.floor(rel[1] * GH)));
    var gy1 = Math.max(gy0 + 1, Math.min(GH, Math.ceil(rel[3] * GH)));
    return { x0: gx0, y0: gy0, x1: gx1, y1: gy1 };
  }
  function makeRects(rels, GW, GH) {
    var R = {}, k;
    for (k in rels) if (Object.prototype.hasOwnProperty.call(rels, k)) R[k] = gridRect(rels[k], GW, GH);
    return R;
  }

  /* 区域统计：diff=与上一帧帧差均值；base=与中性基线差均值（均 /DIV 并 clamp 0..1） */
  function rectStat(cur, prev, base, rc, GW, DIV) {
    var n = 0, sd = 0, sb = 0, y, x;
    for (y = rc.y0; y < rc.y1; y++) {
      var off = y * GW;
      for (x = rc.x0; x < rc.x1; x++) {
        var i = off + x;
        sd += Math.abs(cur[i] - prev[i]);
        sb += Math.abs(cur[i] - base[i]);
        n++;
      }
    }
    if (!n) return { diff: 0, base: 0 };
    return { diff: clamp(sd / n / DIV, 0, 1), base: clamp(sb / n / DIV, 0, 1) };
  }
  /* 区域「变暗量」：相对基线变暗（用于判别眉毛上移/下压方向） */
  function darkenStat(cur, base, rc, GW, DIV) {
    var n = 0, s = 0, y, x;
    for (y = rc.y0; y < rc.y1; y++) {
      var off = y * GW;
      for (x = rc.x0; x < rc.x1; x++) {
        var i = off + x, d = base[i] - cur[i];
        if (d > 0) s += d;
        n++;
      }
    }
    return n ? clamp(s / n / DIV, 0, 1) : 0;
  }
  function combine(st) { return clamp(0.65 * st.diff + 0.35 * st.base, 0, 1); }

  /* ===================== 嘴区口型几何（当前帧） ===================== */
  function mouthGeom(cur, R, GW, GH, cfg) {
    var rc = R.MOUTH, y, x, i;
    var vals = [];
    for (y = rc.y0; y < rc.y1; y++) {
      var off = y * GW;
      for (x = rc.x0; x < rc.x1; x++) vals.push(cur[off + x]);
    }
    var ref = pct(vals, 0.9), mn = vals[0];
    for (i = 1; i < vals.length; i++) if (vals[i] < mn) mn = vals[i];
    var out = { openness: 0, width: 0, roundness: 0, cyL: null, cyR: null, ref: ref, contrast: ref - mn };
    if (ref - mn < cfg.minContrast) return out;
    var dthr = ref - cfg.darkDelta;
    /* 中央垂直暗区占比 → openness */
    var ct = R.MOUTH_CT, nRows = ct.y1 - ct.y0, nCols = ct.x1 - ct.x0, rows = 0;
    for (y = ct.y0; y < ct.y1; y++) {
      var dc = 0; var off2 = y * GW;
      for (x = ct.x0; x < ct.x1; x++) if (cur[off2 + x] < dthr) dc++;
      if (nCols && dc / nCols >= 0.34) rows++;
    }
    var opennessRaw = nRows ? rows / nRows : 0;
    /* 暗区横向宽度 → width */
    var nC = rc.x1 - rc.x0, nR = rc.y1 - rc.y0, cols = 0;
    for (x = rc.x0; x < rc.x1; x++) {
      var dr = 0;
      for (y = rc.y0; y < rc.y1; y++) if (cur[y * GW + x] < dthr) dr++;
      if (nR && dr / nR >= 0.08) cols++;
    }
    var widthRaw = nC ? cols / nC : 0;
    /* 嘴角暗区质心（相对 box 高度坐标，越小越高 = 嘴角上提） */
    function centroid(cr) {
      var ws = 0, ys = 0;
      for (var yy = cr.y0; yy < cr.y1; yy++) {
        for (var xx = cr.x0; xx < cr.x1; xx++) {
          var wgt = ref - cur[yy * GW + xx];
          if (wgt > 4) { ws += wgt; ys += wgt * (yy + 0.5); }
        }
      }
      return ws < 1 ? null : (ys / ws) / GH;
    }
    out.cyL = centroid(R.MOUTH_CL);
    out.cyR = centroid(R.MOUTH_CR);
    out.openness = clamp(opennessRaw * 1.2, 0, 1);
    out.width = clamp(widthRaw, 0, 1);
    out.roundness = clamp(out.openness / (out.width + 0.15) * 0.8, 0, 1);
    return out;
  }

  /* ===================== 状态 ===================== */
  var _st = null;
  var _templates = []; /* 唇语词模板：跨帧/跨会话持久（reset 不清空模板） */

  function createState(cfg) {
    var c = mergeCfg(cfg);
    var st = {
      cfg: c, frame: 0, prev: null, base: null,
      rects: makeRects(c.rels, c.GW, c.GH),
      blink: { active: false, t0: 0, peak: 0 },
      lastBlinkT: -1e9, blinkCue: 0, blinkStrength: 0,
      brow: { dir: null, count: 0 },
      upDark: 0, loDark: 0,
      mouth: { open: false, wideCount: 0, smileCount: 0, smilePeak: 0 },
      shape: null,           /* 中性口型基线 {width, cyL, cyR} */
      micro: {},             /* 各区域微表情状态机 */
      hist: [],              /* 最近逐帧各区域 diff 能量（局部性判定） */
      lipHist: [],           /* 最近口型特征（供静音说话/唇语） */
      cycles: [],            /* 开合周期记录 [{t, amp}] */
      lipOpen: false, cycAmp: 0,
      audio: { set: false, rms: null },
      cool: {}               /* 事件冷却 */
    };
    ['eye', 'brow', 'mouth', 'cheek'].forEach(function (rn) {
      st.micro[rn] = { in: false, start: 0, peak: 0, peakAt: 0 };
    });
    return st;
  }

  function init(config) {
    _st = createState(config || {});
    return _st;
  }
  function reset() { return init(_st && _st.cfg && _st.cfg._raw ? _st.cfg._raw : null); }

  /* 事件发射（带去抖冷却）：冷却期内不重复入列，但仍返回 false */
  function emitEvent(st, list, type, tMs, o) {
    o = o || {};
    var gap = (st.cfg.eventMinGap && st.cfg.eventMinGap[type]) || 150;
    var key = type + ':' + (o.region || '');
    var last = st.cool[key];
    if (last != null && tMs - last < gap) return false;
    st.cool[key] = tMs;
    var ev = {
      type: type, t: Math.round(tMs * 10) / 10,
      strength: r3(o.strength == null ? 0 : o.strength),
      confidence: r3(o.confidence == null ? 0 : o.confidence),
      region: o.region || '', note: o.note || ''
    };
    if (o.direction != null) ev.direction = o.direction;
    list.push(ev);
    return true;
  }

  function zeroCues() { return { blink: 0, mouth_open: 0, mouth_wide: 0, smile: 0, frown: 0, brow_raise: 0 }; }
  function zeroRegions() { return { eye: 0, brow: 0, mouth: 0, cheek: 0 }; }
  function zeroLip() { return { openness: 0, width: 0, roundness: 0, shape: [0, 0, 0, 0, 0, 0] }; }

  /* ===================== 核心：逐帧分析 ===================== */
  function analyzeFrame(gray, w, h, box, tMs) {
    if (!_st) init();
    var st = _st, c = st.cfg, GW = c.GW, GH = c.GH;
    if (tMs == null || !isFinite(tMs)) tMs = st.frame * 33.3333;
    st.frame++;
    var events = [];
    var zeroRes = {
      face: false, regions: zeroRegions(), cues: zeroCues(), events: events,
      lip: zeroLip(), silent_speech: false, lip_active: false, t: Math.round(tMs * 10) / 10
    };
    if (!gray || !w || !h || w * h > gray.length) return zeroRes;
    if (!box || !(box.w > 2) || !(box.h > 2)) return zeroRes;
    var grid = sampleGrid(gray, w, h, box, GW, GH);
    if (!grid) return zeroRes;

    /* ---- 首帧：建立 prev/base/口型基线 ---- */
    if (!st.prev) {
      st.prev = grid; st.base = new Float32Array(grid);
      var g0 = mouthGeom(grid, st.rects, GW, GH, c);
      /* 嘴角质心基线：首帧未检出口角暗区时回退到嘴区中线 0.78 */
      st.shape = {
        width: g0.width,
        cyL: g0.cyL == null ? 0.78 : g0.cyL,
        cyR: g0.cyR == null ? 0.78 : g0.cyR
      };
      var lip0 = {
        openness: r3(g0.openness), width: r3(g0.width), roundness: r3(g0.roundness),
        shape: [r3(g0.openness), r3(g0.width), r3(g0.roundness), 0, 0, 0]
      };
      st.lipHist.push({ t: tMs, openness: g0.openness, width: g0.width, roundness: g0.roundness });
      return {
        face: true, regions: zeroRegions(), cues: zeroCues(), events: [],
        lip: lip0, silent_speech: false, lip_active: false, t: Math.round(tMs * 10) / 10
      };
    }

    var prev = st.prev, base = st.base, R = st.rects, DIV = c.DIV;
    var S = {};
    var names = ['EYE_L', 'EYE_R', 'BROW_L', 'BROW_R', 'BROW_UP', 'BROW_LO', 'MOUTH', 'MOUTH_CT', 'MOUTH_CL', 'MOUTH_CR', 'CHEEK_L', 'CHEEK_R'];
    var ni;
    for (ni = 0; ni < names.length; ni++) S[names[ni]] = rectStat(grid, prev, base, R[names[ni]], GW, DIV);

    var eyeStat = { diff: (S.EYE_L.diff + S.EYE_R.diff) / 2, base: (S.EYE_L.base + S.EYE_R.base) / 2 };
    var browStat = { diff: (S.BROW_L.diff + S.BROW_R.diff) / 2, base: (S.BROW_L.base + S.BROW_R.base) / 2 };
    var cheekStat = { diff: (S.CHEEK_L.diff + S.CHEEK_R.diff) / 2, base: (S.CHEEK_L.base + S.CHEEK_R.base) / 2 };
    var mouthStat = S.MOUTH;
    var diffE = { eye: eyeStat.diff, brow: browStat.diff, mouth: mouthStat.diff, cheek: cheekStat.diff };
    var regions = { eye: r4(combine(eyeStat)), brow: r4(combine(browStat)), mouth: r4(combine(mouthStat)), cheek: r4(combine(cheekStat)) };

    /* ---- 口型几何与基线 ---- */
    var g = mouthGeom(grid, R, GW, GH, c);
    var openness = g.openness, width = g.width;
    var baseW = st.shape.width;
    var upDark = darkenStat(grid, base, R.BROW_UP, GW, DIV);
    var loDark = darkenStat(grid, base, R.BROW_LO, GW, DIV);
    st.upDark = upDark; st.loDark = loDark;

    /* ---- (A) 微表情候选：弱短脉冲状态机（使用逐帧 diff 能量） ---- */
    st.hist.push({ f: st.frame, eye: diffE.eye, brow: diffE.brow, mouth: diffE.mouth, cheek: diffE.cheek });
    if (st.hist.length > 60) st.hist.shift();
    var MIC = c.micro;
    ['eye', 'brow', 'mouth', 'cheek'].forEach(function (rn) {
      var m = st.micro[rn], e = diffE[rn];
      if (!m.in) {
        if (e > MIC.on) { m.in = true; m.start = st.frame; m.peak = e; m.peakAt = st.frame; }
        return;
      }
      if (e > m.peak) { m.peak = e; m.peakAt = st.frame; }
      if (e < MIC.off) {
        var above = st.frame - m.start;       /* 高于阈值的持续帧数 */
        var fall = st.frame - m.peakAt;       /* 峰值后回落帧数 */
        var peak = m.peak;
        var ok = (peak >= MIC.weakMin && peak <= MIC.weakMax &&
                  above >= MIC.minFrames && above <= MIC.maxFrames &&
                  fall >= 1 && fall <= MIC.maxFall);
        /* 局部性：窗口内邻近区域未同时大幅运动 */
        var otherMax = 0, hi, ki;
        for (hi = 0; hi < st.hist.length; hi++) {
          var h = st.hist[hi];
          if (h.f >= m.start) {
            for (ki in diffE) {
              if (ki !== rn && h[ki] > otherMax) otherMax = h[ki];
            }
          }
        }
        var locLimit = Math.max(MIC.localityAbs, MIC.localityRatio * peak);
        if (ok && otherMax > locLimit) ok = false;
        /* 眼区眨眼干扰：刚发生眨眼事件则不计微表情候选 */
        if (ok && rn === 'eye' && (tMs - st.lastBlinkT) < 320) ok = false;
        if (ok) {
          var strength = clamp(peak / MIC.weakMax, 0.1, 1);
          var locScore = clamp(1 - otherMax / Math.max(0.05, locLimit), 0, 1);
          var durScore = clamp(1 - Math.abs(above - 5) / 8, 0, 1);
          var conf = clamp(0.35 + 0.30 * strength + 0.20 * locScore + 0.10 * durScore, 0.3, 0.9);
          var dir;
          if (rn === 'brow') dir = (upDark >= loDark) ? 'up' : 'down';
          else if (rn === 'mouth') dir = openness > 0.25 ? 'open' : 'pucker';
          else if (rn === 'eye') dir = 'compress';
          else dir = 'raise';
          emitEvent(st, events, 'micro_expression_candidate', tMs, {
            region: rn, direction: dir, strength: strength, confidence: conf,
            note: '弱短脉冲·微表情候选线索（局部/短暂/弱幅度），需人工复核，不构成情绪或测谎结论'
          });
        }
        m.in = false;
      } else if (st.frame - m.start > MIC.maxFrames + 6) {
        /* 持续动作（超过最大帧数仍在高位）：不是微表情，重置 */
        m.in = false;
      }
    });

    /* ---- (B) 眨眼：眼区帧差短时峰 + 回落到基线（100-300ms 目标窗，状态机） ---- */
    var b = c.blink, eyeD = diffE.eye;
    if (!st.blink.active) {
      if (eyeD > b.on) { st.blink.active = true; st.blink.t0 = tMs; st.blink.peak = eyeD; }
    } else {
      if (eyeD > st.blink.peak) st.blink.peak = eyeD;
      if (eyeD < b.off) {
        var bdur = tMs - st.blink.t0;
        if (tMs >= st.blink.t0 + b.minDur && bdur <= b.maxDur) {
          var bStrength = clamp(st.blink.peak * 1.6, 0.1, 1);
          var bConf = clamp(0.5 + 0.4 * clamp((st.blink.peak - 0.1) / 0.35, 0, 1), 0.4, 0.9);
          if (bdur < 100 || bdur > 320) bConf *= 0.8;
          if (emitEvent(st, events, 'blink', tMs, {
            region: 'eye', strength: bStrength, confidence: bConf,
            note: '眼区短时运动峰后回落（眨眼线索）'
          })) { st.lastBlinkT = tMs; st.blinkStrength = bStrength; }
        }
        st.blink.active = false;
      } else if (tMs - st.blink.t0 > b.maxDur + 120) {
        st.blink.active = false; /* 眼区持续运动，非眨眼 */
      }
    }
    st.blinkCue = (st.lastBlinkT > -1e8 && tMs - st.lastBlinkT < 700)
      ? clamp(st.blinkStrength * Math.exp(-(tMs - st.lastBlinkT) / 230), 0, 1) : 0;

    /* ---- (C) 眉动/皱眉：眉区相对基线变化 + 上下带明暗方向 ---- */
    var br = c.brow, browE = combine(browStat);
    if (browE > br.on) {
      var browDir = (upDark >= loDark) ? 'up' : 'down';
      if (st.brow.dir === browDir) st.brow.count++; else { st.brow.dir = browDir; st.brow.count = 1; }
      if (st.brow.count >= br.sustain) {
        emitEvent(st, events, 'brow_move', tMs, {
          region: 'brow', direction: browDir,
          strength: clamp(browE * 1.8, 0, 1),
          confidence: clamp(0.5 + browE * 1.2, 0.4, 0.9),
          note: browDir === 'up' ? '眉区上移线索（相对基线）' : '眉区下压/皱眉线索（相对基线）'
        });
      }
    } else if (browE < br.off) { st.brow.count = 0; st.brow.dir = null; }

    /* ---- (D) 嘴部：张嘴/闭合 / 口型变宽 / 嘴角上提（smile） ---- */
    var mo = c.mouthOpen;
    if (!st.mouth.open && openness > mo.on) {
      st.mouth.open = true;
      emitEvent(st, events, 'mouth_open', tMs, {
        region: 'mouth', strength: clamp(openness * 1.15, 0, 1),
        confidence: clamp(0.55 + 0.4 * openness, 0.4, 0.92),
        note: '嘴区中央暗区增大（张口线索）'
      });
    } else if (st.mouth.open && openness < mo.off) {
      st.mouth.open = false;
      emitEvent(st, events, 'mouth_close', tMs, {
        region: 'mouth', strength: clamp(0.4 + (mo.off - openness) + 0.2, 0.2, 1),
        confidence: clamp(0.55 + 0.3 * (mo.off - openness) * 2, 0.4, 0.85),
        note: '嘴区中央暗区回落（闭口线索）'
      });
    }
    var mw = c.mouthWide, wDelta = width - baseW;
    if (wDelta > mw.on) {
      st.mouth.wideCount++;
      if (st.mouth.wideCount >= mw.sustain) {
        emitEvent(st, events, 'mouth_wide', tMs, {
          region: 'mouth', strength: clamp(wDelta * 2.2, 0, 1),
          confidence: clamp(0.5 + wDelta * 1.5, 0.4, 0.85),
          note: '嘴部暗区横向变宽（口型变宽线索）'
        });
      }
    } else if (wDelta < mw.off) st.mouth.wideCount = 0;

    var cornerBase = (S.MOUTH_CL.base + S.MOUTH_CR.base) / 2;
    var liftL = (g.cyL != null) ? (st.shape.cyL - g.cyL) : 0;
    var liftR = (g.cyR != null) ? (st.shape.cyR - g.cyR) : 0;
    var lift = (liftL + liftR) / 2;
    var liftNorm = lift / 0.30; /* 以嘴区高度 0.30 归一（box 相对坐标） */
    var smileRaw = clamp(Math.max(0, liftNorm) * 3.0 + cornerBase * 0.35, 0, 1);
    var sm = c.smile;
    if (smileRaw > sm.on) {
      st.mouth.smileCount++;
      if (smileRaw > st.mouth.smilePeak) st.mouth.smilePeak = smileRaw;
      if (st.mouth.smileCount >= sm.sustain) {
        emitEvent(st, events, 'mouth_corner_up', tMs, {
          region: 'mouth', strength: st.mouth.smilePeak,
          confidence: clamp(0.55 + 0.3 * st.mouth.smilePeak, 0.45, 0.88),
          note: '嘴角暗区质心上移（嘴角上扬线索，非情绪结论）'
        });
      }
    } else if (smileRaw < sm.off) { st.mouth.smileCount = 0; st.mouth.smilePeak = 0; }

    /* 口型/宽度基线：仅在嘴部平稳且闭合状态缓慢更新（避免把张口学成中性） */
    if (mouthStat.diff < 0.05 && openness < 0.25) {
      var a = c.baseAlpha;
      st.shape.width = st.shape.width + a * (width - st.shape.width);
      if (g.cyL != null) st.shape.cyL = st.shape.cyL + a * (g.cyL - st.shape.cyL);
      if (g.cyR != null) st.shape.cyR = st.shape.cyR + a * (g.cyR - st.shape.cyR);
    }

    /* ---- 线索连续值（0-1） ---- */
    var cues = {
      blink: r3(st.blinkCue),
      mouth_open: r3(clamp(openness, 0, 1)),
      mouth_wide: r3(clamp((width - baseW) * 2.0, 0, 1)),
      smile: r3(smileRaw),
      frown: r3(clamp(loDark * 2.2, 0, 1)),
      brow_raise: r3(clamp(upDark * 2.2, 0, 1))
    };

    /* ---- 基线 EMA（仅在整体运动较小时更新） ---- */
    var totalMotion = 0, gi;
    for (gi = 0; gi < grid.length; gi++) totalMotion += Math.abs(grid[gi] - prev[gi]);
    totalMotion = totalMotion / grid.length / DIV;
    if (totalMotion < c.motionGate) {
      var al = c.baseAlpha;
      for (gi = 0; gi < grid.length; gi++) base[gi] = base[gi] + al * (grid[gi] - base[gi]);
    }
    st.prev = grid;

    /* ---- (E) 唇动开合周期与静音说话 ---- */
    var sl = c.silent;
    if (openness > 0.30 && !st.lipOpen) { st.lipOpen = true; st.cycAmp = openness; }
    else if (st.lipOpen) {
      if (openness > st.cycAmp) st.cycAmp = openness;
      if (openness < 0.20) {
        st.lipOpen = false;
        st.cycles.push({ t: tMs, amp: st.cycAmp });
        st.cycAmp = 0;
      }
    }
    /* 修剪窗口外周期 */
    while (st.cycles.length && tMs - st.cycles[0].t > sl.windowMs) st.cycles.shift();
    var cycN = 0, ampSum = 0, ci;
    for (ci = 0; ci < st.cycles.length; ci++) { cycN++; ampSum += st.cycles[ci].amp; }
    var ampMean = cycN ? ampSum / cycN : 0;
    var lipActive = (cycN >= sl.minCycles && ampMean > sl.ampMin);
    var silent = false;
    if (lipActive) {
      if (st.audio.set && st.audio.rms < sl.audioLow) {
        silent = true;
        emitEvent(st, events, 'silent_speech_candidate', tMs, {
          region: 'mouth', strength: clamp(ampMean, 0, 1),
          confidence: clamp(0.5 + 0.25 * clamp(cycN / 4, 0, 1) + 0.1 * clamp(ampMean, 0, 1) + 0.1, 0.45, 0.9),
          note: '规律唇动且音频能量低（rms<' + sl.audioLow + '）→ 静音说话候选线索，需结合现场人工复核'
        });
      } else if (!st.audio.set) {
        emitEvent(st, events, 'lip_active', tMs, {
          region: 'mouth', strength: clamp(ampMean, 0, 1), confidence: 0.5,
          note: '检测到规律唇动；未提供音频能量，无法判断是否“静音说话”（不出静音结论）'
        });
      }
      /* 若提供音频且能量不低：正常说话，不触发静音候选 */
    }

    /* ---- 口型输出与历史 ---- */
    var lip = {
      openness: r3(openness), width: r3(width), roundness: r3(g.roundness),
      shape: [
        r3(openness), r3(width), r3(g.roundness), r3(smileRaw),
        r3(clamp(mouthStat.diff, 0, 1)), r3(clamp(cornerBase * 2, 0, 1))
      ]
    };
    st.lipHist.push({ t: tMs, openness: openness, width: width, roundness: g.roundness });
    if (st.lipHist.length > 120) st.lipHist.shift();

    return {
      face: true, regions: regions, cues: cues, events: events,
      lip: lip, silent_speech: silent, lip_active: lipActive,
      t: Math.round(tMs * 10) / 10
    };
  }

  /* ===================== 音频能量 ===================== */
  function updateAudioEnergy(rms) {
    if (!_st) init();
    if (rms == null || !isFinite(+rms)) { _st.audio.set = false; _st.audio.rms = null; return; }
    _st.audio.set = true;
    _st.audio.rms = clamp(+rms, 0, 1);
  }

  /* ===================== 唇语词模板（DTW） ===================== */
  function normLipSeq(seq) {
    if (!seq || !seq.length) return null;
    var out = [], i;
    for (i = 0; i < seq.length; i++) {
      var f = seq[i];
      if (!f) continue;
      var o, w, r;
      if (Object.prototype.toString.call(f) === '[object Array]') {
        o = +f[0]; w = +f[1]; r = f.length > 2 ? +f[2] : (o / ((isFinite(w) ? w : 0) + 0.15) * 0.8);
      } else {
        o = +f.openness; w = +f.width;
        r = (f.roundness != null && isFinite(+f.roundness)) ? +f.roundness : (o / ((isFinite(w) ? w : 0) + 0.15) * 0.8);
      }
      if (!isFinite(o) || !isFinite(w) || !isFinite(r)) continue;
      out.push([clamp(o, 0, 1), clamp(w, 0, 1), clamp(r, 0, 1)]);
    }
    return out.length ? out : null;
  }
  function featDist(a, b) {
    var d0 = a[0] - b[0], d1 = a[1] - b[1], d2 = a[2] - b[2];
    return Math.sqrt(d0 * d0 + d1 * d1 + d2 * d2) / 1.7320508; /* 归一化到约 0..1 */
  }
  /* DTW：返回平均每步代价（total / (n+m)），相同序列≈0 */
  function dtwDistance(A, B) {
    var n = A.length, m = B.length, i, j;
    var prevRow = new Float64Array(m + 1), curRow = new Float64Array(m + 1);
    for (j = 0; j <= m; j++) prevRow[j] = Infinity;
    prevRow[0] = 0;
    for (i = 1; i <= n; i++) {
      curRow[0] = Infinity;
      for (j = 1; j <= m; j++) {
        var cost = featDist(A[i - 1], B[j - 1]);
        var best = prevRow[j] < curRow[j - 1] ? prevRow[j] : curRow[j - 1];
        if (prevRow[j - 1] < best) best = prevRow[j - 1];
        curRow[j] = cost + best;
      }
      var tmp = prevRow; prevRow = curRow; curRow = tmp;
    }
    var total = prevRow[m];
    return isFinite(total) ? total / (n + m) : Infinity;
  }

  function learnLip(word, lipSeq, tMs) {
    if (!_st) init();
    var w = String(word == null ? '' : word).trim();
    if (!w) return { ok: false, error: '词名为空' };
    if (w.length > 24) return { ok: false, error: '词名过长（≤24字符）' };
    var seq = normLipSeq(lipSeq);
    if (!seq || seq.length < 3) return { ok: false, error: '口型序列过短或无效（至少 3 帧）' };
    var i, replaced = false;
    for (i = 0; i < _templates.length; i++) {
      if (_templates[i].word === w) {
        _templates[i] = { word: w, seq: seq, tMs: tMs == null ? null : +tMs };
        replaced = true; break;
      }
    }
    if (!replaced) _templates.push({ word: w, seq: seq, tMs: tMs == null ? null : +tMs });
    return { ok: true, word: w, frames: seq.length, replaced: replaced };
  }
  function listLipTemplates() {
    if (!_st) init();
    return _templates.map(function (t) { return { word: t.word, frames: t.seq.length, tMs: t.tMs }; });
  }
  function deleteLipTemplate(word) {
    if (!_st) init();
    var w = String(word == null ? '' : word).trim(), i;
    for (i = 0; i < _templates.length; i++) {
      if (_templates[i].word === w) { _templates.splice(i, 1); return true; }
    }
    return false;
  }
  function matchLip(lipSeq, opts) {
    if (!_st) init();
    opts = opts || {};
    var thr = (opts.threshold != null && isFinite(+opts.threshold)) ? +opts.threshold : _st.cfg.templateThreshold;
    var seq = normLipSeq(lipSeq);
    if (!seq || seq.length < 2 || !_templates.length) {
      return { word: null, confidence: 0, distance: Infinity };
    }
    var best = null, bestD = Infinity, usedD = null, i;
    for (i = 0; i < _templates.length; i++) {
      var d = dtwDistance(seq, _templates[i].seq);
      if (opts.word && _templates[i].word !== opts.word) continue;
      if (d < bestD) { bestD = d; best = _templates[i]; }
    }
    if (!best || !isFinite(bestD)) return { word: null, confidence: 0, distance: Infinity };
    if (bestD > thr) {
      return { word: null, confidence: 0, distance: Math.round(bestD * 10000) / 10000, bestWord: best.word, rejected: true };
    }
    /* 置信度映射：距离 0 → 0.95，距离达到阈值 → 0 */
    var conf = clamp(1 - bestD / thr, 0, 1) * 0.95;
    return { word: best.word, confidence: Math.round(conf * 1000) / 1000, distance: Math.round(bestD * 10000) / 10000 };
  }

  /* ===================== 无模型人脸框降级 detectBox ===================== */
  /* 支持灰度 (len=w*h) 或 RGBA/RGB（len=w*h*4 / w*h*3，使用 Y/Cb/Cr 肤色规则）。
   * 灰度模式只能依赖亮度区间 + 连通域 + 中心先验，不可靠，仅作降级；失败返回 null。 */
  function detectBox(img, w, h, opts) {
    if (!img || !w || !h) return null;
    opts = opts || {};
    var ch = 1;
    if (img.length >= w * h * 4) ch = 4;
    else if (img.length >= w * h * 3) ch = 3;
    /* 下采样到约 96 像素宽以内做连通域 */
    var step = Math.max(1, Math.ceil(Math.max(w, h) / 96));
    var sw = Math.floor((w + step - 1) / step), sh = Math.floor((h + step - 1) / step);
    var mask = new Uint8Array(sw * sh), x, y, sx, sy, cnt = 0;
    /* 灰度模式先检查画面动态范围：几乎均匀的画面无法区分人脸与背景，直接返回 null */
    if (ch === 1) {
      var gmin = 255, gmax = 0, gi0;
      for (gi0 = 0; gi0 < w * h; gi0++) { var gv = img[gi0]; if (gv < gmin) gmin = gv; if (gv > gmax) gmax = gv; }
      if (gmax - gmin < 20) return null;
    }
    for (sy = 0; sy < sh; sy++) {
      for (sx = 0; sx < sw; sx++) {
        var ox = Math.min(w - 1, sx * step + (step >> 1));
        var oy = Math.min(h - 1, sy * step + (step >> 1));
        var m = 0;
        if (ch === 1) {
          var g = img[oy * w + ox];
          /* 灰度降级：亮度区间（排除过暗/过曝） */
          if (g >= 70 && g <= 240) m = 1;
        } else {
          var idx = (oy * w + ox) * ch;
          var R = img[idx], G = img[idx + 1], B = img[idx + 2];
          var Y = 0.299 * R + 0.587 * G + 0.114 * B;
          var Cb = 128 - 0.168736 * R - 0.331264 * G + 0.5 * B;
          var Cr = 128 + 0.5 * R - 0.418688 * G - 0.081312 * B;
          /* 经典肤色规则：77<=Cb<=127, 133<=Cr<=173, Y 适中 */
          if (Y >= 55 && Y <= 245 && Cb >= 77 && Cb <= 127 && Cr >= 133 && Cr <= 173) m = 1;
        }
        mask[sy * sw + sx] = m;
        if (m) cnt++;
      }
    }
    if (cnt < sw * sh * 0.01) return null;
    /* 连通域（4 邻域 BFS） */
    var visited = new Uint8Array(sw * sh), best = null, bestScore = 0;
    var stackX = new Int32Array(sw * sh), stackY = new Int32Array(sw * sh);
    for (sy = 0; sy < sh; sy++) {
      for (sx = 0; sx < sw; sx++) {
        var si = sy * sw + sx;
        if (!mask[si] || visited[si]) continue;
        var top = 0;
        stackX[top] = sx; stackY[top] = sy; top++;
        visited[si] = 1;
        var minx = sx, maxx = sx, miny = sy, maxy = sy, area = 0;
        while (top > 0) {
          top--;
          var cx = stackX[top], cy = stackY[top];
          area++;
          if (cx < minx) minx = cx; if (cx > maxx) maxx = cx;
          if (cy < miny) miny = cy; if (cy > maxy) maxy = cy;
          var nb = [[cx - 1, cy], [cx + 1, cy], [cx, cy - 1], [cx, cy + 1]], k;
          for (k = 0; k < 4; k++) {
            var nx = nb[k][0], ny = nb[k][1];
            if (nx < 0 || ny < 0 || nx >= sw || ny >= sh) continue;
            var ni2 = ny * sw + nx;
            if (mask[ni2] && !visited[ni2]) { visited[ni2] = 1; stackX[top] = nx; stackY[top] = ny; top++; }
          }
        }
        var bw = maxx - minx + 1, bh = maxy - miny + 1;
        var bboxArea = bw * bh;
        var fill = area / Math.max(1, bboxArea);
        var areaFrac = area / (sw * sh);
        var aspect = bw / Math.max(1, bh);
        if (areaFrac < 0.012 || areaFrac > 0.92 || fill < 0.30 || aspect < 0.35 || aspect > 2.8) continue;
        var ccx = (minx + maxx) / 2 / sw, ccy = (miny + maxy) / 2 / sh;
        var dist = Math.sqrt((ccx - 0.5) * (ccx - 0.5) + (ccy - 0.5) * (ccy - 0.5));
        var centerPrior = 1 / (1 + dist * 1.6);
        var aspectPrior = 1 - Math.min(1, Math.abs(aspect - 0.85) / 1.6) * 0.5;
        var score = areaFrac * (0.4 + 0.6 * fill) * centerPrior * aspectPrior;
        if (score > bestScore) {
          bestScore = score;
          best = { x0: minx * step, y0: miny * step, x1: Math.min(w, (maxx + 1) * step), y1: Math.min(h, (maxy + 1) * step) };
        }
      }
    }
    if (!best) return null;
    var bw2 = best.x1 - best.x0, bh2 = best.y1 - best.y0;
    if (bw2 < 8 || bh2 < 8) return null;
    return { x: best.x0, y: best.y0, w: bw2, h: bh2 };
  }

  /* ===================== 浏览器会话（摄像头 / FaceDetector / 降级） ===================== */
  var _faceDetector = null, _faceDetectorTried = false;

  /* 尝试加载本地 MediaPipe FaceDetector（仅人脸框，不做关键点）。失败返回 null。 */
  function ensureLocalFaceDetector() {
    if (_faceDetector || _faceDetectorTried) return Promise.resolve(_faceDetector);
    _faceDetectorTried = true;
    if (typeof Promise === 'undefined') return Promise.resolve(null);
    try {
      return import('https://app.local/assets/mp/vision_bundle.mjs').then(function (mod) {
        return mod.FilesetResolver.forVisionTasks('https://app.local/assets/mp/wasm').then(function (fileset) {
          return mod.FaceDetector.createFromOptions(fileset, {
            baseOptions: { modelAssetPath: 'https://app.local/assets/mp/blaze_face_short_range.tflite', delegate: 'CPU' },
            runningMode: 'IMAGE',
            minDetectionConfidence: 0.45
          });
        });
      }).then(function (det) { _faceDetector = det; return det; })
        .catch(function () { _faceDetector = null; return null; });
    } catch (e) { _faceDetector = null; return Promise.resolve(null); }
  }

  function rgbaToGray(rgba, w, h) {
    var out = new Uint8Array(w * h), i, j = 0;
    for (i = 0; i < w * h; i++) {
      var k = i * 4;
      out[i] = (rgba[k] * 77 + rgba[k + 1] * 150 + rgba[k + 2] * 29) >> 8;
    }
    return out;
  }

  function createSession(opts) {
    opts = opts || {};
    var sess = {
      running: false, last: null, box: null, manualBox: null,
      vw: opts.width || 256, vh: opts.height || 192, faceSource: 'none',
      _cb: typeof opts.onEvent === 'function' ? opts.onEvent : null,
      _stream: null, _video: null, _work: null, _wctx: null, _timer: null,
      _audioCtx: null, _analyser: null, _audioData: null,
      _detBusy: false, _frameNo: 0, _time: 0, _lastDetFrame: -100
    };
    sess.onEvent = function (cb) { sess._cb = (typeof cb === 'function') ? cb : null; return sess; };

    function emit(result) {
      if (sess._cb) { try { sess._cb(result); } catch (e) {} }
      return result;
    }

    /* 外部喂帧（已有灰度帧时使用） */
    sess.feedGray = function (gray, w, h, box, tMs) {
      var res = analyzeFrame(gray, w, h, box || sess.manualBox || sess.box, tMs);
      sess.last = { result: res, box: box || sess.manualBox || sess.box, vw: w, vh: h, tMs: tMs, gray: gray };
      return emit(res);
    };

    function processFrame() {
      if (!sess.running || !sess._video || sess._video.readyState < 2) return;
      var vw = sess.vw, vh = sess.vh;
      var work = sess._work, wctx = sess._wctx;
      try { wctx.drawImage(sess._video, 0, 0, vw, vh); } catch (e) { return; }
      var img;
      try { img = wctx.getImageData(0, 0, vw, vh); } catch (e) { return; }
      var rgba = img.data;
      var gray = rgbaToGray(rgba, vw, vh);
      sess._frameNo++;
      var tMs = (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now();

      /* 音频能量（可选） */
      if (sess._analyser && sess._audioData) {
        try {
          sess._analyser.getFloatTimeDomainData(sess._audioData);
          var s = 0, n = sess._audioData.length, i;
          for (i = 0; i < n; i++) s += sess._audioData[i] * sess._audioData[i];
          var rms = Math.sqrt(s / Math.max(1, n));
          updateAudioEnergy(clamp(rms * 2.2, 0, 1)); /* 经验放大，归一化到 0-1 */
        } catch (e2) {}
      } else {
        updateAudioEnergy(null); /* 未启用音频：不提供音频能量 */
      }

      /* 人脸框：手动框 > FaceDetector > detectBox 降级 */
      if (sess.manualBox) {
        sess.box = sess.manualBox; sess.faceSource = 'manual';
      } else if (_faceDetector && sess._frameNo - sess._lastDetFrame >= 5 && !sess._detBusy) {
        sess._detBusy = true; sess._lastDetFrame = sess._frameNo;
        var det = _faceDetector;
        Promise.resolve().then(function () { return det.detect(work); }).then(function (r) {
          sess._detBusy = false;
          var ds = (r && r.detections) ? r.detections : [];
          var best = null, bestA = 0, k;
          for (k = 0; k < ds.length; k++) {
            var bb = ds[k].boundingBox;
            if (!bb) continue;
            var a = bb.width * bb.height;
            if (a > bestA) { bestA = a; best = { x: bb.originX, y: bb.originY, w: bb.width, h: bb.height }; }
          }
          if (best) { sess.box = best; sess.faceSource = 'mediapipe'; }
        }).catch(function () { sess._detBusy = false; });
      } else if (!_faceDetector) {
        /* FaceDetector 不可用（加载失败/加载中）：降级 detectBox，仅偶尔刷新 */
        if (sess._frameNo % 10 === 1 || !sess.box) {
          var db = detectBox(rgba, vw, vh);
          if (db) { sess.box = db; sess.faceSource = 'fallback'; }
        }
      }

      var box = sess.manualBox || sess.box;
      if (sess._video) sess._lastVideoT = tMs;
      var result = analyzeFrame(gray, vw, vh, box, tMs);
      result.box = box ? { x: box.x, y: box.y, w: box.w, h: box.h } : null;
      result.source = sess.faceSource;
      sess.last = { result: result, box: box, vw: vw, vh: vh, tMs: tMs };
      emit(result);
    }

    function loop() {
      if (!sess.running) return;
      var now = (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now();
      var interval = 1000 / (opts.fps || 15);
      if (now - sess._time >= interval) {
        sess._time = now;
        try { processFrame(); } catch (e) {}
      }
      if (typeof requestAnimationFrame === 'function') sess._timer = requestAnimationFrame(loop);
      else sess._timer = setTimeout(loop, 40);
    }

    sess.start = function () {
      if (sess.running) return Promise.resolve(sess);
      if (typeof navigator === 'undefined' || !navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) {
        return Promise.reject(new Error('当前环境无摄像头 API（getUserMedia 不可用）'));
      }
      var vw = sess.vw, vh = sess.vh;
      sess._work = document.createElement('canvas'); sess._work.width = vw; sess._work.height = vh;
      sess._wctx = sess._work.getContext('2d', { willReadFrequently: true });
      var wantAudio = !!opts.audio;
      var constraints = {
        video: { width: { ideal: 320 }, height: { ideal: 240 }, facingMode: 'user' },
        audio: wantAudio
      };
      return navigator.mediaDevices.getUserMedia(constraints).then(function (stream) {
        sess._stream = stream;
        var video = document.createElement('video');
        video.muted = true; video.playsInline = true; video.srcObject = stream;
        sess._video = video;
        if (!opts.faceDetectorDisabled) ensureLocalFaceDetector();
        if (wantAudio) {
          try {
            var AC = window.AudioContext || window.webkitAudioContext;
            if (AC) {
              sess._audioCtx = new AC();
              var src = sess._audioCtx.createMediaStreamSource(stream);
              sess._analyser = sess._audioCtx.createAnalyser();
              sess._analyser.fftSize = 1024;
              sess._audioData = new Float32Array(sess._analyser.fftSize);
              src.connect(sess._analyser);
            }
          } catch (e) {}
        }
        return video.play().catch(function () {}).then(function () {
          sess.running = true; sess._time = 0;
          loop();
          return sess;
        });
      });
    };

    sess.stop = function () {
      sess.running = false;
      if (sess._timer) {
        try { if (typeof cancelAnimationFrame === 'function') cancelAnimationFrame(sess._timer); } catch (e) {}
        try { clearTimeout(sess._timer); } catch (e2) {}
        sess._timer = null;
      }
      try { if (sess._video) { sess._video.pause(); sess._video.srcObject = null; } } catch (e3) {}
      try { if (sess._stream) sess._stream.getTracks().forEach(function (t) { t.stop(); }); } catch (e4) {}
      try { if (sess._audioCtx) sess._audioCtx.close(); } catch (e5) {}
      sess._stream = null; sess._video = null; sess._audioCtx = null; sess._analyser = null;
      updateAudioEnergy(null);
      return sess;
    };

    /* 预览：把最近一帧视频画到目标 canvas，并叠加人脸框与分区 */
    sess.preview = function (canvas) {
      if (!canvas) return;
      var ctx = canvas.getContext('2d');
      var cw = canvas.width, ch = canvas.height;
      var L = sess.last;
      ctx.clearRect(0, 0, cw, ch);
      ctx.fillStyle = '#0b1220';
      ctx.fillRect(0, 0, cw, ch);
      if (sess._video && sess._video.readyState >= 2) {
        try { ctx.drawImage(sess._video, 0, 0, cw, ch); } catch (e) {}
      } else if (L && L.result && L.result.face) {
        ctx.fillStyle = 'rgba(23,38,74,.6)'; ctx.fillRect(0, 0, cw, ch);
      }
      if (!L || !L.box) {
        ctx.fillStyle = 'rgba(255,255,255,.75)'; ctx.font = '12px sans-serif';
        ctx.fillText('未检测到人脸：可尝试拖框或点击「启动」重试', 10, 20);
        return;
      }
      var vw = L.vw || 256, vh = L.vh || 192;
      var sx = cw / vw, sy = ch / vh;
      var bx = L.box.x * sx, by = L.box.y * sy, bw = L.box.w * sx, bh = L.box.h * sy;
      ctx.strokeStyle = 'rgba(245,158,11,.95)'; ctx.lineWidth = 2;
      ctx.strokeRect(bx, by, bw, bh);
      var rels = (_st && _st.cfg && _st.cfg.rels) || DEFAULTS.rels;
      var col = { EYE_L: '#38bdf8', EYE_R: '#38bdf8', BROW_L: '#a78bfa', BROW_R: '#a78bfa', MOUTH: '#f472b6', CHEEK_L: '#34d399', CHEEK_R: '#34d399' };
      var k;
      for (k in col) {
        if (!rels[k]) continue;
        var rr = rels[k];
        ctx.strokeStyle = col[k]; ctx.lineWidth = 1;
        ctx.strokeRect(bx + rr[0] * bw, by + rr[1] * bh, (rr[2] - rr[0]) * bw, (rr[3] - rr[1]) * bh);
      }
      var res = L.result || {};
      var r = res.regions || {};
      var txt = '眼 ' + (r.eye || 0).toFixed(2) + ' 眉 ' + (r.brow || 0).toFixed(2) +
        ' 嘴 ' + (r.mouth || 0).toFixed(2) + ' 颊 ' + (r.cheek || 0).toFixed(2);
      ctx.fillStyle = 'rgba(0,0,0,.55)'; ctx.fillRect(0, ch - 20, cw, 20);
      ctx.fillStyle = '#e2e8f0'; ctx.font = '11px sans-serif';
      ctx.fillText(txt + ' · ' + (L.result && L.result.source || ''), 6, ch - 6);
    };

    return sess;
  }

  /* ===================== 面板（浏览器） ===================== */
  /* __PANEL__ */

  /* ===================== 导出 ===================== */
  var api = {
    init: init,
    reset: reset,
    analyzeFrame: analyzeFrame,
    detectBox: detectBox,
    updateAudioEnergy: updateAudioEnergy,
    learnLip: learnLip,
    listLipTemplates: listLipTemplates,
    deleteLipTemplate: deleteLipTemplate,
    matchLip: matchLip,
    lipTemplates: {
      learn: function (word, seq, tMs) { return learnLip(word, seq, tMs); },
      list: function () { return listLipTemplates(); },
      remove: function (word) { return deleteLipTemplate(word); },
      match: function (seq, opts) { return matchLip(seq, opts); }
    },
    createSession: createSession,
    attachPanel: function (box) { return attachPanel(box); },
    /* 供自测/调试 */
    _internals: {
      DEFAULTS: DEFAULTS, dtwDistance: dtwDistance, normLipSeq: normLipSeq,
      mouthGeom: mouthGeom, sampleGrid: sampleGrid, state: function () { return _st; }
    }
  };
  return api;

  /* ===================== 面板实现（挂起函数声明，ES5 风格） ===================== */
  function attachPanel(box) {
    if (!box || typeof document === 'undefined') return null;
    injectPanelStyle();
    var p = {
      session: null, running: false, events: [], lipBuf: [], startedAt: 0,
      teach: null, templates: [], lastWord: null, audio: false, disposed: false
    };
    var root = el('div', 'xf-root');
    /* 头部 */
    var head = el('div', 'xf-head');
    var title = el('div', 'xf-title', '多模态表情 · 唇动 · 唇语线索（本地自研）');
    var sub = el('div', 'xf-sub', '纯本地灰度差分 + 口型几何启发式 · 不使用人脸关键点模型 · 输出均为线索');
    head.appendChild(title); head.appendChild(sub);
    root.appendChild(head);
    /* 工具栏 */
    var tools = el('div', 'xf-tools');
    var btnStart = el('button', 'xf-btn primary', '启动摄像头');
    var btnStop = el('button', 'xf-btn', '停止');
    btnStop.disabled = true;
    var audioLabel = el('label', 'xf-chk');
    var audioChk = document.createElement('input');
    audioChk.type = 'checkbox';
    audioLabel.appendChild(audioChk);
    audioLabel.appendChild(document.createTextNode(' 启用麦克风能量（静音说话检测）'));
    tools.appendChild(btnStart); tools.appendChild(btnStop); tools.appendChild(audioLabel);
    root.appendChild(tools);
    /* 预览 */
    var stage = el('div', 'xf-stage');
    var canvas = document.createElement('canvas');
    canvas.className = 'xf-canvas'; canvas.width = 384; canvas.height = 288;
    stage.appendChild(canvas);
    var stageHint = el('div', 'xf-hint', '预览画布：可直接用鼠标拖拽框选人脸区域（手动框优先于自动检测）');
    stage.appendChild(stageHint);
    root.appendChild(stage);
    var statusLine = el('div', 'xf-status', '未启动。点击「启动摄像头」开始本地分析（数据不出本机）。');
    root.appendChild(statusLine);

    /* 线索条 */
    var cuesBox = el('div', 'xf-cues');
    var cueDefs = [
      ['blink', '眨眼 blink'], ['mouth_open', '张口 mouth_open'], ['mouth_wide', '口型变宽 mouth_wide'],
      ['smile', '嘴角上扬 smile'], ['frown', '皱眉 frown'], ['brow_raise', '抬眉 brow_raise']
    ];
    var cueBars = {};
    cueDefs.forEach(function (d) {
      var row = el('div', 'xf-cue');
      row.appendChild(el('span', 'xf-cue-name', d[1]));
      var track = el('div', 'xf-cue-track');
      var fill = el('div', 'xf-cue-fill');
      track.appendChild(fill);
      row.appendChild(track);
      var val = el('span', 'xf-cue-val', '0.00');
      row.appendChild(val);
      cuesBox.appendChild(row);
      cueBars[d[0]] = { fill: fill, val: val };
    });
    root.appendChild(cuesBox);

    /* 状态卡片 */
    var stateRow = el('div', 'xf-state-row');
    var lipState = el('div', 'xf-card');
    lipState.appendChild(el('div', 'xf-card-h', '唇动状态'));
    var lipStateVal = el('div', 'xf-card-v', '—');
    lipState.appendChild(lipStateVal);
    var silentState = el('div', 'xf-card');
    silentState.appendChild(el('div', 'xf-card-h', '静音说话候选'));
    var silentVal = el('div', 'xf-card-v', '—');
    silentState.appendChild(silentVal);
    var wordState = el('div', 'xf-card');
    wordState.appendChild(el('div', 'xf-card-h', '唇语识别词（模板匹配）'));
    var wordVal = el('div', 'xf-card-v', '—');
    wordState.appendChild(wordVal);
    stateRow.appendChild(lipState); stateRow.appendChild(silentState); stateRow.appendChild(wordState);
    root.appendChild(stateRow);

    /* 事件时间线 */
    var evHead = el('div', 'xf-sec-h', '实时线索事件（本帧新检出 · 去抖/滞回后）');
    root.appendChild(evHead);
    var evList = el('div', 'xf-events');
    evList.appendChild(el('div', 'xf-empty', '暂无事件。'));
    root.appendChild(evList);

    /* 校准录入 */
    var teachBox = el('div', 'xf-teach');
    teachBox.appendChild(el('div', 'xf-sec-h', '唇语词校准（采集 2 秒口型 → 保存为模板）'));
    var teachRow = el('div', 'xf-teach-row');
    var wordInput = document.createElement('input');
    wordInput.className = 'xf-input'; wordInput.type = 'text'; wordInput.maxLength = 24;
    wordInput.placeholder = '输入词名（如：是 / 救命 / 谢谢）';
    var btnTeach = el('button', 'xf-btn', '采集2秒口型');
    var btnCancelTeach = el('button', 'xf-btn', '取消');
    btnCancelTeach.style.display = 'none';
    teachRow.appendChild(wordInput); teachRow.appendChild(btnTeach); teachRow.appendChild(btnCancelTeach);
    teachBox.appendChild(teachRow);
    var teachStatus = el('div', 'xf-teach-status', '提示：需先启动摄像头，并在 2 秒内按节奏做该词的口型动作；内置模板为空，词形完全依赖校准，属简化口型匹配。');
    teachBox.appendChild(teachStatus);
    var tmplList = el('div', 'xf-tmpls');
    teachBox.appendChild(tmplList);
    root.appendChild(teachBox);

    /* 免责声明 */
    var disc = el('div', 'xf-disc',
      '免责声明：本面板输出仅作办案沟通/观察辅助线索，不构成情绪判断、测谎或事实认定，须人工复核。' +
      '表情为灰度差分的近似动作线索；微表情候选仅是弱短脉冲统计；唇语为简化口型模板匹配（需校准），受光照、角度、遮挡、个体差异影响很大；' +
      '静音说话判断依赖音频能量输入；人脸框本地 FaceDetector 不可用时退化为简易亮度/肤色检测，可能失败，可手动拖框。');
    root.appendChild(disc);

    /* ---- 事件渲染 ---- */
    function renderEvents() {
      clear(evList);
      if (!p.events.length) { evList.appendChild(el('div', 'xf-empty', '暂无事件。')); return; }
      p.events.forEach(function (e2) {
        var row = el('div', 'xf-ev');
        row.appendChild(el('span', 'xf-ev-t', '+' + (e2.relMs / 1000).toFixed(1) + 's'));
        row.appendChild(el('span', 'xf-ev-type', e2.type));
        row.appendChild(el('span', 'xf-ev-meta', (e2.region || '-') + (e2.direction ? '/' + e2.direction : '') +
          ' · 强度 ' + (+e2.strength).toFixed(2) + ' · 置信 ' + (+e2.confidence).toFixed(2)));
        if (e2.note) row.appendChild(el('span', 'xf-ev-note', e2.note));
        evList.appendChild(row);
      });
    }
    function renderTemplates() {
      clear(tmplList);
      var list = listLipTemplates();
      if (!list.length) { tmplList.appendChild(el('div', 'xf-empty', '暂无识别模板。')); return; }
      list.forEach(function (t) {
        var row = el('div', 'xf-tmpl');
        row.appendChild(el('span', 'xf-tmpl-w', t.word + '（' + t.frames + ' 帧）'));
        var del = el('button', 'xf-btn small', '删除');
        del.onclick = function () {
          deleteLipTemplate(t.word);
          renderTemplates();
          setTeachStatus('已删除模板：' + t.word, '');
        };
        row.appendChild(del);
        tmplList.appendChild(row);
      });
    }
    function setTeachStatus(txt, cls) {
      teachStatus.textContent = txt;
      teachStatus.className = 'xf-teach-status' + (cls ? ' ' + cls : '');
    }
    function setStatus(txt, cls) {
      statusLine.textContent = txt;
      statusLine.className = 'xf-status' + (cls ? ' ' + cls : '');
    }

    /* ---- 每帧结果处理 ---- */
    function onResult(res) {
      if (p.disposed) return;
      if (p.session) p.session.preview(canvas);
      if (!res || !res.face) {
        setStatus('未检测到人脸框。请调整位置/光线，或在预览画布上鼠标拖拽手动框选人脸。', 'warn');
        return;
      }
      var cues = res.cues || {};
      for (var k in cueBars) {
        if (!Object.prototype.hasOwnProperty.call(cueBars, k)) continue;
        var v = clamp(cues[k] || 0, 0, 1);
        cueBars[k].fill.style.width = Math.round(v * 100) + '%';
        cueBars[k].val.textContent = v.toFixed(2);
      }
      var now = (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now();
      var relMs = p.startedAt ? (now - p.startedAt) : 0;

      /* 事件入时间线 */
      if (res.events && res.events.length) {
        res.events.forEach(function (ev) {
          var item = {};
          for (var kk in ev) if (Object.prototype.hasOwnProperty.call(ev, kk)) item[kk] = ev[kk];
          item.relMs = relMs;
          p.events.unshift(item);
        });
        if (p.events.length > 40) p.events.length = 40;
        renderEvents();
      }

      /* 唇动 / 静音 */
      lipStateVal.textContent = res.lip_active
        ? ('检测到规律唇动（当前 openness ' + (+res.lip.openness).toFixed(2) + '，width ' + (+res.lip.width).toFixed(2) + '）')
        : ('未达规律唇动阈值（当前 openness ' + (+(res.lip && res.lip.openness) || 0).toFixed(2) + '）');
      silentVal.textContent = res.silent_speech
        ? '静音说话候选（线索）：规律唇动 + 音频能量低，需人工复核'
        : (res.lip_active ? (p.audio ? '有唇动，但音频能量不低 → 按正常说话处理（未触发静音候选）' : '有唇动，但未启用麦克风 → 不出“静音说话”结论')
          : '—');

      /* 唇语滚动缓冲与匹配 */
      var lip = res.lip || {};
      p.lipBuf.push({ openness: +lip.openness || 0, width: +lip.width || 0, roundness: +lip.roundness || 0 });
      if (p.lipBuf.length > 45) p.lipBuf.shift();
      if (p.lipBuf.length >= 8 && (p.lipBuf.length % 6 === 0)) {
        var m = matchLip(p.lipBuf);
        if (m && m.word) {
          p.lastWord = { word: m.word, confidence: m.confidence, distance: m.distance, relMs: relMs };
          wordVal.textContent = '「' + m.word + '」 置信度 ' + Math.round(m.confidence * 100) + '%（模板距离 ' + m.distance + '）';
          wordVal.className = 'xf-card-v ok';
        } else if (p.lastWord && (now - (p.lastWord.at || 0)) > 2500) {
          /* 过期清空 */
        } else {
          wordVal.textContent = '未匹配（距离超阈值不猜测）';
          wordVal.className = 'xf-card-v';
        }
        if (p.lastWord && p.lastWord.word === (m && m.word)) p.lastWord.at = now;
      }

      /* 模板采集 */
      if (p.teach && p.teach.active) {
        p.teach.buf.push({ openness: +lip.openness || 0, width: +lip.width || 0, roundness: +lip.roundness || 0 });
        var remain = 2000 - (now - p.teach.t0);
        setTeachStatus('正在采集「' + p.teach.word + '」… 已采集 ' + p.teach.buf.length + ' 帧，剩余 ' + Math.max(0, Math.round(remain / 100)) / 10 + ' 秒', '');
        if (remain <= 0) finishTeach();
      }
      setStatus('运行中 · 人脸框来源：' + (res.source || '自动') + ' · 唇动 openness ' + (+(res.lip && res.lip.openness) || 0).toFixed(2), 'ok');
    }

    function finishTeach() {
      var t = p.teach;
      if (!t) return;
      p.teach = null;
      btnCancelTeach.style.display = 'none';
      if (t.buf.length < 5) { setTeachStatus('采集帧数过少（' + t.buf.length + ' 帧），校准失败，请重试。', 'err'); return; }
      var r = learnLip(t.word, t.buf);
      if (r && r.ok) { setTeachStatus('已保存模板「' + r.word + '」（' + r.frames + ' 帧' + (r.replaced ? '，覆盖旧模板' : '') + '）。', 'ok'); renderTemplates(); }
      else setTeachStatus('校准失败：' + ((r && r.error) || '未知错误'), 'err');
    }

    /* ---- 交互 ---- */
    btnStart.onclick = function () {
      if (p.running) return;
      btnStart.disabled = true;
      setStatus('正在请求摄像头权限…', '');
      p.audio = !!audioChk.checked;
      p.session = createSession({ fps: 15, width: 256, height: 192, audio: p.audio });
      p.session.onEvent(onResult);
      init();
      p.session.start().then(function () {
        if (p.disposed) { p.session.stop(); return; }
        p.running = true; p.startedAt = (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now();
        btnStart.disabled = true; btnStop.disabled = false;
        p.events = []; p.lipBuf = []; p.lastWord = null;
        renderEvents();
        setStatus('已启动。本地分析中，输出均为辅助线索，不构成情绪/测谎结论。', 'ok');
      }).catch(function (err) {
        btnStart.disabled = false; btnStop.disabled = true;
        setStatus('摄像头启动失败：' + ((err && err.message) || err) + '（可检查权限/占用；不影响其它面板）', 'err');
        if (p.session) { p.session.stop(); p.session = null; }
      });
    };
    btnStop.onclick = function () {
      if (!p.running) return;
      if (p.teach && p.teach.active) { p.teach = null; btnCancelTeach.style.display = 'none'; setTeachStatus('已取消模板采集。', ''); }
      if (p.session) p.session.stop();
      p.running = false; btnStart.disabled = false; btnStop.disabled = true;
      setStatus('已停止。', '');
    };
    btnTeach.onclick = function () {
      if (!p.running) { setTeachStatus('请先启动摄像头，再采集口型。', 'err'); return; }
      var w = String(wordInput.value || '').trim();
      if (!w) { setTeachStatus('请先输入词名。', 'err'); try { wordInput.focus(); } catch (e) {} return; }
      p.teach = { active: true, word: w, buf: [], t0: (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now() };
      btnCancelTeach.style.display = '';
      setTeachStatus('开始采集「' + w + '」口型 2 秒…', 'ok');
    };
    btnCancelTeach.onclick = function () {
      if (p.teach) { p.teach = null; setTeachStatus('已取消模板采集。', ''); }
      btnCancelTeach.style.display = 'none';
    };

    /* 手动拖框 */
    var drag = null;
    function canvasPos(ev) {
      var r = canvas.getBoundingClientRect();
      var x = (ev.clientX - r.left) * (canvas.width / Math.max(1, r.width));
      var y = (ev.clientY - r.top) * (canvas.height / Math.max(1, r.height));
      return { x: x, y: y };
    }
    canvas.onmousedown = function (ev) {
      if (!p.session) return;
      var pos = canvasPos(ev); drag = { x0: pos.x, y0: pos.y, x1: pos.x, y1: pos.y };
      ev.preventDefault();
    };
    canvas.onmousemove = function (ev) {
      if (!drag) return;
      var pos = canvasPos(ev); drag.x1 = pos.x; drag.y1 = pos.y;
    };
    canvas.onmouseup = function (ev) {
      if (!drag || !p.session) { drag = null; return; }
      var pos = canvasPos(ev); drag.x1 = pos.x; drag.y1 = pos.y;
      var cw = canvas.width, ch = canvas.height;
      var sx = (p.session.vw || 256) / cw, sy = (p.session.vh || 192) / ch;
      var x0 = Math.min(drag.x0, drag.x1) * sx, x1 = Math.max(drag.x0, drag.x1) * sx;
      var y0 = Math.min(drag.y0, drag.y1) * sy, y1 = Math.max(drag.y0, drag.y1) * sy;
      drag = null;
      if (x1 - x0 >= 16 && y1 - y0 >= 16) {
        p.session.manualBox = { x: x0, y: y0, w: x1 - x0, h: y1 - y0 };
        p.session.faceSource = 'manual';
        setStatus('已设置手动人脸框（' + Math.round(x1 - x0) + '×' + Math.round(y1 - y0) + '）。', 'ok');
      }
    };

    box.appendChild(root);
    renderTemplates();
    p.root = root;
    return root;
  }

  function injectPanelStyle() {
    if (typeof document === 'undefined') return;
    var id = 'xzMultimodalFaceStyle';
    if (document.getElementById(id)) return;
    var s = document.createElement('style');
    s.id = id;
    s.textContent = [
      '.xf-root{margin:6px 0 4px;border:1px solid rgba(245,158,11,.38);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(253,251,246,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.xf-root *{box-sizing:border-box}',
      '.xf-head{display:flex;flex-direction:column;gap:2px}',
      '.xf-title{font-size:14px;font-weight:700}',
      '.xf-sub{font-size:10.5px;color:#7a879f}',
      '.xf-tools{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.xf-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.xf-btn:hover{border-color:rgba(245,158,11,.6);color:#92400e;background:rgba(245,158,11,.07)}',
      '.xf-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.xf-btn.primary{background:linear-gradient(120deg,#d97706,#f59e0b);border-color:transparent;color:#fff;font-weight:700}',
      '.xf-btn.small{height:22px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.xf-chk{font-size:11px;color:#44506a;display:flex;align-items:center;gap:3px;cursor:pointer}',
      '.xf-stage{display:flex;flex-direction:column;gap:4px}',
      '.xf-canvas{width:100%;max-width:384px;height:auto;aspect-ratio:4/3;border-radius:10px;border:1px solid rgba(23,38,74,.14);background:#0b1220;cursor:crosshair;display:block}',
      '.xf-hint{font-size:10px;color:#8b96ab}',
      '.xf-status{font-size:11px;color:#44506a;white-space:pre-wrap}',
      '.xf-status.err{color:#a32857}.xf-status.ok{color:#1e7d4f}.xf-status.warn{color:#8a6415}',
      '.xf-cues{display:flex;flex-direction:column;gap:4px}',
      '.xf-cue{display:flex;align-items:center;gap:8px;font-size:11px}',
      '.xf-cue-name{width:120px;color:#44506a;flex:none}',
      '.xf-cue-track{flex:1;height:8px;border-radius:5px;background:rgba(23,38,74,.08);overflow:hidden}',
      '.xf-cue-fill{height:100%;width:0%;border-radius:5px;background:linear-gradient(90deg,#f59e0b,#ef4444);transition:width .08s linear}',
      '.xf-cue-val{width:34px;text-align:right;font-variant-numeric:tabular-nums;color:#334155;flex:none}',
      '.xf-state-row{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:8px}',
      '.xf-card{border:1px solid rgba(23,38,74,.09);border-radius:10px;background:#fff;padding:7px 9px;display:flex;flex-direction:column;gap:2px;min-width:0}',
      '.xf-card-h{font-size:10px;font-weight:700;color:#7a879f;text-transform:none}',
      '.xf-card-v{font-size:11px;color:#1b2436;word-break:break-word}',
      '.xf-card-v.ok{color:#1e7d4f;font-weight:700}',
      '.xf-sec-h{font-size:11px;font-weight:700;color:#44506a}',
      '.xf-events{max-height:160px;overflow:auto;border:1px solid rgba(23,38,74,.08);border-radius:10px;background:#fff;padding:6px 8px;display:flex;flex-direction:column;gap:4px}',
      '.xf-ev{display:flex;gap:6px;flex-wrap:wrap;align-items:baseline;font-size:10.5px;border-bottom:1px dashed rgba(23,38,74,.07);padding-bottom:3px}',
      '.xf-ev-t{color:#8b96ab;font-variant-numeric:tabular-nums;flex:none}',
      '.xf-ev-type{font-weight:700;color:#92400e}',
      '.xf-ev-meta{color:#51607a}',
      '.xf-ev-note{color:#8b96ab;width:100%}',
      '.xf-empty{font-size:11px;color:#8b96ab;padding:2px 0}',
      '.xf-teach{border:1px dashed rgba(245,158,11,.5);border-radius:10px;background:rgba(245,158,11,.05);padding:8px 10px;display:flex;flex-direction:column;gap:6px}',
      '.xf-teach-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.xf-input{height:28px;flex:1;min-width:140px;border:1px solid rgba(23,38,74,.16);border-radius:8px;background:#fff;color:#1b2436;font-family:inherit;font-size:12px;padding:0 8px;outline:none}',
      '.xf-input:focus{border-color:rgba(245,158,11,.7);box-shadow:0 0 0 2px rgba(245,158,11,.12)}',
      '.xf-teach-status{font-size:10.5px;color:#6b4a12;white-space:pre-wrap}',
      '.xf-teach-status.ok{color:#1e7d4f}.xf-teach-status.err{color:#a32857}',
      '.xf-tmpls{display:flex;flex-direction:column;gap:4px}',
      '.xf-tmpl{display:flex;align-items:center;gap:6px;font-size:11px;border:1px solid rgba(23,38,74,.08);border-radius:7px;background:#fff;padding:3px 7px}',
      '.xf-tmpl-w{flex:1;word-break:break-word}',
      '.xf-disc{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.16);border:1px solid rgba(234,179,8,.4);border-radius:8px;padding:6px 9px;word-break:break-word;font-weight:600}',
      '@media(max-width:760px){.xf-state-row{grid-template-columns:1fr}}'
    ].join('\n');
    (document.head || document.documentElement).appendChild(s);
  }
  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text != null) e.textContent = String(text);
    return e;
  }
  function clear(n) { while (n && n.firstChild) n.removeChild(n.firstChild); }
});
