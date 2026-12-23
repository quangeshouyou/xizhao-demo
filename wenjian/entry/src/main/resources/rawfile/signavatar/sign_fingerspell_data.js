/* sign_fingerspell_data.js - 闻简「3D 数字人 · 拼音字母指语」示意手型数据（A–Z）
 * 导出：浏览器 window.XZ_SIGN_FINGERSPELL；Node module.exports（可 require 测试）
 *
 * 用途：词典（8202 词）中除 31 个内置词动作模板（+5 个别名，共 36 词）外的所有词，
 *       由 sign_avatar.js 查词典拼音（如 冰箱 bing xiang），去空格/声调后逐字母播放 A–Z 手指字母 3D 动作。
 *
 * 重要说明：
 *   - 以下 26 个字母手型为「示意手型」（参考常见指语手形做的艺术化示意，便于在 3D 数字人上区分），
 *     **不是官方法定手语/指语标准动作库**；可按需要替换/扩充本文件中的手型数据。
 *   - 遵循 sign_avatar_data.js 的姿态 schema：
 *     角色空间 +X=角色左、+Y=上、+Z=朝向镜头；r = 右手（角色右肩为原点的手腕目标，米）；
 *     palm = 掌心朝向（fwd=朝镜头）；fingers = 五指三关节弯曲弧度 [近节, 中节, 远节]；
 *     spread = 手指张开度；steps 每步 [t0,t1] 为「上一姿态→本步姿态」的过渡区间（毫秒）。
 *   - 未列出的左手/头部回到自然站姿；每个字母含轻微上下「点动」以便肉眼分辨当前字母。
 */
(function (root) {
  'use strict';
  var DISCLAIMER = '字母指语为示意手型（可替换扩充），用于 3D 数字人逐字母演示词典词拼音；非官方法定手语标准动作。';

  /* 右手默认抬到胸前正中、掌心朝镜头（便于看清手型） */
  var BASE = [0.08, -0.10, 0.27];
  /* 常见手指弯曲弧度（弧度值，由 avatar3d.js 归一化骨骼接口换算为四元数） */
  var ST = [0.03, 0.03, 0.01];      /* 伸直 */
  var HA = [0.55, 0.64, 0.42];      /* 半弯（C/O 型） */
  var HB = [0.86, 0.96, 0.66];      /* 深半弯（E/O 型） */
  var CU = [1.15, 1.35, 1.05];      /* 握拳弯曲 */
  var TH = [0.55, 0.60, 0.45];      /* 拇指内收 */
  var TS = [0.06, 0.06, 0.03];      /* 拇指伸直 */

  function F(t, i, m, r, l, sp) {
    return { thumb: t, index: i, middle: m, ring: r, little: l, spread: sp || 0 };
  }
  function handAt(pos, palm, fingers, spread) {
    return { pos: pos, palm: palm, fingers: fingers, spread: spread || 0 };
  }
  /* 静态字母：fade-in → 轻微点动 → 回收（保持手型） */
  function mk(f, o) {
    o = o || {};
    var pos = o.pos || BASE;
    var palm = o.palm || 'fwd';
    var d = o.dur || 700;
    var t1 = Math.round(d * 0.30);
    var t2 = Math.round(d * 0.72);
    var lift = o.lift == null ? 0.032 : o.lift;
    return {
      durationMs: d,
      steps: [
        { t0: 0, t1: t1, r: handAt(pos, palm, f, f.spread) },
        { t0: t1, t1: t2, r: handAt([pos[0], pos[1] + lift, pos[2] + 0.02], palm, f, f.spread), head: [0.02, 0, 0] },
        { t0: t2, t1: d, r: handAt(pos, palm, f, f.spread) }
      ]
    };
  }
  /* 运动字母（J / Z）：显式轨迹步骤 */
  function motion(f, palm, pts, d) {
    var steps = [];
    var n = pts.length;
    for (var i = 0; i < n; i++) {
      steps.push({
        t0: Math.round(d * i / n),
        t1: Math.round(d * (i + 1) / n),
        r: handAt(pts[i], palm, f, f.spread)
      });
    }
    return { durationMs: d, steps: steps };
  }

  var L = {};

  /* A：握拳，拇指贴靠食指侧 */
  L.A = mk(F([0.24, 0.20, 0.14], CU, CU, CU, CU, 0), { lift: 0.026 });
  /* B：四指并拢伸直，拇指内扣掌前 */
  L.B = mk(F([0.48, 0.56, 0.40], ST, ST, ST, ST, 0.04));
  /* C：五指半弯围成 C 形 */
  L.C = mk(F([0.42, 0.52, 0.38], HA, HA, HA, HA, 0.30));
  /* D：食指伸直，其余弯曲，拇指轻抵中指 */
  L.D = mk(F([0.46, 0.56, 0.42], ST, CU, CU, CU, 0.12));
  /* E：四指深半弯，拇指内收 */
  L.E = mk(F(TH, HB, HB, HB, HB, 0));
  /* F：拇指与食指捏成圈，其余三指伸直 */
  L.F = mk(F([0.40, 0.52, 0.42], HB, ST, ST, ST, 0.28));
  /* G：食指与拇指伸直并拢指向前方，其余弯曲 */
  L.G = mk(F([0.10, 0.10, 0.06], ST, CU, CU, CU, 0.30));
  /* H：食指、中指并拢伸直，其余弯曲 */
  L.H = mk(F(TH, ST, ST, CU, CU, 0.08));
  /* I：小指伸直，其余握拳 */
  L.I = mk(F(TH, CU, CU, CU, ST, 0));
  /* J：小指伸直并向下划弧（小指 I 的运动型） */
  L.J = motion(F(TH, CU, CU, CU, ST, 0), 'fwd', [
    [0.08, -0.06, 0.27], [0.04, -0.14, 0.28], [0.12, -0.17, 0.27], [0.08, -0.10, 0.27]
  ], 900);
  /* K：食指、中指伸直张开，拇指斜伸，其余弯曲 */
  L.K = mk(F([0.28, 0.30, 0.18], ST, ST, CU, CU, 0.55));
  /* L：食指伸直、拇指张开成 L 形，其余弯曲 */
  L.L = mk(F([0.05, 0.05, 0.02], ST, CU, CU, CU, 1.0));
  /* M：握拳，拇指压于三指之下（示意） */
  L.M = mk(F([0.75, 0.85, 0.65], CU, CU, [0.86, 0.96, 0.70], CU, 0), { lift: 0.024 });
  /* N：握拳，拇指压于两指之下（示意） */
  L.N = mk(F([0.46, 0.52, 0.36], HB, HB, CU, CU, 0), { lift: 0.024 });
  /* O：五指弯成圆环 O 形 */
  L.O = mk(F([0.38, 0.50, 0.40], HB, HB, HB, HB, 0.16));
  /* P：食指、中指伸直向下，拇指斜伸，掌心朝下 */
  L.P = mk(F([0.30, 0.30, 0.20], ST, ST, CU, CU, 0.30), { palm: 'down', pos: [0.08, -0.15, 0.25] });
  /* Q：食指与拇指并拢向下，掌心朝下 */
  L.Q = mk(F([0.10, 0.10, 0.06], ST, CU, CU, CU, 0.20), { palm: 'down', pos: [0.08, -0.15, 0.25] });
  /* R：食指、中指伸直交叠（示意），其余弯曲 */
  L.R = mk(F(TH, ST, ST, CU, CU, 0.14));
  /* S：握拳，拇指压在拳前 */
  L.S = mk(F([0.62, 0.66, 0.50], CU, CU, CU, CU, 0), { lift: 0.026 });
  /* T：握拳，拇指夹于食指与中指之间（示意） */
  L.T = mk(F([0.35, 0.40, 0.26], [0.95, 1.10, 0.85], CU, CU, CU, 0.05), { lift: 0.024 });
  /* U：食指、中指并拢伸直 */
  L.U = mk(F(TH, ST, ST, CU, CU, 0.10));
  /* V：食指、中指伸直张开成 V 形 */
  L.V = mk(F(TH, ST, ST, CU, CU, 1.0));
  /* W：食指、中指、无名指伸直张开成 W 形 */
  L.W = mk(F(TH, ST, ST, ST, CU, 0.75));
  /* X：食指钩弯，其余握拳 */
  L.X = mk(F(TH, [0.90, 1.00, 0.70], CU, CU, CU, 0));
  /* Y：拇指与小指伸直，其余握拳 */
  L.Y = mk(F(TS, CU, CU, CU, ST, 0.35));
  /* Z：食指伸直，沿 Z 形轨迹划动 */
  L.Z = motion(F(TH, ST, CU, CU, CU, 0), 'fwd', [
    [0.15, -0.02, 0.27], [0.01, -0.02, 0.27], [0.15, -0.15, 0.27], [0.01, -0.15, 0.27], [0.08, -0.10, 0.27]
  ], 950);

  var API = {
    version: '1.0',
    source: '示意手型',
    disclaimer: DISCLAIMER,
    letterDurationMs: 700,
    basePos: BASE,
    letters: L,
    list: Object.keys(L)
  };
  if (typeof module !== 'undefined' && module.exports) module.exports = API;
  if (root) { try { root.XZ_SIGN_FINGERSPELL = API; } catch (e) {} }
})(typeof window !== 'undefined' ? window : (typeof globalThis !== 'undefined' ? globalThis : this));
