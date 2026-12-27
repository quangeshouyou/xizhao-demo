/* 离线验证「量测不确定度/计量可信度」纯函数与重复性重测
 * 用法: node scripts/test_scene3d_uncertainty.js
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
if (!zx || !zx.measure || typeof zx.measure.uncertainty !== 'function' ||
    typeof zx.measure.repeatability !== 'function') {
  console.error('未导出 measure.uncertainty / measure.repeatability 接口');
  process.exit(1);
}

let ok = true;
let pass = 0, fail = 0;
function assert(cond, msg) {
  if (cond) { pass++; console.log('PASS ' + msg); }
  else { fail++; ok = false; console.log('FAIL ' + msg); }
}
function near(a, b, eps) { return Math.abs(a - b) <= (eps || 1e-6); }
function between(v, lo, hi) { return v >= lo && v <= hi; }

const M = zx.measure;
const math = zx._math;

/* ---------- 1. 点间距估计：随密度变化，方法真实可验证 ---------- */
function grid3D(n, spacing) {
  const pos = [];
  for (let i = 0; i < n; i++) {
    for (let j = 0; j < n; j++) {
      for (let k = 0; k < n; k++) {
        pos.push((i + 0.5) * spacing, (j + 0.5) * spacing, (k + 0.5) * spacing);
      }
    }
  }
  return {
    positions: new Float32Array(pos),
    count: n * n * n,
    dims: { x: n * spacing, y: n * spacing, z: n * spacing }
  };
}
const dense = grid3D(10, 0.01);
const sparse = grid3D(5, 0.05);
const spDense = M.pointSpacing(dense.positions, dense.count, dense.dims);
const spSparse = M.pointSpacing(sparse.positions, sparse.count, sparse.dims);
assert(near(spDense.value, 0.01, 1e-4), '密集网格(间距0.01)点间距估计 ≈ 0.01（实际 ' + spDense.value.toFixed(5) + '）');
assert(near(spSparse.value, 0.05, 1e-4), '稀疏网格(间距0.05)点间距估计 ≈ 0.05（实际 ' + spSparse.value.toFixed(5) + '）');
assert(spSparse.value > spDense.value * 4, '点间距随采样密度降低而真实增大');
assert(spDense.sampled >= 2 && spDense.count === 1000, '点间距估计记录采样点数 ' + spDense.sampled + '/' + spDense.count);
assert(M.pointSpacing(null, 0).value === 0, '空点云点间距为 0');

/* ---------- 2. 距离/高度不确定度：公式、随点间距/点数变化、置信度由 rel 推导 ---------- */
const A = { x: 0, y: 0, z: 0 };
const B = { x: 3, y: 0, z: 0 };
const dSm = M.uncertainty('distance', [A, B], { unitMeters: 2, pointSpacing: 0.001 });
const dLg = M.uncertainty('distance', [A, B], { unitMeters: 2, pointSpacing: 0.02 });
assert(near(dSm.abs, Math.SQRT2 * 0.001 * 2, 1e-9), '距离误差纯点间距项 = √2·间距·尺度（' + dSm.abs.toFixed(6) + '）');
assert(near(dLg.abs, Math.SQRT2 * 0.02 * 2, 1e-9), '距离误差随点间距线性增大（' + dLg.abs.toFixed(6) + '）');
assert(dLg.abs > dSm.abs && dLg.rel > dSm.rel, '间距增大 → 绝对/相对误差真实递增');
assert(dLg.value === 6 && dLg.unit === 'm', '输出保留量值 3×2=6 m 与单位');

/* 置信度阈值：rel<=2 good / <=5 fair / >5 poor，且由 rel 推导而非写死 */
const dGood = M.uncertainty('distance', [A, B], { unitMeters: 2, pointSpacing: 0.02 }); // rel≈0.94%
const dFair = M.uncertainty('distance', [A, B], { unitMeters: 2, pointSpacing: 0.1 });  // rel≈4.71%
const dPoor = M.uncertainty('distance', [A, B], { unitMeters: 2, pointSpacing: 0.2 });  // rel≈9.43%
assert(dGood.confidence === 'good' && dGood.rel <= 2, 'rel≈' + dGood.rel.toFixed(2) + '% → good');
assert(dFair.confidence === 'fair' && dFair.rel > 2 && dFair.rel <= 5, 'rel≈' + dFair.rel.toFixed(2) + '% → fair');
assert(dPoor.confidence === 'poor' && dPoor.rel > 5, 'rel≈' + dPoor.rel.toFixed(2) + '% → poor');
const dTight = M.uncertainty('distance', [A, B], { unitMeters: 2, pointSpacing: 0.02, goodRel: 0.5, fairRel: 0.8 });
assert(dTight.confidence === 'poor', '同一数据修改阈值 rel>0.8% → poor，证明置信度非按类型硬编码');

/* unitMeters 缩放：abs 随尺度等比缩放，rel 不变 */
const dUnit4 = M.uncertainty('distance', [A, B], { unitMeters: 4, pointSpacing: 0.02 });
assert(near(dUnit4.abs, dLg.abs * 2, 1e-9), 'unitMeters 翻倍 → abs 翻倍');
assert(near(dUnit4.rel, dLg.rel, 1e-9), 'unitMeters 翻倍 → rel 不变（相对误差尺度无关）');

/* 点数（模型点云密度）变化 → 经点间距估算影响误差 */
const densSameBox = grid3D(12, 0.05);   // bbox 0.6^3, count 1728
const sparseSameBox = grid3D(6, 0.1);   // bbox 0.6^3, count 216
const uDens = M.uncertainty('distance', [A, B], {
  unitMeters: 1, positions: densSameBox.positions, pointCount: densSameBox.count, dims: densSameBox.dims
});
const uSparse = M.uncertainty('distance', [A, B], {
  unitMeters: 1, positions: sparseSameBox.positions, pointCount: sparseSameBox.count, dims: sparseSameBox.dims
});
assert(uSparse.abs > uDens.abs && near(uSparse.abs / uDens.abs, 2, 1e-3),
  '同包围盒点数 216 vs 1728 → 点间距约 2×，距离误差约 2×（' + uDens.abs.toFixed(4) + ' vs ' + uSparse.abs.toFixed(4) + '）');

/* factors 结构与三源合成（点间距 + 拾取像素 + 深度范围） */
const names = dLg.factors.map(f => f.name);
assert(names.indexOf('pointSpacing') >= 0 && names.indexOf('pickPixel') >= 0 &&
  names.indexOf('depthRange') >= 0 && names.indexOf('modelScale') >= 0, 'factors 含点间距/拾取像素/深度范围/模型尺度');
assert(dLg.factors.every(f => typeof f.name === 'string' && typeof f.contribution === 'number' && typeof f.note === 'string' && f.note.length > 0),
  'factors 每项含 {name, contribution, note}');
const uPick = M.uncertainty('distance', [A, B], { unitMeters: 1, pointSpacing: 0, pxToWorld: 0.01 });
assert(near(uPick.abs, Math.SQRT2 * 0.01, 1e-9) && uPick.insufficientInputs === false, '无点间距时拾取像素 pxToWorld 独立贡献 √2·0.01');
const uDepth = M.uncertainty('distance', [A, B], { unitMeters: 1, pointSpacing: 0, cameraDistance: 2, depthRelative: 0.002 });
assert(near(uDepth.abs, Math.SQRT2 * 2 * 0.002, 1e-9), '无点间距时深度范围独立贡献（相机距离 2×0.2%）');
const uMix = M.uncertainty('distance', [A, B], { unitMeters: 1, pointSpacing: 0.02, pxToWorld: 0.01, cameraDistance: 2, depthRelative: 0.002 });
const mixExpect = Math.SQRT2 * Math.sqrt(0.02 * 0.02 + 0.01 * 0.01 + (2 * 0.002) * (2 * 0.002));
assert(near(uMix.abs, mixExpect, 1e-9), '三源误差按平方和开方合成（' + uMix.abs.toFixed(6) + '）');
const uNone = M.uncertainty('distance', [A, B], { unitMeters: 1 });
assert(uNone.insufficientInputs === true && uNone.confidence === 'poor', '无任何误差源输入时标记不足且 poor（不假装高精度）');

/* 高度类似距离 */
const hSm = M.uncertainty('height', [{ x: 0, y: 0, z: 0 }, { x: 5, y: 1.5, z: 2 }], { unitMeters: 2, pointSpacing: 0.005 });
const hLg = M.uncertainty('height', [{ x: 0, y: 0, z: 0 }, { x: 5, y: 1.5, z: 2 }], { unitMeters: 2, pointSpacing: 0.05 });
assert(near(hSm.value, 3, 1e-9) && near(hSm.abs, Math.SQRT2 * 0.005 * 2, 1e-9), '高差误差同距离公式（√2·间距·尺度）');
assert(hLg.abs > hSm.abs && hLg.unit === 'm', '高差误差随点间距递增');

/* ---------- 3. 面积：0.5·周长·点间距 级，顶点数因子真实参与 ---------- */
const sq4 = [{ x: 0, y: 0, z: 0 }, { x: 2, y: 0, z: 0 }, { x: 2, y: 0, z: 2 }, { x: 0, y: 0, z: 2 }];
const aSm = M.uncertainty('area', sq4, { unitMeters: 1, pointSpacing: 0.01 });
const aLg = M.uncertainty('area', sq4, { unitMeters: 1, pointSpacing: 0.05 });
assert(near(aSm.value, 4, 1e-9) && aSm.unit === 'm²', '面积量值 4 m² 与单位 m²');
assert(near(aSm.abs, 0.5 * 8 * 0.01, 1e-9), '面积误差 = 0.5·周长(8)·点间距(0.01) = 0.04（实际 ' + aSm.abs + '）');
assert(aLg.abs > aSm.abs && near(aLg.abs / aSm.abs, 5, 1e-9), '面积误差随点间距线性递增（5×）');
const aNames = aSm.factors.map(f => f.name);
assert(aNames.indexOf('vertexCount') >= 0, '面积 factors 含 vertexCount');
/* 同周长 8 点细分多边形：顶点数变化使独立合成分量改变 */
const sq8 = [];
for (let i = 0; i < 4; i++) {
  const a = sq4[i], b = sq4[(i + 1) % 4];
  sq8.push(a, { x: (a.x + b.x) / 2, y: 0, z: (a.z + b.z) / 2 });
}
const a8 = M.uncertainty('area', sq8, { unitMeters: 1, pointSpacing: 0.01 });
const vc4 = aSm.factors.find(f => f.name === 'vertexCount').contribution;
const vc8 = a8.factors.find(f => f.name === 'vertexCount').contribution;
assert(a8.factors.find(f => f.name === 'vertexCount').note.indexOf('8 个顶点') >= 0 && vc8 < vc4,
  '顶点数 4→8 独立平方和下界按 √ 关系变化（' + vc4.toFixed(4) + ' → ' + vc8.toFixed(4) + '）');
/* 面积置信度随间距变化 */
assert(aSm.confidence === 'good' && M.uncertainty('area', sq4, { unitMeters: 1, pointSpacing: 0.1 }).confidence === 'poor',
  '面积置信度 间距0.01→good、间距0.1→poor');

/* ---------- 4. 角度：2·atan(点间距/边长) 级 ---------- */
const angPts = [{ x: 1, y: 0, z: 0 }, { x: 0, y: 0, z: 0 }, { x: 0, y: 0, z: 1 }];
const angSm = M.uncertainty('angle', angPts, { unitMeters: 1, pointSpacing: 0.01 });
const angLg = M.uncertainty('angle', angPts, { unitMeters: 1, pointSpacing: 0.05 });
const angExpect = 2 * Math.atan(0.01) * 180 / Math.PI;
assert(near(angSm.value, 90, 1e-6), '角度量值 90°');
assert(near(angSm.abs, angExpect, 1e-6), '角度误差 = 2·atan(点间距/边长) = ' + angExpect.toFixed(4) + '°（实际 ' + angSm.abs.toFixed(4) + '°）');
assert(angLg.abs > angSm.abs && angLg.unit === '°', '角度误差随点间距递增（' + angSm.abs.toFixed(3) + '° → ' + angLg.abs.toFixed(3) + '°）');
assert(angSm.confidence === 'good' && angLg.confidence === 'poor', '角度置信度 1.27%→good、6.36%→poor');

/* ---------- 5. 未标定尺度 / 格式化 ---------- */
const uNoCal = M.uncertainty('distance', [A, B], { pointSpacing: 0.01 });
assert(uNoCal.scaleCalibrated === false && uNoCal.unitMeters === 1, '未提供 unitMeters → scaleCalibrated=false，不假装米制精度');
assert(typeof uNoCal.note === 'string' && uNoCal.note.indexOf('未标定尺度') >= 0, '未标定提示：' + uNoCal.note);
assert(uNoCal.rel > 0 && isFinite(uNoCal.rel), '未标定时相对误差仍可计算（' + uNoCal.rel.toFixed(3) + '%）');
const uCal = M.uncertainty('distance', [A, B], { unitMeters: 2, pointSpacing: 0.01 });
assert(uCal.scaleCalibrated === true, '提供 unitMeters 时 scaleCalibrated=true');
const fmtGood = M.formatUncertainty(
  M.uncertainty('distance', [{ x: 0, y: 0, z: 0 }, { x: 3.2, y: 0, z: 0 }], { unitMeters: 1, pointSpacing: 0.03 }), 'distance');
assert(fmtGood.indexOf('±0.04 m') >= 0 && fmtGood.indexOf('% 良好') >= 0, '格式化：' + fmtGood);
const fmtPoor = M.formatUncertainty(
  M.uncertainty('distance', [A, B], { unitMeters: 2, pointSpacing: 0.2 }), 'distance');
assert(fmtPoor.indexOf('较差') >= 0, 'poor 徽标文本：' + fmtPoor);
const fmtNoCal = M.formatUncertainty(uNoCal, 'distance');
assert(fmtNoCal.indexOf('未标定尺度') >= 0 && fmtNoCal.indexOf('相对') >= 0, '未标定徽标文本：' + fmtNoCal);

/* ---------- 6. 重复性检查：真实 ±1px 抖动重拾取（合成点云 + 正射相机） ---------- */
const rNo = M.repeatability();
assert(rNo.ok === false && typeof rNo.reason === 'string' && rNo.reason.length > 0, '无量测/模型时重复性检查明确说明原因：' + rNo.reason);

/* 平面网格点云：0.01 场景单位 = 1px（200×200 视口、正射 ±1 场景单位） */
function gridPlane(step) {
  const pos = [];
  const n = Math.round(1 / step) + 1;
  for (let i = 0; i < n; i++) {
    for (let j = 0; j < n; j++) {
      const x = -0.5 + i * step;
      const z = -0.5 + j * step;
      pos.push(x, 0, z);
    }
  }
  return new Float32Array(pos);
}
const planePos = gridPlane(0.01);
const planeCloud = { positions: planePos, count: planePos.length / 3, matrix: null };
const topV = math.topViewMatrix();
const orthoM = math.mul(math.ortho(-1, 1, -1, 1, -10, 10), topV);
const measObj = {
  type: 'distance', unit: 'm', unitMeters: 2,
  points: [{ x: -0.4, y: 0, z: 0 }, { x: 0.4, y: 0, z: 0 }]
};
const rep = M.repeatability(measObj, { clouds: [planeCloud], mvp: orthoM, W: 200, H: 200, n: 5, pixelJitter: 1 });
assert(rep.ok === true && rep.n === 5 && rep.values.length === 5, '重复性检查完成 N=5 次重测（values 长度 5）');
if (rep.ok) {
  const allNear = rep.values.every(v => between(v, 1.5, 1.7));
  assert(allNear, '5 次重测值均在 1.6 m 附近：' + rep.values.map(v => v.toFixed(3)).join(', '));
  let mean = 0;
  for (const v of rep.values) mean += v;
  mean /= 5;
  let sq = 0;
  for (const v of rep.values) sq += (v - mean) * (v - mean);
  const std = Math.sqrt(sq / 4);
  assert(near(rep.mean, mean, 1e-12) && near(rep.std, std, 1e-12), '重复性均值/样本标准差与本测试独立计算一致（σ=' + rep.std.toFixed(5) + ' m）');
  assert(near(rep.relStd, std / Math.abs(mean) * 100, 1e-9), '重复性相对标准差 relStd 正确（' + rep.relStd.toFixed(3) + '%）');
  assert(rep.std > 0, '±1px 抖动使最近点重拾取产生非零离散（σ=' + rep.std.toFixed(5) + ' m）');
}
/* 远离点云的点位应失败并给出原因 */
const repFail = M.repeatability(
  { type: 'distance', unit: 'm', unitMeters: 1, points: [{ x: 0.9, y: 0, z: 0.9 }, { x: -0.95, y: 0, z: -0.95 }] },
  { clouds: [planeCloud], mvp: orthoM, W: 200, H: 200, n: 5, pixelJitter: 1, radiusPx: 2, maxRadiusPx: 3 }
);
assert(repFail.ok === false && typeof repFail.reason === 'string' && repFail.reason.length > 0,
  '抖动后未命中点云时返回失败原因：' + repFail.reason);

/* 面积/角度重复性同样可跑 */
const repArea = M.repeatability(
  { type: 'area', unit: 'm²', unitMeters: 1, points: [{ x: -0.4, y: 0, z: -0.4 }, { x: 0.4, y: 0, z: -0.4 }, { x: 0.4, y: 0, z: 0.4 }, { x: -0.4, y: 0, z: 0.4 }] },
  { clouds: [planeCloud], mvp: orthoM, W: 200, H: 200, n: 5, pixelJitter: 1 }
);
assert(repArea.ok === true && repArea.values.every(v => between(v, 0.55, 0.75)), '面积重复性检查可执行（均值 ' + (repArea.mean || 0).toFixed(3) + ' m²）');

/* 现有出口未破坏 */
assert(typeof M.pick === 'function' && typeof M.area === 'function' && typeof M.state === 'function' &&
  typeof zx.align === 'object' && typeof zx.section === 'object', '既有 measure/align/section 出口保持可用');

console.log('\n' + pass + ' passed, ' + fail + ' failed');
console.log(ok ? 'ALL PASS' : 'SOME FAILED');
process.exit(ok ? 0 : 1);
