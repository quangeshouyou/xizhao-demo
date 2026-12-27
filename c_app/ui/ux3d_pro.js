/* 犀照 · 现场3D 体验增强层（ux3d_pro）
 * 独立于 scene3d.js 业务逻辑：书签/预设视角/自动巡游/小地图与朝向/图层与画质/性能面板/
 * 分屏对比/加载进度与错误恢复/快捷键帮助/可解释来源徽标/大字与无障碍。
 * 依赖：window.__XZScene3D（scene3d.js 先加载），仅通过公开 API 与 DOM 交互。
 */
(function () {
  'use strict';
  if (typeof document === 'undefined') return;

  function s3() { return (typeof window !== 'undefined') ? window.__XZScene3D : null; }
  function $(id) { return document.getElementById(id); }
  function mk(tag, cls, html) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (html !== undefined) e.innerHTML = html;
    return e;
  }
  function clamp(v, a, b) { return v < a ? a : (v > b ? b : v); }
  function pad2(n) { return n < 10 ? '0' + n : '' + n; }
  function deg360(rad) { var d = (rad * 180 / Math.PI) % 360; if (d < 0) d += 360; return Math.round(d); }

  var S = {
    inited: false, mounted: false,
    panel: '', minimapOn: true, helpOpen: false,
    fly: null, tour: null, bench: null,
    bmCache: [],
    load: { watching: false, stage: -1, t0: 0, iv: 0, err: '' },
    tipObserver: null, statusObserver: null, chatObserver: null
  };

  /* ======================= 视角书签 ======================= */
  function bmKey() {
    var A = s3();
    var st = (A && A.innov && A.innov.state) ? A.innov.state() : {};
    var cid = st.caseId || 'default';
    var mid = (A && A.innov && A.innov.modelId) ? (A.innov.modelId() || '') : '';
    return 'xz_s3_bookmarks_v1:' + cid + ':' + (mid || 'default');
  }
  function bmLoad() {
    try {
      var arr = JSON.parse(localStorage.getItem(bmKey()) || '[]');
      if (!Array.isArray(arr)) return [];
      return arr.filter(function (b) { return b && isFinite(+b.yaw) && isFinite(+b.pitch) && isFinite(+b.dist); });
    } catch (e) { return []; }
  }
  function bmStore(list) {
    try { localStorage.setItem(bmKey(), JSON.stringify(list)); } catch (e) {}
  }
  function bmSave(name) {
    var A = s3(); if (!A || !A.camera) return null;
    var c = A.camera.get();
    var list = bmLoad();
    var nm = String(name || '').trim() || ('视角 ' + (list.length + 1));
    var b = {
      id: 'bm' + Date.now().toString(36) + Math.floor(Math.random() * 1e4).toString(36),
      name: nm.slice(0, 24), yaw: +c.yaw, pitch: +c.pitch, dist: +c.dist,
      panX: +c.panX || 0, panY: +c.panY || 0, at: Date.now()
    };
    list.push(b);
    if (list.length > 24) list = list.slice(list.length - 24);
    bmStore(list);
    renderBookmarkPanel();
    return b;
  }
  function bmRemove(id) {
    var list = bmLoad().filter(function (b) { return b.id !== id; });
    bmStore(list); renderBookmarkPanel(); return list.length;
  }

  /* ======================= 相机飞行（easeInOutCubic） ======================= */
  function stopFly() {
    if (S.fly && S.fly.raf && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(S.fly.raf);
    S.fly = null;
  }
  function flyTo(target, ms) {
    var A = s3(); if (!A || !A.camera || !target) return null;
    var from = A.camera.get();
    var to = {
      yaw: target.yaw !== undefined ? +target.yaw : from.yaw,
      pitch: target.pitch !== undefined ? +target.pitch : from.pitch,
      dist: target.dist !== undefined ? +target.dist : from.dist,
      panX: target.panX !== undefined ? +target.panX : (target.panx !== undefined ? +target.panx : from.panX),
      panY: target.panY !== undefined ? +target.panY : (target.pany !== undefined ? +target.pany : from.panY)
    };
    var dy = to.yaw - from.yaw;
    while (dy > Math.PI) dy -= Math.PI * 2;
    while (dy < -Math.PI) dy += Math.PI * 2;
    to.yaw = from.yaw + dy;
    var dur = Math.max(1, ms === undefined ? 680 : +ms);
    stopFly();
    if (dur <= 1 || typeof requestAnimationFrame !== 'function') { A.camera.set(to); return to; }
    var t0 = performance.now();
    S.fly = { raf: 0 };
    function step() {
      var k = clamp((performance.now() - t0) / dur, 0, 1);
      var e = k < 0.5 ? 4 * k * k * k : 1 - Math.pow(-2 * k + 2, 3) / 2;
      A.camera.set({
        yaw: from.yaw + (to.yaw - from.yaw) * e,
        pitch: from.pitch + (to.pitch - from.pitch) * e,
        dist: from.dist + (to.dist - from.dist) * e,
        panX: from.panX + (to.panX - from.panX) * e,
        panY: from.panY + (to.panY - from.panY) * e
      });
      if (k < 1) S.fly.raf = requestAnimationFrame(step); else S.fly = null;
    }
    S.fly.raf = requestAnimationFrame(step);
    return to;
  }

  function presets() {
    return [
      { id: 'home',  name: '全景', cam: { yaw: 0.6,  pitch: -0.45, dist: 1.9, panX: 0, panY: 0 } },
      { id: 'top',   name: '俯视', cam: { yaw: 0,    pitch: -1.45, dist: 2.6, panX: 0, panY: 0 } },
      { id: 'front', name: '正面', cam: { yaw: 0,    pitch: -0.18, dist: 1.8, panX: 0, panY: 0 } },
      { id: 'right', name: '右侧', cam: { yaw: 1.57, pitch: -0.25, dist: 1.9, panX: 0, panY: 0 } },
      { id: 'back',  name: '背面', cam: { yaw: 3.14, pitch: -0.30, dist: 1.9, panX: 0, panY: 0 } },
      { id: 'left',  name: '左侧', cam: { yaw: -1.57, pitch: -0.25, dist: 1.9, panX: 0, panY: 0 } }
    ];
  }

  /* ======================= 自动巡游 ======================= */
  function tourBuild() {
    var wps = presets().map(function (p) { return { name: p.name, cam: p.cam, dur: 2300 }; });
    var bms = bmLoad();
    bms.slice(-6).forEach(function (b) {
      wps.push({ name: b.name, cam: { yaw: b.yaw, pitch: b.pitch, dist: b.dist, panX: b.panX || 0, panY: b.panY || 0 }, dur: 2500 });
    });
    return wps;
  }
  function tourState() {
    var t = S.tour;
    if (!t || !t.on) return { on: false };
    return { on: true, paused: t.paused, idx: t.idx, total: t.wps.length, elapsed: Math.round(t.elapsed || 0), dur: t.wps[t.idx] ? t.wps[t.idx].dur : 0, speed: t.speed, loop: t.loop, name: t.wps[t.idx] ? t.wps[t.idx].name : '' };
  }
  function tourUpdateBar() {
    var bar = $('uzTourBar'); if (!bar) return;
    var t = S.tour;
    if (!t || !t.on) { bar.classList.remove('show'); return; }
    var wp = t.wps[t.idx];
    var k = wp ? clamp((t.elapsed || 0) / wp.dur, 0, 1) : 0;
    var pb = $('uzTProg'); if (pb) pb.textContent = (t.idx + 1) + '/' + t.wps.length + ' · ' + (wp ? wp.name : '');
    var fi = $('uzTBarFill'); if (fi) fi.style.width = Math.round(((t.idx + k) / t.wps.length) * 100) + '%';
    var btn = $('uzTourPlay'); if (btn) btn.textContent = t.paused ? '继续' : '暂停';
  }
  function tourStop() {
    var t = S.tour;
    if (t && t.raf && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(t.raf);
    S.tour = null;
    var b = $('uzTour'); if (b) b.classList.remove('on');
    var bar = $('uzTourBar'); if (bar) bar.classList.remove('show');
  }
  function tourTick() {
    var t = S.tour; if (!t || !t.on) return;
    var A = s3(); if (!A || !A.camera) { tourStop(); return; }
    var now = performance.now();
    if (!t.last) t.last = now;
    var dt = Math.min(100, now - t.last); t.last = now;
    if (!t.paused) t.elapsed += dt * t.speed;
    if (!t.wps.length) { tourStop(); return; }
    var wp = t.wps[t.idx];
    if (!t.from) t.from = A.camera.get();
    var k = clamp(t.elapsed / wp.dur, 0, 1);
    var e = k < 0.5 ? 2 * k * k : 1 - Math.pow(-2 * k + 2, 2) / 2;
    var f = t.from, to = wp.cam;
    var dy = to.yaw - f.yaw;
    while (dy > Math.PI) dy -= Math.PI * 2;
    while (dy < -Math.PI) dy += Math.PI * 2;
    A.camera.set({
      yaw: f.yaw + dy * e,
      pitch: f.pitch + ((to.pitch !== undefined ? to.pitch : f.pitch) - f.pitch) * e,
      dist: f.dist + ((to.dist !== undefined ? to.dist : f.dist) - f.dist) * e,
      panX: f.panX + ((to.panX !== undefined ? to.panX : f.panX) - f.panX) * e,
      panY: f.panY + ((to.panY !== undefined ? to.panY : f.panY) - f.panY) * e
    });
    tourUpdateBar();
    if (t.elapsed >= wp.dur) {
      t.idx++;
      if (t.idx >= t.wps.length) { if (t.loop) t.idx = 0; else { var last = wp; tourStop(); return; } }
      t.elapsed = 0; t.from = null;
    }
    t.raf = requestAnimationFrame(tourTick);
  }
  function tourStart(wps) {
    if (S.tour && S.tour.on) { var b0 = $('uzTour'); if (b0) b0.classList.add('on'); return tourState(); }
    stopFly();
    var list = (Array.isArray(wps) && wps.length) ? wps : tourBuild();
    if (!list.length) return null;
    S.tour = { on: true, paused: false, idx: 0, elapsed: 0, from: null, last: 0, dur: 0, wps: list, raf: 0, loop: false, speed: 1 };
    var b = $('uzTour'); if (b) b.classList.add('on');
    var bar = $('uzTourBar'); if (bar) bar.classList.add('show');
    tourUpdateBar();
    S.tour.raf = requestAnimationFrame(tourTick);
    return tourState();
  }
  function tourToggle() {
    var t = S.tour;
    if (t && t.on) { tourStop(); return null; }
    return tourStart();
  }
  function tourPlayPause() {
    var t = S.tour; if (!t || !t.on) return null;
    t.paused = !t.paused; t.last = 0; tourUpdateBar(); return tourState();
  }
  function tourJump(dir) {
    var t = S.tour; if (!t || !t.on) return null;
    t.idx = (t.idx + dir + t.wps.length) % t.wps.length; t.elapsed = 0; t.from = null; t.last = 0; tourUpdateBar(); return tourState();
  }
  function tourSetSpeed(sp) {
    var t = S.tour; if (!t || !t.on) return 1;
    t.speed = (sp === 0.5 || sp === 2) ? sp : 1;
    var sel = $('uzTSpeed'); if (sel) sel.value = String(t.speed);
    return t.speed;
  }
  function tourSetLoop(v) {
    var t = S.tour; if (!t || !t.on) return false;
    t.loop = !!v; return t.loop;
  }

  /* ======================= 小地图 / 朝向 ======================= */
  var mini = { cv: null, ctx: null, on: true };
  function drawMinimap() {
    var cv = mini.cv; if (!cv || !cv.getContext) return;
    var A = s3(); if (!A) return;
    var ctx = cv.getContext('2d');
    var W = cv.width, H = cv.height;
    ctx.clearRect(0, 0, W, H);
    var cx = W / 2, cy = H / 2, R = Math.min(W, H) / 2 - 18;
    var st = A.innov.state();
    var cam = A.camera.get();
    var fx = -Math.sin(cam.yaw), fz = -Math.cos(cam.yaw);
    // 玻璃底 + 方位环
    ctx.save();
    ctx.strokeStyle = 'rgba(255,255,255,.22)'; ctx.lineWidth = 1.5;
    ctx.beginPath(); ctx.arc(cx, cy, R, 0, Math.PI * 2); ctx.stroke();
    ctx.strokeStyle = 'rgba(255,255,255,.12)';
    for (var i = 0; i < 16; i++) {
      var a = i / 16 * Math.PI * 2;
      var r0 = (i % 4 === 0) ? R - 7 : R - 3.5;
      ctx.beginPath(); ctx.moveTo(cx + Math.cos(a) * r0, cy + Math.sin(a) * r0); ctx.lineTo(cx + Math.cos(a) * R, cy + Math.sin(a) * R); ctx.stroke();
    }
    // 模型包络框（归一化 x,z ∈ [-0.5,0.5]）
    var sc = R * 1.55;
    ctx.strokeStyle = 'rgba(143,211,255,.35)';
    ctx.setLineDash([4, 4]);
    ctx.strokeRect(cx - sc * 0.5, cy - sc * 0.5, sc, sc);
    ctx.setLineDash([]);
    // 标注点
    if (layersState().ann && st.hasModel) {
      var anns = (A.innov.annotations ? A.innov.annotations() : []) || [];
      for (var ai = 0; ai < anns.length; ai++) {
        var an = anns[ai]; if (!an) continue;
        var ax = Number(an.x), az = Number(an.z);
        if (!isFinite(ax)) ax = 0.5; if (!isFinite(az)) az = 0.5;
        var px = cx + (ax - 0.5) * sc, py = cy + (az - 0.5) * sc;
        ctx.fillStyle = (ai === st.selectedAnn) ? '#ff3d8b' : 'rgba(255,196,78,.92)';
        ctx.beginPath(); ctx.arc(px, py, ai === st.selectedAnn ? 4 : 2.6, 0, Math.PI * 2); ctx.fill();
      }
    }
    // 相机视野扇区
    var camR = R * 0.86 * Math.cos(clamp(Math.abs(cam.pitch), 0, 1.45));
    var camX = cx + Math.sin(cam.yaw) * camR;
    var camY = cy + Math.cos(cam.yaw) * camR;
    var toC = Math.atan2(cy - camY, cx - camX);
    var half = 0.46;
    var grad = ctx.createRadialGradient(camX, camY, 2, camX, camY, R * 1.4);
    grad.addColorStop(0, 'rgba(124,92,255,.5)'); grad.addColorStop(1, 'rgba(124,92,255,0)');
    ctx.fillStyle = grad;
    ctx.beginPath(); ctx.moveTo(camX, camY);
    ctx.arc(camX, camY, R * 1.4, toC - half, toC + half); ctx.closePath(); ctx.fill();
    // 相机点
    ctx.fillStyle = '#42c6ff'; ctx.strokeStyle = '#0e1424'; ctx.lineWidth = 2;
    ctx.beginPath(); ctx.arc(camX, camY, 4.5, 0, Math.PI * 2); ctx.fill(); ctx.stroke();
    // 指北针 N（上方 = -Z）
    ctx.fillStyle = '#ff7fb2'; ctx.font = '600 15px system-ui,-apple-system,sans-serif';
    ctx.textAlign = 'center'; ctx.textBaseline = 'middle';
    ctx.beginPath(); ctx.moveTo(cx, cy - R - 12); ctx.lineTo(cx - 5, cy - R - 2); ctx.lineTo(cx + 5, cy - R - 2); ctx.closePath(); ctx.fill();
    ctx.fillText('N', cx, cy - R - 22);
    // 方位读数（yaw=0 面向北/-Z）
    var heading = deg360(cam.yaw + Math.PI);
    ctx.fillStyle = 'rgba(230,236,248,.9)'; ctx.font = '600 13px system-ui,-apple-system,sans-serif';
    ctx.fillText('方位 ' + ('00' + heading).slice(-3) + '°', cx, cy + R - 12);
    ctx.fillStyle = 'rgba(159,176,204,.9)'; ctx.font = '11px system-ui,-apple-system,sans-serif';
    ctx.fillText(st.hasModel ? ('标注 ' + ((A.innov.annotations ? A.innov.annotations().length : 0))) : '未加载模型', cx, cy + R + 1);
    ctx.restore();
  }
  function setMinimap(on) {
    mini.on = !!on; S.minimapOn = !!on;
    if (mini.cv) mini.cv.classList.toggle('off', !mini.on);
    return mini.on;
  }

  /* ======================= 面板 / 图层 / 性能 ======================= */
  function layersState() {
    var A = s3();
    try { return A.render.state().layers || {}; } catch (e) { return { ann: true, dyn: true, fp: true, person: true }; }
  }
  function renderState() {
    var A = s3();
    try { return A.render.state(); } catch (e) { return null; }
  }

  function renderBookmarkPanel() {
    var box = $('uzBmPanel'); if (!box) return;
    var list = bmLoad(); S.bmCache = list;
    var html = '<h4><span>视角书签</span><button class="uz-x" data-close="1" aria-label="关闭">×</button></h4>' +
      '<div class="uz-sub">预设视角（点击平滑飞行）</div><div class="uz-rowline" id="uzPresetRow" style="flex-wrap:wrap;gap:4px">' +
      presets().map(function (p) { return '<button class="uz-small" data-preset="' + p.id + '">' + p.name + '</button>'; }).join('') +
      '</div><div class="uz-sub" style="margin-top:9px">保存当前视角（按案件/模型本地留存）</div>' +
      '<div class="uz-rowline"><input type="text" id="uzBmName" maxlength="24" placeholder="名称（可空，如：门口朝向）"><button class="uz-small" id="uzBmSave">保存</button></div>' +
      '<div class="uz-bm-list" id="uzBmList">';
    if (!list.length) html += '<div class="uz-empty">暂无书签：调整到满意角度后点「保存」。</div>';
    else {
      list.forEach(function (b) {
        html += '<div class="uz-bm" data-id="' + escapeHtml(b.id) + '"><b title="点击飞往">' + escapeHtml(b.name) + '</b><em>' + deg360(b.yaw + Math.PI) + '°</em>' +
          '<button class="uz-small" data-act="fly">飞往</button><button class="uz-small danger" data-act="del" aria-label="删除书签">删</button></div>';
      });
    }
    html += '</div>';
    box.innerHTML = html;
  }
  function escapeHtml(s) {
    return String(s == null ? '' : s).replace(/[&<>"']/g, function (c) {
      return ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' })[c];
    });
  }
  function renderLayerPanel() {
    var box = $('uzLayerPanel'); if (!box) return;
    var rs = renderState() || {};
    var ly = rs.layers || {};
    var tier = rs.tier || 'high';
    function chk(id, on, label, note) {
      return '<label class="uz-chk"><input type="checkbox" data-layer="' + id + '"' + (on ? ' checked' : '') + '><span>' + label + '</span><small>' + (note || '') + '</small></label>';
    }
    var shNote = rs.hasSH1 ? '模型含 SH1' : '模型 SH0';
    box.innerHTML = '<h4><span>图层与渲染</span><button class="uz-x" data-close="1" aria-label="关闭">×</button></h4>' +
      '<div class="uz-sub">画质档（高清/标准含抗锯齿与 SH1，流畅为点云）</div>' +
      '<div class="uz-seg" id="uzTierSeg">' +
        '<button data-tier="high"' + (tier === 'high' ? ' class="on"' : '') + '>高清</button>' +
        '<button data-tier="balanced"' + (tier === 'balanced' ? ' class="on"' : '') + '>标准</button>' +
        '<button data-tier="fast"' + (tier === 'fast' ? ' class="on"' : '') + '>流畅</button>' +
      '</div>' +
      '<div class="uz-sub">显示图层</div>' +
      chk('ann', ly.ann !== false, '现场标注', '') +
      chk('dyn', ly.dyn !== false, '动态还原', '') +
      chk('fp', ly.fp !== false, '户型白模', '') +
      chk('person', ly.person !== false, '嫌疑人再现', '') +
      '<div class="uz-sub" style="margin-top:8px">渲染选项</div>' +
      chk('aa', rs.aa !== false, '抗锯齿（Mip-Splatting 风格）', rs.aa ? '0.3+补偿' : '关') +
      chk('sh', rs.sh !== false, 'SH1 视角相关颜色', shNote) +
      chk('adaptive', rs.adaptiveRes !== false, '交互期自适应分辨率', rs.adaptiveRes ? '拖动 0.7x' : '关') +
      chk('compare', !!rs.compare, '分屏对比（左 3DGS / 右 点云）', '') +
      '<div class="uz-provenance"><b>说明：</b>SH1 仅在 PLY 含 f_rest_0..8 时自动启用；抗锯齿关闭时保持原 0.5 低通，确保与既有 SH0 训练一致。</div>';
  }
  function renderPerfPanel() {
    var box = $('uzPerfPanel'); if (!box) return;
    var rs = renderState() || {};
    box.innerHTML = '<h4><span>渲染性能</span><button class="uz-x" data-close="1" aria-label="关闭">×</button></h4>' +
      '<div class="uz-sub">实时指标（交互/巡游时刷新）</div>' +
      '<div class="uz-perf-grid">' +
        '<div class="uz-perf-cell"><span>FPS（交互）</span><b id="uzPFps">—</b></div>' +
        '<div class="uz-perf-cell"><span>绘制耗时</span><b id="uzPDraw">—</b></div>' +
        '<div class="uz-perf-cell"><span>深度排序</span><b id="uzPSort">—</b></div>' +
        '<div class="uz-perf-cell"><span>高斯/点数</span><b id="uzPPts">—</b></div>' +
        '<div class="uz-perf-cell"><span>画布像素</span><b id="uzPRes">—</b></div>' +
        '<div class="uz-perf-cell"><span>有效像素比</span><b id="uzPDpr">—</b></div>' +
        '<div class="uz-perf-cell"><span>画质档</span><b id="uzPTier">—</b></div>' +
        '<div class="uz-perf-cell"><span>SH1 视角高光</span><b id="uzPSh">—</b></div>' +
      '</div>' +
      '<div class="uz-rowline" style="margin-top:9px"><button class="uz-small" id="uzBench" style="flex:1">测帧率（2.5 秒环绕）</button></div>' +
      '<div class="uz-provenance" id="uzBenchOut"><b>基准：</b>点击后在当前画质档下自动环绕 2.5 秒，统计真实绘制帧率。</div>';
    updatePerfFields();
  }
  function updatePerfFields() {
    if (S.panel !== 'perf') return;
    var rs = renderState(); if (!rs) return;
    function set(id, txt) { var e = $(id); if (e) e.textContent = txt; }
    var fpsEl = $('uzPFps');
    set('uzPFps', rs.fps ? (rs.fps + ' fps') : '空闲（无重绘）');
    if (fpsEl) fpsEl.className = rs.fps >= 50 ? 'ok' : (rs.fps >= 25 ? 'warn' : '');
    set('uzPDraw', (Math.round((rs.drawMs || 0) * 10) / 10) + ' ms');
    set('uzPSort', (Math.round((rs.sortMs || 0) * 10) / 10) + ' ms');
    set('uzPPts', (rs.points || 0).toLocaleString());
    set('uzPRes', rs.canvas ? (rs.canvas[0] + '×' + rs.canvas[1]) : '—');
    set('uzPDpr', rs.dpr ? (Math.round(rs.dpr * 100) / 100) + 'x' : '—');
    set('uzPTier', rs.name + (rs.quality === 'point' ? '（点云）' : '（泼溅）'));
    var shEl = $('uzPSh'); if (shEl) { shEl.textContent = rs.shActive ? '启用' : (rs.hasSH1 ? '已关闭' : '无 SH1（SH0）'); shEl.className = rs.shActive ? 'ok' : ''; }
  }
  /* 基准：用相机环绕驱动真实连续重绘，统计 draw 帧率 */
  function benchRun(ms) {
    stopFly();
    var A = s3(); if (!A || !A.camera) return null;
    if (S.bench && S.bench.raf) cancelAnimationFrame(S.bench.raf);
    var dur = ms || 2500;
    var c0 = A.camera.get();
    var f0 = (A.debug ? A.debug().frames : 0) || 0;
    var t0 = performance.now();
    var out = $('uzBenchOut');
    if (out) out.innerHTML = '<b>基准：</b>正在环绕测量…';
    var btn = $('uzBench'); if (btn) btn.disabled = true;
    S.bench = { raf: 0, fps: 0 };
    function step() {
      var now = performance.now();
      var k = clamp((now - t0) / dur, 0, 1);
      A.camera.set({ yaw: c0.yaw + k * Math.PI * 2, pitch: c0.pitch, dist: c0.dist, panX: c0.panX, panY: c0.panY });
      if (k < 1) { S.bench.raf = requestAnimationFrame(step); return; }
      var f1 = (A.debug ? A.debug().frames : 0) || 0;
      var secs = (performance.now() - t0) / 1000;
      var fps = Math.round((f1 - f0) / Math.max(0.001, secs));
      var rs = renderState() || {};
      S.bench = null;
      if (btn) btn.disabled = false;
      if (out) out.innerHTML = '<b>基准结果：</b>' + rs.name + '（' + (rs.quality === 'point' ? '点云' : '泼溅') + '）约 <b>' + fps + ' fps</b> · ' +
        (f1 - f0) + ' 帧 / ' + (Math.round(secs * 10) / 10) + 's · 末帧绘制 ' + (Math.round((rs.drawMs || 0) * 10) / 10) + ' ms';
      S.benchResult = { fps: fps, frames: f1 - f0, secs: secs, tier: rs.tier, drawMs: rs.drawMs, sortMs: rs.sortMs, canvas: rs.canvas };
      updatePerfFields();
    }
    S.bench.raf = requestAnimationFrame(step);
    return true;
  }

  function openPanel(name) {
    if (!name || S.panel === name) name = (S.panel === name) ? '' : name;
    if (S.panel === name && name) name = '';
    S.panel = name || '';
    ['bm', 'layer', 'perf'].forEach(function (p) {
      var e = $('uz' + (p === 'bm' ? 'Bm' : p === 'layer' ? 'Layer' : 'Perf') + 'Panel');
      if (e) e.classList.toggle('open', S.panel === p);
    });
    var bmB = $('uzBookmark'); if (bmB) bmB.classList.toggle('on', S.panel === 'bm');
    var lyB = $('uzLayers'); if (lyB) lyB.classList.toggle('on', S.panel === 'layer');
    var pfB = $('uzPerf'); if (pfB) pfB.classList.toggle('on', S.panel === 'perf');
    if (S.panel === 'bm') renderBookmarkPanel();
    if (S.panel === 'layer') renderLayerPanel();
    if (S.panel === 'perf') renderPerfPanel();
    return S.panel;
  }

  function setCompare(on) {
    var A = s3(); if (!A || !A.render) return false;
    var v = A.render.setCompare(!!on);
    var b = $('uzCompare'); if (b) b.classList.toggle('on', !!v);
    var tags = $('uzCompareTags'); if (tags) tags.classList.toggle('show', !!v);
    if (v) { // 分屏需处于泼溅档
      var rs = renderState();
      if (rs && rs.quality !== 'splat') A.render.setTier('high');
    }
    renderLayerPanel();
    return v;
  }

  /* ======================= 帮助浮层 ======================= */
  function helpItems() {
    return [
      ['Ctrl / ⌘ + K', '打开全局命令面板（导航/案件/工具）'],
      ['B', '视角书签面板'],
      ['T', '自动巡游 开/停'],
      ['C', '分屏对比（3DGS 泼溅 / 点云）'],
      ['L', '图层与渲染面板'],
      ['P', '性能面板'],
      ['1 / 2 / 3', '画质档：高清 / 标准 / 流畅'],
      ['R', '视角复位'],
      ['M', '小地图显示/隐藏'],
      ['H 或 ?', '打开/关闭本帮助'],
      ['Esc', '关闭面板/帮助/巡游（再按退出3D）'],
      ['双击画布', '快速复位视角'],
      ['右键 / Shift 拖动', '平移视角'],
      ['滚轮', '无级缩放']
    ];
  }
  function toggleHelp(force) {
    S.helpOpen = force !== undefined ? !!force : !S.helpOpen;
    var box = $('uzHelp'); if (!box) return S.helpOpen;
    if (S.helpOpen) {
      var grid = $('uzHelpGrid');
      if (grid) grid.innerHTML = helpItems().map(function (it) {
        return '<div class="uz-kv"><span>' + it[1] + '</span><kbd>' + it[0] + '</kbd></div>';
      }).join('');
    }
    box.classList.toggle('show', S.helpOpen);
    return S.helpOpen;
  }

  /* ======================= 加载进度 / 错误恢复 ======================= */
  function loadShow(stage, text, err) {
    var box = $('uzLoad'); if (!box) return;
    box.classList.add('show');
    var card = $('uzLoadCard'); if (!card) return;
    card.innerHTML = err
      ? '<b><span style="color:#a32857">加载失败</span></b>' +
        '<div class="uz-load-err" id="uzLoadText">' + escapeHtml(err) + '</div>' +
        '<div class="uz-load-sub">模型仍保留在服务端，可重试或检查后端(8766)后重试。</div>' +
        '<div class="uz-load-actions"><button class="pri" id="uzLoadRetry">重试加载</button><button id="uzLoadClose">关闭</button></div>'
      : '<b><span class="uz-spin"></span>正在加载现场三维模型</b>' +
        '<div class="uz-load-steps" id="uzLoadSteps"><i></i><i></i><i></i></div>' +
        '<div class="uz-load-text" id="uzLoadText">' + escapeHtml(text || '') + '</div>' +
        '<div class="uz-load-sub" id="uzLoadSub">已用时 0.0s · 大模型文件解析可能需要数秒</div>';
    var stepsEl = $('uzLoadSteps');
    if (stepsEl) {
      var cells = stepsEl.children;
      for (var i = 0; i < cells.length; i++) { cells[i].className = i < stage ? 'done' : (i === stage ? 'on' : ''); }
    }
    var rb = $('uzLoadRetry'); if (rb) rb.onclick = function () { hideLoad(); var rel = $('s3Reload'); if (rel) rel.click(); };
    var cb = $('uzLoadClose'); if (cb) cb.onclick = hideLoad;
  }
  function hideLoad() {
    var box = $('uzLoad'); if (box) box.classList.remove('show');
    if (S.load.iv) { clearInterval(S.load.iv); S.load.iv = 0; }
    S.load.stage = -1; S.load.err = '';
  }
  function loadElapsed() {
    var sub = $('uzLoadSub'); if (!sub || !S.load.t0) return;
    sub.textContent = '已用时 ' + ((performance.now() - S.load.t0) / 1000).toFixed(1) + 's · 大模型文件解析可能需要数秒';
  }
  function syncStatusText(text) {
    text = String(text || '').trim();
    var box = $('uzLoad'); if (!box) return;
    if (!text || text.indexOf('智能建议') >= 0) {
      // 模型就绪或状态清空：若 overlay 仍在加载态则收起
      if (box.classList.contains('show') && !S.load.err) {
        var A = s3();
        var has = A && A.innov && A.innov.state ? A.innov.state().hasModel : false;
        if (has || !text) hideLoad();
      }
      return;
    }
    if (/失败|错误|超时/.test(text) && /点云|模型|PLY|后端|连接/.test(text)) {
      S.load.err = text;
      if (!S.load.t0) S.load.t0 = performance.now();
      loadShow(2, '', text);
      if (!S.load.iv) S.load.iv = setInterval(loadElapsed, 250);
      return;
    }
    if (/正在下载/.test(text)) { if (S.load.stage < 0) S.load.t0 = performance.now(); S.load.stage = 0; loadShow(0, text); }
    else if (/正在解码|正在解析/.test(text)) { if (S.load.stage < 0) S.load.t0 = performance.now(); S.load.stage = 1; loadShow(1, text); }
    else if (/正在加载模型列表|正在连接后端/.test(text)) { if (S.load.stage < 0) S.load.t0 = performance.now(); S.load.stage = 1; loadShow(1, text); }
    if (S.load.stage >= 0 && !S.load.iv) S.load.iv = setInterval(loadElapsed, 250);
  }

  /* ======================= 可解释：建议来源徽标 + AI 回复元信息 ======================= */
  function decorateTip() {
    var tip = $('s3Tip'); if (!tip || !tip.classList.contains('show')) return;
    if (tip.querySelector('.uz-src-badge')) return;
    var txt = tip.textContent || '';
    var b = mk('span', 'uz-src-badge', '智能建议 · 来源可查');
    b.title = '来源：本机 /agent/assist/context（大模型生成或规则兜底）。建议仅供参考，请结合现场与证据核实；操作记录写入审计链。';
    tip.insertBefore(b, tip.firstChild);
  }
  function decorateChat() {
    var scroll = $('chatScroll'); if (!scroll) return;
    var msgs = scroll.querySelectorAll('.msg.ai');
    for (var i = 0; i < msgs.length; i++) {
      var m = msgs[i];
      if (m.querySelector('.uz-ai-meta')) continue;
      var bubble = m.querySelector('.bubble');
      if (!bubble) continue;
      var text = bubble.textContent || '';
      var cites = (text.match(/【[^】]{1,40}】/g) || []).length;
      var meta = mk('div', 'uz-ai-meta');
      meta.innerHTML = '<span class="uz-ai-tag">AI 生成</span>' +
        '<span class="uz-ai-note">' + (cites ? ('引用来源提示 ' + cites + ' 处 · ') : '') + '请结合证据与原文核对</span>' +
        '<button type="button" class="uz-ai-link">审计留痕</button>';
      meta.title = 'AI 输出由本机模型/工具生成；工具调用与写操作审批均记录在审计链，可点击「审计留痕」查看。';
      meta.querySelector('.uz-ai-link').onclick = function () {
        try { if (typeof window.xzNavMod === 'function') window.xzNavMod('审计'); } catch (e) {}
      };
      m.appendChild(meta);
    }
  }

  /* ======================= 注入 DOM ======================= */
  function mount() {
    if (S.mounted) return true;
    var view = $('s3View');
    if (!view || !s3()) return false;
    S.mounted = true;

    // 左上工具条
    var tools = mk('div', 'uz-tools');
    tools.id = 'uzTools';
    tools.innerHTML =
      '<div class="uz-row" role="toolbar" aria-label="现场3D视图工具">' +
        '<button class="uz-btn" id="uzBookmark" title="视角书签与预设视角 (B)"><span class="uz-dot"></span>书签</button>' +
        '<button class="uz-btn" id="uzTour" title="自动巡游：预设视角+书签平滑路径 (T)">▶ 巡游</button>' +
        '<button class="uz-btn" id="uzCompare" title="分屏对比：左 3DGS 泼溅 / 右 点云 (C)">◫ 对比</button>' +
        '<button class="uz-btn" id="uzLayers" title="图层与渲染设置 (L)">▤ 图层</button>' +
        '<button class="uz-btn" id="uzPerf" title="渲染性能面板 (P)">◔ 性能</button>' +
        '<button class="uz-btn" id="uzHelpBtn" title="快捷键与操作帮助 (H / ?)">?</button>' +
      '</div>' +
      '<div class="uz-panel" id="uzBmPanel" role="dialog" aria-label="视角书签"></div>' +
      '<div class="uz-panel" id="uzLayerPanel" role="dialog" aria-label="图层与渲染"></div>' +
      '<div class="uz-panel" id="uzPerfPanel" role="dialog" aria-label="渲染性能"></div>';
    view.appendChild(tools);

    // 分屏对比标签
    var ctags = mk('div', 'uz-compare-tags', '<span class="l">3DGS 泼溅（高清）</span><span class="r">点云（流畅）</span>');
    ctags.id = 'uzCompareTags';
    view.appendChild(ctags);

    // 小地图
    var cv = mk('canvas', 'uz-minimap');
    cv.id = 'uzMiniMap';
    cv.width = 220; cv.height = 220;
    cv.setAttribute('aria-label', '现场俯视小地图与朝向');
    view.appendChild(cv);
    mini.cv = cv;

    // 巡游控制条
    var tb = mk('div', 'uz-tourbar');
    tb.id = 'uzTourBar';
    tb.innerHTML = '<button class="uz-btn" id="uzTPrev" title="上一视角">‹</button>' +
      '<button class="uz-btn" id="uzTourPlay" title="暂停/继续">暂停</button>' +
      '<button class="uz-btn" id="uzTNext" title="下一视角">›</button>' +
      '<span class="uz-tprog" id="uzTProg">1/1</span>' +
      '<div class="uz-tbar"><i id="uzTBarFill"></i></div>' +
      '<select id="uzTSpeed" aria-label="巡游速度" style="height:26px;border-radius:7px;border:1px solid rgba(255,255,255,.18);background:rgba(255,255,255,.08);color:#fff;font-size:11px;padding:0 4px"><option value="1">1x</option><option value="0.5">0.5x</option><option value="2">2x</option></select>' +
      '<label class="uz-chk" style="padding:2px 4px"><input type="checkbox" id="uzTLoop"><small style="color:#cfd9ea">循环</small></label>' +
      '<button class="uz-btn" id="uzTStop" title="停止巡游">■ 停止</button>';
    view.appendChild(tb);

    // 加载进度
    var ld = mk('div', 'uz-loading');
    ld.id = 'uzLoad';
    ld.innerHTML = '<div class="uz-load-card" id="uzLoadCard" role="status" aria-live="polite"></div>';
    view.appendChild(ld);

    // 帮助浮层
    var hp = mk('div', 'uz-help');
    hp.id = 'uzHelp';
    hp.innerHTML = '<div class="uz-help-card" role="dialog" aria-label="操作帮助">' +
      '<h3><span>现场3D · 操作与快捷键</span><button class="uz-small" id="uzHelpClose">关闭 (Esc)</button></h3>' +
      '<p>所有快捷键仅在现场3D窗口打开且未聚焦输入框时生效；也可点击左上工具条按钮完成同样操作。</p>' +
      '<div class="uz-help-grid" id="uzHelpGrid"></div>' +
      '<div class="uz-help-foot">左键拖动旋转 · 右键/Shift 拖动平移 · 滚轮缩放 · 双击复位。AI 建议与命令均有来源提示，写操作走提案确认并记入审计链。</div>' +
      '</div>';
    view.appendChild(hp);

    // 全局字号按钮
    if (!$('uzTextToggle')) {
      var tt = mk('button', 'uz-text-toggle', 'A+ 字号');
      tt.id = 'uzTextToggle'; tt.type = 'button';
      tt.title = '切换大字号模式（无障碍阅读）';
      tt.onclick = function () { toggleBigText(); };
      document.body.appendChild(tt);
    }

    bindEvents();
    try { if (localStorage.getItem('xz_ui_big_text') === '1') toggleBigText(true); } catch (e) {}
    return true;
  }

  function toggleBigText(force) {
    var on = force !== undefined ? !!force : !document.body.classList.contains('xz-big-text');
    document.body.classList.toggle('xz-big-text', on);
    var b = $('uzTextToggle'); if (b) b.textContent = on ? 'A- 标准字号' : 'A+ 字号';
    try { localStorage.setItem('xz_ui_big_text', on ? '1' : '0'); } catch (e) {}
    return on;
  }

  function bindEvents() {
    var bm = $('uzBookmark'), tr = $('uzTour'), cmp = $('uzCompare'), ly = $('uzLayers'), pf = $('uzPerf'), hb = $('uzHelpBtn');
    if (bm) bm.onclick = function () { openPanel('bm'); };
    if (tr) tr.onclick = function () { tourToggle(); };
    if (cmp) cmp.onclick = function () { setCompare(!(renderState() || {}).compare); };
    if (ly) ly.onclick = function () { openPanel('layer'); };
    if (pf) pf.onclick = function () { openPanel('perf'); };
    if (hb) hb.onclick = function () { toggleHelp(); };

    // 书签面板事件委托
    var bmp = $('uzBmPanel');
    if (bmp) {
      bmp.addEventListener('click', function (e) {
        var t = e.target;
        if (!t) return;
        if (t.getAttribute && t.getAttribute('data-close')) { openPanel(''); return; }
        var pre = t.getAttribute && t.getAttribute('data-preset');
        if (pre) {
          var p = presets().filter(function (x) { return x.id === pre; })[0];
          if (p) { flyTo(p.cam, 700); try { if (typeof console !== 'undefined') console.log('[ux3d] preset', p.id); } catch (e0) {} }
          return;
        }
        if (t.id === 'uzBmSave') {
          var inp = $('uzBmName');
          bmSave(inp ? inp.value : '');
          if (inp) inp.value = '';
          return;
        }
      });
      bmp.addEventListener('keydown', function (e) {
        if (e.key === 'Enter' && e.target && e.target.id === 'uzBmName') { var b = $('uzBmSave'); if (b) b.click(); }
      });
      bmp.addEventListener('click', function (e) {
        var t = e.target; if (!t || !t.closest) return;
        var row = t.closest('.uz-bm'); if (!row) return;
        var id = row.getAttribute('data-id');
        var act = t.getAttribute && t.getAttribute('data-act');
        var list = bmLoad();
        var item = list.filter(function (b) { return b.id === id; })[0];
        if (!item) return;
        if (act === 'del') { bmRemove(id); return; }
        if (act === 'fly' || t.tagName === 'B') { flyTo(item, 680); }
      });
    }

    // 图层面板事件
    var lyp = $('uzLayerPanel');
    if (lyp) {
      lyp.addEventListener('click', function (e) {
        var t = e.target; if (!t) return;
        if (t.getAttribute && t.getAttribute('data-close')) { openPanel(''); return; }
        var tierBtn = t.closest && t.closest('[data-tier]');
        if (tierBtn) {
          var A = s3(); if (A) A.render.setTier(tierBtn.getAttribute('data-tier'));
          renderLayerPanel(); updatePerfFields();
          return;
        }
      });
      lyp.addEventListener('change', function (e) {
        var t = e.target; if (!t) return;
        var A = s3(); if (!A) return;
        var layer = t.getAttribute && t.getAttribute('data-layer');
        if (!layer) return;
        if (layer === 'ann' || layer === 'dyn' || layer === 'fp' || layer === 'person') {
          A.render.setLayer(layer, t.checked);
        } else if (layer === 'aa') {
          A.render.setAA(t.checked);
        } else if (layer === 'sh') {
          A.render.setSH(t.checked);
        } else if (layer === 'adaptive') {
          A.render.setAdaptive(t.checked);
        } else if (layer === 'compare') {
          setCompare(t.checked);
        }
        renderLayerPanel();
      });
    }

    // 性能面板
    var pfp = $('uzPerfPanel');
    if (pfp) {
      pfp.addEventListener('click', function (e) {
        var t = e.target; if (!t) return;
        if (t.getAttribute && t.getAttribute('data-close')) { openPanel(''); return; }
        if (t.id === 'uzBench') { benchRun(2500); }
      });
    }

    // 巡游控制条
    var tb = $('uzTourBar');
    if (tb) {
      var tp = $('uzTourPlay'), tn = $('uzTNext'), tv = $('uzTPrev'), ts = $('uzTStop'), tsp = $('uzTSpeed'), tl = $('uzTLoop');
      if (tp) tp.onclick = function () { tourPlayPause(); };
      if (tn) tn.onclick = function () { tourJump(1); };
      if (tv) tv.onclick = function () { tourJump(-1); };
      if (ts) ts.onclick = function () { tourStop(); };
      if (tsp) tsp.onchange = function () { tourSetSpeed(parseFloat(tsp.value)); };
      if (tl) tl.onchange = function () { tourSetLoop(tl.checked); };
    }

    // 帮助关闭
    var hc = $('uzHelpClose'); if (hc) hc.onclick = function () { toggleHelp(false); };
    var helpBox = $('uzHelp');
    if (helpBox) helpBox.addEventListener('mousedown', function (e) { if (e.target === helpBox) toggleHelp(false); });

    // 状态观察：加载进度 / 来源徽标
    var stEl = $('s3Status');
    if (stEl && typeof MutationObserver !== 'undefined') {
      S.statusObserver = new MutationObserver(function () { syncStatusText(stEl.textContent || ''); });
      S.statusObserver.observe(stEl, { childList: true, characterData: true, subtree: true });
    }
    var tip = $('s3Tip');
    if (tip && typeof MutationObserver !== 'undefined') {
      S.tipObserver = new MutationObserver(function () { setTimeout(decorateTip, 0); });
      S.tipObserver.observe(tip, { childList: true, characterData: true, subtree: true, attributes: true, attributeFilter: ['class'] });
    }
    var chat = $('chatScroll');
    if (chat && typeof MutationObserver !== 'undefined') {
      S.chatObserver = new MutationObserver(function () { decorateChat(); });
      S.chatObserver.observe(chat, { childList: true, subtree: true });
      decorateChat();
    }

    // 键盘快捷键（捕获阶段，避免与 scene3d 的 Esc 冲突）
    document.addEventListener('keydown', function (e) {
      var layer = $('scene3dLayer');
      var inS3 = !!(layer && layer.classList.contains('show'));
      if (e.key === 'Escape') {
        if (S.helpOpen) { toggleHelp(false); e.preventDefault(); e.stopPropagation(); return; }
        if (S.panel) { openPanel(''); e.preventDefault(); e.stopPropagation(); return; }
        if (S.tour && S.tour.on) { tourStop(); e.preventDefault(); e.stopPropagation(); return; }
        if (S.bench) { return; }
        return;
      }
      if (!inS3) return;
      var t = e.target;
      var tag = t && t.tagName ? t.tagName : '';
      if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT' || (t && t.isContentEditable)) return;
      if (e.ctrlKey || e.metaKey || e.altKey) return;
      var k = e.key;
      var kl = k.length === 1 ? k.toLowerCase() : k;
      if (kl === 'b') { openPanel('bm'); e.preventDefault(); return; }
      if (kl === 'l') { openPanel('layer'); e.preventDefault(); return; }
      if (kl === 'p') { openPanel('perf'); e.preventDefault(); return; }
      if (kl === 'c') { setCompare(!(renderState() || {}).compare); e.preventDefault(); return; }
      if (kl === 't') { tourToggle(); e.preventDefault(); return; }
      if (kl === 'h' || k === '?') { toggleHelp(); e.preventDefault(); return; }
      if (kl === 'm') { setMinimap(!mini.on); e.preventDefault(); return; }
      if (kl === 'r') { var A = s3(); if (A) A.camera.set({ reset: true }); e.preventDefault(); return; }
      if (kl === '1' || kl === '2' || kl === '3') {
        var A2 = s3(); if (A2) A2.render.setTier(kl === '1' ? 'high' : (kl === '2' ? 'balanced' : 'fast'));
        var qb = $('s3Quality');
        e.preventDefault(); return;
      }
    }, true);
  }

  /* ======================= 常驻 tick：小地图 / 性能 / 刷新书签 ======================= */
  function tick() {
    if (!S.mounted) { if (!mount()) { requestAnimationFrame(tick); return; } }
    if (!S.mounted) return;
    var layer = $('scene3dLayer');
    var open = layer && layer.classList.contains('show');
    if (open) {
      if (mini.on) drawMinimap();
      if (S.panel === 'perf') updatePerfFields();
    }
    setTimeout(function () { requestAnimationFrame(tick); }, 120);
  }

  function boot() {
    if (S.inited) return;
    S.inited = true;
    var tries = 0;
    (function wait() {
      if (mount() || tries++ > 120) { requestAnimationFrame(tick); return; }
      setTimeout(wait, 100);
    })();
  }
  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', boot);
  else boot();

  /* 对外测试/自动化钩子 */
  window.XZUX3D = {
    state: function () {
      return {
        panel: S.panel, minimap: mini.on, helpOpen: S.helpOpen,
        tour: tourState(), bench: S.benchResult || null,
        bookmarks: bmLoad(), render: renderState(), camera: (s3() && s3().camera) ? s3().camera.get() : null,
        portrait: (s3() && s3().portrait) ? s3().portrait.state() : null
      };
    },
    bookmarks: { list: bmLoad, save: bmSave, remove: bmRemove, flyTo: function (id, ms) { var b = bmLoad().filter(function (x) { return x.id === id; })[0]; return b ? flyTo(b, ms) : null; } },
    flyTo: flyTo, presets: presets,
    tour: { start: tourStart, stop: tourStop, toggle: tourToggle, pause: tourPlayPause, next: function () { return tourJump(1); }, prev: function () { return tourJump(-1); }, speed: tourSetSpeed, loop: tourSetLoop, state: tourState },
    panel: openPanel, help: toggleHelp, compare: setCompare, minimap: setMinimap,
    bench: benchRun, bigText: toggleBigText, decorateTip: decorateTip, decorateChat: decorateChat
  };
})();
