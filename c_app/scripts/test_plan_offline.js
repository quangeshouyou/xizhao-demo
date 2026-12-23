/* 离线验证自动制图算法：用合成房间点云跑 planCompute / planRooms
 * 用法: node scripts/test_plan_offline.js
 */
const fs = require('fs');
const vm = require('vm');
const path = require('path');

const code = fs.readFileSync(path.join(__dirname, '..', 'ui', 'scene3d.js'), 'utf8');
const ctx = {
  window: {},
  console,
  setTimeout,
  clearTimeout,
  TextDecoder,
  Uint8Array, Float32Array, Uint32Array, Int32Array, Uint8ClampedArray, Uint16Array,
  Math, Date, isFinite, parseInt, Object, String, Array
};
vm.createContext(ctx);
vm.runInContext(code, ctx, { filename: 'scene3d.js' });
const zx = ctx.window.__XZScene3D;
if (!zx || !zx.plan) { console.error('未导出 plan 接口'); process.exit(1); }

// 归一化房间：6m(x) × 2.8m(y) × 4m(z)，按 6m 归一化 → 场景单位
const W = 6, HH = 2.8, D = 4, S = 1 / W;

function makeRoom(withDoor) {
  const pts = [];
  const push = (x, y, z) => { pts.push(x * S, y * S, z * S); };
  // 地面与顶棚
  for (let i = 0; i < 60; i++) {
    for (let j = 0; j < 40; j++) {
      const x = -W / 2 + (i + 0.5) / 60 * W;
      const z = -D / 2 + (j + 0.5) / 40 * D;
      push(x, 0, z);
      push(x, HH, z);
    }
  }
  // 四面墙（竖直面），withDoor 时前墙留 0.9m 门洞
  for (let k = 0; k < 120; k++) {
    const y = 0.02 + (k + 0.5) / 120 * (HH - 0.04);
    for (let t = 0; t < 80; t++) {
      const a = -W / 2 + (t + 0.5) / 80 * W;
      const b = -D / 2 + (t + 0.5) / 80 * D;
      push(a, y, -D / 2);
      if (!withDoor || Math.abs(a) > 0.45) push(a, y, D / 2);
      push(-W / 2, y, b);
      push(W / 2, y, b);
    }
  }
  return { pos: new Float32Array(pts), n: pts.length / 3 };
}

const dims = { x: 1, y: HH * S, z: D * S };
const world = { x: W, y: HH, z: D };

let ok = true;
const assert = (cond, msg) => { console.log((cond ? 'PASS ' : 'FAIL ') + msg); if (!cond) ok = false; };

/* ---- 封闭房间：应识别出房间、墙体、比例尺与被切掉的地面/顶棚 ---- */
const closed = makeRoom(false);
const d = zx.plan.compute(closed.pos, closed.n, dims, world, { up: 'auto', band: 'mid', res: 200 });
assert(d.up === 1, '自动识别竖轴为 Y（实际 ' + d.up + '）');
let wallCells = 0;
for (let i = 0; i < d.wall.length; i++) if (d.wall[i]) wallCells++;
assert(wallCells > 50, '识别到墙体栅格 ' + wallCells + ' 个');
assert(d.kept > 0 && d.kept < closed.n, '高度带切片保留 ' + d.kept + '/' + closed.n + ' 点');
assert(d.unitMeter === true, '推定单位为米');
assert(Math.abs(d.spanWorldA - 6) < 0.3 && Math.abs(d.spanWorldB - 4) < 0.3,
  '水平范围 ' + d.spanWorldA.toFixed(2) + ' × ' + d.spanWorldB.toFixed(2) + ' m（分位裁剪后接近 6×4）');
assert(d.roomList.length >= 1, '检出封闭房间数 ' + d.roomList.length);
if (d.roomList.length) {
  const area = d.roomList[0].cells * d.cellWorld * d.cellWorld;
  assert(area > 12 && area < 30, '主房间面积 ' + area.toFixed(1) + ' ㎡（应接近 24）');
}
const d2 = zx.plan.compute(closed.pos, closed.n, dims, world, { up: 'auto', band: 'mid', res: 160 });
assert(d2.up === 1 && d2.roomList.length >= 1, '标准精度下仍检出房间 ' + d2.roomList.length);

/* ---- 带门洞：允许房间连通域泄漏，但不得报错，墙体仍应可绘 ---- */
const open = makeRoom(true);
const dOpen = zx.plan.compute(open.pos, open.n, dims, world, { up: 'auto', band: 'mid', res: 200 });
let wall2 = 0;
for (let i = 0; i < dOpen.wall.length; i++) if (dOpen.wall[i]) wall2++;
assert(wall2 > 50, '门洞场景墙体栅格 ' + wall2 + ' 个（允许房间数为 ' + dOpen.roomList.length + '）');

/* ---- 手动竖轴 Z：切换投影平面不报错 ---- */
const dz = zx.plan.compute(closed.pos, closed.n, dims, world, { up: 2, band: 'full', res: 120 });
assert(dz.up === 2 && dz.GA > 0 && dz.GB > 0, '手动竖轴 Z 正常生成栅格 ' + dz.GA + '×' + dz.GB);

console.log(ok ? '\nALL PASS' : '\nSOME FAILED');
process.exit(ok ? 0 : 1);
