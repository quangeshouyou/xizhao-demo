/* 实景世界 · 场景生成面板（原生 JS，无外部依赖）
 * 功能：上传实拍照片/视频抽帧 → 调用后端 scene.world.generate（照片+AI+3DGS+本地 Blender-lite）
 *       → window.XZWorld.loadScene(scene) 展示；历史世界载入/导出 Blender 脚本/删除。
 * 导出：window.XZWorldGen = { openPanel, close, generate, list, load, exportBlender, state, runSelfTest }
 */
(function () {
  'use strict';
  if (window.XZWorldGen && window.XZWorldGen.__xzwg) return;

  var VERSION = '1.0.0';
  var API_BASE = window.__xzApiBase || 'http://127.0.0.1:8766';
  var MAX_PHOTOS = 12;
  var MAX_VIDEO_FRAMES = 4;
  var MAX_EDGE = 1280;
  var JPEG_Q = 0.85;

  var ST = {
    injected: false,
    panelOpen: false,
    caseId: '',
    cases: [],
    models: [],
    photos: [],
    videoFrames: [],
    busy: false,
    lastResult: null,
    lastError: '',
    history: [],
    lastGeneratedAt: 0,
    loadSceneTimer: null,
    progressTimer: null,
    /* 照片真实重建（photo3d）状态 */
    reconPhotos: [],
    reconBusy: false,
    reconJobId: '',
    reconTimer: null,
    reconLast: null,
    reconList: [],
    reconMode: 'train',
    reconModeTouched: false,
    reconQuality: 'fast',
    reconTarget: 'new',
    reconPeer: '',
    reconEnginesLoaded: false,
    reconPlatform: 'windows',
    reconTrainAvailable: false,
    reconQualities: null,
    reconDetailJob: '',
    reconDetail: null,
    reconEditJob: '',
    reconDropLow: false,
    reconRunningResumed: false
  };

  var UI = {
    mask: null, card: null, caseSel: null, titleEl: null, promptEl: null,
    photoInput: null, photoList: null, videoInput: null, videoList: null,
    modelSel: null, btnGen: null, btnRegen: null, btnClear: null,
    statusEl: null, resultEl: null, histList: null, histRefresh: null,
    modelRefresh: null, caseRefresh: null, previewText: null, previewMask: null,
    reconFileInput: null, reconListEl: null, reconModeSel: null, reconTargetSel: null,
    reconPeerEl: null, btnRecon: null, reconStatusEl: null, reconHistEl: null,
    reconProgEl: null, reconBarEl: null, reconHistTitle: null,
    reconQualitySel: null, reconStepsEl: null, reconMaxViewsEl: null, reconVideoChk: null,
    reconCancelBtn: null, reconStatsEl: null, reconDropChk: null, reconDetailEl: null
  };

  var EXAMPLES = [
    '真实房间还原：以 3DGS 房间扫描为几何骨架，融合实拍照片，不添加程序化假场景',
    '夜晚的港口仓库现场，东门监控、货架、集装箱，有巡逻人员和叉车',
    '白天繁忙的城市街区，建筑、汽车、行人、树木，晴朗天气',
    '黄昏的旧仓库室内，货架和木箱，警犬与值班员',
    '清晨的机场跑道，航站楼、飞机、地勤车辆，薄雾',
    '雨夜的城市街区，路口监控、警车与行人',
    '夜晚的港口码头，龙门吊、货轮、海鸥与巡逻人员'
  ];

  /* ---------------- 基础工具 ---------------- */
  function $(id) { try { return document.getElementById(id); } catch (e) { return null; } }
  function errMsg(e) {
    if (!e) return '未知错误';
    if (typeof e === 'string') return e;
    return String(e.message || e.err || e);
  }
  function clipText(s, n) {
    s = String(s == null ? '' : s).replace(/\s+/g, ' ').trim();
    return s.length > n ? (s.slice(0, n) + '…') : s;
  }
  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined && text !== null) e.textContent = String(text);
    return e;
  }
  function clearEl(e) { if (!e) return; while (e.firstChild) e.removeChild(e.firstChild); }
  function hasBridge() {
    try { return (typeof bridge !== 'undefined' && bridge && typeof bridge.call === 'function'); }
    catch (e) { return false; }
  }
  function toastMsg(msg) {
    if (!msg) return;
    try { if (typeof window.toast === 'function') { window.toast(String(msg)); return; } } catch (e) {}
    try {
      var t = el('div', 'xzwg-toast', msg);
      document.body.appendChild(t);
      setTimeout(function () { if (t.parentNode) t.parentNode.removeChild(t); }, 3200);
    } catch (e2) {}
  }
  function current3DCaseId() {
    try {
      var x = window.__XZScene3D;
      if (x && x.innov && typeof x.innov.state === 'function') {
        var s = x.innov.state();
        if (s && s.caseId) return String(s.caseId);
      }
    } catch (e) {}
    return '';
  }
  function fetchJson(path) {
    return fetch(API_BASE + path, { cache: 'no-store' }).then(function (res) {
      if (!res.ok) throw new Error('HTTP ' + res.status);
      return res.json();
    });
  }
  function actionCall(name, args) {
    if (!hasBridge()) return Promise.reject(new Error('宿主桥不可用（bridge.call 缺失）'));
    var raw;
    try { raw = bridge.call('action', name, JSON.stringify(args || {})); }
    catch (e) { return Promise.reject(e); }
    return Promise.resolve(raw).then(function (r) {
      var res = r;
      if (typeof r === 'string') {
        try { res = r ? JSON.parse(r) : null; } catch (e2) { res = null; }
      }
      if (!res || typeof res !== 'object') throw new Error('后端返回内容无法解析');
      if (res.ok === false || res.ok === 0) throw new Error(res.message ? String(res.message) : '操作失败');
      return res;
    });
  }

  /* ---------------- 手机拍照上传 ---------------- */
  function getActiveCaseId() {
    return (UI.caseSel && UI.caseSel.value) || ST.caseId || current3DCaseId() || '';
  }
  function openPhoneUpload() {
    if (!hasBridge()) { setStatus('宿主桥不可用，无法生成手机上传链接', 'err'); return; }
    var cid = getActiveCaseId();
    Promise.resolve(bridge.call('sync.phone_url', cid ? String(cid) : '')).then(function (r) {
      var res = r;
      if (typeof r === 'string') { try { res = JSON.parse(r); } catch (e) { res = { ok: false, message: r }; } }
      if (!res || res.ok === false || !res.url) {
        setStatus('生成手机上传链接失败：' + ((res && res.message) || '未知错误'), 'err');
        return;
      }
      showPhoneLinkModal(String(res.url), cid);
    }).catch(function (e) {
      setStatus('生成手机上传链接失败：' + errMsg(e), 'err');
    });
  }
  function showPhoneLinkModal(url, cid) {
    try {
      var old = document.getElementById('xzwgPhoneMask');
      if (old && old.parentNode) old.parentNode.removeChild(old);
      var mask = el('div', '');
      mask.id = 'xzwgPhoneMask';
      mask.style.cssText = 'position:fixed;inset:0;z-index:120;display:grid;place-items:center;background:rgba(2,6,14,.78);backdrop-filter:blur(8px)';
      var card = el('div', '');
      card.style.cssText = 'width:min(520px,92vw);padding:20px 22px;border-radius:16px;background:linear-gradient(165deg,#0e203f,#081426);border:1px solid rgba(96,170,255,.32);color:#e8f1ff;font-family:"Microsoft YaHei",sans-serif;box-shadow:0 24px 70px rgba(0,0,0,.55)';
      var h = el('div', '', '手机拍照上传到犀照');
      h.style.cssText = 'font-size:16px;font-weight:700;margin-bottom:8px;color:#f2f8ff';
      var p = el('div', '', '① 手机与电脑连接同一 Wi-Fi；② 用手机浏览器打开下面的链接（或复制发到手机）；③ 点「拍照上传」或「从相册选择」，照片会自动上传到犀照并关联到当前案件' + (cid ? '（' + cid + '）' : '') + '，自动触发入库与视觉分析。');
      p.style.cssText = 'font-size:12px;color:#9db8d6;line-height:1.8;margin-bottom:12px';
      var ta = el('textarea', '');
      ta.readOnly = true;
      ta.value = url;
      ta.style.cssText = 'width:100%;height:74px;resize:none;padding:9px 10px;border-radius:10px;border:1px solid rgba(96,170,255,.3);background:#081426;color:#a9f1ff;font-size:12px;font-family:Consolas,monospace;box-sizing:border-box;outline:none';
      var row = el('div', '');
      row.style.cssText = 'display:flex;gap:8px;margin-top:12px;flex-wrap:wrap';
      var bCopy = el('button', 'xzwg-btn sm gold', '复制链接');
      bCopy.style.cssText = 'height:32px;padding:0 14px;border-radius:9px;border:1px solid rgba(255,203,107,.5);background:rgba(56,38,8,.7);color:#ffdd9a;cursor:pointer;font-size:12px';
      bCopy.addEventListener('click', function () {
        try {
          ta.select(); ta.setSelectionRange(0, url.length);
          var ok = false;
          try { ok = document.execCommand('copy'); } catch (e0) {}
          if (!ok && navigator.clipboard && navigator.clipboard.writeText) navigator.clipboard.writeText(url).catch(function () {});
          bCopy.textContent = '已复制';
          setTimeout(function () { bCopy.textContent = '复制链接'; }, 1600);
        } catch (e1) {}
      });
      var bClose = el('button', 'xzwg-btn sm', '关闭');
      bClose.style.cssText = 'height:32px;padding:0 14px;border-radius:9px;border:1px solid rgba(96,170,255,.3);background:rgba(10,24,48,.8);color:#d8e9ff;cursor:pointer;font-size:12px';
      bClose.addEventListener('click', function () { if (mask.parentNode) mask.parentNode.removeChild(mask); });
      row.appendChild(bCopy); row.appendChild(bClose);
      card.appendChild(h); card.appendChild(p); card.appendChild(ta); card.appendChild(row);
      mask.appendChild(card);
      mask.addEventListener('click', function (ev) { if (ev.target === mask && mask.parentNode) mask.parentNode.removeChild(mask); });
      document.body.appendChild(mask);
      try { ta.focus(); ta.select(); } catch (e2) {}
    } catch (e) { setStatus('显示上传链接失败：' + errMsg(e), 'err'); }
  }

  /* ---------------- 图片压缩 / 视频抽帧 ---------------- */
  function loadImageFromFile(file) {
    return new Promise(function (resolve, reject) {
      var reader;
      try { reader = new FileReader(); } catch (e) { reject(new Error('浏览器不支持 FileReader')); return; }
      reader.onerror = function () { reject(new Error('读取文件失败')); };
      reader.onload = function () {
        var img = new Image();
        img.onload = function () { resolve(img); };
        img.onerror = function () { reject(new Error('图片解析失败')); };
        try { img.src = String(reader.result || ''); } catch (e) { reject(new Error('图片加载失败')); }
      };
      try { reader.readAsDataURL(file); } catch (e) { reject(new Error('读取文件失败')); }
    });
  }
  function compressImageFile(file) {
    return loadImageFromFile(file).then(function (img) {
      var w = img.naturalWidth || img.width || 0;
      var h = img.naturalHeight || img.height || 0;
      if (!w || !h) throw new Error('图片尺寸无效');
      var scale = Math.min(1, MAX_EDGE / Math.max(w, h));
      var cw = Math.max(1, Math.round(w * scale));
      var ch = Math.max(1, Math.round(h * scale));
      var cv = document.createElement('canvas');
      cv.width = cw; cv.height = ch;
      var ctx = cv.getContext('2d');
      ctx.drawImage(img, 0, 0, cw, ch);
      var url = cv.toDataURL('image/jpeg', JPEG_Q);
      var idx = url.indexOf(',');
      var b64 = idx >= 0 ? url.slice(idx + 1) : '';
      if (!b64) throw new Error('图片压缩失败');
      if (b64.length > 7600000) throw new Error('压缩后图片仍超过大小上限（约 6MB）');
      return {
        name: file && file.name ? String(file.name) : ('照片' + Date.now() + '.jpg'),
        mime: 'image/jpeg', data: b64, thumb: url, w: cw, h: ch
      };
    });
  }
  function extractVideoFrames(file, count) {
    return new Promise(function (resolve) {
      var url = '', v, timer = null, done = false, frames = [];
      function cleanup() { try { if (url) URL.revokeObjectURL(url); } catch (e) {} }
      function finish() {
        if (done) return;
        done = true;
        try { if (timer) clearTimeout(timer); } catch (e) {}
        cleanup();
        resolve(frames);
      }
      try {
        url = URL.createObjectURL(file);
        v = document.createElement('video');
        v.preload = 'auto'; v.muted = true; v.playsInline = true;
      } catch (e) { resolve([]); return; }
      timer = setTimeout(finish, 9000);
      v.onerror = function () { finish(); };
      v.onloadedmetadata = function () {
        var dur = (isFinite(v.duration) && v.duration > 0) ? v.duration : 1;
        var pts = count >= 3 ? [0.12, 0.5, 0.85] : [0.25, 0.75];
        var idx = 0;
        var canvas = document.createElement('canvas');
        function seekNext() {
          if (done) return;
          if (idx >= pts.length) { finish(); return; }
          try { v.currentTime = Math.max(0, Math.min(dur * pts[idx], dur - 0.05)); }
          catch (e) { finish(); }
        }
        v.onseeked = function () {
          if (done) return;
          try {
            var w = v.videoWidth || 640, h = v.videoHeight || 360;
            var scale = Math.min(1, MAX_EDGE / Math.max(w, h));
            canvas.width = Math.max(1, Math.round(w * scale));
            canvas.height = Math.max(1, Math.round(h * scale));
            var ctx = canvas.getContext('2d');
            ctx.drawImage(v, 0, 0, canvas.width, canvas.height);
            var dataUrl = canvas.toDataURL('image/jpeg', JPEG_Q);
            var b64 = dataUrl.split(',')[1] || '';
            if (b64) {
              frames.push({
                name: (file && file.name ? String(file.name) : '视频') + ' · 帧' + (frames.length + 1),
                mime: 'image/jpeg', data: b64, thumb: dataUrl, w: canvas.width, h: canvas.height
              });
            }
          } catch (e) {}
          idx++;
          seekNext();
        };
        seekNext();
      };
      try { v.src = url; } catch (e) { finish(); }
    });
  }

  function arrLen(a) { return Array.isArray(a) ? a.length : 0; }
  function JStr(o, k) { try { return (o && typeof o === 'object' && typeof o[k] === 'string') ? o[k] : ''; } catch (e) { return ''; } }

  /* ---------------- 样式注入 ---------------- */
  function injectStyle() {
    try {
      if (document.getElementById('xzwgStyle')) { ST.injected = true; return; }
      var css = [
        '.xzwg-chip{background:linear-gradient(140deg,rgba(232,195,106,.18),rgba(79,217,255,.10))!important;border-color:rgba(232,195,106,.42)!important;color:#f0dc9e!important}',
        '.xzwg-chip:hover{color:#fff7dc!important;border-color:rgba(232,195,106,.75)!important}',
        '.xzwg-chip .xzwg-ic{font-size:12px;line-height:1;color:#e8c36a}',
        '.xzwg-mask{position:fixed;inset:0;z-index:140;display:none;align-items:center;justify-content:center;background:rgba(3,7,16,.66);backdrop-filter:blur(10px);-webkit-backdrop-filter:blur(10px)}',
        '.xzwg-mask.show{display:flex}',
        '.xzwg-card{width:min(940px,95vw);max-height:92vh;display:flex;flex-direction:column;border-radius:18px;overflow:hidden;color:#dbe7f7;font-family:inherit;font-size:12px;',
        ' background:radial-gradient(1200px 400px at 8% -10%,rgba(79,217,255,.14),transparent 60%),radial-gradient(900px 380px at 100% 0%,rgba(232,195,106,.12),transparent 62%),linear-gradient(165deg,#0a1426 0%,#0b1a31 48%,#0c1a2c 100%);',
        ' border:1px solid rgba(232,195,106,.36);box-shadow:0 28px 90px rgba(0,0,0,.62),0 0 0 1px rgba(79,217,255,.08) inset}',
        '.xzwg-head{flex:none;display:flex;align-items:center;gap:10px;padding:14px 18px 12px;border-bottom:1px solid rgba(232,195,106,.22);background:linear-gradient(90deg,rgba(232,195,106,.08),rgba(79,217,255,.05))}',
        '.xzwg-title{font-size:15px;font-weight:700;letter-spacing:.5px;color:#f3e2b0;display:flex;align-items:center;gap:8px}',
        '.xzwg-title .dot{width:8px;height:8px;border-radius:50%;background:linear-gradient(135deg,#e8c36a,#4fd9ff);box-shadow:0 0 10px rgba(79,217,255,.8)}',
        '.xzwg-sub{font-size:10.5px;color:#8fa6c4;margin-left:2px}',
        '.xzwg-x{margin-left:auto;width:28px;height:28px;border-radius:8px;border:1px solid rgba(255,255,255,.16);background:rgba(255,255,255,.06);color:#cfdcf2;font-size:15px;line-height:1;cursor:pointer;font-family:inherit;padding:0}',
        '.xzwg-x:hover{background:rgba(255,90,120,.22);border-color:rgba(255,90,120,.5);color:#fff}',
        '.xzwg-body{flex:1;min-height:0;display:grid;grid-template-columns:minmax(0,1.18fr) minmax(0,.82fr);gap:0}',
        '.xzwg-left{padding:14px 16px 16px;overflow-y:auto;display:flex;flex-direction:column;gap:10px;border-right:1px solid rgba(255,255,255,.08)}',
        '.xzwg-right{padding:14px 14px 16px;overflow-y:auto;display:flex;flex-direction:column;gap:8px;background:rgba(3,8,18,.35)}',
        '.xzwg-sec{display:flex;flex-direction:column;gap:5px}',
        '.xzwg-lbl{font-size:11px;color:#a9bcd8;font-weight:600;display:flex;align-items:center;gap:6px}',
        '.xzwg-lbl .tag{font-size:9.5px;font-weight:500;color:#e8c36a;border:1px solid rgba(232,195,106,.38);border-radius:5px;padding:0 5px;line-height:15px}',
        '.xzwg-lbl .spacer{flex:1}',
        '.xzwg-row{display:flex;gap:8px;align-items:center;flex-wrap:wrap}',
        '.xzwg-input,.xzwg-select,.xzwg-textarea{width:100%;box-sizing:border-box;border-radius:9px;border:1px solid rgba(140,170,210,.25);background:rgba(8,18,34,.82);color:#e7f0fd;font-family:inherit;font-size:12px;outline:none}',
        '.xzwg-input,.xzwg-select{height:32px;padding:0 10px}',
        '.xzwg-textarea{min-height:74px;padding:8px 10px;resize:vertical;line-height:1.55}',
        '.xzwg-input:focus,.xzwg-select:focus,.xzwg-textarea:focus{border-color:rgba(79,217,255,.65);box-shadow:0 0 0 2px rgba(79,217,255,.14)}',
        '.xzwg-input::placeholder,.xzwg-textarea::placeholder{color:#6e84a3}',
        '.xzwg-select option{background:#0c1a2e;color:#e7f0fd}',
        '.xzwg-btn{height:30px;padding:0 12px;border-radius:9px;border:1px solid rgba(140,170,210,.28);background:rgba(255,255,255,.06);color:#dce8fa;font-family:inherit;font-size:11.5px;cursor:pointer;display:inline-flex;align-items:center;gap:5px;white-space:nowrap}',
        '.xzwg-btn:hover{border-color:rgba(79,217,255,.6);background:rgba(79,217,255,.12);color:#fff}',
        '.xzwg-btn:disabled{opacity:.5;cursor:default;filter:none}',
        '.xzwg-btn.primary{border:0;font-weight:700;color:#0a1424;background:linear-gradient(120deg,#e8c36a 0%,#f6e6a8 38%,#4fd9ff 100%);box-shadow:0 4px 18px rgba(232,195,106,.28)}',
        '.xzwg-btn.primary:hover{filter:brightness(1.08);color:#0a1424}',
        '.xzwg-btn.gold{border-color:rgba(232,195,106,.45);color:#f3dfa4;background:rgba(232,195,106,.10)}',
        '.xzwg-btn.gold:hover{background:rgba(232,195,106,.2);border-color:rgba(232,195,106,.75);color:#fff7dd}',
        '.xzwg-btn.danger{border-color:rgba(255,110,130,.35);color:#ffb3bf;background:rgba(255,90,120,.08)}',
        '.xzwg-btn.danger:hover{background:rgba(255,90,120,.2);border-color:rgba(255,110,130,.65);color:#fff}',
        '.xzwg-btn.sm{height:25px;padding:0 8px;font-size:10.5px;border-radius:7px}',
        '.xzwg-hint{font-size:10.5px;color:#7f95b4;line-height:1.5}',
        '.xzwg-examples{display:flex;flex-wrap:wrap;gap:5px}',
        '.xzwg-ex{margin:0;padding:2px 8px;border-radius:999px;border:1px solid rgba(79,217,255,.24);background:rgba(79,217,255,.07);color:#9fdcf2;font-size:10px;cursor:pointer;font-family:inherit;line-height:17px}',
        '.xzwg-ex:hover{border-color:rgba(79,217,255,.6);background:rgba(79,217,255,.16);color:#e6f8ff}',
        '.xzwg-thumbs{display:grid;grid-template-columns:repeat(auto-fill,minmax(74px,1fr));gap:7px}',
        '.xzwg-thumb{position:relative;border-radius:8px;overflow:hidden;border:1px solid rgba(232,195,106,.35);background:#08121f;aspect-ratio:4/3}',
        '.xzwg-thumb img{width:100%;height:100%;object-fit:cover;display:block}',
        '.xzwg-thumb .name{position:absolute;left:0;right:0;bottom:0;padding:2px 4px;font-size:9px;color:#e9f1ff;background:linear-gradient(transparent,rgba(0,0,0,.78));white-space:nowrap;overflow:hidden;text-overflow:ellipsis}',
        '.xzwg-thumb .rm{position:absolute;top:2px;right:2px;width:18px;height:18px;border-radius:50%;border:0;background:rgba(0,0,0,.62);color:#ffd0d8;font-size:11px;line-height:18px;text-align:center;cursor:pointer;padding:0;font-family:inherit}',
        '.xzwg-thumb .rm:hover{background:rgba(255,80,110,.85);color:#fff}',
        '.xzwg-thumb .badge{position:absolute;top:2px;left:2px;font-size:8.5px;padding:1px 4px;border-radius:5px;background:rgba(79,217,255,.85);color:#04121e;font-weight:700}',
        '.xzwg-empty{padding:8px;border-radius:8px;border:1px dashed rgba(140,170,210,.25);color:#7489a8;font-size:10.5px;text-align:center}',
        '.xzwg-status{min-height:16px;font-size:11px;line-height:1.6;color:#9fb4d2;white-space:pre-wrap;word-break:break-word;padding:7px 9px;border-radius:8px;border:1px solid rgba(255,255,255,.07);background:rgba(255,255,255,.035)}',
        '.xzwg-status:empty{display:none}',
        '.xzwg-status.ok{color:#8ee8b9;border-color:rgba(110,231,168,.28);background:rgba(110,231,168,.07)}',
        '.xzwg-status.err{color:#ff9fb2;border-color:rgba(255,110,130,.32);background:rgba(255,90,120,.08)}',
        '.xzwg-status.busy{color:#9fdcf2;border-color:rgba(79,217,255,.30);background:rgba(79,217,255,.07)}',
        '.xzwg-result{display:none;flex-direction:column;gap:6px;padding:9px 10px;border-radius:10px;border:1px solid rgba(232,195,106,.3);background:linear-gradient(150deg,rgba(232,195,106,.08),rgba(79,217,255,.05));font-size:11px;line-height:1.55;color:#dfe9f9;word-break:break-word}',
        '.xzwg-result.show{display:flex}',
        '.xzwg-result .rt{font-weight:700;color:#f3e2b0;display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
        '.xzwg-result .pill{font-size:9.5px;font-weight:600;padding:1px 7px;border-radius:999px;line-height:16px}',
        '.xzwg-result .pill.ai{background:rgba(79,217,255,.2);color:#9fe6ff;border:1px solid rgba(79,217,255,.45)}',
        '.xzwg-result .pill.local{background:rgba(232,195,106,.18);color:#f3dfa4;border:1px solid rgba(232,195,106,.42)}',
        '.xzwg-result .pill.hybrid{background:rgba(142,232,185,.16);color:#9df0c2;border:1px solid rgba(142,232,185,.4)}',
        '.xzwg-result .rmeta{font-size:10.5px;color:#9fb4d2}',
        '.xzwg-result .rnotes{font-size:10px;color:#8599b6}',
        '.xzwg-hist-title{font-size:11.5px;font-weight:700;color:#f0dca4;display:flex;align-items:center;gap:6px;padding-bottom:2px}',
        '.xzwg-hist-title .spacer{flex:1}',
        '.xzwg-hist{display:flex;flex-direction:column;gap:7px}',
        '.xzwg-item{padding:8px 9px;border-radius:10px;border:1px solid rgba(255,255,255,.09);background:rgba(255,255,255,.045);display:flex;flex-direction:column;gap:6px}',
        '.xzwg-item:hover{border-color:rgba(232,195,106,.35);background:rgba(232,195,106,.055)}',
        '.xzwg-item .h{font-size:11.5px;font-weight:600;color:#e9f2ff;line-height:1.4;word-break:break-word}',
        '.xzwg-item .m{display:flex;flex-wrap:wrap;gap:5px;font-size:9.5px;color:#8fa6c4;align-items:center}',
        '.xzwg-item .m .pill{padding:0 6px;border-radius:999px;border:1px solid rgba(79,217,255,.25);color:#9fdcf2;line-height:15px}',
        '.xzwg-item .btns{display:flex;gap:5px;flex-wrap:wrap}',
        '.xzwg-rc-wrap{display:flex;flex-wrap:wrap;gap:5px}',
        '.xzwg-rchip{display:inline-flex;align-items:center;gap:4px;max-width:100%;padding:2px 6px 2px 8px;border-radius:999px;border:1px solid rgba(232,195,106,.36);background:rgba(232,195,106,.09);color:#f0dc9e;font-size:10px;line-height:18px}',
        '.xzwg-rchip span.n{max-width:150px;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}',
        '.xzwg-rchip button{border:0;background:transparent;color:#ffc2cd;cursor:pointer;font-size:12px;line-height:14px;padding:0 2px;font-family:inherit}',
        '.xzwg-rchip button:hover{color:#fff}',
        '.xzwg-rlist{display:flex;flex-direction:column;gap:6px}',
        '.xzwg-ritem{display:flex;align-items:center;gap:6px;padding:6px 8px;border-radius:9px;border:1px solid rgba(255,255,255,.08);background:rgba(255,255,255,.03)}',
        '.xzwg-ritem .meta{flex:1;min-width:0;font-size:10.5px;color:#a9bcd8;line-height:1.45;word-break:break-word}',
        '.xzwg-ritem .meta b{color:#f0dca4}',
        '.xzwg-prog{height:6px;border-radius:4px;background:rgba(255,255,255,.08);overflow:hidden}',
        '.xzwg-prog .bar{height:100%;width:0;background:linear-gradient(90deg,#e8c36a,#4fd9ff);transition:width .25s ease}',
        '.xzwg-foot{flex:none;padding:8px 16px;border-top:1px solid rgba(255,255,255,.08);font-size:10px;color:#7388a6;background:rgba(3,8,18,.4);display:flex;gap:8px;flex-wrap:wrap;align-items:center}',
        '.xzwg-foot .spacer{flex:1}',
        '.xzwg-toast{position:fixed;left:50%;bottom:38px;transform:translateX(-50%);z-index:200;padding:8px 16px;border-radius:10px;background:rgba(10,20,36,.94);border:1px solid rgba(232,195,106,.45);color:#f3e2b0;font-size:12px;box-shadow:0 8px 28px rgba(0,0,0,.5)}',
        '.xzwg-prev{position:fixed;inset:0;z-index:160;display:flex;align-items:center;justify-content:center;background:rgba(3,7,16,.7)}',
        '.xzwg-prev .box{width:min(760px,92vw);max-height:88vh;display:flex;flex-direction:column;gap:8px;padding:14px;border-radius:14px;background:#0b1628;border:1px solid rgba(232,195,106,.4);color:#dbe7f7}',
        '.xzwg-prev textarea{width:100%;box-sizing:border-box;height:56vh;border-radius:9px;border:1px solid rgba(140,170,210,.25);background:#071120;color:#cfe2fa;font-family:Consolas,Menlo,monospace;font-size:11px;padding:8px;line-height:1.5;resize:none;outline:none}',
        '@media (max-width:760px){.xzwg-body{grid-template-columns:1fr}.xzwg-left{border-right:0;border-bottom:1px solid rgba(255,255,255,.08)}.xzwg-card{width:96vw;max-height:94vh}}'
      ].join('\n');
      var st = document.createElement('style');
      st.id = 'xzwgStyle';
      st.type = 'text/css';
      st.appendChild(document.createTextNode(css));
      (document.head || document.documentElement).appendChild(st);
      ST.injected = true;
    } catch (e) {}
  }

  /* ---------------- 入口：集成到现场 3D（不再单独注入主界面按钮） ---------------- */
  function injectEntry() {
    try {
      var oldTop = document.getElementById('btnWorldGenTop');
      if (oldTop && oldTop.parentNode) oldTop.parentNode.removeChild(oldTop);
      return true;
    } catch (e) { return false; }
  }

  /* ---------------- 面板 DOM ---------------- */
  function buildPanel() {
    if (UI.mask && UI.mask.parentNode) return;
    var mask = el('div', 'xzwg-mask');
    mask.id = 'xzwgMask';
    var card = el('div', 'xzwg-card');
    card.id = 'xzwgCard';

    /* 头部 */
    var head = el('div', 'xzwg-head');
    var title = el('div', 'xzwg-title');
    title.appendChild(el('span', 'dot'));
    title.appendChild(document.createTextNode('实景世界 · 场景生成'));
    head.appendChild(title);
    head.appendChild(el('span', 'xzwg-sub', '照片 + 3DGS + 程序化场景融合 / Blender-lite'));
    var x = el('button', 'xzwg-x', '×');
    x.title = '关闭';
    x.addEventListener('click', close);
    head.appendChild(x);
    card.appendChild(head);

    /* 主体 */
    var body = el('div', 'xzwg-body');
    var left = el('div', 'xzwg-left');
    var right = el('div', 'xzwg-right');

    /* 案件 */
    var secCase = el('div', 'xzwg-sec');
    var lblCase = el('div', 'xzwg-lbl');
    lblCase.appendChild(document.createTextNode('案件'));
    var sp1 = el('span', 'spacer'); lblCase.appendChild(sp1);
    var btnCaseRefresh = el('button', 'xzwg-btn sm', '刷新案件');
    btnCaseRefresh.addEventListener('click', function () { refreshCases().then(function () { refreshModels(); refreshHistory(); }); });
    lblCase.appendChild(btnCaseRefresh);
    secCase.appendChild(lblCase);
    var caseSel = el('select', 'xzwg-select');
    caseSel.id = 'xzwgCase';
    caseSel.addEventListener('change', function () {
      ST.caseId = caseSel.value || '';
      refreshModels();
      refreshHistory();
      refreshReconList();
    });
    UI.caseSel = caseSel;
    secCase.appendChild(caseSel);
    left.appendChild(secCase);

    /* 标题 */
    var secTitle = el('div', 'xzwg-sec');
    var lblTitle = el('div', 'xzwg-lbl');
    lblTitle.appendChild(document.createTextNode('世界标题'));
    lblTitle.appendChild(el('span', 'tag', '可选'));
    secTitle.appendChild(lblTitle);
    var titleEl = el('input', 'xzwg-input');
    titleEl.id = 'xzwgTitle';
    titleEl.type = 'text';
    titleEl.maxLength = 120;
    titleEl.placeholder = '留空自动生成：案件标题 · 实景世界';
    UI.titleEl = titleEl;
    secTitle.appendChild(titleEl);
    left.appendChild(secTitle);

    /* 自然语言描述 */
    var secPrompt = el('div', 'xzwg-sec');
    var lblPrompt = el('div', 'xzwg-lbl');
    lblPrompt.appendChild(document.createTextNode('场景描述'));
    lblPrompt.appendChild(el('span', 'tag', '自然语言'));
    secPrompt.appendChild(lblPrompt);
    var promptEl = el('textarea', 'xzwg-textarea');
    promptEl.id = 'xzwgPrompt';
    promptEl.maxLength = 1000;
    promptEl.placeholder = '描述你要生成的实景世界：场所、时间、天气、物体、人物与动态事件…\n例如：夜晚的港口仓库现场，东门监控、货架、集装箱，有巡逻人员和叉车';
    UI.promptEl = promptEl;
    secPrompt.appendChild(promptEl);
    var exWrap = el('div', 'xzwg-examples');
    EXAMPLES.forEach(function (txt) {
      var b = el('button', 'xzwg-ex', clipText(txt, 20));
      b.title = txt;
      b.addEventListener('click', function () { try { promptEl.value = txt; promptEl.focus(); } catch (e) {} });
      exWrap.appendChild(b);
    });
    secPrompt.appendChild(exWrap);
    left.appendChild(secPrompt);

    /* 照片上传 */
    var secPhoto = el('div', 'xzwg-sec');
    var lblPhoto = el('div', 'xzwg-lbl');
    lblPhoto.appendChild(document.createTextNode('现场照片'));
    lblPhoto.appendChild(el('span', 'tag', '最多 12 张，自动压缩至 1280'));
    var sp2 = el('span', 'spacer'); lblPhoto.appendChild(sp2);
    var photoBtn = el('button', 'xzwg-btn sm gold', '选择照片');
    photoBtn.addEventListener('click', function () { try { UI.photoInput.click(); } catch (e) {} });
    lblPhoto.appendChild(photoBtn);
    var phoneBtn = el('button', 'xzwg-btn sm cyan', '手机拍照上传');
    phoneBtn.title = '生成手机浏览器上传链接：手机拍照/选图后直接传回犀照并自动入库到当前案件';
    phoneBtn.addEventListener('click', function () { openPhoneUpload(); });
    lblPhoto.appendChild(phoneBtn);
    secPhoto.appendChild(lblPhoto);
    var photoInput = el('input', '');
    photoInput.id = 'xzwgPhotoInput';
    photoInput.type = 'file';
    photoInput.accept = 'image/*';
    photoInput.multiple = true;
    photoInput.style.display = 'none';
    photoInput.addEventListener('change', function () {
      var files = [];
      try { files = Array.prototype.slice.call(photoInput.files || []); } catch (e) { files = []; }
      try { photoInput.value = ''; } catch (e2) {}
      addPhotoFiles(files);
    });
    UI.photoInput = photoInput;
    secPhoto.appendChild(photoInput);
    var photoList = el('div', 'xzwg-thumbs');
    photoList.id = 'xzwgPhotoList';
    UI.photoList = photoList;
    secPhoto.appendChild(photoList);
    secPhoto.appendChild(el('div', 'xzwg-hint', '上传房间实拍照片（可用右侧「手机拍照上传」扫码/打开链接直接传图）。当案件已有 3DGS 扫描且为室内房间时，自动进入『真实房间融合』：以去絮状后的 3DGS 为真实几何，照片作为实拍资料墙，不生成假建筑/假角色。'));
    left.appendChild(secPhoto);

    /* 视频抽帧 */
    var secVideo = el('div', 'xzwg-sec');
    var lblVideo = el('div', 'xzwg-lbl');
    lblVideo.appendChild(document.createTextNode('视频抽帧'));
    lblVideo.appendChild(el('span', 'tag', '可选，最多 4 帧'));
    var sp3 = el('span', 'spacer'); lblVideo.appendChild(sp3);
    var videoBtn = el('button', 'xzwg-btn sm', '选择视频');
    videoBtn.addEventListener('click', function () { try { UI.videoInput.click(); } catch (e) {} });
    lblVideo.appendChild(videoBtn);
    secVideo.appendChild(lblVideo);
    var videoInput = el('input', '');
    videoInput.id = 'xzwgVideoInput';
    videoInput.type = 'file';
    videoInput.accept = 'video/*';
    videoInput.style.display = 'none';
    videoInput.addEventListener('change', function () {
      var f = null;
      try { f = videoInput.files && videoInput.files[0]; } catch (e) { f = null; }
      try { videoInput.value = ''; } catch (e2) {}
      if (f) addVideoFile(f);
    });
    UI.videoInput = videoInput;
    secVideo.appendChild(videoInput);
    var videoList = el('div', 'xzwg-thumbs');
    videoList.id = 'xzwgVideoList';
    UI.videoList = videoList;
    secVideo.appendChild(videoList);
    left.appendChild(secVideo);

    /* 模型选择 */
    var secModel = el('div', 'xzwg-sec');
    var lblModel = el('div', 'xzwg-lbl');
    lblModel.appendChild(document.createTextNode('3DGS 现场模型'));
    lblModel.appendChild(el('span', 'tag', '可选，默认最新'));
    var sp4 = el('span', 'spacer'); lblModel.appendChild(sp4);
    var modelRefresh = el('button', 'xzwg-btn sm', '刷新模型');
    modelRefresh.addEventListener('click', function () { refreshModels(); });
    lblModel.appendChild(modelRefresh);
    secModel.appendChild(lblModel);
    var modelSel = el('select', 'xzwg-select');
    modelSel.id = 'xzwgModel';
    UI.modelSel = modelSel;
    secModel.appendChild(modelSel);
    left.appendChild(secModel);
    UI.modelRefresh = modelRefresh;

    /* 照片真实重建（photo3d）：SfM 位姿 + 3DGS 扫描对齐 + 多视图照片贴图烘焙；本地计算 / 协同桌面端 */
    var secRecon = el('div', 'xzwg-sec');
    secRecon.id = 'xzwgReconSec';
    var lblRecon = el('div', 'xzwg-lbl');
    lblRecon.appendChild(document.createTextNode('照片真实重建'));
    lblRecon.appendChild(el('span', 'tag', '多视几何 + 实拍贴图'));
    var spR = el('span', 'spacer'); lblRecon.appendChild(spR);
    var reconPick = el('button', 'xzwg-btn sm gold', '选择重建照片');
    reconPick.id = 'xzwgReconPick';
    reconPick.title = '多选房间/现场照片（建议 8 张以上、视角连续有重叠；任意案件/任意照片集均可，真实训练不依赖固定路径）';
    reconPick.addEventListener('click', function () { try { UI.reconFileInput.click(); } catch (e) {} });
    lblRecon.appendChild(reconPick);
    var reconUseCase = el('button', 'xzwg-btn sm', '用案件照片');
    reconUseCase.id = 'xzwgReconUseCase';
    reconUseCase.title = '把当前案件已有的现场照片资产（asset:<id>）加入重建（真实训练自动解码为原图，快速投影按文件名匹配 SfM 相机）';
    reconUseCase.addEventListener('click', function () { useCasePhotosForRecon(); });
    lblRecon.appendChild(reconUseCase);
    var reconUseSel = el('button', 'xzwg-btn sm', '用上方现场照片');
    reconUseSel.id = 'xzwgReconUseSel';
    reconUseSel.title = '把上方「现场照片」里已选择的照片转为重建输入（真实训练用原图，快速投影用降采样 RGB）';
    reconUseSel.addEventListener('click', function () { useSelectedPhotosForRecon(); });
    lblRecon.appendChild(reconUseSel);
    secRecon.appendChild(lblRecon);
    var reconFileInput = el('input', '');
    reconFileInput.id = 'xzwgReconInput';
    reconFileInput.type = 'file';
    reconFileInput.accept = 'image/*';
    reconFileInput.multiple = true;
    reconFileInput.style.display = 'none';
    reconFileInput.addEventListener('change', function () {
      var files = [];
      try { files = Array.prototype.slice.call(reconFileInput.files || []); } catch (e) { files = []; }
      try { reconFileInput.value = ''; } catch (e2) {}
      addReconFiles(files);
    });
    UI.reconFileInput = reconFileInput;
    secRecon.appendChild(reconFileInput);
    var reconList = el('div', 'xzwg-rc-wrap');
    reconList.id = 'xzwgReconList';
    UI.reconListEl = reconList;
    secRecon.appendChild(reconList);
    var rr1 = el('div', 'xzwg-row');
    var reconModeSel = el('select', 'xzwg-select');
    reconModeSel.id = 'xzwgReconMode';
    reconModeSel.style.flex = '1';
    reconModeSel.style.minWidth = '140px';
    [['train', '本地真实训练（桌面 COLMAP+3DGS）'], ['remote', '远程协同（鸿蒙→桌面真实训练并拉回）'], ['local', '快速本地投影（SfM 位姿+照片贴图）']].forEach(function (p) {
      var o = el('option', '', p[1]); o.value = p[0]; reconModeSel.appendChild(o);
    });
    reconModeSel.addEventListener('change', function () { ST.reconMode = reconModeSel.value; ST.reconModeTouched = true; syncReconModeUI(); });
    UI.reconModeSel = reconModeSel;
    rr1.appendChild(reconModeSel);
    var reconTargetSel = el('select', 'xzwg-select');
    reconTargetSel.id = 'xzwgReconTarget';
    reconTargetSel.style.flex = '1';
    reconTargetSel.style.minWidth = '140px';
    [['new', '新建独立世界（不改动当前世界）'], ['current', '挂载到当前实景世界']].forEach(function (p) {
      var o = el('option', '', p[1]); o.value = p[0]; reconTargetSel.appendChild(o);
    });
    reconTargetSel.addEventListener('change', function () { ST.reconTarget = reconTargetSel.value; });
    UI.reconTargetSel = reconTargetSel;
    rr1.appendChild(reconTargetSel);
    secRecon.appendChild(rr1);
    var reconPeerEl = el('input', 'xzwg-input');
    reconPeerEl.id = 'xzwgReconPeer';
    reconPeerEl.type = 'text';
    reconPeerEl.placeholder = '协同桌面端地址（如 http://192.168.200.18:8766），留空用会话设置';
    reconPeerEl.style.display = 'none';
    reconPeerEl.addEventListener('change', function () {
      ST.reconPeer = String(reconPeerEl.value || '').trim();
      if (ST.reconPeer) { try { actionCall('scene.photo3d.config', { peer_url: ST.reconPeer }).catch(function () {}); } catch (e) {} }
    });
    UI.reconPeerEl = reconPeerEl;
    secRecon.appendChild(reconPeerEl);
    /* 训练参数：质量档 / 步数 / 视角上限 / 视频抽帧 */
    var reconOptRow = el('div', 'xzwg-row');
    var reconQualitySel = el('select', 'xzwg-select');
    reconQualitySel.id = 'xzwgReconQuality';
    reconQualitySel.style.flex = '1';
    reconQualitySel.style.minWidth = '132px';
    [['fast', '质量：快（6000步/960×720）'], ['standard', '质量：标准（18000步/1280×960）'], ['high', '质量：高（30000步/1440×1080）']].forEach(function (p) {
      var o = el('option', '', p[1]); o.value = p[0]; reconQualitySel.appendChild(o);
    });
    reconQualitySel.value = ST.reconQuality;
    reconQualitySel.addEventListener('change', function () { ST.reconQuality = reconQualitySel.value; updateReconEstimate(); });
    UI.reconQualitySel = reconQualitySel;
    reconOptRow.appendChild(reconQualitySel);
    var reconStepsEl = el('input', 'xzwg-input');
    reconStepsEl.id = 'xzwgReconSteps';
    reconStepsEl.type = 'number';
    reconStepsEl.min = '200';
    reconStepsEl.placeholder = '步数（自动）';
    reconStepsEl.style.width = '96px';
    reconStepsEl.style.flex = 'none';
    UI.reconStepsEl = reconStepsEl;
    reconOptRow.appendChild(reconStepsEl);
    var reconMaxViewsEl = el('input', 'xzwg-input');
    reconMaxViewsEl.id = 'xzwgReconMaxViews';
    reconMaxViewsEl.type = 'number';
    reconMaxViewsEl.min = '3';
    reconMaxViewsEl.placeholder = '视角上限（自动）';
    reconMaxViewsEl.style.width = '104px';
    reconMaxViewsEl.style.flex = 'none';
    UI.reconMaxViewsEl = reconMaxViewsEl;
    reconOptRow.appendChild(reconMaxViewsEl);
    secRecon.appendChild(reconOptRow);
    var reconVideoRow = el('div', 'xzwg-row');
    var reconVideoChk = el('input', '');
    reconVideoChk.id = 'xzwgReconVideo';
    reconVideoChk.type = 'checkbox';
    UI.reconVideoChk = reconVideoChk;
    reconVideoRow.appendChild(reconVideoChk);
    var reconVideoLbl = el('span', '', '同时抽取视频帧（照片目录含 mp4 时生效，每段 5 帧）');
    reconVideoLbl.style.fontSize = '11px';
    reconVideoLbl.style.color = '#8fa6c4';
    reconVideoRow.appendChild(reconVideoLbl);
    var reconDropChk = el('input', '');
    reconDropChk.id = 'xzwgReconDropLow';
    reconDropChk.type = 'checkbox';
    reconDropChk.title = '自动剔除模糊/过曝/欠曝照片（默认只提示并写入质量报告）';
    reconDropChk.addEventListener('change', function () { ST.reconDropLow = !!reconDropChk.checked; updateReconEstimate(); });
    UI.reconDropChk = reconDropChk;
    reconVideoRow.appendChild(reconDropChk);
    var reconDropLbl = el('span', '', '自动剔除低质量照片（仅提示为默认）');
    reconDropLbl.style.fontSize = '11px';
    reconDropLbl.style.color = '#8fa6c4';
    reconDropLbl.style.marginLeft = '6px';
    reconVideoRow.appendChild(reconDropLbl);
    secRecon.appendChild(reconVideoRow);
    var reconStats = el('div', 'xzwg-hint');
    reconStats.id = 'xzwgReconStats';
    reconStats.style.color = '#a8c7e8';
    UI.reconStatsEl = reconStats;
    secRecon.appendChild(reconStats);
    var reconActions = el('div', 'xzwg-row');
    var btnRecon = el('button', 'xzwg-btn primary', '开始照片真实重建');
    btnRecon.id = 'xzwgReconRun';
    btnRecon.addEventListener('click', function () { runRecon(); });
    UI.btnRecon = btnRecon;
    reconActions.appendChild(btnRecon);
    var btnReconRefresh = el('button', 'xzwg-btn sm', '刷新记录');
    btnReconRefresh.addEventListener('click', function () { refreshReconList(); });
    reconActions.appendChild(btnReconRefresh);
    var btnReconCancel = el('button', 'xzwg-btn sm danger', '取消任务');
    btnReconCancel.id = 'xzwgReconCancel';
    btnReconCancel.addEventListener('click', function () {
      var jid = ST.reconJobId;
      if (!jid) { reconSetStatus('当前没有正在进行的任务', ''); return; }
      actionCall('scene.photo3d.cancel', { job_id: jid }).then(function (r) {
        reconSetStatus((r && r.message) || '已发送取消信号', '');
      }).catch(function (e) { reconSetStatus('取消失败：' + errMsg(e), 'err'); });
    });
    UI.reconCancelBtn = btnReconCancel;
    reconActions.appendChild(btnReconCancel);
    secRecon.appendChild(reconActions);
    var reconProg = el('div', 'xzwg-prog');
    reconProg.id = 'xzwgReconProg';
    var reconBar = el('div', 'bar');
    reconProg.appendChild(reconBar);
    reconProg.style.display = 'none';
    UI.reconProgEl = reconProg;
    UI.reconBarEl = reconBar;
    secRecon.appendChild(reconProg);
    var reconStatus = el('div', 'xzwg-status');
    reconStatus.id = 'xzwgReconStatus';
    UI.reconStatusEl = reconStatus;
    secRecon.appendChild(reconStatus);
    var reconHistTitle = el('div', 'xzwg-lbl');
    reconHistTitle.appendChild(document.createTextNode('重建记录'));
    secRecon.appendChild(reconHistTitle);
    var reconHist = el('div', 'xzwg-rlist');
    reconHist.id = 'xzwgReconHist';
    UI.reconHistEl = reconHist;
    secRecon.appendChild(reconHist);
    var reconDetail = el('div', 'xzwg-rdetail');
    reconDetail.id = 'xzwgReconDetail';
    reconDetail.style.display = 'none';
    reconDetail.style.marginTop = '8px';
    reconDetail.style.padding = '8px';
    reconDetail.style.border = '1px solid #2b4566';
    reconDetail.style.borderRadius = '6px';
    reconDetail.style.background = 'rgba(12,24,42,0.75)';
    reconDetail.style.fontSize = '11px';
    reconDetail.style.whiteSpace = 'pre-wrap';
    reconDetail.style.wordBreak = 'break-all';
    UI.reconDetailEl = reconDetail;
    secRecon.appendChild(reconDetail);
    secRecon.appendChild(el('div', 'xzwg-hint', '真实训练：选择任意现场照片 → 桌面端自动跑 COLMAP SfM + gsplat 3DGS 训练 + 对齐案件 3DGS 扫描（无扫描时自动估计尺度/朝向）→ 导出标准 3DGS PLY，注册为案件模型并新建/更新实景世界（splats 指向新模型，保留照片相册）；鸿蒙端自动协同桌面端完成并拉回模型。快速本地投影：无桌面算力时的降级方案（需传入或用案件已有 SfM 位姿，烘焙六面实拍贴图 photoRoom）。'));
    left.appendChild(secRecon);

    /* 操作按钮 */
    var actions = el('div', 'xzwg-row');
    var btnGen = el('button', 'xzwg-btn primary', 'AI 生成实景世界');
    btnGen.id = 'xzwgGen';
    btnGen.addEventListener('click', function () { generate(); });
    UI.btnGen = btnGen;
    actions.appendChild(btnGen);
    var btnRegen = el('button', 'xzwg-btn gold', '重新生成');
    btnRegen.id = 'xzwgRegen';
    btnRegen.addEventListener('click', function () { generate(); });
    UI.btnRegen = btnRegen;
    actions.appendChild(btnRegen);
    var btnClear = el('button', 'xzwg-btn', '清空素材');
    btnClear.id = 'xzwgClear';
    btnClear.addEventListener('click', function () { clearMedia(); });
    UI.btnClear = btnClear;
    actions.appendChild(btnClear);
    left.appendChild(actions);

    /* 状态与结果 */
    var statusEl = el('div', 'xzwg-status');
    statusEl.id = 'xzwgStatus';
    UI.statusEl = statusEl;
    left.appendChild(statusEl);
    var resultEl = el('div', 'xzwg-result');
    resultEl.id = 'xzwgResult';
    UI.resultEl = resultEl;
    left.appendChild(resultEl);

    /* 历史世界 */
    var histTitle = el('div', 'xzwg-hist-title');
    histTitle.appendChild(document.createTextNode('历史实景世界'));
    var sp5 = el('span', 'spacer'); histTitle.appendChild(sp5);
    var histRefresh = el('button', 'xzwg-btn sm', '刷新');
    histRefresh.id = 'xzwgHistRefresh';
    histRefresh.addEventListener('click', function () { refreshHistory(); });
    histTitle.appendChild(histRefresh);
    UI.histRefresh = histRefresh;
    right.appendChild(histTitle);
    right.appendChild(el('div', 'xzwg-hint', '载入：在实景世界渲染器中打开并重建场景；导出：生成可离线在 Blender 中运行的 Python 脚本。'));
    var histList = el('div', 'xzwg-hist');
    histList.id = 'xzwgHist';
    UI.histList = histList;
    right.appendChild(histList);

    body.appendChild(left);
    body.appendChild(right);
    card.appendChild(body);

    /* 底部 */
    var foot = el('div', 'xzwg-foot');
    foot.appendChild(el('span', '', '场景保存在本机数据库，照片资产随场景存储；AI 未配置时自动使用本地 Blender-lite 程序化生成。'));
    var sp6 = el('span', 'spacer'); foot.appendChild(sp6);
    foot.appendChild(el('span', '', 'v' + VERSION));
    card.appendChild(foot);

    mask.appendChild(card);
    mask.addEventListener('mousedown', function (ev) {
      try { if (ev && ev.target === mask) close(); } catch (e) {}
    });
    try { (document.body || document.documentElement).appendChild(mask); } catch (e) {}
    UI.mask = mask;
    UI.card = card;
    renderPhotos();
    renderVideoFrames();
    fillModelSelect();
    renderHistory();
  }

  /* ---------------- 状态 / 按钮 ---------------- */
  function setStatus(text, kind) {
    try {
      if (!UI.statusEl) return;
      UI.statusEl.textContent = text ? String(text) : '';
      UI.statusEl.className = 'xzwg-status' + (kind ? ' ' + kind : '');
    } catch (e) {}
  }
  function setBusy(on) {
    try {
      if (UI.btnGen) { UI.btnGen.disabled = !!on; UI.btnGen.textContent = on ? '生成中…' : 'AI 生成实景世界'; }
      if (UI.btnRegen) UI.btnRegen.disabled = !!on;
      if (UI.btnClear) UI.btnClear.disabled = !!on;
      if (UI.mask) UI.mask.setAttribute('aria-busy', on ? 'true' : 'false');
    } catch (e) {}
  }
  function stopProgress() {
    try { if (ST.progressTimer) { clearInterval(ST.progressTimer); ST.progressTimer = null; } } catch (e) {}
  }

  /* ---------------- 照片 / 视频帧 ---------------- */
  function renderPhotos() {
    var box = UI.photoList;
    if (!box) return;
    clearEl(box);
    if (!ST.photos.length) {
      box.style.display = 'block';
      box.appendChild(el('div', 'xzwg-empty', '尚未添加照片（可多选，自动压缩为 JPEG）'));
      return;
    }
    box.style.display = '';
    ST.photos.forEach(function (p, idx) {
      var d = el('div', 'xzwg-thumb');
      try {
        var img = document.createElement('img');
        img.src = p.thumb || ('data:' + (p.mime || 'image/jpeg') + ';base64,' + p.data);
        img.alt = p.name || '照片';
        d.appendChild(img);
      } catch (e) {}
      d.appendChild(el('span', 'badge', String(idx + 1)));
      d.appendChild(el('span', 'name', p.name || ('照片' + (idx + 1))));
      var rm = el('button', 'rm', '×');
      rm.title = '移除';
      rm.addEventListener('click', function (ev) {
        try { ev.stopPropagation(); } catch (e) {}
        ST.photos.splice(idx, 1);
        renderPhotos();
      });
      d.appendChild(rm);
      box.appendChild(d);
    });
  }
  function renderVideoFrames() {
    var box = UI.videoList;
    if (!box) return;
    clearEl(box);
    if (!ST.videoFrames.length) {
      box.style.display = 'block';
      box.appendChild(el('div', 'xzwg-empty', '尚未抽取视频帧（选择视频后自动抽 2–3 帧）'));
      return;
    }
    box.style.display = '';
    ST.videoFrames.forEach(function (p, idx) {
      var d = el('div', 'xzwg-thumb');
      try {
        var img = document.createElement('img');
        img.src = p.thumb || ('data:' + (p.mime || 'image/jpeg') + ';base64,' + p.data);
        img.alt = p.name || '视频帧';
        d.appendChild(img);
      } catch (e) {}
      d.appendChild(el('span', 'badge', '帧' + (idx + 1)));
      d.appendChild(el('span', 'name', p.name || ('视频帧' + (idx + 1))));
      var rm = el('button', 'rm', '×');
      rm.title = '移除';
      rm.addEventListener('click', function (ev) {
        try { ev.stopPropagation(); } catch (e) {}
        ST.videoFrames.splice(idx, 1);
        renderVideoFrames();
      });
      d.appendChild(rm);
      box.appendChild(d);
    });
  }
  function addPhotoFiles(files) {
    if (!files || !files.length) return;
    var remain = MAX_PHOTOS - ST.photos.length;
    if (remain <= 0) { setStatus('照片最多上传 ' + MAX_PHOTOS + ' 张，请先移除部分照片', 'err'); return; }
    var picked = files.slice(0, remain);
    if (files.length > remain) setStatus('照片最多 ' + MAX_PHOTOS + ' 张，已截取前 ' + remain + ' 张', '');
    setStatus('正在压缩照片（' + picked.length + ' 张）…', 'busy');
    var chain = Promise.resolve();
    var failed = 0;
    picked.forEach(function (f) {
      chain = chain.then(function () {
        return compressImageFile(f).then(function (item) {
          if (ST.photos.length < MAX_PHOTOS) ST.photos.push(item);
        }).catch(function (e) {
          failed++;
          ST.lastError = errMsg(e);
        });
      }).then(function () { renderPhotos(); });
    });
    chain.then(function () {
      setStatus(failed > 0 ? ('已添加照片，' + failed + ' 张处理失败（' + clipText(ST.lastError, 60) + '）') : ('已添加 ' + ST.photos.length + ' 张照片（最长边 ≤ ' + MAX_EDGE + '，JPEG）'), failed > 0 ? 'err' : 'ok');
      renderPhotos();
    });
  }
  function addVideoFile(file) {
    var remain = MAX_VIDEO_FRAMES - ST.videoFrames.length;
    if (remain <= 0) { setStatus('视频帧最多 ' + MAX_VIDEO_FRAMES + ' 帧，请先移除部分帧', 'err'); return; }
    var want = Math.min(3, remain);
    setStatus('正在从视频抽取 ' + want + ' 帧…', 'busy');
    extractVideoFrames(file, want).then(function (frames) {
      frames.slice(0, remain).forEach(function (f) { ST.videoFrames.push(f); });
      renderVideoFrames();
      if (!frames.length) setStatus('视频抽帧失败（当前环境不支持视频解码或文件无效）', 'err');
      else setStatus('已抽取 ' + ST.videoFrames.length + ' 个视频帧', 'ok');
    }).catch(function (e) {
      setStatus('视频抽帧失败：' + errMsg(e), 'err');
    });
  }
  function clearMedia() {
    if (ST.busy) return;
    ST.photos = [];
    ST.videoFrames = [];
    if (UI.promptEl) { try { UI.promptEl.value = ''; } catch (e) {} }
    if (UI.titleEl) { try { UI.titleEl.value = ''; } catch (e) {} }
    renderPhotos();
    renderVideoFrames();
    setStatus('已清空照片、视频帧与描述', '');
  }

  /* ---------------- 案件 / 模型 / 历史 ---------------- */
  function getSelectedCase() {
    try {
      if (UI.caseSel && UI.caseSel.value) return String(UI.caseSel.value);
    } catch (e) {}
    return ST.caseId || '';
  }
  function fillCaseSelect() {
    var sel = UI.caseSel;
    if (!sel) return;
    var keep = ST.caseId || current3DCaseId();
    clearEl(sel);
    var list = ST.cases.slice();
    var found = false;
    list.forEach(function (c) { if (String(c.id) === String(keep)) found = true; });
    if (keep && !found) list.unshift({ id: keep, title: '当前案件', case_no: '' });
    if (!list.length) {
      var o0 = el('option', '', '（未获取到案件，请检查后端或稍后刷新）');
      o0.value = '';
      sel.appendChild(o0);
      return;
    }
    list.forEach(function (c) {
      var o = el('option', '', (c.case_no ? c.case_no + ' · ' : '') + (c.title || c.id || '未命名案件'));
      o.value = String(c.id || '');
      sel.appendChild(o);
    });
    if (keep) {
      try { sel.value = String(keep); } catch (e) {}
    }
    if (sel.value) ST.caseId = sel.value;
  }
  function refreshCases() {
    return fetchJson('/cases').then(function (d) {
      var list = Array.isArray(d && d.cases) ? d.cases : [];
      ST.cases = list;
      fillCaseSelect();
      return list;
    }).catch(function () {
      var list = ST.cases.slice();
      var cid = ST.caseId || current3DCaseId();
      if (cid && !list.some(function (c) { return String(c.id) === String(cid); })) list.unshift({ id: cid, title: '当前案件（离线）', case_no: '' });
      ST.cases = list;
      fillCaseSelect();
      return list;
    });
  }
  function fillModelSelect() {
    var sel = UI.modelSel;
    if (!sel) return;
    var keep = sel.value || '';
    clearEl(sel);
    var o0 = el('option', '', '自动（使用本案最新 3DGS 模型）');
    o0.value = '';
    sel.appendChild(o0);
    ST.models.forEach(function (m) {
      var label = (m.name || m.id || '模型');
      if (m.real_length || m.real_width) label += ' · ' + [m.real_length, m.real_width, m.real_height].filter(Boolean).join('×') + 'm';
      var o = el('option', '', label);
      o.value = String(m.id || '');
      sel.appendChild(o);
    });
    if (keep) {
      var ok = false;
      for (var i = 0; i < sel.options.length; i++) if (sel.options[i].value === keep) { ok = true; break; }
      if (ok) sel.value = keep;
    }
  }
  function refreshModels() {
    var cid = getSelectedCase();
    if (!cid) { ST.models = []; fillModelSelect(); return Promise.resolve([]); }
    return fetchJson('/scene/models?case_id=' + encodeURIComponent(cid)).then(function (d) {
      ST.models = Array.isArray(d && d.models) ? d.models : [];
      fillModelSelect();
      return ST.models;
    }).catch(function () {
      ST.models = [];
      fillModelSelect();
      return [];
    });
  }
  function formatTime(s) {
    s = String(s || '');
    if (!s) return '';
    return s.length >= 16 ? s.slice(0, 16).replace('T', ' ') : s;
  }
  function sourceLabel(src) {
    if (src === 'realroom') return '真实房间融合';
    if (src === 'hybrid') return '3DGS 混合';
    if (src === 'ai') return 'AI 辅助';
    return '本地程序化';
  }
  function renderHistory(errorText) {
    var box = UI.histList;
    if (!box) return;
    clearEl(box);
    if (errorText) {
      box.appendChild(el('div', 'xzwg-empty', errorText));
      return;
    }
    if (!ST.history.length) {
      box.appendChild(el('div', 'xzwg-empty', '暂无历史实景世界，生成后可在此载入 / 导出 / 删除'));
      return;
    }
    ST.history.forEach(function (it) {
      var d = el('div', 'xzwg-item');
      d.appendChild(el('div', 'h', it.title || '未命名实景世界'));
      var m = el('div', 'm');
      var pSrc = el('span', 'pill', sourceLabel(it.source));
      m.appendChild(pSrc);
      m.appendChild(el('span', '', formatTime(it.updated_at || it.created_at)));
      d.appendChild(m);
      var m2 = el('div', 'm');
      m2.appendChild(el('span', '', '结构 ' + (it.structures || 0)));
      m2.appendChild(el('span', '', '角色 ' + (it.actors || 0)));
      m2.appendChild(el('span', '', '媒体 ' + (it.media || 0)));
      m2.appendChild(el('span', '', '锚点 ' + (it.anchors || 0)));
      d.appendChild(m2);
      var btns = el('div', 'btns');
      var bLoad = el('button', 'xzwg-btn sm primary', '载入');
      bLoad.addEventListener('click', function () { load(it.id); });
      var bExp = el('button', 'xzwg-btn sm gold', '导出 Blender 脚本');
      bExp.addEventListener('click', function () { exportBlender(it.id); });
      var bDel = el('button', 'xzwg-btn sm danger', '删除');
      bDel.addEventListener('click', function () { deleteWorld(it.id); });
      btns.appendChild(bLoad);
      btns.appendChild(bExp);
      btns.appendChild(bDel);
      d.appendChild(btns);
      box.appendChild(d);
    });
  }
  function refreshHistory(caseId) {
    var cid = caseId !== undefined ? caseId : getSelectedCase();
    var args = {};
    if (cid) args.case_id = String(cid);
    return actionCall('scene.world.list', args).then(function (res) {
      ST.history = Array.isArray(res.items) ? res.items : [];
      renderHistory();
      return res;
    }).catch(function (e) {
      ST.history = [];
      renderHistory('加载历史失败：' + errMsg(e));
      return { ok: false, items: [], message: errMsg(e) };
    });
  }

  /* ---------------- 结果展示 / 渲染器调用 ---------------- */
  function updateResult(res) {
    var box = UI.resultEl;
    if (!box) return;
    clearEl(box);
    if (!res || !res.scene || typeof res.scene !== 'object') { box.className = 'xzwg-result'; return; }
    var sc = res.scene;
    var mode = (sc.source && sc.source.mode) || (res.ai_used ? 'ai' : 'procedural');
    box.className = 'xzwg-result show';
    var rt = el('div', 'rt');
    rt.appendChild(document.createTextNode(res.title || sc.title || '实景世界'));
    var pill = el('span', 'pill ' + (mode === 'realroom' ? 'hybrid' : (mode === 'hybrid' ? 'hybrid' : (mode === 'ai' ? 'ai' : 'local'))), mode === 'realroom' ? '真实房间融合' : (mode === 'hybrid' ? '3DGS 混合' : (mode === 'ai' ? 'AI 辅助' : '本地程序化')));
    rt.appendChild(pill);
    box.appendChild(rt);
    var meta = el('div', 'rmeta', '结构 ' + arrLen(sc.structures) + ' · 角色 ' + arrLen(sc.actors) + ' · 事件 ' + arrLen(sc.events) + ' · 锚点 ' + arrLen(sc.anchors) + ' · 媒体 ' + arrLen(sc.media) +
      (res.photos_analyzed !== undefined ? (' · 照片理解 ' + (res.photos_analyzed || 0)) : ''));
    box.appendChild(meta);
    var sum = el('div', '', res.summary || sc.summary || '');
    box.appendChild(sum);
    if (Array.isArray(sc.notes) && sc.notes.length) {
      box.appendChild(el('div', 'rnotes', '备注：' + sc.notes.slice(0, 3).join('；')));
    }
    var row = el('div', 'xzwg-row');
    var bRegen = el('button', 'xzwg-btn sm gold', '重新生成');
    bRegen.addEventListener('click', function () { generate(); });
    var bOpenHist = el('button', 'xzwg-btn sm', '刷新历史');
    bOpenHist.addEventListener('click', function () { refreshHistory(); });
    row.appendChild(bRegen);
    row.appendChild(bOpenHist);
    box.appendChild(row);
  }
  function showInWorld(scene) {
    if (!scene || typeof scene !== 'object') return false;
    function tryShow() {
      var W;
      try { W = window.XZWorld; } catch (e0) { W = null; }
      if (!W || (typeof W.loadScene !== 'function' && typeof W.open !== 'function')) return false;
      var ok = false;
      var loadedByOpen = false;
      if (typeof W.open === 'function') {
        try { W.open(scene); ok = true; loadedByOpen = true; }
        catch (e1) { try { W.open(); ok = true; } catch (e2) {} }
      }
      /* XZWorld.open(scene) 内部已调用 loadScene(scene)，避免同一场景重复载入两次 */
      if (!loadedByOpen && typeof W.loadScene === 'function') {
        try { W.loadScene(scene); ok = true; } catch (e3) {}
      }
      return ok;
    }
    if (tryShow()) return true;
    if (!ST.loadSceneTimer) {
      var tries = 0;
      ST.loadSceneTimer = setInterval(function () {
        tries++;
        if (tryShow()) { try { clearInterval(ST.loadSceneTimer); } catch (e) {} ST.loadSceneTimer = null; return; }
        if (tries >= 6) { try { clearInterval(ST.loadSceneTimer); } catch (e2) {} ST.loadSceneTimer = null; }
      }, 350);
    }
    return false;
  }

  /* ---------------- 生成 / 载入 / 导出 / 删除 ---------------- */
  function generate(opts) {
    opts = opts || {};
    if (ST.busy) return Promise.resolve({ ok: false, message: '正在生成中，请稍候' });
    var cid = opts.case_id || getSelectedCase() || ST.caseId || current3DCaseId();
    if (!cid) {
      var m0 = '请先选择案件（未获取到案件列表时可点击「刷新案件」）';
      setStatus(m0, 'err');
      return Promise.resolve({ ok: false, message: m0 });
    }
    if (!hasBridge()) {
      var m1 = '宿主桥不可用，无法调用后端动作';
      setStatus(m1, 'err');
      return Promise.resolve({ ok: false, message: m1 });
    }
    var payload = { case_id: String(cid) };
    var title = opts.title !== undefined ? opts.title : (UI.titleEl ? UI.titleEl.value : '');
    var prompt = opts.prompt !== undefined ? opts.prompt : (UI.promptEl ? UI.promptEl.value : '');
    if (title && String(title).trim()) payload.title = String(title).trim().slice(0, 180);
    if (prompt && String(prompt).trim()) payload.prompt = String(prompt).trim().slice(0, 1000);
    if (opts.model_id !== undefined) { if (opts.model_id) payload.model_id = String(opts.model_id); }
    else if (UI.modelSel && UI.modelSel.value) payload.model_id = UI.modelSel.value;
    var photos = opts.photos || ST.photos;
    var videos = opts.video_frames || ST.videoFrames;
    if (photos && photos.length) {
      payload.photos = photos.slice(0, MAX_PHOTOS).map(function (p) {
        return { name: p.name || '', mime: p.mime || 'image/jpeg', data: p.data };
      });
    }
    if (videos && videos.length) {
      payload.video_frames = videos.slice(0, MAX_VIDEO_FRAMES).map(function (p) {
        return { name: p.name || '', mime: p.mime || 'image/jpeg', data: p.data };
      });
    }
    if (opts.use_ai !== undefined) payload.use_ai = opts.use_ai ? 1 : 0;
    ST.busy = true;
    ST.lastError = '';
    setBusy(true);
    var steps = [
      '正在提交照片与场景描述…',
      '正在保存照片资产并分析视觉内容…',
      'AI 正在理解现场并规划布局（未配置时自动使用本地程序化生成）…',
      '正在构建 Blender-lite 程序化实景世界…',
      '正在融合 3DGS / 案件标注 / 媒体证据板并保存…'
    ];
    var pi = 0;
    setStatus(steps[0], 'busy');
    stopProgress();
    ST.progressTimer = setInterval(function () {
      pi = Math.min(pi + 1, steps.length - 1);
      setStatus(steps[pi], 'busy');
    }, 1700);
    return actionCall('scene.world.generate', payload).then(function (res) {
      stopProgress();
      ST.busy = false;
      setBusy(false);
      ST.lastResult = res;
      ST.lastGeneratedAt = Date.now();
      if (res.scene && res.scene.case_id) ST.caseId = res.scene.case_id;
      updateResult(res);
      var shown = showInWorld(res.scene);
      var lines = [];
      lines.push(res.message || '实景世界已生成');
      if (res.summary) lines.push(res.summary);
      lines.push('AI 参与：' + (res.ai_used ? '是' : '否（本地程序化）') + ' · 照片理解：' + (res.photos_analyzed || 0) + ' 张');
      if (res.scene) {
        var sc = res.scene;
        lines.push('场景结构 ' + arrLen(sc.structures) + ' · 动态角色 ' + arrLen(sc.actors) + ' · 事件 ' + arrLen(sc.events) + ' · 锚点 ' + arrLen(sc.anchors) + ' · 媒体 ' + arrLen(sc.media));
      }
      if (!shown) lines.push('场景已保存；渲染器 XZWorld 尚未就绪，可在「历史实景世界」中点击「载入」。');
      setStatus(lines.join('\n'), 'ok');
      try { refreshHistory(); } catch (e) {}
      return res;
    }).catch(function (e) {
      stopProgress();
      ST.busy = false;
      setBusy(false);
      var msg = errMsg(e);
      ST.lastError = msg;
      setStatus('生成失败：' + msg, 'err');
      return { ok: false, message: msg };
    });
  }

  function list(caseId) {
    var args = {};
    var cid = caseId || getSelectedCase();
    if (cid) args.case_id = String(cid);
    return actionCall('scene.world.list', args).then(function (res) {
      ST.history = Array.isArray(res.items) ? res.items : [];
      renderHistory();
      return res;
    });
  }

  function load(id) {
    if (!id) return Promise.resolve({ ok: false, message: '缺少 id' });
    return actionCall('scene.world.get', { id: String(id) }).then(function (res) {
      ST.lastResult = res;
      var sc = res.scene;
      if (sc && sc.case_id) ST.caseId = sc.case_id;
      updateResult({ id: res.id, title: res.title, scene: sc, summary: sc ? JStr(sc, 'summary') : '', photos_analyzed: arrLen(sc && sc.media) });
      var shown = showInWorld(sc);
      setStatus(shown ? ('已载入实景世界「' + (res.title || id) + '」') : ('已读取场景「' + (res.title || id) + '」，但渲染器 XZWorld 尚未就绪'), shown ? 'ok' : '');
      return res;
    }).catch(function (e) {
      var msg = errMsg(e);
      ST.lastError = msg;
      setStatus('载入失败：' + msg, 'err');
      return { ok: false, message: msg };
    });
  }

  function downloadText(filename, text, mime) {
    try {
      if (typeof Blob === 'undefined' || typeof URL === 'undefined' || !URL.createObjectURL) return false;
      var blob = new Blob([text], { type: mime || 'text/plain;charset=utf-8' });
      var url = URL.createObjectURL(blob);
      var a = document.createElement('a');
      a.href = url;
      a.download = filename;
      a.style.display = 'none';
      document.body.appendChild(a);
      a.click();
      setTimeout(function () {
        try { if (a.parentNode) a.parentNode.removeChild(a); } catch (e) {}
        try { URL.revokeObjectURL(url); } catch (e2) {}
      }, 900);
      return true;
    } catch (e) { return false; }
  }
  function showPreview(text, filename) {
    try {
      if (UI.previewMask && UI.previewMask.parentNode) UI.previewMask.parentNode.removeChild(UI.previewMask);
      var mask = el('div', 'xzwg-prev');
      mask.id = 'xzwgPreviewMask';
      var box = el('div', 'box');
      box.appendChild(el('div', 'xzwg-title', 'Blender 脚本预览 · ' + filename));
      var ta = el('textarea', '');
      ta.readOnly = true;
      ta.value = text;
      box.appendChild(ta);
      var row = el('div', 'xzwg-row');
      var bCopy = el('button', 'xzwg-btn gold', '复制脚本');
      bCopy.addEventListener('click', function () {
        var okCopy = false;
        try {
          ta.focus(); ta.select();
          okCopy = document.execCommand('copy');
        } catch (e) {}
        if (!okCopy && navigator && navigator.clipboard && navigator.clipboard.writeText) {
          try { navigator.clipboard.writeText(text).then(function () { toastMsg('脚本已复制到剪贴板'); }, function () { toastMsg('复制失败，请手动全选复制'); }); okCopy = true; } catch (e2) {}
        }
        if (okCopy) { setStatus('已复制 Blender 脚本，可粘贴保存为 ' + filename, 'ok'); toastMsg('脚本已复制'); }
        else setStatus('请手动全选文本框内容复制保存为 ' + filename, '');
      });
      var bClose = el('button', 'xzwg-btn', '关闭');
      bClose.addEventListener('click', function () { try { mask.parentNode.removeChild(mask); } catch (e) {} });
      row.appendChild(bCopy);
      row.appendChild(bClose);
      box.appendChild(row);
      mask.appendChild(box);
      mask.addEventListener('mousedown', function (ev) { try { if (ev && ev.target === mask) mask.parentNode.removeChild(mask); } catch (e) {} });
      (document.body || document.documentElement).appendChild(mask);
      UI.previewMask = mask;
      UI.previewText = ta;
    } catch (e) {}
  }
  function exportBlender(id) {
    if (!id) return Promise.resolve({ ok: false, message: '缺少 id' });
    return actionCall('scene.world.blender_script', { id: String(id) }).then(function (res) {
      var script = res.script || '';
      var fname = 'world_' + String(id).replace(/[^A-Za-z0-9_\-]/g, '_') + '.py';
      var downloaded = downloadText(fname, script, 'text/x-python;charset=utf-8');
      if (!downloaded) {
        showPreview(script, fname);
        setStatus('当前环境不支持直接下载，已在预览框中显示 Blender 脚本，可复制保存为 ' + fname, 'ok');
      } else {
        setStatus('已导出 Blender 脚本 ' + fname + '（需在 Blender 3.x/4.x 中运行，犀照运行时不依赖 Blender）', 'ok');
      }
      return res;
    }).catch(function (e) {
      var msg = errMsg(e);
      ST.lastError = msg;
      setStatus('导出失败：' + msg, 'err');
      return { ok: false, message: msg };
    });
  }
  function deleteWorld(id) {
    if (!id) return Promise.resolve({ ok: false, message: '缺少 id' });
    var confirmed = true;
    try { confirmed = window.confirm('确定删除该实景世界吗？此操作不可撤销。'); } catch (e) { confirmed = true; }
    if (!confirmed) return Promise.resolve({ ok: false, message: '已取消' });
    return actionCall('scene.world.delete', { id: String(id) }).then(function (res) {
      setStatus('已删除实景世界', 'ok');
      refreshHistory();
      return res;
    }).catch(function (e) {
      var msg = errMsg(e);
      ST.lastError = msg;
      setStatus('删除失败：' + msg, 'err');
      return { ok: false, message: msg };
    });
  }

  /* ---------------- 照片真实重建（photo3d）：SfM 位姿 + 3DGS 对齐 + 多视图照片贴图烘焙 ---------------- */
  var RECON_MAX = 24;
  function p3n(v) { var n = Number(v); return isFinite(n) ? n : 0; }
  function reconSetStatus(text, kind) {
    try {
      if (!UI.reconStatusEl) return;
      UI.reconStatusEl.textContent = text ? String(text) : '';
      UI.reconStatusEl.className = 'xzwg-status' + (kind ? ' ' + kind : '');
    } catch (e) {}
  }
  function reconSetProgress(p) {
    try {
      if (!UI.reconProgEl || !UI.reconBarEl) return;
      if (p === null || p === undefined) { UI.reconProgEl.style.display = 'none'; return; }
      UI.reconProgEl.style.display = '';
      UI.reconBarEl.style.width = Math.max(0, Math.min(100, Math.round(p * 100))) + '%';
    } catch (e) {}
  }
  function arrayBufferToB64(buf) {
    var bytes = new Uint8Array(buf), bin = '', step = 0x8000, i;
    for (i = 0; i < bytes.length; i += step) {
      bin += String.fromCharCode.apply(null, bytes.subarray(i, Math.min(i + step, bytes.length)));
    }
    return btoa(bin);
  }
  /* 画布解码 + 降采样 + 取 RGB 字节（交给 native 真实管线，避免依赖端上 JPEG 解码性能） */
  /* 前端轻量质量检测：320×240 灰度清晰度（Laplacian 方差）/ 平均亮度 / 过曝欠曝占比（与后端 quality.py 指标一致，仅作提示） */
  function analyzeReconQuality(im) {
    try {
      var w = 320, h = 240;
      var cv = document.createElement('canvas'); cv.width = w; cv.height = h;
      var cx = cv.getContext('2d'); cx.drawImage(im, 0, 0, w, h);
      var d = cx.getImageData(0, 0, w, h).data;
      var gray = new Float32Array(w * h), i, over = 0, under = 0, sum = 0;
      for (i = 0; i < w * h; i++) {
        var y = 0.299 * d[i * 4] + 0.587 * d[i * 4 + 1] + 0.114 * d[i * 4 + 2];
        gray[i] = y; sum += y;
        if (y > 245) over++;
        if (y < 10) under++;
      }
      var mean = sum / (w * h), lapSum = 0, lapCnt = 0, yy, xx;
      for (yy = 1; yy < h - 1; yy++) {
        for (xx = 1; xx < w - 1; xx++) {
          var idx = yy * w + xx;
          var lap = 4 * gray[idx] - gray[idx - w] - gray[idx + w] - gray[idx - 1] - gray[idx + 1];
          lapSum += lap * lap; lapCnt++;
        }
      }
      var sharp = lapCnt ? lapSum / lapCnt : 0;
      var flags = [];
      if (sharp < 35) flags.push('blurry');
      if (mean >= 235 || over / (w * h) >= 0.45) flags.push('overexposed');
      if (mean <= 18 || under / (w * h) >= 0.45) flags.push('underexposed');
      return { sharp: Math.round(sharp), bright: Math.round(mean), flags: flags };
    } catch (e) { return null; }
  }
  /* 由图片 dataURL 生成重建输入：小图 RGB（快速投影用，最长边 420）+ 训练原图 dataURL（最长边 1600 JPEG） */
  function makeReconPhoto(srcUrl, name, mime) {
    return new Promise(function (resolve) {
      try {
        var im = new Image();
        im.onload = function () {
          try {
            var sw = im.naturalWidth || im.width, sh = im.naturalHeight || im.height;
            if (!sw || !sh) { resolve({ ok: false, message: '图片尺寸无效' }); return; }
            /* 小图 RGB（快速本地投影） */
            var s1 = Math.min(1, 420 / Math.max(sw, sh));
            var w1 = Math.max(8, Math.round(sw * s1)), h1 = Math.max(8, Math.round(sh * s1));
            var cv1 = document.createElement('canvas'); cv1.width = w1; cv1.height = h1;
            var c1 = cv1.getContext('2d'); c1.drawImage(im, 0, 0, w1, h1);
            var d = c1.getImageData(0, 0, w1, h1).data;
            var rgb = new Uint8Array(w1 * h1 * 3), j = 0, i;
            for (i = 0; i < d.length; i += 4) { rgb[j++] = d[i]; rgb[j++] = d[i + 1]; rgb[j++] = d[i + 2]; }
            /* 训练用原图（缩到最长边 1600，保持 4:3/原始比例） */
            var s2 = Math.min(1, 1600 / Math.max(sw, sh));
            var dataUrl = '';
            if (s2 >= 1 && srcUrl && srcUrl.length < 1500000) {
              dataUrl = srcUrl;
            } else {
              var w2 = Math.max(1, Math.round(sw * s2)), h2 = Math.max(1, Math.round(sh * s2));
              var cv2 = document.createElement('canvas'); cv2.width = w2; cv2.height = h2;
              cv2.getContext('2d').drawImage(im, 0, 0, w2, h2);
              dataUrl = cv2.toDataURL('image/jpeg', 0.92);
            }
            var q = analyzeReconQuality(im);
            resolve({
              ok: true, name: name, w: w1, h: h1, rgb_b64: arrayBufferToB64(rgb.buffer),
              data_url: dataUrl, train_w: Math.round(sw * s2), train_h: Math.round(sh * s2),
              mime: mime || 'image/jpeg', q: q
            });
          } catch (e) { resolve({ ok: false, message: errMsg(e) }); }
        };
        im.onerror = function () { resolve({ ok: false, message: '图片解码失败' }); };
        im.src = srcUrl;
      } catch (e) { resolve({ ok: false, message: errMsg(e) }); }
    });
  }
  function addReconFiles(files) {
    if (!files || !files.length) return;
    files.slice(0, RECON_MAX).forEach(function (f) {
      if (ST.reconPhotos.length >= RECON_MAX) return;
      if (!f || !/^image\//i.test(f.type || '')) return;
      var rd = new FileReader();
      rd.onload = function () {
        var nm = f.name || ('photo_' + (ST.reconPhotos.length + 1) + '.jpg');
        makeReconPhoto(rd.result, nm, f.type).then(function (r) {
          if (!r || !r.ok) { reconSetStatus('照片处理失败：' + ((r && r.message) || nm), 'err'); return; }
          var dup = ST.reconPhotos.some(function (p) { return p.kind === 'raw' && p.name === r.name; });
          if (dup) return;
          ST.reconPhotos.push({ kind: 'raw', name: r.name, w: r.w, h: r.h, rgb_b64: r.rgb_b64, data_url: r.data_url, train_w: r.train_w, train_h: r.train_h, q: r.q });
          renderReconPhotos();
          updateReconEstimate();
          reconSetStatus('已加入重建照片 ' + ST.reconPhotos.length + ' 张（训练原图 ' + r.train_w + '×' + r.train_h + '；任意照片均可，真实训练不要求预置 sfm_result.json）', 'ok');
        });
      };
      rd.onerror = function () { reconSetStatus('读取照片失败：' + (f.name || ''), 'err'); };
      rd.readAsDataURL(f);
    });
  }
  /* 使用上方「现场照片」已选的压缩照片加入重建 */
  function useSelectedPhotosForRecon() {
    var arr = ST.photos || [];
    if (!arr.length) { reconSetStatus('上方「现场照片」尚未选择照片；可先选择照片再点此按钮，或直接点「选择重建照片」', 'err'); return; }
    reconSetStatus('正在把上方现场照片转为重建输入…', 'busy');
    var n = 0;
    arr.slice(0, RECON_MAX).forEach(function (p) {
      if (!p || !p.data) return;
      if (ST.reconPhotos.some(function (q) { return q.name === p.name; })) return;
      n++;
      var src = 'data:' + (p.mime || 'image/jpeg') + ';base64,' + p.data;
      makeReconPhoto(src, p.name || 'photo.jpg', p.mime).then(function (r) {
        if (r && r.ok) {
          ST.reconPhotos.push({ kind: 'raw', name: r.name, w: r.w, h: r.h, rgb_b64: r.rgb_b64, data_url: r.data_url, train_w: r.train_w, train_h: r.train_h, q: r.q });
          renderReconPhotos();
          updateReconEstimate();
          reconSetStatus('已加入重建照片 ' + ST.reconPhotos.length + ' 张', 'ok');
        }
      });
    });
    if (!n) reconSetStatus('上方现场照片已在重建列表中', 'ok');
  }
  /* 使用案件已有照片资产（asset:<id>） */
  function useCasePhotosForRecon() {
    var cid = getSelectedCase() || ST.caseId || current3DCaseId();
    if (!cid) { reconSetStatus('请先选择案件', 'err'); return; }
    actionCall('scene.world.asset_list', { case_id: String(cid) }).then(function (res) {
      var items = Array.isArray(res.items) ? res.items : [];
      var n = 0;
      items.forEach(function (it) {
        if (ST.reconPhotos.length >= RECON_MAX) return;
        var nm = String(it.name || '');
        var mime = String(it.mime || '');
        if (!/^image\//i.test(mime)) return;
        if (!/\.(jpe?g|png)$/i.test(nm)) return;
        /* 排除房间贴图/重建贴图等非照片资产，只保留案件现场照片 */
        if (/^(roomtex_|photo3d_)/i.test(String(it.id || ''))) return;
        if (/^tex_/i.test(nm)) return;
        if (ST.reconPhotos.some(function (q) { return q.kind === 'asset' && q.asset_id === it.id; })) return;
        ST.reconPhotos.push({ kind: 'asset', asset_id: String(it.id), name: nm });
        n++;
      });
      renderReconPhotos();
      reconSetStatus(n ? ('已加入案件照片 ' + n + ' 张（真实训练自动解码为原图；快速投影按文件名匹配 SfM 相机）') : '没有可加入的案件照片资产（可先用「选择重建照片」本地选择原始照片）', n ? 'ok' : 'err');
    }).catch(function (e) { reconSetStatus('读取案件照片失败：' + errMsg(e), 'err'); });
  }
  function reconFlagTxt(flags) {
    var a = [];
    if (!flags) return '';
    if (flags.indexOf('blurry') >= 0) a.push('偏糊');
    if (flags.indexOf('overexposed') >= 0) a.push('过曝');
    if (flags.indexOf('underexposed') >= 0) a.push('偏暗');
    return a.join('/');
  }
  function reconLowQualityCount() {
    var n = 0;
    (ST.reconPhotos || []).forEach(function (p) { if (p && p.q && p.q.flags && p.q.flags.length) n++; });
    return n;
  }
  function updateReconEstimate() {
    try {
      if (!UI.reconStatsEl) return;
      var n = (ST.reconPhotos || []).length;
      if (!n) { UI.reconStatsEl.textContent = '选择照片后自动统计可用视角与预计耗时（清晰度/曝光提示，可选剔除低质量）'; return; }
      var q = (UI.reconQualitySel ? UI.reconQualitySel.value : ST.reconQuality) || 'fast';
      var qs = ST.reconQualities && ST.reconQualities[q];
      var low = reconLowQualityCount();
      var txt = '可用视角 ' + n + (low ? ('（低质量提示 ' + low + ' 张，可一键剔除）') : '（质量检测正常）');
      if (qs) {
        var sfm = (Number(qs.sfm_fixed_s) || 25) + (Number(qs.sfm_per_view_coef) || 1.2) * Math.pow(Math.max(3, n), 1.35) / 2;
        var train = (Number(qs.train_step_s) || 0.026) * (Number(qs.steps) || 6000) * (0.55 + 0.45 * Math.min(2.5, Math.max(3, n) / 16));
        var align = Number(qs.align_s) || 6;
        var total = sfm + train + align + 8;
        txt += ' · 预计约 ' + Math.round(total) + 's（SfM ' + Math.round(sfm) + 's + 训练 ' + Math.round(train) + 's）· 步数 ' + qs.steps +
          ' · ' + (qs.width) + '×' + (qs.height) + ' · 高斯上限 ' + p3n(qs.cap_max) + '（6GB 显存安全）';
      }
      UI.reconStatsEl.textContent = txt;
    } catch (e) {}
  }
  function renderReconPhotos() {
    var box = UI.reconListEl;
    if (!box) return;
    clearEl(box);
    box.className = 'xzwg-rc-wrap';
    if (!ST.reconPhotos.length) { box.appendChild(el('div', 'xzwg-empty', '尚未选择重建照片（多选房间照片；文件名与 SfM 相机一致才能配准位姿）')); updateReconEstimate(); return; }
    ST.reconPhotos.forEach(function (p, idx) {
      var chip = el('span', 'xzwg-rchip');
      var qtag = '';
      if (p.q && p.q.flags && p.q.flags.length) qtag = ' · ⚠' + reconFlagTxt(p.q.flags);
      chip.appendChild(el('span', 'n', (idx + 1) + '. ' + (p.name || 'photo') + (p.kind === 'raw' ? ' [' + p.w + '×' + p.h + (p.data_url ? ' · 原图' + (p.train_w || '') + '×' + (p.train_h || '') : '') + ']' : ' [案件资产]') + qtag));
      if (p.q && p.q.flags && p.q.flags.length) {
        var tip = el('span', 'xzwg-qflag', '⚠ ' + reconFlagTxt(p.q.flags) + '（清晰度 ' + p3n(p.q.sharp) + ' / 亮度 ' + p3n(p.q.bright) + '）');
        tip.style.color = '#f0b35a'; tip.style.fontSize = '10px'; tip.style.marginLeft = '4px';
        chip.appendChild(tip);
      }
      var rm = el('button', '', '×');
      rm.title = '移除';
      rm.addEventListener('click', function () { ST.reconPhotos.splice(idx, 1); renderReconPhotos(); updateReconEstimate(); });
      chip.appendChild(rm);
      box.appendChild(chip);
    });
    if (reconLowQualityCount() > 0) {
      var strip = el('button', 'xzwg-btn sm', '一键剔除低质量（' + reconLowQualityCount() + '）');
      strip.title = '移除检测为偏糊/过曝/偏暗的照片';
      strip.addEventListener('click', function () {
        ST.reconPhotos = ST.reconPhotos.filter(function (p) { return !(p && p.q && p.q.flags && p.q.flags.length); });
        renderReconPhotos(); updateReconEstimate();
        reconSetStatus('已剔除低质量照片，剩余 ' + ST.reconPhotos.length + ' 张', 'ok');
      });
      box.appendChild(strip);
    }
    updateReconEstimate();
  }
  function loadReconWorld(worldId) {
    if (!worldId) return Promise.resolve(false);
    return actionCall('scene.world.get', { id: String(worldId) }).then(function (res) {
      var sc = res && res.scene;
      if (!sc) return false;
      ST.lastResult = res;
      updateResult({ id: res.id, title: res.title, scene: sc, summary: sc.summary || '', photos_analyzed: 0 });
      var shown = showInWorld(sc);
      /* 打开「实拍房间」图层，让重建的 photoRoom 与 3DGS 扫描叠加可见（可再手动开关） */
      try { if (window.XZWorld && typeof window.XZWorld.setLayers === 'function') window.XZWorld.setLayers({ room: true }); } catch (eL) {}
      return shown;
    }).catch(function (e) { reconSetStatus('载入重建世界失败：' + errMsg(e), 'err'); return false; });
  }
  function reconSummaryText(r) {
    if (!r) return '';
    var st = r.stats || {}, rm = r.room || {}, al = r.alignment || {};
    var isTrain = !!(r.model || (r.engine && /colmap-sfm|gsplat/i.test(String(r.engine.method || ''))) || r.mode === 'train' || (r.mode === 'remote' && r.model_path));
    if (isTrain) {
      var mod = r.model || {};
      var views = p3n(st.images_registered !== undefined ? st.images_registered : st.photos_matched);
      var gauss = p3n(mod.gaussians !== undefined ? mod.gaussians : st.gaussians);
      var pts = p3n(mod.points !== undefined ? mod.points : st.points);
      var lines = [];
      lines.push('真实3DGS训练：' + views + ' 视角 / ' + gauss + ' 高斯 / ' + pts + ' 导出点 · 总耗时 ' + (Math.round(p3n(st.elapsed_ms) / 100) / 10) + 's' +
        (st.sfm_elapsed_s !== undefined ? ('（SfM ' + p3n(st.sfm_elapsed_s).toFixed(1) + 's / 训练 ' + p3n(st.train_elapsed_s).toFixed(1) + 's / 对齐 ' + p3n(st.align_elapsed_s).toFixed(1) + 's）') : ''));
      var psnr = (mod.psnr !== undefined && mod.psnr !== null) ? Number(mod.psnr) : (st.psnr !== undefined && st.psnr !== null ? Number(st.psnr) : NaN);
      if (isFinite(psnr)) {
        var ssim = (mod.ssim !== undefined && mod.ssim !== null) ? Number(mod.ssim) : (st.ssim !== undefined && st.ssim !== null ? Number(st.ssim) : NaN);
        lines.push('评估 PSNR ' + (Math.round(psnr * 100) / 100) + (isFinite(ssim) ? (' · SSIM ' + (Math.round(ssim * 1000) / 1000)) : '') + (mod.psnr_kind ? '（' + mod.psnr_kind + '）' : ''));
      }
      var dm = mod.dims_m || rm.dimensions_3dgs_m || [];
      if (dm.length >= 3) lines.push('模型尺寸 ' + (Math.round(p3n(dm[0]) * 100) / 100) + ' × ' + (Math.round(p3n(dm[1]) * 100) / 100) + ' × ' + (Math.round(p3n(dm[2]) * 100) / 100) + ' m');
      var am = al.method || mod.alignment_method || '';
      var tm = mod.target_model_id || al.target_model_id || '';
      if (tm) lines.push('对齐：已对齐案件 3DGS 扫描 ' + tm + (am ? ('（' + am + '）') : ''));
      else lines.push('对齐：无扫描目标，自动 Y-up/尺度估计' + (am ? ('（' + am + '）') : ''));
      lines.push(r.mode === 'remote' ? ('方式：远程协同桌面端 ' + ((r.remote && r.remote.peer) || '')) : '方式：本机桌面真实 3DGS 训练');
      if (r.model_path) lines.push('模型文件：' + r.model_path);
      return lines.join('\n');
    }
    var lines2 = [];
    var dm2 = rm.dimensions_3dgs_m || [];
    lines2.push('照片配准 ' + p3n(st.photos_matched) + '/' + p3n(st.photos_input) + ' 张 · 贴图 ' + p3n(st.tex_width) + '×' + p3n(st.tex_height) +
      ' · 有效贴图覆盖 ' + Math.round(p3n(st.coverage) * 100) + '% · 耗时 ' + (Math.round(p3n(st.elapsed_ms) / 100) / 10) + 's');
    if (dm2.length >= 3) lines2.push('房间尺寸（与 3DGS 扫描对齐）' + (Math.round(p3n(dm2[0]) * 100) / 100) + ' × ' + (Math.round(p3n(dm2[1]) * 100) / 100) + ' × ' + (Math.round(p3n(dm2[2]) * 100) / 100) + ' m');
    lines2.push('对齐：' + (al.direct_affine ? '复用 final_affine（bbox_correction @ similarity）' : ('自对齐 变体#' + p3n(al.variant) + ' 相关 ' + (Math.round(p3n(al.corr) * 100) / 100))) +
      ' · ' + (r.mode === 'remote' ? ('协同桌面端 ' + ((r.remote && r.remote.peer) || '')) : '本地快速投影'));
    return lines2.join('\n');
  }
  function stopReconTimer() { try { if (ST.reconTimer) { clearInterval(ST.reconTimer); ST.reconTimer = null; } } catch (e) {} }
  function setReconBusy(on) {
    ST.reconBusy = !!on;
    try { if (UI.btnRecon) { UI.btnRecon.disabled = !!on; UI.btnRecon.textContent = on ? '照片重建中…' : '开始照片真实重建'; } } catch (e) {}
  }
  function reconStageLabel(stg) {
    var m = { init: '初始化', stage: '整理/质量检测', stage_done: '整理完成', colmap_feature: 'SfM 特征提取', colmap_match: 'SfM 特征匹配',
      colmap_mapper: 'SfM 增量建图', colmap_done: 'SfM 完成', colmap_reuse: '复用 SfM 缓存', train_init: '训练初始化',
      train: '3DGS 训练', train_done: '训练完成', train_reuse: '复用训练缓存', align: '对齐导出', register: '注册模型/挂载世界',
      prepare: '准备输入', starting: '启动管线', queued: '排队中', remote_prepare: '协同准备', remote_run: '协同训练中',
      remote_fetch: '拉取模型', done: '完成', failed: '失败', cancelled: '已取消', timeout: '超时', interrupted: '已中断' };
    return m[stg] || stg || '';
  }
  function pollRecon(jobId) {
    stopReconTimer();
    ST.reconJobId = jobId;
    setReconBusy(true);
    var tick = function () {
      actionCall('scene.photo3d.job_status', { job_id: jobId }).then(function (s) {
        var stt = String(s.status || ''), stg = String(s.stage || '');
        var prog = p3n(s.progress);
        reconSetProgress(prog);
        var stageTxt = reconStageLabel(stg);
        var line = '[' + (stageTxt || stg) + '] ' + (s.message || stt) + '（' + Math.round(prog * 100) + '%）';
        var tail = String(s.log_tail || '');
        var lastLine = '';
        if (tail) {
          var arr = tail.split(/\r?\n/);
          for (var li = arr.length - 1; li >= 0; li--) { if (arr[li] && arr[li].trim()) { lastLine = arr[li].trim(); break; } }
        }
        if (stt === 'done') {
          stopReconTimer();
          setReconBusy(false);
          ST.reconLast = s;
          var res = s.result || null;
          if (res) {
            var st2 = res.stats || {};
            if (st2.photos_matched === undefined && st2.images_registered !== undefined) st2.photos_matched = st2.images_registered;
            setStatus('照片真实重建完成\n' + (s.message || '') + '\n' + reconSummaryText(res), 'ok');
            reconSetStatus('照片真实重建完成\n' + reconSummaryText(res) + (res.applied_world_id ? ('\n已挂载世界：' + res.applied_world_id) : '') + (res.apply_error ? ('\n挂载失败：' + res.apply_error) : ''), 'ok');
            if (res.applied_world_id) {
              loadReconWorld(res.applied_world_id).then(function (shown) {
                if (!shown) reconSetStatus('结果已保存；渲染器未就绪时可在「历史实景世界」或重建记录中点击载入', 'ok');
              });
            }
          } else reconSetStatus('重建任务完成但无结果数据', 'err');
          if (ST.reconDetailJob === jobId) loadReconDetail(jobId);
          refreshReconList();
          try { refreshHistory(); } catch (e1) {}
          return;
        }
        if (stt === 'failed') {
          stopReconTimer();
          setReconBusy(false);
          ST.reconLast = s;
          var rr = (s.result && typeof s.result === 'object') ? s.result : {};
          var hint = (rr && rr.hint) ? ('\n建议：' + rr.hint) : '';
          reconSetStatus('照片重建失败：' + (s.message || rr.error || '未知错误') + (hint) + (lastLine ? ('\n日志：' + clipText(lastLine, 160)) : ''), 'err');
          if (ST.reconDetailJob === jobId) loadReconDetail(jobId);
          refreshReconList();
          return;
        }
        if (stt === 'cancelled') {
          stopReconTimer();
          setReconBusy(false);
          ST.reconLast = s;
          reconSetStatus('重建任务已取消（' + jobId + '；中间缓存已保留，可在记录中点击重试续训）', 'err');
          refreshReconList();
          return;
        }
        var extra = (lastLine && lastLine.indexOf(String(s.message || '').slice(0, 12)) < 0) ? ('\n' + clipText(lastLine, 160)) : '';
        reconSetStatus('照片重建中 ' + line + extra, 'busy');
        try { if (UI.reconCancelBtn) UI.reconCancelBtn.style.display = ''; } catch (eC) {}
      }).catch(function (e) {
        stopReconTimer();
        setReconBusy(false);
        reconSetStatus('查询重建进度失败：' + errMsg(e) + '（任务可能仍在后台运行，可点刷新记录查看）', 'err');
      });
    };
    ST.reconTimer = setInterval(tick, 900);
    tick();
  }
  function currentWorldIdSafe() {
    try {
      var s = (window.XZWorld && typeof window.XZWorld.getState === 'function') ? window.XZWorld.getState() : null;
      return (s && s.worldId) ? String(s.worldId) : '';
    } catch (e) { return ''; }
  }
  function currentReconNum(el, def) {
    try {
      if (!el || el.value === '' || el.value === null) return def;
      var n = Number(el.value);
      return isFinite(n) && n > 0 ? Math.round(n) : def;
    } catch (e) { return def; }
  }
  function runRecon(opts) {
    opts = opts || {};
    if (ST.reconBusy) return Promise.resolve({ ok: false, message: '正在重建中，请稍候' });
    var cid = opts.case_id || getSelectedCase() || ST.caseId || current3DCaseId();
    if (!cid) { reconSetStatus('请先选择案件', 'err'); return Promise.resolve({ ok: false, message: '缺少案件' }); }
    if (!hasBridge()) { reconSetStatus('宿主桥不可用，无法调用后端重建动作', 'err'); return Promise.resolve({ ok: false, message: '桥不可用' }); }
    var photos = opts.photos || ST.reconPhotos;
    if (!photos || !photos.length) { reconSetStatus('请先选择重建照片（或点击「用案件照片」）', 'err'); return Promise.resolve({ ok: false, message: '缺少照片' }); }
    var mode = opts.mode || (UI.reconModeSel ? UI.reconModeSel.value : ST.reconMode) || 'train';
    if (mode !== 'train' && mode !== 'remote' && mode !== 'local') mode = 'train';
    /* 桌面端即本机算力节点：桌面选「远程协同」等价于本机真实训练；鸿蒙端「远程协同」调用桌面端真实训练并拉回 */
    var effMode = mode;
    if (effMode === 'remote' && ST.reconPlatform !== 'ohos') effMode = 'train';
    var target = opts.target || (UI.reconTargetSel ? UI.reconTargetSel.value : ST.reconTarget) || 'new';
    var curWid = currentWorldIdSafe();
    var payload = { case_id: String(cid) };
    if (target === 'current' && curWid) { payload.apply = 1; payload.create_world = 0; payload.world_id = curWid; }
    else { payload.apply = 1; payload.create_world = 1; }
    if (opts.title) payload.title = opts.title;
    var peer = opts.desktop_url || (UI.reconPeerEl ? String(UI.reconPeerEl.value || '').trim() : '') || ST.reconPeer;
    var action = '';
    if (effMode === 'local') {
      /* 快速本地投影：SfM 位姿 + 照片贴图烘焙（降级方案） */
      var pj = [];
      photos.slice(0, RECON_MAX).forEach(function (p) {
        if (p.kind === 'raw' && p.rgb_b64) pj.push({ name: p.name || '', w: p.w, h: p.h, rgb_b64: p.rgb_b64 });
        else if (p.asset_id) pj.push({ asset_id: p.asset_id, name: p.name || '' });
        else if (p.path) pj.push({ path: p.path, name: p.name || '' });
      });
      if (!pj.length) { reconSetStatus('重建照片为空或格式无效', 'err'); return Promise.resolve({ ok: false, message: '照片无效' }); }
      payload.mode = 'local';
      payload.photos = pj;
      payload.tex_w = 512; payload.tex_h = 384; payload.max_side = 420;
      action = 'scene.photo3d.reconstruct';
    } else {
      /* 真实 3DGS 训练：优先发送原图 dataURL；资产/路径交由后端解码 */
      var tp = [];
      photos.slice(0, RECON_MAX).forEach(function (p) {
        if (p.kind === 'raw' && p.data_url) tp.push({ name: p.name || '', data_url: p.data_url });
        else if (p.asset_id) tp.push({ asset_id: p.asset_id, name: p.name || '' });
        else if (p.path) tp.push({ path: p.path, name: p.name || '' });
        else if (p.kind === 'raw' && p.rgb_b64) tp.push({ name: p.name || '', w: p.w, h: p.h, rgb_b64: p.rgb_b64 });
      });
      if (!tp.length) { reconSetStatus('重建照片为空或格式无效', 'err'); return Promise.resolve({ ok: false, message: '照片无效' }); }
      var quality = opts.quality || (UI.reconQualitySel ? UI.reconQualitySel.value : ST.reconQuality) || 'fast';
      var steps = currentReconNum(UI.reconStepsEl, 0);
      var maxViews = currentReconNum(UI.reconMaxViewsEl, 0);
      var useVideo = (opts.use_video_frames !== undefined) ? !!opts.use_video_frames : !!(UI.reconVideoChk && UI.reconVideoChk.checked);
      payload.photos = tp;
      payload.quality = quality;
      if (steps > 0) payload.steps = steps;
      if (maxViews > 0) payload.max_images = maxViews;
      if (useVideo) payload.use_video_frames = 1;
      if (peer) payload.desktop_url = peer;
      payload.drop_low_quality = (opts.drop_low_quality !== undefined) ? !!opts.drop_low_quality : (!!(UI.reconDropChk && UI.reconDropChk.checked) || ST.reconDropLow);
      payload.select_mode = 'auto';
      payload.min_sharpness = 20;
      if (ST.reconPlatform === 'ohos') {
        /* 鸿蒙端：mode=remote + method=photo3dgs 由桌面端执行通用训练，完成后 export 拉回 PLY 本地注册 */
        payload.mode = 'remote';
        payload.engine = 'photo3dgs';
        payload.method = 'photo3dgs';
        action = 'scene.photo3d.reconstruct';
      } else {
        payload.mode = 'local';
        action = 'scene.photo3d.train';
      }
    }
    setReconBusy(true);
    reconSetProgress(0);
    var modeTxt = effMode === 'local' ? '快速本地投影' : (ST.reconPlatform === 'ohos' ? '远程协同真实 3DGS 训练' : '本机真实 3DGS 训练');
    reconSetStatus('正在提交' + modeTxt + '任务…', 'busy');
    return actionCall(action, payload).then(function (res) {
      if (!res || !res.job_id) { setReconBusy(false); reconSetProgress(null); reconSetStatus('提交失败：后端未返回任务编号', 'err'); return { ok: false }; }
      reconSetStatus((res.duplicate ? '已复用运行中的相同任务：' : '任务已提交：') + res.job_id + '（' + (res.message || modeTxt) + '）', 'busy');
      pollRecon(res.job_id);
      refreshReconList();
      return res;
    }).catch(function (e) {
      setReconBusy(false);
      reconSetProgress(null);
      reconSetStatus('提交重建任务失败：' + errMsg(e), 'err');
      return { ok: false, message: errMsg(e) };
    });
  }
  function refreshReconList() {
    var cid = getSelectedCase() || ST.caseId || current3DCaseId();
    var args = {};
    if (cid) args.case_id = String(cid);
    return actionCall('scene.photo3d.list', args).then(function (res) {
      ST.reconList = Array.isArray(res.items) ? res.items : [];
      renderReconList();
      /* 面板重开后自动接续仍在运行的任务进度（真实任务状态持久化，不伪造进度） */
      if (!ST.reconBusy && !ST.reconTimer) {
        var runIt = null;
        for (var i = 0; i < ST.reconList.length; i++) {
          if (ST.reconList[i] && ST.reconList[i].status === 'running') { runIt = ST.reconList[i]; break; }
        }
        if (runIt && runIt.job_id) {
          reconSetStatus('检测到运行中的重建任务 ' + runIt.job_id + '（' + (runIt.message || '处理中') + '），已恢复进度跟踪…', 'busy');
          pollRecon(runIt.job_id);
        }
      }
      return res;
    }).catch(function (e) {
      renderReconList('加载重建记录失败：' + errMsg(e));
      return { ok: false, items: [] };
    });
  }
  function reconQualityTxt(q) {
    return q === 'fast' ? '快档' : (q === 'high' ? '高档' : (q === 'standard' ? '标准档' : (q || '')));
  }
  function reconModeTxt(m, kind) {
    if (kind === 'realign') return '重新对齐';
    if (m === 'remote_train' || m === 'remote') return (kind === 'train' || m === 'remote_train') ? '协同真实训练' : '协同投影';
    if (m === 'train') return '本机真实训练';
    return '快速本地投影';
  }
  function reconStatusTxt(it) {
    if (!it) return '';
    if (it.status === 'done') return '完成';
    if (it.status === 'failed') return '失败';
    if (it.status === 'cancelled') return '已取消';
    return '进行中 ' + Math.round(p3n(it.progress) * 100) + '%（' + reconStageLabel(it.stage) + '）';
  }
  function shortTime(s) { s = String(s || ''); return s.length >= 19 ? s.slice(5, 19).replace('T', ' ') : s; }
  function renderReconList(errText) {
    var box = UI.reconHistEl;
    if (!box) return;
    clearEl(box);
    if (errText) { box.appendChild(el('div', 'xzwg-empty', errText)); return; }
    if (!ST.reconList.length) { box.appendChild(el('div', 'xzwg-empty', '暂无重建记录')); return; }
    ST.reconList.slice(0, 12).forEach(function (it) {
      var d = el('div', 'xzwg-ritem');
      d.style.flexWrap = 'wrap';
      var meta = el('div', 'meta');
      var t = document.createElement('b');
      t.textContent = (it.title || '照片重建') + ' · ' + reconModeTxt(it.mode, it.kind) + (it.quality ? (' · ' + reconQualityTxt(it.quality)) : '');
      meta.appendChild(t);
      meta.appendChild(document.createElement('br'));
      var dm = it.dimensions_3dgs_m || [];
      var dimTxt = dm.length >= 3 ? (' · ' + (Math.round(p3n(dm[0]) * 100) / 100) + '×' + (Math.round(p3n(dm[1]) * 100) / 100) + '×' + (Math.round(p3n(dm[2]) * 100) / 100) + 'm') : '';
      var extra = '';
      if (it.gaussians) extra += ' · 高斯 ' + p3n(it.gaussians);
      if (it.psnr !== undefined && it.psnr !== null) extra += ' · PSNR ' + (Math.round(p3n(it.psnr) * 100) / 100);
      var el2 = it.elapsed_ms ? (' · ' + (Math.round(p3n(it.elapsed_ms) / 100) / 10) + 's') : '';
      var cacheTxt = it.cache_of ? ' · 缓存复用' : '';
      meta.appendChild(document.createTextNode(reconStatusTxt(it) + ' · 视角 ' + p3n(it.photos_matched) + (extra || (' · 覆盖 ' + Math.round(p3n(it.coverage) * 100) + '%')) + dimTxt + el2 + cacheTxt + (it.applied_world_id ? (' · 世界 ' + it.applied_world_id) : '') + ' · ' + shortTime(it.created_at)));
      if (it.status === 'failed' && (it.error || it.message)) {
        meta.appendChild(document.createElement('br'));
        var er = el('span', '', '错误：' + clipText(it.error || it.message, 140));
        er.style.color = '#f07a7a';
        meta.appendChild(er);
      }
      d.appendChild(meta);
      var bar = el('div', '');
      bar.style.display = 'flex'; bar.style.flexWrap = 'wrap'; bar.style.gap = '4px'; bar.style.marginTop = '4px';
      var bDetail = el('button', 'xzwg-btn sm', ST.reconDetailJob === it.job_id ? '收起详情' : '详情');
      bDetail.addEventListener('click', function () {
        if (ST.reconDetailJob === it.job_id) { ST.reconDetailJob = ''; ST.reconDetail = null; renderReconDetail(); renderReconList(); }
        else loadReconDetail(it.job_id);
      });
      bar.appendChild(bDetail);
      if (it.applied_world_id) {
        var bLoad = el('button', 'xzwg-btn sm primary', '载入');
        bLoad.addEventListener('click', function () { loadReconWorld(it.applied_world_id).then(function () { reconSetStatus('已载入重建世界 ' + it.applied_world_id, 'ok'); }); });
        bar.appendChild(bLoad);
      }
      if (it.status === 'done') {
        var bApply = el('button', 'xzwg-btn sm gold', '应用');
        bApply.title = '把该重建结果挂载到实景世界（训练结果设置 splats 指向新模型并清理旧房间字段；投影结果挂 photoRoom）';
        bApply.addEventListener('click', function () {
          var target = UI.reconTargetSel ? UI.reconTargetSel.value : 'new';
          var curWid = currentWorldIdSafe();
          var p = { job_id: it.job_id };
          if (target === 'current' && curWid) { p.world_id = curWid; p.create_world = 0; } else p.create_world = 1;
          actionCall('scene.photo3d.apply', p).then(function (r) {
            reconSetStatus(r.message || '已挂载', 'ok');
            refreshReconList();
            try { refreshHistory(); } catch (e0) {}
            loadReconWorld(r.world_id);
          }).catch(function (e) { reconSetStatus('应用失败：' + errMsg(e), 'err'); });
        });
        bar.appendChild(bApply);
      }
      if (it.status === 'done' || it.status === 'failed' || it.status === 'cancelled') {
        var bRetry = el('button', 'xzwg-btn sm', '重试/重跑');
        bRetry.title = '复用原任务输入/缓存重新运行，可覆盖质量与参数';
        bRetry.addEventListener('click', function () { reconActionRetry(it.job_id, {}); });
        bar.appendChild(bRetry);
      }
      if (it.status === 'done') {
        var bExp = el('button', 'xzwg-btn sm', '导出');
        bExp.title = '导出结果 JSON（含模型路径）到 data/exports，并提示 CSV/JSON 路径';
        bExp.addEventListener('click', function () { reconActionExport(it.job_id); });
        bar.appendChild(bExp);
      }
      var bDel = el('button', 'xzwg-btn sm danger', '删除');
      bDel.title = '清理任务记录/工作目录（自动创建的模型与被引用的世界受保护）';
      bDel.addEventListener('click', function () {
        if (typeof window.confirm === 'function' && !window.confirm('删除重建任务 ' + it.job_id + '？将清理任务工作目录；自动创建的模型/世界若未被引用会一并清理。')) return;
        reconActionDelete(it.job_id, {});
      });
      bar.appendChild(bDel);
      d.appendChild(bar);
      box.appendChild(d);
    });
  }
  function reconActionDelete(jobId, extra) {
    var p = { job_id: jobId };
    if (extra) { for (var k in extra) if (Object.prototype.hasOwnProperty.call(extra, k)) p[k] = extra[k]; }
    return actionCall('scene.photo3d.delete', p).then(function (r) {
      if (ST.reconDetailJob === jobId) { ST.reconDetailJob = ''; ST.reconDetail = null; renderReconDetail(); }
      reconSetStatus((r && r.message) || '已删除任务', 'ok');
      refreshReconList(); try { refreshHistory(); } catch (e1) {}
      return r;
    }).catch(function (e) { reconSetStatus('删除失败：' + errMsg(e), 'err'); });
  }
  function reconActionExport(jobId) {
    return actionCall('scene.photo3d.export', { job_id: jobId, include_model: 0, save_to_file: 1 }).then(function (r) {
      if (!r || !r.ok) { reconSetStatus('导出失败：' + ((r && r.message) || '未知错误'), 'err'); return r; }
      var lines = ['已导出任务 ' + jobId + '：'];
      if (r.export_path) lines.push('结果 JSON：' + r.export_path);
      if (r.model_path) lines.push('模型文件：' + r.model_path);
      if (r.model_id) lines.push('模型 ID：' + r.model_id + (r.model_name ? ('（' + r.model_name + '）') : ''));
      if (r.model_dims && r.model_dims.length >= 3) lines.push('尺寸：' + p3n(r.model_dims[0]).toFixed(2) + '×' + p3n(r.model_dims[1]).toFixed(2) + '×' + p3n(r.model_dims[2]).toFixed(2) + ' m');
      if (r.export_path && typeof Blob !== 'undefined' && window.URL && URL.createObjectURL) {
        try {
          var blob = new Blob([JSON.stringify(r.result || {}, null, 2)], { type: 'application/json' });
          var a = document.createElement('a');
          a.href = URL.createObjectURL(blob); a.download = 'photo3d_' + jobId + '.json';
          document.body.appendChild(a); a.click(); document.body.removeChild(a);
        } catch (eD) {}
      }
      reconSetStatus(lines.join('\n'), 'ok');
      return r;
    }).catch(function (e) { reconSetStatus('导出失败：' + errMsg(e), 'err'); });
  }
  function reconActionRetry(jobId, overrides) {
    var p = { job_id: jobId };
    if (overrides) { for (var k in overrides) if (Object.prototype.hasOwnProperty.call(overrides, k)) p[k] = overrides[k]; }
    reconSetStatus('正在复用原任务输入/缓存提交重试/重跑…', 'busy');
    return actionCall('scene.photo3d.retry', p).then(function (res) {
      if (!res || !res.ok || !res.job_id) { reconSetStatus('重试提交失败：' + ((res && res.message) || '未知错误'), 'err'); return res; }
      reconSetStatus('重试任务已提交：' + res.job_id + '（' + (res.message || '') + '）', 'busy');
      pollRecon(res.job_id);
      refreshReconList();
      return res;
    }).catch(function (e) { reconSetStatus('重试提交失败：' + errMsg(e), 'err'); return null; });
  }
  function reconActionRealign(jobId, overrides) {
    var p = { job_id: jobId };
    var target = UI.reconTargetSel ? UI.reconTargetSel.value : 'new';
    var curWid = currentWorldIdSafe();
    if (target === 'current' && curWid && !(overrides && overrides.world_id)) { p.world_id = curWid; p.create_world = 0; }
    if (overrides) { for (var k in overrides) if (Object.prototype.hasOwnProperty.call(overrides, k)) p[k] = overrides[k]; }
    reconSetStatus('正在复用已训练缓存重新对齐（跳过 SfM/训练）…', 'busy');
    return actionCall('scene.photo3d.realign', p).then(function (res) {
      if (!res || !res.ok || !res.job_id) { reconSetStatus('重新对齐提交失败：' + ((res && res.message) || '未知错误'), 'err'); return res; }
      reconSetStatus('重新对齐任务已提交：' + res.job_id + '（' + (res.message || '') + '）', 'busy');
      pollRecon(res.job_id);
      refreshReconList();
      return res;
    }).catch(function (e) { reconSetStatus('重新对齐失败：' + errMsg(e), 'err'); return null; });
  }
  function loadReconDetail(jobId) {
    ST.reconDetailJob = jobId;
    renderReconDetail();
    return actionCall('scene.photo3d.get', { job_id: jobId }).then(function (s) {
      ST.reconDetail = s;
      renderReconDetail();
      renderReconList();
      return s;
    }).catch(function (e) {
      ST.reconDetail = { _loadError: errMsg(e) };
      renderReconDetail();
      return null;
    });
  }
  function renderReconDetail() {
    var box = UI.reconDetailEl;
    if (!box) return;
    clearEl(box);
    if (!ST.reconDetailJob) { box.style.display = 'none'; return; }
    box.style.display = '';
    var s = ST.reconDetail || {};
    var head = el('div', '');
    head.style.display = 'flex'; head.style.alignItems = 'center'; head.style.gap = '6px'; head.style.marginBottom = '6px';
    var hb = el('b', '', '任务详情 · ' + ST.reconDetailJob);
    head.appendChild(hb);
    var sp = el('span', ''); sp.style.flex = '1'; head.appendChild(sp);
    var closeB = el('button', 'xzwg-btn sm', '关闭');
    closeB.addEventListener('click', function () { ST.reconDetailJob = ''; ST.reconDetail = null; renderReconDetail(); renderReconList(); });
    head.appendChild(closeB);
    box.appendChild(head);
    if (s._loadError) { box.appendChild(el('div', 'xzwg-empty', '加载详情失败：' + s._loadError)); return; }
    var res = s.result || {};
    var params = s.params || {};
    var infoLines = [];
    infoLines.push('标题：' + (s.title || res.title || '（未命名）') + ' · 状态：' + (s.status || '') + '（' + (s.stage || '') + '） · 模式：' + (s.mode || ''));
    infoLines.push('操作者：' + (s.actor || res.operator || 'admin') + ' · 创建：' + (s.created_at || '') + ' · 更新：' + (s.updated_at || ''));
    if (s.input_hash) infoLines.push('输入指纹：' + s.input_hash + (s.cache_of ? (' · 命中缓存任务：' + s.cache_of) : ''));
    if (s.error) infoLines.push('错误：' + s.error);
    infoLines.push('参数：质量=' + (params.quality || res.quality || '') + ' 步数=' + (params.steps || '自动') + ' 分辨率=' + (params.width || '自动') + '×' + (params.height || '自动') +
      ' 上限=' + (params.cap_max || '自动') + ' 视角上限=' + (params.max_images || '自动') + ' 低质量剔除=' + (params.drop_low_quality ? '开' : '关') +
      ' 视频抽帧=' + (params.use_video_frames ? '开' : '关') + ' 对齐目标=' + (params.target_model_id || res.alignment && res.alignment.target_model_id || '无（自动尺度）'));
    if (res.model_path) infoLines.push('模型：' + (res.model_id || '') + ' → ' + res.model_path);
    if (res.output_dir) infoLines.push('输出目录：' + res.output_dir);
    if (res.log_path || s.log_path) infoLines.push('日志：' + (s.log_path || res.log_path));
    if (res.quality_report && res.quality_report.path) infoLines.push('质量报告：' + res.quality_report.path);
    if (res.applied_world_id) infoLines.push('已挂载世界：' + res.applied_world_id);
    if (s.result && s.result.stats) {
      var stt = s.result.stats || {};
      infoLines.push('耗时：总 ' + p3n(stt.elapsed_s).toFixed(1) + 's' + (stt.stage_elapsed_s ? ('（整理 ' + p3n(stt.stage_elapsed_s.stage_s) + 's / SfM ' + p3n(stt.stage_elapsed_s.sfm_s) + 's / 训练 ' + p3n(stt.stage_elapsed_s.train_s) + 's / 对齐 ' + p3n(stt.stage_elapsed_s.align_s) + 's）') : '') +
        ' · 视角 ' + p3n(stt.images_registered) + '/' + p3n(stt.images_input) + ' · 高斯 ' + p3n(stt.gaussians));
    }
    box.appendChild(el('div', '', infoLines.join('\n')));
    /* 操作行：重命名 / 重试 / 重对齐 / 导出 / 保留模型删除 */
    var act = el('div', '');
    act.style.display = 'flex'; act.style.flexWrap = 'wrap'; act.style.gap = '4px'; act.style.margin = '6px 0';
    var nameIn = el('input', 'xzwg-input');
    nameIn.type = 'text'; nameIn.placeholder = '新任务名称'; nameIn.value = s.title || res.title || '';
    nameIn.style.width = '180px'; nameIn.style.flex = 'none';
    act.appendChild(nameIn);
    var bRename = el('button', 'xzwg-btn sm', '重命名');
    bRename.addEventListener('click', function () {
      var nt = String(nameIn.value || '').trim();
      if (!nt) { reconSetStatus('请输入新名称', 'err'); return; }
      actionCall('scene.photo3d.rename', { job_id: ST.reconDetailJob, title: nt }).then(function (r) {
        reconSetStatus(r.message || '已重命名', 'ok');
        loadReconDetail(ST.reconDetailJob); refreshReconList();
      }).catch(function (e) { reconSetStatus('重命名失败：' + errMsg(e), 'err'); });
    });
    act.appendChild(bRename);
    var qSel = el('select', 'xzwg-select');
    qSel.style.flex = 'none'; qSel.style.width = '96px';
    [['fast', '快档'], ['standard', '标准档'], ['high', '高档']].forEach(function (o) { var op = el('option', '', '重跑:' + o[1]); op.value = o[0]; qSel.appendChild(op); });
    qSel.value = params.quality || 'fast';
    act.appendChild(qSel);
    var bRetry = el('button', 'xzwg-btn sm gold', '按此质量重跑');
    bRetry.addEventListener('click', function () { reconActionRetry(ST.reconDetailJob, { quality: qSel.value, force_full: false }); });
    act.appendChild(bRetry);
    var bRealign = el('button', 'xzwg-btn sm', '重新对齐');
    bRealign.title = '复用已训练模型缓存，仅重新对齐导出并对当前世界替换 splats（秒级）';
    bRealign.addEventListener('click', function () { reconActionRealign(ST.reconDetailJob, {}); });
    act.appendChild(bRealign);
    var bExp = el('button', 'xzwg-btn sm', '导出');
    bExp.addEventListener('click', function () { reconActionExport(ST.reconDetailJob); });
    act.appendChild(bExp);
    var bDelKeep = el('button', 'xzwg-btn sm danger', '保留模型删除');
    bDelKeep.title = '删除任务记录与工作目录，但保留已注册模型文件供案件后续复用';
    bDelKeep.addEventListener('click', function () { reconActionDelete(ST.reconDetailJob, { keep_model: 1 }); });
    act.appendChild(bDelKeep);
    box.appendChild(act);
    if (s.timeline && s.timeline.length) {
      var tlT = el('div', '', '时间线：');
      tlT.style.marginTop = '4px'; tlT.style.color = '#9fc2ea';
      box.appendChild(tlT);
      var tl = [];
      s.timeline.forEach(function (e) { tl.push('· ' + (e.at || '') + ' [' + (e.kind || '') + '] ' + (e.actor || '') + '：' + clipText(e.detail || '', 220)); });
      box.appendChild(el('div', '', tl.join('\n')));
    }
    if (s.log_tail) {
      var lt = el('div', '', '日志尾部：\n' + String(s.log_tail).slice(-2000));
      lt.style.marginTop = '6px'; lt.style.color = '#9bb2cc'; lt.style.maxHeight = '140px'; lt.style.overflow = 'auto';
      box.appendChild(lt);
    }
  }
  function syncReconModeUI() {
    try {
      if (!UI.reconPeerEl) return;
      var showPeer = ST.reconMode === 'remote' || (ST.reconMode === 'train' && ST.reconPlatform === 'ohos');
      UI.reconPeerEl.style.display = showPeer ? '' : 'none';
    } catch (e) {}
  }
  function refreshReconEngines() {
    return actionCall('scene.photo3d.engines', {}).then(function (r) {
      ST.reconEnginesLoaded = true;
      var plat = (r && r.platform) ? String(r.platform) : 'windows';
      ST.reconPlatform = plat;
      ST.reconTrainAvailable = !!(r && r.local && r.local.train_available);
      ST.reconQualities = (r && r.qualities) ? r.qualities : null;
      updateReconEstimate();
      if (r && r.remote && r.remote.peer_url && UI.reconPeerEl && !UI.reconPeerEl.value) UI.reconPeerEl.value = r.remote.peer_url;
      if (UI.reconModeSel && !ST.reconModeTouched) {
        var want = (plat === 'ohos') ? 'remote' : 'train';
        ST.reconMode = want;
        try { UI.reconModeSel.value = want; } catch (eM) {}
      }
      syncReconModeUI();
      if (r && r.local) {
        var okp = !!r.local.poses_present;
        var trainTxt;
        if (plat === 'ohos') trainTxt = '真实3DGS训练：本机无 Python，将协同桌面端执行（' + ((r.remote && r.remote.peer_url) || '未配置桌面地址') + '）';
        else if (r.local.train_available) trainTxt = '真实3DGS训练：本机就绪（' + String(r.local.python_exe || '').split('\\').pop() + ' + ' + String(r.local.colmap_exe || '').split('\\').pop() + ' + 管线脚本）';
        else trainTxt = '真实3DGS训练：本机缺少工具链' + (r.local.train_unavailable_reason ? ('（' + r.local.train_unavailable_reason + '）') : '');
        var projTxt = '快速本地投影：' + (okp ? ('就绪（SfM 位姿 ' + p3n(r.local.poses_cameras) + ' 相机 / ' + p3n(r.local.sfm_points) + ' 稀疏点）') : '需传入 SfM 位姿文件（poses/sfm_path），否则请用真实训练/协同');
        var dmTxt = r.default_target_model_id ? ('\n默认对齐扫描模型：' + r.default_target_model_id) : '\n未发现案件 3DGS 扫描模型：将自动估计尺度/朝向（Y-up 归一化）';
        reconSetStatus(trainTxt + '\n' + projTxt + dmTxt, (plat === 'ohos' || r.local.train_available) ? 'ok' : '');
      }
      return r;
    }).catch(function () { return null; });
  }

  /* ---------------- 面板开关 ---------------- */
  function ensureInjected() {
    try { injectStyle(); } catch (e) {}
    try { buildPanel(); } catch (e2) {}
    try { injectEntry(); } catch (e3) {}
  }
  function openPanel(caseId) {
    try {
      ensureInjected();
      if (!UI.mask) return;
      ST.panelOpen = true;
      UI.mask.classList.add('show');
      if (caseId) ST.caseId = String(caseId);
      else if (!ST.caseId) ST.caseId = current3DCaseId();
      if (UI.caseSel && ST.caseId) { try { UI.caseSel.value = ST.caseId; } catch (e) {} }
      renderPhotos();
      renderVideoFrames();
      renderHistory();
      renderReconPhotos();
      updateResult(ST.lastResult);
      refreshCases().then(function () {
        if (ST.caseId && UI.caseSel) { try { UI.caseSel.value = ST.caseId; } catch (e) {} }
        if (!ST.caseId && UI.caseSel && UI.caseSel.value) ST.caseId = UI.caseSel.value;
        refreshModels();
        refreshHistory();
        refreshReconList();
        refreshReconEngines();
      });
    } catch (e) { toastMsg('打开生成面板失败：' + errMsg(e)); }
  }
  function close() {
    try {
      ST.panelOpen = false;
      if (UI.mask) UI.mask.classList.remove('show');
    } catch (e) {}
  }

  /* ---------------- 状态 / 自测 ---------------- */
  function state() {
    var hx = false;
    try { hx = !!(window.XZWorld && (typeof window.XZWorld.loadScene === 'function' || typeof window.XZWorld.open === 'function')); } catch (e) {}
    return {
      version: VERSION,
      panelOpen: ST.panelOpen,
      caseId: ST.caseId,
      busy: ST.busy,
      photos: ST.photos.length,
      videoFrames: ST.videoFrames.length,
      historyCount: ST.history.length,
      lastResultId: ST.lastResult && ST.lastResult.id ? ST.lastResult.id : '',
      lastError: ST.lastError,
      hasBridge: hasBridge(),
      hasXZWorld: hx,
      hasPanel: !!UI.mask
    };
  }
  function runSelfTest() {
    try { ensureInjected(); } catch (e) {}
    var r = {
      ok: true,
      version: VERSION,
      bridge: hasBridge(),
      xzWorld: false,
      style: !!$('xzwgStyle'),
      entryButton: !!($('s3WorldBtn') || $('btnWorldGenTop') || document.querySelector('#scene3dLayer .s3-tools')),
      panel: !!$('xzwgMask'),
      caseSelect: !!$('xzwgCase'),
      promptInput: !!$('xzwgPrompt'),
      photoInput: !!$('xzwgPhotoInput'),
      modelSelect: !!$('xzwgModel'),
      generateBtn: !!$('xzwgGen'),
      historyList: !!$('xzwgHist'),
      preview: !!$('xzwgPreviewMask'),
      panelOpen: ST.panelOpen,
      errors: []
    };
    try { r.xzWorld = !!(window.XZWorld && (typeof window.XZWorld.loadScene === 'function' || typeof window.XZWorld.open === 'function')); } catch (e) {}
    if (!r.bridge) r.errors.push('bridge.call 不可用');
    if (!r.panel) r.errors.push('生成面板未注入');
    if (!r.generateBtn) r.errors.push('生成按钮缺失');
    if (!r.style) r.errors.push('样式未注入');
    if (!r.entryButton) r.errors.push('现场3D工具栏入口缺失（可能不在主界面）');
    r.ok = r.errors.length === 0;
    return r;
  }

  /* ---------------- 自动注入 ---------------- */
  var bootTries = 0;
  var bootTimer = null;
  function boot() {
    try {
      injectStyle();
      if (!injectEntry()) {
        bootTries++;
        if (bootTries <= 30 && !bootTimer) {
          bootTimer = setInterval(function () {
            if (injectEntry() || bootTries >= 30) {
              try { clearInterval(bootTimer); } catch (e) {}
              bootTimer = null;
            }
            bootTries++;
          }, 500);
        }
      }
    } catch (e) {}
  }
  try {
    if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', boot);
    else boot();
  } catch (e) {}

  window.XZWorldGen = {
    __xzwg: true,
    version: VERSION,
    openPanel: openPanel,
    close: close,
    phoneUpload: openPhoneUpload,
    generate: generate,
    list: list,
    load: load,
    exportBlender: exportBlender,
    deleteWorld: deleteWorld,
    state: state,
    runSelfTest: runSelfTest,
    /* 照片真实重建（双端统一入口） */
    reconRun: runRecon,
    reconStatus: function (jobId) { return actionCall('scene.photo3d.job_status', { job_id: jobId }); },
    reconList: refreshReconList,
    reconEngines: function () { ST.reconEnginesLoaded = false; return refreshReconEngines(); },
    reconState: function () {
      return { photos: ST.reconPhotos.length, busy: ST.reconBusy, jobId: ST.reconJobId, mode: ST.reconMode, target: ST.reconTarget,
               quality: ST.reconQuality, platform: ST.reconPlatform, trainAvailable: ST.reconTrainAvailable,
               list: ST.reconList.length, last: ST.reconLast ? ST.reconLast.job_id : '' };
    },
    reconCancel: function (jobId) { return actionCall('scene.photo3d.cancel', { job_id: jobId || ST.reconJobId }); },
    reconClearPhotos: function () { ST.reconPhotos = []; renderReconPhotos(); updateReconEstimate(); },
    reconDetail: function (jobId) { return loadReconDetail(jobId); },
    reconRename: function (jobId, title) { return actionCall('scene.photo3d.rename', { job_id: jobId, title: title }); },
    reconRetry: function (jobId, overrides) { return reconActionRetry(jobId, overrides || {}); },
    reconRealign: function (jobId, overrides) { return reconActionRealign(jobId, overrides || {}); },
    reconExport: function (jobId) { return reconActionExport(jobId); },
    reconDelete: function (jobId, extra) { return reconActionDelete(jobId, extra || {}); }
  };
})();
