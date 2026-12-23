/* sign_avatar.js - 犀照「3D 数字人 · 手语演示引擎」（通用手语词典 + 3D 示意动作 + 21点关键点重定向）
 * 导出：浏览器 window.XZSignAvatar；Node module.exports（纯逻辑可 require 单测，播放器可注入 mock 数字人）
 *
 * 组成：
 *   1) 动作库：sign_avatar_data.js 的示意模板（window.XZ_SIGN_AVATAR_ACTIONS），
 *      每词 steps 为「相对肩关节的手腕目标位置 + 掌心朝向 + 手形」，本模块换算为完整姿态并做关键帧插值；
 *   2) 文本 → 手语演示：XZSignDictionary 词目 ∪ 已有动作模板 ∪ 自定义/已校准词 的最长匹配分词（不硬编码语言规则），
 *      逐词驱动 window.XZAvatar.setSignPose(pose)；无动作模板的词跳过并在 skipped/missing 中列出；
 *   3) 21 点关键点 → 3D 骨骼重定向：由校准 timeline 估算每指弯曲角 / 手形 / 手腕位置 / 掌心朝向，转成数字人姿态帧序列，
 *      可 playKeypointTimeline 直接播放，或 bindKeypointsToWord 存为自定义动作覆盖该词；
 *   4) 自定义动作：localStorage 'xz_sign_avatar_actions_v1' 保存校准覆盖，播放时优先自定义。
 *
 * 说明：内置模板为基于通用手语常见词形的 3D 示意动画（非官方标准动作库），仅供辅助沟通演示。
 */
(function (root, factory) {
  'use strict';
  var DATA = (root && root.XZ_SIGN_AVATAR_ACTIONS) || null;
  if (!DATA && typeof module !== 'undefined' && module.exports) {
    try { DATA = require('./sign_avatar_data.js'); } catch (e) { DATA = null; }
  }
  var api = factory(root, DATA);
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
  if (root) { try { root.XZSignAvatar = api; } catch (e) {} }
})(typeof window !== 'undefined' ? window : (typeof globalThis !== 'undefined' ? globalThis : this), function (root, DATA) {
  'use strict';

  var VERSION = '1.0';
  var STORAGE_KEY = 'xz_sign_avatar_actions_v1';
  var DISCLAIMER = (DATA && DATA.disclaimer) || '3D 示意动画（基于通用手语词形的艺术化示意），非官方标准动作库；可由校准重录/覆盖。';
  var RAD = Math.PI / 180;

  /* ================================================================== */
  /* 小工具                                                              */
  /* ================================================================== */
  function clamp(v, a, b) { return v < a ? a : (v > b ? b : v); }
  function isArr(a) { return Object.prototype.toString.call(a) === '[object Array]'; }
  function vlen(v) { return Math.sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }
  function vnorm(v) { var l = vlen(v) || 1; return [v[0] / l, v[1] / l, v[2] / l]; }
  function vsub(a, b) { return [a[0] - b[0], a[1] - b[1], a[2] - b[2]]; }
  function vlerp(a, b, t) { return [a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t, a[2] + (b[2] - a[2]) * t]; }
  function vdot(a, b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
  function vcross(a, b) { return [a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]]; }
  /* 单位向量球面插值（掌心朝向翻转时平滑过渡，避免反向向量线性插值为零） */
  function slerpVec(a, b, t) {
    a = vnorm(a); b = vnorm(b);
    var d = clamp(vdot(a, b), -1, 1);
    if (d > 0.9995) return vnorm(vlerp(a, b, t));
    var th = Math.acos(d), s = Math.sin(th);
    if (s < 1e-4) {
      var axis = vcross(a, [0, 0, 1]);
      if (vlen(axis) < 1e-4) axis = [1, 0, 0];
      axis = vnorm(axis);
      var ang = Math.PI * t, c = Math.cos(ang), sn = Math.sin(ang);
      return vnorm([a[0] * c + (axis[1] * a[2] - axis[2] * a[1]) * sn, a[1] * c + (axis[2] * a[0] - axis[0] * a[2]) * sn, a[2] * c + (axis[0] * a[1] - axis[1] * a[0]) * sn]);
    }
    var w1 = Math.sin((1 - t) * th) / s, w2 = Math.sin(t * th) / s;
    return vnorm([a[0] * w1 + b[0] * w2, a[1] * w1 + b[1] * w2, a[2] * w1 + b[2] * w2]);
  }
  function smooth(k) { k = clamp(k, 0, 1); return k * k * (3 - 2 * k); }
  function round4(v) { return Math.round(v * 1e4) / 1e4; }

  /* ================================================================== */
  /* 手形库（手指各关节弯曲弧度 [近节, 中节, 远节] + 张开度）              */
  /* 说明：由 avatar3d.js 归一化骨骼接口按实测手指静止方向换算为四元数。      */
  /* ================================================================== */
  var FKEYS = ['thumb', 'index', 'middle', 'ring', 'little'];
  function mkFingers(t, i, m, r, l, spread) {
    return { thumb: t.slice(), index: i.slice(), middle: m.slice(), ring: r.slice(), little: l.slice(), spread: spread || 0 };
  }
  var SHAPES = {
    relax: mkFingers([0.20, 0.25, 0.20], [0.28, 0.32, 0.22], [0.28, 0.32, 0.22], [0.30, 0.34, 0.24], [0.32, 0.36, 0.26], 0.15),
    flat: mkFingers([0.05, 0.05, 0.02], [0.04, 0.04, 0.02], [0.04, 0.04, 0.02], [0.04, 0.04, 0.02], [0.04, 0.04, 0.02], 0.05),
    open: mkFingers([0.04, 0.04, 0.02], [0.03, 0.03, 0.01], [0.03, 0.03, 0.01], [0.03, 0.03, 0.01], [0.03, 0.03, 0.01], 0.9),
    five: mkFingers([0.02, 0.02, 0.01], [0.02, 0.02, 0.01], [0.02, 0.02, 0.01], [0.02, 0.02, 0.01], [0.02, 0.02, 0.01], 1.6),
    bend: mkFingers([0.20, 0.24, 0.16], [0.24, 0.30, 0.20], [0.24, 0.30, 0.20], [0.26, 0.32, 0.22], [0.28, 0.34, 0.24], 0.55),
    fist: mkFingers([0.60, 0.65, 0.50], [1.15, 1.35, 1.05], [1.15, 1.35, 1.05], [1.18, 1.36, 1.08], [1.20, 1.38, 1.10], 0.0),
    point: mkFingers([0.55, 0.60, 0.45], [0.02, 0.02, 0.01], [1.15, 1.35, 1.05], [1.18, 1.36, 1.08], [1.20, 1.38, 1.10], 0.0),
    peace: mkFingers([0.55, 0.60, 0.45], [0.02, 0.02, 0.01], [0.02, 0.02, 0.01], [1.18, 1.36, 1.08], [1.20, 1.38, 1.10], 0.4),
    three: mkFingers([0.05, 0.05, 0.02], [0.03, 0.03, 0.01], [0.03, 0.03, 0.01], [0.03, 0.03, 0.01], [1.20, 1.38, 1.10], 0.3),
    six: mkFingers([0.05, 0.05, 0.02], [1.15, 1.35, 1.05], [1.15, 1.35, 1.05], [1.18, 1.36, 1.08], [0.03, 0.03, 0.01], 0.2),
    thumbUp: mkFingers([0.02, 0.02, 0.01], [1.15, 1.35, 1.05], [1.15, 1.35, 1.05], [1.18, 1.36, 1.08], [1.20, 1.38, 1.10], 0.0),
    pinch: mkFingers([0.40, 0.52, 0.42], [0.85, 0.95, 0.60], [0.35, 0.40, 0.28], [0.38, 0.44, 0.30], [0.42, 0.46, 0.32], 0.1),
    ok: mkFingers([0.40, 0.52, 0.42], [0.85, 0.95, 0.60], [0.06, 0.06, 0.03], [0.06, 0.06, 0.03], [0.06, 0.06, 0.03], 0.5),
    cup: mkFingers([0.28, 0.42, 0.32], [0.36, 0.55, 0.46], [0.36, 0.55, 0.46], [0.38, 0.57, 0.48], [0.40, 0.58, 0.48], 0.25),
    hold: mkFingers([0.48, 0.56, 0.42], [0.66, 0.76, 0.56], [0.66, 0.76, 0.56], [0.68, 0.78, 0.58], [0.70, 0.80, 0.58], 0.1),
    claw: mkFingers([0.42, 0.52, 0.40], [0.58, 0.64, 0.44], [0.58, 0.64, 0.44], [0.60, 0.66, 0.46], [0.62, 0.68, 0.46], 0.3)
  };
  function cloneFingers(f) {
    return { thumb: f.thumb.slice(), index: f.index.slice(), middle: f.middle.slice(), ring: f.ring.slice(), little: f.little.slice(), spread: f.spread || 0 };
  }
  function shapeToFingers(name) {
    var s = SHAPES[name] || SHAPES.relax;
    return cloneFingers(s);
  }
  function normalizeFingers(o) {
    var base = cloneFingers(SHAPES.relax);
    if (!o) return base;
    for (var i = 0; i < FKEYS.length; i++) {
      var k = FKEYS[i];
      if (isArr(o[k])) base[k] = [clamp(+o[k][0] || 0, 0, 1.75), clamp(+o[k][1] || 0, 0, 1.75), clamp(+o[k][2] || 0, 0, 1.75)];
    }
    if (typeof o.spread === 'number') base.spread = clamp(o.spread, 0, 2);
    return base;
  }

  /* 掌心朝向（角色空间：+X=角色左 +Y=上 +Z=前/镜头） */
  var PALM_DIRS = {
    up: [0, 1, 0], down: [0, -1, 0], fwd: [0, 0, 1], back: [0, 0, -1],
    left: [1, 0, 0], right: [-1, 0, 0]
  };
  function palmVec(side, p) {
    if (isArr(p) && p.length >= 3) return vnorm([+p[0] || 0, +p[1] || 0, +p[2] || 0]);
    if (p === 'in') return side === 'left' ? [-1, 0, 0] : [1, 0, 0];
    if (p === 'out') return side === 'left' ? [1, 0, 0] : [-1, 0, 0];
    if (p && PALM_DIRS[p]) return PALM_DIRS[p].slice();
    return side === 'left' ? [-1, 0, 0] : [1, 0, 0];
  }

  /* 自然垂手站姿（相对该侧肩关节的手腕目标，米） */
  var REST_HAND = {
    left: { pos: [0.075, -0.38, 0.03], palm: 'in', shape: 'relax' },
    right: { pos: [-0.075, -0.38, 0.03], palm: 'in', shape: 'relax' }
  };

  /* 手部描述 → 完整手姿态 {pos:[3], palm:[3], fingers:{...}} */
  function resolveHand(side, h) {
    h = h || {};
    var rest = REST_HAND[side === 'left' ? 'left' : 'right'];
    var pos = (isArr(h.pos) && h.pos.length >= 3) ? [clamp(+h.pos[0] || 0, -0.4, 0.4), clamp(+h.pos[1] || 0, -0.42, 0.3), clamp(+h.pos[2] || 0, -0.2, 0.42)] : rest.pos.slice();
    var palm = palmVec(side, h.palm != null ? h.palm : rest.palm);
    var fingers;
    if (h.fingers) {
      fingers = normalizeFingers(h.fingers);
      if (h.spread != null) fingers.spread = clamp(+h.spread || 0, 0, 2);
    } else {
      fingers = shapeToFingers(h.shape || rest.shape);
      if (h.spread != null) fingers.spread = clamp(+h.spread || 0, 0, 2);
    }
    return { pos: pos, palm: palm, fingers: fingers };
  }
  function restPoseFull() {
    return {
      left: resolveHand('left', REST_HAND.left),
      right: resolveHand('right', REST_HAND.right),
      head: [0, 0, 0]
    };
  }
  function cloneHandPose(h) {
    return { pos: h.pos.slice(), palm: h.palm.slice(), fingers: cloneFingers(h.fingers) };
  }
  function clonePose(p) {
    var o = { left: cloneHandPose(p.left), right: cloneHandPose(p.right), head: (p.head || [0, 0, 0]).slice() };
    if (p.spine) o.spine = p.spine.slice();
    return o;
  }
  function interpFingers(a, b, k) {
    var o = { spread: (a.spread || 0) + ((b.spread || 0) - (a.spread || 0)) * k };
    for (var i = 0; i < FKEYS.length; i++) {
      var f = FKEYS[i], A = a[f] || [0, 0, 0], B = b[f] || [0, 0, 0];
      o[f] = [A[0] + (B[0] - A[0]) * k, A[1] + (B[1] - A[1]) * k, A[2] + (B[2] - A[2]) * k];
    }
    return o;
  }
  function interpHand(a, b, k) {
    return { pos: vlerp(a.pos, b.pos, k), palm: slerpVec(a.palm, b.palm, k), fingers: interpFingers(a.fingers, b.fingers, k) };
  }
  function interpPose(a, b, k) {
    var o = {
      left: interpHand(a.left, b.left, k),
      right: interpHand(a.right, b.right, k),
      head: vlerp(a.head || [0, 0, 0], b.head || [0, 0, 0], k)
    };
    if (a.spine || b.spine) o.spine = vlerp(a.spine || [0, 0, 0], b.spine || [0, 0, 0], k);
    return o;
  }
  /* steps 中的一步 → 完整显式姿态（未指定的手回到自然垂手站姿） */
  function resolveStepPose(step) {
    step = step || {};
    var pose = {
      left: resolveHand('left', step.l),
      right: resolveHand('right', step.r),
      head: isArr(step.head) ? [clamp(+step.head[0] || 0, -0.6, 0.6), clamp(+step.head[1] || 0, -0.6, 0.6), clamp(+step.head[2] || 0, -0.6, 0.6)] : [0, 0, 0]
    };
    if (isArr(step.spine)) pose.spine = [+step.spine[0] || 0, +step.spine[1] || 0, +step.spine[2] || 0];
    return pose;
  }

  /* ================================================================== */
  /* 动作库与自定义动作                                                   */
  /* ================================================================== */
  var BUILTIN = (DATA && DATA.actions) || {};
  var ALIASES = (DATA && DATA.aliases) || {};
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
  function loadCustomMap() {
    try {
      var raw = getStorage().getItem(STORAGE_KEY);
      if (!raw) return {};
      var d = JSON.parse(raw);
      var m = (d && d.actions && typeof d.actions === 'object') ? d.actions : {};
      var out = {};
      for (var k in m) if (Object.prototype.hasOwnProperty.call(m, k) && m[k]) out[k] = m[k];
      return out;
    } catch (e) { return {}; }
  }
  function saveCustomMap(map) {
    try {
      getStorage().setItem(STORAGE_KEY, JSON.stringify({ version: 1, updatedAt: Date.now(), actions: map }));
      return true;
    } catch (e) { return false; }
  }
  function validateAction(action) {
    if (!action || typeof action !== 'object') return '动作数据为空';
    if (action.kind === 'keypoints') {
      if (!isArr(action.frames) || !action.frames.length) return '关键点动作缺少 frames';
      for (var i = 0; i < action.frames.length; i++) {
        var f = action.frames[i];
        if (!f || typeof f.t !== 'number' || !f.pose || !f.pose.left || !f.pose.right) return '第 ' + (i + 1) + ' 帧姿态不完整';
      }
      if (!(action.durationMs > 0)) return 'durationMs 必须大于 0';
      return '';
    }
    if (!isArr(action.steps) || !action.steps.length) return '动作模板缺少 steps';
    var last = 0;
    for (var j = 0; j < action.steps.length; j++) {
      var s = action.steps[j];
      if (!s || typeof s.t0 !== 'number' || typeof s.t1 !== 'number' || !(s.t1 > s.t0) || s.t0 < last - 1e-6) return '第 ' + (j + 1) + ' 步时间不合法';
      last = s.t1;
    }
    if ((action.durationMs || last) < last) return 'durationMs 小于最后一步 t1';
    return '';
  }
  function saveCustomAction(word, action, opts) {
    word = String(word == null ? '' : word).trim();
    if (!word) return { ok: false, error: '词目为空' };
    var err = validateAction(action);
    if (err) return { ok: false, error: err };
    var map = loadCustomMap();
    var stored = JSON.parse(JSON.stringify(action));
    stored.word = word;
    stored.custom = true;
    stored.updatedAt = Date.now();
    if (opts && opts.source) stored.source = opts.source;
    map[word] = stored;
    if (!saveCustomMap(map)) return { ok: false, error: '本地存储写入失败' };
    return { ok: true, word: word, source: stored.source || 'custom', durationMs: stored.durationMs, frames: stored.frames ? stored.frames.length : undefined, steps: stored.steps ? stored.steps.length : undefined };
  }
  function getCustomAction(word) {
    var map = loadCustomMap();
    return Object.prototype.hasOwnProperty.call(map, word) ? map[word] : null;
  }
  function removeCustomAction(word) {
    var map = loadCustomMap();
    if (!Object.prototype.hasOwnProperty.call(map, word)) return { ok: false, error: '不存在自定义动作：' + word };
    delete map[word];
    saveCustomMap(map);
    return { ok: true, word: word };
  }
  function listCustomActions() {
    var map = loadCustomMap(), out = [];
    for (var k in map) if (Object.prototype.hasOwnProperty.call(map, k)) out.push({ word: k, source: map[k].source || 'custom', kind: map[k].kind || 'template', durationMs: map[k].durationMs || 0, frames: map[k].frames ? map[k].frames.length : 0, steps: map[k].steps ? map[k].steps.length : 0 });
    return out;
  }
  function resolveWord(word) {
    var w = String(word == null ? '' : word).trim();
    if (!w) return '';
    if (Object.prototype.hasOwnProperty.call(ALIASES, w)) return ALIASES[w];
    return w;
  }
  /* ================================================================== */
  /* 闻简移植扩展：词典词无内置动作模板时 → 拼音字母指语（示意手型）         */
  /* 数据来自 sign_fingerspell_data.js（window.XZ_SIGN_FINGERSPELL），      */
  /* 字母动作按词典词拼音（去空格/声调）拼成一条 steps 时间线。            */
  /* 说明：字母指语为示意手型、可替换扩充，不宣称官方法定手语标准动作。       */
  /* ================================================================== */
  var _fsActionCache = {};
  var _dictWordMap = null, _dictWordRef = null;
  function getDictWordMap() {
    var dict = getDict();
    if (!dict || typeof dict.get !== 'function') return null;
    if (_dictWordMap && _dictWordRef === dict) return _dictWordMap;
    var m = {};
    try {
      var arr = (typeof dict.list === 'function') ? dict.list({ all: true }) : [];
      if (isArr(arr)) for (var i = 0; i < arr.length; i++) { var ww = arr[i] && arr[i].word; if (ww) m[ww] = 1; }
    } catch (e) {}
    _dictWordRef = dict; _dictWordMap = m;
    return m;
  }
  function fingerspellForWord(word) {
    var w = String(word == null ? '' : word).trim();
    if (!w) return null;
    if (Object.prototype.hasOwnProperty.call(_fsActionCache, w)) return _fsActionCache[w] || null;
    var res = null;
    try {
      var FS = (root && root.XZ_SIGN_FINGERSPELL) || null;
      var dict = getDict();
      if (FS && dict && typeof dict.get === 'function') {
        var e = dict.get(w);
        var py = e && e.pinyin ? String(e.pinyin) : '';
        var latin = py.toLowerCase().replace(/[^a-z]/g, '');
        if (latin.length > 0) {
          var letters = FS.letters || {};
          var steps = [], t = 0, used = [];
          for (var i = 0; i < latin.length; i++) {
            var ch = latin.charAt(i).toUpperCase();
            var la = letters[ch];
            if (!la || !isArr(la.steps) || !la.steps.length) continue;
            var ldur = la.durationMs > 0 ? la.durationMs : 700;
            for (var k = 0; k < la.steps.length; k++) {
              var st = la.steps[k];
              var cp = { t0: st.t0 + t, t1: st.t1 + t };
              if (st.r != null) cp.r = st.r;
              if (st.l != null) cp.l = st.l;
              if (st.head != null) cp.head = st.head;
              if (st.spine != null) cp.spine = st.spine;
              steps.push(cp);
            }
            t += ldur;
            used.push(ch);
          }
          if (steps.length > 0) {
            steps.push({ t0: t, t1: t + 200 });
            t += 200;
            res = {
              word: w,
              desc: '拼音字母指语（示意手型）：' + used.join('·') + '（' + py + '）',
              durationMs: t, expression: 'neutral', steps: steps, _fingerspell: used.join('')
            };
          }
        }
      }
    } catch (e2) { res = null; }
    _fsActionCache[w] = res || false;
    return res;
  }
  /* 查询某词的可用动作：自定义优先，其次内置模板（支持别名），再次词典拼音字母指语 */
  function actionForWord(word) {
    var w = resolveWord(word);
    if (!w) return null;
    var cus = getCustomAction(w);
    if (cus) return { word: w, action: cus, source: 'custom', requested: String(word || '').trim() };
    var cusRaw = getCustomAction(String(word || '').trim());
    if (cusRaw) return { word: String(word).trim(), action: cusRaw, source: 'custom', requested: String(word || '').trim() };
    if (Object.prototype.hasOwnProperty.call(BUILTIN, w)) return { word: w, action: BUILTIN[w], source: (String(word || '').trim() !== w ? 'alias' : 'builtin'), requested: String(word || '').trim() };
    var fsHit = fingerspellForWord(w);
    if (fsHit) return { word: w, action: fsHit, source: 'fingerspell', requested: String(word || '').trim() };
    var rawWord = String(word || '').trim();
    if (rawWord !== w) {
      var fsRaw = fingerspellForWord(rawWord);
      if (fsRaw) return { word: rawWord, action: fsRaw, source: 'fingerspell', requested: rawWord };
    }
    return null;
  }
  function availableWords() {
    var set = {}, out = [];
    function add(w) { if (w && !Object.prototype.hasOwnProperty.call(set, w)) { set[w] = 1; out.push(w); } }
    var k;
    for (k in BUILTIN) if (Object.prototype.hasOwnProperty.call(BUILTIN, k)) add(k);
    for (k in ALIASES) if (Object.prototype.hasOwnProperty.call(ALIASES, k)) add(k);
    var cm = loadCustomMap();
    for (k in cm) if (Object.prototype.hasOwnProperty.call(cm, k)) add(k);
    return out;
  }
  function hasAction(word) { return !!actionForWord(word); }

  /* ================================================================== */
  /* 动作采样：任意时刻 t(ms) → 完整姿态 pose                             */
  /* ================================================================== */
  function sampleTemplateAt(action, t) {
    var steps = action.steps || [];
    if (!steps.length) return restPoseFull();
    var prev = restPoseFull();
    var poseCache = action._poseCache;
    if (!poseCache || poseCache.length !== steps.length) {
      poseCache = [];
      for (var c = 0; c < steps.length; c++) poseCache.push(resolveStepPose(steps[c]));
      action._poseCache = poseCache;
    }
    var tm = Math.max(0, t);
    for (var i = 0; i < steps.length; i++) {
      var s = steps[i];
      if (tm < s.t0) return clonePose(prev);
      if (tm <= s.t1) {
        var k = s.t1 > s.t0 ? (tm - s.t0) / (s.t1 - s.t0) : 1;
        return interpPose(prev, poseCache[i], smooth(k));
      }
      prev = poseCache[i];
    }
    return clonePose(prev);
  }
  function sampleRigAt(action, t) {
    var frames = action.frames || [];
    if (!frames.length) return restPoseFull();
    var tm = Math.max(0, t);
    if (tm <= frames[0].t) return clonePose(frames[0].pose);
    var last = frames.length - 1;
    if (tm >= frames[last].t) return clonePose(frames[last].pose);
    var lo = 0, hi = last;
    while (hi - lo > 1) { var mid = (lo + hi) >> 1; if (frames[mid].t <= tm) lo = mid; else hi = mid; }
    var a = frames[lo], b = frames[hi];
    var k = b.t > a.t ? (tm - a.t) / (b.t - a.t) : 1;
    return interpPose(a.pose, b.pose, k);
  }
  function sampleActionAt(action, t) {
    if (!action) return restPoseFull();
    if (action.kind === 'keypoints') return sampleRigAt(action, t);
    return sampleTemplateAt(action, t);
  }
  function actionDuration(action) {
    if (!action) return 0;
    if (action.durationMs > 0) return action.durationMs;
    if (action.kind === 'keypoints' && action.frames && action.frames.length) return action.frames[action.frames.length - 1].t;
    var steps = action.steps || [];
    return steps.length ? steps[steps.length - 1].t1 : 0;
  }

  /* ================================================================== */
  /* 文本分词：词典 ∪ 动作模板 ∪ 别名 ∪ 自定义 的最长匹配（无语言规则硬编码） */
  /* ================================================================== */
  function getDict() {
    if (root && root.XZSignDictionary) return root.XZSignDictionary;
    try { if (typeof require === 'function') return require('./sign_dictionary.js'); } catch (e) {}
    return null;
  }
  var SEP_RE = /[\s,，。．\.、；;：:！!？?\?\-—~·"'“”‘’（）()\[\]【】]/;
  function segmentText(text, opts) {
    opts = opts || {};
    text = String(text == null ? '' : text);
    var dict = getDict();
    var extra = {};
    var i, k;
    if (opts.words && isArr(opts.words)) for (i = 0; i < opts.words.length; i++) extra[String(opts.words[i])] = 1;
    var actionSet = {};
    var aw = availableWords();
    for (i = 0; i < aw.length; i++) actionSet[aw[i]] = 1;
    /* 候选最大长度：动态按已知词最长长度（最多 10）；词典最长词 10 字，有词典时直接取 10 */
    var dictMap = getDictWordMap();
    var maxLen = dictMap ? 10 : 4;
    for (k in actionSet) if (k.length > maxLen) maxLen = Math.min(10, k.length);
    for (k in extra) if (k.length > maxLen) maxLen = Math.min(10, k.length);
    function known(w) {
      if (Object.prototype.hasOwnProperty.call(actionSet, w)) return 'action';
      if (Object.prototype.hasOwnProperty.call(extra, w)) return 'extra';
      if (ALIASES && Object.prototype.hasOwnProperty.call(ALIASES, w)) return 'alias';
      if (dictMap && Object.prototype.hasOwnProperty.call(dictMap, w)) return 'dict';
      return '';
    }
    var tokens = [], pos = 0, n = text.length;
    while (pos < n) {
      var ch = text.charAt(pos);
      if (SEP_RE.test(ch)) { tokens.push({ word: ch, start: pos, end: pos + 1, kind: 'sep', separator: true, hasAction: false, inDict: false }); pos++; continue; }
      var matched = '', matchedKind = '';
      var lim = Math.min(maxLen, n - pos);
      for (var len = lim; len >= 1; len--) {
        var cand = text.substr(pos, len);
        if (SEP_RE.test(cand)) continue;
        var kd = known(cand);
        if (kd) { matched = cand; matchedKind = kd; break; }
      }
      if (!matched) {
        tokens.push({ word: ch, start: pos, end: pos + 1, kind: 'unknown', hasAction: false, inDict: false });
        pos++;
        continue;
      }
      var found = actionForWord(matched);
      tokens.push({
        word: matched, start: pos, end: pos + matched.length,
        kind: found ? 'action' : (matchedKind === 'dict' ? 'dict' : matchedKind),
        hasAction: !!found,
        source: found ? found.source : '',
        canonical: found ? found.word : matched,
        inDict: !!(dictMap && Object.prototype.hasOwnProperty.call(dictMap, matched))
      });
      pos += matched.length;
    }
    return tokens;
  }

  /* ================================================================== */
  /* 21 点关键点 → 手指弯曲角 / 手姿态 / 时间线动作（重定向纯逻辑）          */
  /* 关键点编号同 MediaPipe Hands：0 腕, 1-4 拇指, 5-8 食指, 9-12 中指,     */
  /* 13-16 无名指, 17-20 小指；坐标为图像归一化 (x 右, y 下, z 可选)          */
  /* ================================================================== */
  var FINGER_IDS = { thumb: [1, 2, 3, 4], index: [5, 6, 7, 8], middle: [9, 10, 11, 12], ring: [13, 14, 15, 16], little: [17, 18, 19, 20] };
  function p3(p) { return [p && +p.x || 0, p && +p.y || 0, p && +p.z || 0]; }
  function dist2d(a, b) { return Math.sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y)); }
  function angleBetween(a, b) {
    var la = vlen(a), lb = vlen(b);
    if (la < 1e-6 || lb < 1e-6) return 0;
    return Math.acos(clamp(vdot(a, b) / (la * lb), -1, 1));
  }
  function isValidLandmarks(lm) {
    if (!lm || lm.length < 21) return false;
    var ok = 0;
    for (var i = 0; i < 21; i++) if (lm[i] && isFinite(+lm[i].x) && isFinite(+lm[i].y)) ok++;
    return ok >= 18;
  }
  function keypointsToFingers(lm) {
    var palm = dist2d(lm[0], lm[9]) || dist2d(lm[0], lm[5]) || 0.1;
    var out = { palmSize: round4(palm) };
    for (var fi = 0; fi < FKEYS.length; fi++) {
      var key = FKEYS[fi], ids = FINGER_IDS[key];
      var a = p3(lm[ids[0]]), b = p3(lm[ids[1]]), c = p3(lm[ids[2]]), d = p3(lm[ids[3]]);
      var v1 = vsub(b, a), v2 = vsub(c, b), v3 = vsub(d, c);
      var b1 = angleBetween(v1, v2); /* 近节相对掌骨/近节的弯曲 */
      var b2 = angleBetween(v2, v3); /* 中节/远节弯曲 */
      var prox, inter, dist;
      /* 21 点短链中弯曲常集中在远节（PIP 接近伸直、DIP 回折 180°），把总弯曲量按比例分配到近节，
       * 使 VRM 三个指关节都获得合理弯曲（握拳→近节 1.2 / 中节 1.55 / 远节 0.98 rad）。 */
      var bendSum = b1 + b2;
      if (key === 'thumb') {
        prox = clamp(b1 + b2 * 0.25, 0, 1.5);
        inter = clamp(b2 * 0.8, 0, 1.5);
        dist = clamp(bendSum * 0.26, 0, 1.1);
      } else {
        prox = clamp(b1 + b2 * 0.35, 0, 1.55);
        inter = clamp(b2 * 0.9, 0, 1.55);
        dist = clamp(bendSum * 0.3, 0, 1.2);
      }
      out[key] = [round4(prox), round4(inter), round4(dist)];
      out[key + '_raw'] = [round4(b1), round4(b2)];
      out[key + '_bend'] = round4(b1 + b2); /* 总弯曲角（弧度，0=伸直） */
    }
    var tipSpan = dist2d(lm[8], lm[20]) / palm;
    out.spread = round4(clamp((tipSpan - 0.85) / 0.4, 0, 1.8));
    /* 拇指尖到食指尖距离（捏合检测辅助） */
    out.pinch = round4(dist2d(lm[4], lm[8]) / palm);
    return out;
  }
  function keypointsToHandPose(lm, side, opts) {
    opts = opts || {};
    side = side === 'left' ? 'left' : 'right';
    var f = keypointsToFingers(lm);
    var palm = f.palmSize || 0.1;
    var cx = ((+lm[0].x || 0) + (+lm[9].x || 0)) / 2;
    var cy = ((+lm[0].y || 0) + (+lm[9].y || 0)) / 2;
    /* 摄像头未镜像：图像 x 向右 ≈ 角色 +X（角色左 / 观众右） */
    var span = opts.span != null ? +opts.span : 0.7;
    var charX = (cx - 0.5) * span;
    var shoulderX = side === 'left' ? 0.106 : -0.094; /* 与 avatar3d.js 实测静止肩位置一致 */
    var relX = charX - shoulderX;
    var relY = (0.5 - cy) * 0.55;
    var relZ = clamp(0.18 + (palm - 0.10) * 1.8, 0.10, 0.36);
    var fingers = { thumb: f.thumb, index: f.index, middle: f.middle, ring: f.ring, little: f.little, spread: f.spread };
    return {
      side: side,
      pos: [round4(clamp(relX, -0.35, 0.4)), round4(clamp(relY, -0.36, 0.26)), round4(relZ)],
      palm: isArr(opts.palm) ? vnorm(opts.palm) : [0, 0, 1],
      fingers: fingers,
      center: [round4(cx), round4(cy)],
      palmSize: f.palmSize
    };
  }
  /* 从校准 timeline（[{t, hands:[21点 | {landmarks, handedness}]}]）生成重定向动作 */
  function timelineToRigAction(timeline, opts) {
    opts = opts || {};
    if (!isArr(timeline) || !timeline.length) return null;
    /* 过滤并解析带有效手的帧 */
    var parsed = [];
    for (var i = 0; i < timeline.length; i++) {
      var fr = timeline[i];
      if (!fr) continue;
      var hands = fr.hands;
      if (!hands && fr.landmarks) hands = [fr.landmarks];
      if (!isArr(hands) || !hands.length) continue;
      var t = +fr.t;
      if (!isFinite(t)) t = i * 33;
      var list = [];
      for (var h = 0; h < hands.length; h++) {
        var hh = hands[h];
        var lm = (hh && hh.landmarks) ? hh.landmarks : hh;
        if (!isValidLandmarks(lm)) continue;
        var handed = hh && hh.handedness ? String(hh.handedness).toLowerCase() : '';
        var side = '';
        if (handed.indexOf('left') === 0) side = 'left';
        else if (handed.indexOf('right') === 0) side = 'right';
        var c = keypointsToHandPose(lm, side || 'right', opts);
        list.push({ lm: lm, side: side, pose: c, cx: c.center[0] });
      }
      if (!list.length) continue;
      /* 无 handedness：双手按图像 x 分配（图像左 = 用户右手 = 角色右侧）；单手默认右侧 */
      if (list.length >= 2) {
        list.sort(function (a, b) { return a.cx - b.cx; });
        var used = {};
        for (var j = 0; j < list.length && j < 2; j++) {
          var want = list[j].side || (j === 0 ? 'right' : 'left');
          if (used[want]) want = want === 'right' ? 'left' : 'right';
          used[want] = 1;
          list[j].finalSide = want;
        }
      } else {
        list[0].finalSide = list[0].side || (opts.side === 'left' ? 'left' : 'right');
      }
      /* 按最终左右侧重算手腕目标（左右肩位置不同） */
      for (var r = 0; r < list.length; r++) list[r].pose = keypointsToHandPose(list[r].lm, list[r].finalSide, opts);
      parsed.push({ t: t, list: list });
    }
    if (!parsed.length) return null;
    var t0 = parsed[0].t;
    /* 时间压缩：校准帧时间戳归一化到 0 起，过短则保底 */
    var frames = [];
    for (var p = 0; p < parsed.length; p++) {
      var rel = Math.max(0, parsed[p].t - t0);
      var pose = restPoseFull();
      for (var q = 0; q < parsed[p].list.length; q++) {
        var it = parsed[p].list[q];
        pose[it.finalSide] = { pos: it.pose.pos.slice(), palm: it.pose.palm.slice(), fingers: normalizeFingers(it.pose.fingers) };
      }
      if (isArr(opts.head)) pose.head = opts.head.slice();
      frames.push({ t: round4(rel), pose: pose });
    }
    /* 去重同一时间戳（保留最后一个） */
    var dedup = [];
    for (var d = 0; d < frames.length; d++) {
      if (dedup.length && Math.abs(dedup[dedup.length - 1].t - frames[d].t) < 1) dedup[dedup.length - 1] = frames[d];
      else dedup.push(frames[d]);
    }
    var dur = dedup[dedup.length - 1].t;
    if (dedup.length === 1) { dedup.push({ t: dedup[0].t + 400, pose: clonePose(dedup[0].pose) }); dur = dedup[1].t; }
    if (dur < 300) { /* 过短：按比例拉伸到至少 900ms 便于观看 */
      var scale = 900 / Math.max(1, dur);
      for (var s = 0; s < dedup.length; s++) dedup[s].t = round4(dedup[s].t * scale);
      dur = dedup[dedup.length - 1].t;
    }
    return {
      word: opts.word || '校准', desc: '21 点关键点校准重定向动作', kind: 'keypoints', source: 'keypoints',
      durationMs: dur, expression: opts.expression || 'relaxed', frames: dedup
    };
  }
  function bindKeypointsToWord(word, timeline, opts) {
    word = String(word == null ? '' : word).trim();
    if (!word) return { ok: false, error: '词目为空' };
    var action = timelineToRigAction(timeline, Object.assign({}, opts || {}, { word: word }));
    if (!action) return { ok: false, error: '校准时间线中没有有效手部关键点' };
    /* 优先联动词典：词不在词典也允许（自定义词），但标注 */
    var dict = getDict();
    var inDict = false;
    try { inDict = !!(dict && dict.get && dict.get(word)); } catch (e) {}
    var res = saveCustomAction(word, action, { source: 'keypoints' });
    if (!res.ok) return res;
    res.inDictionary = inDict;
    res.durationMs = action.durationMs;
    res.frames = action.frames.length;
    res.desc = action.desc;
    return res;
  }

  /* ================================================================== */
  /* 播放引擎（可注入 mock 数字人与定时器，Node 可测状态机）                 */
  /* ================================================================== */
  function clampSpeed(s) { s = +s; if (!isFinite(s) || s <= 0) return 1; return clamp(s, 0.25, 3); }
  function createEngine(opts) {
    opts = opts || {};
    var avatarOverride = opts.avatar || null;
    var now = opts.now || function () { return Date.now(); };
    var schedule = opts.schedule || function (fn, ms) { return setTimeout(fn, ms); };
    var cancel = opts.cancel || function (id) { clearTimeout(id); };
    var listeners = {};
    var state = {
      playing: false, queue: [], idx: -1, word: '', text: '', speed: 1,
      action: null, actionStart: 0, actionDur: 0, loop: false, timer: null,
      onWord: null, onDone: null, played: [], skipped: [], missing: false,
      unknown: [], total: 0, _resolve: null, lastT: 0, lastWord: ''
    };
    function getAvatar() { return avatarOverride || (root && root.XZAvatar) || null; }
    function avatarReady(av) { return !!(av && typeof av.isReady === 'function' && av.isReady() && typeof av.setSignPose === 'function'); }
    function emit(evt, payload) {
      var ls = listeners[evt];
      if (!ls) return;
      for (var i = 0; i < ls.length; i++) { try { ls[i](payload); } catch (e) {} }
    }
    function applyPose(pose) {
      var av = getAvatar();
      if (av && typeof av.setSignPose === 'function') { try { return av.setSignPose(pose); } catch (e) {} }
      return false;
    }
    function finish(stopped, error) {
      if (state.timer != null) { try { cancel(state.timer); } catch (e) {} state.timer = null; }
      var was = state.playing;
      state.playing = false;
      var av = getAvatar();
      if (av) {
        try { if (typeof av.clearSign === 'function') av.clearSign(); } catch (e) {}
        try { if (typeof av.setEmotion === 'function') av.setEmotion('neutral'); } catch (e2) {}
      }
      var summary = {
        ok: !error, stopped: !!stopped, error: error || undefined,
        played: state.played.slice(), skipped: state.skipped.slice(),
        unknown: state.unknown.slice(), missing: state.missing, text: state.text,
        word: state.lastWord, total: state.total
      };
      if (state.onDone) { try { state.onDone(summary); } catch (e) {} }
      if (was) emit('done', summary);
      var res = state._resolve; state._resolve = null;
      if (res) res(summary);
      return summary;
    }
    function nextTask() {
      state.idx++;
      var task = state.queue[state.idx];
      state.word = task.word; state.lastWord = task.word;
      state.action = task.action;
      state.actionDur = Math.max(1, actionDuration(task.action));
      state.actionStart = now();
      state.lastT = 0;
      state.played.push(task.word);
      var av = getAvatar();
      if (av && typeof av.setEmotion === 'function') { try { av.setEmotion(task.action.expression || 'relaxed'); } catch (e) {} }
      var info = {
        index: state.idx + 1, position: state.idx + 1, total: state.queue.length,
        word: task.word, requested: task.requested || task.word, desc: task.action.desc || '',
        source: task.source || '', text: state.text, durationMs: state.actionDur, t: 0
      };
      if (state.onWord) { try { state.onWord(info); } catch (e) {} }
      emit('word', info);
      tick();
    }
    function tick() {
      if (!state.playing) return;
      var el = (now() - state.actionStart) * state.speed;
      if (el >= state.actionDur) {
        if (state.idx + 1 < state.queue.length) { nextTask(); return; }
        if (state.loop) { state.idx = -1; state.played = []; nextTask(); return; }
        finish(false, null);
        return;
      }
      state.lastT = el;
      var pose = sampleActionAt(state.action, el);
      applyPose(pose);
      emit('tick', { word: state.word, t: el, durationMs: state.actionDur, pose: pose });
      state.timer = schedule(tick, 33);
    }
    function playQueue(tasks, meta) {
      meta = meta || {};
      state.playing = true;
      state.queue = tasks;
      state.idx = -1;
      state.text = meta.text || '';
      state.skipped = (meta.skipped || []).slice();
      state.unknown = (meta.unknown || []).slice();
      state.missing = !!meta.missing;
      state.played = [];
      state.loop = !!meta.loop;
      state.onWord = meta.onWord || null;
      state.onDone = meta.onDone || null;
      state.total = tasks.length;
      if (meta.speed != null) state.speed = clampSpeed(meta.speed);
      return new Promise(function (resolve) { state._resolve = resolve; nextTask(); });
    }
    function stop() {
      if (!state.playing) {
        var av = getAvatar();
        if (av && typeof av.clearSign === 'function') { try { av.clearSign(); } catch (e) {} }
        return { ok: true, stopped: true, played: [] };
      }
      return finish(true, null);
    }
    function setSpeed(s) {
      var ns = clampSpeed(s);
      if (state.playing) {
        var elapsed = (now() - state.actionStart) * state.speed;
        state.actionStart = now() - elapsed / ns;
      }
      state.speed = ns;
      return ns;
    }
    function playWord(word, o) {
      o = o || {};
      var raw = String(word == null ? '' : word).trim();
      var found = actionForWord(raw);
      if (!found) return Promise.resolve({ ok: false, error: 'no_action', word: raw, played: [], skipped: [raw], unknown: [], missing: true });
      var av = getAvatar();
      if (!avatarReady(av)) return Promise.resolve({ ok: false, error: 'avatar_not_ready', message: '数字人尚未就绪（XZAvatar.isReady=false 或缺少受控骨骼接口）', word: raw, played: [], skipped: [], unknown: [], missing: false });
      if (state.playing) stop();
      return playQueue([{ word: found.word, requested: raw, action: found.action, source: found.source }], { text: raw, loop: !!o.loop, speed: o.speed, onWord: o.onWord, onDone: o.onDone });
    }
    function playText(text, o) {
      o = o || {};
      var raw = String(text == null ? '' : text).trim();
      if (!raw) return Promise.resolve({ ok: false, error: 'empty_text', played: [], skipped: [], unknown: [], missing: true });
      var tokens;
      if (isArr(o.words) && o.words.length) {
        tokens = [];
        for (var i = 0; i < o.words.length; i++) {
          var w = o.words[i];
          var ww = (typeof w === 'string') ? w : (w && (w.word || w.text || ''));
          ww = String(ww == null ? '' : ww).trim();
          if (!ww) continue;
          var f0 = actionForWord(ww);
          tokens.push({ word: ww, kind: f0 ? 'action' : 'given', hasAction: !!f0, source: f0 ? f0.source : '', canonical: f0 ? f0.word : ww, inDict: false });
        }
      } else {
        tokens = segmentText(raw, { words: o.extraWords });
      }
      var tasks = [], skipped = [], unknown = [];
      for (var t = 0; t < tokens.length; t++) {
        var tk = tokens[t];
        if (tk.separator) continue;
        var found = actionForWord(tk.word);
        if (found) tasks.push({ word: found.word, requested: tk.word, action: found.action, source: found.source });
        else {
          skipped.push(tk.word);
          if (!tk.inDict) unknown.push(tk.word);
        }
      }
      var missing = skipped.length > 0;
      if (!tasks.length) {
        return Promise.resolve({ ok: false, error: 'no_playable_word', text: raw, played: [], skipped: skipped, unknown: unknown, missing: true });
      }
      var av = getAvatar();
      if (!avatarReady(av)) return Promise.resolve({ ok: false, error: 'avatar_not_ready', message: '数字人尚未就绪（XZAvatar.isReady=false 或缺少受控骨骼接口）', text: raw, played: [], skipped: skipped, unknown: unknown, missing: missing });
      if (state.playing) stop();
      return playQueue(tasks, { text: raw, loop: !!o.loop, speed: o.speed, skipped: skipped, unknown: unknown, missing: missing, onWord: o.onWord, onDone: o.onDone });
    }
    function playKeypointTimeline(timeline, o) {
      o = o || {};
      var action = timelineToRigAction(timeline, { word: o.word || '校准', expression: o.expression, side: o.side, head: o.head, palm: o.palm, span: o.span });
      if (!action) return Promise.resolve({ ok: false, error: 'empty_timeline', message: '校准时间线中没有有效手部关键点', played: [], skipped: [], missing: false });
      var av = getAvatar();
      if (!avatarReady(av)) return Promise.resolve({ ok: false, error: 'avatar_not_ready', message: '数字人尚未就绪（XZAvatar.isReady=false 或缺少受控骨骼接口）', played: [], skipped: [], missing: false });
      if (state.playing) stop();
      return playQueue([{ word: action.word, requested: action.word, action: action, source: 'keypoints' }], { text: o.text || action.word, loop: !!o.loop, speed: o.speed, onWord: o.onWord, onDone: o.onDone });
    }
    function on(evt, cb) {
      if (typeof cb !== 'function') return function () {};
      if (!listeners[evt]) listeners[evt] = [];
      listeners[evt].push(cb);
      return function () { var a = listeners[evt]; var k = a.indexOf(cb); if (k >= 0) a.splice(k, 1); };
    }
    return {
      playWord: playWord, playText: playText, playKeypointTimeline: playKeypointTimeline,
      stop: stop, setSpeed: setSpeed,
      isPlaying: function () { return !!state.playing; },
      currentWord: function () { return state.playing ? state.word : null; },
      currentText: function () { return state.text; },
      progress: function () { return { playing: !!state.playing, word: state.playing ? state.word : '', index: state.idx + 1, total: state.total, t: state.played.length ? state.lastT : 0, durationMs: state.actionDur, speed: state.speed, played: state.played.slice(), skipped: state.skipped.slice(), missing: state.missing }; },
      on: on,
      _state: state
    };
  }

  /* 浏览器主引擎（单例；Node 下也可用，但默认 avatar 取 root.XZAvatar） */
  var engine = createEngine({});

  /* ================================================================== */
  /* 独立控制面板 attach(box)                                            */
  /* ================================================================== */
  var IS_BROWSER = (typeof document !== 'undefined' && typeof window !== 'undefined');
  function ensureStyle() {
    if (!IS_BROWSER || document.getElementById('xzsaStyle')) return;
    try {
      var st = document.createElement('style');
      st.id = 'xzsaStyle';
      st.textContent = [
        '.xzsa-panel{font-family:system-ui,"Microsoft YaHei",sans-serif;color:#e8f1f5;background:linear-gradient(180deg,#10222b,#0b171e);border:1px solid #235063;border-radius:12px;padding:12px;max-width:760px;box-shadow:0 8px 28px rgba(0,0,0,.35)}',
        '.xzsa-panel h3{margin:0 0 8px;font-size:15px;color:#7fe7d0}',
        '.xzsa-row{display:flex;gap:8px;flex-wrap:wrap;align-items:center;margin:6px 0}',
        '.xzsa-btn{cursor:pointer;border:1px solid #2f6a80;background:#14323f;color:#d7f4ee;border-radius:8px;padding:6px 10px;font-size:12px}',
        '.xzsa-btn:hover{background:#1b4658}',
        '.xzsa-input{background:#0b1a21;border:1px solid #2f6a80;color:#e8f1f5;border-radius:8px;padding:6px 8px;font-size:13px;width:220px}',
        '.xzsa-res{background:#0b1a21;border:1px solid #1d3f4e;border-radius:8px;padding:8px 10px;font-size:13px;line-height:1.7;min-height:40px}',
        '.xzsa-res b{color:#7fe7d0}',
        '.xzsa-note{font-size:11px;color:#8fb3bf;margin-top:6px;line-height:1.5}',
        '.xzsa-words{font-size:11px;color:#8fb3bf;max-height:64px;overflow:auto;margin-top:4px}'
      ].join('\n');
      document.head.appendChild(st);
    } catch (e) {}
  }
  function escHtml(s) { return String(s == null ? '' : s).replace(/[&<>"']/g, function (c) { return ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[c]; }); }
  function attach(box) {
    if (!IS_BROWSER) return null;
    var host = (typeof box === 'string') ? document.getElementById(box) : box;
    if (!host) { host = document.createElement('div'); host.style.cssText = 'position:fixed;left:14px;bottom:14px;z-index:99999;width:460px;max-width:94vw'; document.body.appendChild(host); }
    if (host.__xzsaPanel) return host.__xzsaPanel;
    ensureStyle();
    var wrap = document.createElement('div');
    wrap.className = 'xzsa-panel';
    wrap.innerHTML =
      '<h3>3D 数字人 · 手语演示</h3>' +
      '<div class="xzsa-row">' +
      '<input class="xzsa-input" data-el="text" placeholder="输入中文，如：你好 谢谢 帮助" maxlength="120">' +
      '<button class="xzsa-btn" data-act="play">数字人演示</button>' +
      '<button class="xzsa-btn" data-act="stop">停止</button>' +
      '<select class="xzsa-input" data-el="speed" style="width:86px"><option value="0.5">0.5×</option><option value="0.75">0.75×</option><option value="1" selected>1.0×</option><option value="1.25">1.25×</option><option value="1.5">1.5×</option></select>' +
      '</div>' +
      '<div class="xzsa-res" data-el="sub">当前词：—</div>' +
      '<div class="xzsa-note" data-el="miss"></div>' +
      '<div class="xzsa-words" data-el="words"></div>' +
      '<div class="xzsa-note">' + escHtml(DISCLAIMER) + '</div>';
    host.appendChild(wrap);
    var elText = wrap.querySelector('[data-el="text"]');
    var elSub = wrap.querySelector('[data-el="sub"]');
    var elMiss = wrap.querySelector('[data-el="miss"]');
    var elWords = wrap.querySelector('[data-el="words"]');
    var elSpeed = wrap.querySelector('[data-el="speed"]');
    elWords.textContent = '可用词（' + availableWords().length + '）：' + availableWords().join('、');
    var offWord, offDone, offTick;
    function renderWord(info) {
      elSub.innerHTML = '当前词：<b>' + escHtml(info.word) + '</b>（' + info.position + '/' + info.total + '）· ' + escHtml(info.desc || '') +
        (info.source === 'custom' || info.source === 'keypoints' ? ' <span style="color:#ffd166">[自定义/校准]</span>' : '');
    }
    offWord = engine.on('word', renderWord);
    offTick = engine.on('tick', function (p) {
      var bar = Math.min(100, Math.round(p.t / Math.max(1, p.durationMs) * 100));
      elSub.setAttribute('data-progress', bar + '%');
    });
    offDone = engine.on('done', function (sum) {
      elSub.innerHTML = sum.stopped ? '已停止' : ('演示完成：' + escHtml((sum.played || []).join(' ') || '—'));
      elMiss.textContent = sum.missing ? ('缺少动作模板的词（已跳过）：' + (sum.skipped || []).join('、')) : '';
    });
    function doPlay() {
      var txt = String(elText.value || '').trim();
      if (!txt) { elSub.textContent = '请输入要演示的中文，如：你好 谢谢 帮助'; return; }
      engine.setSpeed(elSpeed.value);
      engine.playText(txt, { speed: +elSpeed.value }).then(function (res) {
        if (!res.ok) {
          if (res.error === 'avatar_not_ready') elSub.textContent = res.message || '数字人尚未就绪，请稍候再试';
          else if (res.error === 'no_playable_word') { elSub.textContent = '未播放：没有可用的 3D 动作模板'; elMiss.textContent = '缺少动作模板的词：' + (res.skipped || []).join('、'); }
          else elSub.textContent = '未播放：' + (res.error || '未知错误');
        }
      });
    }
    wrap.querySelector('[data-act="play"]').addEventListener('click', doPlay);
    wrap.querySelector('[data-act="stop"]').addEventListener('click', function () { engine.stop(); });
    elText.addEventListener('keydown', function (ev) { if (ev && ev.key === 'Enter') doPlay(); });
    var panel = {
      el: wrap, play: doPlay, stop: function () { engine.stop(); },
      destroy: function () { if (offWord) offWord(); if (offDone) offDone(); if (offTick) offTick(); try { wrap.remove(); } catch (e) {} host.__xzsaPanel = null; }
    };
    host.__xzsaPanel = panel;
    return panel;
  }

  /* ================================================================== */
  /* 导出                                                                */
  /* ================================================================== */
  var api = {
    version: VERSION,
    disclaimer: DISCLAIMER,
    STORAGE_KEY: STORAGE_KEY,
    /* 播放控制 */
    playWord: function (w, o) { return engine.playWord(w, o); },
    playText: function (t, o) { return engine.playText(t, o); },
    playKeypointTimeline: function (tl, o) { return engine.playKeypointTimeline(tl, o); },
    stop: function () { return engine.stop(); },
    setSpeed: function (s) { return engine.setSpeed(s); },
    isPlaying: function () { return engine.isPlaying(); },
    currentWord: function () { return engine.currentWord(); },
    currentText: function () { return engine.currentText(); },
    progress: function () { return engine.progress(); },
    on: function (evt, cb) { return engine.on(evt, cb); },
    /* 动作库 */
    availableWords: availableWords,
    actionForWord: actionForWord,
    hasAction: hasAction,
    getAction: function (word) { var f = actionForWord(word); return f ? f.action : null; },
    /* 自定义动作（校准覆盖） */
    saveCustomAction: saveCustomAction,
    getCustomAction: getCustomAction,
    removeCustomAction: removeCustomAction,
    listCustomActions: listCustomActions,
    bindKeypointsToWord: bindKeypointsToWord,
    /* 纯逻辑（供测试/复用） */
    segmentText: segmentText,
    resolveWord: resolveWord,
    resolveHand: resolveHand,
    resolveStepPose: resolveStepPose,
    restPoseFull: restPoseFull,
    shapeToFingers: shapeToFingers,
    sampleActionAt: sampleActionAt,
    actionDuration: actionDuration,
    keypointsToFingers: keypointsToFingers,
    keypointsToHandPose: keypointsToHandPose,
    timelineToRigAction: timelineToRigAction,
    validateAction: validateAction,
    createEngine: createEngine,
    setStorageAdapter: setStorageAdapter,
    SHAPES: SHAPES,
    FINGER_IDS: FINGER_IDS,
    _engine: engine
  };
  return api;
});
