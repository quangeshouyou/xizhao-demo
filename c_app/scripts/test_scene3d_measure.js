/* 离线验证 3D 量测 / 拾取 / 变换矩阵 / PCA 配准 / 剖面平面 纯函数
 * 用法: node scripts/test_scene3d_measure.js
 */
const fs = require('fs');
const vm = require('vm');
const path = require('path');

const code = fs.readFileSync(path.join(__dirname, '..', 'ui', 'scene3d.js'), 'utf8');
const ctx = {
  window: {},
  console,
  setTimeout, clearTimeout,
  TextDecoder,
  Uint8Array, Float32Array, Uint32Array, Int32Array, Uint8ClampedArray, Uint16Array,
  Math, Date, isFinite, parseInt, parseFloat, Object, String, Array, Number, JSON, Error, RegExp
};
vm.createContext(ctx);
vm.runInContext(code, ctx, { filename: 'scene3d.js' });
const zx = ctx.window.__XZScene3D;
if (!zx || !zx.measure || !zx.align || !zx.section) {
  console.error('未导出 measure/align/section 接口');
  process.exit(1);
}

let ok = true;
let pass = 0, fail = 0;
function assert(cond, msg) {
  if (cond) { pass++; console.log('PASS ' + msg); }
  else { fail++; ok = false; console.log('FAIL ' + msg); }
}
function near(a, b, eps) { return Math.abs(a - b) <= (eps || 1e-6); }

const M = zx.measure;
const A = zx.align;

/* ---------- 1. 距离 / 面积 / 角度 / 高度 / 包围盒体积 ---------- */
const p0 = { x: 0, y: 0, z: 0 };
const p1 = { x: 3, y: 4, z: 0 };
assert(near(M.distance(p0, p1), 5, 1e-9), '两点距离 3-4-5 = 5');
assert(near(M.distance({ x: 1, y: 2, z: 3 }, { x: 1, y: 2, z: 3 }), 0, 1e-9), '重合点距离为 0');

const sq = [{ x: 0, y: 0, z: 0 }, { x: 2, y: 0, z: 0 }, { x: 2, y: 0, z: 3 }, { x: 0, y: 0, z: 3 }];
assert(near(M.area(sq), 6, 1e-9), 'Newell 法水平矩形面积 2×3 = 6');
/* 倾斜 45° 正方形边长 √2：3D 平面面积 = 2 */
const tilted = [
  { x: 0, y: 0, z: 0 }, { x: 1, y: 1, z: 0 },
  { x: 1, y: 1, z: 1 }, { x: 0, y: 0, z: 1 }
];
assert(near(M.area(tilted), Math.SQRT2, 1e-9), 'Newell 法倾斜平面面积 √2');
assert(M.area([p0, p1]) === 0, '不足 3 点面积为 0');

const va = { x: 1, y: 0, z: 0 }, vv = { x: 0, y: 0, z: 0 }, vc = { x: 0, y: 0, z: 1 };
assert(near(M.angleDeg(va, vv, vc), 90, 1e-6), '直角角度 = 90°');
const a2 = { x: 1, y: 0, z: 0 }, v2 = { x: 0, y: 0, z: 0 }, c2 = { x: -1, y: 0, z: 0 };
assert(near(M.angleDeg(a2, v2, c2), 180, 1e-6), '平角角度 = 180°');
assert(near(M.angleDeg(a2, v2, { x: 1, y: 0, z: 0 }), 0, 1e-6), '同向角度 = 0°');

assert(near(M.height({ x: 1, y: 0.2, z: 3 }, { x: 9, y: 1.7, z: -2 }), 1.5, 1e-9), '两点垂直高差 1.5');

const bb = M.bboxVolume([
  { x: 0, y: 0, z: 0 }, { x: 2, y: 1, z: 3 }, { x: -1, y: 2, z: 1 }
]);
assert(near(bb.width, 3) && near(bb.height, 2) && near(bb.depth, 3) && near(bb.volume, 18), '包围盒 3×2×3 体积 18');

/* ---------- 2. 透视投影：真实深度 / 近大远小 ---------- */
const math = zx._math;
const proj = math.perspective(45 * Math.PI / 180, 1, 0.01, 100);
const view = math.translate(0, 0, -2);   // 相机在 z=2 看向原点的近似（世界向 -z 平移 2）
const mvp = math.mul(proj, view);
const nearP = math.transformMat4(mvp, 0.2, 0, 0);
const farP = math.transformMat4(mvp, 0.2, 0, -2);
const nearNdc = Math.abs(nearP[0] / nearP[3]);
const farNdc = Math.abs(farP[0] / farP[3]);
assert(nearP[3] < farP[3], '近点裁剪 w 小于远点 w（真实深度）');
assert(nearNdc > farNdc && farNdc > 0, '同样世界偏移下近点屏幕偏移更大（近大远小）');

const sp = M.project(mvp, { x: 0, y: 0, z: 0 }, 200, 200);
assert(sp.visible && near(sp.x, 100, 1e-6) && near(sp.y, 100, 1e-6), '中心点投影到画面中心');

/* ---------- 3. 点云拾取：屏幕最近 + 最近相机优先 + 裁剪平面过滤 ---------- */
const clouds = [{
  positions: new Float32Array([
    0.0, 0, 0,      // index 0 前方点（camera z=2 → 距离 2）
    0.02, 0, -1.0,  // index 1 略偏但更远
    0.5, 0, 0       // index 2 屏幕较远
  ]),
  count: 3,
  matrix: null
}];
const ndcX = 0, ndcY = 0;
const pick = M.pick(clouds, mvp, ndcX, ndcY, 400, 400, { radiusPx: 20, maxRadiusPx: 80 });
assert(!!pick && pick.index === 0, '拾取命中屏幕最近点且深度最近（index 0）');
assert(!!pick && near(pick.z, 0, 1e-9) && near(pick.x, 0, 1e-9), '拾取返回真实 3D 坐标');

/* 远处点更靠近屏幕中心时仍优先半径内的前方表面 */
const clouds2 = [{
  positions: new Float32Array([
    0.03, 0, 0,     // 前方但屏幕略偏
    0.0, 0, -2.0    // 后方正中心
  ]),
  count: 2, matrix: null
}];
const pick2 = M.pick(clouds2, mvp, 0, 0, 400, 400, { radiusPx: 30, maxRadiusPx: 80 });
assert(!!pick2 && pick2.index === 0, '半径内优先最近相机表面（过滤背面遮挡点）');

/* 裁剪平面：把前方点裁掉后应命中后面的点 */
const clip = { n: [0, 0, -1], d: -0.5 };  // 保留 z <= -0.5（裁掉 z=0 前方点）
const pick3 = M.pick(clouds, mvp, 0, 0, 400, 400, { radiusPx: 20, maxRadiusPx: 200, clipPlane: clip });
assert(!!pick3 && pick3.index === 1, '剖面裁剪平面生效：被裁掉的点不参与拾取');

/* 空点云 / 远离点击位置返回 null */
const pickNone = M.pick(clouds, mvp, 0.95, 0.95, 400, 400, { radiusPx: 8, maxRadiusPx: 20 });
assert(pickNone === null, '点击远处无点云返回 null');

/* 多模型拾取：附加模型通过矩阵变换到场景坐标 */
const tm = math.cloudTransformMatrix({ x: 1, y: 0.5, z: 0, yaw: 0, scale: 1 }, 1);
const cloudsMulti = [{
  positions: new Float32Array([0, 0, 0]), count: 1, matrix: null
}, {
  positions: new Float32Array([0, 0, 0]), count: 1, matrix: tm
}];
const view2 = math.translate(-1, -0.5, 0); // 视线对准附加模型平移后的位置
const mvp2 = math.mul(proj, math.mul(view2, math.translate(0, 0, -2)));
/* 注意：把平移放在视野中，验证附加模型点被变换到 (1,0.5,0) 附近 */
const pAdd = M.pick(cloudsMulti, mvp2, 0, 0, 400, 400, { radiusPx: 30, maxRadiusPx: 60 });
/* 若变换生效，命中附加模型的点（场景坐标约 1,0.5,0）；主模型 (0,0,0) 经 view2 投影偏离中心 */
assert(!!pAdd && pAdd.modelIndex === 1 && near(pAdd.x, 1, 1e-6) && near(pAdd.y, 0.5, 1e-6),
  '附加模型按变换矩阵参与拾取（场景坐标 1,0.5,0）');

/* ---------- 4. PCA 质心 + 主轴自动配准 ---------- */
function makeElongated(angle, tx, tz, n) {
  const pts = [];
  const c = Math.cos(angle), s = Math.sin(angle);
  for (let i = 0; i < n; i++) {
    const u = (i / (n - 1) - 0.5) * 2.0;          // 长轴 ±1
    const v = Math.sin(i * 1.7) * 0.15;           // 短轴扰动
    const x = u * c - v * s + tx;
    const z = u * s + v * c + tz;
    pts.push(x, 0.1 * Math.sin(i), z);
  }
  return new Float32Array(pts);
}
const mainCloud = makeElongated(0.25, 0.1, -0.05, 200);
const extraCloud = makeElongated(1.05, 0.6, 0.4, 200); // 旋转差 0.8 rad 且平移
const params = A._pcaAlign(extraCloud, 200, 1, mainCloud, 200, 1);
const xf = math.cloudTransformMatrix(params, 1);
/* 变换后质心与主轴应与主模型一致 */
const mainPca = A._pca(mainCloud, 200);
const extraT = new Float32Array(200 * 3);
for (let i = 0; i < 200; i++) {
  const t = math.transformMat4(xf, extraCloud[i * 3], extraCloud[i * 3 + 1], extraCloud[i * 3 + 2]);
  extraT[i * 3] = t[0]; extraT[i * 3 + 1] = t[1]; extraT[i * 3 + 2] = t[2];
}
const extraPcaT = A._pca(extraT, 200);
assert(near(extraPcaT.cx, mainPca.cx, 1e-4) && near(extraPcaT.cz, mainPca.cz, 1e-4),
  'PCA 配准后质心重合(' + extraPcaT.cx.toFixed(4) + ',' + extraPcaT.cz.toFixed(4) + ')');
let dAng = Math.abs(extraPcaT.angle - mainPca.angle);
if (dAng > Math.PI / 2) dAng = Math.PI - dAng;
assert(dAng < 0.02, 'PCA 配准后主轴方向一致（角度差 ' + dAng.toFixed(4) + ' rad）');

/* 单位比例差异：srcUnit/dstUnit=2 时 baseScale=2，几何尺寸同步放大 */
const params2 = A._pcaAlign(extraCloud, 200, 2, mainCloud, 200, 1);
assert(near(params2.baseScale, 2, 1e-9) && near(params2.scale, 1, 1e-9), 'PCA 配准保留真实单位比例 baseScale=2');

/* ---------- 5. 变换矩阵 / 剖面平面局部坐标变换 ---------- */
const T = { x: 0.3, y: -0.2, z: 0.15, yaw: 0.7, scale: 1.3 };
const base = 1.5;
const TM = math.cloudTransformMatrix(T, base);
const lp = math.transformMat4(TM, 0.2, 0.1, -0.3);
assert(near(lp[0], 0.3 + Math.cos(0.7) * 0.2 * 1.3 * 1.5 + Math.sin(0.7) * (-0.3) * 1.3 * 1.5, 1e-5) &&
       near(lp[1], -0.2 + 0.1 * 1.3 * 1.5, 1e-5), 'cloudTransformMatrix 平移+偏航+缩放正确');

const n = [0.3, 0.8, -0.5], d = -0.12;
const pl = math.planeToLocal(n, d, T, base);
const pLocal = { x: 0.2, y: 0.1, z: -0.3 };
const sceneP = math.transformMat4(TM, pLocal.x, pLocal.y, pLocal.z);
const sceneVal = n[0] * sceneP[0] + n[1] * sceneP[1] + n[2] * sceneP[2] + d;
const localVal = pl.n[0] * pLocal.x + pl.n[1] * pLocal.y + pl.n[2] * pLocal.z + pl.d;
assert(near(sceneVal, localVal, 1e-5), '剖面平面变换到附加模型局部空间后符号值一致（' + sceneVal.toFixed(5) + ' vs ' + localVal.toFixed(5) + '）');

/* 剖面状态接口 */
const sec = zx.section.set({ on: true, axis: 2, pos: 0.2, flip: false });
const plane = zx.section.plane();
assert(sec.on && sec.axis === 2 && near(plane.d, -0.2) && near(plane.n[2], 1), '剖面平面 Z 轴 pos=0.2 保留 z>=0.2');
const secFlip = zx.section.set({ flip: true });
const planeFlip = zx.section.plane();
assert(planeFlip.n[2] === -1 && near(planeFlip.d, 0.2), '剖面翻转保留 z<=0.2');
zx.section.set({ on: false, flip: false, pos: 0 });

/* ---------- 6. 正射俯视矩阵 ---------- */
const topV = math.topViewMatrix();
const topMvp = math.mul(math.ortho(-1, 1, -1, 1, -10, 10), topV);
const prx = M.project(topMvp, { x: 0.5, y: 0, z: 0 }, 200, 200);
const prz = M.project(topMvp, { x: 0, y: 0, z: -0.5 }, 200, 200);
assert(near(prx.x, 150, 1e-5) && near(prx.y, 100, 1e-5), '正射俯视：世界 +X → 屏幕右');
assert(near(prz.x, 100, 1e-5) && near(prz.y, 50, 1e-5), '正射俯视：世界 -Z → 屏幕上');
/* 正射无近大远小：y 高度不影响屏幕位置，且不同高度仍可见 */
const pLow = M.project(topMvp, { x: 0.2, y: -0.5, z: 0.2 }, 200, 200);
const pHigh = M.project(topMvp, { x: 0.2, y: 0.5, z: 0.2 }, 200, 200);
assert(pLow.visible && pHigh.visible && near(pLow.x, pHigh.x, 1e-9) && near(pLow.y, pHigh.y, 1e-9),
  '正射投影：不同高度同 XZ 位置重合（无透视缩放）');

/* ---------- 7. 量测数值换算 / 格式 ---------- */
assert(near(M.computeValue('distance', [p0, p1], 2), 10, 1e-9), 'computeValue 距离 × 单位尺度');
assert(near(M.computeValue('area', sq, 2), 24, 1e-9), 'computeValue 面积 × 单位尺度²');
assert(near(M.computeValue('height', [{ x: 0, y: 0, z: 0 }, { x: 0, y: 1.5, z: 0 }], 2), 3, 1e-9), 'computeValue 高差 × 单位尺度');
assert(M.format({ type: 'distance', value: 1.234 }) === '1.23 m', '距离文本格式 1.23 m');
assert(M.format({ type: 'area', value: 2.345 }) === '2.35 m²', '面积文本格式 2.35 m²');
assert(M.format({ type: 'angle', value: 88.84 }) === '88.8°', '角度文本格式 88.8°');
assert(M.format({ type: 'height', value: 0.5 }) === '0.50 m', '高度文本格式 0.50 m');

/* 量测状态出口 */
const st0 = M.state();
assert(st0 && st0.mode === 'distance' && Array.isArray(st0.items), '__XZScene3D.measure.state 可用');
assert(M.setMode('area') === true && M.state().mode === 'area', '量测模式切换 area');
assert(M.setMode('bad') === false && M.state().mode === 'area', '非法模式被拒绝');
M.setMode('distance');

console.log('\n' + pass + ' passed, ' + fail + ' failed');
console.log(ok ? 'ALL PASS' : 'SOME FAILED');
process.exit(ok ? 0 : 1);
