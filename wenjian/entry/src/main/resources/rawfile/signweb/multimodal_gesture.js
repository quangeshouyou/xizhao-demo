/* multimodal_gesture.js - 犀照「多模态手势 · 动作 · 通用手语词典驱动识别引擎（本地 · 可校准）」
 * 导出：浏览器 window.XZMultimodalGesture；Node module.exports（纯逻辑，可无摄像头单测）
 * 说明：
 *   1) 纯逻辑部分（手势静态分类/双手组合/轨迹动作/手语 DTW 模板匹配）不访问 DOM，
 *      Node 下可直接 require 测试；浏览器侧使用本地 assets/mp（MediaPipe HandLandmarker）。
 *   2) 手语识别为「通用手语词典驱动 + 识别模板绑定」：
 *      - 词典引擎见 sign_dictionary.js（window.XZSignDictionary），内置公开词表子集（8202 词），
 *        支持导入用户/授权方持有的完整官方词表；本模块不再预置任何简化词形，也不内置 20 词表。
 *      - 每个可识别词必须先在词典中校验，再通过手势模板校准（DTW，本地保存）绑定手势模板。
 *      - 语义消歧由外部大模型语义层完成：recognizeSign 返回候选词与词典元信息，
 *        可选 semanticRefine(candidates, context, cb) 钩子交给语义层；本模块不写语言规则。
 *   3) 不访问网络，不修改其他文件，独立模块，幂等。
 */
(function (root) {
  'use strict';
  var IS_BROWSER = (typeof window !== 'undefined' && typeof document !== 'undefined');
  var G = (typeof globalThis !== 'undefined') ? globalThis : (root || this);

  /* ================================================================== */
  /* 基础小工具                                                          */
  /* ================================================================== */
  function nowMs() {
    if (typeof performance !== 'undefined' && performance.now) return performance.now();
    return Date.now();
  }
  function clamp(v, a, b) { return v < a ? a : (v > b ? b : v); }
  function dist(a, b) {
    var dx = a.x - b.x, dy = a.y - b.y;
    return Math.sqrt(dx * dx + dy * dy);
  }
  function dist3(a, b) {
    var dx = a.x - b.x, dy = a.y - b.y, dz = (a.z || 0) - (b.z || 0);
    return Math.sqrt(dx * dx + dy * dy + dz * dz);
  }
  function cosBetween(a, b) {
    var la = Math.sqrt(a.x * a.x + a.y * a.y), lb = Math.sqrt(b.x * b.x + b.y * b.y);
    if (!(la > 1e-9) || !(lb > 1e-9)) return 0;
    return clamp((a.x * b.x + a.y * b.y) / (la * lb), -1, 1);
  }
  function wrapRad(a) {
    while (a > Math.PI) a -= Math.PI * 2;
    while (a < -Math.PI) a += Math.PI * 2;
    return a;
  }
  function roundN(v, n) {
    var m = Math.pow(10, n == null ? 4 : n);
    return Math.round(v * m) / m;
  }
  function errText(e) { return String((e && e.message) ? e.message : e); }

  /* 21 点索引约定（MediaPipe Hands）：
   * 0 腕；1-4 拇指(CMC,MCP,IP,TIP)；5-8 食指；9-12 中指；13-16 无名指；17-20 小指
   */
  var FINGERS = [
    { name: 'index', mcp: 5, pip: 6, dip: 7, tip: 8 },
    { name: 'middle', mcp: 9, pip: 10, dip: 11, tip: 12 },
    { name: 'ring', mcp: 13, pip: 14, dip: 15, tip: 16 },
    { name: 'pinky', mcp: 17, pip: 18, dip: 19, tip: 20 }
  ];

  function isValidHand(lm) { return !!(lm && lm.length >= 21); }

  function palmCenter(lm) {
    return {
      x: (lm[0].x + lm[5].x + lm[9].x + lm[13].x + lm[17].x) / 5,
      y: (lm[0].y + lm[5].y + lm[9].y + lm[13].y + lm[17].y) / 5
    };
  }
  /* 掌尺：腕(0) -> 中指根(9)，单位为图像归一化坐标 */
  function palmSize(lm) {
    var d = dist(lm[0], lm[9]);
    if (d > 1e-4) return d;
    return dist(lm[0], lm[5]);
  }

  /* ================================================================== */
  /* 合成手型生成器（纯逻辑；用于测试与校准样例时间线合成，不预置为可识别词）  */
  /* 所有手指朝上（y 负方向为“上”），掌尺约为 palm*0.9                    */
  /* opts: {cx, cy, palm(默认0.1), rot(弧度), ext:[t?,i,m,r,p],              */
  /*        spread(默认1), thumbMode:'fold'|'ext'|'up'|'down'(默认fold),    */
  /*        pinch(bool 捏合), ok(bool OK 手势), cross(bool 食指中指交叉)}     */
  /* ================================================================== */
  function makeHandPose(opts) {
    opts = opts || {};
    var palm = opts.palm || 0.1;           /* 掌宽尺度，掌尺约为 0.9*palm */
    var cx = (opts.cx == null) ? 0.5 : opts.cx;
    var cy = (opts.cy == null) ? 0.5 : opts.cy;
    var rot = opts.rot || 0;
    var ext = opts.ext || [false, false, false, false, false];
    var sp = (opts.spread == null) ? 1 : opts.spread;
    var thumbMode = opts.thumbMode || 'fold';
    var pts = [];
    function P(x, y) { return { x: x, y: y, z: 0 }; }
    /* 腕与四个掌指关节（MCP） */
    pts[0] = P(0, 0);
    var mcpC = { 5: P(-0.28, -0.85), 9: P(0, -0.90), 13: P(0.28, -0.85), 17: P(0.50, -0.75) };
    var cols = [5, 9, 13, 17];
    var extFlag = [false, !!ext[1], !!ext[2], !!ext[3], !!ext[4]];
    var slopes = [-0.14, -0.05, 0.05, 0.13];
    var c, base, dx, dy, len, nx, ny;
    for (c = 0; c < 4; c++) {
      base = mcpC[cols[c]];
      pts[cols[c]] = P(base.x, base.y);
      dx = slopes[c] * sp; dy = -1; len = Math.sqrt(dx * dx + dy * dy);
      nx = dx / len; ny = dy / len;
      if (extFlag[c + 1]) {
        pts[cols[c] + 1] = P(base.x + nx * 0.36, base.y + ny * 0.36);
        pts[cols[c] + 2] = P(base.x + nx * 0.62, base.y + ny * 0.62);
        pts[cols[c] + 3] = P(base.x + nx * 0.86, base.y + ny * 0.86);
      } else {
        /* 弯曲：PIP 略上，DIP/TIP 回折靠近掌心，使其“不伸展” */
        pts[cols[c] + 1] = P(base.x + nx * 0.20, base.y - 0.22);
        pts[cols[c] + 2] = P(base.x + nx * 0.20, base.y - 0.26);
        pts[cols[c] + 3] = P(base.x + nx * 0.20, base.y - 0.12);
      }
    }
    /* 交叉手型：食指与中指指向互换 */
    if (opts.cross) {
      var ci = [5, 6, 7, 8], cm = [9, 10, 11, 12];
      var xi = -0.28, xm = 0.28;
      var dirI = { x: 0.50, y: -1 }, dirM = { x: -0.50, y: -1 };
      var li = Math.sqrt(1.25), lm2 = Math.sqrt(1.25);
      var ni = { x: dirI.x / li, y: dirI.y / li }, nm = { x: dirM.x / lm2, y: dirM.y / lm2 };
      pts[ci[0]] = P(xi, -0.85);
      pts[ci[1]] = P(xi + ni.x * 0.36, -0.85 + ni.y * 0.36);
      pts[ci[2]] = P(xi + ni.x * 0.62, -0.85 + ni.y * 0.62);
      pts[ci[3]] = P(xi + ni.x * 0.86, -0.85 + ni.y * 0.86);
      pts[cm[0]] = P(xm, -0.90);
      pts[cm[1]] = P(xm + nm.x * 0.36, -0.90 + nm.y * 0.36);
      pts[cm[2]] = P(xm + nm.x * 0.62, -0.90 + nm.y * 0.62);
      pts[cm[3]] = P(xm + nm.x * 0.86, -0.90 + nm.y * 0.86);
    }
    /* 拇指 */
    if (opts.pinch || opts.ok) {
      /* 捏合：食指卷向拇指，指尖相接 */
      pts[5] = P(-0.28, -0.85);
      pts[6] = P(-0.40, -1.10);
      pts[7] = P(-0.55, -1.02);
      pts[8] = P(-0.62, -0.82);
      pts[1] = P(-0.34, -0.28);
      pts[2] = P(-0.52, -0.50);
      pts[3] = P(-0.60, -0.68);
      pts[4] = P(-0.62, -0.82);
      if (opts.ok) {
        /* OK：中指/无名指/小指伸展 */
        var cols3 = [[9, 10, 11, 12], [13, 14, 15, 16], [17, 18, 19, 20]];
        for (c = 0; c < 3; c++) {
          var cc = cols3[c], bx = mcpC[cc[0]].x, by = mcpC[cc[0]].y;
          var sdx = slopes[c + 1] * sp, slen = Math.sqrt(sdx * sdx + 1);
          var ux = sdx / slen, uy = -1 / slen;
          pts[cc[0]] = P(bx, by);
          pts[cc[1]] = P(bx + ux * 0.36, by + uy * 0.36);
          pts[cc[2]] = P(bx + ux * 0.62, by + uy * 0.62);
          pts[cc[3]] = P(bx + ux * 0.86, by + uy * 0.86);
        }
      }
    } else if (thumbMode === 'up') {
      pts[1] = P(-0.30, -0.20); pts[2] = P(-0.42, -0.50);
      pts[3] = P(-0.44, -0.82); pts[4] = P(-0.46, -1.14);
    } else if (thumbMode === 'down') {
      pts[1] = P(-0.30, -0.05); pts[2] = P(-0.42, 0.20);
      pts[3] = P(-0.44, 0.45); pts[4] = P(-0.46, 0.70);
    } else if (thumbMode === 'ext') {
      pts[1] = P(-0.34, -0.22); pts[2] = P(-0.56, -0.44);
      pts[3] = P(-0.74, -0.62); pts[4] = P(-0.90, -0.80);
    } else {
      /* 收拢拇指 */
      pts[1] = P(-0.32, -0.25); pts[2] = P(-0.42, -0.42);
      pts[3] = P(-0.30, -0.42); pts[4] = P(-0.16, -0.40);
    }
    /* 旋转 + 缩放 + 平移（绕腕点） */
    var cr = Math.cos(rot), sr = Math.sin(rot);
    var out = [];
    for (var i = 0; i < 21; i++) {
      var p = pts[i] || P(0, 0);
      out.push({ x: cx + (p.x * cr - p.y * sr) * palm, y: cy + (p.x * sr + p.y * cr) * palm, z: 0 });
    }
    return out;
  }

  /* 词语的手型 -> makeHandPose 选项 */
  var SHAPE_DEFS = {
    open_palm: { ext: [false, true, true, true, true], thumbMode: 'ext', spread: 1 },
    five: { ext: [false, true, true, true, true], thumbMode: 'ext', spread: 2.2 },
    fist: { ext: [false, false, false, false, false], thumbMode: 'fold' },
    pinch: { pinch: true },
    ok_sign: { ok: true },
    victory: { ext: [false, true, true, false, false], thumbMode: 'fold' },
    point: { ext: [false, true, false, false, false], thumbMode: 'fold' },
    three: { ext: [false, true, true, true, false], thumbMode: 'fold' },
    four: { ext: [false, true, true, true, true], thumbMode: 'fold' },
    thumbs_up: { ext: [false, false, false, false, false], thumbMode: 'up' },
    thumbs_down: { ext: [false, false, false, false, false], thumbMode: 'down' },
    call_me: { ext: [false, false, false, false, true], thumbMode: 'ext' },
    gun: { ext: [false, true, false, false, false], thumbMode: 'ext' },
    rock: { ext: [false, true, false, false, true], thumbMode: 'fold' },
    crossed: { cross: true, ext: [false, true, true, false, false], thumbMode: 'fold' }
  };
  var LABELS = ['open_palm', 'fist', 'pinch', 'victory', 'ok_sign', 'thumbs_up', 'thumbs_down',
    'point', 'three', 'four', 'five', 'call_me', 'gun', 'rock', 'crossed'];

  /* ================================================================== */
  /* 内置标准手语模板（纯本地，无需 API/联网）：                              */
  /* 从 sign_avatar_data.js 的 31 个标准动作（每步 手型+轨迹位置）自动生成      */
  /* 与摄像头识别相同的 116 维特征模板；用户校准的同名词模板优先覆盖。          */
  /* ================================================================== */
  var BUILTIN_SHAPE_MAP = {
    open: 'open_palm', flat: 'open_palm', fist: 'fist', point: 'point', thumbUp: 'thumbs_up',
    hold: 'fist', ok: 'ok_sign', cup: 'pinch', claw: 'five', six: 'call_me', five: 'five',
    relax: 'open_palm', bend: 'point'
  };
  function builtinShapeKey(sh) { return BUILTIN_SHAPE_MAP[sh] || 'open_palm'; }
  function signTimelineFromAction(act) {
    var steps = (act && act.steps) || [];
    if (steps.length < 2) return null;
    var unit = 0.09;
    var t0 = steps[0].t0 || 0;
    var t1 = (steps[steps.length - 1].t1 || 0);
    if (!(t1 > t0)) t1 = t0 + steps.length * 300;
    var frames = [];
    /* 以 60ms 均匀采样（真实摄像头约 15~30fps），避免稀疏帧被停顿分段切开，也贴合真实时序 */
    for (var t = t0; t <= t1; t += 60) {
      var st = steps[steps.length - 1];
      for (var k = 0; k < steps.length; k++) {
        if (t >= (steps[k].t0 || 0) && t <= (steps[k].t1 || 0)) { st = steps[k]; break; }
      }
      var hands = [];
      for (var si = 0; si < 2; si++) {
        var side = si === 0 ? 'l' : 'r';
        var h = st[side];
        if (!h || !h.pos) continue;
        var ops = assignOpts(SHAPE_DEFS[builtinShapeKey(h.shape)] || SHAPE_DEFS.open_palm, {
          cx: 0.5 + (h.pos[0] || 0) / unit,
          cy: 0.5 - (h.pos[1] || 0) / unit,
          palm: 0.1
        });
        hands.push(makeHandPose(ops));
      }
      if (!hands.length) continue;
      frames.push({ t: t, hands: hands });
    }
    if (frames.length < 2) return null;
    return frames;
  }
  var _builtinSignTemplates = null;
  function buildBuiltinSignTemplates() {
    if (_builtinSignTemplates) return _builtinSignTemplates;
    _builtinSignTemplates = [];
    var src = null;
    try { src = (G && G.XZ_SIGN_AVATAR_ACTIONS) || (typeof window !== 'undefined' ? window.XZ_SIGN_AVATAR_ACTIONS : null); } catch (e) { src = null; }
    if (!src || !src.actions) return _builtinSignTemplates;
    var words = Object.keys(src.actions);
    for (var i = 0; i < words.length; i++) {
      var w = words[i];
      try {
        var frames = signTimelineFromAction(src.actions[w]);
        if (!frames) continue;
        var feats = timelineToFeatures(frames, SIGN_K);
        if (!feats || !feats.seq) continue;
        var entry = dictLookup(w);
        _builtinSignTemplates.push({
          name: w, word: w,
          pinyin: entry ? (entry.pinyin || '') : '',
          initial: entry ? (entry.initial || '') : '',
          category: entry ? (entry.category || '') : '',
          bound: true, builtin: true, inDictionary: true,
          samples: [{ seq: compactSeq(feats.seq) }],
          createdAt: 0
        });
      } catch (e2) {}
    }
    return _builtinSignTemplates;
  }

  /* ================================================================== */
  /* 拼音手指字母（指语）本地识别：26 个字母模板 + 词典全量词拼音索引，      */
  /* 可拼写词典任意词（如 qiang jie → 抢劫），纯本地无网络。                  */
  /* ================================================================== */
  var _letterTemplates = null;
  function clampCurlVal(c) {
    var t = Number(c);
    if (!(t >= 0)) t = 0;
    t = t / 1.18;
    return t > 1 ? 1 : t;
  }
  function makeHandPoseCurls(fingers, opts) {
    opts = opts || {};
    var palm = opts.palm || 0.1;
    var cx = (opts.cx == null) ? 0.5 : opts.cx;
    var cy = (opts.cy == null) ? 0.5 : opts.cy;
    var rot = opts.rot || 0;
    var f = fingers || {};
    function meanCurl(v) { if (!v) return 0; return (Number(v[0]) + Number(v[1]) + Number(v[2])) / 3; }
    var pts = new Array(21);
    function P(x, y) { return { x: x, y: y, z: 0 }; }
    pts[0] = P(0, 0);
    var mcp = { 5: P(-0.28, -0.85), 9: P(0, -0.90), 13: P(0.28, -0.85), 17: P(0.50, -0.75) };
    var cols = [5, 9, 13, 17];
    var names = ['index', 'middle', 'ring', 'little'];
    var slopes = [-0.14, -0.05, 0.05, 0.13];
    for (var c = 0; c < 4; c++) {
      var base = mcp[cols[c]];
      pts[cols[c]] = P(base.x, base.y);
      var t = clampCurlVal(meanCurl(f[names[c]]));
      var dx = slopes[c] * (1 + 0.6 * t), dy = -1;
      var len = Math.sqrt(dx * dx + dy * dy);
      var nx = dx / len, ny = dy / len;
      var k1 = 0.36 * (1 - 0.35 * t), k2 = 0.62 * (1 - 0.60 * t), k3 = 0.86 * (1 - 0.85 * t);
      var bend = 0.18 * t;
      pts[cols[c] + 1] = P(base.x + nx * k1, base.y + ny * k1 + bend * 0.3);
      pts[cols[c] + 2] = P(base.x + nx * k2, base.y + ny * k2 + bend * 0.8);
      pts[cols[c] + 3] = P(base.x + nx * k3, base.y + ny * k3 + bend * 1.3);
    }
    var tt = clampCurlVal(meanCurl(f.thumb));
    if (tt < 0.35) { pts[1] = P(-0.34, -0.22); pts[2] = P(-0.56, -0.44); pts[3] = P(-0.74, -0.62); pts[4] = P(-0.90, -0.80); }
    else if (tt < 0.60) { pts[1] = P(-0.32, -0.25); pts[2] = P(-0.42, -0.42); pts[3] = P(-0.30, -0.42); pts[4] = P(-0.16, -0.40); }
    else { pts[1] = P(-0.30, -0.20); pts[2] = P(-0.42, -0.36); pts[3] = P(-0.44, -0.30); pts[4] = P(-0.38, -0.18); }
    var cr = Math.cos(rot), sr = Math.sin(rot);
    var out = [];
    for (var i = 0; i < 21; i++) {
      var pt = pts[i] || P(0, 0);
      out.push({ x: cx + (pt.x * cr - pt.y * sr) * palm, y: cy + (pt.x * sr + pt.y * cr) * palm, z: 0 });
    }
    return out;
  }
  var LETTER_K = 16;
  /* 由指语数据计算字母的“弯曲度签名”，签名相同者（如 G/Q/L/K/P、H/R/U/V、I/J）手型完全一致，
   * 归为同一等价类，用于词典拼音的规范化匹配（减少指语数据的固有歧义）。 */
  var _letterSigMap = null;
  function letterSig(ch) {
    if (!_letterSigMap) {
      _letterSigMap = {};
      var src = null;
      try { src = (G && G.XZ_SIGN_FINGERSPELL) || (typeof window !== 'undefined' ? window.XZ_SIGN_FINGERSPELL : null); } catch (e) { src = null; }
      var letters = (src && src.letters) || null;
      if (letters) {
        var ks = Object.keys(letters);
        var tb = function (v) { var t = (Number(v[0]) + Number(v[1]) + Number(v[2])) / 3 / 1.18; return t < 0.35 ? '0' : (t < 0.60 ? '1' : '2'); };
        var nb = function (v) { var t = (Number(v[0]) + Number(v[1]) + Number(v[2])) / 3 / 1.18; if (t > 1) t = 1; return t.toFixed(1); };
        for (var i = 0; i < ks.length; i++) {
          var k = ks[i];
          try {
            var st = (letters[k].steps && letters[k].steps[0]) || {};
            var h = st.r || st.l;
            if (!h || !h.fingers) continue;
            var f = h.fingers;
            var sig = tb(f.thumb || [0, 0, 0]) + '|' + nb(f.index || [0, 0, 0]) + '|' + nb(f.middle || [0, 0, 0]) + '|' + nb(f.ring || [0, 0, 0]) + '|' + nb(f.little || [0, 0, 0]);
            _letterSigMap[k.toUpperCase()] = sig;
          } catch (e2) {}
        }
      }
    }
    return _letterSigMap[String(ch || '').toUpperCase()] || '';
  }
  function canonicalizeLetters(letters) {
    var out = '', i;
    var str = String(letters || '').toLowerCase();
    for (i = 0; i < str.length; i++) {
      var ch = str[i];
      if (ch < 'a' || ch > 'z') continue;
      var sig = letterSig(ch);
      out += sig ? ('{' + sig + '}') : ch;
    }
    return out;
  }

  function buildLetterTemplates() {
    if (_letterTemplates) return _letterTemplates;
    _letterTemplates = [];
    var src = null;
    try { src = (G && G.XZ_SIGN_FINGERSPELL) || (typeof window !== 'undefined' ? window.XZ_SIGN_FINGERSPELL : null); } catch (e) { src = null; }
    if (!src || !src.letters) return _letterTemplates;
    var ks = Object.keys(src.letters);
    for (var i = 0; i < ks.length; i++) {
      var k = ks[i];
      var act = src.letters[k];
      try {
        var st = (act.steps && act.steps[0]) || {};
        var h = st.r || st.l;
        if (!h || !h.fingers) continue;
        var pose = makeHandPoseCurls(h.fingers, { cx: 0.5, cy: 0.5, palm: 0.1 });
        var frames = [];
        for (var q = 0; q < 3; q++) frames.push({ t: q * 100, hands: [pose] });
        var feats = timelineToFeatures(frames, LETTER_K);
        if (!feats || !feats.seq) continue;
        _letterTemplates.push({ name: k, word: k, builtin: true, letter: true, inDictionary: true, samples: [{ seq: compactSeq(feats.seq) }] });
      } catch (e2) {}
    }
    return _letterTemplates;
  }
  function matchLetterTemplates(featSeq) {
    var tpls = buildLetterTemplates();
    var best = { letter: null, dist: 99, confidence: 0 };
    for (var i = 0; i < tpls.length; i++) {
      var sq = tpls[i].samples[0].seq;
      var dd = dtwDistance(featSeq, sq, SIGN_BAND);
      if (dd < best.dist) { best.dist = dd; best.confidence = distToConf(dd); best.letter = tpls[i].name; }
    }
    return best;
  }
  var _pinyinIndex = null;
  function pinyinKey(s) { return String(s || '').toLowerCase().replace(/[^a-z]/g, ''); }
  function dictWordsByPinyin(letters) {
    if (!_pinyinIndex) {
      _pinyinIndex = {};
      try {
        var dict = getDict();
        var list = (dict && typeof dict.list === 'function') ? dict.list({ limit: 9000 }) : [];
        for (var i = 0; i < list.length; i++) {
          var k = canonicalizeLetters(pinyinKey(list[i].pinyin));
          if (k) { (_pinyinIndex[k] = _pinyinIndex[k] || []).push(list[i].word); }
        }
      } catch (e) {}
    }
    var key = canonicalizeLetters(pinyinKey(letters));
    var out = [];
    var seen = {};
    var exact = _pinyinIndex[key];
    if (exact) {
      for (var ei = 0; ei < exact.length && out.length < 8; ei++) { if (!seen[exact[ei]]) { seen[exact[ei]] = 1; out.push(exact[ei]); } }
    }
    /* 容错候选：规范化拼音相差 1 个字符（如指语合并了相同的 I/J 字母，或手速略快漏一字母） */
    try {
      var keys = Object.keys(_pinyinIndex);
      for (var ki = 0; ki < keys.length && out.length < 8; ki++) {
        if (keys[ki] === key) continue;
        var kc = (keys[ki].match(/\}/g) || []).length, dc = (key.match(/\}/g) || []).length;
        if (Math.abs(kc - dc) > 1) continue;
        if (editDistLe1(keys[ki], key)) {
          var arr = _pinyinIndex[keys[ki]];
          for (var ai = 0; ai < arr.length && out.length < 8; ai++) { if (!seen[arr[ai]]) { seen[arr[ai]] = 1; out.push(arr[ai]); } }
        }
      }
    } catch (eF) {}
    return out;
  }
  /* 计算规范化字母串（含 {签名} 记号）的编辑距离是否 <= 1（按 token 切分） */
  function editDistLe1(a, b) {
    function toks(x) {
      var out = [], i = 0;
      while (i < x.length) {
        if (x[i] === '{') {
          var j = x.indexOf('}', i);
          if (j < 0) j = x.length - 1;
          out.push(x.slice(i, j + 1)); i = j + 1;
        } else { out.push(x[i]); i++; }
      }
      return out;
    }
    var A = toks(a), B = toks(b);
    var n = A.length, m = B.length;
    if (Math.abs(n - m) > 1) return false;
    var i = 0, j = 0, edits = 0;
    while (i < n && j < m) {
      if (A[i] === B[j]) { i++; j++; continue; }
      edits++;
      if (edits > 1) return false;
      if (n > m) i++;
      else if (m > n) j++;
      else { i++; j++; }
    }
    if (i < n || j < m) edits += (n - i) + (m - j);
    return edits <= 1;
  }
  function spellDecodeGrid(seg, t0, t1, ms) {
    var span = t1 - t0;
    var n = Math.max(1, Math.min(24, Math.round(span / ms)));
    var letters = '';
    for (var i = 0; i < n; i++) {
      var a = t0 + span * i / n, b = t0 + span * (i + 1) / n;
      var sub = [];
      for (var q = 0; q < seg.length; q++) {
        var tt = seg[q].t;
        if (tt >= a && tt < b) sub.push(seg[q]);
      }
      if (sub.length < 2) {
        var i1 = Math.min(seg.length - 1, Math.floor(seg.length * i / n));
        var i2 = Math.min(seg.length - 1, Math.floor(seg.length * (i + 1) / n));
        sub = [seg[i1], seg[Math.max(i1, i2 - 1)], seg[i2]];
      }
      var f = timelineToFeatures(sub, LETTER_K);
      if (!f || !f.seq) continue;
      var m = matchLetterTemplates(f.seq);
      if (m.letter && m.dist <= 0.42) letters += m.letter.toLowerCase();
    }
    return { letters: letters, words: letters.length >= 1 ? dictWordsByPinyin(letters) : [] };
  }
  /* 连续指语（无停顿时）：按“姿态保持段”切分——相邻帧特征跳变即字母切换点 */
  function spellDecodeHolds(seg, opts) {
    opts = opts || {};
    var arr = (seg || []).filter(function (fr) { return fr && typeof fr.t === 'number'; });
    if (arr.length < 4) return { letters: '', words: [] };
    arr = arr.slice().sort(function (a, b) { return a.t - b.t; });
    var t0 = arr[0].t, t1 = arr[arr.length - 1].t;
    var K = Math.max(8, Math.min(120, arr.length));
    var feats = timelineToFeatures(arr, K);
    if (!feats || !feats.seq) return { letters: '', words: [] };
    var rows = feats.seq;
    var holds = [], curStart = 0;
    for (var i = 1; i < rows.length; i++) {
      if (frameDist(rows[i], rows[i - 1]) > 0.08) {
        if (i - curStart >= 2) holds.push([curStart, i]);
        curStart = i;
      }
    }
    if (rows.length - curStart >= 2) holds.push([curStart, rows.length]);
    /* 合并过短段（<250ms），避免指间过渡被当成字母 */
    var merged = [];
    for (var h = 0; h < holds.length; h++) {
      var a = holds[h][0], b = holds[h][1];
      var ta = t0 + (t1 - t0) * a / (K - 1), tb = t0 + (t1 - t0) * (b - 1) / (K - 1);
      if (merged.length && (tb - ta) < 250) { merged[merged.length - 1][1] = b; }
      else merged.push([a, b]);
    }
    var letters = '';
    for (var m = 0; m < merged.length; m++) {
      var ma = merged[m][0], mb = merged[m][1];
      var sub = [];
      var sa = t0 + (t1 - t0) * ma / (K - 1), sb = t0 + (t1 - t0) * (mb - 1) / (K - 1);
      for (var q = 0; q < arr.length; q++) if (arr[q].t >= sa - 20 && arr[q].t <= sb + 20) sub.push(arr[q]);
      if (sub.length < 2) continue;
      var f = timelineToFeatures(sub, LETTER_K);
      if (!f || !f.seq) continue;
      var r = matchLetterTemplates(f.seq);
      if (r.letter && r.dist <= 0.42) letters += r.letter.toLowerCase();
    }
    return { letters: letters, words: letters.length >= 1 ? dictWordsByPinyin(letters) : [] };
  }
  function spellDecodeSegment(seg, opts) {
    opts = opts || {};
    if (!seg || seg.length < 2) return { letters: '', confidences: [], words: [] };
    var t0 = seg[0].t, t1 = seg[seg.length - 1].t;
    if (t1 - t0 <= 900) {
      var f1 = timelineToFeatures(seg, LETTER_K);
      if (f1 && f1.seq) {
        var m1 = matchLetterTemplates(f1.seq);
        if (m1.letter && m1.dist <= 0.42) return { letters: m1.letter.toLowerCase(), confidences: [], words: [] };
      }
      return { letters: '', confidences: [], words: [] };
    }
    /* 先按姿态保持段（连续无停顿指语）解码 */
    try {
      var rh = spellDecodeHolds(seg, opts);
      if (rh && rh.words && rh.words.length) return { letters: rh.letters, confidences: [], words: rh.words };
    } catch (eH) {}
    var tries = [600, 560, 640, 480, 720, 420];
    var best = null;
    for (var ti = 0; ti < tries.length; ti++) {
      var r = spellDecodeGrid(seg, t0, t1, tries[ti]);
      if (r.words && r.words.length) return { letters: r.letters, confidences: [], words: r.words };
      if (!best || r.letters.length > best.letters.length) best = r;
    }
    try {
      var rh2 = spellDecodeHolds(seg, opts);
      if (rh2 && rh2.letters && (!best || rh2.letters.length > best.letters.length)) best = rh2;
    } catch (eH2) {}
    return { letters: best ? best.letters : '', confidences: [], words: best ? best.words : [] };
  }

  var LABEL_ZH = {
    open_palm: '张开手掌', fist: '握拳', pinch: '捏合', victory: '耶/胜利', ok_sign: 'OK',
    thumbs_up: '竖大拇指', thumbs_down: '倒大拇指', point: '单指指', three: '三', four: '四',
    five: '五（五指张开）', call_me: '六/打电话', gun: '指枪', rock: '摇滚/角', crossed: '食指中指交叉',
    zoom_base: '双手张开（缩放基准）', pinch_zoom: '捏合缩放', two_hand_rotate: '双手旋转',
    clap: '拍手/合掌', two_hand_cross: '双手交叉', both_fist: '双拳', unknown: '未识别'
  };

  /* ================================================================== */
  /* 静态手势分类（21 点几何特征）                                       */
  /* 返回 {label, confidence, features}                                  */
  /* ================================================================== */
  function handFeatures(lm) {
    if (!isValidHand(lm)) return null;
    var palm = palmSize(lm);
    if (!(palm > 1e-4)) return null;
    var ext = [false, false, false, false, false];
    var ratios = [0, 0, 0, 0, 0];
    var cosv = [0, 0, 0, 0, 0];
    var extClarity = 0;
    var i, f, m, p, t, a, b, dTip, dPip, cos, ratio, straight;
    for (i = 0; i < FINGERS.length; i++) {
      f = FINGERS[i];
      m = lm[f.mcp]; p = lm[f.pip]; t = lm[f.tip];
      dTip = dist(lm[0], t); dPip = dist(lm[0], p);
      a = { x: p.x - m.x, y: p.y - m.y };
      b = { x: t.x - p.x, y: t.y - p.y };
      cos = cosBetween(a, b);
      ratio = dPip > 1e-6 ? dTip / dPip : 0;
      straight = cos > 0.2;
      ext[i + 1] = (ratio > 1.06 && straight);
      ratios[i + 1] = roundN(ratio, 3);
      cosv[i + 1] = roundN(cos, 3);
      if (ext[i + 1]) extClarity += clamp((ratio - 1.06) / 0.45, 0, 1);
      else extClarity += clamp((1.06 - ratio) / 0.25, 0, 1) * 0.7 + clamp((0.2 - cos) / 0.8, 0, 1) * 0.3;
    }
    extClarity = clamp(extClarity / 4, 0, 1);
    /* 拇指：夹角是否伸直 + 离腕距离 */
    var t2 = lm[2], t3 = lm[3], t4 = lm[4];
    var tcos = cosBetween({ x: t3.x - t2.x, y: t3.y - t2.y }, { x: t4.x - t3.x, y: t4.y - t3.y });
    var thrust = dist(lm[0], t4) / palm;
    var thumbExt = (tcos > 0.45 && thrust > 0.68);
    var thumbUp = thumbExt && (t4.y < lm[5].y - 0.08 * palm) && (t4.y < t3.y - 0.03 * palm);
    var thumbDown = thumbExt && (t4.y > lm[0].y + 0.08 * palm) && (t4.y > t3.y + 0.03 * palm);
    var pinchRatio = dist(lm[4], lm[8]) / palm;
    var spread = dist(lm[8], lm[20]) / palm;
    ext[0] = thumbExt;
    var extCount = (ext[1] ? 1 : 0) + (ext[2] ? 1 : 0) + (ext[3] ? 1 : 0) + (ext[4] ? 1 : 0);
    var dm = lm[5].x - lm[9].x, dt = lm[8].x - lm[12].x;
    var crossed = Math.abs(dt) > 0.08 * palm && Math.abs(dm) > 0.05 * palm && ((dm < 0) !== (dt < 0));
    var palmZ = 0;
    try {
      var va = { x: lm[5].x - lm[0].x, y: lm[5].y - lm[0].y, z: (lm[5].z || 0) - (lm[0].z || 0) };
      var vb = { x: lm[17].x - lm[0].x, y: lm[17].y - lm[0].y, z: (lm[17].z || 0) - (lm[0].z || 0) };
      palmZ = va.x * vb.y - va.y * vb.x;
    } catch (e) {}
    return {
      palmSize: roundN(palm, 4),
      ext: ext,
      extCount: extCount,
      ratios: ratios,
      cos: cosv,
      extClarity: roundN(extClarity, 3),
      thumbExt: thumbExt,
      thumbCos: roundN(tcos, 3),
      thumbReach: roundN(thrust, 3),
      thumbUp: thumbUp,
      thumbDown: thumbDown,
      pinchRatio: roundN(pinchRatio, 3),
      spread: roundN(spread, 3),
      crossed: crossed,
      palmNormal: roundN(palmZ, 4)
    };
  }

  function confFromParts(parts) {
    var s = 0, n = 0, i;
    for (i = 0; i < parts.length; i++) { if (typeof parts[i] === 'number') { s += clamp(parts[i], 0, 1); n++; } }
    var avg = n ? s / n : 0.4;
    return roundN(clamp(0.58 + 0.40 * avg, 0.5, 0.985), 3);
  }

  function classifyStatic(lm, handedness) {
    var F = handFeatures(lm);
    if (!F) return { label: 'unknown', confidence: 0, features: null, handedness: handedness || null };
    var e = F.ext, ec = F.extClarity;
    var pinchM = clamp((0.42 - F.pinchRatio) / 0.26, 0, 1);
    var spreadM = clamp(Math.abs(F.spread - 1.28) / 0.35, 0, 1);
    var thumbM = clamp((F.thumbReach - 0.68) / 0.35, 0, 1);
    var label = 'unknown', conf = 0.25;
    function score(parts) { return confFromParts(parts); }
    if (F.crossed && e[1] && e[2] && !e[3] && !e[4]) {
      label = 'crossed'; conf = score([ec, clamp(Math.abs(lm[8].x - lm[12].x) / F.palmSize / 0.3, 0, 1)]);
    } else if (F.pinchRatio < 0.32 && e[2] && e[3] && e[4]) {
      label = 'ok_sign'; conf = score([pinchM, ec]);
    } else if (F.extCount === 0 && F.thumbUp) {
      label = 'thumbs_up'; conf = score([thumbM, ec, clamp((lm[5].y - lm[4].y) / F.palmSize / 0.3, 0, 1)]);
    } else if (F.extCount === 0 && F.thumbDown) {
      label = 'thumbs_down'; conf = score([thumbM, ec, clamp((lm[4].y - lm[0].y) / F.palmSize / 0.5, 0, 1)]);
    } else if (F.thumbExt && e[4] && !e[1] && !e[2] && !e[3]) {
      label = 'call_me'; conf = score([ec, thumbM]);
    } else if (F.thumbExt && e[1] && !e[2] && !e[3] && !e[4]) {
      label = 'gun'; conf = score([ec, thumbM, clamp((F.ratios[1] - 1.06) / 0.4, 0, 1)]);
    } else if (F.extCount === 4) {
      if (F.thumbExt) {
        label = F.spread > 1.28 ? 'five' : 'open_palm';
        conf = score([ec, thumbM, spreadM]);
      } else {
        label = 'four'; conf = score([ec, clamp((-F.thumbReach + 0.68) / 0.2, 0, 1)]);
      }
    } else if ((e[1] && e[2] && e[3] && !e[4] && !F.thumbExt) || (F.thumbExt && e[1] && e[2] && !e[3] && !e[4])) {
      label = 'three'; conf = score([ec, thumbM]);
    } else if (e[1] && e[4] && !e[2] && !e[3]) {
      label = 'rock'; conf = score([ec, clamp((F.ratios[4] - 1.06) / 0.4, 0, 1)]);
    } else if (e[1] && e[2] && !e[3] && !e[4]) {
      label = 'victory'; conf = score([ec, clamp((F.ratios[2] - 1.06) / 0.4, 0, 1)]);
    } else if (e[1] && !e[2] && !e[3] && !e[4] && !F.thumbExt) {
      label = 'point'; conf = score([ec, clamp((F.ratios[1] - 1.06) / 0.4, 0, 1)]);
    } else if (F.pinchRatio < 0.40) {
      label = 'pinch'; conf = score([pinchM, clamp(1 - F.extCount / 4, 0, 1)]);
    } else if (F.extCount === 0 && !F.thumbExt) {
      label = 'fist'; conf = score([ec, clamp((0.68 - F.thumbReach) / 0.25, 0, 1)]);
    } else if (F.extCount === 0) {
      /* 拇指伸但方向不明确的握拳 */
      label = 'fist'; conf = score([ec, 0.4]);
    } else {
      label = 'unknown'; conf = roundN(0.25 + 0.15 * ec, 3);
    }
    return {
      label: label,
      confidence: conf,
      features: F,
      zh: LABEL_ZH[label] || label,
      handedness: handedness || null
    };
  }

  /* ================================================================== */
  /* 双手组合静态分类                                                    */
  /* ================================================================== */
  function normHandList(hands) {
    var out = [];
    if (!hands) return out;
    for (var i = 0; i < hands.length; i++) {
      var h = hands[i];
      var lm = (h && h.landmarks) ? h.landmarks : h;
      if (isValidHand(lm)) out.push(lm);
    }
    return out;
  }
  function isOpenLabel(l) { return l === 'open_palm' || l === 'five'; }
  function isPinchLabel(l) { return l === 'pinch' || l === 'ok_sign'; }

  function classifyTwoHands(lmA, lmB) {
    if (!isValidHand(lmA) || !isValidHand(lmB)) {
      return { label: 'unknown', confidence: 0, hint: '需要两只手', labels: [] };
    }
    var rA = classifyStatic(lmA), rB = classifyStatic(lmB);
    var lA = rA.label, lB = rB.label;
    var cA = palmCenter(lmA), cB = palmCenter(lmB);
    var pA = palmSize(lmA), pB = palmSize(lmB);
    var avgP = (pA + pB) / 2;
    var d = dist(cA, cB) / avgP;
    /* 朝向：腕->中指根 */
    var angA = Math.atan2(lmA[9].y - lmA[0].y, lmA[9].x - lmA[0].x);
    var angB = Math.atan2(lmB[9].y - lmB[0].y, lmB[9].x - lmB[0].x);
    var angDeg = Math.abs(wrapRad(angA - angB)) * 180 / Math.PI;
    if (angDeg > 180) angDeg = 360 - angDeg;
    /* 交叉：按腕 x 排序后，指尖相对顺序反转 */
    var left = lmA, right = lmB;
    if (lmA[0].x > lmB[0].x) { left = lmB; right = lmA; }
    var wristGap = right[0].x - left[0].x;
    var tipGap = right[9].x - left[9].x;
    var crossed = Math.abs(tipGap) > 0.12 * avgP && (wristGap * tipGap) < 0;
    var bothOpen = isOpenLabel(lA) && isOpenLabel(lB);
    var bothFist = lA === 'fist' && lB === 'fist';
    var bothPinch = isPinchLabel(lA) && isPinchLabel(lB);
    var label = 'unknown', hint = '', conf = 0.25;
    var q = (rA.confidence + rB.confidence) / 2;
    if (crossed) {
      label = 'two_hand_cross'; hint = '双手交叉';
      conf = roundN(clamp(0.6 + 0.3 * Math.min(1, Math.abs(tipGap) / (0.5 * avgP)), 0.55, 0.95), 3);
    } else if (bothOpen && d < 1.15) {
      label = 'clap'; hint = '双手合掌/拍手';
      conf = roundN(clamp(0.6 + 0.35 * q * clamp(1.2 - d, 0, 1), 0.55, 0.95), 3);
    } else if (bothPinch) {
      label = 'pinch_zoom'; hint = '双手捏合缩放';
      conf = roundN(clamp(0.6 + 0.35 * q, 0.55, 0.95), 3);
    } else if (bothOpen && angDeg > 28 && d >= 1.15) {
      label = 'two_hand_rotate'; hint = '双手旋转基准';
      conf = roundN(clamp(0.58 + 0.35 * clamp(angDeg / 70, 0, 1), 0.55, 0.95), 3);
    } else if (bothOpen) {
      label = 'zoom_base'; hint = '双手张开（缩放基准）';
      conf = roundN(clamp(0.6 + 0.35 * q * clamp((d - 1.15) / 1.5, 0, 1), 0.55, 0.95), 3);
    } else if (bothFist) {
      label = 'both_fist'; hint = '双拳';
      conf = roundN(clamp(0.6 + 0.35 * q, 0.55, 0.95), 3);
    } else if (lA === 'thumbs_up' && lB === 'thumbs_up') {
      label = 'thumbs_up'; hint = '双手竖大拇指';
      conf = roundN(clamp(0.6 + 0.35 * q, 0.55, 0.95), 3);
    } else if (lA === 'ok_sign' || lB === 'ok_sign') {
      label = 'ok_sign'; hint = '双手(含 OK)';
      conf = roundN(clamp(0.55 + 0.3 * q, 0.5, 0.95), 3);
    } else {
      label = 'unknown'; hint = '双手组合未识别';
      conf = roundN(clamp(0.25 + 0.2 * q, 0.2, 0.5), 3);
    }
    return {
      label: label, confidence: conf, hint: hint,
      labels: [lA, lB], labelConf: [rA.confidence, rB.confidence],
      palmDistance: roundN(d, 3), angleDeg: roundN(angDeg, 1),
      crossed: crossed, zh: LABEL_ZH[label] || label
    };
  }

  /* ================================================================== */
  /* 帧投票防抖（5 帧中 >=3 一致）                                        */
  /* ================================================================== */
  function voteLabels(labels, opts) {
    opts = opts || {};
    var minCount = opts.minCount || 3;
    var ignore = opts.ignore || 'unknown';
    var cnt = {}, best = 'unknown', bc = 0, i, l;
    for (i = 0; i < labels.length; i++) {
      l = labels[i] || 'unknown';
      if (l === ignore) continue;
      cnt[l] = (cnt[l] || 0) + 1;
      if (cnt[l] > bc || (cnt[l] === bc && l < best)) { bc = cnt[l]; best = l; }
    }
    if (bc < minCount) return { label: 'unknown', count: bc, total: labels.length, ok: false };
    var maxOther = 0;
    for (var k in cnt) if (Object.prototype.hasOwnProperty.call(cnt, k) && k !== best && cnt[k] > maxOther) maxOther = cnt[k];
    var conf = roundN(clamp(0.55 + 0.4 * (bc / labels.length) + 0.15 * ((bc - maxOther) / labels.length), 0.5, 0.98), 3);
    return { label: best, count: bc, total: labels.length, ok: true, confidence: conf };
  }

  /* ================================================================== */
  /* 动态动作识别（轨迹：中心/尺度归一化 + 曲率/环绕角/振荡/尺度变化）      */
  /* ================================================================== */
  function timelineSamples(timeline) {
    var arr = (timeline || []).slice();
    var i;
    for (i = 0; i < arr.length; i++) arr[i].__idx = i;
    arr.sort(function (a, b) {
      var ta = (typeof a.t === 'number') ? a.t : (a.__idx * 33);
      var tb = (typeof b.t === 'number') ? b.t : (b.__idx * 33);
      return ta - tb;
    });
    var out = [], lastC = null, lastS = null;
    for (i = 0; i < arr.length; i++) {
      var fr = arr[i] || {};
      var t = (typeof fr.t === 'number') ? fr.t : (i * 33);
      var hands = normHandList(fr.hands);
      var c = null;
      if (fr.center && typeof fr.center.x === 'number' && typeof fr.center.y === 'number') {
        c = { x: fr.center.x, y: fr.center.y };
      }
      if (!c && hands.length) {
        var sx = 0, sy = 0;
        for (var k = 0; k < hands.length; k++) { var pc = palmCenter(hands[k]); sx += pc.x; sy += pc.y; }
        c = { x: sx / hands.length, y: sy / hands.length };
      }
      if (!c && lastC) c = lastC;
      var s = (typeof fr.scale === 'number' && fr.scale > 1e-4) ? fr.scale : null;
      if (!s && hands.length) {
        var ss = 0;
        for (var k2 = 0; k2 < hands.length; k2++) ss += palmSize(hands[k2]);
        s = ss / hands.length;
      }
      if (!s && lastS) s = lastS;
      if (c) lastC = c;
      if (s) lastS = s;
      if (!c || !s) continue;
      var labels = [], hc = [];
      for (var k3 = 0; k3 < hands.length; k3++) {
        labels.push(classifyStatic(hands[k3]).label);
        hc.push(palmCenter(hands[k3]));
      }
      out.push({ t: t, x: c.x, y: c.y, s: s, hands: hands, labels: labels, handCenters: hc, handCount: hands.length });
    }
    return out;
  }

  function countReversals(vals, minAmp) {
    var dir = 0, lastExt = vals[0], count = 0, i, v;
    for (i = 1; i < vals.length; i++) {
      v = vals[i];
      if (dir === 0) {
        if (v - lastExt > minAmp) { dir = 1; lastExt = v; count++; }
        else if (lastExt - v > minAmp) { dir = -1; lastExt = v; count++; }
      } else if (dir === 1) {
        if (v > lastExt) lastExt = v;
        else if (lastExt - v > minAmp) { dir = -1; lastExt = v; count++; }
      } else {
        if (v < lastExt) lastExt = v;
        else if (v - lastExt > minAmp) { dir = 1; lastExt = v; count++; }
      }
    }
    return count;
  }

  function motionFeatures(seg) {
    var n = seg.length, i;
    var x0 = seg[0].x, y0 = seg[0].y, s0 = seg[0].s;
    var nx = [], ny = [], ns = [];
    for (i = 0; i < n; i++) {
      nx.push((seg[i].x - x0) / s0);
      ny.push((seg[i].y - y0) / s0);
      ns.push(seg[i].s / s0);
    }
    var dx = nx[n - 1] - nx[0], dy = ny[n - 1] - ny[0];
    var pathLen = 0;
    for (i = 1; i < n; i++) pathLen += Math.sqrt((nx[i] - nx[i - 1]) * (nx[i] - nx[i - 1]) + (ny[i] - ny[i - 1]) * (ny[i] - ny[i - 1]));
    var net = Math.sqrt(dx * dx + dy * dy);
    var straight = pathLen > 1e-6 ? net / pathLen : 0;
    var duration = seg[n - 1].t - seg[0].t;
    /* 质心与环绕角（屏幕 y 向下：角度增加=视觉顺时针） */
    var cxm = 0, cym = 0;
    for (i = 0; i < n; i++) { cxm += nx[i]; cym += ny[i]; }
    cxm /= n; cym /= n;
    var wind = 0, meanR = 0, minR = 1e9, maxR = 0;
    var prevA = 0;
    for (i = 0; i < n; i++) {
      var rdx = nx[i] - cxm, rdy = ny[i] - cym;
      var r = Math.sqrt(rdx * rdx + rdy * rdy);
      meanR += r; if (r < minR) minR = r; if (r > maxR) maxR = r;
      var ang = Math.atan2(rdy, rdx);
      if (i > 0) wind += wrapRad(ang - prevA);
      prevA = ang;
    }
    meanR /= n;
    if (minR > 1e8) minR = 0;
    var minX = nx[0], maxX = nx[0], minY = ny[0], maxY = ny[0];
    for (i = 1; i < n; i++) {
      if (nx[i] < minX) minX = nx[i]; if (nx[i] > maxX) maxX = nx[i];
      if (ny[i] < minY) minY = ny[i]; if (ny[i] > maxY) maxY = ny[i];
    }
    var revX = countReversals(nx, 0.6), revY = countReversals(ny, 0.6);
    var scaleRatio = ns[0] > 1e-6 ? ns[n - 1] / ns[0] : 1;
    return {
      n: n, duration: duration, dx: dx, dy: dy, net: net, pathLen: pathLen, straight: straight,
      winding: wind, meanR: meanR, minR: minR, maxR: maxR,
      ampX: maxX - minX, ampY: maxY - minY, revX: revX, revY: revY,
      scaleRatio: scaleRatio,
      nx: nx, ny: ny, ns: ns
    };
  }

  /* 对一段样本评估可能的动作候选（不依赖绝对时间） */
  function segmentMotionCandidates(seg) {
    var cands = [];
    var n = seg.length;
    if (n < 2) return cands;
    var f = motionFeatures(seg);
    var dur = f.duration;
    if (dur < 30) return cands;
    var firstL = seg[0].labels || [], lastL = seg[n - 1].labels || [];
    var f0 = firstL[0] || '', f1 = lastL[0] || '';
    var firstHands = seg[0].handCount || 0, lastHands = seg[n - 1].handCount || 0;
    function add(label, conf, dir, extra) {
      var o = { label: label, conf: roundN(clamp(conf, 0.35, 0.98), 3), dir: dir || '' };
      if (extra) for (var k in extra) if (Object.prototype.hasOwnProperty.call(extra, k)) o[k] = extra[k];
      cands.push(o);
    }
    /* 1) 双手旋转：双手中点连线角度变化 */
    if (firstHands >= 2 && lastHands >= 2 && seg[0].handCenters.length >= 2 && seg[n - 1].handCenters.length >= 2) {
      var A0 = seg[0].handCenters.slice().sort(function (a, b) { return a.x - b.x; });
      var A1 = seg[n - 1].handCenters.slice().sort(function (a, b) { return a.x - b.x; });
      var ang0 = Math.atan2(A0[1].y - A0[0].y, A0[1].x - A0[0].x);
      var ang1 = Math.atan2(A1[1].y - A1[0].y, A1[1].x - A1[0].x);
      var del = wrapRad(ang1 - ang0);
      if (Math.abs(del) > 0.40) {
        add(del > 0 ? 'rotate_cw' : 'rotate_ccw', 0.55 + 0.4 * clamp((Math.abs(del) - 0.4) / 1.2, 0, 1), del > 0 ? 'cw' : 'ccw', { angleDeg: roundN(del * 180 / Math.PI, 1) });
      }
    }
    /* 2) 画圈：环绕角 > 4.2 rad 且半径稳定 */
    if (Math.abs(f.winding) > 4.2 && f.meanR > 0.3 && f.meanR < 12) {
      add(f.winding > 0 ? 'circle_cw' : 'circle_ccw', 0.55 + 0.4 * clamp((Math.abs(f.winding) - 4.2) / 2.0, 0, 1), f.winding > 0 ? 'cw' : 'ccw', { winding: roundN(f.winding, 2) });
    }
    /* 3) 挥手 / 波动：多次方向反转 */
    if (f.revX >= 3 && f.ampX >= 1.0) {
      add('wave', 0.58 + 0.36 * clamp((f.revX - 3) / 2 + (f.ampX - 1) / 4, 0, 1), 'x', { reversals: f.revX, amp: roundN(f.ampX, 2) });
    } else if (f.revY >= 3 && f.ampY >= 0.9 && f.ampX < 0.8 * f.ampY) {
      add('wave_y', 0.55 + 0.35 * clamp((f.revY - 3) / 2, 0, 1), 'y', { reversals: f.revY, amp: roundN(f.ampY, 2) });
    }
    /* 4) 轻点/敲击：短时向下再回位 */
    var dyTotal = f.ny[n - 1] - f.ny[0];
    var maxDown = 0;
    for (var i2 = 0; i2 < n; i2++) if (f.ny[i2] - f.ny[0] > maxDown) maxDown = f.ny[i2] - f.ny[0];
    if (dur <= 480 && maxDown > 0.42 && maxDown < 3.0 && Math.abs(dyTotal) < 0.42 && Math.abs(f.dx) < 0.8 && f.revX < 3) {
      add('tap', 0.6 + 0.35 * clamp((maxDown - 0.42) / 0.8, 0, 1), 'down', { depth: roundN(maxDown, 2) });
    }
    /* 5) 抓取/释放：手型由张到握 / 由握到张 */
    if (isOpenLabel(f0) && f1 === 'fist') add('grab', 0.72 + 0.2 * clamp(dur / 600, 0, 1), 'close');
    if (f0 === 'fist' && isOpenLabel(f1)) add('release', 0.72 + 0.2 * clamp(dur / 600, 0, 1), 'open');
    /* 6) 尺度变化：推/拉 或 捏合缩放 */
    var sr = f.scaleRatio;
    if (sr > 1.12 || sr < 0.90) {
      var mag = Math.abs(Math.log(sr));
      var zoomish = (firstHands >= 2 && lastHands >= 2) || isPinchLabel(f0) || isPinchLabel(f1);
      var cconf = 0.55 + 0.4 * clamp((mag - 0.10) / 0.55, 0, 1);
      if (zoomish) add('pinch_zoom', cconf, sr > 1 ? 'expand' : 'contract', { scaleRatio: roundN(sr, 2) });
      else add(sr > 1 ? 'push' : 'pull', cconf, sr > 1 ? 'forward' : 'back', { scaleRatio: roundN(sr, 2) });
    }
    /* 7) 划动：净位移足够且路径较直 */
    if (f.net >= 1.0 && f.straight > 0.62) {
      var sboost = clamp((f.straight - 0.6) / 0.4 + 0.5, 0.5, 1);
      if (Math.abs(f.dx) >= Math.abs(f.dy) * 1.25 && Math.abs(f.dx) >= 1.2) {
        var lx = f.dx < 0 ? 'swipe_left' : 'swipe_right';
        add(lx, (0.55 + 0.4 * clamp((Math.abs(f.dx) - 1.2) / 4, 0, 1)) * sboost, f.dx < 0 ? 'left' : 'right', { dist: roundN(Math.abs(f.dx), 2) });
      } else if (Math.abs(f.dy) > Math.abs(f.dx) * 1.25 && Math.abs(f.dy) >= 1.2) {
        var ly = f.dy < 0 ? 'swipe_up' : 'swipe_down';
        add(ly, (0.55 + 0.4 * clamp((Math.abs(f.dy) - 1.2) / 4, 0, 1)) * sboost, f.dy < 0 ? 'up' : 'down', { dist: roundN(Math.abs(f.dy), 2) });
      }
    }
    return cands;
  }

  function classifyMotion(timeline, opts) {
    opts = opts || {};
    var minDur = opts.minDurationMs || 50;
    var samples = timelineSamples(timeline);
    var res = { actions: [], primary: null, frameCount: samples.length, duration: 0, unknown: true };
    if (samples.length < 2) return res;
    var tStart = samples[0].t, tEnd = samples[samples.length - 1].t;
    res.duration = tEnd - tStart;
    var raw = [], i, j;
    function pushRaw(list, t0, t1) {
      for (var k = 0; k < list.length; k++) {
        var c = list[k];
        raw.push({ label: c.label, conf: c.conf, dir: c.dir, t0: t0, t1: t1, meta: c, fromFull: false });
      }
    }
    var full = segmentMotionCandidates(samples);
    for (i = 0; i < full.length; i++) raw.push({ label: full[i].label, conf: full[i].conf, dir: full[i].dir, t0: tStart, t1: tEnd, meta: full[i], fromFull: true });
    /* 滑动窗口（支持多动作串联的时间线） */
    if (res.duration > 1150) {
      var wins = [900, 560];
      for (var w = 0; w < wins.length; w++) {
        var winMs = wins[w];
        for (var ws = tStart; ws + winMs <= tEnd + 1; ws += 260) {
          var seg = [];
          for (i = 0; i < samples.length; i++) if (samples[i].t >= ws - 40 && samples[i].t <= ws + winMs + 40) seg.push(samples[i]);
          if (seg.length < 5) continue;
          var sp = seg[seg.length - 1].t - seg[0].t;
          if (sp < 120) continue;
          var cs = segmentMotionCandidates(seg);
          for (j = 0; j < cs.length; j++) raw.push({ label: cs[j].label, conf: cs[j].conf, dir: cs[j].dir, t0: seg[0].t, t1: seg[seg.length - 1].t, meta: cs[j], fromFull: false });
        }
      }
    }
    /* 去抖 + 非极大抑制：高置信优先；与已选区间重叠过多则丢弃 */
    raw.sort(function (a, b) {
      if (b.conf !== a.conf) return b.conf - a.conf;
      return (b.t1 - b.t0) - (a.t1 - a.t0);
    });
    var selected = [];
    function overlapRatio(a, b) {
      var lo = Math.max(a.t0, b.t0), hi = Math.min(a.t1, b.t1);
      if (hi <= lo) return 0;
      var md = Math.min(a.t1 - a.t0, b.t1 - b.t0);
      return md > 0 ? (hi - lo) / md : 0;
    }
    for (i = 0; i < raw.length; i++) {
      var c = raw[i];
      if (c.conf < 0.5) continue;
      if ((c.t1 - c.t0) < minDur && !c.fromFull) continue;
      var skip = false;
      for (j = 0; j < selected.length; j++) {
        var ov = overlapRatio(c, selected[j]);
        if (selected[j].label === c.label && ov > 0.15) { skip = true; break; }
        if (ov > 0.4) { skip = true; break; }
      }
      if (!skip) selected.push(c);
      if (selected.length >= 8) break;
    }
    selected.sort(function (a, b) { return a.t0 - b.t0; });
    /* 合并相邻同标签段（间隔 <=200ms） */
    var merged = [];
    for (i = 0; i < selected.length; i++) {
      var cur = { label: selected[i].label, t0: selected[i].t0, t1: selected[i].t1, conf: selected[i].conf, dir: selected[i].dir };
      if (merged.length) {
        var pv = merged[merged.length - 1];
        if (pv.label === cur.label && cur.t0 - pv.t1 <= 200) {
          pv.t1 = Math.max(pv.t1, cur.t1);
          pv.conf = Math.max(pv.conf, cur.conf);
          continue;
        }
      }
      merged.push(cur);
    }
    for (i = 0; i < merged.length; i++) {
      merged[i].t0 = Math.round(merged[i].t0);
      merged[i].t1 = Math.round(merged[i].t1);
      merged[i].conf = roundN(merged[i].conf, 3);
    }
    res.actions = merged;
    res.unknown = merged.length === 0;
    if (merged.length) {
      var best = merged[0];
      for (i = 1; i < merged.length; i++) if (merged[i].conf > best.conf) best = merged[i];
      res.primary = best;
    }
    return res;
  }

  /* ================================================================== */
  /* 手语特征序列（归一化关键点 + 手型 one-hot，按 K 点时间重采样）          */
  /* ================================================================== */
  var SIGN_K = 16;
  var SIGN_DIM = 116;      /* 每只手 58 维（1 存在 + 21*2 坐标 + 15 手型 one-hot），双手 116 */
  var SIGN_SLOT = 58;
  var SIGN_KCONF = 2.2;    /* 距离 -> 置信度 exp(-k*d) */
  var SIGN_ACCEPT = 0.70;  /* 置信度接受阈值，低于则 unknown（不乱猜） */
  var SIGN_MAX_DIST = 0.20;/* 归一化 DTW 距离上限，超过则拒识 */
  var SIGN_BAND = 4;       /* DTW 带宽 */

  /* ref 为整段序列的全局参考（均值腕点/平均掌尺）：保留轨迹、消除画面绝对位置影响 */
  function frameVector(frame, ref) {
    var v = new Array(SIGN_DIM), i;
    for (i = 0; i < SIGN_DIM; i++) v[i] = 0;
    var hands = normHandList(frame && frame.hands).slice();
    if (!hands.length) return v;
    if (hands.length > 2) hands = hands.slice(0, 2);
    hands.sort(function (a, b) { return a[0].x - b[0].x; });
    var n = hands.length;
    var centerX = 0, centerY = 0, scales = 0, k;
    for (k = 0; k < n; k++) {
      centerX += hands[k][0].x; centerY += hands[k][0].y;
      scales += Math.max(1e-4, palmSize(hands[k]));
    }
    centerX /= n; centerY /= n; scales /= n;
    if (ref) {
      if (ref.cx != null) centerX = ref.cx;
      if (ref.cy != null) centerY = ref.cy;
      if (ref.s > 1e-5) scales = ref.s;
    }
    if (!(scales > 1e-5)) return v;
    for (k = 0; k < n; k++) {
      var lm = hands[k], off = k * SIGN_SLOT;
      v[off] = 1;
      for (var j = 0; j < 21; j++) {
        v[off + 1 + j * 2] = (lm[j].x - centerX) / scales;
        v[off + 2 + j * 2] = (lm[j].y - centerY) / scales;
      }
      var lab = classifyStatic(lm).label;
      var li = LABELS.indexOf(lab);
      if (li >= 0) v[off + 43 + li] = 1;
    }
    return v;
  }

  function timelineToFeatures(timeline, K) {
    K = K || SIGN_K;
    var arr = (timeline || []).slice();
    if (!arr.length) return null;
    var idx = 0, i, d;
    arr = arr.filter(function (fr) { return fr && typeof fr.t === 'number'; });
    if (arr.length < 2) return null;
    arr.sort(function (a, b) { return a.t - b.t; });
    var t0 = arr[0].t, t1 = arr[arr.length - 1].t;
    if (!(t1 - t0 > 1e-4)) return null;
    /* 全局参考：所有帧的平均腕点与平均掌尺（带手才计入） */
    var gx = 0, gy = 0, gs = 0, gc = 0;
    for (i = 0; i < arr.length; i++) {
      var hs = normHandList(arr[i] && arr[i].hands);
      for (var q = 0; q < hs.length; q++) {
        gx += hs[q][0].x; gy += hs[q][0].y;
        gs += Math.max(1e-4, palmSize(hs[q])); gc++;
      }
    }
    var ref = null;
    if (gc > 0) ref = { cx: gx / gc, cy: gy / gc, s: gs / gc };
    var raw = [];
    for (i = 0; i < arr.length; i++) raw.push({ t: arr[i].t, v: frameVector(arr[i], ref) });
    var seq = [];
    var j = 0;
    for (i = 0; i < K; i++) {
      var tt = t0 + (t1 - t0) * i / (K - 1);
      while (j < raw.length - 2 && raw[j + 1].t < tt) j++;
      var a = raw[j], b = raw[j + 1] || raw[j];
      var den = b.t - a.t;
      var alpha = den > 1e-9 ? clamp((tt - a.t) / den, 0, 1) : 0;
      var row = new Array(SIGN_DIM);
      for (d = 0; d < SIGN_DIM; d++) row[d] = a.v[d] + (b.v[d] - a.v[d]) * alpha;
      seq.push(row);
    }
    return { seq: seq, t0: t0, t1: t1, dim: SIGN_DIM, k: K };
  }

  function frameDist(a, b) {
    var s = 0, n = Math.min(a.length, b.length), i;
    for (i = 0; i < n; i++) { var d = a[i] - b[i]; s += d * d; }
    return Math.sqrt(s / n);
  }

  function dtwDistance(A, B, band) {
    var n = A.length, m = B.length;
    if (!n || !m) return 99;
    band = (band == null) ? SIGN_BAND : band;
    var INF = 1e9, i, j;
    var dp = [];
    for (i = 0; i <= n; i++) { dp.push([]); for (j = 0; j <= m; j++) dp[i].push(INF); }
    dp[0][0] = 0;
    for (i = 0; i < n; i++) {
      for (j = 0; j < m; j++) {
        if (Math.abs(i - j) > band) continue;
        var best = dp[i][j];
        if (dp[i][j + 1] < best) best = dp[i][j + 1];
        if (dp[i + 1][j] < best) best = dp[i + 1][j];
        if (best >= INF) continue;
        var cost = frameDist(A[i], B[j]);
        if (cost + best < dp[i + 1][j + 1]) dp[i + 1][j + 1] = cost + best;
      }
    }
    if (dp[n][m] >= INF) return 99;
    return dp[n][m] / Math.max(n, m);
  }

  function distToConf(d) { return roundN(Math.exp(-SIGN_KCONF * d), 3); }

  /* ================================================================== */
  /* 时间线合成工具（仅测试/样例用；不再内置任何可识别手语词形）           */
  /* 每个 spec = 手型 + 轨迹 + 重复次数 + 双手关系；转成特征序列供校准/测试 */
  /* ================================================================== */
  function assignOpts(def, extra) {
    var o = {};
    for (var k in def) if (Object.prototype.hasOwnProperty.call(def, k)) o[k] = def[k];
    for (var k2 in extra) if (Object.prototype.hasOwnProperty.call(extra, k2)) o[k2] = extra[k2];
    return o;
  }

  function motionOffset(motion, u) {
    switch (motion) {
      case 'still': return { dx: 0, dy: 0 };
      case 'wave_x': return { dx: Math.sin(2 * Math.PI * u) * 1.3, dy: 0 };
      case 'wave_y': return { dx: 0, dy: Math.sin(2 * Math.PI * u) * 0.9 };
      case 'bow': return { dx: 0, dy: Math.sin(Math.PI * u) * 0.9 };
      case 'tap': return { dx: 0, dy: Math.sin(Math.PI * u) * 0.55 };
      case 'pull': return { dx: 0, dy: 1.1 * u };
      case 'push': return { dx: 0, dy: -1.1 * u };
      case 'up': return { dx: 0, dy: -1.3 * u };
      case 'down': return { dx: 0, dy: 1.3 * u };
      case 'circle': return { dx: Math.cos(2 * Math.PI * u) * 1.3, dy: Math.sin(2 * Math.PI * u) * 1.3 };
      case 'swipe_left': return { dx: -1.6 * u, dy: 0 };
      case 'swipe_right': return { dx: 1.6 * u, dy: 0 };
      case 'swipe_up': return { dx: 0, dy: -1.6 * u };
      case 'swipe_down': return { dx: 0, dy: 1.6 * u };
      default: return { dx: 0, dy: 0 };
    }
  }

  function signTimelineFromSpec(spec) {
    var shapes = Array.isArray(spec.shape) ? spec.shape : [spec.shape];
    var repeat = spec.repeat || 1;
    var cycleMs = spec.cycleMs || 600;
    var N = 12;
    var size = 0.1;   /* makeHandPose 的 palm 参数，掌尺≈0.09 */
    var unit = 0.09;
    var frames = [], c, f;
    for (c = 0; c < repeat; c++) {
      for (f = 0; f < N; f++) {
        var u = f / (N - 1);
        var off = motionOffset(spec.motion, u);
        var bx = 0.5 + off.dx * unit, by = 0.5 + off.dy * unit;
        var hands = [];
        if (shapes.length === 2) {
          var sp = 1.4 * unit;
          hands.push(makeHandPose(assignOpts(SHAPE_DEFS[shapes[0]] || {}, { cx: bx - sp / 2, cy: by, palm: size })));
          hands.push(makeHandPose(assignOpts(SHAPE_DEFS[shapes[1]] || {}, { cx: bx + sp / 2, cy: by, palm: size })));
        } else {
          hands.push(makeHandPose(assignOpts(SHAPE_DEFS[shapes[0]] || {}, { cx: bx, cy: by, palm: size })));
        }
        frames.push({ t: (c * (N - 1) + f) * (cycleMs / (N - 1)), hands: hands });
      }
    }
    return frames;
  }

  /* ================================================================== */
  /* 词典驱动：取词典 + 词条绑定校验                                      */
  /* 说明：不再内置任何简化手语词形模板；所有可识别词均须来自通用手语词典  */
  /* （公开子集或用户导入的授权完整词表），再由手势模板校准绑定 DTW 模板。      */
  /* ================================================================== */
  function getDict() {
    if (G && G.XZSignDictionary) return G.XZSignDictionary;
    if (IS_BROWSER && typeof window !== 'undefined' && window.XZSignDictionary) return window.XZSignDictionary;
    try {
      if (typeof require === 'function') {
        var d = require('./sign_dictionary.js');
        if (d) return d;
      }
    } catch (e) {}
    return null;
  }
  function dictLookup(word) {
    var dict = getDict();
    if (!dict || typeof dict.get !== 'function') return null;
    try { return dict.get(word); } catch (e) { return null; }
  }
  function dictMeta(entry) {
    if (!entry) return { inDictionary: false, pinyin: '', initial: '', category: '', desc: '', en: '' };
    return {
      inDictionary: true,
      pinyin: entry.pinyin || '',
      initial: entry.initial || '',
      category: entry.category || '',
      desc: entry.desc || '',
      en: entry.en || '',
      source: entry.source || '',
      license: entry.license || '',
      variants: entry.variants || 1
    };
  }

  function compactSeq(seq) {
    var out = [], i, j;
    for (i = 0; i < seq.length; i++) {
      var row = new Array(seq[i].length);
      for (j = 0; j < row.length; j++) row[j] = roundN(seq[i][j], 3);
      out.push(row);
    }
    return out;
  }

  /* ================================================================== */
  /* 本地校准存储：localStorage（浏览器）/ 内存（Node，可注入适配器）        */
  /* ================================================================== */
  var STORAGE_KEY = 'xz_gesture_templates_v1';
  var _memStore = {};
  var _storageOverride = null;
  function setStorageAdapter(ad) { _storageOverride = ad || null; }
  function getStorage() {
    if (_storageOverride) return _storageOverride;
    try {
      if (typeof localStorage !== 'undefined' && localStorage && typeof localStorage.getItem === 'function') return localStorage;
    } catch (e) {}
    return {
      getItem: function (k) { return Object.prototype.hasOwnProperty.call(_memStore, k) ? _memStore[k] : null; },
      setItem: function (k, v) { _memStore[k] = String(v); },
      removeItem: function (k) { delete _memStore[k]; }
    };
  }
  function loadLearned() {
    try {
      var raw = getStorage().getItem(STORAGE_KEY);
      if (!raw) return [];
      var d = JSON.parse(raw);
      var list = (d && Array.isArray(d.templates)) ? d.templates : (Array.isArray(d) ? d : []);
      var out = [];
      for (var i = 0; i < list.length; i++) {
        var t = list[i];
        if (!t || !t.name || !Array.isArray(t.samples) || !t.samples.length) continue;
        var word = String(t.word || t.name);
        /* 只保留已绑定模板：必须有词典绑定标记或能在当前词典中查到词条 */
        var entry = dictLookup(word);
        var bound = (t.bound === true) || !!entry;
        if (!bound) continue;
        out.push({
          name: String(t.name), word: word,
          pinyin: t.pinyin != null ? String(t.pinyin) : (entry ? (entry.pinyin || '') : ''),
          initial: t.initial != null ? String(t.initial) : (entry ? (entry.initial || '') : ''),
          category: t.category != null ? String(t.category) : (entry ? (entry.category || '') : ''),
          bound: true, inDictionary: !!entry,
          samples: t.samples, createdAt: t.createdAt || Date.now(), updatedAt: t.updatedAt || Date.now()
        });
      }
      return out;
    } catch (e) { return []; }
  }
  function saveLearned(list) {
    try {
      getStorage().setItem(STORAGE_KEY, JSON.stringify({ version: 2, updatedAt: Date.now(), templates: list }));
      return true;
    } catch (e) { return false; }
  }
  function getAllTemplates() {
    var out = [];
    var learned = loadLearned();
    var names = {};
    for (var i = 0; i < learned.length; i++) {
      names[learned[i].name] = 1;
      out.push({
        name: learned[i].name, word: learned[i].word,
        pinyin: learned[i].pinyin, initial: learned[i].initial, category: learned[i].category,
        bound: true, builtin: false, inDictionary: learned[i].inDictionary,
        samples: learned[i].samples.map(function (s) { return { seq: s }; }),
        createdAt: learned[i].createdAt
      });
    }
    /* 内置标准手语模板（本地动作数据生成）：用户校准了同名词则用用户的 */
    var builtins = buildBuiltinSignTemplates();
    for (var b = 0; b < builtins.length; b++) {
      if (names[builtins[b].name]) continue;
      out.push(builtins[b]);
    }
    return out;
  }
  /* 已录制（已绑定）模板列表；附加只读汇总属性 total/boundCount/count */
  function listTemplates() {
    var learned = loadLearned();
    var out = [], i;
    var names = {};
    for (i = 0; i < learned.length; i++) {
      names[learned[i].name] = 1;
      out.push({
        name: learned[i].name, word: learned[i].word,
        pinyin: learned[i].pinyin, initial: learned[i].initial, category: learned[i].category,
        bound: true, builtin: false, inDictionary: learned[i].inDictionary,
        sampleCount: learned[i].samples.length, createdAt: learned[i].createdAt
      });
    }
    var builtins = buildBuiltinSignTemplates();
    for (var b = 0; b < builtins.length; b++) {
      if (names[builtins[b].name]) continue;
      out.push({
        name: builtins[b].name, word: builtins[b].word,
        pinyin: builtins[b].pinyin, initial: builtins[b].initial, category: builtins[b].category,
        bound: true, builtin: true, inDictionary: true,
        sampleCount: 1, createdAt: 0
      });
    }
    out.total = out.length;
    out.boundCount = out.length;
    out.count = out.length;
    return out;
  }
  /* 手势模板校准：先校验词目在通用手语词典中（opts.allowUnknown 可放行，但标注 inDictionary:false） */
  function learnTemplate(name, timeline, opts) {
    opts = opts || {};
    name = String(name == null ? '' : name).trim();
    if (!name) return { ok: false, error: '词名不能为空' };
    var dict = getDict();
    if (!dict) {
      if (!opts.allowUnknown) return { ok: false, error: '通用手语词典未加载，无法校验词目（请先加载 sign_dictionary.js）' };
    }
    var entry = dictLookup(name);
    if (!entry && !opts.allowUnknown) {
      return { ok: false, error: '该词不在通用手语词典，请先词典检索或导入词表' };
    }
    var feats = timelineToFeatures(timeline, SIGN_K);
    if (!feats) return { ok: false, error: '示范时间线无有效帧' };
    var list = loadLearned();
    var tpl = null, i;
    for (i = 0; i < list.length; i++) if (list[i].name === name) { tpl = list[i]; break; }
    if (!tpl) {
      tpl = { name: name, word: name, samples: [], createdAt: Date.now() };
      list.push(tpl);
    }
    if (tpl.samples.length >= 3) tpl.samples.shift();  /* 最多保留 3 次示范 */
    tpl.samples.push(compactSeq(feats.seq));
    tpl.bound = true;
    tpl.inDictionary = !!entry;
    tpl.pinyin = entry ? (entry.pinyin || '') : '';
    tpl.initial = entry ? (entry.initial || '') : '';
    tpl.category = entry ? (entry.category || '') : '';
    tpl.updatedAt = Date.now();
    var saved = saveLearned(list);
    if (!saved) return { ok: false, error: '模板保存失败（存储不可用）' };
    return {
      ok: true, name: name, word: name, sampleCount: tpl.samples.length, bound: true,
      inDictionary: !!entry, pinyin: tpl.pinyin, initial: tpl.initial, category: tpl.category
    };
  }
  function deleteTemplate(name) {
    name = String(name == null ? '' : name).trim();
    var list = loadLearned();
    var out = [], removed = 0, i;
    for (i = 0; i < list.length; i++) {
      if (list[i].name === name || list[i].word === name) { removed++; continue; }
      out.push(list[i]);
    }
    if (!removed) return { ok: false, error: '未找到识别模板：' + name };
    saveLearned(out);
    return { ok: true, name: name, removed: removed };
  }
  function exportTemplates() {
    var learned = loadLearned();
    var exp = [];
    for (var i = 0; i < learned.length; i++) {
      exp.push({
        name: learned[i].name, word: learned[i].word, pinyin: learned[i].pinyin,
        initial: learned[i].initial, category: learned[i].category,
        bound: true, samples: learned[i].samples, createdAt: learned[i].createdAt, updatedAt: learned[i].updatedAt
      });
    }
    return JSON.stringify({ version: 2, kind: 'xz_gesture_templates', exportedAt: new Date().toISOString(), templates: exp });
  }
  function importTemplates(json, opts) {
    opts = opts || {};
    var d = json;
    try { if (typeof json === 'string') d = JSON.parse(json); } catch (e) { return { ok: false, error: 'JSON 解析失败' }; }
    var arr = (d && Array.isArray(d.templates)) ? d.templates : (Array.isArray(d) ? d : null);
    if (!arr) return { ok: false, error: '模板格式不正确' };
    var list = loadLearned();
    var names = [], imported = 0, skipped = 0, i, j;
    for (i = 0; i < arr.length; i++) {
      var t = arr[i];
      if (!t || !t.name || !Array.isArray(t.samples) || !t.samples.length) { skipped++; continue; }
      var name = String(t.name).trim();
      if (!name) { skipped++; continue; }
      var entry = dictLookup(name);
      if (!entry && t.bound !== true && !opts.allowUnknown) { skipped++; continue; }
      var okSamples = [];
      for (j = 0; j < t.samples.length && okSamples.length < 3; j++) {
        var sq = t.samples[j];
        if (!Array.isArray(sq) || !sq.length || !Array.isArray(sq[0]) || sq[0].length !== SIGN_DIM) continue;
        okSamples.push(compactSeq(sq));
      }
      if (!okSamples.length) { skipped++; continue; }
      var found = null;
      for (j = 0; j < list.length; j++) if (list[j].name === name) { found = list[j]; break; }
      var rec = {
        name: name, word: name, samples: okSamples, bound: true, inDictionary: !!entry,
        pinyin: entry ? (entry.pinyin || '') : (t.pinyin || ''), initial: entry ? (entry.initial || '') : (t.initial || ''),
        category: entry ? (entry.category || '') : (t.category || ''),
        createdAt: (t.createdAt || Date.now()), updatedAt: Date.now()
      };
      if (found) {
        found.samples = okSamples; found.bound = true; found.inDictionary = rec.inDictionary;
        found.pinyin = rec.pinyin; found.initial = rec.initial; found.category = rec.category; found.updatedAt = Date.now();
      } else list.push(rec);
      names.push(name); imported++;
    }
    if (!imported) return { ok: false, error: '没有可导入的有效绑定模板', skipped: skipped };
    saveLearned(list);
    return { ok: true, imported: imported, skipped: skipped, names: names };
  }

  /* ================================================================== */
  /* 手语识别：仅匹配「已绑定模板」的 DTW + 阈值拒识 + 停顿切词            */
  /* 输出候选词与词典元信息；语义消歧交外部大模型语义层（semanticRefine）  */
  /* ================================================================== */
  function matchAgainstTemplates(featSeq, templates) {
    var best = { word: null, confidence: 0, dist: 99, bound: false, template: null };
    for (var i = 0; i < templates.length; i++) {
      var tpl = templates[i];
      if (!tpl || tpl.bound === false || tpl.inDictionary === false) continue;
      var samples = tpl.samples || [];
      var bestForTpl = 99;
      for (var j = 0; j < samples.length; j++) {
        var sq = (samples[j] && samples[j].seq) ? samples[j].seq : samples[j];
        if (!Array.isArray(sq) || !sq.length) continue;
        var dd = dtwDistance(featSeq, sq, SIGN_BAND);
        if (dd < bestForTpl) bestForTpl = dd;
      }
      if (bestForTpl >= 99) continue;
      var cf = distToConf(bestForTpl);
      if (bestForTpl < best.dist) {
        best.dist = bestForTpl; best.confidence = cf; best.word = tpl.word || tpl.name;
        best.bound = true; best.template = tpl;
      }
    }
    return best;
  }
  /* 每段取前 K 个候选（供大模型语义层消歧；不改变 top-1 阈值判定） */
  function rankTemplates(featSeq, templates, topK) {
    topK = topK || 5;
    var list = [];
    for (var i = 0; i < templates.length; i++) {
      var tpl = templates[i];
      if (!tpl || tpl.bound === false || tpl.inDictionary === false) continue;
      var samples = tpl.samples || [];
      var bestForTpl = 99;
      for (var j = 0; j < samples.length; j++) {
        var sq = (samples[j] && samples[j].seq) ? samples[j].seq : samples[j];
        if (!Array.isArray(sq) || !sq.length) continue;
        var dd = dtwDistance(featSeq, sq, SIGN_BAND);
        if (dd < bestForTpl) bestForTpl = dd;
      }
      if (bestForTpl >= 99) continue;
      list.push({ word: tpl.word || tpl.name, confidence: distToConf(bestForTpl), dist: roundN(bestForTpl, 3) });
    }
    list.sort(function (a, b) { return a.dist - b.dist; });
    return list.slice(0, topK);
  }

  function normalizeTemplatesArg(templates) {
    if (!templates) return getAllTemplates();
    if (Array.isArray(templates)) {
      var out = [];
      for (var i = 0; i < templates.length; i++) {
        var t = templates[i];
        if (!t) continue;
        if (typeof t === 'string') {
          /* 按名称从已绑定模板中取 */
          var all = getAllTemplates();
          for (var k = 0; k < all.length; k++) if (all[k].name === t || all[k].word === t) { out.push(all[k]); break; }
        } else if (t.bound === false || t.inDictionary === false) {
          /* 未绑定/非词典词模板不参与识别 */
          continue;
        } else if (Array.isArray(t.samples)) {
          out.push(t);
        } else if (t.name && (t.seq || t.features)) {
          out.push({ name: t.name, word: t.word || t.name, bound: true, samples: [{ seq: t.seq || t.features }] });
        }
      }
      return out;
    }
    return getAllTemplates();
  }

  function splitTimelineSegments(timeline, opts) {
    opts = opts || {};
    var gapMs = opts.gapMs || 380;
    var maxSegMs = opts.maxSegMs || 2400;
    var chunkMs = opts.chunkMs || 1200;
    var arr = (timeline || []).filter(function (fr) { return fr && typeof fr.t === 'number'; });
    arr = arr.slice().sort(function (a, b) { return a.t - b.t; });
    var segs = [], cur = [], i;
    for (i = 0; i < arr.length; i++) {
      if (cur.length && arr[i].t - cur[cur.length - 1].t > gapMs) {
        segs.push(cur); cur = [];
      }
      cur.push(arr[i]);
    }
    if (cur.length) segs.push(cur);
    /* 过长且无停顿的段按时间等分 */
    var out = [];
    for (i = 0; i < segs.length; i++) {
      var s = segs[i];
      var span = s[s.length - 1].t - s[0].t;
      if (span > maxSegMs) {
        var parts = Math.ceil(span / chunkMs);
        var step = span / parts;
        for (var p = 0; p < parts; p++) {
          var a = s[0].t + p * step, b = s[0].t + (p + 1) * step + (p === parts - 1 ? 1 : 0);
          var sub = [];
          for (var j = 0; j < s.length; j++) if (s[j].t >= a && s[j].t < b) sub.push(s[j]);
          if (sub.length >= 2) out.push(sub);
        }
      } else out.push(s);
    }
    return out;
  }

  /* 词典元信息附加到候选词 */
  function attachDictMeta(item, candidate) {
    var entry = dictLookup(item.word);
    var meta = dictMeta(entry);
    item.pinyin = meta.pinyin;
    item.initial = meta.initial;
    item.category = meta.category;
    item.desc = meta.desc;
    item.en = meta.en;
    item.inDictionary = meta.inDictionary;
    if (candidate) {
      item.candidates = candidate;  /* 该段的候选排序（含低于阈值者，供大模型消歧） */
    }
    return item;
  }

  function recognizeSign(timeline, templates, opts) {
    opts = opts || {};
    var tpls = normalizeTemplatesArg(templates);
    var segs = splitTimelineSegments(timeline, opts);
    var topK = opts.candidates || 5;
    var words = [], unknowns = [], candidates = [], spells = [], letterItems = [];
    for (var i = 0; i < segs.length; i++) {
      var seg = segs[i];
      if (seg.length < 2) continue;
      var t0 = seg[0].t, t1 = seg[seg.length - 1].t;
      if (t1 - t0 < 100) continue;
      var feats = timelineToFeatures(seg, SIGN_K);
      if (!feats) {
        unknowns.push({ t0: Math.round(t0), t1: Math.round(t1), confidence: 0, reason: 'no_features' });
        candidates.push({ t0: Math.round(t0), t1: Math.round(t1), accepted: false, options: [] });
        continue;
      }
      var ranked = rankTemplates(feats.seq, tpls, topK);
      var cands = ranked.map(function (c) {
        var entry = dictLookup(c.word);
        var meta = dictMeta(entry);
        return {
          word: c.word, confidence: c.confidence, dist: c.dist,
          pinyin: meta.pinyin, initial: meta.initial, category: meta.category,
          inDictionary: meta.inDictionary
        };
      });
      var best = matchAgainstTemplates(feats.seq, tpls);
      var segCand = { t0: Math.round(t0), t1: Math.round(t1), accepted: false, options: cands };
      var isBuiltinHit = !!(best.template && best.template.builtin);
      var acceptHit = isBuiltinHit ? (best.confidence >= 0.52 && best.dist <= 0.30)
        : (best.confidence >= SIGN_ACCEPT && best.dist <= SIGN_MAX_DIST);
      /* 防指语误判：内置词模板命中时，若字母模板明显更近且段较长（指语特征），改按字母处理 */
      if (acceptHit && isBuiltinHit) {
        try {
          var lmChk = matchLetterTemplates(feats.seq);
          if (lmChk && lmChk.letter && lmChk.dist + 0.03 < best.dist) acceptHit = false;
        } catch (eL) {}
      }
      if (best.word && acceptHit) {
        var w = { word: best.word, confidence: best.confidence, t0: Math.round(t0), t1: Math.round(t1), dist: roundN(best.dist, 3) };
        attachDictMeta(w, cands);
        words.push(w);
        segCand.accepted = true;
        segCand.top = best.word;
      } else {
        unknowns.push({ t0: Math.round(t0), t1: Math.round(t1), confidence: best.confidence, dist: roundN(best.dist, 3), reason: 'below_threshold' });
      }
      /* 指语拼写解码（字母级模板 + 词典全量词拼音索引）：整词模板未命中时逐段识别字母，循环后拼串查词 */
      if (!segCand.accepted) {
        try {
          var spanMs = t1 - t0;
          var single = null;
          if (spanMs <= 1700) {
            var lm = matchLetterTemplates(feats.seq);
            if (lm.letter && lm.dist <= 0.42) single = lm.letter.toLowerCase();
          }
          if (single) {
            letterItems.push({ t: Math.round(t0), t1: Math.round(t1), letters: single });
            segCand.letter = single;
          } else if (spanMs > 1700) {
            var sp = spellDecodeSegment(seg, opts);
            if (sp && sp.letters && sp.letters.length >= 2) {
              letterItems.push({ t: Math.round(t0), t1: Math.round(t1), letters: sp.letters });
              segCand.spell = sp.letters;
              if (sp.words && sp.words.length) segCand.spellCandidates = sp.words.slice(0, 8);
            }
          }
        } catch (eSp) {}
      }
      candidates.push(segCand);
    }
    /* 连续字母（段间间隔 < 2s）拼成指语串 → 词典全量词拼音索引查候选 */
    (function () {
      var qi = 0;
      while (qi < letterItems.length) {
        var run = letterItems[qi].letters, rst = letterItems[qi].t, ren = letterItems[qi].t1;
        var qj = qi + 1;
        while (qj < letterItems.length && letterItems[qj].t - ren < 2000) { run += letterItems[qj].letters; ren = letterItems[qj].t1; qj++; }
        if (run.length >= 2) {
          var cands = dictWordsByPinyin(run);
          spells.push({ t0: rst, t1: ren, letters: run, candidates: cands.slice(0, 8) });
        }
        qi = qj;
      }
    })();
    /* 整段连续指语（无停顿、被长段切分拆开时）：对完整时间线再做一次指语解码，结果合并进 spells */
    try {
      var allFr = (timeline || []).filter(function (fr) { return fr && typeof fr.t === 'number'; }).slice().sort(function (a, b) { return a.t - b.t; });
      if (allFr.length >= 4) {
        var maxGap = 0, gi;
        for (gi = 1; gi < allFr.length; gi++) { var gp = allFr[gi].t - allFr[gi - 1].t; if (gp > maxGap) maxGap = gp; }
        var spanAll = allFr[allFr.length - 1].t - allFr[0].t;
        if (maxGap < 380 && spanAll > 1700) {
          var fullSp = spellDecodeSegment(allFr, opts);
          if (fullSp && fullSp.letters && fullSp.letters.length >= 2) {
            var dupSp = false;
            for (var si = 0; si < spells.length; si++) if (spells[si].letters === fullSp.letters) dupSp = true;
            if (!dupSp) spells.push({ t0: Math.round(allFr[0].t), t1: Math.round(allFr[allFr.length - 1].t), letters: fullSp.letters, candidates: (fullSp.words || []).slice(0, 8) });
          }
        }
      }
    } catch (eW) {}
    var phrase = words.map(function (w) { return w.word; }).join(' ');
    return {
      words: words, phrase: phrase, unknownSegments: unknowns,
      candidates: candidates, spells: spells,
      accepted: words.length, rejected: unknowns.length,
      templates: tpls.length,
      semanticRefined: false,
      /* 提示：候选词已附带词典元信息；语义消歧由外部大模型语义层通过 semanticRefine 完成 */
      note: '候选词与词典元信息已返回，语义消歧由大模型语义层完成'
    };
  }

  /* ================================================================== */
  /* 语义消歧钩子（由外部大模型语义层注入；前端不写任何语言规则）           */
  /* ================================================================== */
  var _semanticRefiner = null;
  function setSemanticRefiner(fn) {
    _semanticRefiner = (typeof fn === 'function') ? fn : null;
    return _semanticRefiner;
  }
  function getSemanticRefiner() {
    if (_semanticRefiner) return _semanticRefiner;
    try {
      if (G && typeof G.XZSignSemanticRefine === 'function') return G.XZSignSemanticRefine;
      if (G && G.XZSignSemanticRefine && typeof G.XZSignSemanticRefine.refine === 'function') return G.XZSignSemanticRefine.refine;
    } catch (e) {}
    return null;
  }
  /* semanticRefine(candidates, context, cb)
   *   candidates：候选词/候选列表（recognizeSign 结果的 candidates 或 words）
   *   context：外部上下文（案件/会话等，原样透传）
   *   cb(err, refined)：语义层回调；若无钩子，直接 cb(null, candidates)
   *   hook 签名：function(candidates, context, cb)
   */
  function semanticRefine(candidates, context, cb) {
    var cands = candidates;
    if (candidates && !Array.isArray(candidates) && typeof candidates === 'object') {
      cands = Array.isArray(candidates.candidates) ? candidates.candidates : (Array.isArray(candidates.words) ? candidates.words : []);
    }
    if (!cands) cands = [];
    var hook = getSemanticRefiner();
    if (typeof hook !== 'function') {
      if (typeof cb === 'function') { try { cb(null, cands); } catch (e) {} }
      return cands;
    }
    if (typeof cb === 'function') {
      try { hook(cands, context || {}, cb); } catch (e) { try { cb(e, cands); } catch (e2) {} }
      return undefined;
    }
    try { return hook(cands, context || {}, function () {}); } catch (e3) { return cands; }
  }

  /* ================================================================== */
  /* 浏览器运行时（仅浏览器调用；Node 下为惰性占位）                       */
  /* ================================================================== */
  var HAND_BONES = [[0, 1], [1, 2], [2, 3], [3, 4], [0, 5], [5, 6], [6, 7], [7, 8],
    [5, 9], [9, 10], [10, 11], [11, 12], [9, 13], [13, 14], [14, 15], [15, 16],
    [13, 17], [17, 18], [18, 19], [19, 20], [0, 17]];
  var ACTION_ZH = {
    swipe_left: '左划', swipe_right: '右划', swipe_up: '上滑', swipe_down: '下滑',
    push: '推', pull: '拉', circle_cw: '顺时针画圈', circle_ccw: '逆时针画圈',
    wave: '挥手', wave_y: '纵向挥手', grab: '抓取', release: '释放',
    pinch_zoom: '捏合缩放', rotate_cw: '顺时针旋转', rotate_ccw: '逆时针旋转', tap: '轻点'
  };

  function releaseStream(session) {
    try { if (session.stream && session.stream.getTracks) { session.stream.getTracks().forEach(function (t) { try { t.stop(); } catch (e) {} }); } } catch (e) {}
    session.stream = null;
    try { if (session.video) session.video.srcObject = null; } catch (e2) {}
  }

  function drawPreview(session, hands) {
    var cv = session.canvas;
    if (!cv || !cv.getContext) return;
    var ctx;
    try { ctx = cv.getContext('2d'); } catch (e) { return; }
    var w = cv.width || 320, h = cv.height || 240;
    try {
      ctx.save();
      ctx.clearRect(0, 0, w, h);
      if (session.video && session.video.readyState >= 2) {
        ctx.translate(w, 0); ctx.scale(-1, 1);
        ctx.drawImage(session.video, 0, 0, w, h);
        ctx.restore();
      } else { ctx.restore(); }
      for (var hi = 0; hi < hands.length; hi++) {
        var lm = hands[hi];
        if (!lm || lm.length < 21) continue;
        ctx.fillStyle = hi === 0 ? '#4fe3c1' : '#ffd166';
        for (var bi = 0; bi < HAND_BONES.length; bi++) {
          var a = lm[HAND_BONES[bi][0]], b = lm[HAND_BONES[bi][1]];
          ctx.beginPath();
          ctx.moveTo((1 - a.x) * w, a.y * h);
          ctx.lineTo((1 - b.x) * w, b.y * h);
          ctx.strokeStyle = ctx.fillStyle;
          ctx.lineWidth = 2;
          ctx.stroke();
        }
        for (var j = 0; j < 21; j++) {
          ctx.beginPath();
          ctx.arc((1 - lm[j].x) * w, lm[j].y * h, 3, 0, Math.PI * 2);
          ctx.fill();
        }
      }
    } catch (e2) {}
  }

  function createSession(opts) {
    opts = opts || {};
    var session = {
      active: false, starting: null, startGen: 0, error: '', cpuMode: false,
      video: opts.videoEl || null, canvas: opts.canvasEl || null, cameraPreview: null,
      detector: null, stream: null, raf: 0, lastDetect: 0,
      listeners: [], timeline: [], timelineMaxMs: opts.timelineMaxMs || 7000,
      voteBuf: [], result: null, lastMotionAt: 0, lastSignAt: 0,
      motion: null, signs: null, statics: null, twoHand: null, staticVote: null,
      detectInterval: 66
    };
    session.cameraPreview = session.canvas;
    session.onResult = function (cb) {
      if (typeof cb === 'function' && session.listeners.indexOf(cb) < 0) session.listeners.push(cb);
      return session;
    };
    session.setCanvas = function (cv) { session.canvas = cv; session.cameraPreview = cv; };
    session.setVideo = function (v) { session.video = v; };
    session.getTimeline = function () { return session.timeline.slice(); };

    function emit() {
      for (var i = 0; i < session.listeners.length; i++) {
        try { session.listeners[i](session.result); } catch (e) {}
      }
    }

    function analyze(handsRaw, t, handedness) {
      if (typeof t !== 'number') t = nowMs();
      var hands = normHandList(handsRaw);
      var frame = { t: t, hands: hands };
      session.timeline.push(frame);
      while (session.timeline.length && t - session.timeline[0].t > session.timelineMaxMs) session.timeline.shift();
      /* 静态每帧分类 + 5 帧投票（>=3 一致） */
      var statics = [];
      var hl = [];
      for (var i = 0; i < hands.length; i++) {
        var hLabel = null;
        try {
          if (handedness && handedness[i] && handedness[i][0]) hLabel = handedness[i][0].categoryName || handedness[i][0].displayName || null;
        } catch (e) {}
        hl.push(hLabel);
        statics.push(classifyStatic(hands[i], hLabel));
      }
      session.statics = statics;
      if (statics.length) {
        session.voteBuf.push(statics[0].label);
        while (session.voteBuf.length > 5) session.voteBuf.shift();
        session.staticVote = voteLabels(session.voteBuf, { minCount: 3 });
      } else {
        session.voteBuf.length = 0;
        session.staticVote = { label: 'unknown', count: 0, total: 0, ok: false };
      }
      session.twoHand = hands.length >= 2 ? classifyTwoHands(hands[0], hands[1]) : null;
      /* 动态动作：约每 250ms 对最近 2.2s 轨迹识别 */
      if (t - session.lastMotionAt > 250) {
        session.lastMotionAt = t;
        var mt = [];
        for (var im = 0; im < session.timeline.length; im++) if (session.timeline[im].t >= t - 2200) mt.push(session.timeline[im]);
        session.motion = classifyMotion(mt);
      }
      /* 手语：约每 600ms 对最近 4.5s 轨迹识别 */
      if (t - session.lastSignAt > 600) {
        session.lastSignAt = t;
        var st = [];
        for (var is = 0; is < session.timeline.length; is++) if (session.timeline[is].t >= t - 4500) st.push(session.timeline[is]);
        session.signs = recognizeSign(st);
      }
      session.result = {
        t: t, hands: hands, handedness: hl, statics: statics, staticVote: session.staticVote,
        twoHand: session.twoHand, motion: session.motion, signs: session.signs
      };
      drawPreview(session, hands);
      emit();
      return session.result;
    }
    session.feedLandmarks = function (handsRaw, t, handedness) { return analyze(handsRaw, t, handedness); };

    function loop() {
      if (!session.active) return;
      session.raf = (typeof requestAnimationFrame === 'function') ? requestAnimationFrame(loop) : setTimeout(loop, 30);
      var v = session.video, d = session.detector;
      if (!v || !d || v.readyState < 2) return;
      var now = nowMs();
      if (now - session.lastDetect < session.detectInterval) return;
      session.lastDetect = now;
      var res = null;
      try { res = d.detectForVideo(v, now); } catch (e) { return; }
      try {
        if (res && res.landmarks) analyze(res.landmarks, now, res.handedness);
        else analyze([], now, null);
      } catch (e2) {}
    }

    session.start = function () {
      if (session.active) return Promise.resolve(session.getState ? session.getState() : { active: true });
      if (session.starting) return session.starting;
      /* 启动代次：stop() 会递增 startGen，未完成的启动在下一个 await 点发现后释放摄像头/检测器并取消，
       * 避免“启动过程中关闭识别”后摄像头仍被占用（页面显示已停止但硬件未释放）。 */
      var gen = ++session.startGen;
      function cancelledError() { var ce = new Error('摄像头启动已取消'); ce.cancelled = true; return ce; }
      session.starting = (async function () {
        var stream = null;
        var detector = null;
        try {
          session.error = '';
          if (typeof navigator === 'undefined' || !navigator.mediaDevices || typeof navigator.mediaDevices.getUserMedia !== 'function') {
            throw new Error('当前环境不支持摄像头（navigator.mediaDevices.getUserMedia 不可用）');
          }
          var video = session.video;
          if (!video) {
            video = document.createElement('video');
            video.playsInline = true; video.muted = true;
            session.video = video;
          }
          stream = await navigator.mediaDevices.getUserMedia({
            video: { width: { ideal: 640 }, height: { ideal: 480 }, facingMode: 'user' }, audio: false
          });
          if (gen !== session.startGen) {
            try { stream.getTracks().forEach(function (t) { try { t.stop(); } catch (e0) {} }); } catch (e1) {}
            throw cancelledError();
          }
          session.stream = stream;
          video.srcObject = stream;
          try { await video.play(); } catch (ePlay) {}
          var base = opts.modelBase || 'https://app.local/assets/mp';
          /* 模块化动态 import 本地离线包（与 scene_gesture_ai.js 一致）
           * 闻简 ArkWeb 适配：resource://rawfile 页面 origin 为 null，动态 import 会被 CORS 拦截，
           * 优先使用经典脚本 vision_bundle_classic.js 暴露的 window.XZ_VISION_BUNDLE。 */
          var mod = (typeof window !== 'undefined' && window.XZ_VISION_BUNDLE)
            ? window.XZ_VISION_BUNDLE
            : await import(base + '/vision_bundle.mjs');
          var fileset = await mod.FilesetResolver.forVisionTasks(base + '/wasm');
          if (gen !== session.startGen) throw cancelledError();
          var baseOpts = {
            baseOptions: { modelAssetPath: base + '/hand_landmarker.task', delegate: 'GPU' },
            runningMode: 'VIDEO', numHands: opts.numHands || 2,
            minHandDetectionConfidence: 0.5, minHandPresenceConfidence: 0.5, minTrackingConfidence: 0.5
          };
          try {
            detector = await mod.HandLandmarker.createFromOptions(fileset, baseOpts);
            session.cpuMode = false;
          } catch (eGpu) {
            if (gen !== session.startGen) throw cancelledError();
            baseOpts.baseOptions.delegate = 'CPU';
            detector = await mod.HandLandmarker.createFromOptions(fileset, baseOpts);
            session.cpuMode = true;
          }
          if (gen !== session.startGen) {
            try { if (detector && typeof detector.close === 'function') detector.close(); } catch (e2) {}
            detector = null;
            throw cancelledError();
          }
          session.detector = detector;
          session.detectInterval = session.cpuMode ? 110 : 66;
          session.active = true;
          session.lastDetect = 0;
          loop();
          return session.getState ? session.getState() : { active: true };
        } catch (e) {
          if (gen === session.startGen) {
            /* 非取消的真实失败：如实清理并记录错误 */
            session.active = false;
            session.error = errText(e);
            if (detector && session.detector !== detector) { try { if (typeof detector.close === 'function') detector.close(); } catch (e3) {} }
            releaseStream(session);
          } else {
            /* 已被 stop() 取消：摄像头/检测器已在上面释放，不覆盖页面“已停止”状态 */
            session.error = errText(e);
          }
          throw e;
        } finally {
          session.starting = null;
        }
      })();
      return session.starting;
    };

    session.stop = function () {
      session.startGen++;
      session.active = false;
      if (session.raf) {
        try { if (typeof cancelAnimationFrame === 'function') cancelAnimationFrame(session.raf); else clearTimeout(session.raf); } catch (e) {}
        session.raf = 0;
      }
      releaseStream(session);
      try { if (session.detector && typeof session.detector.close === 'function') session.detector.close(); } catch (e2) {}
      session.detector = null;
      session.timeline.length = 0; session.voteBuf.length = 0;
      return session.getState ? session.getState() : { active: false };
    };

    session.getState = function () {
      return {
        active: !!session.active, starting: !!session.starting, error: session.error, cpuMode: !!session.cpuMode,
        staticVote: session.staticVote, twoHand: session.twoHand,
        motion: session.motion ? session.motion.primary : null,
        signs: session.signs ? session.signs.phrase : '',
        frames: session.timeline.length,
        templateCount: listTemplates().length,
        dictionaryCount: (function () { var d = getDict(); return d ? d.count : 0; })()
      };
    };
    return session;
  }

  /* ================================================================== */
  /* 独立面板 attachPanel(box)：摄像头 + 词典检索 + 手势模板校准 + 词表/模板管理 */
  /* ================================================================== */
  function ensurePanelStyle() {
    if (!IS_BROWSER) return;
    if (document.getElementById('xzmStyle')) return;
    try {
      var st = document.createElement('style');
      st.id = 'xzmStyle';
      st.textContent = [
        '.xzm-panel{font-family:system-ui,"Microsoft YaHei",sans-serif;color:#e8f1f5;background:linear-gradient(180deg,#10222b,#0b171e);border:1px solid #235063;border-radius:12px;padding:12px;max-width:760px;box-shadow:0 8px 28px rgba(0,0,0,.35)}',
        '.xzm-panel h3{margin:0 0 8px;font-size:15px;color:#7fe7d0;letter-spacing:.3px}',
        '.xzm-panel h4{margin:10px 0 4px;font-size:13px;color:#7fe7d0}',
        '.xzm-row{display:flex;gap:8px;flex-wrap:wrap;align-items:center;margin:6px 0}',
        '.xzm-preview{position:relative;background:#000;border-radius:8px;overflow:hidden;border:1px solid #1d3f4e;min-height:120px}',
        '.xzm-preview video{display:none}',
        '.xzm-canvas{width:100%;max-width:420px;height:auto;display:block}',
        '.xzm-btn{cursor:pointer;border:1px solid #2f6a80;background:#14323f;color:#d7f4ee;border-radius:8px;padding:6px 10px;font-size:12px}',
        '.xzm-btn:hover{background:#1b4658}.xzm-btn.on{background:#1d7a64;border-color:#35c7a6}',
        '.xzm-btn.warn{border-color:#7a3b3b;background:#3a1c1c;color:#ffd2d2}',
        '.xzm-input{background:#0b1a21;border:1px solid #2f6a80;color:#e8f1f5;border-radius:8px;padding:6px 8px;font-size:13px;width:130px}',
        '.xzm-res{background:#0b1a21;border:1px solid #1d3f4e;border-radius:8px;padding:8px 10px;font-size:13px;line-height:1.7;min-height:66px}',
        '.xzm-res b{color:#7fe7d0}.xzm-tag{display:inline-block;background:#14323f;border:1px solid #2f6a80;border-radius:6px;padding:1px 7px;margin:2px 4px 2px 0;font-size:12px}',
        '.xzm-list{max-height:150px;overflow:auto;font-size:12px;background:#0b1a21;border:1px solid #1d3f4e;border-radius:8px;padding:6px}',
        '.xzm-item{display:flex;justify-content:space-between;align-items:center;gap:6px;padding:2px 0;border-bottom:1px dashed #173241}',
        '.xzm-item:last-child{border-bottom:none}',
        '.xzm-note{font-size:11px;color:#8fb3bf;margin-top:6px;line-height:1.5}',
        '.xzm-badge{font-size:11px;border-radius:5px;padding:0 5px;background:#123d33;color:#7fe7d0;margin-left:4px}.xzm-badge.user{background:#3d3212;color:#ffd166}',
        '.xzm-stats{font-size:11px;color:#8fb3bf}',
        '.xzm-dictword{color:#d7f4ee}.xzm-dictmeta{color:#8fb3bf;font-size:11px;margin-left:6px}',
        '.xzm-textarea{width:100%;max-width:720px;min-height:48px;background:#0b1a21;border:1px solid #2f6a80;color:#e8f1f5;border-radius:8px;padding:6px 8px;font-size:12px;resize:vertical}'
      ].join('\n');
      document.head.appendChild(st);
    } catch (e) {}
  }

  function attachPanel(box) {
    if (!IS_BROWSER) return null;
    var host = (typeof box === 'string') ? document.getElementById(box) : box;
    if (!host) {
      host = document.createElement('div');
      host.style.cssText = 'position:fixed;right:14px;bottom:14px;z-index:99999;width:460px;max-width:94vw';
      document.body.appendChild(host);
    }
    ensurePanelStyle();
    var session = createSession({});
    var wrap = document.createElement('div');
    wrap.className = 'xzm-panel';
    wrap.innerHTML =
      '<h3>多模态手势 · 通用手语词典识别（本地·可校准）</h3>' +
      '<div class="xzm-preview"><video playsinline muted></video><canvas class="xzm-canvas" width="420" height="300"></canvas></div>' +
      '<div class="xzm-row">' +
      '<button class="xzm-btn" data-act="start">启动摄像头</button>' +
      '<button class="xzm-btn" data-act="stop">停止</button>' +
      '<span data-el="status" style="font-size:12px;color:#8fb3bf">未启动</span>' +
      '</div>' +
      '<div class="xzm-res" data-el="res">等待手势…</div>' +
      '<div class="xzm-row">' +
      '<input class="xzm-input" data-el="teachName" placeholder="词典词目，如：谢谢" maxlength="24" style="width:160px">' +
      '<button class="xzm-btn" data-act="teach">手势模板校准 2 秒</button>' +
      '<button class="xzm-btn" data-act="speak">播报短语</button>' +
      '</div>' +
      '<h4>3D 数字人 · 手语演示（示意动画，校准可覆盖）</h4>' +
      '<div class="xzm-row">' +
      '<input class="xzm-input" data-el="saText" placeholder="输入中文，如：你好 谢谢 帮助" maxlength="120" style="width:230px">' +
      '<button class="xzm-btn" data-act="saPlay">数字人演示</button>' +
      '<button class="xzm-btn" data-act="saStop">停止</button>' +
      '</div>' +
      '<div class="xzm-res" data-el="saSub" style="min-height:40px">当前词：—</div>' +
      '<div class="xzm-row">' +
      '<button class="xzm-btn" data-act="saFromTeach">用当前校准手势演示</button>' +
      '<span data-el="saTeachInfo" style="font-size:12px;color:#8fb3bf">最近校准：—</span>' +
      '</div>' +
      '<div class="xzm-note" data-el="saNote">3D 示意动画（基于通用手语词形的艺术化示意），非官方标准动作库；可由校准数据重录/覆盖。可先用上方摄像头手势模板校准，再点“用当前校准手势演示”或绑定到某词覆盖内置示意动作。</div>' +
      '<h4>通用手语词典</h4>' +
      '<div class="xzm-row xzm-stats" data-el="dictStats">词典加载中…</div>' +
      '<div class="xzm-row">' +
      '<input class="xzm-input" data-el="dictSearch" placeholder="词目/拼音/首字母/分类" style="width:180px">' +
      '<select class="xzm-input" data-el="dictCat" style="width:110px"></select>' +
      '<button class="xzm-btn" data-act="dictQuery">检索</button>' +
      '<button class="xzm-btn" data-act="dictClear">清空</button>' +
      '</div>' +
      '<div class="xzm-list" data-el="dictList" style="max-height:190px"></div>' +
      '<div class="xzm-row" style="font-size:12px;color:#8fb3bf">已录制手势模板（须先绑定词典词目）</div>' +
      '<div class="xzm-list" data-el="list"></div>' +
      '<div class="xzm-row">' +
      '<button class="xzm-btn" data-act="export">导出模板 JSON</button>' +
      '<button class="xzm-btn" data-act="import">导入模板 JSON</button>' +
      '<input type="file" accept=".json,application/json" data-el="file" style="display:none">' +
      '</div>' +
      '<div class="xzm-row">' +
      '<button class="xzm-btn" data-act="dictImport">导入词表文件（JSON/CSV/TSV）</button>' +
      '<input type="file" accept=".json,.csv,.tsv,.txt,application/json,text/csv,text/tab-separated-values,text/plain" data-el="dictFile" style="display:none">' +
      '<button class="xzm-btn" data-act="dictExportJson">导出词典 JSON</button>' +
      '<button class="xzm-btn" data-act="dictExportCsv">导出词典 CSV</button>' +
      '</div>' +
      '<div class="xzm-row">' +
      '<textarea class="xzm-textarea" data-el="dictText" placeholder="或在此粘贴词表文本：JSON 数组/对象 或 CSV/TSV（首行表头，如 word,词目 或 word,pinyin,initial,category,desc）"></textarea>' +
      '</div>' +
      '<div class="xzm-row">' +
      '<button class="xzm-btn" data-act="dictImportText">导入文本词表</button>' +
      '</div>' +
      '<div class="xzm-note">通用手语词典（公开词表子集，可导入授权完整词表）；语义消歧由大模型完成。内置不预置简化词形，每个可识别词须先在词典中检索并通过“手势模板校准”绑定手势模板（本地保存，不上传）。识别结果仅作辅助沟通，复杂手语需人工确认。播报依赖全双工语音（XZDuplexVoice），未接入时仅提示。</div>';
    host.appendChild(wrap);
    var video = wrap.querySelector('video');
    var canvas = wrap.querySelector('.xzm-canvas');
    session.setVideo(video); session.setCanvas(canvas);
    var elStatus = wrap.querySelector('[data-el="status"]');
    var elRes = wrap.querySelector('[data-el="res"]');
    var elList = wrap.querySelector('[data-el="list"]');
    var elName = wrap.querySelector('[data-el="teachName"]');
    var elFile = wrap.querySelector('[data-el="file"]');
    var elDictStats = wrap.querySelector('[data-el="dictStats"]');
    var elDictSearch = wrap.querySelector('[data-el="dictSearch"]');
    var elDictCat = wrap.querySelector('[data-el="dictCat"]');
    var elDictList = wrap.querySelector('[data-el="dictList"]');
    var elDictFile = wrap.querySelector('[data-el="dictFile"]');
    var elDictText = wrap.querySelector('[data-el="dictText"]');
    var rec = { active: false, name: '', t0: 0, t1: 0, frames: [] };
    var lastPhrase = '';
    var lastTeach = null; /* 最近一次手势模板校准的原始关键点 timeline（供 3D 数字人重定向演示） */
    var elSaText = wrap.querySelector('[data-el="saText"]');
    var elSaSub = wrap.querySelector('[data-el="saSub"]');
    var elSaTeachInfo = wrap.querySelector('[data-el="saTeachInfo"]');
    var saUnbind = [];

    function setStatus(s) { elStatus.textContent = String(s || ''); }
    function esc(s) {
      return String(s == null ? '' : s).replace(/[&<>"']/g, function (c) {
        return ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[c];
      });
    }
    function getDictSafe() { return getDict(); }

    /* ---------- 词典统计 / 分类下拉 ---------- */
    function renderDictStats() {
      var d = getDictSafe();
      var nTpl = listTemplates().length;
      if (!d) {
        elDictStats.textContent = '词典未加载：请先加载 sign_dictionary_data.js 与 sign_dictionary.js';
        return;
      }
      var st = d.stats();
      elDictStats.innerHTML = '词典 <b>' + st.count + '</b> 词 · 已录绑定模板 <b>' + nTpl + '</b> 个 · 完整性：' +
        (st.isComplete ? '<span style="color:#7fe7d0">完整（已覆盖官方全量）</span>' : '<span style="color:#ffd166">公开子集 / 可导入授权完整词表</span>') +
        '（官方 ' + st.officialTotal + ' 词；拼音 ' + st.withPinyin + ' 条）';
    }
    function renderDictCategories() {
      var d = getDictSafe();
      if (!elDictCat) return;
      var cur = elDictCat.value || '';
      elDictCat.innerHTML = '';
      var opt0 = document.createElement('option');
      opt0.value = ''; opt0.textContent = '全部分类';
      elDictCat.appendChild(opt0);
      if (!d) return;
      var cats = d.categories();
      for (var i = 0; i < cats.length; i++) {
        var o = document.createElement('option');
        o.value = cats[i].name; o.textContent = cats[i].name + '(' + cats[i].count + ')';
        elDictCat.appendChild(o);
      }
      if (cur) elDictCat.value = cur;
    }

    /* ---------- 词典检索结果 ---------- */
    function tplMap() {
      var map = {}, list = listTemplates();
      for (var i = 0; i < list.length; i++) map[list[i].word] = list[i];
      return map;
    }
    function renderDictResults() {
      var d = getDictSafe();
      elDictList.innerHTML = '';
      if (!d) {
        elDictList.innerHTML = '<div class="xzm-note">词典未加载</div>';
        return;
      }
      var q = String(elDictSearch.value || '').trim();
      var cat = elDictCat.value || '';
      var rows;
      if (q) {
        rows = d.search(q, { category: cat || undefined, limit: 60 });
        elDictStats.setAttribute('data-q', '');
      } else {
        rows = cat ? d.list({ category: cat, offset: 0, limit: 60 }) : d.list({ offset: 0, limit: 60 });
      }
      var tm = tplMap();
      var total = rows.total != null ? rows.total : rows.length;
      var head = document.createElement('div');
      head.className = 'xzm-note';
      head.textContent = (q ? '检索“' + q + '”' : (cat ? '分类“' + cat + '”' : '词典词目')) + '：显示 ' + rows.length + ' / 共 ' + total + ' 条' + (q ? '（点击“录制手势绑定”开始校准）' : '');
      elDictList.appendChild(head);
      for (var i = 0; i < rows.length; i++) {
        (function (e) {
          var row = document.createElement('div');
          row.className = 'xzm-item';
          var left = document.createElement('span');
          var w = document.createElement('span');
          w.className = 'xzm-dictword'; w.textContent = e.word;
          left.appendChild(w);
          var meta = document.createElement('span');
          meta.className = 'xzm-dictmeta';
          meta.textContent = (e.pinyin || '—') + ' · ' + (e.category || '其他') + ' · 首字母 ' + (e.initial || '#');
          left.appendChild(meta);
          var bound = tm[e.word];
          var badge = document.createElement('span');
          badge.className = 'xzm-badge' + (bound ? ' user' : '');
          badge.textContent = bound ? ('已绑定×' + bound.sampleCount) : '未绑定';
          left.appendChild(badge);
          row.appendChild(left);
          var btn = document.createElement('button');
          btn.className = 'xzm-btn';
          btn.style.padding = '1px 8px'; btn.style.fontSize = '11px';
          btn.textContent = '录制手势绑定';
          btn.addEventListener('click', function () {
            elName.value = e.word;
            startTeach(e.word);
          });
          row.appendChild(btn);
          elDictList.appendChild(row);
        })(rows[i]);
      }
    }

    /* ---------- 已录制模板列表 ---------- */
    function renderTemplates() {
      var list = listTemplates();
      elList.innerHTML = '';
      if (!list.length) {
        var none = document.createElement('div');
        none.className = 'xzm-note';
        none.textContent = '尚无已绑定模板：请在上方检索词典词目后点击“录制手势绑定”。';
        elList.appendChild(none);
      }
      for (var i = 0; i < list.length; i++) {
        (function (t) {
          var row = document.createElement('div');
          row.className = 'xzm-item';
          var left = document.createElement('span');
          var nm = document.createElement('span');
          nm.textContent = t.word;
          left.appendChild(nm);
          var meta = document.createElement('span');
          meta.className = 'xzm-dictmeta';
          meta.textContent = (t.pinyin || '—') + ' · ' + (t.category || '未分类') + (t.inDictionary ? '' : ' · 非词典词');
          left.appendChild(meta);
          var badge = document.createElement('span');
          badge.className = 'xzm-badge user';
          badge.textContent = '已录×' + t.sampleCount;
          left.appendChild(badge);
          row.appendChild(left);
          var del = document.createElement('button');
          del.className = 'xzm-btn warn'; del.style.padding = '1px 8px'; del.style.fontSize = '11px';
          del.textContent = '删除';
          del.addEventListener('click', function () {
            var r = deleteTemplate(t.word);
            setStatus(r.ok ? ('已删除已校准词：' + t.word) : (r.error || '删除失败'));
            renderTemplates(); renderDictStats(); renderDictResults();
          });
          row.appendChild(del);
          elList.appendChild(row);
        })(list[i]);
      }
      renderDictStats();
    }

    function fmtConf(c) { return (Math.round((c || 0) * 100)) + '%'; }

    /* ---------- 识别结果展示（候选 + 词典元信息；语义消歧交大模型） ---------- */
    function renderResult(r) {
      if (!r) return;
      var html = '';
      var sv = r.staticVote || {};
      if (sv.ok) html += '<div><b>静态手势：</b>' + (LABEL_ZH[sv.label] || sv.label) + '（' + sv.label + '，' + fmtConf(sv.confidence) + '，票 ' + sv.count + '/' + sv.total + '）</div>';
      else if (r.statics && r.statics.length) html += '<div><b>静态手势：</b>识别中（' + (LABEL_ZH[r.statics[0].label] || r.statics[0].label) + '，' + fmtConf(r.statics[0].confidence) + '）</div>';
      else html += '<div><b>静态手势：</b>未检测到手</div>';
      if (r.twoHand) html += '<div><b>双手：</b>' + esc(r.twoHand.hint || LABEL_ZH[r.twoHand.label] || r.twoHand.label) + '（' + fmtConf(r.twoHand.confidence) + '）</div>';
      if (r.motion && r.motion.actions && r.motion.actions.length) {
        var acts = r.motion.actions.map(function (a) {
          return '<span class="xzm-tag">' + esc(ACTION_ZH[a.label] || a.label) + (a.dir ? '·' + esc(a.dir) : '') + ' ' + fmtConf(a.conf) + '</span>';
        }).join('');
        html += '<div><b>动态动作：</b>' + acts + '</div>';
      } else html += '<div><b>动态动作：</b>—</div>';
      if (r.signs && r.signs.words && r.signs.words.length) {
        lastPhrase = r.signs.phrase;
        var ws = r.signs.words.map(function (w) {
          return '<span class="xzm-tag">' + esc(w.word) + (w.category ? '·' + esc(w.category) : '') + ' ' + fmtConf(w.confidence) + '</span>';
        }).join('');
        html += '<div><b>手语词（词典绑定模板匹配）：</b>' + ws + '</div><div><b>短语：</b>' + esc(r.signs.phrase) + '</div>';
      } else html += '<div><b>手语词：</b>—（未绑定模板或未达阈值不猜测）</div>';
      if (rec.active) html += '<div style="color:#ffd166"><b>手势模板校准中…</b> ' + esc(rec.name) + '（剩余 ' + Math.max(0, Math.ceil((rec.t1 - (r.t || 0)) / 100) / 10) + 's）</div>';
      elRes.innerHTML = html;
    }

    function onRes(r) {
      renderResult(r);
      if (!rec.active) return;
      if (r.hands && r.hands.length) rec.frames.push({ t: r.t, hands: r.hands });
      if (r.t >= rec.t1) finishRec();
    }
    session.onResult(onRes);

    function finishRec() {
      if (!rec.active) return;
      rec.active = false;
      var name = rec.name;
      var frames = rec.frames.slice();
      rec.frames = [];
      if (!frames.length) {
        setStatus('校准失败：录制期间未检测到手，请把手放在镜头内再试');
        return;
      }
      var res = learnTemplate(name, frames);
      if (res.ok) {
        lastTeach = { word: name, frames: frames };
        if (elSaTeachInfo) elSaTeachInfo.textContent = '最近校准：' + name + '（' + frames.length + ' 帧）';
        setStatus('已绑定词典词目“' + name + '”（' + (res.category || '未分类') + '，拼音 ' + (res.pinyin || '—') + '，样本 ' + res.sampleCount + ' 次）');
        renderTemplates(); renderDictResults();
      } else {
        setStatus('校准失败：' + (res.error || '未知错误'));
      }
    }

    function startTeach(word) {
      var name = String(word == null ? elName.value : word).trim();
      if (!name) { setStatus('请先输入词典词目（可在上方词典检索后点“录制手势绑定”）'); try { elName.focus(); } catch (e) {} return; }
      var d = getDictSafe();
      if (d && !d.get(name)) {
        setStatus('该词不在通用手语词典，请先词典检索或导入词表');
        return;
      }
      if (!session.active) { setStatus('请先启动摄像头（已填入词目：' + name + '）'); return; }
      rec.active = true; rec.name = name; rec.frames = [];
      var now = nowMs();
      rec.t0 = now; rec.t1 = now + 2000;
      setStatus('手势模板校准“' + name + '”2 秒…');
    }

    /* ---------- 文件下载小工具 ---------- */
    function downloadText(name, text, mime) {
      var blob = new Blob([text], { type: mime || 'application/json' });
      var a = document.createElement('a');
      a.href = URL.createObjectURL(blob);
      a.download = name;
      document.body.appendChild(a); a.click();
      setTimeout(function () { try { URL.revokeObjectURL(a.href); a.remove(); } catch (e) {} }, 500);
    }

    /* ---------- 交互绑定 ---------- */
    wrap.querySelector('[data-act="start"]').addEventListener('click', function () {
      setStatus('初始化摄像头与本地模型…');
      session.start().then(function () {
        setStatus('运行中' + (session.cpuMode ? '（CPU 回退）' : '（GPU）'));
      }, function (e) {
        setStatus('启动失败：' + errText(e));
      });
    });
    wrap.querySelector('[data-act="stop"]').addEventListener('click', function () {
      session.stop();
      if (rec.active) { rec.active = false; rec.frames = []; }
      setStatus('已停止');
    });
    wrap.querySelector('[data-act="teach"]').addEventListener('click', function () { startTeach(elName.value); });
    wrap.querySelector('[data-act="speak"]').addEventListener('click', function () {
      if (!lastPhrase) { setStatus('暂无可播报的手语短语'); return; }
      try {
        var dv = (typeof window !== 'undefined') ? window.XZDuplexVoice : null;
        if (dv && typeof dv.speak === 'function') {
          dv.speak(lastPhrase);
          setStatus('已交全双工语音播报：' + lastPhrase);
        } else {
          setStatus('未接入全双工语音：请先接入 XZDuplexVoice（短语已显示：' + lastPhrase + '）');
        }
      } catch (e) { setStatus('播报失败：' + errText(e)); }
    });
    wrap.querySelector('[data-act="export"]').addEventListener('click', function () {
      try {
        downloadText('xz_gesture_templates.json', exportTemplates(), 'application/json');
        setStatus('已导出模板 JSON');
      } catch (e) { setStatus('导出失败：' + errText(e)); }
    });
    wrap.querySelector('[data-act="import"]').addEventListener('click', function () { try { elFile.value = ''; elFile.click(); } catch (e) {} });
    elFile.addEventListener('change', function () {
      var f = elFile.files && elFile.files[0];
      if (!f) return;
      var fr = new FileReader();
      fr.onload = function () {
        var res = importTemplates(String(fr.result || ''));
        if (res.ok) { setStatus('已导入 ' + res.imported + ' 个绑定模板（跳过 ' + (res.skipped || 0) + '）：' + (res.names || []).join('、')); renderTemplates(); renderDictResults(); }
        else setStatus('导入失败：' + (res.error || ''));
      };
      fr.onerror = function () { setStatus('读取文件失败'); };
      fr.readAsText(f);
    });

    /* 词典检索 */
    function doDictQuery() { renderDictResults(); }
    wrap.querySelector('[data-act="dictQuery"]').addEventListener('click', doDictQuery);
    elDictSearch.addEventListener('keydown', function (ev) { if (ev && ev.key === 'Enter') doDictQuery(); });
    elDictCat.addEventListener('change', doDictQuery);
    wrap.querySelector('[data-act="dictClear"]').addEventListener('click', function () {
      elDictSearch.value = ''; elDictCat.value = ''; renderDictResults();
    });

    /* 词典导入 */
    function reportDictImport(res, label) {
      if (!res) { setStatus('导入失败：无返回'); return; }
      if (!res.ok && !res.added && !res.updated) {
        setStatus('导入失败：' + ((res.errors && res.errors[0] && res.errors[0].error) || '无有效数据') + (res.errors && res.errors[0] ? ('（第 ' + res.errors[0].row + ' 行）') : ''));
        return;
      }
      var errN = res.errorCount != null ? res.errorCount : (res.errors ? res.errors.length : 0);
      var msg = (label || '词表导入') + '：新增 ' + res.added + '，更新 ' + res.updated + '，跳过 ' + res.skipped + '，错误 ' + errN + '；词典共 ' + res.total + ' 词';
      if (errN && res.errors && res.errors.length) msg += '；示例错误：第 ' + res.errors[0].row + ' 行 ' + res.errors[0].error;
      setStatus(msg);
      renderDictStats(); renderDictCategories(); renderDictResults(); renderTemplates();
    }
    wrap.querySelector('[data-act="dictImport"]').addEventListener('click', function () { try { elDictFile.value = ''; elDictFile.click(); } catch (e) {} });
    elDictFile.addEventListener('change', function () {
      var f = elDictFile.files && elDictFile.files[0];
      if (!f) return;
      var d = getDictSafe();
      if (!d) { setStatus('词典引擎未加载'); return; }
      var fr = new FileReader();
      fr.onload = function () {
        var text = String(fr.result || '');
        var fmt = 'auto';
        var nm = String(f.name || '').toLowerCase();
        if (/\.json$/.test(nm)) fmt = 'json';
        else if (/\.tsv$/.test(nm)) fmt = 'tsv';
        else if (/\.csv$/.test(nm)) fmt = 'csv';
        var res;
        try {
          res = d.importData(text, { format: fmt, source: '用户导入：' + f.name, license: '' });
        } catch (e) { setStatus('导入异常：' + errText(e)); return; }
        reportDictImport(res, '导入词表文件 ' + f.name);
      };
      fr.onerror = function () { setStatus('读取文件失败'); };
      fr.readAsText(f);
    });
    wrap.querySelector('[data-act="dictImportText"]').addEventListener('click', function () {
      var d = getDictSafe();
      if (!d) { setStatus('词典引擎未加载'); return; }
      var text = String(elDictText.value || '').trim();
      if (!text) { setStatus('请先粘贴词表文本（JSON 或 CSV/TSV）'); return; }
      var res = d.importData(text, { format: 'auto', source: '用户粘贴导入', license: '' });
      reportDictImport(res, '导入文本词表');
    });
    wrap.querySelector('[data-act="dictExportJson"]').addEventListener('click', function () {
      var d = getDictSafe();
      if (!d) { setStatus('词典引擎未加载'); return; }
      try { downloadText('xz_sign_dictionary.json', d.exportData('json'), 'application/json'); setStatus('已导出词典 JSON（' + d.count + ' 词）'); }
      catch (e) { setStatus('导出失败：' + errText(e)); }
    });
    wrap.querySelector('[data-act="dictExportCsv"]').addEventListener('click', function () {
      var d = getDictSafe();
      if (!d) { setStatus('词典引擎未加载'); return; }
      try { downloadText('xz_sign_dictionary.csv', d.exportData('csv'), 'text/csv'); setStatus('已导出词典 CSV（' + d.count + ' 词）'); }
      catch (e) { setStatus('导出失败：' + errText(e)); }
    });

    /* ---------- 3D 数字人 · 手语演示（示意动作 / 校准重定向） ---------- */
    function saApi() { return (typeof window !== 'undefined') ? window.XZSignAvatar : null; }
    function saRenderWord(info) {
      if (!elSaSub || !info) return;
      var who = (info.source === 'custom' || info.source === 'keypoints') ? ' · <span style="color:#ffd166">[自定义/校准]</span>' : '';
      elSaSub.innerHTML = '当前词：<b>' + esc(info.word) + '</b>（' + info.position + '/' + info.total + '）· ' + esc(info.desc || '') + who +
        (info.text ? '<div style="font-size:12px;color:#8fb3bf">整句：' + esc(info.text) + '</div>' : '');
    }
    function saShowSummary(sum) {
      if (!elSaSub || !sum) return;
      var html = sum.stopped ? ('已停止（已播放：' + esc((sum.played || []).join(' ') || '—') + '）') :
        (sum.ok ? ('演示完成：' + esc((sum.played || []).join(' ') || '—')) : ('未播放：' + esc(sum.error || '')));
      if (sum.text) html += '<div style="font-size:12px;color:#8fb3bf">整句：' + esc(sum.text) + '</div>';
      if (sum.missing && sum.skipped && sum.skipped.length) html += '<div style="color:#ffd166;font-size:12px">缺少 3D 动作模板、已跳过：' + esc(sum.skipped.join('、')) + '</div>';
      elSaSub.innerHTML = html;
    }
    var sa0 = saApi();
    if (sa0 && typeof sa0.on === 'function') {
      try { saUnbind.push(sa0.on('word', saRenderWord)); saUnbind.push(sa0.on('done', saShowSummary)); } catch (e) {}
    }
    function saDoPlay() {
      var api = saApi();
      if (!api) { if (elSaSub) elSaSub.textContent = '3D 手语模块未加载：请先加载 sign_avatar_data.js 与 sign_avatar.js'; return; }
      var txt = String((elSaText && elSaText.value) || '').trim();
      if (!txt) { if (elSaSub) elSaSub.textContent = '请输入要演示的中文，如：你好 谢谢 帮助'; return; }
      var av = (typeof window !== 'undefined') ? window.XZAvatar : null;
      if (!av || !av.isReady || !av.isReady() || !av.setSignPose) { if (elSaSub) elSaSub.textContent = '数字人尚未就绪，请稍候再试'; return; }
      api.playText(txt, {}).then(function (res) {
        if (!res || res.ok) return;
        if (res.error === 'avatar_not_ready') { if (elSaSub) elSaSub.textContent = res.message || '数字人尚未就绪'; return; }
        if (res.error === 'no_playable_word') {
          if (elSaSub) elSaSub.innerHTML = '未播放：没有可用的 3D 动作模板' + (res.skipped && res.skipped.length ? '<div style="color:#ffd166;font-size:12px">缺少动作模板的词：' + esc(res.skipped.join('、')) + '</div>' : '');
          return;
        }
        if (elSaSub) elSaSub.textContent = '未播放：' + (res.error || '未知错误');
      });
    }
    function saRecentTimeline() {
      if (lastTeach && lastTeach.frames && lastTeach.frames.length) return { timeline: lastTeach.frames, word: lastTeach.word, bound: true };
      var tl = (session && typeof session.getTimeline === 'function') ? session.getTimeline() : [];
      var withHands = [];
      for (var i = 0; i < tl.length; i++) if (tl[i] && tl[i].hands && tl[i].hands.length) withHands.push(tl[i]);
      if (withHands.length) return { timeline: withHands.slice(-60), word: '', bound: false };
      return null;
    }
    function saFromTeach() {
      var api = saApi();
      if (!api) { if (elSaSub) elSaSub.textContent = '3D 手语模块未加载：请先加载 sign_avatar_data.js 与 sign_avatar.js'; return; }
      var av = (typeof window !== 'undefined') ? window.XZAvatar : null;
      if (!av || !av.isReady || !av.isReady() || !av.setSignPose) { if (elSaSub) elSaSub.textContent = '数字人尚未就绪，请稍候再试'; return; }
      var rt = saRecentTimeline();
      if (!rt) { if (elSaSub) elSaSub.textContent = '暂无可用于 3D 演示的校准手势：请先点“手势模板校准 2 秒”（或启动摄像头采集手势）'; return; }
      if (rt.bound && rt.word) {
        /* 最新校准：绑定为该词的自定义 3D 动作（覆盖内置示意），再演示 */
        var bres = api.bindKeypointsToWord(rt.word, rt.timeline, {});
        if (bres && bres.ok) {
          if (elSaTeachInfo) elSaTeachInfo.textContent = '最近校准：' + rt.word + '（' + rt.timeline.length + ' 帧，已绑定 3D 重定向）';
          renderTemplates(); renderDictResults();
          api.playWord(rt.word, {}).then(function (res) {
            if (res && !res.ok && elSaSub) elSaSub.textContent = '演示失败：' + (res.message || res.error || '未知错误');
          });
        } else if (elSaSub) elSaSub.textContent = '校准重定向绑定失败：' + ((bres && bres.error) || '未知错误');
        return;
      }
      /* 摄像头实时轨迹：直接重定向播放 */
      api.playKeypointTimeline(rt.timeline, { word: '校准' }).then(function (res) {
        if (res && !res.ok && elSaSub) elSaSub.textContent = '演示失败：' + (res.message || res.error || '未知错误');
      });
    }
    (function () {
      var bPlay = wrap.querySelector('[data-act="saPlay"]');
      var bStop = wrap.querySelector('[data-act="saStop"]');
      var bTeach = wrap.querySelector('[data-act="saFromTeach"]');
      if (bPlay) bPlay.addEventListener('click', saDoPlay);
      if (bStop) bStop.addEventListener('click', function () { var api = saApi(); if (api) api.stop(); });
      if (bTeach) bTeach.addEventListener('click', saFromTeach);
      if (elSaText) elSaText.addEventListener('keydown', function (ev) { if (ev && ev.key === 'Enter') saDoPlay(); });
      if (typeof window !== 'undefined' && window.addEventListener) {
        window.addEventListener('beforeunload', function () { for (var i = 0; i < saUnbind.length; i++) { try { saUnbind[i](); } catch (e) {} } });
      }
    })();

    renderDictCategories();
    renderDictStats();
    renderDictResults();
    renderTemplates();
    return {
      wrap: wrap, session: session, refreshTemplates: renderTemplates,
      refreshDictionary: function () { renderDictCategories(); renderDictStats(); renderDictResults(); },
      isRecording: function () { return rec.active; }
    };
  }

  /* ================================================================== */
  /* 导出                                                                */
  /* ================================================================== */
  var XZMultimodalGesture = {
    version: '2.0',
    /* 纯逻辑 API */
    classifyStatic: classifyStatic,
    classifyTwoHands: classifyTwoHands,
    classifyMotion: classifyMotion,
    recognizeSign: recognizeSign,
    learnTemplate: learnTemplate,
    listTemplates: listTemplates,
    deleteTemplate: deleteTemplate,
    exportTemplates: exportTemplates,
    importTemplates: importTemplates,
    voteLabels: voteLabels,
    /* 词典驱动 / 语义层钩子 */
    getDictionary: getDict,
    getTemplateCount: function () { return listTemplates().length; },
    setSemanticRefiner: setSemanticRefiner,
    getSemanticRefiner: getSemanticRefiner,
    semanticRefine: semanticRefine,
    /* 浏览器侧 */
    createSession: createSession,
    attachPanel: attachPanel,
    /* 辅助/供集成与测试 */
    dtwDistance: dtwDistance,
    timelineToFeatures: timelineToFeatures,
    makeHandPose: makeHandPose,
    motionOffset: motionOffset,
    signTimelineFromSpec: signTimelineFromSpec,
    signTimelineFromAction: signTimelineFromAction,
    buildBuiltinSignTemplates: buildBuiltinSignTemplates,
    buildLetterTemplates: buildLetterTemplates,
    makeHandPoseCurls: makeHandPoseCurls,
    canonicalizeLetters: canonicalizeLetters,
    letterSig: letterSig,
    editDistLe1: editDistLe1,
    spellDecodeSegment: spellDecodeSegment,
    spellDecodeHolds: spellDecodeHolds,
    spellDecodeGrid: spellDecodeGrid,
    matchLetterTemplates: matchLetterTemplates,
    dictWordsByPinyin: dictWordsByPinyin,
    getAllTemplates: getAllTemplates,
    setStorageAdapter: setStorageAdapter,
    palmCenter: palmCenter,
    palmSize: palmSize,
    LABELS: LABELS,
    LABEL_ZH: LABEL_ZH,
    ACTION_ZH: ACTION_ZH,
    SHAPE_DEFS: SHAPE_DEFS,
    _const: { SIGN_K: SIGN_K, SIGN_DIM: SIGN_DIM, SIGN_KCONF: SIGN_KCONF, SIGN_ACCEPT: SIGN_ACCEPT, SIGN_MAX_DIST: SIGN_MAX_DIST, SIGN_BAND: SIGN_BAND, STORAGE_KEY: STORAGE_KEY }
  };

  if (typeof module !== 'undefined' && module.exports) {
    module.exports = XZMultimodalGesture;
  }
  if (IS_BROWSER) {
    try { window.XZMultimodalGesture = XZMultimodalGesture; } catch (e) {}
  }
})(typeof window !== 'undefined' ? window : (typeof globalThis !== 'undefined' ? globalThis : this));
