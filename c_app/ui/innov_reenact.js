/* 创新功能① 卷宗 → 3D 现场 AI 自动还原（前端面板注入）
 * 在现有 #s3DynPanel 内动态插入：描述/指令输入框、三个动作按钮、摘要与分支信息条、
 * 事件时间轴。调用后端动作 scene.reenact.generate，并用 window.__XZScene3D.semantic.dyn
 * 播放返回脚本。所有 UI 元素与样式由本文件注入，不修改 index.html / scene3d.js。
 */
(function () {
  'use strict';

  var TYPE_CN = { strike: '击打', collision: '碰撞', blood: '血迹', drop: '掉落', trace: '痕迹' };
  var TYPE_COLOR = { strike: '#ffd23e', collision: '#ff7a3c', blood: '#ff4d6a', drop: '#42c6ff', trace: '#6ee7a8' };

  /* ---- 模拟画像引用（/portrait/list，features 为对象，兼容字符串） ---- */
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
  function clipStr(s, n) { s = String(s == null ? '' : s); return s.length > n ? s.slice(0, n) + '…' : s; }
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
      if (s) out.push((PT_FEAT_LABEL[k] || k) + '：' + clipStr(s, 32));
    }
    if (type === 'scene') {
      var ents = Array.isArray(f && f.entities) ? f.entities : [];
      if (ents.length) out.push('实体 ' + ents.length + ' 个');
    }
    return out;
  }
  function entitySummary(e) {
    if (!e || typeof e !== 'object') return '';
    var parts = [];
    var nm = String(e.role || '').trim();
    if (e.name) nm += '「' + String(e.name) + '」';
    parts.push(nm || '实体');
    if (e.position) parts.push(String(e.position));
    if (e.action) parts.push(String(e.action));
    var ef = (e.features && typeof e.features === 'object' && !Array.isArray(e.features)) ? e.features : {};
    var sub = featPairs(String(e.kind || 'suspect'), ef).slice(0, 2);
    if (sub.length) parts.push(sub.join('，'));
    return parts.join(' · ');
  }
  function featureSummary(p) {
    if (!p || typeof p !== 'object') return '';
    var f = normFeatures(p);
    var type = String(p.target_type || 'suspect');
    var out = featPairs(type, f);
    if (type === 'scene') {
      var ents = Array.isArray(f.entities) ? f.entities : [];
      if (ents.length) out.push('现场实体：' + ents.slice(0, 4).map(entitySummary).join(' / '));
    }
    return out.join('；');
  }
  function pngSrc(b64) {
    if (!b64 || typeof b64 !== 'string') return '';
    var s = b64.replace(/\s+/g, '');
    if (s.length < 64 || !/^[A-Za-z0-9+/]+={0,2}$/.test(s)) return '';
    return 'data:image/png;base64,' + s;
  }
  function findPortraitById(id) {
    for (var i = 0; i < portraits.length; i++) if (String(portraits[i].id) === String(id)) return portraits[i];
    return null;
  }
  function makeThumbEl(p, cls) {
    var el = document.createElement('span');
    el.className = cls || 'ir-pt-thumb';
    var full = p || {};
    if (!full.png_b64 && full.id) { var fp = findPortraitById(full.id); if (fp) full = fp; }
    var src = pngSrc(full.png_b64);
    if (src) {
      var img = document.createElement('img');
      img.alt = '';
      img.decoding = 'async';
      img.src = src;
      el.appendChild(img);
    } else {
      el.textContent = PT_ICON[full.target_type] || '◉';
    }
    return el;
  }

  var busy = false;
  var lastSig = null;
  var lastError = '';
  var lastResult = null;
  var syncTimer = null;
  var bootTries = 0;
  var portraits = [];
  var selIds = {};
  var lastPortraitCase = null;
  var ptSeq = 0;
  var ptLoading = false;
  var lastRefs = [];

  var box = null;
  var promptEl = null;
  var btnGen = null;
  var btnRefine = null;
  var btnBranch = null;
  var statusEl = null;
  var infoEl = null;
  var tlEl = null;
  var refBar = null;
  var btnRef = null;
  var ptListEl = null;
  function apiBase() { return (window && window.__xzApiBase) || 'http://127.0.0.1:8766'; }
  function selectedPortraits() {
    var out = [];
    for (var i = 0; i < portraits.length; i++) if (portraits[i] && selIds[String(portraits[i].id)]) out.push(portraits[i]);
    return out;
  }
  function buildRefText(sel) {
    if (!sel || !sel.length) return '';
    var parts = [];
    for (var i = 0; i < sel.length && i < 4; i++) {
      var p = sel[i] || {};
      var sum = featureSummary(p);
      parts.push(String(p.name || '未命名') + '（' + (PT_TYPE_CN[String(p.target_type || '')] || '画像') + '）' + (sum ? '：' + sum : ''));
    }
    var t = '【参考模拟画像】' + parts.join('；');
    return t.length > 620 ? t.slice(0, 620) + '…' : t;
  }
  function syncPortraitSketch3d() {
    try {
      var x = getX3();
      if (!x || !x.portrait || typeof x.portrait.set !== 'function') return;
      var sel = selectedPortraits();
      var sp = null;
      for (var i = 0; i < sel.length; i++) if (String(sel[i].target_type) === 'scene') { sp = sel[i]; break; }
      if (sp) {
        var f = normFeatures(sp);
        x.portrait.set({ name: String(f.title || sp.name || '画像参考现场'), entities: Array.isArray(f.entities) ? f.entities : [] });
      } else if (typeof x.portrait.clear === 'function') x.portrait.clear();
    } catch (e) {}
  }
  function renderPortraitList() {
    if (!btRef()) return;
    while (ptListEl.firstChild) ptListEl.removeChild(ptListEl.firstChild);
    var selN = selectedPortraits().length;
    if (btnRef) btnRef.textContent = '引用模拟画像（' + selN + '/' + portraits.length + '）';
    if (!portraits.length) {
      var em = document.createElement('div');
      em.className = 'ir-pt-empty';
      em.textContent = ptLoading ? '正在加载本案模拟画像…' : '本案暂无模拟画像成果（可在「模拟画像室」生成后引用）';
      ptListEl.appendChild(em);
      return;
    }
    portraits.forEach(function (p) {
      p = (p && typeof p === 'object') ? p : {};
      var id = String(p.id || '');
      var ttype = String(p.target_type || 'suspect');
      var f = normFeatures(p);
      var row = document.createElement('label');
      row.className = 'ir-pt' + (selIds[id] ? ' on' : '');
      var chk = document.createElement('input');
      chk.type = 'checkbox';
      chk.checked = !!selIds[id];
      chk.onchange = function () {
        if (chk.checked) selIds[id] = true; else delete selIds[id];
        row.className = 'ir-pt' + (chk.checked ? ' on' : '');
        var n = selectedPortraits().length;
        if (btnRef) btnRef.textContent = '引用模拟画像（' + n + '/' + portraits.length + '）';
        syncPortraitSketch3d();
      };
      row.appendChild(chk);
      row.appendChild(makeThumbEl(p, 'ir-pt-thumb'));
      var info = document.createElement('span');
      info.className = 'ir-pt-info';
      var nm = document.createElement('span');
      nm.className = 'ir-pt-name';
      var tag = document.createElement('span');
      tag.className = 'ir-pt-tag';
      tag.textContent = PT_TYPE_CN[ttype] || ttype || '画像';
      nm.appendChild(tag);
      nm.appendChild(document.createTextNode(String(p.name || '未命名')));
      info.appendChild(nm);
      var sum = featureSummary(p);
      if (sum) {
        var sd = document.createElement('span');
        sd.className = 'ir-pt-sum';
        sd.textContent = clipStr(sum, 110);
        info.appendChild(sd);
      }
      if (ttype === 'scene') {
        var ents = Array.isArray(f.entities) ? f.entities : [];
        if (ents.length) {
          var ed = document.createElement('span');
          ed.className = 'ir-pt-sum';
          ed.textContent = '实体：' + clipStr(ents.map(entitySummary).join(' / '), 100);
          info.appendChild(ed);
        }
      }
      row.appendChild(info);
      ptListEl.appendChild(row);
    });
  }
  function btRef() { return !!(btnRef && ptListEl); }
  function loadPortraitsFor(cid) {
    cid = String(cid || '');
    if (cid === lastPortraitCase) return;
    lastPortraitCase = cid;
    portraits = [];
    selIds = {};
    lastRefs = [];
    var seq = ++ptSeq;
    if (!cid) { ptLoading = false; renderPortraitList(); syncPortraitSketch3d(); return; }
    ptLoading = true;
    renderPortraitList();
    fetch(apiBase() + '/portrait/list?limit=30&with_png=1&case_id=' + encodeURIComponent(cid), { cache: 'no-store' })
      .then(function (resp) { return resp && resp.ok ? resp.text() : ''; })
      .then(function (txt) {
        if (seq !== ptSeq || lastPortraitCase !== cid) return;
        var d = null;
        try { d = txt ? JSON.parse(txt) : null; } catch (e) { d = null; }
        ptLoading = false;
        portraits = (d && d.ok && Array.isArray(d.portraits)) ? d.portraits : [];
        renderPortraitList();
        syncPortraitSketch3d();
      })
      .catch(function () {
        if (seq !== ptSeq || lastPortraitCase !== cid) return;
        ptLoading = false;
        portraits = [];
        renderPortraitList();
        syncPortraitSketch3d();
      });
  }

  function $(id) { return document.getElementById(id); }

  function getX3() {
    try { return window.__XZScene3D || null; } catch (e) { return null; }
  }

  function readState() {
    var x = getX3();
    if (!x || !x.innov || typeof x.innov.state !== 'function') return null;
    try { return x.innov.state(); } catch (e) { return null; }
  }

  function currentScript() {
    var st = readState();
    if (st && st.dyn && st.dyn.script && typeof st.dyn.script === 'object') return st.dyn.script;
    return null;
  }

  function scriptFromTextarea() {
    var ta = $('s3DynScript');
    if (!ta || !ta.value || !String(ta.value).trim()) return null;
    try {
      var o = JSON.parse(ta.value);
      return (o && typeof o === 'object') ? o : null;
    } catch (e) { return null; }
  }

  function hasBridge() {
    try { return (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function'); }
    catch (e) { return false; }
  }

  function setStatus(text, kind) {
    if (!statusEl) return;
    statusEl.textContent = text ? String(text) : '';
    statusEl.className = 'ir-status' + (kind ? ' ' + kind : '');
  }

  function setBusy(on) {
    busy = !!on;
    if (btnGen) btnGen.disabled = busy;
    if (btnRefine) btnRefine.disabled = busy;
    if (btnBranch) btnBranch.disabled = busy;
    if (box) box.setAttribute('aria-busy', busy ? 'true' : 'false');
  }

  function typeLabel(t) {
    return TYPE_CN[t] || t || '事件';
  }

  function injectStyle() {
    if ($('innoReenactStyle')) return;
    var css = [
      '#innoRaBox{display:flex;flex-direction:column;gap:6px;padding:8px;border-radius:11px;border:1px solid rgba(124,92,255,.30);background:rgba(12,17,31,.46);font-size:11px;color:#dfe7f5}',
      '#innoRaBox .ir-row{display:flex;gap:7px;align-items:center}',
      '#innoRaBox input#innoRaPrompt{width:100%;box-sizing:border-box;height:28px;border-radius:7px;border:1px solid rgba(255,255,255,.18);background:rgba(255,255,255,.08);color:#e6ecf8;font-size:11px;padding:0 8px;font-family:inherit;outline:none}',
      '#innoRaBox input#innoRaPrompt::placeholder{color:#7d8aa3}',
      '#innoRaBox input#innoRaPrompt:focus{border-color:rgba(124,92,255,.62);box-shadow:0 0 0 2px rgba(124,92,255,.16)}',
      '#innoRaBox .ir-actions .plan-btn{font-size:10.5px;padding:0 4px;white-space:nowrap}',
      '#innoRaBox .ir-actions .plan-btn:disabled{opacity:.55;cursor:default;filter:none}',
      '#innoRaBox .ir-status{font-size:10.5px;line-height:1.55;color:#9fb0cc;min-height:14px;white-space:pre-wrap;word-break:break-word}',
      '#innoRaBox .ir-status.err{color:#ff8aa5}',
      '#innoRaBox .ir-status.ok{color:#8ee6b4}',
      '#innoRaSummary{display:none;flex-direction:column;gap:4px;padding:6px 7px;border-radius:8px;background:rgba(255,255,255,.06);border:1px solid rgba(255,255,255,.10);font-size:10.5px;color:#d7e1f2;line-height:1.5;word-break:break-word}',
      '#innoRaSummary.show{display:flex}',
      '#innoRaSummary .ir-suminfo{color:#f0f4ff}',
      '#innoRaSummary .ir-instinfo{color:#9fb0cc}',
      '#innoRaSummary .ir-branch{padding:4px 6px;border-radius:6px;background:rgba(255,210,62,.12);border:1px solid rgba(255,210,62,.35);color:#ffe28a}',
      '#innoRaSummary .ir-branch .ir-bname{font-weight:600;color:#ffd23e;display:block}',
      '#innoRaSummary .ir-branch .ir-compare{display:block;margin-top:2px;font-size:10px;color:#ffe9a8}',
      '#innoRaSummary .ir-prov{display:flex;flex-direction:column;gap:2px;max-height:92px;overflow:auto;color:#9fb0cc}',
      '#innoRaSummary .ir-prov .ir-prov-title{color:#b9c6dc}',
      '#innoRaTimeline{display:none;flex-direction:column;gap:3px;max-height:128px;overflow:auto}',
      '#innoRaTimeline.show{display:flex}',
      '#innoRaTimeline .ir-tl-title{font-size:10px;color:#9fb0cc;margin-bottom:1px}',
      '#innoRaTimeline .ir-ev{display:flex;align-items:center;gap:6px;font-size:10.5px;color:#e6ecf8;padding:3px 6px;border-radius:6px;background:rgba(255,255,255,.06);border:1px solid rgba(255,255,255,.08);cursor:pointer;line-height:1.4}',
      '#innoRaTimeline .ir-ev:hover{background:rgba(124,92,255,.20);border-color:rgba(124,92,255,.52)}',
      '#innoRaTimeline .ir-ev .ir-dot{width:7px;height:7px;border-radius:50%;flex:none}',
      '#innoRaTimeline .ir-ev .ir-t{color:#9fd8ff;white-space:nowrap;flex:none;font-variant-numeric:tabular-nums}',
      '#innoRaTimeline .ir-ev .ir-l{min-width:0;word-break:break-word}',
      '#innoRaBox .ir-refbar{gap:6px}',
      '#innoRaBox .ir-refbtn{flex:none;height:24px;font-size:10.5px;padding:0 8px;border-radius:7px;border:1px solid rgba(124,92,255,.42);background:rgba(124,92,255,.14);color:#d9d0ff;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '#innoRaBox .ir-refbtn:hover{background:rgba(124,92,255,.28)}',
      '#innoRaBox .ir-refhint{font-size:9.5px;color:#8b96ab;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}',
      '#innoRaPortraits{display:none;flex-direction:column;gap:4px;max-height:190px;overflow:auto;border:1px solid rgba(124,92,255,.28);border-radius:9px;padding:5px;background:rgba(10,14,26,.5)}',
      '#innoRaPortraits.show{display:flex}',
      '#innoRaPortraits .ir-pt{display:flex;align-items:flex-start;gap:6px;padding:4px 5px;border-radius:7px;border:1px solid rgba(255,255,255,.08);background:rgba(255,255,255,.05);cursor:pointer;font-size:10.5px;color:#dfe7f5;line-height:1.45;min-width:0}',
      '#innoRaPortraits .ir-pt.on{border-color:rgba(124,92,255,.65);background:rgba(124,92,255,.18)}',
      '#innoRaPortraits .ir-pt input[type=checkbox]{margin:2px 0 0;flex:none}',
      '.ir-pt-thumb{width:34px;height:34px;border-radius:6px;overflow:hidden;flex:none;background:rgba(255,255,255,.08);border:1px solid rgba(255,255,255,.12);display:flex;align-items:center;justify-content:center;color:#c4b5fd;font-size:14px;line-height:1}',
      '.ir-pt-thumb img{width:100%;height:100%;object-fit:cover;display:block}',
      '.ir-pt-info{min-width:0;display:flex;flex-direction:column;gap:1px;flex:1}',
      '.ir-pt-name{font-weight:600;color:#f0f4ff;word-break:break-word}',
      '.ir-pt-tag{font-size:9px;color:#c4b5fd;border:1px solid rgba(124,92,255,.35);border-radius:5px;padding:0 4px;margin-right:4px}',
      '.ir-pt-sum{color:#9fb0cc;font-size:9.5px;word-break:break-word}',
      '.ir-pt-empty{color:#8b96ab;font-size:10px;padding:2px 3px}',
      '#innoRaSummary .ir-prefs{display:flex;flex-direction:column;gap:3px;color:#c7d2e8}',
      '#innoRaSummary .ir-pref-title{color:#b9c6dc}',
      '#innoRaSummary .ir-pref{display:flex;align-items:center;gap:6px;min-width:0}',
      '#innoRaSummary .ir-pref .ir-pt-thumb{width:26px;height:26px;font-size:11px}',
      '#innoRaSummary .ir-pref-txt{min-width:0;font-size:10px;color:#9fb0cc;word-break:break-word}'
    ].join('\n');
    var st = document.createElement('style');
    st.id = 'innoReenactStyle';
    st.type = 'text/css';
    st.appendChild(document.createTextNode(css));
    (document.head || document.documentElement || document.body).appendChild(st);
  }

  function buildUI(panel) {
    box = document.createElement('div');
    box.id = 'innoRaBox';

    var row1 = document.createElement('div');
    row1.className = 'ir-row';
    promptEl = document.createElement('input');
    promptEl.id = 'innoRaPrompt';
    promptEl.type = 'text';
    promptEl.autocomplete = 'off';
    promptEl.placeholder = '描述案发经过 / 修改指令 / 假设分支（如：嫌疑人从后门进入后摔倒）……';
    promptEl.title = '输入案发经过描述、修改指令或假设分支；回车等同「AI 自动还原」';
    row1.appendChild(promptEl);

    var row2 = document.createElement('div');
    row2.className = 'tp-actions ir-actions';

    btnGen = document.createElement('button');
    btnGen.id = 'innoRaGen';
    btnGen.type = 'button';
    btnGen.className = 'plan-btn primary';
    btnGen.textContent = 'AI 自动还原';
    btnGen.title = '从卷宗与现场标注自动生成动态还原脚本并播放';

    btnRefine = document.createElement('button');
    btnRefine.id = 'innoRaRefine';
    btnRefine.type = 'button';
    btnRefine.className = 'plan-btn';
    btnRefine.textContent = '对话改脚本';
    btnRefine.title = '把输入当作修改指令，在现有脚本基础上修改';

    btnBranch = document.createElement('button');
    btnBranch.id = 'innoRaBranch';
    btnBranch.type = 'button';
    btnBranch.className = 'plan-btn';
    btnBranch.textContent = '假设分支';
    btnBranch.title = '把输入当作假设，生成与主干对比的假设推演分支';

    row2.appendChild(btnGen);
    row2.appendChild(btnRefine);
    row2.appendChild(btnBranch);

    statusEl = document.createElement('div');
    statusEl.id = 'innoRaStatus';
    statusEl.className = 'ir-status';

    infoEl = document.createElement('div');
    infoEl.id = 'innoRaSummary';
    infoEl.className = '';

    tlEl = document.createElement('div');
    tlEl.id = 'innoRaTimeline';
    tlEl.className = '';

    /* 模拟画像引用条 */
    refBar = document.createElement('div');
    refBar.id = 'innoRaRefBar';
    refBar.className = 'ir-row ir-refbar';
    btnRef = document.createElement('button');
    btnRef.id = 'innoRaRefBtn';
    btnRef.type = 'button';
    btnRef.className = 'ir-refbtn';
    btnRef.textContent = '引用模拟画像（0）';
    btnRef.title = '展开/收起本案模拟画像成果；勾选后随推演请求引用并在结果区展示';
    btnRef.onclick = function () {
      if (!ptListEl) return;
      ptListEl.classList.toggle('show');
    };
    var refHint = document.createElement('span');
    refHint.className = 'ir-refhint';
    refHint.textContent = '勾选画像作为本次推演的参考依据';
    refBar.appendChild(btnRef);
    refBar.appendChild(refHint);
    ptListEl = document.createElement('div');
    ptListEl.id = 'innoRaPortraits';
    ptListEl.className = '';

    box.appendChild(row1);
    box.appendChild(refBar);
    box.appendChild(ptListEl);
    box.appendChild(row2);
    box.appendChild(statusEl);
    box.appendChild(infoEl);
    box.appendChild(tlEl);

    panel.appendChild(box);
  }

  function clearEl(node) {
    if (!node) return;
    while (node.firstChild) node.removeChild(node.firstChild);
  }

  function renderSummary() {
    if (!infoEl) return;
    function refsForScript(sc) {
      if (sc && sc.meta && Array.isArray(sc.meta.portrait_refs) && sc.meta.portrait_refs.length) return sc.meta.portrait_refs;
      return Array.isArray(lastRefs) ? lastRefs : [];
    }
    clearEl(infoEl);
    var sc = currentScript();
    if (!sc) { infoEl.className = ''; return; }
    infoEl.className = 'show';

    var sum = sc.summary ? String(sc.summary) : '';
    if (sum) {
      var d = document.createElement('div');
      d.className = 'ir-suminfo';
      d.textContent = '摘要：' + sum;
      infoEl.appendChild(d);
    }
    if (sc.instruction) {
      var di = document.createElement('div');
      di.className = 'ir-instinfo';
      di.textContent = '指令：' + String(sc.instruction);
      infoEl.appendChild(di);
    }
    if (sc.branch && typeof sc.branch === 'object' && (sc.branch.name || sc.branch.hypothesis)) {
      var b = document.createElement('div');
      b.className = 'ir-branch';
      var bn = document.createElement('span');
      bn.className = 'ir-bname';
      var bname = sc.branch.name ? String(sc.branch.name) : '假设分支';
      var bhyp = sc.branch.hypothesis ? String(sc.branch.hypothesis) : '';
      bn.textContent = '假设分支：' + bname + (bhyp ? '（' + bhyp + '）' : '');
      b.appendChild(bn);
      var cmp = document.createElement('span');
      cmp.className = 'ir-compare';
      cmp.textContent = '与主干对比：当前为假设推演结果，可重新生成或载入主干脚本对照';
      b.appendChild(cmp);
      infoEl.appendChild(b);
    }
    var refs = refsForScript(sc);
    if (refs.length) {
      var rw = document.createElement('div');
      rw.className = 'ir-prefs';
      var rt = document.createElement('div');
      rt.className = 'ir-pref-title';
      rt.textContent = '引用模拟画像（' + refs.length + '）：';
      rw.appendChild(rt);
      for (var ri = 0; ri < refs.length; ri++) {
        var r = refs[ri] || {};
        var row = document.createElement('div');
        row.className = 'ir-pref';
        row.appendChild(makeThumbEl({ id: r.id, target_type: r.target_type, png_b64: r.png_b64 }, 'ir-pt-thumb'));
        var tx = document.createElement('div');
        tx.className = 'ir-pref-txt';
        tx.textContent = (PT_TYPE_CN[String(r.target_type || '')] || '画像') + ' · ' + String(r.name || '未命名') + (r.summary ? ' · ' + clipStr(r.summary, 100) : '');
        row.appendChild(tx);
        rw.appendChild(row);
      }
      infoEl.appendChild(rw);
    }
    var prov = sc.provenance;
    if (prov && prov.length) {
      var pd = document.createElement('div');
      pd.className = 'ir-prov';
      var title = document.createElement('div');
      title.className = 'ir-prov-title';
      title.textContent = '推演依据：';
      pd.appendChild(title);
      for (var i = 0; i < prov.length && i < 8; i++) {
        var li = document.createElement('div');
        li.textContent = '· ' + String(prov[i]);
        pd.appendChild(li);
      }
      infoEl.appendChild(pd);
    }
  }

  function seekTo(t) {
    var sl = $('s3DynTime');
    if (!sl) return;
    var max = parseFloat(sl.max);
    var v = Number(t);
    if (!isFinite(v)) v = 0;
    if (!isFinite(max) || max <= 0) max = v;
    v = Math.max(0, Math.min(max, v));
    sl.value = String(Math.round(v * 10) / 10);
    try {
      if (typeof Event === 'function') {
        sl.dispatchEvent(new Event('input', { bubbles: false }));
      } else if (typeof sl.oninput === 'function') {
        sl.oninput({ target: sl });
      }
    } catch (e) {
      try { if (typeof sl.oninput === 'function') sl.oninput({ target: sl }); } catch (e2) {}
    }
  }

  function renderTimeline() {
    if (!tlEl) return;
    clearEl(tlEl);
    var sc = currentScript();
    var evs = (sc && Array.isArray(sc.events)) ? sc.events.slice() : [];
    if (!evs.length) { tlEl.className = ''; return; }
    evs.sort(function (a, b) {
      return (Number(a && a.t) || 0) - (Number(b && b.t) || 0);
    });
    tlEl.className = 'show';
    var title = document.createElement('div');
    title.className = 'ir-tl-title';
    title.textContent = '事件时间轴（点击跳转到对应时刻）';
    tlEl.appendChild(title);
    evs.forEach(function (e) {
      e = e || {};
      var t = Number(e.t) || 0;
      var type = String(e.type || 'trace');
      var row = document.createElement('div');
      row.className = 'ir-ev';
      row.title = '点击将时间轴跳到 ' + t.toFixed(1) + ' 秒';
      var dot = document.createElement('span');
      dot.className = 'ir-dot';
      dot.style.background = TYPE_COLOR[type] || '#9fb0cc';
      var tt = document.createElement('span');
      tt.className = 'ir-t';
      tt.textContent = t.toFixed(1) + '秒';
      var label = document.createElement('span');
      label.className = 'ir-l';
      label.textContent = '· ' + typeLabel(type) + (e.label ? ' · ' + String(e.label) : '');
      row.appendChild(dot);
      row.appendChild(tt);
      row.appendChild(label);
      row.addEventListener('click', function () { seekTo(t); });
      tlEl.appendChild(row);
    });
  }

  function scriptSig(sc) {
    if (!sc) return '';
    try {
      return [String(sc.summary || ''), String(sc.duration || ''), String(sc.instruction || ''),
        sc.actors ? sc.actors.length : 0, JSON.stringify(sc.branch || null),
        JSON.stringify(sc.meta && sc.meta.portrait_refs || null),
        JSON.stringify(sc.events || [])].join('|');
    } catch (e) { return ''; }
  }

  function syncFromState() {
    var stx = readState();
    var cidNow = (stx && stx.caseId) ? String(stx.caseId) : '';
    if (cidNow !== lastPortraitCase) {
      if (btnRef && ptListEl) loadPortraitsFor(cidNow);
      else lastPortraitCase = cidNow;
    }
    var sc = currentScript();
    var sig = scriptSig(sc);
    if (sig !== lastSig) {
      lastSig = sig;
      if (!(sc && sc.meta && Array.isArray(sc.meta.portrait_refs) && sc.meta.portrait_refs.length)) lastRefs = [];
      renderSummary();
      renderTimeline();
    }
  }

  async function runGenerate(mode, instruction) {
    if (busy) return { ok: false, message: '正在推演中，请稍候' };
    if (!hasBridge()) {
      lastError = '消息桥不可用';
      setStatus('消息桥不可用：无法调用后端生成脚本', 'err');
      return { ok: false, message: lastError };
    }
    var st = readState();
    var cid = (st && st.caseId) ? String(st.caseId) : '';
    if (!cid) {
      lastError = '请先选择案件';
      setStatus('请先在 3D 页面选择案件，再使用 AI 自动还原', 'err');
      return { ok: false, message: lastError };
    }
    if (instruction === undefined || instruction === null) {
      instruction = promptEl ? String(promptEl.value || '') : '';
    }
    instruction = String(instruction).trim();
    if (instruction.length > 2000) instruction = instruction.slice(0, 2000);

    if (mode === 'refine' && !instruction) {
      lastError = '请输入修改指令';
      setStatus('请先在输入框填写修改指令（例如：让嫌疑人走得更快 / 增加血迹事件）', 'err');
      return { ok: false, message: lastError };
    }
    var baseScript = currentScript() || scriptFromTextarea();
    if (mode === 'refine' && !baseScript) {
      lastError = '当前没有可修改的脚本';
      setStatus('当前没有可修改的脚本：请先点击「AI 自动还原」或载入脚本', 'err');
      return { ok: false, message: lastError };
    }
    if (mode === 'branch' && !instruction) {
      instruction = '嫌疑人沿另一条路线进入现场，实施行为后从相反方向离开';
    }

    /* 勾选的模拟画像：附加安全字段 + 参考描述拼入 instruction（供后端 AI 提示与本地规则检索引用） */
    var sel = selectedPortraits();
    var refText = buildRefText(sel);
    var effInstruction = instruction;
    if (refText) effInstruction = (instruction ? instruction + '\n' : '') + refText;
    if (effInstruction.length > 1500) effInstruction = effInstruction.slice(0, 1500);

    var payload = { case_id: cid, mode: mode };
    if (effInstruction) payload.instruction = effInstruction;
    if ((mode === 'refine' || mode === 'branch') && baseScript) payload.base_script = baseScript;
    if (mode === 'branch') payload.branch = { name: '假设分支', hypothesis: instruction };
    if (sel.length) {
      payload.portrait_ids = sel.map(function (p) { return String(p.id || ''); });
      payload.portraits = sel.map(function (p) {
        return { id: String(p.id || ''), target_type: String(p.target_type || ''), name: String(p.name || ''), summary: featureSummary(p) };
      });
    }
    var usedRefs = sel.map(function (p) {
      return { id: String(p.id || ''), target_type: String(p.target_type || ''), name: String(p.name || ''), summary: featureSummary(p) };
    });

    setBusy(true);
    setStatus('AI 推演中…', '');

    try {
      var raw;
      try {
        raw = await bridge.call('action', 'scene.reenact.generate', JSON.stringify(payload));
      } catch (e) {
        var em = (e && e.message) ? e.message : String(e || '请求失败');
        lastError = em;
        setStatus('调用后端失败：' + em, 'err');
        return { ok: false, message: em };
      }
      var res = raw;
      if (typeof raw === 'string') {
        try { res = raw ? JSON.parse(raw) : null; } catch (e2) { res = null; }
      }
      if (!res || typeof res !== 'object') {
        lastError = '后端返回内容无法解析';
        setStatus('后端返回内容无法解析', 'err');
        return { ok: false, message: lastError };
      }
      if (!res.ok) {
        lastError = res.message ? String(res.message) : '生成失败';
        setStatus('生成失败：' + lastError, 'err');
        return res;
      }
      var script = res.script;
      if (!script || typeof script !== 'object') {
        lastError = '后端未返回有效脚本';
        setStatus('后端未返回有效脚本', 'err');
        return { ok: false, message: lastError };
      }
      try {
        if (effInstruction) script.instruction = effInstruction;
        if (usedRefs.length) {
          if (!script.meta || typeof script.meta !== 'object') script.meta = {};
          script.meta.portrait_refs = usedRefs;
        } else if (script.meta && typeof script.meta === 'object') {
          try { delete script.meta.portrait_refs; } catch (e3b) {}
        }
      } catch (e3) {}
      var x = getX3();
      if (!x || !x.semantic || !x.semantic.dyn || typeof x.semantic.dyn.set !== 'function') {
        lastError = '3D 场景模块未就绪';
        lastResult = res;
        setStatus('3D 场景模块未就绪，无法播放脚本', 'err');
        return res;
      }
      var layer = $('scene3dLayer');
      if (typeof x.open === 'function' && (!layer || !layer.classList.contains('show'))) {
        try { x.open(); } catch (e4) {}
      }
      var setOk = false;
      try { setOk = !!x.semantic.dyn.set(script, true); } catch (e5) { setOk = false; }
      if (!setOk) {
        lastError = '脚本格式无效';
        setStatus('脚本格式无效，无法载入 3D 动态还原', 'err');
        return { ok: false, message: lastError };
      }

      lastResult = res;
      lastError = '';
      lastRefs = usedRefs;
      lastSig = null;
      syncFromState();

      var lines = [];
      var line = res.message ? String(res.message) : '';
      if (!res.ai_used && line.indexOf('本地规则') < 0) {
        line = '未配置 DeepSeek，已用本地规则生成';
      }
      if (!line) line = res.ai_used ? 'AI 推演完成，已开始播放' : '未配置 DeepSeek，已用本地规则生成';
      lines.push(line);
      var st2 = readState();
      if (!(st2 && st2.hasModel)) {
        lines.push('该案件暂无3D模型，脚本已生成但需加载现场模型后可视化');
      }
      setStatus(lines.join('\n'), res.ai_used ? 'ok' : '');
      return res;
    } finally {
      setBusy(false);
    }
  }

  function generate(mode, instruction) {
    var m = String(mode || 'generate');
    if (m !== 'generate' && m !== 'refine' && m !== 'branch') m = 'generate';
    if (instruction !== undefined && instruction !== null && typeof instruction !== 'string') {
      instruction = String(instruction);
    }
    return runGenerate(m, instruction).catch(function (err) {
      var msg = (err && err.message) ? err.message : String(err || '未知错误');
      lastError = msg;
      setBusy(false);
      setStatus('推演失败：' + msg, 'err');
      return { ok: false, message: msg };
    });
  }

  function state() {
    var sc = currentScript();
    var st = readState();
    var evs = [];
    if (sc && Array.isArray(sc.events)) {
      evs = sc.events.map(function (e) {
        e = e || {};
        return {
          t: Number(e.t) || 0,
          type: String(e.type || 'trace'),
          label: String(e.label || ''),
          pos: (e.pos && e.pos.length >= 2) ? [Number(e.pos[0]) || 0, Number(e.pos[1]) || 0] : null
        };
      }).sort(function (a, b) { return a.t - b.t; });
    }
    return {
      installed: !!box,
      busy: busy,
      caseId: (st && st.caseId) ? String(st.caseId) : '',
      hasModel: !!(st && st.hasModel),
      hasScript: !!sc,
      scriptSummary: sc ? String(sc.summary || '') : '',
      scriptInstruction: sc ? String(sc.instruction || '') : '',
      branch: (sc && sc.branch && typeof sc.branch === 'object')
        ? { name: String(sc.branch.name || ''), hypothesis: String(sc.branch.hypothesis || '') }
        : null,
      provenance: (sc && Array.isArray(sc.provenance)) ? sc.provenance.slice(0, 8).map(String) : [],
      portraits: {
        count: portraits.length,
        selected: selectedPortraits().map(function (p) { return String(p.id || ''); }),
        lastRefs: (lastRefs || []).map(function (r) { return { id: String(r.id || ''), name: String(r.name || ''), target_type: String(r.target_type || '') }; })
      },
      events: evs,
      promptValue: promptEl ? String(promptEl.value || '') : '',
      buttons: { generate: !!btnGen, refine: !!btnRefine, branch: !!btnBranch },
      lastStatus: statusEl ? String(statusEl.textContent || '') : '',
      lastError: lastError || '',
      lastResult: lastResult ? {
        ok: !!lastResult.ok,
        ai_used: !!lastResult.ai_used,
        summary: String(lastResult.summary || ''),
        message: String(lastResult.message || '')
      } : null
    };
  }

  function runSelfTest() {
    var panel = $('s3DynPanel');
    var hasPrompt = !!$('innoRaPrompt');
    var hasButtons = !!(btnGen && btnRefine && btnBranch && btnGen.disabled === false);
    return {
      ok: !!(panel && hasPrompt && btnGen && btnRefine && btnBranch),
      hasPanel: !!panel,
      hasPrompt: hasPrompt,
      hasButtons: !!(btnGen && btnRefine && btnBranch),
      buttonsEnabled: hasButtons,
      hasStyle: !!$('innoReenactStyle'),
      hasBridge: hasBridge(),
      hasScene3D: !!getX3(),
      state: state()
    };
  }

  function bindEvents() {
    btnGen.addEventListener('click', function () {
      if (busy) return;
      generate('generate', promptEl ? promptEl.value : '');
    });
    btnRefine.addEventListener('click', function () {
      if (busy) return;
      generate('refine', promptEl ? promptEl.value : '');
    });
    btnBranch.addEventListener('click', function () {
      if (busy) return;
      generate('branch', promptEl ? promptEl.value : '');
    });
    promptEl.addEventListener('keydown', function (ev) {
      if (!ev) return;
      if (ev.key === 'Enter' && !ev.shiftKey) {
        ev.preventDefault();
        if (busy) return;
        if (ev.ctrlKey || ev.metaKey) generate('refine', promptEl.value);
        else if (ev.altKey) generate('branch', promptEl.value);
        else generate('generate', promptEl.value);
      }
    });
  }

  function boot() {
    if (box && document.body && document.body.contains(box)) return true;
    var panel = $('s3DynPanel');
    if (!panel) return false;
    if ($('innoRaBox')) {
      // 已由其它实例注入：接管引用
      box = $('innoRaBox');
      promptEl = $('innoRaPrompt');
      btnGen = $('innoRaGen');
      btnRefine = $('innoRaRefine');
      btnBranch = $('innoRaBranch');
      statusEl = $('innoRaStatus');
      infoEl = $('innoRaSummary');
      tlEl = $('innoRaTimeline');
      refBar = $('innoRaRefBar');
      btnRef = $('innoRaRefBtn');
      ptListEl = $('innoRaPortraits');
      if (btnRef && !btnRef.__irBound) {
        btnRef.__irBound = true;
        btnRef.onclick = function () { if (ptListEl) ptListEl.classList.toggle('show'); };
      }
    } else {
      injectStyle();
      buildUI(panel);
      bindEvents();
    }
    if (syncTimer) clearInterval(syncTimer);
    syncTimer = setInterval(syncFromState, 800);
    syncFromState();
    return true;
  }

  function install() {
    window.XzInnovReenact = {
      __installed: true,
      generate: function (mode, instruction) { return generate(mode, instruction); },
      state: state,
      runSelfTest: runSelfTest,
      refresh: function () { lastSig = null; syncFromState(); return state(); },
      _seek: function (t) { seekTo(t); }
    };
  }

  function tryBoot() {
    if (boot()) {
      install();
      return;
    }
    if (bootTries < 40) {
      bootTries++;
      setTimeout(tryBoot, 150);
    } else if (!window.XzInnovReenact) {
      install();
    }
  }

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', tryBoot);
  } else {
    tryBoot();
  }
})();
