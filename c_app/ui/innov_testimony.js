/* innov_testimony.js - 犀照「言景核验」证言 × 3D 现场物理一致性引擎 前端面板（双端同源）
 * 挂载：案件详情「智能研判」Tab → window.XzTestimony.attachCaseDetail(box, caseId)
 * 后端接口：POST /testimony/verify（JSON 请求 / JSON 响应；基址 (window.__xzApiBase || 'http://127.0.0.1:8766')）
 * 功能：输入一条/多条证人陈述（每行一条，可选「说话人：内容」），
 *       由后端按 case_id 读取当前案件最新 3D 现场与锚点，核查陈述中的可见性 / 位置 / 距离断言，
 *       展示总体一致性评分（0-100）、逐条结果与 claim 明细、跨证言冲突与待澄清项。
 * 安全：所有用户输入与后端文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）。
 */
(function () {
  'use strict';
  if (window.XzTestimony && window.XzTestimony.attachCaseDetail) return;

  var STYLE_ID = 'xzTestimonyStyle';
  var injected = false;

  /* 结果状态 → 中文标签（consistent/questionable/contradicted/unverifiable） */
  var ST_LABEL = { consistent: '一致', questionable: '存疑', contradicted: '矛盾', unverifiable: '待核实' };
  /* claim 类型 → 中文（visibility/location/distance） */
  var CLAIM_TYPE = { visibility: '可见性', location: '位置', distance: '距离' };
  /* claim 类型 → 纯文本符号图标（避免 emoji 字体差异） */
  var CLAIM_ICON = { visibility: '◉', location: '⌖', distance: '↔' };
  /* claim 极性 → 中文（sees/not_sees/is_at/distance） */
  var POLARITY_LABEL = { sees: '看到', not_sees: '未看到', is_at: '位于', distance: '距离' };
  /* 判定顺序：一致 / 存疑 / 矛盾 / 待核实 */
  var ST_ORDER = ['consistent', 'questionable', 'contradicted', 'unverifiable'];

  /* ---- 模拟画像引用（/portrait/list 返回 features 为对象，兼容字符串） ---- */
  var PT_TYPE_CN = { suspect: '嫌疑人画像', vehicle: '车辆画像', evidence: '物证画像', scene: '现场还原图' };
  var PT_ICON = { suspect: '◉', vehicle: '▣', evidence: '◆', scene: '⌂' };
  var PT_FEAT_LABEL = {
    gender: '性别', age_range: '年龄段', face_shape: '脸型', hair_style: '发型', glasses: '眼镜', hat: '帽子',
    mask: '口罩', build: '体型', height: '身高', clothing_top: '上衣', clothing_outer: '外套',
    clothing_bottom: '下装', shoes: '鞋', bag: '背包', scar_mark: '疤痕特征', expression: '表情',
    vehicle_type: '车辆类型', color: '主色', color2: '副色', plate: '车牌', brand_mark: '品牌车标',
    damage: '破损', direction: '方向', size: '尺寸', category: '类别', shape: '形状', material: '材质',
    brand: '品牌型号', env_type: '场景类型', moment: '时间顺序', time_of_day: '时段', weather: '天气',
    lighting: '光线', ground: '地面', environment: '环境', atmosphere: '氛围', title: '标题', summary: '摘要',
    other_notes: '补充'
  };
  var PT_FEAT_ORDER = {
    suspect: ['gender', 'age_range', 'build', 'height', 'face_shape', 'hair_style', 'glasses', 'hat', 'mask', 'clothing_top', 'clothing_outer', 'clothing_bottom', 'shoes', 'bag', 'scar_mark', 'summary', 'other_notes'],
    vehicle: ['vehicle_type', 'color', 'color2', 'plate', 'brand_mark', 'body_style', 'direction', 'damage', 'summary', 'other_notes'],
    evidence: ['category', 'color', 'shape', 'material', 'size', 'brand', 'damage', 'summary', 'other_notes'],
    scene: ['title', 'env_type', 'time_of_day', 'weather', 'lighting', 'ground', 'atmosphere', 'environment', 'summary', 'other_notes']
  };
  /* 画像构图方位 → 归一化 [x, z]（前景 z 更靠近观察者） */
  var PT_POS = {
    '画面左侧前景': [0.22, 0.78], '画面左侧中景': [0.22, 0.62], '画面中央前景': [0.5, 0.8],
    '画面中央': [0.5, 0.68], '画面中央中景': [0.5, 0.62], '画面右侧前景': [0.78, 0.78],
    '画面右侧中景': [0.78, 0.62], '画面远景': [0.5, 0.35], '背景左侧': [0.18, 0.35], '背景右侧': [0.82, 0.35]
  };
  function round2(n) { return Math.round(Number(n) * 100) / 100; }
  function normFeatures(p) {
    var f = p ? p.features : null;
    if (typeof f === 'string') { try { f = JSON.parse(f); } catch (e) { f = {}; } }
    return (f && typeof f === 'object' && !Array.isArray(f)) ? f : {};
  }
  function featPairs(type, f) {
    var order = PT_FEAT_ORDER[type] || PT_FEAT_ORDER.suspect;
    var out = [];
    for (var i = 0; i < order.length; i++) {
      var k = order[i];
      var v = f ? f[k] : null;
      if (v == null) continue;
      var s = String(v).replace(/^\s+|\s+$/g, '');
      if (!s) continue;
      out.push((PT_FEAT_LABEL[k] || k) + '：' + clip(s, 40));
    }
    if (type === 'scene') {
      var ents = Array.isArray(f && f.entities) ? f.entities : [];
      if (ents.length) out.push('实体 ' + ents.length + ' 个');
    }
    return out;
  }
  function featureSummary(p) {
    if (!p || typeof p !== 'object') return '';
    var f = normFeatures(p);
    return featPairs(String(p.target_type || 'suspect'), f).join('；');
  }
  function entitySummary(e) {
    if (!e || typeof e !== 'object') return '';
    var parts = [];
    var nm = String(e.role || '').trim();
    if (e.name) nm += (nm ? '「' : '「') + String(e.name) + '」';
    parts.push(nm || '实体');
    if (e.position) parts.push(String(e.position));
    if (e.action) parts.push(String(e.action));
    if (e.facing) parts.push(String(e.facing));
    if (e.clothing) parts.push('衣着：' + String(e.clothing));
    var ef = (e.features && typeof e.features === 'object' && !Array.isArray(e.features)) ? e.features : {};
    var sub = featPairs(String(e.kind || 'suspect'), ef).slice(0, 3);
    if (sub.length) parts.push(sub.join('，'));
    return parts.join(' · ');
  }
  /* 仅接受合法 base64 的 PNG，避免非法 data URL */
  function pngSrc(b64) {
    if (!b64 || typeof b64 !== 'string') return '';
    var s = b64.replace(/\s+/g, '');
    if (s.length < 64 || !/^[A-Za-z0-9+/]+={0,2}$/.test(s)) return '';
    return 'data:image/png;base64,' + s;
  }
  function makeThumb(p, cls) {
    var box = el('span', cls || 'at-pt-thumb');
    var src = pngSrc(p && p.png_b64);
    if (src) {
      var img = document.createElement('img');
      img.alt = '';
      img.decoding = 'async';
      img.src = src;
      box.appendChild(img);
    } else {
      box.appendChild(el('span', 'at-pt-ph', PT_ICON[p && p.target_type] || '◉'));
    }
    return box;
  }
  function mapPosText(t) {
    var s = String(t == null ? '' : t);
    if (Object.prototype.hasOwnProperty.call(PT_POS, s)) return PT_POS[s];
    if (/背景左侧|左后方/.test(s)) return [0.18, 0.35];
    if (/背景右侧|右后方/.test(s)) return [0.82, 0.35];
    if (/背景|远景|远处/.test(s)) return [0.5, 0.35];
    var x = /左/.test(s) ? 0.25 : (/右/.test(s) ? 0.75 : 0.5);
    var z = /前景|近景|前方/.test(s) ? 0.78 : (/中景/.test(s) ? 0.62 : 0.55);
    return [x, z];
  }
  /* 由画像场景 features.entities 构造 /testimony/verify 的显式 scene（米制 min/max）
   * 尺寸按场景类型取常用房间/室外尺度，实体大小按类型取标准占位尺寸；仅供画像参考，非实测扫描 */
  function buildSceneFromPortrait(p) {
    if (!p || typeof p !== 'object') return null;
    var f = normFeatures(p);
    var ents = Array.isArray(f.entities) ? f.entities : [];
    if (!ents.length) return null;
    var indoor = /室内|房间|办公室|商铺|便利|餐厅/.test(String(f.env_type || ''));
    var W = indoor ? 6 : 9, H = indoor ? 2.8 : 3.4, D = indoor ? 8 : 12;
    var objects = [];
    for (var i = 0; i < ents.length && i < 24; i++) {
      var e = ents[i] || {};
      var kind = String(e.kind || 'suspect');
      var nm = String(e.name || e.role || '').replace(/^\s+|\s+$/g, '') || (PT_TYPE_CN[kind] || '实体');
      var pxz = mapPosText(e.position);
      var cx = pxz[0] * W, cz = pxz[1] * D;
      var sx = 0.6, sy = 1.7, sz = 0.6;
      if (kind === 'vehicle') { sx = 4.2; sy = 1.6; sz = 1.8; }
      else if (kind === 'evidence') { sx = 0.5; sy = 0.5; sz = 0.5; }
      var cy = sy / 2;
      objects.push({
        id: 'pt_' + (i + 1), name: nm, type: kind,
        min: [round2(cx - sx / 2), round2(cy - sy / 2), round2(cz - sz / 2)],
        max: [round2(cx + sx / 2), round2(cy + sy / 2), round2(cz + sz / 2)]
      });
    }
    return {
      name: String(f.title || p.name || '画像参考现场'),
      dims: { x: W, y: H, z: D },
      objects: objects
    };
  }

  function injectStyle() {
    if (injected) return;
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.at-root{margin:6px 0 4px;border:1px solid rgba(245,158,11,.38);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(253,251,246,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.at-root *{box-sizing:border-box}',
      '.at-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.at-title{font-size:14px;font-weight:700}',
      '.at-sub{font-size:10.5px;color:#7a879f}',
      '.at-tools{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}',
      '.at-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.at-btn:hover{border-color:rgba(245,158,11,.6);color:#92400e;background:rgba(245,158,11,.07)}',
      '.at-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.at-btn.primary{background:linear-gradient(120deg,#d97706,#f59e0b);border-color:transparent;color:#fff;font-weight:700}',
      '.at-intro{display:flex;flex-direction:column;gap:6px}',
      '.at-label{font-size:11px;font-weight:600;color:#44506a}',
      '.at-input{width:100%;min-height:78px;resize:vertical;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:12px;line-height:1.6;padding:7px 9px;outline:none}',
      '.at-input:focus{border-color:rgba(245,158,11,.7);box-shadow:0 0 0 2px rgba(245,158,11,.12)}',
      '.at-actions{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.at-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.at-status.err{color:#a32857}.at-status.ok{color:#1e7d4f}',
      '.at-hint{font-size:10px;color:#8b96ab}',
      '.at-help{border:1px dashed rgba(245,158,11,.5);border-radius:9px;background:rgba(245,158,11,.06);padding:7px 9px;display:flex;flex-direction:column;gap:3px;font-size:10.5px;color:#6b4a12}',
      '.at-help-line{word-break:break-word}',
      '.at-results{display:flex;flex-direction:column;gap:9px}',
      '.at-overview{border:1px solid rgba(23,38,74,.08);border-radius:12px;background:#fff;padding:10px 12px;display:grid;grid-template-columns:minmax(150px,190px) minmax(0,1fr);gap:12px;align-items:center}',
      '.at-scorebox{display:flex;flex-direction:column;align-items:center;gap:4px}',
      '.at-score{font-size:34px;font-weight:800;letter-spacing:.5px;line-height:1.1}',
      '.at-score.a{color:#1e7d4f}.at-score.b{color:#0b6a8a}.at-score.c{color:#8a6415}.at-score.d{color:#a32857}',
      '.at-score-label{font-size:10px;color:#7a879f}',
      '.at-counts{display:flex;gap:4px;flex-wrap:wrap;justify-content:center}',
      '.at-ovinfo{display:flex;flex-direction:column;gap:5px;min-width:0}',
      '.at-summary-text{font-size:12px;color:#1b2436;word-break:break-word}',
      '.at-scene-meta{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.at-chip{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.at-chip.consistent{background:rgba(74,222,128,.16);border-color:rgba(74,222,128,.45);color:#166534}',
      '.at-chip.questionable{background:rgba(255,196,102,.24);border-color:rgba(234,179,8,.5);color:#854d0e}',
      '.at-chip.contradicted{background:rgba(248,113,113,.16);border-color:rgba(248,113,113,.48);color:#b91c1c}',
      '.at-chip.unverifiable{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.42);color:#4b5563}',
      '.at-note{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.16);border:1px solid rgba(234,179,8,.3);border-radius:7px;padding:4px 8px;word-break:break-word}',
      '.at-clar{display:flex;flex-direction:column;gap:4px}',
      '.at-xsec{border:1px solid rgba(248,113,113,.35);border-radius:11px;background:rgba(254,242,242,.55);padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.at-xsec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap;font-size:12px}',
      '.at-xitem{border:1px solid rgba(248,113,113,.28);border-left:3px solid #ef4444;border-radius:9px;background:#fff;padding:7px 9px;display:flex;flex-direction:column;gap:3px}',
      '.at-xconf{font-size:11px;color:#991b1b;word-break:break-word}',
      '.at-list{display:flex;flex-direction:column;gap:8px}',
      '.at-card{border:1px solid rgba(23,38,74,.09);border-left:3px solid #94a3b8;border-radius:10px;background:#fff;padding:9px 10px;display:flex;flex-direction:column;gap:6px}',
      '.at-card.consistent{border-left-color:#22c55e;background:rgba(74,222,128,.025)}',
      '.at-card.questionable{border-left-color:#f59e0b;background:rgba(255,196,102,.05)}',
      '.at-card.contradicted{border-left-color:#ef4444;background:rgba(248,113,113,.035)}',
      '.at-card.unverifiable{border-left-color:#94a3b8}',
      '.at-card-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.at-speaker{font-size:12px;font-weight:700}',
      '.at-id{font-size:9.5px;color:#8b96ab}',
      '.at-conf{margin-left:auto;font-size:10.5px;color:#51607a;font-weight:600}',
      '.at-text{font-size:11.5px;color:#1b2436;background:rgba(247,249,253,.9);border-radius:7px;padding:5px 8px;white-space:pre-wrap;word-break:break-word}',
      '.at-claims{display:flex;flex-direction:column;gap:4px}',
      '.at-claim{display:flex;align-items:center;gap:5px;flex-wrap:wrap;font-size:11px;border:1px solid rgba(23,38,74,.07);border-radius:8px;background:rgba(250,251,254,.9);padding:4px 7px}',
      '.at-claim-icon{font-size:12px;color:#0b6a8a;line-height:1}',
      '.at-claim-type{font-size:9.5px;font-weight:700;padding:1px 6px;border-radius:6px;background:rgba(56,189,248,.12);border:1px solid rgba(56,189,248,.3);color:#0b6a8a;white-space:nowrap}',
      '.at-claim-exp{font-size:11px;color:#334155;word-break:break-word;flex:1;min-width:120px}',
      '.at-tags{display:flex;gap:4px;flex-wrap:wrap}',
      '.at-tag{font-size:9.5px;padding:1px 6px;border-radius:6px;background:rgba(23,38,74,.045);border:1px solid rgba(23,38,74,.09);color:#51607a;white-space:nowrap}',
      '.at-sugs{display:flex;flex-direction:column;gap:3px}',
      '.at-sugs-h{font-size:10.5px;font-weight:700;color:#0b6a8a}',
      '.at-sug{font-size:10.5px;color:#0b6a8a;background:rgba(56,189,248,.06);border-radius:7px;padding:3px 7px;word-break:break-word}',
      '.at-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.at-chip.scene{background:rgba(124,92,255,.12);border-color:rgba(124,92,255,.35);color:#4a38a8}',
      '.at-pt{border:1px dashed rgba(245,158,11,.45);border-radius:10px;background:rgba(255,251,240,.7);padding:8px 9px;display:flex;flex-direction:column;gap:6px}',
      '.at-pt-head{display:flex;align-items:center;gap:7px;flex-wrap:wrap}',
      '.at-pt-title{font-size:11.5px;font-weight:700;color:#7a4a0e}',
      '.at-pt-sub{font-size:10px;color:#8b7a5f}',
      '.at-pt-reload{margin-left:auto;height:23px;font-size:10px;padding:0 8px;border-radius:6px}',
      '.at-pt-list{display:grid;grid-template-columns:repeat(auto-fill,minmax(235px,1fr));gap:6px;max-height:210px;overflow:auto}',
      '.at-pt-empty{font-size:10.5px;color:#8b96ab;padding:2px 1px}',
      '.at-pt-card{display:flex;align-items:flex-start;gap:6px;border:1px solid rgba(23,38,74,.1);border-radius:9px;background:#fff;padding:6px 7px;cursor:pointer;min-width:0}',
      '.at-pt-card.on{border-color:rgba(245,158,11,.65);background:rgba(245,158,11,.07)}',
      '.at-pt-card input[type=checkbox]{flex:none;margin:3px 0 0}',
      '.at-pt-thumb{flex:none;width:46px;height:46px;border-radius:7px;background:rgba(23,38,74,.06);border:1px solid rgba(23,38,74,.08);overflow:hidden;display:flex;align-items:center;justify-content:center}',
      '.at-pt-thumb.sm{width:34px;height:34px;border-radius:6px}',
      '.at-pt-thumb img{width:100%;height:100%;object-fit:cover;display:block}',
      '.at-pt-ph{font-size:18px;color:#7a879f;line-height:1}',
      '.at-pt-info{display:flex;flex-direction:column;gap:2px;min-width:0;flex:1}',
      '.at-pt-meta{display:flex;align-items:center;gap:4px;flex-wrap:wrap;min-width:0}',
      '.at-pt-tag{font-size:9px;font-weight:700;padding:0 5px;border-radius:5px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.at-pt-tag.scene{background:rgba(124,92,255,.1);border-color:rgba(124,92,255,.3);color:#4a38a8}',
      '.at-pt-name{font-size:11px;font-weight:700;color:#1b2436;overflow-wrap:anywhere}',
      '.at-pt-sum{font-size:9.5px;color:#5c6880;line-height:1.45;word-break:break-word}',
      '.at-pt-ents{font-size:9.5px;color:#4a5670;line-height:1.45;word-break:break-word}',
      '.at-pt-scenebtn{display:inline-block;margin-top:2px;font-size:9.5px;padding:1px 6px;border-radius:6px;border:1px solid rgba(124,92,255,.35);background:#fff;color:#4a38a8;cursor:pointer;font-family:inherit}',
      '.at-pt-scenebtn.on{background:#4a38a8;color:#fff;border-color:transparent}',
      '.at-pt-scene{border:1px solid rgba(124,92,255,.3);border-radius:9px;background:#fff;padding:8px 9px;display:flex;flex-direction:column;gap:5px}',
      '.at-pt-scene-top{display:flex;align-items:flex-start;gap:8px}',
      '.at-pt-scene .at-pt-thumb{width:86px;height:64px}',
      '.at-pt-scene-ent{font-size:10.5px;color:#334155;background:rgba(247,249,253,.9);border-left:2px solid rgba(124,92,255,.45);border-radius:6px;padding:3px 6px;word-break:break-word}',
      '.at-ptrefs{border:1px solid rgba(245,158,11,.35);border-radius:10px;background:rgba(255,251,240,.8);padding:8px 10px;display:flex;flex-direction:column;gap:5px}',
      '.at-ptrefs-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap;font-size:11.5px}',
      '.at-ptrefs-list{display:flex;flex-direction:column;gap:4px}',
      '.at-ptref{display:flex;align-items:center;gap:7px;min-width:0}',
      '.at-ptref-info{display:flex;flex-direction:column;gap:1px;min-width:0;flex:1}',
      '.at-ptref-info .at-pt-name{font-size:11px}',
      '.at-ptref-info .at-pt-sum{font-size:10px}',
      '.at-errbox{border:1px solid rgba(248,113,113,.4);border-radius:10px;background:rgba(254,242,242,.7);color:#991b1b;font-size:11.5px;padding:8px 10px;word-break:break-word}',
      '@media(max-width:760px){.at-overview{grid-template-columns:1fr}}'
    ].join('\n');
    (document.head || document.documentElement).appendChild(s);
    injected = true;
  }

  function el(tag, cls, text) { var e = document.createElement(tag); if (cls) e.className = cls; if (text != null) e.textContent = String(text); return e; }
  function clear(n) { while (n && n.firstChild) n.removeChild(n.firstChild); }
  function clip(s, n) { s = String(s == null ? '' : s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function num(v) { if (v == null || v === '') return null; var n = Number(v); return isFinite(n) ? n : null; }
  function fix(v, d) { var n = num(v); return n == null ? null : n.toFixed(d); }

  /* 状态归一：未知值一律按 unverifiable 归类（展示原值） */
  function statusOf(s) {
    var k = String(s == null ? '' : s).toLowerCase();
    return Object.prototype.hasOwnProperty.call(ST_LABEL, k) ? k : 'unverifiable';
  }
  function makeBadge(status, textOverride) {
    var raw = status == null ? '' : String(status);
    var k = String(raw).toLowerCase();
    var known = Object.prototype.hasOwnProperty.call(ST_LABEL, k);
    var text = textOverride != null ? textOverride : (known ? ST_LABEL[k] : (raw || '未知'));
    return el('span', 'at-chip ' + (known ? k : 'unverifiable'), text);
  }
  function scoreClass(n) {
    if (n == null) return '';
    if (n >= 80) return 'a';
    if (n >= 60) return 'b';
    if (n >= 40) return 'c';
    return 'd';
  }

  /* 解析用户输入：每行一条；可选「说话人：内容」格式（冒号前 1-12 个非空白字符，且不以「我/他/她/它/大家」开头） */
  function parseTestimonies(raw) {
    var out = [];
    var lines = String(raw == null ? '' : raw).split(/\r?\n/);
    for (var i = 0; i < lines.length; i++) {
      var line = lines[i].replace(/^\s+|\s+$/g, '');
      if (!line) continue;
      var speaker = '';
      var text = line;
      var m = line.match(/^([^\s：:，。！？；,\.!?;]{1,12})[：:]\s*(.+)$/);
      if (m && !/^(我|他|她|它|我们|他们|她们|大家|自己)/.test(m[1])) {
        speaker = m[1];
        text = m[2];
      }
      out.push({ speaker: speaker, text: text });
    }
    return out;
  }

  /* 构造 /testimony/verify 请求体：
   * - 单条且无说话人 → { case_id, testimony }
   * - 其余（多条，或单条带说话人） → { case_id, testimonies:[{id, speaker, text}] } */
  function buildPayload(caseId, rawText) {
    var items = parseTestimonies(rawText);
    var payload = { case_id: String(caseId == null ? '' : caseId) };
    if (!items.length) return payload;
    if (items.length === 1 && !items[0].speaker) {
      payload.testimony = items[0].text;
      return payload;
    }
    var arr = [];
    for (var i = 0; i < items.length; i++) {
      arr.push({
        id: 's' + (i + 1),
        speaker: items[i].speaker || ('证人' + (i + 1)),
        text: items[i].text
      });
    }
    payload.testimonies = arr;
    return payload;
  }

  function apiBase() { return window.__xzApiBase || 'http://127.0.0.1:8766'; }

  /* 调用后端核验接口；返回 { ok:true, data } 或 { ok:false, message, status, notFound } */
  async function callVerify(payload) {
    var resp;
    try {
      resp = await fetch(apiBase() + '/testimony/verify', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload || {})
      });
    } catch (e) {
      return { ok: false, message: '网络请求失败：' + (e && e.message ? e.message : String(e)) };
    }
    var text = '';
    try { text = await resp.text(); } catch (e2) { text = ''; }
    var data = null;
    if (text) { try { data = JSON.parse(text); } catch (e3) { data = null; } }
    if (!resp.ok) {
      var m1 = (data && (data.message || data.error || data.msg)) || '';
      return {
        ok: false, status: resp.status,
        notFound: resp.status === 404 || resp.status === 405,
        message: m1 || ('HTTP ' + resp.status)
      };
    }
    if (!data || typeof data !== 'object') {
      return { ok: false, status: resp.status, message: '后端返回内容不是有效 JSON：' + clip(text, 120) };
    }
    if (data.ok === false) {
      return { ok: false, status: resp.status, data: data, message: (data.message || data.error || data.msg || '后端返回 ok=false') };
    }
    return { ok: true, status: resp.status, data: data };
  }

  /* 真实错误提示：404 提示后端版本；含「现场/scene」的错误追加 3D 现场指引 */
  function explainError(res) {
    res = res || {};
    var msg = String(res.message || res.error || '未知错误');
    if (res.notFound) return '接口 /testimony/verify 不可用（HTTP ' + (res.status || 404) + '）：后端可能尚未包含「言景核验」模块，请确认后端已更新并重启。';
    if (/现场|scene|floorplan|三维|3d|模型|model/i.test(msg)) return msg + '（请先在「证据与现场」的 3D 场景中创建或标注现场与锚点后再核验）';
    return msg;
  }

  function fmtDims(dims) {
    if (!dims || typeof dims !== 'object') return '';
    function trim2(v) {
      var s = fix(v, 2);
      if (s == null) return null;
      if (s.indexOf('.') >= 0) s = s.replace(/0+$/, '').replace(/\.$/, '');
      return s;
    }
    var x = trim2(dims.x), y = trim2(dims.y), z = trim2(dims.z);
    if (x == null && y == null && z == null) return '';
    return String(x == null ? '?' : x) + '×' + String(y == null ? '?' : y) + '×' + String(z == null ? '?' : z) + 'm';
  }

  function fmtConf(conf) {
    var n = num(conf);
    if (n == null) return '';
    var pct = n <= 1 ? n * 100 : n; /* 容错：0-1 比例或 0-100 百分数 */
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return '置信度 ' + Math.round(pct) + '%';
  }

  function claimDesc(c) {
    var parts = [];
    var pol = c.polarity != null ? (POLARITY_LABEL[String(c.polarity).toLowerCase()] || String(c.polarity)) : '';
    if (pol) parts.push(pol);
    if (c.subject) parts.push(String(c.subject));
    if (c.target) parts.push(String(c.target));
    if (c.place) parts.push('@ ' + String(c.place));
    if (!parts.length) return '';
    return parts.join(' ').replace(/ @ /g, '（') + (c.place ? '）' : '');
  }

  /* 单条 claim 行：icon + 类型 + 中文 explanation + 小标签 */
  function renderClaim(c) {
    c = (c && typeof c === 'object') ? c : {};
    var row = el('div', 'at-claim');
    var tp = String(c.type == null ? '' : c.type).toLowerCase();
    row.appendChild(el('span', 'at-claim-icon', CLAIM_ICON[tp] || '•'));
    row.appendChild(el('span', 'at-claim-type ' + tp, CLAIM_TYPE[tp] || (c.type ? String(c.type) : '断言')));
    if (c.status != null && c.status !== '') row.appendChild(makeBadge(c.status));
    row.appendChild(el('span', 'at-claim-exp', c.explanation ? String(c.explanation) : claimDesc(c)));

    var tags = [];
    var vr = fix(c.visible_ratio, 2);
    if (vr != null) tags.push('可见比例 ' + vr);
    var blockers = c.blockers;
    if (Array.isArray(blockers) && blockers.length) {
      tags.push('遮挡：' + blockers.map(function (b) { return String(b); }).join('、'));
    } else if (typeof blockers === 'string' && blockers) {
      tags.push('遮挡：' + blockers);
    }
    var dm = fix(c.distance_m, 1);
    var cm = fix(c.claimed_m, 1);
    if (dm != null) tags.push('距离 ' + dm + 'm' + (cm != null ? '（陈述 ' + cm + 'm）' : ''));
    else if (cm != null) tags.push('陈述距离 ' + cm + 'm');
    var ent = [];
    if (c.subject) ent.push(String(c.subject));
    if (c.target) ent.push('→ ' + String(c.target));
    if (c.place) ent.push('@ ' + String(c.place));
    if (ent.length) tags.push(ent.join(' '));
    if (tags.length) {
      var tw = el('span', 'at-tags');
      for (var i = 0; i < tags.length; i++) tw.appendChild(el('span', 'at-tag', tags[i]));
      row.appendChild(tw);
    }
    return row;
  }

  function renderResultCard(r, idx) {
    r = (r && typeof r === 'object') ? r : {};
    var st = statusOf(r.status);
    var card = el('div', 'at-card ' + st);

    var head = el('div', 'at-card-h');
    head.appendChild(makeBadge(r.status));
    head.appendChild(el('b', 'at-speaker', r.speaker ? String(r.speaker) : ('证人' + (idx + 1))));
    if (r.id) head.appendChild(el('span', 'at-id', '#' + String(r.id)));
    var confTxt = fmtConf(r.confidence);
    if (confTxt) head.appendChild(el('span', 'at-conf', confTxt));
    card.appendChild(head);

    if (r.text) card.appendChild(el('div', 'at-text', r.text));

    var claims = Array.isArray(r.claims) ? r.claims : [];
    if (claims.length) {
      var cw = el('div', 'at-claims');
      for (var i = 0; i < claims.length; i++) cw.appendChild(renderClaim(claims[i]));
      card.appendChild(cw);
    } else {
      card.appendChild(el('div', 'at-empty', '未解析出空间断言（可见性 / 位置 / 距离）。'));
    }

    var sugs = Array.isArray(r.suggestions) ? r.suggestions : [];
    if (sugs.length) {
      var sw = el('div', 'at-sugs');
      sw.appendChild(el('div', 'at-sugs-h', '建议'));
      for (var j = 0; j < sugs.length; j++) {
        if (sugs[j] == null || sugs[j] === '') continue;
        sw.appendChild(el('div', 'at-sug', String(sugs[j])));
      }
      card.appendChild(sw);
    }
    return card;
  }

  function renderCrossExam(container, xs) {
    var sec = el('div', 'at-xsec');
    var h = el('div', 'at-xsec-h');
    h.appendChild(el('b', '', '跨证言冲突'));
    h.appendChild(makeBadge('contradicted', String(xs.length) + ' 条'));
    sec.appendChild(h);
    for (var i = 0; i < xs.length; i++) {
      var x = (xs[i] && typeof xs[i] === 'object') ? xs[i] : {};
      var card = el('div', 'at-xitem');
      var row = el('div', 'at-card-h');
      row.appendChild(makeBadge(x.status || 'contradicted'));
      row.appendChild(el('b', 'at-speaker', String(x.a == null ? '?' : x.a) + ' ↔ ' + String(x.b == null ? '?' : x.b)));
      if (x.target) row.appendChild(el('span', 'at-id', '对象：' + String(x.target)));
      card.appendChild(row);
      if (x.conflict) card.appendChild(el('div', 'at-xconf', '冲突：' + String(x.conflict)));
      if (x.explanation) card.appendChild(el('div', 'at-claim-exp', String(x.explanation)));
      sec.appendChild(card);
    }
    container.appendChild(sec);
  }

  /* 本次核验参照的模拟画像（缩略图 + 类型 + 名称 + 特征摘要） */
  function renderRefsInto(container, refsUsed) {
    if (!refsUsed || !Array.isArray(refsUsed.refs) || !refsUsed.refs.length) return;
    var sec = el('div', 'at-ptrefs');
    var h = el('div', 'at-ptrefs-h');
    h.appendChild(el('b', '', '本次参照的模拟画像'));
    h.appendChild(el('span', 'at-chip', String(refsUsed.refs.length) + ' 项'));
    if (refsUsed.scene) h.appendChild(el('span', 'at-chip scene', '画像估算现场'));
    sec.appendChild(h);
    if (refsUsed.scene) {
      var dm = refsUsed.scene.dims || {};
      sec.appendChild(el('div', 'at-note', '核验现场采用画像《' + String(refsUsed.scene.name || '') + '》构图估算：' + String(refsUsed.scene.objects || 0) + ' 个对象，约 ' + String(dm.x) + '×' + String(dm.y) + '×' + String(dm.z) + ' m（非实测 3D 扫描）。'));
    }
    var list = el('div', 'at-ptrefs-list');
    for (var i = 0; i < refsUsed.refs.length; i++) {
      var p = refsUsed.refs[i] || {};
      var row = el('div', 'at-ptref');
      row.appendChild(makeThumb(p, 'at-pt-thumb sm'));
      var info = el('div', 'at-ptref-info');
      info.appendChild(el('b', 'at-pt-name', (PT_TYPE_CN[p.target_type] || p.target_type || '画像') + ' · ' + (p.name || '未命名')));
      var sum = featureSummary(p);
      if (sum) info.appendChild(el('div', 'at-pt-sum', clip(sum, 180)));
      row.appendChild(info);
      list.appendChild(row);
    }
    sec.appendChild(list);
    container.appendChild(sec);
  }

  /* 渲染整份核验响应（所有文本 textContent，不拼 HTML） */
  function renderResults(container, d, refsUsed) {
    clear(container);
    d = (d && typeof d === 'object') ? d : {};
    var results = Array.isArray(d.results) ? d.results : [];
    var summary = (d.summary && typeof d.summary === 'object') ? d.summary : {};

    /* 计数：优先 summary，缺失时由 results 统计 */
    var counted = { consistent: 0, questionable: 0, contradicted: 0, unverifiable: 0 };
    for (var i = 0; i < results.length; i++) counted[statusOf(results[i] && results[i].status)]++;
    var cnt = {};
    for (var k = 0; k < ST_ORDER.length; k++) {
      var key = ST_ORDER[k];
      var sv = num(summary[key]);
      cnt[key] = sv != null ? sv : counted[key];
    }

    /* 总览卡 */
    var ov = el('div', 'at-overview');
    var sb = el('div', 'at-scorebox');
    var scoreVal = num(summary.score);
    sb.appendChild(el('div', 'at-score ' + scoreClass(scoreVal), scoreVal == null ? '—' : String(Math.round(scoreVal))));
    sb.appendChild(el('div', 'at-score-label', '一致性评分（0-100）'));
    var counts = el('div', 'at-counts');
    for (var c1 = 0; c1 < ST_ORDER.length; c1++) {
      counts.appendChild(el('span', 'at-chip ' + ST_ORDER[c1], ST_LABEL[ST_ORDER[c1]] + ' ' + cnt[ST_ORDER[c1]]));
    }
    sb.appendChild(counts);
    ov.appendChild(sb);

    var info = el('div', 'at-ovinfo');
    if (summary.text) {
      info.appendChild(el('div', 'at-summary-text', summary.text));
    } else {
      info.appendChild(el('div', 'at-summary-text', '共 ' + results.length + ' 条证言：一致 ' + cnt.consistent + ' · 存疑 ' + cnt.questionable + ' · 矛盾 ' + cnt.contradicted + ' · 待核实 ' + cnt.unverifiable));
    }
    var scn = (d.scene && typeof d.scene === 'object') ? d.scene : null;
    if (scn) {
      var meta = '现场：' + (scn.name ? String(scn.name) : '未命名现场');
      var dimsTxt = fmtDims(scn.dims);
      if (dimsTxt) meta += ' · 尺寸 ' + dimsTxt;
      var oc = num(scn.object_count), ac = num(scn.anchor_count);
      meta += ' · 对象 ' + (oc == null ? '—' : oc) + ' · 锚点 ' + (ac == null ? '—' : ac);
      info.appendChild(el('div', 'at-scene-meta', meta));
      if (!(oc > 0) && !(ac > 0)) {
        info.appendChild(el('div', 'at-note', '当前现场未检测到对象或锚点，部分断言可能无法核验：请先在「证据与现场」的 3D 场景中完成现场创建与标注。'));
      }
    } else {
      info.appendChild(el('div', 'at-note', '响应未包含现场信息：请确认当前案件已在现场 3D 中创建并标注现场与锚点。'));
    }
    ov.appendChild(info);
    container.appendChild(ov);

    /* 参照的模拟画像 */
    renderRefsInto(container, refsUsed);

    /* 待澄清项（黄条） */
    var clar = Array.isArray(d.clarifications) ? d.clarifications : [];
    if (clar.length) {
      var cw = el('div', 'at-clar');
      for (var q = 0; q < clar.length; q++) {
        if (clar[q] == null || clar[q] === '') continue;
        cw.appendChild(el('div', 'at-note', String(clar[q])));
      }
      if (cw.childNodes.length) container.appendChild(cw);
    }

    /* 跨证言冲突（红卡） */
    var xs = Array.isArray(d.cross_exam) ? d.cross_exam : [];
    if (xs.length) renderCrossExam(container, xs);

    /* 逐条结果 */
    if (!results.length) {
      container.appendChild(el('div', 'at-empty', '未返回逐条核验结果（results 为空）。'));
      return;
    }
    var list = el('div', 'at-list');
    for (var r = 0; r < results.length; r++) list.appendChild(renderResultCard(results[r], r));
    container.appendChild(list);
  }

  function attachCaseDetail(box, caseId) {
    if (!box || !caseId) return null;
    injectStyle();
    var cid = String(caseId);

    /* 幂等：已挂载则复用；切换案件时更新 caseId 并重置结果 */
    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.at-root') : null;
    if (existing && existing.__xzTestimony) {
      var old = existing.__xzTestimony;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        old.resetForCase();
      }
      return existing;
    }

    var root = el('div', 'at-root');
    root.setAttribute('data-case', cid);
    var st = { disposed: false, caseId: cid, busy: false, data: null, portraits: [], sel: {}, sceneOn: false, sceneId: '', refsUsed: null, ptSeq: 0, ptLoading: false };

    /* 头部：标题 + 副标题 + 帮助/刷新 */
    var head = el('div', 'at-head');
    head.appendChild(el('b', 'at-title', '言景核验 · 证言 × 3D 现场'));
    head.appendChild(el('span', 'at-sub', '陈述空间语义 × 视线遮挡/距离/位置物理核查'));
    var tools = el('div', 'at-tools');
    var btnHelp = el('button', 'at-btn', '帮助');
    btnHelp.type = 'button'; btnHelp.title = '查看输入格式与结果含义说明';
    var btnRefresh = el('button', 'at-btn', '刷新');
    btnRefresh.type = 'button'; btnRefresh.title = '用当前输入重新核验';
    tools.appendChild(btnHelp); tools.appendChild(btnRefresh);
    head.appendChild(tools);
    root.appendChild(head);

    /* 帮助说明（默认隐藏） */
    var helpBox = el('div', 'at-help');
    helpBox.hidden = true;
    [
      '1）每行输入一条证言；可用「说话人：内容」标注说话人，例如：证人A：我看到张三蹲在冰箱旁边，离我大约3米。',
      '2）后端按当前案件（case_id）自动读取最新 3D 现场与锚点，逐条核查「可见性 / 位置 / 距离」三类空间断言。',
      '3）结果分为 一致 / 存疑 / 矛盾 / 待核实；多条证言互相冲突会单独列出，待澄清项以黄条提示。',
      '4）若当前案件尚无 3D 现场，请先在「证据与现场」→ 3D 场景中创建并标注现场/锚点后再核验。'
    ].forEach(function (line) { helpBox.appendChild(el('div', 'at-help-line', line)); });
    root.appendChild(helpBox);

    /* 输入区 */
    var intro = el('div', 'at-intro');
    intro.appendChild(el('div', 'at-label', '证人陈述（每行一条，可选「说话人：内容」）'));
    var textarea = document.createElement('textarea');
    textarea.className = 'at-input';
    textarea.rows = 4;
    textarea.placeholder = '我站在门口，看到张三蹲在冰箱旁边，离我大约3米。';
    textarea.spellcheck = false;
    intro.appendChild(textarea);
    root.appendChild(intro);

    /* 模拟画像引用区（本案画像成果，可勾选作为核验参照；现场还原图可一键用作参考现场） */
    var ptSec = el('div', 'at-pt');
    var ptHead = el('div', 'at-pt-head');
    ptHead.appendChild(el('b', 'at-pt-title', '引用模拟画像'));
    ptHead.appendChild(el('span', 'at-pt-sub', '本案画像成果（嫌疑人 / 车辆 / 物证 / 现场还原）'));
    var btnPtReload = el('button', 'at-btn at-pt-reload', '刷新画像');
    btnPtReload.type = 'button';
    btnPtReload.title = '重新加载本案模拟画像成果';
    ptHead.appendChild(btnPtReload);
    ptSec.appendChild(ptHead);
    var ptList = el('div', 'at-pt-list');
    var ptEmpty = el('div', 'at-pt-empty', '正在加载本案模拟画像…');
    ptList.appendChild(ptEmpty);
    ptSec.appendChild(ptList);
    var sceneRefBox = el('div', 'at-pt-scene');
    sceneRefBox.hidden = true;
    ptSec.appendChild(sceneRefBox);
    root.appendChild(ptSec);

    function findPortrait(id) {
      for (var i = 0; i < st.portraits.length; i++) if (String(st.portraits[i].id) === String(id)) return st.portraits[i];
      return null;
    }
    function sync3dSketch() {
      try {
        var x3 = window.__XZScene3D;
        if (!x3 || !x3.portrait || typeof x3.portrait.set !== 'function') return;
        var p = st.sceneOn ? findPortrait(st.sceneId) : null;
        if (p) {
          var f = normFeatures(p);
          x3.portrait.set({ name: String(f.title || p.name || '画像参考现场'), entities: Array.isArray(f.entities) ? f.entities : [] });
        } else if (typeof x3.portrait.clear === 'function') {
          x3.portrait.clear();
        }
      } catch (e) {}
    }
    function renderSceneRef(p) {
      clear(sceneRefBox);
      if (!st.sceneOn || !p) { sceneRefBox.hidden = true; return; }
      sceneRefBox.hidden = false;
      var f = normFeatures(p);
      var ents = Array.isArray(f.entities) ? f.entities : [];
      var top = el('div', 'at-pt-scene-top');
      top.appendChild(makeThumb(p, 'at-pt-thumb'));
      var info = el('div', 'at-pt-info');
      var meta = el('div', 'at-pt-meta');
      meta.appendChild(el('span', 'at-pt-tag scene', '参考现场'));
      meta.appendChild(el('b', 'at-pt-name', String(f.title || p.name || '现场还原图')));
      meta.appendChild(el('span', 'at-chip', '已用于核验'));
      info.appendChild(meta);
      var envSum = featPairs('scene', f).join('；');
      if (envSum) info.appendChild(el('div', 'at-pt-sum', clip(envSum, 200)));
      if (ents.length) {
        var built = buildSceneFromPortrait(p);
        var dm = built ? built.dims : {};
        info.appendChild(el('div', 'at-pt-ents', '构图实体 ' + ents.length + ' 个 → 估算现场 ' + (dm.x || '?') + '×' + (dm.y || '?') + '×' + (dm.z || '?') + ' m'));
      }
      top.appendChild(info);
      sceneRefBox.appendChild(top);
      for (var i = 0; i < ents.length && i < 12; i++) {
        sceneRefBox.appendChild(el('div', 'at-pt-scene-ent', (i + 1) + '. ' + entitySummary(ents[i])));
      }
      sceneRefBox.appendChild(el('div', 'at-note', '提示：核验将使用该画像的构图方位估算现场对象（非实测 3D 扫描），优先于案件现场库数据；如需实测现场请点击下方按钮恢复。'));
      var btnOff = el('button', 'at-btn', '改用案件 3D 现场');
      btnOff.type = 'button';
      btnOff.style.alignSelf = 'flex-start';
      btnOff.onclick = function () {
        st.sceneOn = false; st.sceneId = '';
        sync3dSketch();
        renderPortraitList();
      };
      sceneRefBox.appendChild(btnOff);
    }
    function renderPortraitList() {
      clear(ptList);
      if (!st.portraits.length) {
        ptList.appendChild(el('div', 'at-pt-empty', st.ptLoading ? '正在加载本案模拟画像…' : '本案暂无模拟画像成果（可在「模拟画像室」生成后引用）。'));
        renderSceneRef(null);
        sync3dSketch();
        return;
      }
      st.portraits.forEach(function (p) {
        p = (p && typeof p === 'object') ? p : {};
        var id = String(p.id || '');
        var ttype = String(p.target_type || 'suspect');
        var f = normFeatures(p);
        var card = el('div', 'at-pt-card' + (st.sel[id] ? ' on' : ''));
        var chk = document.createElement('input');
        chk.type = 'checkbox';
        chk.checked = !!st.sel[id];
        chk.setAttribute('aria-label', '引用画像 ' + String(p.name || id));
        chk.onchange = function () {
          if (chk.checked) st.sel[id] = true; else delete st.sel[id];
          card.classList.toggle('on', !!chk.checked);
        };
        card.appendChild(chk);
        card.appendChild(makeThumb(p, 'at-pt-thumb'));
        var info = el('div', 'at-pt-info');
        var meta = el('div', 'at-pt-meta');
        meta.appendChild(el('span', 'at-pt-tag' + (ttype === 'scene' ? ' scene' : ''), PT_TYPE_CN[ttype] || ttype || '画像'));
        meta.appendChild(el('span', 'at-pt-name', String(p.name || '未命名')));
        info.appendChild(meta);
        var sum = featureSummary(p);
        if (sum) info.appendChild(el('div', 'at-pt-sum', clip(sum, 92)));
        var ents = Array.isArray(f.entities) ? f.entities : [];
        if (ttype === 'scene' && ents.length) {
          info.appendChild(el('div', 'at-pt-ents', '实体：' + clip(ents.map(function (e) { return entitySummary(e); }).join(' / '), 86)));
        }
        if (ttype === 'scene') {
          var active = !!(st.sceneOn && String(st.sceneId) === id);
          var sbtn = el('button', 'at-pt-scenebtn' + (active ? ' on' : ''), active ? '取消参考现场' : '设为核验现场');
          sbtn.type = 'button';
          sbtn.onclick = function (ev) {
            if (ev && ev.stopPropagation) ev.stopPropagation();
            if (st.sceneOn && String(st.sceneId) === id) { st.sceneOn = false; st.sceneId = ''; }
            else {
              if (!ents.length) { setStatus('该现场画像没有实体清单，无法构造估算现场。', 'err'); return; }
              st.sceneOn = true; st.sceneId = id; st.sel[id] = true;
            }
            sync3dSketch();
            renderPortraitList();
            if (st.sceneOn) setStatus('已将该现场画像设为参考现场：核验时将按构图估算现场对象。', 'ok');
          };
          info.appendChild(sbtn);
        }
        info.onclick = function () {
          chk.checked = !chk.checked;
          if (chk.checked) st.sel[id] = true; else delete st.sel[id];
          card.classList.toggle('on', !!chk.checked);
        };
        card.appendChild(info);
        ptList.appendChild(card);
      });
      renderSceneRef(st.sceneOn ? findPortrait(st.sceneId) : null);
      if (st.sceneOn && !findPortrait(st.sceneId)) { st.sceneOn = false; st.sceneId = ''; renderSceneRef(null); }
      sync3dSketch();
    }
    async function loadPortraits() {
      var seq = ++st.ptSeq;
      var cidNow = String(st.caseId);
      st.ptLoading = true;
      clear(ptList);
      ptList.appendChild(el('div', 'at-pt-empty', '正在加载本案模拟画像…'));
      var list = [];
      try {
        var url = apiBase() + '/portrait/list?limit=30&with_png=1' + (cidNow ? '&case_id=' + encodeURIComponent(cidNow) : '');
        var resp = await fetch(url, { cache: 'no-store' });
        if (resp.ok) {
          var txt = '';
          try { txt = await resp.text(); } catch (e0) { txt = ''; }
          var d = null;
          try { d = txt ? JSON.parse(txt) : null; } catch (e1) { d = null; }
          if (d && d.ok && Array.isArray(d.portraits)) list = d.portraits;
        }
      } catch (e2) { list = []; }
      if (st.disposed || seq !== st.ptSeq || String(st.caseId) !== cidNow) return;
      st.ptLoading = false;
      st.portraits = list;
      /* 清理已不存在的选择 */
      var keep = {};
      for (var i = 0; i < list.length; i++) { var pid = String((list[i] && list[i].id) || ''); if (pid && st.sel[pid]) keep[pid] = true; }
      st.sel = keep;
      if (st.sceneOn && !findPortrait(st.sceneId)) { st.sceneOn = false; st.sceneId = ''; }
      renderPortraitList();
    }
    function selectedRefs() {
      var out = [];
      for (var i = 0; i < st.portraits.length; i++) {
        var p = st.portraits[i];
        if (p && st.sel[String(p.id)]) out.push(p);
      }
      if (st.sceneOn && st.sceneId) {
        var sp = findPortrait(st.sceneId);
        if (sp && out.indexOf(sp) < 0) out.push(sp);
      }
      return out;
    }
    btnPtReload.onclick = function () { if (!st.busy) loadPortraits(); };

    var actions = el('div', 'at-actions');
    var btnRun = el('button', 'at-btn primary', '开始核验');
    btnRun.type = 'button';
    var btnClear = el('button', 'at-btn', '清空');
    btnClear.type = 'button';
    actions.appendChild(btnRun); actions.appendChild(btnClear);
    root.appendChild(actions);

    var statusLine = el('div', 'at-status', '就绪：输入证言后点击「开始核验」。');
    root.appendChild(statusLine);

    var hint = el('div', 'at-hint', '自动使用当前案件最新 3D 现场与锚点（后端按 case_id 读取）；若当前案件无现场，请先在现场 3D 中创建/标注。');
    root.appendChild(hint);

    /* 结果区 */
    var resultsBox = el('div', 'at-results');
    resultsBox.appendChild(el('div', 'at-empty', '尚未核验。'));
    root.appendChild(resultsBox);

    function setStatus(m, c) { statusLine.textContent = m || ''; statusLine.className = 'at-status' + (c ? ' ' + c : ''); }

    function resetForCase() {
      st.busy = false;
      btnRun.disabled = false;
      btnRun.textContent = '开始核验';
      textarea.value = '';
      st.sel = {}; st.sceneOn = false; st.sceneId = ''; st.refsUsed = null; st.portraits = [];
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'at-empty', '已切换案件，请输入证言后点击「开始核验」。'));
      setStatus('已切换案件（' + clip(st.caseId, 24) + '），就绪。', '');
      clear(sceneRefBox);
      sceneRefBox.hidden = true;
      loadPortraits();
    }
    st.resetForCase = resetForCase;

    async function runVerify() {
      if (st.busy || st.disposed) return;
      var raw = textarea.value || '';
      var items = parseTestimonies(raw);
      if (!items.length) {
        setStatus('请先输入证言文本（每行一条，可选「说话人：内容」）。', 'err');
        try { if (textarea.focus) textarea.focus(); } catch (e1) {}
        return;
      }
      var payload = buildPayload(st.caseId, raw);
      /* 附本次引用的模拟画像：portrait_ids/portraits 为后端忽略的安全附加字段（不破坏契约）；
       * 若启用「参考现场」，按画像实体的构图方位构造显式 scene（后端支持 scene 覆盖现场库） */
      var usedRefs = selectedRefs();
      var usedScene = null;
      if (usedRefs.length) {
        payload.portrait_ids = usedRefs.map(function (p) { return String(p.id); });
        payload.portraits = usedRefs.map(function (p) {
          return { id: String(p.id), target_type: String(p.target_type || ''), name: String(p.name || ''), summary: featureSummary(p) };
        });
      }
      if (st.sceneOn && st.sceneId) {
        var sp = findPortrait(st.sceneId);
        var built = sp ? buildSceneFromPortrait(sp) : null;
        if (built) {
          payload.scene = built;
          usedScene = { name: built.name, dims: built.dims, objects: built.objects.length, portrait: sp };
        }
      }
      st.refsUsed = { refs: usedRefs.slice(), scene: usedScene };
      var reqCase = String(payload.case_id);
      st.busy = true;
      btnRun.disabled = true;
      btnRun.textContent = '核验中…';
      setStatus('正在核验证言与 3D 现场的一致性（' + items.length + ' 条证言）…', '');
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'at-empty at-loading', '正在按当前案件最新 3D 现场与锚点逐条核查，请稍候…'));

      var res = await callVerify(payload);
      if (st.disposed) return;
      st.busy = false;
      btnRun.disabled = false;
      btnRun.textContent = '开始核验';
      if (String(st.caseId) !== reqCase) return; /* 请求期间案件已切换：丢弃旧响应 */

      if (!res || !res.ok) {
        st.data = null;
        clear(resultsBox);
        var errBox = el('div', 'at-errbox', '核验失败：' + explainError(res));
        resultsBox.appendChild(errBox);
        setStatus('核验失败：' + explainError(res), 'err');
        return;
      }
      var data = (res.data && typeof res.data === 'object') ? res.data : {};
      st.data = data;
      renderResults(resultsBox, data, st.refsUsed);
      var sm = data.summary || {};
      var n = Array.isArray(data.results) ? data.results.length : 0;
      var scoreTxt = num(sm.score) != null ? ('评分 ' + Math.round(num(sm.score))) : '已完成';
      setStatus('核验完成：' + n + ' 条证言 · ' + scoreTxt + '。', 'ok');
    }

    btnRun.onclick = function () { runVerify(); };
    btnRefresh.onclick = function () { if (!st.busy) runVerify(); };
    btnHelp.onclick = function () { helpBox.hidden = !helpBox.hidden; };
    btnClear.onclick = function () {
      if (st.busy) return;
      textarea.value = '';
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'at-empty', '已清空，请输入证言后重新核验。'));
      setStatus('已清空输入。', '');
    };

    root.__xzTestimony = st;
    box.appendChild(root);
    loadPortraits();
    if (typeof xregisterDetailCleanup === 'function') xregisterDetailCleanup(function () { st.disposed = true; });
    return root;
  }

  window.XzTestimony = {
    attachCaseDetail: attachCaseDetail,
    state: function () { return { stylesInjected: injected }; },
    /* 以下为纯函数（供 Node 自测与其它脚本复用） */
    _parseTestimonies: parseTestimonies,
    _buildPayload: buildPayload,
    _statusKey: statusOf,
    _explainError: explainError,
    _featureSummary: featureSummary,
    _buildSceneFromPortrait: buildSceneFromPortrait,
    _mapPosText: mapPosText
  };
})();
