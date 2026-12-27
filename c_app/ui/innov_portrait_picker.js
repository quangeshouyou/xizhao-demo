/* 模拟画像室 · 图示卡片选择器（捏脸式 UI：右侧横向滑动图示备选细节 + 微调滑块）
 * 通过 Canvas2D 为每个字段选项绘制缩略图示，点击卡片即选中；支持自定义文字输入。 */
(function () {
  var G = window;
  var TAU = Math.PI * 2;
  function S(v) { return v == null ? '' : String(v); }
  function has(v, k) { return S(v).indexOf(k) >= 0; }
  var COL = {
    '黑色': '#22252c', '白色': '#f2f4f7', '银灰': '#b9c0c9', '灰色': '#7c828c', '红色': '#c23b3b', '蓝色': '#2f5d9e',
    '黄色': '#e0b02f', '绿色': '#3a8a5c', '棕色': '#7a5233', '银色': '#c8cdd4', '金色': '#c9a23a', '橙色': '#d17a2f',
    '紫色': '#7a52b0', '透明': '#d8e8f2', '深色': '#2b3040', '无': '',
    '白皙': '#f7e3d2', '偏白': '#f0d5bc', '正常': '#e0b48f', '偏黑': '#b98a63', '黝黑': '#8a5f3c'
  };
  function colHex(v, def) {
    var s = S(v);
    if (COL[s]) return COL[s];
    for (var k in COL) if (k && s.indexOf(k) >= 0 && COL[k]) return COL[k];
    if (s === '透明') return '#d8e8f2';
    return def || '#8a93a8';
  }
  function hash(s) { var h = 7; for (var i = 0; i < s.length; i++) h = (h * 31 + s.charCodeAt(i)) >>> 0; return h; }

  /* ---------- 基础绘制工具（坐标系 64×54） ---------- */
  function rrp(c, x, y, w, h, r) {
    r = Math.min(r, w / 2, h / 2);
    c.beginPath();
    c.moveTo(x + r, y); c.lineTo(x + w - r, y); c.arcTo(x + w, y, x + w, y + r, r);
    c.lineTo(x + w, y + h - r); c.arcTo(x + w, y + h, x + w - r, y + h, r);
    c.lineTo(x + r, y + h); c.arcTo(x, y + h, x, y + h - r, r);
    c.lineTo(x, y + r); c.arcTo(x, y, x + r, y, r); c.closePath();
  }
  function fillR(c, x, y, w, h, r, color) { c.fillStyle = color; rrp(c, x, y, w, h, r); c.fill(); }
  function strokeR(c, x, y, w, h, r, color, lw) { c.strokeStyle = color; c.lineWidth = lw || 1.2; rrp(c, x, y, w, h, r); c.stroke(); }
  function ell(c, x, y, rx, ry, color, rot) { c.fillStyle = color; c.beginPath(); c.ellipse(x, y, rx, ry, rot || 0, 0, TAU); c.fill(); }
  function line(c, x1, y1, x2, y2, color, lw) { c.strokeStyle = color; c.lineWidth = lw || 1.4; c.beginPath(); c.moveTo(x1, y1); c.lineTo(x2, y2); c.stroke(); }
  function text(c, t, x, y, px, color, bold) { c.fillStyle = color || '#2c3550'; c.font = (bold === false ? '' : 'bold ') + (px || 14) + 'px "Microsoft YaHei",sans-serif'; c.textAlign = 'center'; c.textBaseline = 'middle'; c.fillText(t, x, y); }
  function head(c, skin, y, r) { ell(c, 32, y || 26, (r || 10) * 0.86, r || 11, skin || '#e8c09a'); }
  function shoulders(c, color) { fillR(c, 12, 42, 40, 16, 8, color || '#4a5a78'); }

  /* ---------- 各类图示 ---------- */
  function iconColor(c, v) {
    var hx = colHex(v, '#8a93a8');
    if (has(v, '透明')) { for (var i = 0; i < 4; i++) for (var j = 0; j < 3; j++) fillR(c, 12 + i * 10, 9 + j * 12, 10, 12, 0, (i + j) % 2 ? '#c5d6e3' : '#eef4fa'); }
    fillR(c, 12, 9, 40, 36, 8, hx); strokeR(c, 12, 9, 40, 36, 8, 'rgba(23,38,74,.18)', 1.2);
    fillR(c, 16, 12, 14, 7, 3, 'rgba(255,255,255,.35)');
  }
  function iconGender(c, v) {
    if (has(v, '男')) { ell(c, 28, 30, 10, 10, '#3a6fc4'); c.strokeStyle = '#3a6fc4'; c.lineWidth = 2.6; c.beginPath(); c.moveTo(35, 23); c.lineTo(45, 13); c.moveTo(37, 13); c.lineTo(45, 13); c.lineTo(45, 21); c.stroke(); }
    else if (has(v, '女')) { ell(c, 32, 22, 9, 9, '#d05a8a'); line(c, 32, 31, 32, 44, '#d05a8a', 2.6); line(c, 24, 37, 40, 37, '#d05a8a', 2.6); }
    else if (has(v, '不确')) { ell(c, 32, 26, 13, 13, '#b8c0ce'); text(c, '?', 32, 26, 18, '#fff'); }
  }
  function iconAge(c, v) {
    var m = S(v).match(/(\d+)/); var n = m ? parseInt(m[1], 10) : 30;
    head(c, '#e2b790'); shoulders(c, '#50617f');
    text(c, n + '岁', 32, 25, 11, '#2c3550');
    fillR(c, 20, 44, 24, 4, 2, n >= 50 ? '#9aa5b8' : '#5b86d6');
  }
  function iconFaceShape(c, v) {
    var sk = '#e8c09a'; c.fillStyle = sk; c.beginPath();
    if (has(v, '圆')) { c.ellipse(32, 27, 16, 17, 0, 0, TAU); }
    else if (has(v, '方')) { rrp(c, 16, 11, 32, 34, 8); }
    else if (has(v, '长')) { c.ellipse(32, 27, 11, 20, 0, 0, TAU); }
    else if (has(v, '瓜子') || has(v, '心')) { c.moveTo(32, 47); c.bezierCurveTo(22, 40, 14, 28, 16, 18); c.bezierCurveTo(20, 9, 30, 10, 32, 15); c.bezierCurveTo(34, 10, 44, 9, 48, 18); c.bezierCurveTo(50, 28, 42, 40, 32, 47); }
    else if (has(v, '菱')) { c.moveTo(32, 9); c.lineTo(48, 27); c.lineTo(32, 46); c.lineTo(16, 27); c.closePath(); }
    else { c.ellipse(32, 27, 14, 18, 0, 0, TAU); }
    c.fill();
    line(c, 25, 24, 28, 24, '#4b3a2c', 1.6); line(c, 36, 24, 39, 24, '#4b3a2c', 1.6);
    c.strokeStyle = '#7a5a45'; c.lineWidth = 1.4; c.beginPath(); c.arc(32, 33, 5, 0.2, Math.PI - 0.2); c.stroke();
  }
  function iconForehead(c, v) {
    head(c, '#e8c09a', 27, 13); fillR(c, 19, 8, 26, 8, 4, '#22252c');
    if (has(v, '宽')) { line(c, 20, 19, 44, 19, '#b9906e', 1.3); }
    else if (has(v, '窄')) { strokeR(c, 23, 15, 18, 8, 3, '#b9906e', 1.3); }
    else if (has(v, '皱')) { line(c, 24, 17, 40, 17, '#a5805f', 1.2); line(c, 25, 21, 39, 21, '#a5805f', 1.2); }
    else line(c, 24, 19, 40, 19, '#cfae8c', 1.2);
  }
  function hairHead(c, skin) { head(c, skin || '#e8c09a', 26, 12); }
  function iconHairStyle(c, v) {
    var hc = '#23262c'; hairHead(c);
    c.fillStyle = hc; c.strokeStyle = hc;
    if (has(v, '光头')) { ell(c, 27, 16, 3, 1.6, 'rgba(255,255,255,.5)'); return; }
    if (has(v, '地中海')) { c.beginPath(); c.ellipse(32, 26, 12, 12, 0, 0.12 * Math.PI, 0.88 * Math.PI, false); c.ellipse(32, 26, 6.5, 3, 0, 0.88 * Math.PI, 0.12 * Math.PI, true); c.fill(); return; }
    if (has(v, '寸头') || has(v, '平头')) { c.beginPath(); c.ellipse(32, 17, 11, 5, 0, Math.PI, TAU); c.fill(); if (has(v, '平头')) { c.fillRect(21, 10, 22, 5); } return; }
    if (has(v, '爆炸') || has(v, '脏辫')) {
      for (var i = 0; i < 10; i++) { var a = i / 10 * TAU; ell(c, 32 + Math.cos(a) * 11, 21 + Math.sin(a) * 8, 5, 5, hc); }
      if (has(v, '脏辫')) { for (var j = 0; j < 5; j++) { line(c, 20 + j * 5, 18, 18 + j * 5, 42, '#15171a', 2.4); } }
      return;
    }
    if (has(v, '卷发')) { for (var k = 0; k < 7; k++) { ell(c, 21 + k * 3.6, 15 - (k % 2) * 2, 5, 5, hc); } ell(c, 21, 22, 4, 5, hc); ell(c, 43, 22, 4, 5, hc); return; }
    if (has(v, '刺猬')) { c.beginPath(); c.moveTo(19, 20); for (var s = 0; s < 6; s++) { c.lineTo(21 + s * 4, 8 - (s % 2) * 3); c.lineTo(23 + s * 4, 17); } c.lineTo(45, 20); c.closePath(); c.fill(); return; }
    if (has(v, '双马尾')) { c.beginPath(); c.ellipse(32, 18, 11, 8, 0, Math.PI, TAU); c.fill(); ell(c, 17, 30, 4, 11, hc); ell(c, 47, 30, 4, 11, hc); return; }
    if (has(v, '丸子') || has(v, '盘发')) { c.beginPath(); c.ellipse(32, 18, 11, 8, 0, Math.PI, TAU); c.fill(); ell(c, 32, 8, 6, 5, hc); return; }
    if (has(v, '马尾')) { c.beginPath(); c.ellipse(32, 18, 11, 8, 0, Math.PI, TAU); c.fill(); ell(c, 45, 29, 4, 12, hc, 0.35); return; }
    if (has(v, '长发') || has(v, '波波')) { c.beginPath(); c.ellipse(32, 18, 12, 9, 0, Math.PI, TAU); c.fill(); var len = has(v, '波波') ? 31 : 44; fillR(c, 19, 20, 5, len - 20, 2.5, hc); fillR(c, 40, 20, 5, len - 20, 2.5, hc); if (!has(v, '波波')) { fillR(c, 21, 34, 22, 10, 4, hc); } return; }
    if (has(v, '刘海')) { c.beginPath(); c.ellipse(32, 17, 12, 8, 0, Math.PI, TAU); c.fill(); for (var b = 0; b < 5; b++) fillR(c, 21 + b * 4.4, 16, 3.2, 6, 1.5, hc); return; }
    if (has(v, '偏分') || has(v, '背头')) { c.beginPath(); c.ellipse(32, 17, 12, 8, 0, Math.PI, TAU); c.fill(); line(c, 27, 9, 30, 17, 'rgba(255,255,255,.22)', 1.2); if (has(v, '背头')) fillR(c, 21, 11, 22, 7, 4, hc); return; }
    c.beginPath(); c.ellipse(32, 17, 11, 7, 0, Math.PI, TAU); c.fill();
  }
  function iconHairColor(c, v) {
    var hc = colHex(v, '#23262c');
    if (has(v, '染')) { var cs = ['#c23b3b', '#2f5d9e', '#3a8a5c', '#d17a2f', '#7a52b0']; cs.forEach(function (x, i) { ell(c, 18 + i * 7, 22, 5, 9, x); }); return; }
    c.fillStyle = hc; c.beginPath(); c.ellipse(32, 26, 15, 14, 0, Math.PI, TAU); c.fill(); fillR(c, 17, 26, 30, 16, 0, hc);
    c.fillStyle = '#e8c09a'; c.beginPath(); c.ellipse(32, 33, 10, 8, 0, 0, TAU); c.fill();
    c.fillStyle = hc; c.beginPath(); c.ellipse(32, 29, 11, 5, 0, Math.PI, TAU); c.fill();
    line(c, 24, 16, 40, 16, 'rgba(255,255,255,.22)', 1.6);
    if (has(v, '花白')) { for (var i = 0; i < 6; i++) line(c, 20 + i * 4, 14 + (i % 2) * 3, 23 + i * 4, 15 + (i % 2) * 3, '#cfd4dc', 1.4); }
  }
  function iconHairline(c, v) {
    head(c, '#e8c09a', 27, 13);
    var y = 14; if (has(v, '高')) y = 11; else if (has(v, '低')) y = 18; else if (has(v, '后移')) y = 10;
    c.fillStyle = '#22252c'; c.beginPath(); c.ellipse(32, y, 12, 7, 0, Math.PI, TAU); c.fill();
    if (has(v, '后移')) { ell(c, 26, 12, 3, 2, '#e8c09a'); ell(c, 38, 12, 3, 2, '#e8c09a'); }
  }
  function iconEyebrows(c, v) {
    ell(c, 32, 34, 15, 15, '#f0d6bd');
    c.strokeStyle = '#22252c'; c.lineCap = 'round';
    function brow(x, dir) {
      c.beginPath();
      if (has(v, '浓')) { c.lineWidth = 4.2; c.moveTo(x - 7 * dir, 24); c.quadraticCurveTo(x, 21, x + 7 * dir, 23); }
      else if (has(v, '细')) { c.lineWidth = 1.6; c.moveTo(x - 7 * dir, 24); c.quadraticCurveTo(x, 22, x + 7 * dir, 23); }
      else if (has(v, '柳叶')) { c.lineWidth = 2.0; c.moveTo(x - 7 * dir, 25); c.quadraticCurveTo(x, 20, x + 7 * dir, 25); }
      else if (has(v, '剑')) { c.lineWidth = 3.0; c.moveTo(x - 7 * dir, 26); c.lineTo(x + 7 * dir, 21); }
      else if (has(v, '一字')) { c.lineWidth = 3.2; c.moveTo(x - 7 * dir, 23); c.lineTo(x + 7 * dir, 23); }
      else if (has(v, '八字')) { c.lineWidth = 2.6; c.moveTo(x - 6 * dir, 26); c.quadraticCurveTo(x, 23, x + 7 * dir, 20); }
      else if (has(v, '弯')) { c.lineWidth = 2.6; c.moveTo(x - 7 * dir, 25); c.quadraticCurveTo(x, 19, x + 7 * dir, 25); }
      else if (has(v, '断')) { c.lineWidth = 3.2; c.moveTo(x - 7 * dir, 23); c.lineTo(x - 1 * dir, 23); c.moveTo(x + 2 * dir, 23); c.lineTo(x + 7 * dir, 23); }
      else { c.lineWidth = 3; c.moveTo(x - 7 * dir, 24); c.quadraticCurveTo(x, 22, x + 7 * dir, 23); }
      c.stroke();
    }
    brow(24, 1); brow(40, -1);
  }
  function iconEyes(c, v) {
    ell(c, 32, 34, 16, 14, '#f0d6bd');
    function eye(x) {
      c.strokeStyle = '#2a2420'; c.lineWidth = 1.6; c.beginPath();
      if (has(v, '三角')) { c.moveTo(x - 7, 26); c.lineTo(x + 7, 28); c.lineTo(x - 2, 33); c.closePath(); c.fillStyle = '#fff'; c.fill(); c.stroke(); }
      else if (has(v, '丹凤') || has(v, '上挑')) { c.moveTo(x - 7, 29); c.quadraticCurveTo(x, 22, x + 8, 25); c.quadraticCurveTo(x, 33, x - 7, 29); c.fillStyle = '#fff'; c.fill(); c.stroke(); }
      else if (has(v, '下垂')) { c.moveTo(x - 7, 25); c.quadraticCurveTo(x, 31, x + 7, 29); c.quadraticCurveTo(x, 24, x - 7, 25); c.fillStyle = '#fff'; c.fill(); c.stroke(); }
      else if (has(v, '小')) { c.ellipse(x, 28, 3.6, 2.2, 0, 0, TAU); c.fillStyle = '#fff'; c.fill(); c.stroke(); }
      else { var w = has(v, '大') ? 6.5 : 5; c.ellipse(x, 28, w, has(v, '大') ? 4.2 : 3.2, 0, 0, TAU); c.fillStyle = '#fff'; c.fill(); c.stroke(); }
      ell(c, x, 28, 2.2, 2.2, '#3a2a1e');
      if (has(v, '双眼皮')) { c.beginPath(); c.lineWidth = 1.1; c.moveTo(x - 5, 23.5); c.quadraticCurveTo(x, 21.5, x + 5, 23.5); c.stroke(); }
    }
    if (has(v, '独眼')) { eye(26); fillR(c, 36, 22, 14, 9, 2, '#1c1e22'); line(c, 34, 24, 50, 16, '#1c1e22', 1.6); }
    else { eye(24); eye(40); }
  }
  function iconEyeColor(c, v) {
    ell(c, 32, 28, 17, 12, '#fff'); ell(c, 32, 28, 13, 9, '#e7ebf0');
    var hx = colHex(v, '#4a3524'); if (has(v, '黑')) hx = '#1c1a18'; else if (has(v, '棕')) hx = '#6a4526'; else if (has(v, '蓝')) hx = '#3d74c4'; else if (has(v, '灰')) hx = '#8a919c'; else if (has(v, '其他')) hx = '#3a8a5c';
    ell(c, 32, 28, 7.5, 7.5, hx); ell(c, 32, 28, 3, 3, '#111'); ell(c, 29, 25, 1.6, 1.6, '#fff');
  }
  function iconEyelids(c, v) {
    ell(c, 32, 30, 16, 13, '#f0d6bd');
    function ey(x) {
      c.strokeStyle = '#2a2420'; c.lineWidth = 1.6; c.beginPath(); c.ellipse(x, 29, 5.5, 3.4, 0, 0, TAU); c.fillStyle = '#fff'; c.fill(); c.stroke(); ell(c, x, 29, 2.1, 2.1, '#3a2a1e');
      c.beginPath();
      if (has(v, '双眼皮')) { c.moveTo(x - 6, 24.5); c.quadraticCurveTo(x, 22, x + 6, 24.5); }
      else if (has(v, '单眼皮')) { c.moveTo(x - 6, 25); c.lineTo(x + 6, 25); }
      else { c.moveTo(x - 5, 24.5); c.quadraticCurveTo(x, 23.5, x + 5, 24.5); }
      c.stroke();
    }
    ey(24); ey(40);
  }
  function iconNose(c, v) {
    ell(c, 32, 30, 15, 15, '#f0d6bd'); c.strokeStyle = '#8a6448'; c.lineWidth = 2; c.lineCap = 'round';
    if (has(v, '鹰钩')) { c.beginPath(); c.moveTo(32, 16); c.lineTo(32, 30); c.quadraticCurveTo(38, 32, 35, 36); c.stroke(); }
    else if (has(v, '塌')) { c.beginPath(); c.moveTo(32, 24); c.lineTo(32, 31); c.stroke(); ell(c, 32, 33, 7, 4, '#e2b68e'); }
    else if (has(v, '宽')) { c.beginPath(); c.moveTo(32, 16); c.lineTo(32, 30); c.stroke(); line(c, 24, 34, 40, 34, '#8a6448', 2.4); }
    else if (has(v, '蒜头')) { c.beginPath(); c.moveTo(32, 17); c.lineTo(32, 29); c.stroke(); ell(c, 32, 34, 7, 5.5, '#e0b088'); }
    else if (has(v, '朝天')) { c.beginPath(); c.moveTo(32, 16); c.lineTo(32, 29); c.stroke(); line(c, 27, 33, 32, 32, '#8a6448', 1.8); line(c, 37, 33, 32, 32, '#8a6448', 1.8); ell(c, 28, 35, 2, 1.4, '#7a5a40'); ell(c, 36, 35, 2, 1.4, '#7a5a40'); }
    else if (has(v, '歪')) { c.beginPath(); c.moveTo(32, 16); c.lineTo(35, 24); c.lineTo(31, 31); c.stroke(); line(c, 26, 34, 38, 34, '#8a6448', 2); }
    else { c.beginPath(); c.moveTo(32, 16); c.lineTo(32, 31); c.moveTo(28, 33); c.quadraticCurveTo(32, 36, 36, 33); c.stroke(); }
  }
  function mouthShape(c, v, y) {
    y = y || 36; var lip = '#b65a54'; c.strokeStyle = lip; c.fillStyle = lip; c.lineWidth = 2.2; c.lineCap = 'round';
    if (has(v, '薄')) { c.beginPath(); c.moveTo(23, y); c.quadraticCurveTo(32, y + 1, 41, y); c.stroke(); }
    else if (has(v, '厚')) { c.beginPath(); c.moveTo(23, y); c.quadraticCurveTo(32, y - 4, 41, y); c.quadraticCurveTo(32, y + 7, 23, y); c.fill(); }
    else if (has(v, '宽')) { c.beginPath(); c.moveTo(19, y); c.quadraticCurveTo(32, y + 2, 45, y); c.stroke(); }
    else if (has(v, '小')) { c.beginPath(); c.moveTo(28, y); c.quadraticCurveTo(32, y + 1.5, 36, y); c.stroke(); }
    else if (has(v, '上扬')) { c.beginPath(); c.moveTo(23, y + 2); c.quadraticCurveTo(32, y, 41, y - 3); c.stroke(); }
    else if (has(v, '下垂')) { c.beginPath(); c.moveTo(23, y - 2); c.quadraticCurveTo(32, y + 1, 41, y + 4); c.stroke(); }
    else if (has(v, '歪')) { c.beginPath(); c.moveTo(23, y - 2); c.quadraticCurveTo(32, y + 2, 41, y + 4); c.stroke(); }
    else { c.beginPath(); c.moveTo(23, y); c.quadraticCurveTo(32, y + 4, 41, y); c.stroke(); }
  }
  function iconMouth(c, v) { ell(c, 32, 26, 13, 14, '#f0d6bd'); mouthShape(c, v, 30); }
  function iconLips(c, v) {
    ell(c, 32, 26, 13, 14, '#f0d6bd');
    var lc = has(v, '发绀') ? '#7a5a9e' : '#b65a54'; var th = has(v, '厚') ? 6 : (has(v, '薄') ? 1.6 : 3.6);
    c.fillStyle = lc; c.beginPath(); c.moveTo(21, 30); c.quadraticCurveTo(32, 30 - th, 43, 30); c.quadraticCurveTo(32, 30 + th + 2, 21, 30); c.fill();
  }
  function iconEars(c, v) {
    ell(c, 32, 27, 11, 13, '#e8c09a');
    var rx = has(v, '招风') ? 5 : (has(v, '耳廓小') ? 2 : 3.4), ry = has(v, '耳垂大') ? 8 : 6;
    if (has(v, '缺耳')) { ell(c, 43, 28, 3, 5, '#e8c09a'); return; }
    ell(c, 19 - (rx - 3.4), 28, rx, ry, '#e2b68e'); ell(c, 45 + (rx - 3.4), 28, rx, ry, '#e2b68e');
    if (has(v, '耳垂大')) { ell(c, 21, 35, 3.4, 3.4, '#e2b68e'); ell(c, 43, 35, 3.4, 3.4, '#e2b68e'); }
  }
  function iconTeeth(c, v) {
    ell(c, 32, 24, 14, 13, '#f0d6bd');
    ell(c, 32, 26, 10, 5, has(v, '黄') ? '#d9c07a' : '#fff');
    if (has(v, '不齐')) { line(c, 27, 21, 27, 30, '#b9a68a', 1.4); line(c, 32, 20, 33, 30, '#b9a68a', 1.4); line(c, 37, 22, 36, 30, '#b9a68a', 1.4); }
    else if (has(v, '缺牙')) { fillR(c, 30, 21, 4, 10, 1, '#3a2a20'); }
    else if (has(v, '牙套')) { line(c, 23, 26, 41, 26, '#8a919c', 1.6); line(c, 27, 21, 27, 31, '#8a919c', 1.4); line(c, 32, 20, 32, 32, '#8a919c', 1.4); line(c, 37, 21, 37, 31, '#8a919c', 1.4); }
    else if (has(v, '金牙')) { fillR(c, 33, 21, 4.5, 6, 1, '#e0b02f'); }
    else { line(c, 29, 22, 29, 29, '#e0d6c8', 1); line(c, 35, 22, 35, 29, '#e0d6c8', 1); }
  }
  function iconBeard(c, v) {
    ell(c, 32, 24, 11, 13, '#e8c09a');
    var bc = '#2a2522';
    if (has(v, '络腮') || has(v, '全须')) { c.fillStyle = bc; c.beginPath(); c.ellipse(32, 27, 12.5, 14, 0, 0.1 * Math.PI, 0.9 * Math.PI, false); c.ellipse(32, 23, 8, 6, 0, 0.9 * Math.PI, 0.1 * Math.PI, true); c.fill(); }
    else if (has(v, '山羊')) { fillR(c, 28, 36, 8, 9, 3, bc); }
    else if (has(v, '八字') || has(v, '唇')) { fillR(c, 25, 30, 6, 2.4, 1.2, bc); fillR(c, 33, 30, 6, 2.4, 1.2, bc); }
    else if (has(v, '胡茬')) { for (var i = 0; i < 10; i++) ell(c, 24 + (i * 7) % 16, 32 + (i * 3) % 6, 0.9, 0.9, '#7a6a5a'); }
    line(c, 25, 23, 28, 23, '#3a2a1c', 1.5); line(c, 36, 23, 39, 23, '#3a2a1c', 1.5);
  }
  function iconMustache(c, v) {
    ell(c, 32, 26, 13, 14, '#e8c09a'); mouthShape(c, '', 32);
    var bc = '#2a2522';
    if (has(v, '短须')) fillR(c, 27, 28, 10, 2.6, 1.3, bc);
    else if (has(v, '八字')) { c.fillStyle = bc; c.beginPath(); c.moveTo(32, 28); c.quadraticCurveTo(26, 26, 20, 31); c.quadraticCurveTo(27, 31, 32, 30); c.quadraticCurveTo(37, 31, 44, 31); c.quadraticCurveTo(38, 26, 32, 28); c.fill(); }
    else if (has(v, '一字')) fillR(c, 24, 28, 16, 2.4, 1.2, bc);
  }
  function iconGlasses(c, v) {
    ell(c, 32, 27, 11, 12, '#e8c09a');
    var fr = has(v, '金属') ? '#c9a23a' : '#1c1e22', lw = has(v, '黑框') ? 2.6 : (has(v, '金属') ? 1.6 : (has(v, '无框') ? 1.0 : 2.0));
    var dark = has(v, '墨') ? '#20242c' : null;
    function lens(x) {
      c.beginPath();
      if (has(v, '老花')) { c.arc(x, 29, 6.5, 0.15 * Math.PI, 0.85 * Math.PI); c.strokeStyle = fr; c.lineWidth = 2; c.stroke(); line(c, x - 6, 29, x + 6, 29, fr, 2); return; }
      c.beginPath(); c.arc(x, 28, has(v, '护目') ? 8 : 6.5, 0, TAU);
      if (dark) { c.fillStyle = dark; c.fill(); }
      if (!has(v, '无框')) { c.strokeStyle = fr; c.lineWidth = lw; c.stroke(); }
      else { c.strokeStyle = '#9fb6d0'; c.lineWidth = 1; c.stroke(); }
    }
    if (has(v, '护目')) { fillR(c, 13, 20, 38, 14, 6, '#3a4658'); lens(24); lens(40); fillR(c, 13, 26, 38, 3, 1, '#1c1e22'); return; }
    lens(23); lens(41); line(c, 29.5, 27, 34.5, 27, fr, lw); line(c, 17, 26, 11, 22, fr, lw); line(c, 47, 26, 53, 22, fr, lw);
  }
  function iconHat(c, v) {
    ell(c, 32, 30, 10, 11, '#e8c09a');
    if (has(v, '鸭舌') || has(v, '棒球')) { c.fillStyle = has(v, '棒球') ? '#c23b3b' : '#2f5d9e'; c.beginPath(); c.ellipse(32, 22, 11, 9, 0, Math.PI, TAU); c.fill(); fillR(c, 32, 21, 16, 3.4, 1.6, '#1c3a66'); }
    else if (has(v, '毛线')) { fillR(c, 19, 12, 26, 14, 7, '#d17a2f'); fillR(c, 18, 23, 28, 5, 2.5, '#b8622a'); ell(c, 32, 10, 4, 3.4, '#e8a14a'); }
    else if (has(v, '渔夫')) { fillR(c, 19, 15, 26, 10, 5, '#4a6a48'); fillR(c, 13, 23, 38, 4.4, 2.2, '#3a5638'); }
    else if (has(v, '安全')) { c.fillStyle = '#e0b02f'; c.beginPath(); c.arc(32, 22, 12, Math.PI, TAU); c.fill(); fillR(c, 17, 21, 30, 4, 2, '#c99a1e'); fillR(c, 30, 10, 4, 12, 2, '#f2c94a'); }
    else if (has(v, '礼帽')) { fillR(c, 20, 8, 24, 16, 2.5, '#1c1e22'); fillR(c, 13, 22, 38, 4.2, 2, '#1c1e22'); fillR(c, 20, 19, 24, 3, 0, '#7a2a2a'); }
    else if (has(v, '头巾')) { c.fillStyle = '#c23b3b'; c.beginPath(); c.ellipse(32, 22, 12, 10, 0, Math.PI, TAU); c.fill(); c.beginPath(); c.moveTo(40, 22); c.lineTo(50, 34); c.lineTo(42, 33); c.closePath(); c.fill(); }
    else if (has(v, '头盔')) { ell(c, 32, 24, 13, 13, '#2c3440'); fillR(c, 22, 22, 24, 7, 3, '#5f86b8'); }
    else if (has(v, '无')) { line(c, 20, 22, 44, 22, '#c9b6a2', 1.2); }
  }
  function iconMask(c, v) {
    ell(c, 32, 25, 11, 12, '#e8c09a');
    if (has(v, '医用')) fillR(c, 20, 28, 24, 14, 4, '#9fc4e0');
    else if (has(v, '面罩')) { fillR(c, 18, 22, 28, 22, 8, '#20242c'); fillR(c, 22, 26, 8, 4, 2, 'rgba(255,255,255,.25)'); }
    else if (has(v, '围巾')) { fillR(c, 19, 30, 26, 12, 5, '#8a3a3a'); fillR(c, 24, 40, 8, 9, 2, '#7a2f2f'); }
    else fillR(c, 21, 28, 22, 13, 4, '#eef2f6');
    line(c, 21, 32, 14, 27, '#cfd6e0', 1.4); line(c, 43, 32, 50, 27, '#cfd6e0', 1.4);
  }
  function iconBuild(c, v) {
    var w = has(v, '瘦') ? 9 : (has(v, '胖') || has(v, '壮') ? 16 : (has(v, '健壮') ? 14 : 12));
    fillR(c, 32 - w, 16, w * 2, 30, 9, '#4a5a78');
    ell(c, 32, 11, 6, 6, '#e8c09a');
    if (has(v, '健壮') || has(v, '壮')) { ell(c, 32 - w + 2, 24, 4, 5, '#3a4a66'); ell(c, 32 + w - 2, 24, 4, 5, '#3a4a66'); }
    if (has(v, '胖')) { ell(c, 32, 34, w - 2, 9, '#42516e'); }
    if (has(v, '中等')) { line(c, 32 - w + 2, 30, 32 + w - 2, 30, '#3a4a66', 1); }
  }
  function iconExpression(c, v) {
    ell(c, 32, 27, 13, 14, '#f0d6bd');
    c.strokeStyle = '#2a2420'; c.lineWidth = 2.4; c.lineCap = 'round';
    var down = has(v, '凶狠') || has(v, '愤怒') || has(v, '阴沉') || has(v, '痛苦') || has(v, '警惕');
    var up = has(v, '慌张') || has(v, '惊恐') || has(v, '悲伤') || has(v, '紧张');
    c.beginPath();
    if (down) { c.moveTo(21, 20); c.lineTo(28, 24); c.moveTo(43, 20); c.lineTo(36, 24); }
    else if (up) { c.moveTo(21, 23); c.quadraticCurveTo(25, 17, 30, 21); c.moveTo(43, 23); c.quadraticCurveTo(39, 17, 34, 21); }
    else { c.moveTo(21, 22); c.lineTo(29, 21); c.moveTo(43, 22); c.lineTo(35, 21); }
    c.stroke();
    ell(c, 25, 27, 1.6, 1.8, '#222'); ell(c, 39, 27, 1.6, 1.8, '#222');
    c.strokeStyle = '#7a4a3c'; c.lineWidth = 2;
    c.beginPath();
    if (has(v, '慌张') || has(v, '惊恐')) { c.ellipse(32, 35, 3.4, 4.6, 0, 0, TAU); c.stroke(); }
    else if (has(v, '凶狠') || has(v, '愤怒') || has(v, '阴沉') || has(v, '痛苦')) { c.moveTo(24, 37); c.quadraticCurveTo(32, 31, 40, 37); }
    else if (has(v, '微笑') || has(v, '得意') || has(v, '自然') || has(v, '平静')) { c.moveTo(24, 33); c.quadraticCurveTo(32, 39, 40, 33); }
    else { c.moveTo(25, 35); c.quadraticCurveTo(32, 37, 39, 35); }
    c.stroke();
  }
  function iconClothing(c, v) {
    var base = '#47628f', dk = '#35496e';
    if (has(v, '西装')) { fillR(c, 14, 14, 36, 32, 6, '#2c3440'); fillR(c, 26, 14, 12, 20, 2, '#eef1f5'); c.fillStyle = '#1c222c'; c.beginPath(); c.moveTo(24, 14); c.lineTo(32, 26); c.lineTo(26, 24); c.closePath(); c.fill(); c.beginPath(); c.moveTo(40, 14); c.lineTo(32, 26); c.lineTo(38, 24); c.closePath(); c.fill(); return; }
    if (has(v, '衬衫')) { fillR(c, 15, 14, 34, 30, 5, '#dfe7f2'); c.fillStyle = '#b8c6da'; c.beginPath(); c.moveTo(25, 14); c.lineTo(32, 22); c.lineTo(39, 14); c.lineTo(39, 18); c.lineTo(32, 26); c.lineTo(25, 18); c.closePath(); c.fill(); line(c, 32, 22, 32, 44, '#aab8cc', 1.2); return; }
    if (has(v, '卫衣')) { fillR(c, 13, 15, 38, 31, 8, base); c.fillStyle = dk; c.beginPath(); c.arc(32, 16, 9, Math.PI, TAU); c.fill(); line(c, 27, 22, 28, 32, '#e8edf5', 1.4); line(c, 37, 22, 36, 32, '#e8edf5', 1.4); return; }
    if (has(v, '羽绒')) { fillR(c, 12, 14, 40, 32, 8, base); for (var i = 1; i < 5; i++) line(c, 14, 14 + i * 6.4, 50, 14 + i * 6.4, dk, 1.2); return; }
    if (has(v, '大衣') || has(v, '风衣')) { fillR(c, 15, 13, 34, 36, 5, has(v, '风衣') ? '#8a7a5a' : '#3a3f4c'); line(c, 32, 14, 32, 46, dk, 1.4); if (has(v, '风衣')) fillR(c, 15, 30, 34, 4, 1, '#6a5c42'); return; }
    if (has(v, '毛衣')) { fillR(c, 15, 15, 34, 30, 7, base); for (var j = 0; j < 4; j++) line(c, 19 + j * 8, 19, 19 + j * 8, 42, dk, 1.2); return; }
    if (has(v, '背心')) { fillR(c, 19, 15, 26, 30, 5, base); return; }
    if (has(v, '连衣裙')) { fillR(c, 23, 12, 18, 16, 4, base); c.fillStyle = base; c.beginPath(); c.moveTo(23, 26); c.lineTo(41, 26); c.lineTo(50, 48); c.lineTo(14, 48); c.closePath(); c.fill(); return; }
    if (has(v, '裙')) { fillR(c, 27, 13, 10, 10, 2, base); c.fillStyle = base; c.beginPath(); c.moveTo(25, 23); c.lineTo(39, 23); c.lineTo(48, 44); c.lineTo(16, 44); c.closePath(); c.fill(); return; }
    if (has(v, '裤')) { fillR(c, 20, 14, 24, 10, 2, '#dfe7f2'); fillR(c, 21, 22, 10, 26, 2, base); fillR(c, 33, 22, 10, 26, 2, base); return; }
    if (has(v, '制服')) { fillR(c, 14, 14, 36, 32, 5, '#2c3f5e'); fillR(c, 24, 15, 16, 5, 1.5, '#e0b02f'); strokeR(c, 16, 30, 10, 6, 2, '#b9c0c9', 1.2); return; }
    if (has(v, '夹克') || has(v, '外套')) { fillR(c, 13, 14, 38, 32, 7, base); line(c, 32, 15, 32, 45, dk, 1.6); fillR(c, 23, 22, 6, 7, 1.5, dk); fillR(c, 35, 22, 6, 7, 1.5, dk); return; }
    /* T恤 */
    fillR(c, 15, 15, 34, 29, 6, base);
    c.fillStyle = '#f0d6bd'; c.beginPath(); c.arc(32, 16, 6, 0, Math.PI); c.fill();
    fillR(c, 12, 16, 7, 12, 3, base); fillR(c, 45, 16, 7, 12, 3, base);
  }
  function iconClothPattern(c, v) {
    var base = '#4a6a9a';
    fillR(c, 10, 8, 44, 38, 8, base);
    if (has(v, '条纹')) { for (var i = 0; i < 6; i++) fillR(c, 10, 11 + i * 6, 44, 2.6, 0, '#dfe7f2'); }
    else if (has(v, '格')) { for (var j = 0; j < 4; j++) { fillR(c, 14 + j * 11, 8, 3, 38, 0, '#dfe7f2'); fillR(c, 10, 12 + j * 9, 44, 3, 0, '#dfe7f2'); } }
    else if (has(v, '点') || has(v, '斑')) { for (var k = 0; k < 14; k++) ell(c, 15 + (k * 13) % 38, 13 + (k * 9) % 28, 2.4, 2.4, '#e8edf5'); }
    else if (has(v, '迷彩')) { ['#4a6a42', '#8a7a4a', '#2f3f2c', '#6a5a3a'].forEach(function (x, n) { ell(c, 18 + n * 9, 18 + (n % 2) * 12, 9, 6, x, n); }); }
    else if (has(v, '花')) { for (var m = 0; m < 5; m++) { var fx = 16 + (m * 17) % 34, fy = 15 + (m * 11) % 24; ell(c, fx, fy, 4, 4, '#d17a8a'); ell(c, fx, fy, 1.6, 1.6, '#e8d06a'); } }
    else if (has(v, '几何')) { c.strokeStyle = '#e8edf5'; c.lineWidth = 2; for (var g2 = 0; g2 < 3; g2++) { c.beginPath(); c.moveTo(14 + g2 * 12, 42); c.lineTo(22 + g2 * 12, 14); c.stroke(); } }
    else if (has(v, '拼')) { fillR(c, 10, 8, 22, 38, 8, '#c23b3b'); fillR(c, 32, 8, 22, 38, 0, '#e0b02f'); }
    else if (has(v, '字母') || has(v, '印')) { text(c, 'LOGO', 32, 27, 11, '#e8edf5'); }
    strokeR(c, 10, 8, 44, 38, 8, 'rgba(23,38,74,.15)', 1.2);
  }
  function iconShoes(c, v) {
    if (has(v, '靴')) { fillR(c, 18, 10, 14, 30, 4, '#4a3524'); fillR(c, 18, 34, 28, 10, 5, '#3a2a1c'); fillR(c, 17, 42, 32, 3, 1.5, '#222'); return; }
    if (has(v, '拖')) { fillR(c, 20, 30, 26, 9, 4.5, '#4a6a9a'); strokeR(c, 28, 22, 14, 4, 2, '#3a5638', 2.4); return; }
    if (has(v, '凉')) { fillR(c, 18, 34, 30, 7, 3.5, '#8a6a48'); line(c, 26, 34, 34, 25, '#5a4632', 2.4); line(c, 38, 34, 44, 27, '#5a4632', 2.4); return; }
    if (has(v, '高跟')) { c.fillStyle = '#8a2a2a'; c.beginPath(); c.moveTo(20, 24); c.lineTo(42, 28); c.lineTo(44, 40); c.lineTo(40, 40); c.lineTo(38, 34); c.lineTo(22, 36); c.closePath(); c.fill(); line(c, 42, 38, 46, 42, '#5a1a1a', 2); return; }
    if (has(v, '皮鞋')) { fillR(c, 16, 26, 32, 14, 6, '#2a2422'); fillR(c, 16, 38, 34, 4, 2, '#15110f'); ell(c, 42, 31, 7, 5, '#3a302c'); return; }
    var sc = has(v, '白') ? '#eef1f5' : '#3f5a8a';
    fillR(c, 15, 28, 34, 13, 6, sc); fillR(c, 15, 39, 36, 4, 2, '#e8edf5'); line(c, 24, 30, 34, 30, '#e8edf5', 1.6); line(c, 28, 34, 40, 34, '#e8edf5', 1.6);
  }
  function iconBag(c, v) {
    if (has(v, '拉杆') || has(v, '箱')) { fillR(c, 17, 20, 30, 28, 4, '#2f5d9e'); fillR(c, 29, 8, 6, 10, 2, '#b9c0c9'); fillR(c, 25, 6, 14, 3, 1.5, '#b9c0c9'); line(c, 22, 26, 22, 44, '#1f3f70', 1.2); line(c, 42, 26, 42, 44, '#1f3f70', 1.2); return; }
    if (has(v, '双肩') || has(v, '背包')) { fillR(c, 18, 14, 28, 34, 8, '#3a4a63'); ell(c, 32, 17, 13, 8, '#34435a'); fillR(c, 23, 30, 18, 12, 4, '#2c3a50'); strokeR(c, 27, 12, 10, 6, 3, '#1c2636', 2); return; }
    if (has(v, '提') || has(v, '手')) { fillR(c, 14, 24, 36, 22, 6, '#7a3a4a'); c.strokeStyle = '#5a2a38'; c.lineWidth = 2.6; c.beginPath(); c.arc(32, 24, 10, Math.PI, TAU); c.stroke(); return; }
    if (has(v, '斜挎') || has(v, '单肩')) { fillR(c, 18, 24, 28, 20, 5, '#5a4632'); c.strokeStyle = '#3a2c1c'; c.lineWidth = 3; c.beginPath(); c.moveTo(18, 26); c.lineTo(48, 12); c.stroke(); return; }
    if (has(v, '纸袋')) { fillR(c, 18, 18, 28, 30, 2, '#c9a26a'); strokeR(c, 24, 10, 16, 12, 5, '#a8844e', 2.4); return; }
    if (has(v, '塑料')) { fillR(c, 18, 20, 28, 28, 8, '#c8d8e8'); strokeR(c, 24, 12, 16, 10, 5, '#a8b8c8', 2.2); fillR(c, 22, 28, 20, 6, 2, 'rgba(255,255,255,.4)'); return; }
    fillR(c, 14, 22, 36, 24, 7, '#4a6a8a'); strokeR(c, 26, 14, 12, 10, 4, '#34465a', 2.4);
  }
  function iconVehicleType(c, v) {
    var bc = '#3f6fb8', dk = '#1c2636';
    if (has(v, '摩托')) { ell(c, 18, 40, 7, 7, dk); ell(c, 46, 40, 7, 7, dk); ell(c, 18, 40, 3, 3, '#b9c0c9'); ell(c, 46, 40, 3, 3, '#b9c0c9'); fillR(c, 22, 26, 18, 8, 4, bc); line(c, 44, 26, 48, 38, '#b9c0c9', 2.4); line(c, 38, 22, 50, 22, '#b9c0c9', 2.4); return; }
    if (has(v, '自行车') || has(v, '电动')) { c.strokeStyle = dk; c.lineWidth = 2.2; c.beginPath(); c.arc(17, 38, 8, 0, TAU); c.stroke(); c.beginPath(); c.arc(47, 38, 8, 0, TAU); c.stroke(); line(c, 17, 38, 28, 24, bc, 2.4); line(c, 28, 24, 42, 24, bc, 2.4); line(c, 42, 24, 47, 38, bc, 2.4); line(c, 32, 24, 30, 38, bc, 2.2); line(c, 28, 24, 26, 18, dk, 2); line(c, 40, 24, 44, 18, dk, 2); if (has(v, '电动')) fillR(c, 32, 27, 12, 8, 2, bc); return; }
    if (has(v, '三轮')) { ell(c, 16, 40, 6, 6, dk); ell(c, 44, 40, 7, 7, dk); fillR(c, 26, 22, 22, 16, 3, bc); fillR(c, 12, 28, 12, 10, 2, '#d9a92b'); return; }
    if (has(v, '货车') || has(v, '卡车')) { fillR(c, 36, 20, 16, 16, 3, bc); fillR(c, 12, 14, 26, 22, 2, '#d9a92b'); fillR(c, 38, 23, 9, 6, 1.5, '#bfe0ff'); ell(c, 20, 40, 6, 6, dk); ell(c, 44, 40, 6, 6, dk); return; }
    if (has(v, '客车') || has(v, '公交')) { fillR(c, 8, 16, 48, 24, 5, bc); for (var i = 0; i < 4; i++) fillR(c, 12 + i * 10, 20, 7, 8, 1.5, '#bfe0ff'); fillR(c, 44, 20, 8, 10, 1.5, '#bfe0ff'); ell(c, 18, 40, 6, 6, dk); ell(c, 46, 40, 6, 6, dk); return; }
    if (has(v, '船')) { c.fillStyle = '#3f6fb8'; c.beginPath(); c.moveTo(8, 28); c.lineTo(56, 28); c.lineTo(48, 42); c.lineTo(16, 42); c.closePath(); c.fill(); fillR(c, 22, 18, 20, 10, 2, '#eef1f5'); line(c, 32, 10, 32, 18, '#b9c0c9', 2); c.strokeStyle = '#9cc0e8'; c.lineWidth = 2; c.beginPath(); c.moveTo(8, 47); c.quadraticCurveTo(20, 43, 32, 47); c.quadraticCurveTo(44, 51, 56, 47); c.stroke(); return; }
    if (has(v, '面包') || has(v, 'MPV')) { fillR(c, 10, 16, 44, 22, 7, bc); fillR(c, 13, 20, 10, 8, 2, '#bfe0ff'); fillR(c, 25, 20, 10, 8, 2, '#bfe0ff'); fillR(c, 37, 20, 12, 8, 2, '#bfe0ff'); ell(c, 18, 40, 6, 6, dk); ell(c, 46, 40, 6, 6, dk); return; }
    if (has(v, 'SUV')) { fillR(c, 10, 22, 44, 14, 5, bc); fillR(c, 14, 13, 34, 12, 5, bc); fillR(c, 17, 16, 9, 7, 1.5, '#bfe0ff'); fillR(c, 28, 16, 9, 7, 1.5, '#bfe0ff'); fillR(c, 39, 16, 8, 7, 1.5, '#bfe0ff'); ell(c, 18, 38, 6, 6, dk); ell(c, 46, 38, 6, 6, dk); return; }
    if (has(v, '其他') || has(v, '不确')) { strokeR(c, 14, 20, 36, 18, 6, '#8a93a8', 2); text(c, '?', 32, 29, 16, '#8a93a8'); return; }
    fillR(c, 8, 25, 46, 12, 5, bc); fillR(c, 17, 15, 28, 12, 5, bc); fillR(c, 20, 18, 10, 7, 1.5, '#bfe0ff'); fillR(c, 33, 18, 9, 7, 1.5, '#bfe0ff'); ell(c, 18, 38, 6, 6, dk); ell(c, 46, 38, 6, 6, dk); ell(c, 18, 38, 2.4, 2.4, '#b9c0c9'); ell(c, 46, 38, 2.4, 2.4, '#b9c0c9');
  }
  function iconPattern(c, v) {
    fillR(c, 9, 10, 46, 34, 6, '#3f6fb8');
    if (has(v, '双拼')) { fillR(c, 9, 27, 46, 17, 0, '#e8edf5'); }
    else if (has(v, '条纹')) { for (var i = 0; i < 5; i++) fillR(c, 9, 13 + i * 6.4, 46, 2.6, 0, '#e8edf5'); }
    else if (has(v, '迷彩')) { ['#4a6a42', '#8a7a4a', '#2f3f2c', '#e8edf5'].forEach(function (x, n) { ell(c, 18 + n * 9, 20 + (n % 2) * 10, 9, 6, x, n); }); }
    else if (has(v, '警')) { fillR(c, 9, 10, 23, 34, 6, '#2f5d9e'); fillR(c, 32, 10, 23, 34, 0, '#c23b3b'); text(c, '警', 32, 27, 14, '#fff'); }
    else if (has(v, '贴')) { fillR(c, 14, 14, 36, 26, 4, 'rgba(255,255,255,.35)'); line(c, 16, 36, 48, 16, 'rgba(255,255,255,.6)', 2); }
    strokeR(c, 9, 10, 46, 34, 6, 'rgba(23,38,74,.18)', 1.2);
  }
  function carGlass(c, state) {
    fillR(c, 10, 22, 44, 14, 5, '#3f6fb8'); fillR(c, 15, 13, 30, 11, 5, '#3f6fb8');
    var g = state;
    function gw(x, y, w, h, d) { fillR(c, x, y, w, h, 1.5, d ? '#1a2230' : '#bfe0ff'); }
    if (has(g, '深') || has(g, '贴')) { gw(18, 16, 8, 6, true); gw(28, 16, 8, 6, true); gw(38, 16, 6, 6, true); }
    else if (has(g, '部分')) { gw(18, 16, 8, 6, true); gw(28, 16, 8, 6, false); gw(38, 16, 6, 6, false); }
    else if (has(g, '无窗')) { line(c, 17, 22, 43, 22, '#1c2636', 1.4); }
    else { gw(18, 16, 8, 6, false); gw(28, 16, 8, 6, false); gw(38, 16, 6, 6, false); }
    ell(c, 18, 38, 5, 5, '#1c2636'); ell(c, 46, 38, 5, 5, '#1c2636');
  }
  function iconWheels(c, v) {
    ell(c, 32, 27, 17, 17, '#1c1e22'); ell(c, 32, 27, has(v, '大') ? 12 : 9.5, has(v, '大') ? 12 : 9.5, '#b9c0c9'); ell(c, 32, 27, 4, 4, '#5a6270');
    if (has(v, '破损')) { line(c, 23, 22, 44, 36, '#c23b3b', 2); }
    else if (has(v, '备胎')) { strokeR(c, 20, 15, 24, 24, 6, '#e0b02f', 2.2); }
    else if (has(v, '无牌')) { fillR(c, 22, 40, 20, 8, 2, '#1f5fbf'); }
    else if (has(v, '普通')) { for (var i = 0; i < 5; i++) { var a = i / 5 * TAU; ell(c, 32 + Math.cos(a) * 7, 27 + Math.sin(a) * 7, 1.6, 1.6, '#5a6270'); } }
  }
  function iconLights(c, v) {
    fillR(c, 12, 14, 40, 20, 6, '#3f6fb8');
    var on = 0xfff2c0, off = '#c9d2dc';
    if (has(v, '贯穿')) { fillR(c, 12, 16, 40, 4.4, 2, '#e04a4a'); fillR(c, 12, 28, 16, 8, 3, on); }
    else if (has(v, '圆形')) { ell(c, 22, 28, 6.4, 6.4, has(v, '破损') ? off : on); ell(c, 42, 28, 6.4, 6.4, has(v, '关闭') ? off : on); }
    else if (has(v, '方形')) { fillR(c, 15, 22, 14, 11, 2.4, has(v, '关闭') ? off : on); fillR(c, 35, 22, 14, 11, 2.4, has(v, '关闭') ? off : on); }
    else if (has(v, 'LED')) { fillR(c, 13, 24, 18, 4, 2, '#eaf6ff'); fillR(c, 35, 24, 16, 4, 2, '#eaf6ff'); fillR(c, 13, 30, 18, 3, 1.5, '#eaf6ff'); fillR(c, 35, 30, 16, 3, 1.5, '#eaf6ff'); }
    else if (has(v, '破损')) { fillR(c, 15, 22, 14, 11, 2.4, off); fillR(c, 35, 22, 14, 11, 2.4, on); line(c, 15, 22, 29, 33, '#5a6270', 1.6); }
    else { fillR(c, 15, 22, 14, 11, 3, has(v, '关闭') ? off : on); fillR(c, 35, 22, 14, 11, 3, has(v, '关闭') ? off : on); }
    ell(c, 18, 38, 5, 5, '#1c2636'); ell(c, 46, 38, 5, 5, '#1c2636');
  }
  function iconRoofSign(c, v) {
    fillR(c, 8, 28, 48, 14, 5, '#3f6fb8'); fillR(c, 16, 20, 30, 10, 4, '#3f6fb8'); fillR(c, 18, 23, 9, 5, 1, '#bfe0ff'); fillR(c, 29, 23, 9, 5, 1, '#bfe0ff');
    if (has(v, '警')) { fillR(c, 20, 9, 12, 8, 2, '#d83434'); fillR(c, 32, 9, 12, 8, 2, '#3452d8'); }
    else if (has(v, '出租')) { fillR(c, 22, 10, 20, 7, 2, '#f2e14a'); text(c, 'TAXI', 32, 13.5, 6, '#3a3a20'); }
    else if (has(v, '行李')) { fillR(c, 14, 14, 36, 4, 1.5, '#b9c0c9'); line(c, 16, 18, 16, 22, '#b9c0c9', 2); line(c, 46, 18, 46, 22, '#b9c0c9', 2); fillR(c, 20, 10, 12, 7, 2, '#8a7a4a'); }
    else if (has(v, '广告')) { fillR(c, 16, 5, 32, 13, 2, '#eef1f5'); fillR(c, 19, 8, 26, 3, 1, '#c23b3b'); fillR(c, 19, 12, 16, 2.4, 1, '#2f5d9e'); }
    else if (has(v, '喇叭')) { c.fillStyle = '#e8a14a'; c.beginPath(); c.moveTo(24, 12); c.lineTo(36, 8); c.lineTo(36, 18); c.closePath(); c.fill(); line(c, 24, 12, 24, 18, '#8a5a2a', 2.4); }
    else { line(c, 20, 14, 44, 14, '#8a93a8', 1.4); }
  }
  function iconDamage(c, v) {
    fillR(c, 10, 10, 44, 34, 8, '#c9d2dc');
    if (has(v, '划痕')) { line(c, 14, 34, 44, 16, '#5a6270', 2); line(c, 18, 38, 46, 22, '#7c828c', 1.4); }
    else if (has(v, '凹陷')) { ell(c, 32, 27, 12, 9, '#8a93a0'); ell(c, 30, 25, 8, 6, '#aab3c0'); }
    else if (has(v, '多处')) { line(c, 14, 34, 44, 16, '#5a6270', 2); ell(c, 42, 34, 7, 5, '#8a93a0'); line(c, 16, 20, 30, 38, '#5a6270', 1.6); }
    else if (has(v, '泥')) { ell(c, 22, 34, 8, 5, '#7a5a3a'); ell(c, 40, 22, 6, 4, '#8a6a48'); ell(c, 34, 38, 5, 3, '#6a4a2a'); }
    else if (has(v, '污')) { ell(c, 24, 30, 9, 6, '#8a8a6a'); ell(c, 40, 24, 6, 5, '#7a7a5a'); }
    else if (has(v, '破损') || has(v, '缺失')) { c.fillStyle = '#2a303c'; c.beginPath(); c.moveTo(30, 12); c.lineTo(42, 18); c.lineTo(36, 26); c.lineTo(42, 36); c.lineTo(28, 40); c.closePath(); c.fill(); }
    else { line(c, 22, 28, 42, 28, '#aab3c0', 1.6); }
  }
  function iconDirection(c, v) {
    ell(c, 32, 27, 18, 18, '#e7edf6'); strokeR(c, 15, 10, 34, 34, 17, 'rgba(23,38,74,.2)', 1.2);
    var ang = 0;
    if (has(v, '东') && has(v, '西')) ang = has(v, '由东向西') ? Math.PI : 0;
    else if (has(v, '南') || has(v, '北')) ang = has(v, '由南向北') ? -Math.PI / 2 : Math.PI / 2;
    else if (has(v, '左侧')) ang = Math.PI;
    else if (has(v, '右侧')) ang = 0;
    else if (has(v, '背向')) ang = -Math.PI / 2;
    else ang = Math.PI / 2;
    c.save(); c.translate(32, 27); c.rotate(ang);
    c.fillStyle = '#2f6be0'; c.beginPath(); c.moveTo(14, 0); c.lineTo(-2, -8); c.lineTo(2, 0); c.lineTo(-2, 8); c.closePath(); c.fill();
    c.restore();
    text(c, has(v, '面向') ? '正' : (has(v, '背') ? '背' : ''), 32, 45, 8, '#4b5675');
  }
  function iconSize(c, v) {
    carGlass(c, '');
    var s = has(v, '小') ? 0.55 : (has(v, '大') ? 1.2 : 0.9);
    c.save(); c.translate(32, 42); c.scale(s, s); c.translate(-32 + 0, -42); fillR(c, 16, 14, 30, 6, 3, '#e0b02f'); c.restore();
    fillR(c, 8, 44, 48, 4, 2, '#dfe6ef');
  }
  function iconCategory(c, v) {
    var g = '#3a4a63', lt = '#5b7aa3', yl = '#d9a92b', rd = '#c23b3b';
    if (has(v, '手机')) { fillR(c, 21, 6, 22, 42, 5, '#1c1e22'); fillR(c, 23, 9, 18, 34, 2, '#8fb6dd'); ell(c, 32, 45, 1.6, 1.6, '#555'); return; }
    if (has(v, '双肩') || has(v, '背包')) { iconBag(c, '双肩包'); return; }
    if (has(v, '手提') || has(v, '单肩') || has(v, '斜挎')) { iconBag(c, v); return; }
    if (has(v, '拉杆') || has(v, '行李箱')) { iconBag(c, '拉杆箱'); return; }
    if (has(v, '纸袋') || has(v, '塑料袋')) { iconBag(c, v); return; }
    if (has(v, '刀')) { c.fillStyle = '#c9d2dc'; c.beginPath(); c.moveTo(10, 36); c.lineTo(40, 22); c.lineTo(44, 28); c.lineTo(16, 42); c.closePath(); c.fill(); fillR(c, 8, 36, 10, 8, 2, '#5a3a2a'); return; }
    if (has(v, '鞋')) { iconShoes(c, ''); return; }
    if (has(v, '手表')) { fillR(c, 26, 6, 12, 14, 2, g); fillR(c, 26, 34, 12, 14, 2, g); ell(c, 32, 27, 12, 12, '#b9c0c9'); ell(c, 32, 27, 9, 9, '#eef1f5'); line(c, 32, 27, 32, 21, '#2a2420', 1.6); line(c, 32, 27, 37, 29, '#2a2420', 1.4); return; }
    if (has(v, '首饰')) { c.strokeStyle = '#d9a92b'; c.lineWidth = 3; c.beginPath(); c.arc(32, 22, 13, 0.15 * Math.PI, 0.85 * Math.PI); c.stroke(); ell(c, 32, 38, 5, 6, '#e0b02f'); ell(c, 30, 35, 1.6, 1.6, '#fff'); return; }
    if (has(v, '证件')) { fillR(c, 15, 12, 34, 32, 3, '#e8edf5'); fillR(c, 19, 18, 11, 14, 2, '#a8b8cc'); line(c, 34, 20, 45, 20, '#5a6270', 1.6); line(c, 34, 25, 45, 25, '#5a6270', 1.6); line(c, 34, 30, 42, 30, '#5a6270', 1.6); fillR(c, 15, 12, 34, 5, 0, '#2f5d9e'); return; }
    if (has(v, '笔记本') || has(v, '平板')) { fillR(c, 13, 14, 38, 26, 3, '#5a6270'); fillR(c, 16, 17, 32, 20, 1.5, '#8fb6dd'); fillR(c, 10, 41, 44, 4, 2, '#8a93a0'); return; }
    if (has(v, '电子')) { fillR(c, 14, 16, 36, 22, 5, '#2a303c'); fillR(c, 18, 20, 28, 14, 2, '#7ac0a0'); ell(c, 22, 34, 1.5, 1.5, '#e0b02f'); ell(c, 27, 34, 1.5, 1.5, '#e04a4a'); return; }
    if (has(v, '钥匙')) { c.strokeStyle = '#b9c0c9'; c.lineWidth = 3; c.beginPath(); c.arc(18, 18, 7, 0, TAU); c.stroke(); line(c, 23, 23, 46, 46, '#b9c0c9', 3.4); line(c, 38, 38, 44, 32, '#b9c0c9', 2.6); line(c, 42, 42, 48, 36, '#b9c0c9', 2.6); return; }
    if (has(v, '雨伞')) { c.fillStyle = '#2f5d9e'; c.beginPath(); c.arc(32, 26, 22, Math.PI, TAU); c.fill(); line(c, 32, 26, 32, 46, '#5a4632', 2.6); c.strokeStyle = '#5a4632'; c.lineWidth = 2.6; c.beginPath(); c.arc(28, 46, 4, 0, Math.PI); c.stroke(); line(c, 32, 4, 32, 10, '#5a4632', 2.6); return; }
    if (has(v, '口罩')) { fillR(c, 14, 16, 36, 24, 8, '#9fc4e0'); line(c, 14, 22, 8, 18, '#cfd6e0', 1.8); line(c, 50, 22, 56, 18, '#cfd6e0', 1.8); return; }
    if (has(v, '手套')) { fillR(c, 20, 16, 26, 26, 6, '#3a4a63'); fillR(c, 16, 12, 7, 16, 3, '#3a4a63'); fillR(c, 24, 10, 6, 12, 3, '#3a4a63'); fillR(c, 31, 10, 6, 12, 3, '#3a4a63'); fillR(c, 38, 12, 6, 12, 3, '#3a4a63'); return; }
    if (has(v, '帽子')) { iconHat(c, ''); return; }
    if (has(v, '水杯') || has(v, '瓶')) {
      fillR(c, 24, 16, 16, 32, 4, has(v, '瓶') ? '#8fb6dd' : '#5b8ac4'); fillR(c, 26, 9, 12, 8, 2, '#2a303c');
      if (has(v, '瓶')) { line(c, 40, 22, 40, 42, 'rgba(255,255,255,.5)', 2); fillR(c, 24, 28, 16, 8, 0, '#eef1f5'); }
      return;
    }
    if (has(v, '工具')) { line(c, 16, 44, 40, 14, '#8a6a48', 5); c.fillStyle = '#b9c0c9'; c.beginPath(); c.moveTo(36, 10); c.quadraticCurveTo(48, 10, 46, 22); c.lineTo(38, 16); c.closePath(); c.fill(); return; }
    if (has(v, '现金')) { fillR(c, 12, 16, 40, 24, 4, '#8a9a7a'); fillR(c, 16, 20, 15, 16, 2, '#c9d2b8'); text(c, '¥', 39, 29, 13, '#e8edf5'); return; }
    if (has(v, '箱')) { fillR(c, 12, 18, 40, 28, 4, g); fillR(c, 12, 26, 40, 4, 0, lt); fillR(c, 29, 16, 6, 8, 2, yl); return; }
    fillR(c, 14, 16, 36, 30, 6, g); fillR(c, 14, 16, 36, 8, 6, lt);
  }
  function iconShape(c, v) {
    c.fillStyle = '#5b7aa3';
    c.beginPath();
    if (has(v, '圆')) c.arc(32, 27, 15, 0, TAU);
    else if (has(v, '方')) rrp(c, 16, 11, 32, 32, 4);
    else if (has(v, '长')) rrp(c, 12, 18, 40, 18, 4);
    else if (has(v, '椭圆')) c.ellipse(32, 27, 18, 11, 0, 0, TAU);
    else if (has(v, '不规')) { c.moveTo(14, 22); c.lineTo(28, 12); c.lineTo(48, 18); c.lineTo(50, 34); c.lineTo(36, 44); c.lineTo(20, 38); c.closePath(); }
    else { c.arc(32, 27, 14, 0, TAU); }
    c.fill(); strokeR(c, 14, 13, 36, 28, 6, 'rgba(23,38,74,.1)', 1);
  }
  function iconMaterial(c, v) {
    if (has(v, '金属')) { for (var i = 0; i < 6; i++) fillR(c, 10 + i * 7.4, 10, 5.4, 34, 1.5, i % 2 ? '#c9d2dc' : '#9fa9b6'); return; }
    if (has(v, '玻璃')) { fillR(c, 12, 10, 40, 34, 6, '#d8eaf5'); line(c, 18, 36, 40, 16, '#fff', 3); strokeR(c, 12, 10, 40, 34, 6, '#9fc0d8', 1.4); return; }
    if (has(v, '皮革')) { fillR(c, 12, 10, 40, 34, 8, '#7a4a2c'); for (var j = 0; j < 5; j++) line(c, 14, 16 + j * 6, 50, 16 + j * 6, '#5c3420', 1.2); line(c, 14, 12, 50, 42, '#9a6a48', 2); return; }
    if (has(v, '帆布') || has(v, '织物')) { fillR(c, 12, 10, 40, 34, 8, '#4a5a3c'); for (var k = 0; k < 6; k++) { line(c, 12 + k * 7, 10, 12 + k * 7, 44, '#3a4a2c', 1.2); line(c, 12, 12 + k * 5.4, 52, 12 + k * 5.4, '#3a4a2c', 1.2); } return; }
    if (has(v, '木质')) { fillR(c, 12, 10, 40, 34, 6, '#9a6a3a'); for (var m = 0; m < 5; m++) line(c, 13, 14 + m * 6.5, 51, 14 + m * 6.5, '#7a4e26', 1.4); ell(c, 24, 22, 3, 2, '#7a4e26'); return; }
    if (has(v, '纸质')) { fillR(c, 14, 10, 36, 34, 2, '#e8dcc0'); for (var n = 0; n < 4; n++) line(c, 19, 17 + n * 6, 45, 17 + n * 6, '#b8a888', 1.2); return; }
    fillR(c, 12, 10, 40, 34, 8, '#6a86a8'); fillR(c, 16, 14, 14, 8, 4, 'rgba(255,255,255,.4)');
  }
  function iconEnv(c, v) {
    fillR(c, 0, 0, 64, 54, 0, '#dfe8f4');
    if (has(v, '室内') || has(v, '房间')) { fillR(c, 8, 8, 48, 34, 3, '#cfd6e0'); fillR(c, 8, 36, 48, 12, 0, '#9a7a58'); fillR(c, 14, 14, 12, 12, 2, '#9cc0e8'); fillR(c, 36, 18, 16, 14, 2, '#6a6f78'); return; }
    if (has(v, '商铺') || has(v, '便利店')) { fillR(c, 6, 16, 52, 30, 2, '#c9d2dc'); fillR(c, 14, 26, 16, 20, 1, '#bfe0ff'); fillR(c, 34, 28, 18, 8, 1, '#bfe0ff'); fillR(c, 6, 12, 52, 6, 1, '#c23b3b'); fillR(c, 8, 8, 48, 5, 1, '#eef1f5'); return; }
    if (has(v, '办公室')) { fillR(c, 8, 10, 48, 32, 2, '#e4e9f0'); fillR(c, 14, 30, 28, 5, 2, '#8a6a48'); fillR(c, 17, 35, 3, 8, 1, '#5a6270'); fillR(c, 36, 35, 3, 8, 1, '#5a6270'); fillR(c, 22, 22, 16, 8, 1, '#2a303c'); return; }
    if (has(v, '工地')) { fillR(c, 0, 38, 64, 16, 0, '#a89070'); fillR(c, 10, 18, 6, 24, 0, '#d9a92b'); fillR(c, 16, 20, 26, 4, 1, '#d9a92b'); fillR(c, 34, 12, 4, 30, 0, '#b9c0c9'); line(c, 38, 12, 54, 24, '#b9c0c9', 2); line(c, 20, 42, 44, 42, '#e04a4a', 3); return; }
    if (has(v, '公园')) { fillR(c, 0, 38, 64, 16, 0, '#7aa86a'); ell(c, 22, 22, 11, 10, '#4a8a52'); fillR(c, 20, 30, 4, 10, 0, '#6a4a2a'); ell(c, 44, 26, 9, 8, '#3a7a4a'); fillR(c, 42, 32, 4, 8, 0, '#6a4a2a'); return; }
    if (has(v, '乡村')) { fillR(c, 0, 36, 64, 18, 0, '#8aa85a'); fillR(c, 14, 20, 22, 16, 1, '#e8dcc0'); c.fillStyle = '#8a4a3a'; c.beginPath(); c.moveTo(10, 20); c.lineTo(25, 10); c.lineTo(40, 20); c.closePath(); c.fill(); fillR(c, 42, 26, 3, 12, 0, '#6a4a2a'); ell(c, 44, 22, 8, 7, '#4a8a52'); return; }
    if (has(v, '公路')) { fillR(c, 0, 0, 64, 54, 0, '#9cc0e8'); fillR(c, 10, 28, 44, 26, 0, '#4a5058'); line(c, 32, 30, 32, 38, '#e8edf5', 2.4); line(c, 32, 44, 32, 52, '#e8edf5', 2.4); return; }
    if (has(v, '停车')) { fillR(c, 8, 10, 48, 36, 6, '#2f5d9e'); text(c, 'P', 32, 28, 24, '#fff'); return; }
    if (has(v, '车站')) { fillR(c, 0, 40, 64, 14, 0, '#8a93a0'); fillR(c, 10, 12, 44, 8, 2, '#e04a4a'); fillR(c, 8, 20, 48, 22, 2, '#c9d2dc'); for (var i = 0; i < 4; i++) fillR(c, 12 + i * 11, 25, 8, 8, 1, '#8fb6dd'); return; }
    if (has(v, '码头')) { fillR(c, 0, 0, 64, 38, 0, '#bfd8ec'); fillR(c, 0, 34, 64, 20, 0, '#4a8ab8'); c.fillStyle = '#6a5a48'; c.beginPath(); c.moveTo(12, 28); c.lineTo(50, 28); c.lineTo(44, 38); c.lineTo(18, 38); c.closePath(); c.fill(); line(c, 30, 18, 30, 28, '#eef1f5', 2); return; }
    if (has(v, '野外')) { fillR(c, 0, 0, 64, 54, 0, '#cfe2f4'); c.fillStyle = '#7a9a6a'; c.beginPath(); c.moveTo(4, 42); c.lineTo(22, 16); c.lineTo(40, 42); c.closePath(); c.fill(); c.fillStyle = '#5a7a5a'; c.beginPath(); c.moveTo(28, 42); c.lineTo(46, 20); c.lineTo(62, 42); c.closePath(); c.fill(); return; }
    if (has(v, '娱乐')) { fillR(c, 0, 0, 64, 54, 0, '#2a2440'); fillR(c, 10, 12, 44, 10, 3, '#d83434'); fillR(c, 10, 24, 20, 22, 3, '#4a3a6a'); fillR(c, 34, 24, 20, 22, 3, '#3a2a5a'); line(c, 16, 14, 48, 14, '#f2e14a', 2); ell(c, 22, 34, 4, 4, '#f2e14a'); ell(c, 42, 36, 4, 4, '#4ae0e8'); return; }
    if (has(v, '餐厅') || has(v, '饭店')) { fillR(c, 0, 0, 64, 54, 0, '#e8dcc8'); fillR(c, 12, 30, 40, 8, 4, '#7a5233'); fillR(c, 18, 38, 4, 10, 1, '#5a3a20'); fillR(c, 42, 38, 4, 10, 1, '#5a3a20'); ell(c, 26, 26, 6, 3, '#eef1f5'); ell(c, 38, 26, 6, 3, '#c23b3b'); return; }
    if (has(v, '巷')) { fillR(c, 0, 0, 64, 54, 0, '#5a6270'); fillR(c, 4, 6, 22, 48, 0, '#3a4250'); fillR(c, 42, 6, 18, 48, 0, '#4a5260'); fillR(c, 26, 8, 16, 46, 0, '#8a93a0'); line(c, 34, 10, 34, 48, '#cfd6e0', 1.4); return; }
    /* 街道默认 */
    fillR(c, 0, 0, 64, 54, 0, '#9cc0e8'); fillR(c, 6, 12, 16, 28, 1, '#8a96a8'); fillR(c, 24, 8, 16, 32, 1, '#b3bccb'); fillR(c, 42, 14, 16, 26, 1, '#7a8698'); fillR(c, 0, 40, 64, 14, 0, '#4a5058');
  }
  function iconTime(c, v) {
    var sky = '#8fc0ea', sun = '#f2c94a', y = 22;
    if (has(v, '清晨')) { sky = '#f2c4a0'; sun = '#f2a04a'; y = 38; }
    else if (has(v, '正午')) { sky = '#6fb4ee'; sun = '#fff2a0'; y = 14; }
    else if (has(v, '傍晚')) { sky = '#7a5a8a'; sun = '#f29a5a'; y = 38; }
    else if (has(v, '夜') || has(v, '深夜')) { sky = '#141c34'; sun = '#e8edf5'; y = 16; }
    fillR(c, 0, 0, 64, 54, 0, sky);
    ell(c, 32, y, 9, 9, sun);
    if (has(v, '夜') || has(v, '深夜')) { fillR(c, 6, 30, 10, 24, 0, '#0e1426'); fillR(c, 20, 22, 12, 32, 0, '#18203a'); fillR(c, 36, 30, 12, 24, 0, '#0e1426'); fillR(c, 50, 26, 10, 28, 0, '#18203a'); for (var i = 0; i < 6; i++) fillR(c, 22 + (i % 2) * 4, 28 + Math.floor(i / 2) * 7, 3, 4, 0, '#ffe08a'); if (has(v, '深夜')) { ell(c, 48, 12, 1.2, 1.2, '#fff'); ell(c, 12, 10, 1.2, 1.2, '#fff'); } }
    else { fillR(c, 8, 34, 14, 20, 0, '#5a6a82'); fillR(c, 26, 30, 14, 24, 0, '#6a7a92'); fillR(c, 44, 36, 12, 18, 0, '#4a5a72'); }
  }
  function iconWeather(c, v) {
    fillR(c, 0, 0, 64, 54, 0, '#a8c8e8');
    if (has(v, '晴')) { ell(c, 32, 27, 12, 12, '#f2c94a'); for (var i = 0; i < 8; i++) { var a = i / 8 * TAU; line(c, 32 + Math.cos(a) * 15, 27 + Math.sin(a) * 15, 32 + Math.cos(a) * 20, 27 + Math.sin(a) * 20, '#f2c94a', 2); } return; }
    if (has(v, '雨')) { ell(c, 22, 20, 10, 8, '#dfe6ee'); ell(c, 34, 17, 10, 9, '#eef2f6'); ell(c, 42, 22, 8, 7, '#cfd8e2'); for (var j = 0; j < 6; j++) line(c, 14 + j * 7, 32, 10 + j * 7, 44, '#4a8ad8', 2); return; }
    if (has(v, '雪')) { ell(c, 24, 18, 10, 8, '#eef2f6'); ell(c, 38, 20, 10, 9, '#dfe6ee'); for (var k = 0; k < 8; k++) ell(c, 10 + k * 6.4, 34 + (k % 3) * 5, 2, 2, '#fff'); return; }
    if (has(v, '雾')) { for (var m = 0; m < 4; m++) fillR(c, 6, 14 + m * 9, 52, 4, 2, 'rgba(238,242,246,.85)'); return; }
    if (has(v, '风')) { for (var n = 0; n < 3; n++) { c.strokeStyle = '#dfe6ee'; c.lineWidth = 2.2; c.beginPath(); c.moveTo(10, 16 + n * 10); c.bezierCurveTo(30, 10 + n * 10, 44, 22 + n * 10, 52, 16 + n * 10); c.stroke(); } return; }
    if (has(v, '多云')) { ell(c, 26, 26, 10, 10, '#f2c94a'); ell(c, 34, 24, 11, 9, '#dfe6ee'); ell(c, 42, 27, 9, 8, '#cfd8e2'); return; }
    ell(c, 24, 22, 11, 9, '#c0cad6'); ell(c, 38, 21, 11, 9, '#aab6c4'); ell(c, 32, 27, 12, 8, '#b8c3d0');
  }
  function iconLighting(c, v) {
    fillR(c, 0, 0, 64, 54, 0, '#1a2234');
    var lc = has(v, '路') ? '#ffe08a' : (has(v, '霓虹') ? '#ff5ad0' : (has(v, '火') ? '#ff8a3a' : (has(v, '昏暗') ? '#8a93a8' : (has(v, '强') ? '#fffbe0' : '#ffe8b0'))));
    ell(c, 32, 14, 7, 7, lc);
    c.strokeStyle = lc; c.lineWidth = 1.6; c.globalAlpha = 0.75;
    for (var i = 0; i < 5; i++) { var a = Math.PI * 0.12 + i * Math.PI * 0.19; c.beginPath(); c.moveTo(32 + Math.cos(a) * 9, 14 + Math.sin(a) * 9); c.lineTo(32 + Math.cos(a) * 24, 14 + Math.sin(a) * 24); c.stroke(); }
    c.globalAlpha = 1;
    if (has(v, '路')) { fillR(c, 29, 20, 6, 14, 0, '#5a6270'); }
    if (has(v, '霓虹')) { fillR(c, 8, 34, 12, 6, 1, '#4ae0e8'); fillR(c, 24, 38, 14, 6, 1, '#f2e14a'); fillR(c, 44, 34, 12, 6, 1, '#ff5ad0'); }
    if (has(v, '昏暗')) { fillR(c, 0, 36, 64, 18, 0, 'rgba(10,14,24,.55)'); }
    if (has(v, '自然光')) { ell(c, 48, 40, 8, 8, 'rgba(255,240,200,.6)'); }
  }
  function iconGround(c, v) {
    if (has(v, '木')) { fillR(c, 6, 12, 52, 30, 3, '#9a6a3a'); for (var i = 1; i < 4; i++) line(c, 6, 12 + i * 7.5, 58, 12 + i * 7.5, '#7a4e26', 1.4); line(c, 22, 12, 22, 42, '#7a4e26', 1.2); line(c, 44, 12, 44, 42, '#7a4e26', 1.2); return; }
    if (has(v, '砖') || has(v, '瓷砖')) { fillR(c, 6, 12, 52, 30, 3, '#c9cdd2'); for (var j = 0; j < 3; j++) for (var k = 0; k < 5; k++) strokeR(c, 8 + k * 10, 14 + j * 9, 9, 8, 1, '#9aa0a8', 1); return; }
    if (has(v, '草')) { fillR(c, 6, 12, 52, 30, 3, '#5a8a4a'); for (var m = 0; m < 14; m++) line(c, 10 + (m * 11) % 46, 40, 12 + (m * 11) % 46, 26 + (m % 3) * 3, '#3a6a32', 1.4); return; }
    if (has(v, '泥')) { fillR(c, 6, 12, 52, 30, 3, '#8a7253'); for (var n = 0; n < 8; n++) ell(c, 12 + (n * 13) % 42, 20 + (n * 7) % 18, 4, 2.4, '#6a5638'); return; }
    if (has(v, '地毯')) { fillR(c, 6, 12, 52, 30, 3, '#7a3a3a'); for (var p = 0; p < 4; p++) strokeR(c, 10 + p * 11, 16, 9, 22, 2, '#a85a5a', 1.4); return; }
    if (has(v, '台阶')) { fillR(c, 6, 12, 52, 30, 3, '#9aa0a8'); fillR(c, 10, 16, 18, 10, 2, '#c9cdd2'); fillR(c, 32, 16, 18, 10, 2, '#b8bcc2'); fillR(c, 10, 30, 18, 8, 2, '#8a8f96'); fillR(c, 32, 30, 18, 8, 2, '#c9cdd2'); return; }
    if (has(v, '水泥')) { fillR(c, 6, 12, 52, 30, 3, '#a8adb4'); for (var q = 0; q < 6; q++) line(c, 10 + q * 8, 14, 14 + q * 8, 40, 'rgba(120,126,134,.2)', 1.2); return; }
    /* 柏油路 */
    fillR(c, 6, 12, 52, 30, 3, '#4a5058'); line(c, 30, 14, 30, 26, '#e8edf5', 2.4); line(c, 30, 32, 30, 40, '#e8edf5', 2.4);
  }
  function iconAtmosphere(c, v) {
    var a = '#7a9ac8', b = '#2f4a7a';
    if (has(v, '紧张') || has(v, '混乱')) { a = '#c86a4a'; b = '#5a1f1f'; }
    else if (has(v, '昏暗')) { a = '#3a4258'; b = '#12161f'; }
    else if (has(v, '拥挤')) { a = '#b08a5a'; b = '#5a3a2a'; }
    else if (has(v, '空旷')) { a = '#a8c8e0'; b = '#4a6a8a'; }
    var g = c.createLinearGradient(0, 0, 64, 54); g.addColorStop(0, a); g.addColorStop(1, b); c.fillStyle = g; rrp(c, 6, 8, 52, 38, 8); c.fill();
    if (has(v, '紧张') || has(v, '混乱')) { line(c, 14, 30, 24, 20, '#fff', 2.6); line(c, 24, 20, 32, 34, '#fff', 2.6); line(c, 32, 34, 42, 18, '#fff', 2.6); line(c, 42, 18, 50, 30, '#fff', 2.6); }
    else if (has(v, '平静')) { line(c, 14, 26, 26, 26, '#fff', 2); line(c, 26, 26, 34, 22, '#fff', 2); line(c, 34, 22, 44, 22, '#fff', 2); }
    else if (has(v, '拥挤')) { ell(c, 20, 30, 5, 5, '#fff'); ell(c, 30, 26, 5, 5, '#fff'); ell(c, 40, 30, 5, 5, '#fff'); ell(c, 50, 27, 4, 4, '#fff'); }
    else if (has(v, '空旷')) { line(c, 10, 40, 54, 40, '#fff', 1.6); ell(c, 48, 16, 4, 4, '#fff'); }
    else if (has(v, '昏暗')) { ell(c, 44, 18, 5, 5, '#c9d2e0'); }
    else { ell(c, 32, 27, 8, 8, 'rgba(255,255,255,.6)'); }
  }
  function iconEntityKind(c, v) {
    if (has(v, 'vehicle') || has(v, '车')) { iconVehicleType(c, '轿车'); return; }
    if (has(v, 'evidence') || has(v, '物')) { iconCategory(c, ''); return; }
    /* 人物 */
    ell(c, 32, 16, 8, 8, '#e8c09a'); fillR(c, 16, 26, 32, 24, 9, '#4a5a78');
  }
  function iconRole(c, v) {
    var colr = has(v, '嫌疑') ? '#c23b3b' : (has(v, '被害') ? '#5a6a8a' : (has(v, '目击') ? '#3a8a5c' : (has(v, '民警') ? '#2f5d9e' : '#4a5a78')));
    ell(c, 32, 17, 8, 8, '#e8c09a'); fillR(c, 16, 27, 32, 22, 9, colr);
    if (has(v, '嫌疑')) { text(c, '?', 44, 38, 16, '#fff'); }
    else if (has(v, '民警')) { fillR(c, 25, 14, 14, 5, 2, '#eef1f5'); ell(c, 32, 17, 2.4, 2.4, '#e0b02f'); }
  }
  function iconAction(c, v) {
    ell(c, 32, 14, 7, 7, '#e8c09a');
    if (has(v, '奔跑') || has(v, '逃跑')) { fillR(c, 27, 21, 10, 16, 4, '#4a5a78'); line(c, 30, 36, 20, 47, '#34445c', 4); line(c, 35, 36, 45, 44, '#34445c', 4); line(c, 27, 26, 16, 22, '#4a5a78', 4); line(c, 37, 26, 48, 30, '#4a5a78', 4); return; }
    if (has(v, '倒地')) { ell(c, 18, 37, 7, 7, '#e8c09a'); fillR(c, 24, 33, 26, 10, 4, '#4a5a78'); line(c, 48, 35, 56, 44, '#34445c', 4); return; }
    if (has(v, '蹲')) { ell(c, 32, 22, 7, 7, '#e8c09a'); fillR(c, 25, 28, 14, 14, 5, '#4a5a78'); line(c, 28, 41, 24, 49, '#34445c', 4); line(c, 36, 41, 42, 49, '#34445c', 4); return; }
    if (has(v, '坐')) { ell(c, 28, 20, 7, 7, '#e8c09a'); fillR(c, 23, 26, 11, 14, 4, '#4a5a78'); fillR(c, 32, 34, 14, 6, 2, '#34445c'); line(c, 45, 38, 45, 49, '#34445c', 4); return; }
    fillR(c, 26, 21, 12, 18, 5, '#4a5a78'); line(c, 29, 38, 29, 50, '#34445c', 4); line(c, 35, 38, 35, 50, '#34445c', 4);
    if (has(v, '持刀')) { line(c, 38, 27, 52, 16, '#c9d2dc', 3); line(c, 36, 29, 40, 26, '#5a3a2a', 3.4); }
    else if (has(v, '持枪')) { fillR(c, 38, 24, 16, 5, 1, '#1c1e22'); fillR(c, 38, 28, 5, 7, 1, '#1c1e22'); }
    else if (has(v, '挥')) { line(c, 37, 25, 50, 16, '#4a5a78', 4); }
    else { line(c, 27, 26, 17, 34, '#4a5a78', 4); line(c, 37, 26, 47, 34, '#4a5a78', 4); }
  }
  function iconFacing(c, v) {
    ell(c, 32, 16, 7, 7, '#e8c09a'); fillR(c, 22, 24, 20, 20, 7, '#4a5a78');
    var ang = has(v, '背面') || has(v, '背对') ? -Math.PI / 2 : (has(v, '右') ? 0 : (has(v, '左') ? Math.PI : Math.PI / 2));
    c.save(); c.translate(32, 44); c.rotate(ang); c.fillStyle = '#2f6be0'; c.beginPath(); c.moveTo(10, 0); c.lineTo(-5, -5); c.lineTo(-1, 0); c.lineTo(-5, 5); c.closePath(); c.fill(); c.restore();
    if (has(v, '背面') || has(v, '背对')) { fillR(c, 25, 25, 14, 12, 5, '#3a4a66'); }
  }
  function iconPosition(c, v) {
    fillR(c, 8, 8, 48, 36, 5, '#dfe6ef'); strokeR(c, 8, 8, 48, 36, 5, 'rgba(23,38,74,.18)', 1.2);
    var x = has(v, '左') ? 18 : (has(v, '右') ? 46 : 32);
    var y = has(v, '远景') || has(v, '背景') ? 18 : (has(v, '前景') ? 38 : 28);
    if (has(v, '中景')) y = 28;
    ell(c, x, y, 5.5, 5.5, '#c23b3b'); ell(c, x, y - 8, 3, 3, '#c23b3b');
  }
  function iconFallback(c, v) {
    var h = hash(S(v)); var hue = h % 360;
    var g = c.createLinearGradient(8, 8, 56, 46);
    g.addColorStop(0, 'hsl(' + hue + ',42%,72%)'); g.addColorStop(1, 'hsl(' + ((hue + 40) % 360) + ',38%,52%)');
    c.fillStyle = g; rrp(c, 10, 8, 44, 38, 9); c.fill();
    var t = S(v).replace(/\s+/g, '');
    text(c, t.slice(0, t.length > 3 ? 2 : t.length), 32, 27, t.length > 3 ? 16 : 20, '#fff');
  }

  var PAINTERS = {
    color: iconColor, color2: iconColor, skin_tone: function (c, v) { ell(c, 32, 27, 16, 16, colHex(v, '#e0b48f')); ell(c, 25, 20, 4, 4, 'rgba(255,255,255,.35)'); },
    hair_color: iconHairColor, eye_color: iconEyeColor, gender: iconGender, age_range: iconAge, face_shape: iconFaceShape,
    forehead: iconForehead, hair_style: iconHairStyle, hairline: iconHairline, eyebrows: iconEyebrows, eyes: iconEyes,
    eyelids: iconEyelids, nose: iconNose, mouth: iconMouth, lips: iconLips, ears: iconEars, teeth: iconTeeth,
    beard: iconBeard, mustache: iconMustache, glasses: iconGlasses, hat: iconHat, mask: iconMask, build: iconBuild,
    expression: iconExpression, clothing_style: iconClothing, clothing_pattern: iconClothPattern, shoes_type: iconShoes,
    bag_style: iconBag, vehicle_type: iconVehicleType, pattern: iconPattern, windows: carGlass, wheels: iconWheels,
    lights: iconLights, roof_sign: iconRoofSign, damage: iconDamage, direction: iconDirection, size: iconSize,
    category: iconCategory, shape: iconShape, material: iconMaterial, env_type: iconEnv, time_of_day: iconTime,
    weather: iconWeather, lighting: iconLighting, ground: iconGround, atmosphere: iconAtmosphere,
    kind: iconEntityKind, role: iconRole, action: iconAction, facing: iconFacing, position: iconPosition
  };

  function drawIcon(cv, key, val) {
    var c = cv.getContext('2d');
    c.setTransform(1, 0, 0, 1, 0, 0); c.clearRect(0, 0, cv.width, cv.height);
    var sx = cv.width / 64, sy = cv.height / 54;
    c.save(); c.scale(sx, sy); c.lineJoin = 'round';
    /* 卡片底 */
    fillR(c, 0, 0, 64, 54, 0, '#eef2f8');
    try {
      if (val === '' || val == null) {
        c.strokeStyle = '#a8b3c4'; c.lineWidth = 2; c.setLineDash([4, 4]); strokeR(c, 15, 12, 34, 30, 8, '#b8c2d2', 1.8); c.setLineDash([]);
        line(c, 23, 27, 41, 27, '#9aa5b8', 2.4);
      } else {
        var fn = PAINTERS[key] || iconFallback;
        fn(c, S(val));
      }
    } catch (e) { iconFallback(c, S(val)); }
    c.restore();
  }

  /* ---------- 样式 ---------- */
  var STYLE_ID = 'xzPortraitPickerStyle';
  function injectStyle() {
    if (document.getElementById(STYLE_ID)) return;
    var st = document.createElement('style'); st.id = STYLE_ID;
    st.textContent = [
      '.pt-pk-list{display:flex;flex-direction:column;gap:0;min-width:0;max-width:100%}',
      '#xzPortraitLayer .pt-wrap .pt-card{width:auto;height:auto;min-width:0;min-height:0;flex:none;overflow:visible;border-radius:12px;box-shadow:none;background:#f8fafc;border:1px solid rgba(23,38,74,.09);padding:8px 10px}',
      '.pt-card{min-width:0}',
      '.pt-pk-row{display:flex;gap:6px;align-items:flex-start;padding:4px 0;border-bottom:1px dashed rgba(23,38,74,.07);min-width:0;max-width:100%}',
      '.pt-pk-row:last-child{border-bottom:0}',
      '.pt-pk-head{flex:none;width:74px;display:flex;flex-direction:column;align-items:flex-end;gap:2px;padding-top:6px}',
      '.pt-pk-lab{font-size:11px;color:#4b5675;text-align:right;line-height:1.25;word-break:break-word}',
      '.pt-pk-edit{font-size:9.5px;color:#4a53c0;border:1px solid rgba(124,92,255,.25);background:rgba(124,92,255,.06);border-radius:6px;padding:0 5px;cursor:pointer;line-height:15px}',
      '.pt-pk-strip{flex:1 1 0;width:0;min-width:0;max-width:100%;display:flex;gap:5px;overflow-x:auto;overflow-y:hidden;padding:2px 2px 5px;scrollbar-width:thin;scrollbar-color:rgba(47,107,224,.35) transparent}',
      '.pt-pk-strip::-webkit-scrollbar{height:6px}',
      '.pt-pk-strip::-webkit-scrollbar-thumb{background:rgba(47,107,224,.3);border-radius:3px}',
      '.pt-pk-card{flex:none;width:62px;border:1.5px solid rgba(23,38,74,.10);border-radius:10px;background:#fff;padding:3px 2px 2px;display:flex;flex-direction:column;align-items:center;gap:1px;cursor:pointer;position:relative;font-family:inherit}',
      '.pt-pk-card:hover{border-color:rgba(47,107,224,.55);background:#f7faff}',
      '.pt-pk-card.on{border-color:#2f6be0;background:#eef4ff;box-shadow:0 0 0 2px rgba(47,107,224,.16)}',
      '.pt-pk-card.on::after{content:"✓";position:absolute;right:2px;top:2px;font-size:9px;color:#fff;background:#2f6be0;width:13px;height:13px;border-radius:7px;line-height:13px;text-align:center}',
      '.pt-pk-cv{width:54px;height:46px;border-radius:7px;display:block}',
      '.pt-pk-txt{font-size:9.5px;color:#2c3550;max-width:58px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;line-height:14px}',
      '.pt-pk-inprow{display:none;flex:1 1 0;min-width:0;max-width:100%}',
      '.pt-pk-inprow.on{display:flex}',
      '.pt-pk-inp{flex:1;height:26px;border:1px solid rgba(23,38,74,.14);border-radius:7px;padding:0 8px;font-size:12px;color:#16203a;background:#fff;font-family:inherit;min-width:0;box-sizing:border-box}',
      '.pt-pk-textrow{flex:1;min-width:0;display:flex;padding:3px 0}',
      '.pt-tuning{display:grid;grid-template-columns:minmax(0,1fr) minmax(0,1fr);gap:4px 12px;width:100%;min-width:0}',
      '.pt-tune-row{display:flex;align-items:center;gap:5px;min-width:0;overflow:hidden}',
      '.pt-tune-lab{flex:none;width:42px;font-size:10.5px;color:#4b5675;text-align:right;white-space:nowrap}',
      '.pt-tune-rng{flex:1 1 0;width:0;min-width:0;height:16px;accent-color:#2f6be0;cursor:pointer}',
      '.pt-tune-val{flex:none;width:36px;font-size:10px;color:#25305a;text-align:right;font-variant-numeric:tabular-nums}',
      '.pt-tune-reset{font-size:10px;color:#4a53c0;border:1px solid rgba(124,92,255,.25);background:rgba(124,92,255,.06);border-radius:6px;padding:1px 7px;cursor:pointer}',
      '.pt-stage-head{display:flex;align-items:center;justify-content:space-between;gap:8px}',
      '.pt-3d-host{width:520px;height:520px;margin:0 auto;border-radius:14px;overflow:hidden;border:1px solid rgba(23,38,74,.12);box-shadow:0 8px 26px rgba(50,70,130,.12);background:#232830}',
      '.pt-3d-host canvas{border-radius:14px!important}',
      '.pt-canvas.wide{width:520px;height:320px}',
      '.pt-cv-wide .pt-3d-host{height:320px}',
      '.pt-pk-tip{font-size:10.5px;color:#5b6b82;line-height:1.45;margin:2px 0 4px}'
    ].join('');
    document.head.appendChild(st);
  }

  function normOpts(opt) {
    return (opt || []).map(function (o) {
      if (o && typeof o === 'object') return { v: S(o.v), l: S(o.l == null ? o.v : o.l) };
      return { v: S(o), l: S(o) };
    });
  }

  /* ---------- 图示卡片表单 ---------- */
  function buildFields(container, fields, obj, onPick) {
    injectStyle();
    container.innerHTML = '';
    container.classList.add('pt-pk-list');
    (fields || []).forEach(function (d) {
      var k = d[0], lab = d[1], opts = d[2];
      var row = document.createElement('div'); row.className = 'pt-pk-row'; row.setAttribute('data-k', k);
      var head = document.createElement('div'); head.className = 'pt-pk-head';
      var lt = document.createElement('div'); lt.className = 'pt-pk-lab'; lt.textContent = lab; lt.title = lab;
      head.appendChild(lt);
      var mEdit = null, inpRow = null, inp = null;
      if (opts) {
        mEdit = document.createElement('button'); mEdit.type = 'button'; mEdit.className = 'pt-pk-edit'; mEdit.textContent = '✎ 自定义'; mEdit.title = '输入自定义/补充描述';
        head.appendChild(mEdit);
      }
      row.appendChild(head);
      function fire() {
        if (onPick) { try { onPick(k, obj[k]); } catch (e0) {} }
      }
      if (opts) {
        var strip = document.createElement('div'); strip.className = 'pt-pk-strip'; row.appendChild(strip);
        inpRow = document.createElement('div'); inpRow.className = 'pt-pk-inprow'; inpRow.style.marginLeft = '80px'; inpRow.style.marginTop = '0';
        inp = document.createElement('input'); inp.className = 'pt-pk-inp'; inp.placeholder = '自定义输入（如：深蓝色夹克）'; inp.value = S(obj[k]);
        inp.addEventListener('input', function () { obj[k] = inp.value; syncSel(); fire(); });
        inpRow.appendChild(inp); row.appendChild(inpRow);
        mEdit.onclick = function () {
          inpRow.classList.toggle('on');
          if (inpRow.classList.contains('on')) { try { inp.focus(); } catch (e1) {} }
        };
        var cards = [];
        function buildCards() {
          strip.innerHTML = ''; cards = [];
          var cur = S(obj[k]);
          var optsN = normOpts(opts);
          var found = false;
          optsN.forEach(function (o) {
            if (o.v === cur) found = true;
            strip.appendChild(makeCard(k, o.v, o.l));
          });
          if (cur && !found) { strip.appendChild(makeCard(k, cur, cur)); }
        }
        function makeCard(key, val, label) {
          var b = document.createElement('button'); b.type = 'button'; b.className = 'pt-pk-card' + (S(obj[k]) === val ? ' on' : '');
          b.title = label;
          var cv = document.createElement('canvas'); cv.className = 'pt-pk-cv'; cv.width = 108; cv.height = 92;
          drawIcon(cv, key, val);
          var tx = document.createElement('span'); tx.className = 'pt-pk-txt'; tx.textContent = val === '' ? '未选' : label;
          b.appendChild(cv); b.appendChild(tx);
          b.onclick = function () {
            obj[key] = val; inp.value = val;
            syncSel(); fire();
          };
          cards.push({ el: b, v: val });
          return b;
        }
        function syncSel() {
          var cur = S(obj[k]);
          cards.forEach(function (c2) { c2.el.classList.toggle('on', c2.v === cur); });
        }
        buildCards();
        var sel = strip.querySelector('.pt-pk-card.on');
        if (sel) setTimeout(function () { try { strip.scrollLeft = Math.max(0, sel.offsetLeft - strip.offsetLeft - 40); } catch (e2) {} }, 0);
        inp.addEventListener('change', function () { buildCards(); });
      } else {
        var tr = document.createElement('div'); tr.className = 'pt-pk-textrow';
        inp = document.createElement('input'); inp.className = 'pt-pk-inp'; inp.value = S(obj[k]); inp.placeholder = '可手动填写，或由 AI 从口述解析填入';
        inp.addEventListener('input', function () { obj[k] = inp.value; fire(); });
        tr.appendChild(inp); row.appendChild(tr);
      }
      container.appendChild(row);
    });
  }

  /* ---------- 微调滑块（位置/大小/角度/脸型比例） ---------- */
  var TUNE_FULL = [
    { k: 'x', l: '位置X', min: -1.5, max: 1.5, step: 0.01, def: 0, fmt: function (v) { return v.toFixed(2); } },
    { k: 'y', l: '位置Y', min: -1.2, max: 1.2, step: 0.01, def: 0, fmt: function (v) { return v.toFixed(2); } },
    { k: 'scale', l: '大小', min: 0.4, max: 1.8, step: 0.01, def: 1, fmt: function (v) { return Math.round(v * 100) + '%'; } },
    { k: 'rotY', l: '水平角度', min: -180, max: 180, step: 1, def: 0, deg: true, fmt: function (v) { return Math.round(v * 180 / Math.PI) + '°'; } },
    { k: 'rotX', l: '俯仰角度', min: -45, max: 45, step: 1, def: 0, deg: true, fmt: function (v) { return Math.round(v * 180 / Math.PI) + '°'; } },
    { k: 'faceW', l: '脸宽', min: 0.85, max: 1.15, step: 0.005, def: 1, suspectOnly: true, fmt: function (v) { return Math.round(v * 100) + '%'; } },
    { k: 'faceH', l: '脸长', min: 0.86, max: 1.14, step: 0.005, def: 1, suspectOnly: true, fmt: function (v) { return Math.round(v * 100) + '%'; } }
  ];
  var TUNE_ENTITY = [
    { k: 'x', l: '位置X', min: -3, max: 3, step: 0.05, def: 0, fmt: function (v) { return v.toFixed(2); } },
    { k: 'y', l: '位置Y', min: -1.5, max: 2, step: 0.05, def: 0, fmt: function (v) { return v.toFixed(2); } },
    { k: 'scale', l: '大小', min: 0.4, max: 2.2, step: 0.05, def: 1, fmt: function (v) { return Math.round(v * 100) + '%'; } },
    { k: 'rotY', l: '角度', min: -180, max: 180, step: 5, def: 0, deg: true, fmt: function (v) { return Math.round(v * 180 / Math.PI) + '°'; } }
  ];
  function buildTune(container, tune, opts, onChange) {
    injectStyle();
    opts = opts || {};
    var specs = opts.specs || (opts.entity ? TUNE_ENTITY : (opts.target === 'scene' ? TUNE_FULL.filter(function (s) { return !s.suspectOnly && s.k !== 'rotX'; }) : (opts.target === 'suspect' ? TUNE_FULL : TUNE_FULL.filter(function (s) { return !s.suspectOnly; }))));
    container.innerHTML = '';
    var head = document.createElement('div'); head.className = 'pt-stage-head'; head.style.marginBottom = '4px';
    var tt = document.createElement('div'); tt.className = 'pt-ct'; tt.style.margin = '0'; tt.textContent = opts.title || '3D 造型微调（位置 / 角度 / 大小）';
    var rst = document.createElement('button'); rst.type = 'button'; rst.className = 'pt-tune-reset'; rst.textContent = '重置';
    head.appendChild(tt); head.appendChild(rst);
    container.appendChild(head);
    var grid = document.createElement('div'); grid.className = 'pt-tuning'; container.appendChild(grid);
    var ctrls = [];
    specs.forEach(function (sp) {
      if (tune[sp.k] == null || !isFinite(Number(tune[sp.k]))) tune[sp.k] = sp.def;
      var row = document.createElement('div'); row.className = 'pt-tune-row';
      var lab = document.createElement('div'); lab.className = 'pt-tune-lab'; lab.textContent = sp.l;
      var rg = document.createElement('input'); rg.type = 'range'; rg.className = 'pt-tune-rng';
      rg.min = sp.deg ? String(Math.round(sp.min * 180 / Math.PI)) : String(sp.min);
      rg.max = sp.deg ? String(Math.round(sp.max * 180 / Math.PI)) : String(sp.max);
      rg.step = sp.deg ? String(sp.step || 1) : String(sp.step);
      var cur = Number(tune[sp.k]);
      rg.value = String(sp.deg ? cur * 180 / Math.PI : cur);
      var vw = document.createElement('div'); vw.className = 'pt-tune-val'; vw.textContent = sp.fmt(cur);
      rg.addEventListener('input', function () {
        var raw = parseFloat(rg.value); if (!isFinite(raw)) raw = sp.def;
        var val = sp.deg ? raw * Math.PI / 180 : raw;
        tune[sp.k] = val; vw.textContent = sp.fmt(val);
        if (onChange) { try { onChange(sp.k, val); } catch (e0) {} }
      });
      row.appendChild(lab); row.appendChild(rg); row.appendChild(vw);
      grid.appendChild(row);
      ctrls.push({ sp: sp, rg: rg, vw: vw });
    });
    rst.onclick = function () {
      ctrls.forEach(function (c2) {
        tune[c2.sp.k] = c2.sp.def;
        c2.rg.value = String(c2.sp.deg ? c2.sp.def * 180 / Math.PI : c2.sp.def);
        c2.vw.textContent = c2.sp.fmt(c2.sp.def);
      });
      if (onChange) { try { onChange('*', null); } catch (e1) {} }
    };
  }

  G.XzPortraitPicker = { buildFields: buildFields, buildTune: buildTune, drawIcon: drawIcon, injectStyle: injectStyle };
})();
