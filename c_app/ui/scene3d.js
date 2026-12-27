/* 犀照 · 现场3D：原生 WebGL 点云浏览 + 现场标注
 * 说明：完全独立于现有界面的覆盖层。所有网络请求均带 try/catch，
 * 后端不可用时只在本面板内显示错误文案，不影响犀照原有功能。
 * 依赖：WebGL 1.0（浏览器/WebView2 自带），不依赖 three.js。
 */
(function () {
  'use strict';

  var API = window.__xzApiBase || 'http://127.0.0.1:8766';
  var MAX_POINTS = 1200000;      // 解析时最多保留的顶点数，防止极端文件卡死
  var MAX_RENDER_POINTS = 300000; // 渲染上限：超过则等间隔抽稀，避免大点云卡顿
  var EWA_MAX_POINTS = 220000;    // 高斯椭球泼溅的渲染上限（保留细节）
  var dirty = true;               // 需要重绘（相机/模型/标注变化时置位）
  var quality = 'splat';          // splat=高清高斯泼溅（默认）；point=流畅点云
  var lastDrawMs = 0, drawFrames = 0;
  var persona = {
    tex: null, img: null, placed: false, x: 0, z: 0, scale: 1.5,
    analysis: null, steps: [], clothing: [], primary: '#7c5cff', secondary: '#2f6bff', posture: '',
    refUrl: '', personUrl: ''
  };
  var personaProg = null, personaBuf = null, personaTex = null;
  var pAttrCorner = -1, pAttrUV = -1, pUniMVP = null, pUniView = null, pUniCenter = null, pUniSize = null, pUniTex = null;
  var DEFAULT_HINT = '拖动旋转 · 右键/Shift拖动平移 · 滚轮无级缩放 · 双击复位 · 添加标注先点击定位';
  var FIXED_COLOR = [0.35, 0.52, 0.98];
  var ANN_COLOR = [1.0, 0.74, 0.25];
  var ANN_SELECTED_COLOR = [1.0, 0.18, 0.55];
  /* 标注类别配色（证物/尸体/痕迹/凶器/设备/出入口/重点部位…） */
  function annKindColor(kind) {
    var k = String(kind || '');
    if (k.indexOf('尸体') >= 0 || k.indexOf('body') >= 0) return [0.55, 0.36, 0.96];
    if (k.indexOf('痕迹') >= 0 || k.indexOf('trace') >= 0 || k.indexOf('血迹') >= 0) return [0.96, 0.62, 0.04];
    if (k.indexOf('凶器') >= 0 || k.indexOf('工具') >= 0) return [0.86, 0.20, 0.24];
    if (k.indexOf('电子') >= 0 || k.indexOf('设备') >= 0) return [0.02, 0.64, 0.72];
    if (k.indexOf('出入口') >= 0 || k.indexOf('门') >= 0) return [0.10, 0.66, 0.42];
    if (k.indexOf('重点') >= 0) return [0.18, 0.42, 1.0];
    if (k.indexOf('物证') >= 0 || k.indexOf('证物') >= 0) return [0.90, 0.24, 0.32];
    if (/evidence/i.test(k)) return [0.90, 0.24, 0.32];
    return [0.95, 0.68, 0.22];
  }
  /* 标注类别归一化：后端 /scene/annotation 仅接受英文枚举 kind；界面下拉与语义指令可能传中文，统一转换成合法枚举 */
  var ANN_KIND_EN = ['evidence', 'footprint', 'tool', 'body', 'camera', 'trace', 'vehicle', 'weapon', 'document', 'photo', 'video', 'audio', 'witness', 'measurement', 'trajectory', 'sensor', 'reconstruction', 'voiceprint', 'fingerprint', 'dna', 'blood', 'drug', 'money', 'phone', 'computer', 'other'];
  var ANN_KIND_ZH_MAP = {
    '证物': 'evidence', '物证': 'evidence', '证据': 'evidence', '尸体': 'body', '痕迹': 'trace', '血迹': 'blood',
    '足迹': 'footprint', '脚印': 'footprint', '指纹': 'fingerprint', '凶器': 'weapon', '工具': 'tool', '凶器工具': 'tool',
    '电子设备': 'computer', '监控': 'camera', '摄像头': 'camera', '出入口': 'other', '重点部位': 'other',
    '其他': 'other', '其它': 'other', '车辆': 'vehicle', '手机': 'phone', '电脑': 'computer', 'DNA': 'dna',
    '文书': 'document', '照片': 'photo', '视频': 'video', '音频': 'audio', '证人': 'witness', '传感器': 'sensor'
  };
  function annKindNormalize(kind) {
    var raw = String(kind == null ? '' : kind).trim();
    if (!raw) return 'other';
    var low = raw.toLowerCase();
    if (ANN_KIND_EN.indexOf(low) >= 0) return low;
    if (ANN_KIND_ZH_MAP[raw]) return ANN_KIND_ZH_MAP[raw];
    if (ANN_KIND_ZH_MAP[low]) return ANN_KIND_ZH_MAP[low];
    for (var key in ANN_KIND_ZH_MAP) {
      if (Object.prototype.hasOwnProperty.call(ANN_KIND_ZH_MAP, key) && raw.indexOf(key) >= 0) return ANN_KIND_ZH_MAP[key];
    }
    return 'other';
  }
  var SH_C0 = 0.28209479177387814;   // 3DGS 球谐零阶(直流)系数
  var SH_C1 = 0.4886025119029199;    // 3DGS 球谐一阶系数（SH1 视角相关颜色）
  var SPLAT_POINT_MAX = 64;          // 泼溅点精灵最大像素尺寸
  var SPLAT_BOOST = 1.0;             // 泼溅尺寸整体增益（调大更明显）
  /* —— 渲染升级：画质档 / 抗锯齿 / 自适应分辨率 / 分屏对比 / 图层 / 性能指标 —— */
  var TIERS = {
    high:     { name: '高清', dpr: 2,   dilate: 0.3, maxR: 256, maxPts: EWA_MAX_POINTS, sh: true },
    balanced: { name: '标准', dpr: 1.5, dilate: 0.3, maxR: 192, maxPts: 160000,       sh: true },
    fast:     { name: '流畅', dpr: 1,   dilate: 0.5, maxR: 96,  maxPts: 160000,       sh: false }
  };
  var tier = 'high';                 // high=高清泼溅 balanced=标准泼溅 fast=流畅点云
  var adaptiveRes = true;            // 交互期间（拖动/平移）临时降低像素比，松手恢复
  var aaEnabled = true;              // Mip-Splatting 风格抗锯齿（协方差 0.3 低通 + 不透明度补偿）
  var shEnabled = true;              // 视角相关 SH1（仅当 PLY 含 f_rest_0..8 时生效，否则自动 SH0）
  var compareMode = false;           // 分屏对比：左半屏 3DGS 泼溅 / 右半屏 点云
  var layers = { ann: true, dyn: true, person: true, fp: true };  // 图层显示开关
  var perf = { fps: 0, lastTs: 0, ema: 0 };  // 最近绘制间隔 EMA → FPS（交互时可观测）

  var opened = false;
  var gl = null, canvas = null, prog = null, gaussProg = null;
  var attrPos = -1, attrColor = -1, uniMVP = null, uniPointSize = null;
  var uniClip = null, gUniClip = null, spUniClip = null;
  var gAttrPos = -1, gAttrColor = -1, gAttrGauss = -1, gUniMVP = null, gUniScale = null;
  // EWA 椭球泼溅（真 3DGS 投影）
  var splatProg = null, instExt = null;
  var spAttrPos = -1, spAttrCovA = -1, spAttrCovB = -1, spAttrColor = -1, spAttrOp = -1, spAttrCorner = -1;
  var spAttrShR = -1, spAttrShG = -1, spAttrShB = -1;
  var spUniMVP = null, spUniView = null, spUniViewport = null, spUniFocal = null, spUniMaxR = null;
  var spUniCam = null, spUniSH = null, spUniDilate = null, spUniComp = null;
  var spInstBuf = null, spCornerBuf = null;
  var spLocList = null;   // 每帧清理用属性位置表（复用数组，避免每帧分配）
  var posBuf = null, colBuf = null, sizeOpBuf = null, annPosBuf = null, annColBuf = null, selColBuf = null;
  var model = null;              // {count, positions, colors, dims, gaussian, sizeOp}
  var pointCount = 0;
  var annotations = [];
  var annMarkerCount = 0;
  var annDirty = true;
  var selectedAnn = -1;
  var pick = null;               // {x,y} 归一化到 0..1
  var caseId = '';
  var yaw = 0.6, pitch = -0.45, dist = 2.4;
  var panX = 0, panY = 0;          // 平移偏移（视角平面内）
  var grade = { mul: [1, 1, 1], add: [0, 0, 0], bg: [0.941, 0.957, 0.984] }; // 环境氛围调色
  var uniMulPoint = null, uniAddPoint = null, gUniMul = null, gUniAdd = null, spUniMul = null, spUniAdd = null;
  var rafId = 0;
  var dragging = false, panning = false, dragMoved = 0, lastX = 0, lastY = 0;
  var glReady = false;
  var eventsBound = false;
  var loadSeq = 0;               // 模型加载序号：快速切换时丢弃过期的响应

  /* ---------------- 新增：量测 / POI / 多模型对齐 / 剖面 / 正射 ---------------- */
  var measurements = [];          // 量测结果列表
  var measureDraft = [];          // 正在拾取的临时点（场景坐标）
  var measureState = { on: false, mode: 'distance', hidden: false, panelOpen: false };
  var measureOverlay = null;      // 2D 覆盖画布（标记、连线、文字）
  var modelsList = [];            // 当前案件模型列表（供多模型对齐选择）
  var extraModels = [];           // 附加模型 [{id, name, cloud, transform:{x,y,z,yaw,scale}, matrix, ...}]
  var extraLoadSeq = 0;
  var sectionState = { on: false, axis: 1, pos: 0, flip: false };
  var renderOverride = null;      // 离屏/正射渲染时的临时相机覆盖
  var alignStorePrefix = 'xz_scene3d_align_v1:';
  var annFilterKind = '';         // 标注列表类型过滤（'' = 全部）
  var poiPick = -1;               // 画布上选中的 POI 标注索引
  var viewSnapshot = null;        // 最近一次绘制使用的相机/尺寸，供拾取与覆盖层使用
  var measureSeq = 0;
  var spacingCache = null;        // { model, result } 当前模型点间距估计缓存

  function $(id) { return (typeof document === 'undefined') ? null : document.getElementById(id); }
  function hintEl() { return (typeof document === 'undefined') ? null : document.querySelector('#scene3dLayer .s3-hint'); }
  function setHint(text) { var h = hintEl(); if (h) h.textContent = text; }

  /* ---------------- 状态提示 ---------------- */
  function status(text, isErr) {
    if (typeof document === 'undefined') return;
    var el = $('s3Status');
    if (!el) return;
    if (!text) { el.classList.remove('show', 'err'); el.textContent = ''; return; }
    el.textContent = text;
    el.classList.add('show');
    el.classList.toggle('err', !!isErr);
  }

  function setAnnListMessage(text) {
    var el = $('s3AnnList');
    if (el) {
      el.innerHTML = '';
      var em = document.createElement('div');
      em.className = 's3-empty';
      em.textContent = text;
      el.appendChild(em);
    }
    var c = $('s3AnnCount');
    if (c) c.textContent = '';
  }

  /* ---------------- 网络 ---------------- */
  function api(path, opts, timeoutMs) {
    var baseOpts = Object.assign({ cache: 'no-store' }, opts || {});
    var method = String(baseOpts.method || 'GET').toUpperCase();
    var pre = Promise.resolve();
    /* 启用 HMAC 时，桌面 WebView 的 POST 通过宿主消息桥 sync.sign 计算签名头
     * （密钥仅在 C 后端内存/DPAPI，不暴露给 JS）；未启用时无操作。 */
    if (method !== 'GET' && typeof window !== 'undefined' && typeof window.xzSignHeaders === 'function') {
      var bodyStr = baseOpts.body === undefined || baseOpts.body === null ? '' : String(baseOpts.body);
      pre = window.xzSignHeaders(method, path, bodyStr).then(function (h) {
        baseOpts.headers = Object.assign({}, baseOpts.headers || {}, h || {});
      }, function () {});
    }
    return pre.then(function () {
      var ctrl = typeof AbortController !== 'undefined' ? new AbortController() : null;
      var timer = setTimeout(function () { if (ctrl) ctrl.abort(); }, timeoutMs || 15000);
      var o = Object.assign({ cache: 'no-store' }, baseOpts);
      if (ctrl) o.signal = ctrl.signal;
      return fetch(API + path, o).then(function (res) {
        return res.text().then(function (text) {
          var data = null;
          try { data = text ? JSON.parse(text) : null; } catch (e) { data = null; }
          if (!res.ok) {
            var msg = (data && (data.error || data.message)) || ('HTTP ' + res.status);
            if (res.status === 403 && typeof toast === 'function') { try { toast('请求被拒绝（403）：' + msg); } catch (e) {} }
            throw new Error(msg);
          }
          if (data === null) throw new Error('后端返回了无法解析的内容');
          return data;
        });
      }).then(function (data) {
        clearTimeout(timer);
        return data;
      }, function (err) {
        clearTimeout(timer);
        if (err && err.name === 'AbortError') throw new Error('请求超时');
        throw err;
      });
    });
  }

  /* ---------------- 打开 / 关闭 ---------------- */
  function open() {
    var layer = $('scene3dLayer');
    if (!layer) return;
    layer.classList.add('show');
    try { document.body.classList.add('xz-3d-open'); } catch (e) {}
    opened = true;
    if (!glReady) {
      try { initGL(); }
      catch (e) { status('WebGL 初始化失败：' + (e && e.message ? e.message : e), true); }
    }
    startLoop();
    loadCases();
    startModelsPoll();
    // 打开即全屏沉浸
    if (!sceneFull) {
      try { toggleSceneFull(true); } catch (e) {}
    }
    // 默认开启摄像头手势识别（失败时界面会显示原因，不影响 3D 浏览）
    // 鸿蒙端不自动打开摄像头：改为用户点击「开启手势」后再启动，避免打开 3D 即触发相机授权/隐私指示灯与持续 GPU 占用
    if (!window.xzNative && !gesture.on && !gesture.starting) {
      try {
        var gp = gestureStart();
        if (gp && gp.catch) gp.catch(function () {});
      } catch (e) {}
    }
  }

  function close() {
    var layer = $('scene3dLayer');
    if (layer) layer.classList.remove('show');
    try { document.body.classList.remove('xz-3d-open'); } catch (e) {}
    opened = false;
    stopModelsPoll();
    stopLoop();
    if (planState.open) planClose();
    if (fp.open) fpClose();
    if (gesture.on || gesture.starting) gestureStop(true);
    if (voice.on || voice.starting) voiceStop(true);
    // 关闭 3D 层时停止嫌疑人摄像头，避免后台常亮
    var pv = $('s3PersonaVideo');
    if (pv && pv.srcObject) {
      var pts = pv.srcObject.getTracks();
      for (var pi = 0; pi < pts.length; pi++) pts[pi].stop();
      pv.srcObject = null;
      pv.style.display = 'none';
    }
    if (sceneFull) toggleSceneFull(false);
  }

  /* ---------------- 案件 / 模型 ---------------- */
  function loadCases() {
    var sel = $('s3Case');
    if (!sel) return;
    status('正在连接后端…');
    api('/cases').then(function (d) {
      var list = Array.isArray(d.cases) ? d.cases : [];
      if (!list.length) {
        sel.innerHTML = '<option value="">（后端暂无案件）</option>';
        status('后端没有返回案件数据', true);
        return;
      }
      var saved = '';
      try { saved = localStorage.getItem('xz_scene3d_case_v1') || ''; } catch (e0) {}
      var prev = sel.value || caseId || saved;
      sel.innerHTML = '';
      var found = false;
      list.forEach(function (c) {
        var o = document.createElement('option');
        o.value = String(c.id);
        o.textContent = (c.case_no ? c.case_no + ' · ' : '') + (c.title || '未命名案件');
        if (String(c.id) === String(prev)) found = true;
        sel.appendChild(o);
      });
      if (found) {
        sel.value = prev;
        if (String(prev) === String(caseId) && model) { status(''); return; }
        caseId = String(prev);
        try { localStorage.setItem('xz_scene3d_case_v1', caseId); } catch (e1) {}
        loadModels();
        return;
      }
      /* 首次打开/无历史选择：不默认落在无模型的最新案件上，而是优先选中有三维模型的案件 */
      sel.value = String(list[0].id);
      Promise.all(list.map(function (c) {
        return api('/scene/models?case_id=' + encodeURIComponent(c.id)).then(function (md) {
          return { id: String(c.id), n: (md && Array.isArray(md.models)) ? md.models.length : 0 };
        }).catch(function () { return { id: String(c.id), n: 0 }; });
      })).then(function (counts) {
        /* 多个案件都有模型时优先模型最丰富的案件（通常为完整现场/3DGS），否则回退到列表首个案件 */
        var best = null;
        for (var i = 0; i < counts.length; i++) {
          if (counts[i].n > 0 && (!best || counts[i].n > best.n)) best = counts[i];
        }
        var keep = best ? best.id : String(list[0].id);
        if (!sel.querySelector('option[value="' + keep + '"]')) keep = String(list[0].id);
        sel.value = keep;
        if (String(keep) === String(caseId) && model) { status(''); return; }
        caseId = keep;
        try { localStorage.setItem('xz_scene3d_case_v1', keep); } catch (e2) {}
        loadModels();
      });
    }).catch(function (e) {
      status('连接后端失败：' + (e && e.message ? e.message : e), true);
      setAnnListMessage('连接后端失败');
    });
  }

  function loadModels() {
    var sel = $('s3Model');
    if (!sel) return;
    sel.innerHTML = '<option value="">模型加载中…</option>';
    clearScene();
    status('正在加载模型列表…');
    api('/scene/models?case_id=' + encodeURIComponent(caseId)).then(function (d) {
      var list = Array.isArray(d.models) ? d.models : [];
      modelsList = list;
      populateAlignModelSelect();
      sel.innerHTML = '';
      if (!list.length) {
        sel.innerHTML = '<option value="">（该案件暂无模型）</option>';
        status('该案件暂无三维模型', false);
        loadAnnotations();
        return;
      }
      list.forEach(function (m) {
        var o = document.createElement('option');
        o.value = String(m.id);
        var label = m.name || ('模型 ' + m.id);
        if (m.real_length || m.real_width || m.real_height) {
          label += ' · ' + [m.real_length, m.real_width, m.real_height]
            .filter(function (v) { return v !== undefined && v !== null && v !== ''; }).join('×');
        }
        o.textContent = label;
        sel.appendChild(o);
      });
      sel.value = String(list[0].id);
      loadModelFile(String(list[0].id));
      loadAnnotations();
    }).catch(function (e) {
      modelsList = [];
      populateAlignModelSelect();
      sel.innerHTML = '<option value="">模型列表加载失败</option>';
      status('加载模型列表失败：' + (e && e.message ? e.message : e), true);
      loadAnnotations();
    });
  }

  function loadModelFile(id) {
    if (!id) return;
    var seq = ++loadSeq;
    status('正在下载点云文件…');
    setHint('点云加载中…');
    api('/scene/model_file?id=' + encodeURIComponent(id), null, 60000).then(function (d) {
      if (seq !== loadSeq) return;   // 已切换到别的模型，丢弃过期结果
      if (!d || !d.base64) throw new Error('返回缺少 base64 点云数据');
      status('正在解码 PLY…');
      var b64 = String(d.base64).replace(/\s+/g, '');
      var bin = atob(b64);
      var bytes = new Uint8Array(bin.length);
      for (var i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
      status('正在解析 PLY…');
      var parsed = parsePLY(bytes);
      if (seq !== loadSeq) return;
      buildModel(parsed);
      mainModelId = String(id);
      restoreSavedAlign();
      // 模型切换后：户型 3D 几何需按新模型尺寸重建，并加载该模型的匹配记录
      fpGeomDirty = true;
      dirty = true;
      try { fpMatchLoadForCurrent(); } catch (e5) {}
      status('');
      setTimeout(function () { try { assistPush('open_3d'); } catch (e6) {} }, 500);
    }).catch(function (e) {
      if (seq !== loadSeq) return;
      clearScene();
      setHint(DEFAULT_HINT);
      status('点云加载失败：' + (e && e.message ? e.message : e), true);
    });
  }

  function clearScene() {
    model = null;
    spacingCache = null;
    mainModelId = '';
    pointCount = 0;
    annMarkerCount = 0;
    annDirty = true;
    measurements = [];
    measureDraft = [];
    poiPick = -1;
    // 释放附加模型 GL 缓冲
    for (var ei = 0; ei < extraModels.length; ei++) {
      var ex = extraModels[ei];
      if (gl && ex.bufs) {
        try {
          if (ex.bufs.pos) gl.deleteBuffer(ex.bufs.pos);
          if (ex.bufs.col) gl.deleteBuffer(ex.bufs.col);
          if (ex.bufs.sizeOp) gl.deleteBuffer(ex.bufs.sizeOp);
        } catch (e2) {}
      }
    }
    extraModels = [];
    renderMeasureList();
    if (measureOverlay) drawOverlay();
  }

  /* ---------------- PLY 解析 ---------------- */
  var TYPE_SIZE = {
    char: 1, uchar: 1, int8: 1, uint8: 1,
    short: 2, ushort: 2, int16: 2, uint16: 2,
    int: 4, uint: 4, int32: 4, uint32: 4,
    float: 4, float32: 4, double: 8, float64: 8
  };
  function typeSize(t) { return TYPE_SIZE[String(t || '').toLowerCase()] || 0; }

  function readBinary(dv, off, type, le) {
    var k = String(type || '').toLowerCase();
    switch (k) {
      case 'char': case 'int8': return dv.getInt8(off);
      case 'uchar': case 'uint8': return dv.getUint8(off);
      case 'short': case 'int16': return dv.getInt16(off, le);
      case 'ushort': case 'uint16': return dv.getUint16(off, le);
      case 'int': case 'int32': return dv.getInt32(off, le);
      case 'uint': case 'uint32': return dv.getUint32(off, le);
      case 'float': case 'float32': return dv.getFloat32(off, le);
      case 'double': case 'float64': return dv.getFloat64(off, le);
      default: return 0;
    }
  }

  function normColor(v, type) {
    var k = String(type || '').toLowerCase();
    var c;
    if (k === 'float' || k === 'float32' || k === 'double' || k === 'float64') {
      c = (v > 1.0001) ? v / 255 : v;   // 兼容个别以 0-255 存的 float 颜色
    } else {
      c = v / 255;
    }
    if (!isFinite(c)) c = 0;
    return c < 0 ? 0 : (c > 1 ? 1 : c);
  }

  function colorIndices(el) {
    function find(names) {
      for (var i = 0; i < el.props.length; i++) {
        if (names.indexOf(el.props[i].name) >= 0 && !el.props[i].list) return i;
      }
      return -1;
    }
    var r = find(['red', 'r', 'diffuse_red']);
    var g = find(['green', 'g', 'diffuse_green']);
    var b = find(['blue', 'b', 'diffuse_blue']);
    return (r >= 0 && g >= 0 && b >= 0) ? { r: r, g: g, b: b } : null;
  }

  /* 纯函数：判断一组属性名是否为 3DGS 高斯泼溅 PLY。
   * 需要同时含 x/y/z 与 scale_0..2、rot_0..3、opacity、f_dc_0..2。
   * props 可为字符串数组或带 .name 的属性对象数组。 */
  function detectGaussian(props) {
    if (!props || !props.length) return false;
    var names = Object.create(null);
    for (var i = 0; i < props.length; i++) {
      var n = (typeof props[i] === 'string') ? props[i] : (props[i] && props[i].name);
      if (n) names[String(n).toLowerCase()] = true;
    }
    var need = ['x', 'y', 'z',
      'scale_0', 'scale_1', 'scale_2',
      'rot_0', 'rot_1', 'rot_2', 'rot_3',
      'opacity',
      'f_dc_0', 'f_dc_1', 'f_dc_2'];
    for (var j = 0; j < need.length; j++) { if (!names[need[j]]) return false; }
    return true;
  }

  /* 从 vertex 元素中挑出高斯属性下标；缺失关键属性时返回 null（按点云回退）。 */
  function gaussianIndices(el) {
    var map = Object.create(null);
    for (var i = 0; i < el.props.length; i++) {
      var p = el.props[i];
      if (!p.list) map[p.name] = i;
    }
    if (!('x' in map && 'y' in map && 'z' in map) ||
        !('scale_0' in map && 'scale_1' in map && 'scale_2' in map) ||
        !('rot_0' in map && 'rot_1' in map && 'rot_2' in map && 'rot_3' in map) ||
        !('opacity' in map) ||
        !('f_dc_0' in map && 'f_dc_1' in map && 'f_dc_2' in map)) return null;
    /* 可选：一阶球谐 f_rest_0..8（标准 3DGS 布局：R1-3, G1-3, B1-3）→ 视角相关颜色 */
    var sh1 = null;
    if (('f_rest_0' in map) && ('f_rest_8' in map)) {
      sh1 = [];
      for (var si = 0; si < 9; si++) {
        if (!(('f_rest_' + si) in map)) { sh1 = null; break; }
        sh1.push(map['f_rest_' + si]);
      }
    }
    return {
      scale: [map.scale_0, map.scale_1, map.scale_2],
      rot: [map.rot_0, map.rot_1, map.rot_2, map.rot_3],
      opacity: map.opacity,
      dc: [map['f_dc_0'], map['f_dc_1'], map['f_dc_2']],
      sh1: sh1
    };
  }

  function finalize(pos, col, stored, total, gauss) {
    if (!stored) throw new Error('PLY 中没有可用的顶点');
    var minX = Infinity, minY = Infinity, minZ = Infinity;
    var maxX = -Infinity, maxY = -Infinity, maxZ = -Infinity;
    for (var i = 0; i < stored; i++) {
      var x = pos[i * 3], y = pos[i * 3 + 1], z = pos[i * 3 + 2];
      if (x < minX) minX = x; if (x > maxX) maxX = x;
      if (y < minY) minY = y; if (y > maxY) maxY = y;
      if (z < minZ) minZ = z; if (z > maxZ) maxZ = z;
    }
    var out = {
      positions: pos.subarray(0, stored * 3),
      colors: col ? col.subarray(0, stored * 3) : null,
      count: stored,
      total: (total && total > stored) ? total : stored,
      bbox: { minX: minX, minY: minY, minZ: minZ, maxX: maxX, maxY: maxY, maxZ: maxZ }
    };
    if (gauss) {
      out.gaussian = true;
      out.scales = gauss.scales.subarray(0, stored * 3);
      out.rots = gauss.rots ? gauss.rots.subarray(0, stored * 4) : null;
      out.opacities = gauss.ops.subarray(0, stored);
      out.dc = gauss.dcs.subarray(0, stored * 3);
      if (gauss.sh1 && gauss.sh1.length >= stored * 9) out.sh1 = gauss.sh1.subarray(0, stored * 9);
    }
    return out;
  }

  function parsePLY(input) {
    var bytes = input instanceof Uint8Array ? input : new Uint8Array(input);

    // 定位 end_header（头部为纯 ASCII）
    var needle = 'end_header';
    var scanLimit = Math.min(bytes.length, 4 * 1024 * 1024);
    var idx = -1, i, j, ok;
    outer:
    for (i = 0; i <= scanLimit - needle.length; i++) {
      ok = true;
      for (j = 0; j < needle.length; j++) {
        if (bytes[i + j] !== needle.charCodeAt(j)) { ok = false; break; }
      }
      if (ok) { idx = i; break outer; }
    }
    if (idx < 0) throw new Error('不是有效的 PLY（未找到 end_header）');

    var dataStart = idx + needle.length;
    while (dataStart < bytes.length && (bytes[dataStart] === 10 || bytes[dataStart] === 13)) dataStart++;

    var decoder = new TextDecoder('utf-8');
    var header = decoder.decode(bytes.subarray(0, dataStart));
    var lines = header.split(/\r?\n/);
    var format = '';
    var elements = [];
    var cur = null;
    for (var li = 0; li < lines.length; li++) {
      var line = lines[li].trim();
      if (!line) continue;
      var parts = line.split(/\s+/);
      var key = parts[0].toLowerCase();
      if (li === 0) {
        if (key !== 'ply') throw new Error('不是有效的 PLY 文件');
        continue;
      }
      if (key === 'format') {
        format = (parts[1] || '').toLowerCase();
      } else if (key === 'element') {
        cur = { name: (parts[1] || '').toLowerCase(), count: parseInt(parts[2], 10) || 0, props: [] };
        elements.push(cur);
      } else if (key === 'property' && cur) {
        if ((parts[1] || '').toLowerCase() === 'list') {
          cur.props.push({ list: true, countType: parts[2], itemType: parts[3], name: (parts[4] || '').toLowerCase() });
        } else {
          cur.props.push({ list: false, type: parts[1], name: (parts[2] || '').toLowerCase() });
        }
      }
    }

    var vertexEl = null;
    for (var e = 0; e < elements.length; e++) {
      if (elements[e].name === 'vertex') { vertexEl = elements[e]; break; }
    }
    if (!vertexEl || !vertexEl.count) throw new Error('PLY 缺少顶点数据（element vertex）');

    if (format.indexOf('ascii') >= 0) return parseAscii(bytes, dataStart, elements, vertexEl);
    if (format.indexOf('binary_little_endian') >= 0) return parseBinary(bytes, dataStart, elements, vertexEl, true);
    if (format.indexOf('binary_big_endian') >= 0) return parseBinary(bytes, dataStart, elements, vertexEl, false);
    throw new Error('不支持的 PLY 格式：' + (format || '未知'));
  }

  function parseAscii(bytes, dataStart, elements, vertexEl) {
    var text = new TextDecoder('utf-8').decode(bytes.subarray(dataStart)).replace(/^\s+/, '');
    var tokens = text.split(/\s+/);
    var ti = 0;
    var limit = Math.min(vertexEl.count, MAX_POINTS);
    var pos = new Float32Array(limit * 3);
    var cIdx = colorIndices(vertexEl);
    var col = cIdx ? new Float32Array(limit * 3) : null;
    var gIdx = gaussianIndices(vertexEl);
    var scales = gIdx ? new Float32Array(limit * 3) : null;
    var ops = gIdx ? new Float32Array(limit) : null;
    var dcs = gIdx ? new Float32Array(limit * 3) : null;
    var rots = gIdx ? new Float32Array(limit * 4) : null;
    var sh1s = (gIdx && gIdx.sh1) ? new Float32Array(limit * 9) : null;
    var xi = -1, yi = -1, zi = -1;
    for (var pi = 0; pi < vertexEl.props.length; pi++) {
      var pn = vertexEl.props[pi].name;
      if (pn === 'x') xi = pi;
      else if (pn === 'y') yi = pi;
      else if (pn === 'z') zi = pi;
    }
    if (xi < 0 || yi < 0 || zi < 0) throw new Error('PLY 顶点缺少 x/y/z 属性');
    var stored = 0;

    for (var ei = 0; ei < elements.length; ei++) {
      var el = elements[ei];
      var hasList = false;
      for (var q = 0; q < el.props.length; q++) { if (el.props[q].list) { hasList = true; break; } }

      if (el === vertexEl) {
        var stride = el.props.length;
        for (var r = 0; r < el.count; r++) {
          if (hasList) {
            // 极少见：顶点含 list 属性时就地展开
            var tmp = {};
            for (var pp = 0; pp < el.props.length; pp++) {
              var pr = el.props[pp];
              if (pr.list) { var cnt = parseInt(tokens[ti++], 10) || 0; ti += cnt; }
              else { tmp[pp] = parseFloat(tokens[ti++]); }
            }
            if (stored < limit) {
              pos[stored * 3] = isFinite(tmp[xi]) ? tmp[xi] : 0;
              pos[stored * 3 + 1] = isFinite(tmp[yi]) ? tmp[yi] : 0;
              pos[stored * 3 + 2] = isFinite(tmp[zi]) ? tmp[zi] : 0;
              if (col) {
                col[stored * 3] = normColor(tmp[cIdx.r], vertexEl.props[cIdx.r].type);
                col[stored * 3 + 1] = normColor(tmp[cIdx.g], vertexEl.props[cIdx.g].type);
                col[stored * 3 + 2] = normColor(tmp[cIdx.b], vertexEl.props[cIdx.b].type);
              }
              if (gIdx) {
                scales[stored * 3] = parseFloat(tmp[gIdx.scale[0]]);
                scales[stored * 3 + 1] = parseFloat(tmp[gIdx.scale[1]]);
                scales[stored * 3 + 2] = parseFloat(tmp[gIdx.scale[2]]);
                ops[stored] = parseFloat(tmp[gIdx.opacity]);
                dcs[stored * 3] = parseFloat(tmp[gIdx.dc[0]]);
                dcs[stored * 3 + 1] = parseFloat(tmp[gIdx.dc[1]]);
                dcs[stored * 3 + 2] = parseFloat(tmp[gIdx.dc[2]]);
                rots[stored * 4] = parseFloat(tmp[gIdx.rot[0]]);
                rots[stored * 4 + 1] = parseFloat(tmp[gIdx.rot[1]]);
                rots[stored * 4 + 2] = parseFloat(tmp[gIdx.rot[2]]);
                rots[stored * 4 + 3] = parseFloat(tmp[gIdx.rot[3]]);
                if (sh1s) { for (var sk = 0; sk < 9; sk++) sh1s[stored * 9 + sk] = parseFloat(tmp[gIdx.sh1[sk]]) || 0; }
              }
              stored++;
            }
          } else {
            var base = ti;
            if (stored < limit) {
              var x = parseFloat(tokens[base + xi]);
              var y = parseFloat(tokens[base + yi]);
              var z = parseFloat(tokens[base + zi]);
              pos[stored * 3] = isFinite(x) ? x : 0;
              pos[stored * 3 + 1] = isFinite(y) ? y : 0;
              pos[stored * 3 + 2] = isFinite(z) ? z : 0;
              if (col) {
                col[stored * 3] = normColor(parseFloat(tokens[base + cIdx.r]), vertexEl.props[cIdx.r].type);
                col[stored * 3 + 1] = normColor(parseFloat(tokens[base + cIdx.g]), vertexEl.props[cIdx.g].type);
                col[stored * 3 + 2] = normColor(parseFloat(tokens[base + cIdx.b]), vertexEl.props[cIdx.b].type);
              }
              if (gIdx) {
                scales[stored * 3] = parseFloat(tokens[base + gIdx.scale[0]]);
                scales[stored * 3 + 1] = parseFloat(tokens[base + gIdx.scale[1]]);
                scales[stored * 3 + 2] = parseFloat(tokens[base + gIdx.scale[2]]);
                ops[stored] = parseFloat(tokens[base + gIdx.opacity]);
                dcs[stored * 3] = parseFloat(tokens[base + gIdx.dc[0]]);
                dcs[stored * 3 + 1] = parseFloat(tokens[base + gIdx.dc[1]]);
                dcs[stored * 3 + 2] = parseFloat(tokens[base + gIdx.dc[2]]);
                rots[stored * 4] = parseFloat(tokens[base + gIdx.rot[0]]);
                rots[stored * 4 + 1] = parseFloat(tokens[base + gIdx.rot[1]]);
                rots[stored * 4 + 2] = parseFloat(tokens[base + gIdx.rot[2]]);
                rots[stored * 4 + 3] = parseFloat(tokens[base + gIdx.rot[3]]);
                if (sh1s) { for (var sk = 0; sk < 9; sk++) sh1s[stored * 9 + sk] = parseFloat(tokens[base + gIdx.sh1[sk]]) || 0; }
              }
              stored++;
            }
            ti += stride;
          }
        }
      } else {
        // 跳过其它元素（face、edge 等）
        for (var s = 0; s < el.count; s++) {
          for (var sp = 0; sp < el.props.length; sp++) {
            var ep = el.props[sp];
            if (ep.list) { var c2 = parseInt(tokens[ti++], 10) || 0; ti += c2; }
            else ti++;
          }
        }
      }
    }

    return finalize(pos, col, stored, vertexEl.count, gIdx ? { scales: scales, ops: ops, dcs: dcs, rots: rots, sh1: sh1s } : null);
  }

  function parseBinary(bytes, dataStart, elements, vertexEl, le) {
    var dv = new DataView(bytes.buffer, bytes.byteOffset + dataStart, bytes.byteLength - dataStart);
    var off = 0;
    var limit = Math.min(vertexEl.count, MAX_POINTS);
    var pos = new Float32Array(limit * 3);
    var cIdx = colorIndices(vertexEl);
    var col = cIdx ? new Float32Array(limit * 3) : null;
    var gIdx = gaussianIndices(vertexEl);
    var scales = gIdx ? new Float32Array(limit * 3) : null;
    var ops = gIdx ? new Float32Array(limit) : null;
    var dcs = gIdx ? new Float32Array(limit * 3) : null;
    var rots = gIdx ? new Float32Array(limit * 4) : null;
    var sh1s = (gIdx && gIdx.sh1) ? new Float32Array(limit * 9) : null;
    var xi = -1, yi = -1, zi = -1, xType = '', yType = '', zType = '';
    for (var pi = 0; pi < vertexEl.props.length; pi++) {
      var pr = vertexEl.props[pi];
      if (pr.list) continue;
      if (pr.name === 'x') { xi = pi; xType = pr.type; }
      else if (pr.name === 'y') { yi = pi; yType = pr.type; }
      else if (pr.name === 'z') { zi = pi; zType = pr.type; }
    }
    if (xi < 0 || yi < 0 || zi < 0) throw new Error('PLY 顶点缺少 x/y/z 属性');
    var stored = 0;

    for (var ei = 0; ei < elements.length; ei++) {
      var el = elements[ei];
      var hasList = false;
      var rowSize = 0;
      for (var q = 0; q < el.props.length; q++) {
        if (el.props[q].list) { hasList = true; break; }
        rowSize += typeSize(el.props[q].type);
      }

      if (el === vertexEl) {
        if (hasList) {
          for (var r = 0; r < el.count; r++) {
            var val = {};
            for (var pp = 0; pp < el.props.length; pp++) {
              var p2 = el.props[pp];
              if (p2.list) {
                var cnt = readBinary(dv, off, p2.countType, le);
                off += typeSize(p2.countType) + Math.max(0, cnt) * typeSize(p2.itemType);
              } else {
                val[pp] = readBinary(dv, off, p2.type, le);
                off += typeSize(p2.type);
              }
            }
            if (stored < limit) {
              pos[stored * 3] = val[xi] || 0;
              pos[stored * 3 + 1] = val[yi] || 0;
              pos[stored * 3 + 2] = val[zi] || 0;
              if (col) {
                col[stored * 3] = normColor(val[cIdx.r], vertexEl.props[cIdx.r].type);
                col[stored * 3 + 1] = normColor(val[cIdx.g], vertexEl.props[cIdx.g].type);
                col[stored * 3 + 2] = normColor(val[cIdx.b], vertexEl.props[cIdx.b].type);
              }
              if (gIdx) {
                scales[stored * 3] = val[gIdx.scale[0]] || 0;
                scales[stored * 3 + 1] = val[gIdx.scale[1]] || 0;
                scales[stored * 3 + 2] = val[gIdx.scale[2]] || 0;
                ops[stored] = val[gIdx.opacity] || 0;
                dcs[stored * 3] = val[gIdx.dc[0]] || 0;
                dcs[stored * 3 + 1] = val[gIdx.dc[1]] || 0;
                dcs[stored * 3 + 2] = val[gIdx.dc[2]] || 0;
                rots[stored * 4] = val[gIdx.rot[0]] || 0;
                rots[stored * 4 + 1] = val[gIdx.rot[1]] || 0;
                rots[stored * 4 + 2] = val[gIdx.rot[2]] || 0;
                rots[stored * 4 + 3] = val[gIdx.rot[3]] || 0;
                if (sh1s) { for (var sk = 0; sk < 9; sk++) sh1s[stored * 9 + sk] = val[gIdx.sh1[sk]] || 0; }
              }
              stored++;
            }
          }
        } else {
          // 预计算各属性在行内的字节偏移
          var offs = new Array(el.props.length);
          var acc = 0;
          for (var oi = 0; oi < el.props.length; oi++) { offs[oi] = acc; acc += typeSize(el.props[oi].type); }
          var xo = offs[xi], yo = offs[yi], zo = offs[zi];
          var gOff0 = -1, gOff1 = -1, gOff2 = -1, gOffO = -1, gOffD0 = -1, gOffD1 = -1, gOffD2 = -1;
          var gOffR0 = -1, gOffR1 = -1, gOffR2 = -1, gOffR3 = -1;
          var gOffSh = null;
          if (gIdx && gIdx.sh1) { gOffSh = new Array(9); for (var shk = 0; shk < 9; shk++) gOffSh[shk] = offs[gIdx.sh1[shk]]; }
          if (gIdx) {
            gOff0 = offs[gIdx.scale[0]]; gOff1 = offs[gIdx.scale[1]]; gOff2 = offs[gIdx.scale[2]];
            gOffO = offs[gIdx.opacity];
            gOffD0 = offs[gIdx.dc[0]]; gOffD1 = offs[gIdx.dc[1]]; gOffD2 = offs[gIdx.dc[2]];
            gOffR0 = offs[gIdx.rot[0]]; gOffR1 = offs[gIdx.rot[1]]; gOffR2 = offs[gIdx.rot[2]]; gOffR3 = offs[gIdx.rot[3]];
          }
          for (var rr = 0; rr < el.count; rr++) {
            if (stored < limit) {
              var b0 = off;
              pos[stored * 3] = readBinary(dv, b0 + xo, xType, le);
              pos[stored * 3 + 1] = readBinary(dv, b0 + yo, yType, le);
              pos[stored * 3 + 2] = readBinary(dv, b0 + zo, zType, le);
              if (col) {
                col[stored * 3] = normColor(readBinary(dv, b0 + offs[cIdx.r], vertexEl.props[cIdx.r].type, le), vertexEl.props[cIdx.r].type);
                col[stored * 3 + 1] = normColor(readBinary(dv, b0 + offs[cIdx.g], vertexEl.props[cIdx.g].type, le), vertexEl.props[cIdx.g].type);
                col[stored * 3 + 2] = normColor(readBinary(dv, b0 + offs[cIdx.b], vertexEl.props[cIdx.b].type, le), vertexEl.props[cIdx.b].type);
              }
              if (gIdx) {
                scales[stored * 3] = readBinary(dv, b0 + gOff0, vertexEl.props[gIdx.scale[0]].type, le);
                scales[stored * 3 + 1] = readBinary(dv, b0 + gOff1, vertexEl.props[gIdx.scale[1]].type, le);
                scales[stored * 3 + 2] = readBinary(dv, b0 + gOff2, vertexEl.props[gIdx.scale[2]].type, le);
                ops[stored] = readBinary(dv, b0 + gOffO, vertexEl.props[gIdx.opacity].type, le);
                dcs[stored * 3] = readBinary(dv, b0 + gOffD0, vertexEl.props[gIdx.dc[0]].type, le);
                dcs[stored * 3 + 1] = readBinary(dv, b0 + gOffD1, vertexEl.props[gIdx.dc[1]].type, le);
                dcs[stored * 3 + 2] = readBinary(dv, b0 + gOffD2, vertexEl.props[gIdx.dc[2]].type, le);
                rots[stored * 4] = readBinary(dv, b0 + gOffR0, vertexEl.props[gIdx.rot[0]].type, le);
                rots[stored * 4 + 1] = readBinary(dv, b0 + gOffR1, vertexEl.props[gIdx.rot[1]].type, le);
                rots[stored * 4 + 2] = readBinary(dv, b0 + gOffR2, vertexEl.props[gIdx.rot[2]].type, le);
                rots[stored * 4 + 3] = readBinary(dv, b0 + gOffR3, vertexEl.props[gIdx.rot[3]].type, le);
                if (sh1s) { for (var sk2 = 0; sk2 < 9; sk2++) sh1s[stored * 9 + sk2] = readBinary(dv, b0 + gOffSh[sk2], vertexEl.props[gIdx.sh1[sk2]].type, le); }
              }
              stored++;
            }
            off += rowSize;
          }
        }
      } else {
        if (!hasList) {
          off += rowSize * el.count;
        } else {
          for (var s = 0; s < el.count; s++) {
            for (var sp = 0; sp < el.props.length; sp++) {
              var ep = el.props[sp];
              if (ep.list) {
                var cc = readBinary(dv, off, ep.countType, le);
                off += typeSize(ep.countType) + Math.max(0, cc) * typeSize(ep.itemType);
              } else {
                off += typeSize(ep.type);
              }
            }
          }
        }
      }
    }

    return finalize(pos, col, stored, vertexEl.count, gIdx ? { scales: scales, ops: ops, dcs: dcs, rots: rots, sh1: sh1s } : null);
  }

  /* ---------------- 模型构建 ---------------- */

  // 等间隔抽稀：返回 count 个点中最多 max 个的下标（严格递增、不越界）。
  // count <= max 时返回全部下标；count 为 0 时返回空数组。
  function sampleIndices(count, max) {
    count = Math.floor(count) || 0;
    max = Math.floor(max) || 0;
    var out;
    if (count <= 0 || max <= 0) return new Uint32Array(0);
    var i;
    if (count <= max) {
      out = new Uint32Array(count);
      for (i = 0; i < count; i++) out[i] = i;
      return out;
    }
    out = new Uint32Array(max);
    for (i = 0; i < max; i++) {
      var idx = Math.floor(i * count / max);
      if (idx >= count) idx = count - 1; // 浮点误差兜底
      if (idx < 0) idx = 0;
      out[i] = idx;
    }
    return out;
  }
  /* 鲁棒包围盒：抽样后取 2%–98% 分位，避免远端背景点把真实场景压成小球 */
  function robustBounds(pos, n) {
    var step = Math.max(1, Math.floor(n / 40000));
    var xs = [], ys = [], zs = [];
    for (var i = 0; i < n; i += step) {
      xs.push(pos[i * 3]);
      ys.push(pos[i * 3 + 1]);
      zs.push(pos[i * 3 + 2]);
    }
    if (!xs.length) return { minX: 0, maxX: 0, minY: 0, maxY: 0, minZ: 0, maxZ: 0, empty: true };
    xs.sort(function (a, b) { return a - b; });
    ys.sort(function (a, b) { return a - b; });
    zs.sort(function (a, b) { return a - b; });
    function q(arr, p) {
      var k = Math.round(p * (arr.length - 1));
      return arr[Math.min(arr.length - 1, Math.max(0, k))];
    }
    // 3DGS 导出常带 ±100 级离群背景点（约 4%）；用 5%-95% 分位 + 3% 余量锁定真实房间包络
    function iqrRange(arr) {
      var lo = q(arr, 0.05), hi = q(arr, 0.95);
      var pad = Math.max(1e-9, (hi - lo) * 0.03);
      lo -= pad; hi += pad;
      if (lo < arr[0]) lo = arr[0];
      if (hi > arr[arr.length - 1]) hi = arr[arr.length - 1];
      return [lo, hi];
    }
    var rx = iqrRange(xs), ry = iqrRange(ys), rz = iqrRange(zs);
    return {
      minX: rx[0], maxX: rx[1],
      minY: ry[0], maxY: ry[1],
      minZ: rz[0], maxZ: rz[1],
      empty: false
    };
  }

  function buildModel(parsed) {
    var n = parsed.count;
    var total = parsed.total || n;
    var rb = robustBounds(parsed.positions, n);
    if (rb.empty || !(rb.maxX > rb.minX) || !(rb.maxY > rb.minY) || !(rb.maxZ > rb.minZ)) {
      rb = parsed.bbox; // 退化时回退全包围盒
      rb = { minX: rb.minX, maxX: rb.maxX, minY: rb.minY, maxY: rb.maxY, minZ: rb.minZ, maxZ: rb.maxZ };
    }
    var cx = (rb.minX + rb.maxX) / 2;
    var cy = (rb.minY + rb.maxY) / 2;
    var cz = (rb.minZ + rb.maxZ) / 2;
    var dx = Math.max(1e-6, rb.maxX - rb.minX);
    var dy = Math.max(1e-6, rb.maxY - rb.minY);
    var dz = Math.max(1e-6, rb.maxZ - rb.minZ);
    var maxExtent = Math.max(dx, dy, dz) || 1;
    var scale = 1 / maxExtent;
    // 允许保留的原始范围（鲁棒包围盒的 1.5 倍），超出视为背景/离群
    var limX = dx * 0.95, limY = dy * 0.95, limZ = dz * 0.95;
    var tune = (typeof window !== 'undefined' && window.__XZ_GS) ? window.__XZ_GS : {};
    try { console.log('[gs] tune', JSON.stringify(tune)); } catch (e) {}
    var opMin = (tune.opacityMin !== undefined) ? tune.opacityMin : 0.05;
    var sigmaCap = (tune.sigmaCap !== undefined) ? tune.sigmaCap : 0.03;
    var scaleFrac = (tune.scaleFrac !== undefined) ? tune.scaleFrac : 0.02;
    var iso = !!tune.isotropic;
    var maxRadiusWorld = maxExtent * scaleFrac;   // 超大高斯（天空/背景）直接剔除

    // 渲染抽稀：最多 MAX_RENDER_POINTS 点，超出则等间隔采样
    var tuneCap = (typeof window !== 'undefined' && window.__XZ_GS && window.__XZ_GS.maxPoints) ? window.__XZ_GS.maxPoints : 0;
    var tierCap = (TIERS[tier] && TIERS[tier].maxPts) || EWA_MAX_POINTS;
    var ewaCap = tuneCap > 0 ? Math.min(tuneCap, MAX_RENDER_POINTS) : Math.min(MAX_RENDER_POINTS, tierCap);
    var cap = (parsed.rots && parsed.gaussian) ? ewaCap : MAX_RENDER_POINTS;
    var renderCount = Math.min(n, cap);
    var idx = (renderCount < n) ? sampleIndices(n, cap) : null;
    var srcPos = parsed.positions;
    var srcCol = parsed.colors;
    var gaussian = !!parsed.gaussian && !!parsed.dc && !!parsed.scales && !!parsed.opacities;

    var positions = new Float32Array(renderCount * 3);
    var colors = new Float32Array(renderCount * 3);
    var sizeOp = gaussian ? new Float32Array(renderCount * 2) : null;
    var ewa = (gaussian && parsed.rots) ? {
      positions: new Float32Array(renderCount * 3),
      covs: new Float32Array(renderCount * 6),
      colors: new Float32Array(renderCount * 3),
      alphas: new Float32Array(renderCount),
      sh1: parsed.sh1 ? new Float32Array(renderCount * 9) : null
    } : null;
    var kept = 0, dropped = 0;
    for (var i = 0; i < renderCount; i++) {
      var src = (idx ? idx[i] : i);
      var s = src * 3;
      var wx = srcPos[s], wy = srcPos[s + 1], wz = srcPos[s + 2];
      if (Math.abs(wx - cx) > limX || Math.abs(wy - cy) > limY || Math.abs(wz - cz) > limZ) {
        dropped++;
        continue;
      }
      var o = 1;
      var lx = Math.exp(parsed.scales ? parsed.scales[s] : 0) * scale;
      var ly = Math.exp(parsed.scales ? parsed.scales[s + 1] : 0) * scale;
      var lz = Math.exp(parsed.scales ? parsed.scales[s + 2] : 0) * scale;
      if (gaussian) {
        o = 1 / (1 + Math.exp(-parsed.opacities[src]));
        if (!isFinite(o)) o = 1;
        if (o < opMin) { dropped++; continue; }           // 近透明高斯
        var maxSig = Math.max(lx, ly, lz) / scale;        // 原始单位下的最大半径
        if (!isFinite(maxSig) || maxSig <= 0) maxSig = 1e-4 * maxExtent;
        if (maxSig > maxRadiusWorld) { dropped++; continue; } // 超大背景高斯
        // 只保留极端保护（极小值），不按轴截断，避免高斯形状失真
        if (lx < 0.00008) lx = 0.00008;
        if (ly < 0.00008) ly = 0.00008;
        if (lz < 0.00008) lz = 0.00008;
      }
      var nx = (wx - cx) * scale, ny = (wy - cy) * scale, nz = (wz - cz) * scale;
      positions[kept * 3] = nx;
      positions[kept * 3 + 1] = ny;
      positions[kept * 3 + 2] = nz;
      if (gaussian) {
        // SH 直流项 → 颜色：clamp(0.5 + C0 * f_dc)
        var r0 = 0.5 + SH_C0 * parsed.dc[s];
        var g0 = 0.5 + SH_C0 * parsed.dc[s + 1];
        var b0 = 0.5 + SH_C0 * parsed.dc[s + 2];
        r0 = r0 < 0 ? 0 : (r0 > 1 ? 1 : r0);
        g0 = g0 < 0 ? 0 : (g0 > 1 ? 1 : g0);
        b0 = b0 < 0 ? 0 : (b0 > 1 ? 1 : b0);
        colors[kept * 3] = r0;
        colors[kept * 3 + 1] = g0;
        colors[kept * 3 + 2] = b0;
        var radius = Math.max(lx, ly, lz);
        sizeOp[kept * 2] = radius;
        sizeOp[kept * 2 + 1] = o;
        if (ewa) {
          // 旋转四元数（w,x,y,z）→ 3D 协方差 Σ = R S² Rᵀ（归一化单位）
          var qw = parsed.rots[src * 4], qx = parsed.rots[src * 4 + 1];
          var qy = parsed.rots[src * 4 + 2], qz = parsed.rots[src * 4 + 3];
          var c00 = 1, c01 = 0, c02 = 0, c10 = 0, c11 = 1, c12 = 0, c20 = 0, c21 = 0, c22 = 1;
          if (!iso) {
            var ql = Math.sqrt(qw * qw + qx * qx + qy * qy + qz * qz) || 1;
            qw /= ql; qx /= ql; qy /= ql; qz /= ql;
            c00 = 1 - 2 * (qy * qy + qz * qz); c01 = 2 * (qx * qy - qw * qz); c02 = 2 * (qx * qz + qw * qy);
            c10 = 2 * (qx * qy + qw * qz); c11 = 1 - 2 * (qx * qx + qz * qz); c12 = 2 * (qy * qz - qw * qx);
            c20 = 2 * (qx * qz - qw * qy); c21 = 2 * (qy * qz + qw * qx); c22 = 1 - 2 * (qx * qx + qy * qy);
          }
          var m00 = c00 * lx, m01 = c01 * ly, m02 = c02 * lz;
          var m10 = c10 * lx, m11 = c11 * ly, m12 = c12 * lz;
          var m20 = c20 * lx, m21 = c21 * ly, m22 = c22 * lz;
          var e = kept * 6;
          ewa.covs[e] = m00 * m00 + m01 * m01 + m02 * m02;
          ewa.covs[e + 1] = m00 * m10 + m01 * m11 + m02 * m12;
          ewa.covs[e + 2] = m00 * m20 + m01 * m21 + m02 * m22;
          ewa.covs[e + 3] = m10 * m10 + m11 * m11 + m12 * m12;
          ewa.covs[e + 4] = m10 * m20 + m11 * m21 + m12 * m22;
          ewa.covs[e + 5] = m20 * m20 + m21 * m21 + m22 * m22;
          ewa.positions[kept * 3] = nx;
          ewa.positions[kept * 3 + 1] = ny;
          ewa.positions[kept * 3 + 2] = nz;
          ewa.colors[kept * 3] = r0;
          ewa.colors[kept * 3 + 1] = g0;
          ewa.colors[kept * 3 + 2] = b0;
          ewa.alphas[kept] = o;
          if (ewa.sh1 && parsed.sh1) {
            var sb0 = src * 9, db0 = kept * 9;
            for (var sk = 0; sk < 9; sk++) {
              var sv = parsed.sh1[sb0 + sk];
              ewa.sh1[db0 + sk] = isFinite(sv) ? sv : 0;
            }
          }
        }
      } else if (srcCol) {
        colors[kept * 3] = srcCol[s];
        colors[kept * 3 + 1] = srcCol[s + 1];
        colors[kept * 3 + 2] = srcCol[s + 2];
      } else {
        colors[kept * 3] = FIXED_COLOR[0];
        colors[kept * 3 + 1] = FIXED_COLOR[1];
        colors[kept * 3 + 2] = FIXED_COLOR[2];
      }
      kept++;
    }
    if (kept < 3) throw new Error('过滤离群背景后可用点不足（可能有异常数据）');

    model = {
      count: kept,
      total: total,
      positions: positions.subarray(0, kept * 3),
      colors: colors.subarray(0, kept * 3),
      gaussian: gaussian,
      sizeOp: gaussian ? sizeOp.subarray(0, kept * 2) : null,
      dims: { x: dx * scale, y: dy * scale, z: dz * scale },
      world: { x: dx, y: dy, z: dz },  // 鲁棒原始尺度，供自动制图计算比例尺与面积
      unitMeters: maxExtent,           // 1 个归一化场景单位对应的真实世界单位（原模型单位）
      maxExtent: maxExtent,
      centerRaw: { x: cx, y: cy, z: cz }
    };
    if (ewa && kept > 0) {
      model.gs = {
        count: kept,
        positions: ewa.positions.subarray(0, kept * 3),
        covs: ewa.covs.subarray(0, kept * 6),
        colors: ewa.colors.subarray(0, kept * 3),
        alphas: ewa.alphas.subarray(0, kept),
        sh1: ewa.sh1 ? ewa.sh1.subarray(0, kept * 9) : null,
        hasSH1: !!(ewa.sh1 && parsed.sh1),
        order: new Uint32Array(kept),
        depths: new Float32Array(kept),
        inst: new Float32Array(kept * 22),
        lastSort: 0,
        orderKey: ''
      };
      for (var oi = 0; oi < kept; oi++) model.gs.order[oi] = oi;
      fillInstances(model.gs);
    }
    pointCount = kept;
    yaw = 0.6; pitch = -0.45; dist = 1.9;
    annDirty = true;
    dirty = true;
    spacingCache = null;
    try { renderMeasureList(); } catch (e0) {}

    uploadModel();
    var head = (gaussian && model.gs && splatProg) ? '3DGS 高清泼溅'
      : (gaussian ? '高斯点云（简化渲染）' : '点云渲染');
    var exs = [dx, dy, dz];
    var L = Math.max(exs[0], exs[2]), W = Math.min(exs[0], exs[2]), H = exs[1];
    var dimTxt = '';
    if (L >= 1.5 && L <= 600) {
      dimTxt = ' · 尺寸约 ' + L.toFixed(2) + '×' + W.toFixed(2) + '×' + H.toFixed(2) + ' m（点云包络）';
    }
    setHint(head + ' · ' + total.toLocaleString() + ' 点（渲染 ' + kept.toLocaleString() +
      (dropped > 0 ? '，已过滤离群背景 ' + dropped.toLocaleString() : '') +
      '）' + dimTxt + ' · ' + DEFAULT_HINT);
  }

  /* 按排序索引填充实例数据：pos3 + cov6 + color3 + alpha1 + shR3 + shG3 + shB3 = 22 floats */
  function fillInstances(gs) {
    var inst = gs.inst, P = gs.positions, C = gs.covs, K = gs.colors, A = gs.alphas, order = gs.order;
    var S1 = gs.sh1, useSH = !!(S1 && gs.hasSH1);
    for (var k = 0; k < gs.count; k++) {
      var i = order[k];
      var o = k * 22, p = i * 3, c = i * 6;
      inst[o] = P[p]; inst[o + 1] = P[p + 1]; inst[o + 2] = P[p + 2];
      inst[o + 3] = C[c]; inst[o + 4] = C[c + 1]; inst[o + 5] = C[c + 2];
      inst[o + 6] = C[c + 3]; inst[o + 7] = C[c + 4]; inst[o + 8] = C[c + 5];
      inst[o + 9] = K[p]; inst[o + 10] = K[p + 1]; inst[o + 11] = K[p + 2];
      inst[o + 12] = A[i];
      if (useSH) {
        var s = i * 9;
        inst[o + 13] = S1[s];     inst[o + 14] = S1[s + 1]; inst[o + 15] = S1[s + 2];
        inst[o + 16] = S1[s + 3]; inst[o + 17] = S1[s + 4]; inst[o + 18] = S1[s + 5];
        inst[o + 19] = S1[s + 6]; inst[o + 20] = S1[s + 7]; inst[o + 21] = S1[s + 8];
      } else {
        inst[o + 13] = 0; inst[o + 14] = 0; inst[o + 15] = 0;
        inst[o + 16] = 0; inst[o + 17] = 0; inst[o + 18] = 0;
        inst[o + 19] = 0; inst[o + 20] = 0; inst[o + 21] = 0;
      }
    }
  }

  function uploadModel() {
    if (!gl || !model) return;
    gl.bindBuffer(gl.ARRAY_BUFFER, posBuf);
    gl.bufferData(gl.ARRAY_BUFFER, model.positions, gl.STATIC_DRAW);
    gl.bindBuffer(gl.ARRAY_BUFFER, colBuf);
    gl.bufferData(gl.ARRAY_BUFFER, model.colors, gl.STATIC_DRAW);
    if (model.gaussian && model.sizeOp && sizeOpBuf) {
      gl.bindBuffer(gl.ARRAY_BUFFER, sizeOpBuf);
      gl.bufferData(gl.ARRAY_BUFFER, model.sizeOp, gl.STATIC_DRAW);
    }
  }

  /* 构建附加模型（多扫描对齐用）：与主模型相同的归一化/离群过滤逻辑，
   * 但不改动全局 model 与主缓冲，返回独立点云对象。 */
  function buildExtraCloud(parsed) {
    var n = parsed.count;
    var rb = robustBounds(parsed.positions, n);
    if (rb.empty || !(rb.maxX > rb.minX) || !(rb.maxY > rb.minY) || !(rb.maxZ > rb.minZ)) {
      var bb = parsed.bbox;
      rb = { minX: bb.minX, maxX: bb.maxX, minY: bb.minY, maxY: bb.maxY, minZ: bb.minZ, maxZ: bb.maxZ };
    }
    var cx = (rb.minX + rb.maxX) / 2, cy = (rb.minY + rb.maxY) / 2, cz = (rb.minZ + rb.maxZ) / 2;
    var dx = Math.max(1e-6, rb.maxX - rb.minX);
    var dy = Math.max(1e-6, rb.maxY - rb.minY);
    var dz = Math.max(1e-6, rb.maxZ - rb.minZ);
    var maxExtent = Math.max(dx, dy, dz) || 1;
    var scale = 1 / maxExtent;
    var limX = dx * 0.95, limY = dy * 0.95, limZ = dz * 0.95;
    var tune = (typeof window !== 'undefined' && window.__XZ_GS) ? window.__XZ_GS : {};
    var opMin = (tune.opacityMin !== undefined) ? tune.opacityMin : 0.05;
    var sigmaCap = (tune.sigmaCap !== undefined) ? tune.sigmaCap : 0.03;
    var scaleFrac = (tune.scaleFrac !== undefined) ? tune.scaleFrac : 0.02;
    var maxRadiusWorld = maxExtent * scaleFrac;
    var gaussian = !!parsed.gaussian && !!parsed.dc && !!parsed.scales && !!parsed.opacities;
    var cap = Math.min(MAX_RENDER_POINTS, 180000);
    var renderCount = Math.min(n, cap);
    var idx = (renderCount < n) ? sampleIndices(n, cap) : null;
    var srcPos = parsed.positions, srcCol = parsed.colors;
    var positions = new Float32Array(renderCount * 3);
    var colors = new Float32Array(renderCount * 3);
    var sizeOp = gaussian ? new Float32Array(renderCount * 2) : null;
    var kept = 0;
    for (var i = 0; i < renderCount; i++) {
      var src = (idx ? idx[i] : i);
      var s = src * 3;
      var wx = srcPos[s], wy = srcPos[s + 1], wz = srcPos[s + 2];
      if (Math.abs(wx - cx) > limX || Math.abs(wy - cy) > limY || Math.abs(wz - cz) > limZ) continue;
      var o = 1, lx = 1, ly = 1, lz = 1;
      var r0 = FIXED_COLOR[0], g0 = FIXED_COLOR[1], b0 = FIXED_COLOR[2];
      if (gaussian) {
        var opv = parsed.opacities[src];
        o = 1 / (1 + Math.exp(-opv));
        if (!isFinite(o)) o = 1;
        if (o < opMin) continue;
        lx = Math.exp(parsed.scales[s]) * scale;
        ly = Math.exp(parsed.scales[s + 1]) * scale;
        lz = Math.exp(parsed.scales[s + 2]) * scale;
        var maxSig = Math.max(lx, ly, lz) / scale;
        if (!isFinite(maxSig) || maxSig <= 0) maxSig = 1e-4 * maxExtent;
        if (maxSig > maxRadiusWorld) continue;
        if (lx < 0.00008) lx = 0.00008;
        if (ly < 0.00008) ly = 0.00008;
        if (lz < 0.00008) lz = 0.00008;
        r0 = 0.5 + SH_C0 * parsed.dc[s]; g0 = 0.5 + SH_C0 * parsed.dc[s + 1]; b0 = 0.5 + SH_C0 * parsed.dc[s + 2];
        r0 = r0 < 0 ? 0 : (r0 > 1 ? 1 : r0);
        g0 = g0 < 0 ? 0 : (g0 > 1 ? 1 : g0);
        b0 = b0 < 0 ? 0 : (b0 > 1 ? 1 : b0);
      } else if (srcCol) {
        r0 = srcCol[s]; g0 = srcCol[s + 1]; b0 = srcCol[s + 2];
      }
      positions[kept * 3] = (wx - cx) * scale;
      positions[kept * 3 + 1] = (wy - cy) * scale;
      positions[kept * 3 + 2] = (wz - cz) * scale;
      colors[kept * 3] = r0; colors[kept * 3 + 1] = g0; colors[kept * 3 + 2] = b0;
      if (gaussian) {
        sizeOp[kept * 2] = Math.max(lx, ly, lz);
        sizeOp[kept * 2 + 1] = o;
      }
      kept++;
    }
    if (kept < 1) throw new Error('附加模型过滤后没有可用点');
    return {
      count: kept,
      total: parsed.total || n,
      positions: positions.subarray(0, kept * 3),
      colors: colors.subarray(0, kept * 3),
      gaussian: gaussian,
      sizeOp: gaussian ? sizeOp.subarray(0, kept * 2) : null,
      dims: { x: dx * scale, y: dy * scale, z: dz * scale },
      world: { x: dx, y: dy, z: dz },
      unitMeters: maxExtent,
      maxExtent: maxExtent
    };
  }

  /* ---------------- 标注 ---------------- */
  var annLoadSeq = 0;
  function loadAnnotations() {
    var listEl = $('s3AnnList');
    if (!listEl) return;
    var seq = ++annLoadSeq;
    api('/scene/annotations?case_id=' + encodeURIComponent(caseId)).then(function (d) {
      if (seq !== annLoadSeq) return; /* 切换案件/重复刷新时丢弃过期响应 */
      annotations = Array.isArray(d.annotations) ? d.annotations : [];
      selectedAnn = -1;
      poiPick = -1;
      populateAnnFilter();
      syncMeasurementsFromAnnotations();
      renderAnnList();
      updatePoiInfo();
      annDirty = true;
      dirty = true;
    }).catch(function (e) {
      if (seq !== annLoadSeq) return;
      annotations = [];
      selectedAnn = -1;
      poiPick = -1;
      listEl.innerHTML = '';
      var em = document.createElement('div');
      em.className = 's3-empty';
      em.textContent = '标注加载失败：' + (e && e.message ? e.message : e);
      listEl.appendChild(em);
      updatePoiInfo();
      annDirty = true;
    });
  }

  function renderAnnList() {
    var listEl = $('s3AnnList');
    var countEl = $('s3AnnCount');
    if (!listEl) return;
    listEl.innerHTML = '';
    var shown = [];
    for (var fi = 0; fi < annotations.length; fi++) {
      if (!annFilterKind || String(annotations[fi].kind || '其他') === annFilterKind) shown.push(fi);
    }
    if (countEl) {
      countEl.textContent = annotations.length
        ? ('共 ' + annotations.length + ' 条' + (annFilterKind ? ' · 筛选 ' + shown.length : ''))
        : '';
    }
    if (!shown.length) {
      var em = document.createElement('div');
      em.className = 's3-empty';
      em.textContent = annotations.length ? '当前类型筛选下暂无标注' : '暂无标注，可在下方添加';
      listEl.appendChild(em);
      updatePoiInfo();
      return;
    }
    shown.forEach(function (i) {
      var a = annotations[i];
      var item = document.createElement('div');
      item.className = 's3-ann' + (i === selectedAnn ? ' active' : '');
      var head = document.createElement('div');
      head.style.cssText = 'display:flex;align-items:center;gap:6px';
      var dot = document.createElement('span');
      var ac = annKindColor(a.kind);
      dot.style.cssText = 'width:8px;height:8px;border-radius:50%;flex:none;background:rgb(' +
        Math.round(ac[0] * 255) + ',' + Math.round(ac[1] * 255) + ',' + Math.round(ac[2] * 255) + ')';
      var poi = document.createElement('span');
      poi.textContent = 'P' + (i + 1);
      poi.style.cssText = 'flex:none;font-weight:700;font-size:10.5px;color:#4a53c0;background:rgba(124,92,255,.12);' +
        'border:1px solid rgba(124,92,255,.25);border-radius:6px;padding:1px 5px';
      var k = document.createElement('div');
      k.className = 'k';
      k.style.cssText = 'margin:0;flex:1';
      k.textContent = annKindLabel(a.kind);
      head.appendChild(dot);
      head.appendChild(poi);
      head.appendChild(k);
      var b = document.createElement('b');
      b.textContent = a.label || '未命名';
      item.appendChild(head);
      item.appendChild(b);
      if (a.evidence_id) {
        var ev = document.createElement('div');
        ev.className = 'n';
        ev.textContent = '关联物证：' + a.evidence_id;
        item.appendChild(ev);
      }
      if (a.note) {
        var n = document.createElement('div');
        n.className = 'n';
        n.textContent = a.note;
        item.appendChild(n);
      }
      if (i === selectedAnn) {
        var d = document.createElement('div');
        d.className = 'k';
        d.style.cssText = 'margin-top:2px;color:#5b677f;white-space:pre-wrap';
        var meta = parseAnnMetadata(a);
        var extra = '';
        if (meta && String(a.kind || '').toLowerCase() === 'measurement' && meta.value !== undefined) {
          extra = ' · 量测值：' + formatMeasureValue({ type: meta.type || 'distance', value: Number(meta.value), unit: meta.unit });
        }
        d.textContent = '信息：POI P' + (i + 1) + ' · 类别 ' + annKindLabel(a.kind) +
          ' · 位置 ' + (Number(a.x) * 100).toFixed(1) + '%,' + (Number(a.y) * 100).toFixed(1) + '%' +
          ' · 关联物证 ' + (a.evidence_id || '—') +
          (a.note ? ' · 备注：' + a.note : '') + extra;
        item.appendChild(d);
      }
      item.onclick = function () {
        selectedAnn = (selectedAnn === i) ? -1 : i;
        poiPick = selectedAnn;
        renderAnnList();
        updatePoiInfo();
        dirty = true;
      };
      listEl.appendChild(item);
    });
    updatePoiInfo();
  }

  function annToModel(a) {
    var x = Number(a.x), y = Number(a.y), z = Number(a.z);
    if (!isFinite(x)) x = 0.5;
    if (!isFinite(y)) y = 0.5;
    if (!isFinite(z)) z = 0.5;
    return [
      (x - 0.5) * model.dims.x,
      (0.5 - y) * model.dims.y,
      (z - 0.5) * model.dims.z
    ];
  }

  function ensureAnnBuffers() {
    if (!gl) return;
    if (!annDirty) { annMarkerCount = annotations.length; return; }
    var n = annotations.length;
    annMarkerCount = n;
    var posArr = new Float32Array(Math.max(3, n * 3));
    var colArr = new Float32Array(Math.max(3, n * 3));
    for (var i = 0; i < n; i++) {
      var v = model ? annToModel(annotations[i]) : [0, 0, 0];
      posArr[i * 3] = v[0]; posArr[i * 3 + 1] = v[1]; posArr[i * 3 + 2] = v[2];
      var ac = annKindColor(annotations[i].kind);
      colArr[i * 3] = ac[0]; colArr[i * 3 + 1] = ac[1]; colArr[i * 3 + 2] = ac[2];
    }
    gl.bindBuffer(gl.ARRAY_BUFFER, annPosBuf);
    gl.bufferData(gl.ARRAY_BUFFER, posArr, gl.DYNAMIC_DRAW);
    gl.bindBuffer(gl.ARRAY_BUFFER, annColBuf);
    gl.bufferData(gl.ARRAY_BUFFER, colArr, gl.DYNAMIC_DRAW);
    annDirty = false;
  }

  function clearPick() {
    pick = null;
    var p = $('s3Pick');
    if (p) p.textContent = '画面坐标：未选择';
    var cross = $('s3Cross');
    if (cross) cross.classList.remove('show');
  }

  function recordPick(e) {
    if (!canvas) return;
    var rect = canvas.getBoundingClientRect();
    if (rect.width <= 0 || rect.height <= 0) return;
    var nx = (e.clientX - rect.left) / rect.width;
    var ny = (e.clientY - rect.top) / rect.height;
    if (nx < 0 || nx > 1 || ny < 0 || ny > 1) return;
    pick = { x: Math.round(nx * 10000) / 10000, y: Math.round(ny * 10000) / 10000 };
    var p = $('s3Pick');
    if (p) p.textContent = '画面坐标：x=' + pick.x.toFixed(3) + '，y=' + pick.y.toFixed(3);
    var cross = $('s3Cross');
    if (cross) {
      cross.style.left = (nx * 100) + '%';
      cross.style.top = (ny * 100) + '%';
      cross.classList.add('show');
    }
  }

  function saveAnnotation() {
    if (!caseId) { status('请先选择案件', true); return; }
    var label = (($('s3Label') || {}).value || '').trim();
    if (!label) { status('请填写标签', true); return; }
    if (!pick) { status('请先在画面上点击定位', true); return; }
    var kindRaw = (($('s3Kind') || {}).value || '').trim();
    var kind = annKindNormalize(kindRaw || '证物');
    var note = (($('s3Note') || {}).value || '').trim();
    var body = {
      case_id: caseId,
      kind: kind,
      label: label,
      x: pick.x,
      y: pick.y,
      z: 0.5,
      note: note
    };
    var btn = $('s3Save');
    if (btn) { btn.disabled = true; }
    status('正在保存标注…');
    api('/scene/annotation', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body)
    }).then(function (d) {
      if (d && d.ok === false) throw new Error(d.error || d.message || '后端拒绝保存');
      status('');
      clearPick();
      var l = $('s3Label'); if (l) l.value = '';
      var n = $('s3Note'); if (n) n.value = '';
      loadAnnotations();
      try { assistPush('annotation_saved'); } catch (e0) {}
    }).catch(function (e) {
      status('保存失败：' + (e && e.message ? e.message : e), true);
    }).then(function () {
      if (btn) { btn.disabled = false; }
    });
  }

  /* ================= 自动制图：由点云生成平面图 / 环境热力图 / 区域示意图 =================
   * 全部在本机完成：把三维点投影到水平面，按高度带切片、栅格化，
   * 依据"竖向延展度"识别墙体，连通域识别房间，再绘制成工程图风格。
   * 结果仅作现场辅助示意，不是测绘成果。
   */
  var planState = {
    open: false,
    mode: 'floor',      // floor | heat | schematic
    up: 'auto',         // auto | 0 | 1 | 2
    band: 'mid',        // mid | full | low | high
    res: 240,
    rotate: 0,
    grid: true,
    data: null,
    pix: null,
    meta: null
  };
  var planLayerEl = null, planCanvasEl = null;

  function planStatusMsg(text, isErr) {
    var el = $('planStatus');
    if (!el) return;
    if (!text) { el.classList.remove('show', 'err'); el.textContent = ''; return; }
    el.textContent = text;
    el.classList.add('show');
    el.classList.toggle('err', !!isErr);
  }

  function planSelectedText(sel) {
    if (!sel) return '';
    var o = sel.options && sel.selectedIndex >= 0 ? sel.options[sel.selectedIndex] : null;
    return o ? String(o.textContent || '').replace(/\s+/g, ' ').trim() : '';
  }

  function planTimeStr() {
    var d = new Date();
    function p2(v) { return v < 10 ? '0' + v : '' + v; }
    return d.getFullYear() + '-' + p2(d.getMonth() + 1) + '-' + p2(d.getDate()) +
      ' ' + p2(d.getHours()) + ':' + p2(d.getMinutes());
  }

  /* ---------- 纯计算：点云 → 栅格图数据（可离线测试） ---------- */
  function planCompute(pos, n, dims, world, opts) {
    opts = opts || {};
    if (!pos || n < 8) throw new Error('点云点数不足，无法制图');
    var up;
    if (opts.up === 'auto' || opts.up === undefined || opts.up === null || opts.up === '') {
      // 室内扫描的高度方向通常是包围盒最短边；尺度接近时默认 Y 轴
      var ex = [dims.x, dims.y, dims.z];
      var minIx = 0;
      if (ex[1] < ex[minIx]) minIx = 1;
      if (ex[2] < ex[minIx]) minIx = 2;
      up = (ex[minIx] < ex[1] * 0.85) ? minIx : 1;
    } else {
      up = parseInt(opts.up, 10);
      if (!(up >= 0 && up <= 2)) up = 1;
    }
    var axes = [];
    for (var ax = 0; ax < 3; ax++) if (ax !== up) axes.push(ax);
    var a1 = axes[0], a2 = axes[1];

    // 高度分位数（抽样）
    var step = Math.max(1, Math.floor(n / 20000));
    var vals = [];
    for (var i = 0; i < n; i += step) vals.push(pos[i * 3 + up]);
    vals.sort(function (x, y) { return x - y; });
    function pick(q) {
      var k = Math.round(q * (vals.length - 1));
      if (k < 0) k = 0;
      if (k >= vals.length) k = vals.length - 1;
      return vals[k];
    }
    var floorU = pick(0.02), topU = pick(0.98);
    if (!(topU > floorU)) { floorU = vals[0]; topU = vals[vals.length - 1]; }
    var H = Math.max(1e-6, topU - floorU);
    var band = opts.band || 'mid', bandLo, bandHi;
    if (band === 'full') { bandLo = floorU + 0.01 * H; bandHi = floorU + 0.99 * H; }
    else if (band === 'low') { bandLo = floorU + 0.02 * H; bandHi = floorU + 0.40 * H; }
    else if (band === 'high') { bandLo = floorU + 0.55 * H; bandHi = floorU + 0.97 * H; }
    else { bandLo = floorU + 0.12 * H; bandHi = floorU + 0.88 * H; }
    var bandSpan = Math.max(1e-6, bandHi - bandLo);

    // 水平包围：用 1%–99% 分位裁掉外点（扫描常有离群高斯），避免图面被撑空
    var hStep = Math.max(1, Math.floor(n / 20000));
    var va = [], vb = [];
    for (var j = 0; j < n; j += hStep) {
      va.push(pos[j * 3 + a1]);
      vb.push(pos[j * 3 + a2]);
    }
    va.sort(function (x, y) { return x - y; });
    vb.sort(function (x, y) { return x - y; });
    function hpick(arr, q) {
      var k = Math.round(q * (arr.length - 1));
      if (k < 0) k = 0;
      if (k >= arr.length) k = arr.length - 1;
      return arr[k];
    }
    var loA = hpick(va, 0.02), hiA = hpick(va, 0.98);
    var loB = hpick(vb, 0.02), hiB = hpick(vb, 0.98);
    if (!(hiA > loA)) { loA = va[0]; hiA = va[va.length - 1]; }
    if (!(hiB > loB)) { loB = vb[0]; hiB = vb[vb.length - 1]; }
    if (!(hiA > loA) || !(hiB > loB)) throw new Error('点云在水平方向没有展开，无法生成平面图');

    var G = parseInt(opts.res, 10) || 240;
    if (G < 64) G = 64;
    if (G > 400) G = 400;
    var extA = hiA - loA, extB = hiB - loB;
    var span = Math.max(extA, extB);
    var cell = span / G;
    var GA = Math.max(8, Math.ceil(extA / cell));
    var GB = Math.max(8, Math.ceil(extB / cell));
    var N = GA * GB;
    var count = new Uint32Array(N);
    var minU = new Float32Array(N);
    var maxU = new Float32Array(N);
    var k0;
    for (k0 = 0; k0 < N; k0++) { minU[k0] = Infinity; maxU[k0] = -Infinity; }
    var kept = 0;
    for (var p = 0; p < n; p++) {
      var u = pos[p * 3 + up];
      if (u < bandLo || u > bandHi) continue;
      var ga = Math.floor((pos[p * 3 + a1] - loA) / cell);
      var gb = Math.floor((pos[p * 3 + a2] - loB) / cell);
      if (ga < 0) ga = 0; else if (ga >= GA) ga = GA - 1;
      if (gb < 0) gb = 0; else if (gb >= GB) gb = GB - 1;
      var k = gb * GA + ga;
      count[k]++;
      if (u < minU[k]) minU[k] = u;
      if (u > maxU[k]) maxU[k] = u;
      kept++;
    }
    if (!kept) throw new Error('高度带内没有点，请调整高度带或竖轴设置');

    // 占用阈值与墙体/设施分类
    var occSum = 0, occCells = 0, maxCount = 0;
    for (k0 = 0; k0 < N; k0++) {
      if (count[k0] > 0) { occSum += count[k0]; occCells++; if (count[k0] > maxCount) maxCount = count[k0]; }
    }
    var meanCount = occCells ? occSum / occCells : 1;
    var occThr = Math.max(1, Math.round(meanCount * 0.45));
    var wall = new Uint8Array(N);
    var furn = new Uint8Array(N);
    for (k0 = 0; k0 < N; k0++) {
      if (count[k0] < occThr) continue;
      var vertical = maxU[k0] - minU[k0];
      if (vertical >= 0.32 * bandSpan) wall[k0] = 1;
      else furn[k0] = 1;
    }
    // 墙体做一次闭运算式膨胀，填补扫描空洞，让线条连续
    var wallDisp = planDilate(wall, GA, GB, 1);

    var rooms = planRooms(wall, GA, GB);

    // 归一化坐标 → 模型单位的换算系数（均匀缩放：world / dims）
    var dimsArr = [dims.x, dims.y, dims.z];
    var wArr = world ? [world.x, world.y, world.z] : dimsArr;
    var unitWorld = 1;
    for (var ui = 0; ui < 3; ui++) {
      if (dimsArr[ui] > 1e-9) { unitWorld = wArr[ui] / dimsArr[ui]; break; }
    }
    if (!isFinite(unitWorld) || unitWorld <= 0) unitWorld = 1;

    // 世界尺寸按"裁剪后的栅格范围"换算，跟随分位裁剪
    var spanWorldA = extA * unitWorld;
    var spanWorldB = extB * unitWorld;
    var spanWorld = Math.max(spanWorldA, spanWorldB);
    var cellWorld = spanWorld / G;
    var heightWorld = (topU - floorU) * unitWorld;
    var unitMeter = spanWorld >= 1.5 && spanWorld <= 600; // 室内扫描的常见尺度

    return {
      up: up, a1: a1, a2: a2,
      GA: GA, GB: GB, cell: cell,
      count: count, wall: wallDisp, furn: furn, inside: rooms.inside,
      roomList: rooms.rooms, occThr: occThr, occCells: occCells,
      kept: kept, maxCount: maxCount,
      bandLo: bandLo, bandHi: bandHi, floorU: floorU, topU: topU, bandSpan: bandSpan,
      extA: extA, extB: extB,
      spanWorldA: spanWorldA, spanWorldB: spanWorldB, spanWorld: spanWorld,
      cellWorld: cellWorld, heightWorld: heightWorld, unitWorld: unitWorld,
      unitMeter: unitMeter, pointsTotal: n
    };
  }

  /* 可分离膨胀（半径 r） */
  function planDilate(mask, GA, GB, r) {
    var t = new Uint8Array(GA * GB);
    var x, y, d, xx, yy;
    for (y = 0; y < GB; y++) {
      for (x = 0; x < GA; x++) {
        var on = 0;
        for (d = -r; d <= r; d++) {
          xx = x + d;
          if (xx >= 0 && xx < GA && mask[y * GA + xx]) { on = 1; break; }
        }
        t[y * GA + x] = on;
      }
    }
    var o = new Uint8Array(GA * GB);
    for (y = 0; y < GB; y++) {
      for (x = 0; x < GA; x++) {
        var on2 = 0;
        for (d = -r; d <= r; d++) {
          yy = y + d;
          if (yy >= 0 && yy < GB && t[yy * GA + x]) { on2 = 1; break; }
        }
        o[y * GA + x] = on2;
      }
    }
    return o;
  }

  /* 房间连通域：墙体膨胀封口后，从边界灌水分离"室外"，剩余空腔即房间 */
  function planRooms(wall, GA, GB) {
    var N = GA * GB;
    var seal = planDilate(planDilate(wall, GA, GB, 1), GA, GB, 1);
    var outside = new Uint8Array(N);
    var stack = new Int32Array(N);
    var sp = 0;
    function push(k) {
      if (!seal[k] && !outside[k]) { outside[k] = 1; stack[sp++] = k; }
    }
    var x, y, k;
    for (x = 0; x < GA; x++) { push(x); push((GB - 1) * GA + x); }
    for (y = 0; y < GB; y++) { push(y * GA); push(y * GA + GA - 1); }
    while (sp > 0) {
      k = stack[--sp];
      var xx = k % GA, yy = (k / GA) | 0;
      if (xx > 0) push(k - 1);
      if (xx < GA - 1) push(k + 1);
      if (yy > 0) push(k - GA);
      if (yy < GB - 1) push(k + GA);
    }
    var seen = new Uint8Array(N);
    var inside = new Int32Array(N);
    for (k = 0; k < N; k++) inside[k] = -1;
    var roomList = [];
    var minCells = Math.max(10, Math.round(N * 0.002));
    var compStack = new Int32Array(N);
    for (var i = 0; i < N; i++) {
      if (seal[i] || outside[i] || seen[i]) continue;
      var csp = 0;
      compStack[csp++] = i; seen[i] = 1;
      var cells = 0, sx = 0, sy = 0;
      var members = new Int32Array(1024);
      var mlen = 0;
      while (csp > 0) {
        k = compStack[--csp];
        cells++; sx += k % GA; sy += (k / GA) | 0;
        if (mlen >= members.length) {
          var ns2 = new Int32Array(members.length * 2);
          ns2.set(members);
          members = ns2;
        }
        members[mlen++] = k;
        var x2 = k % GA, y2 = (k / GA) | 0;
        var nbs = [0, 0, 0, 0], nbLen = 0;
        if (x2 > 0) nbs[nbLen++] = k - 1;
        if (x2 < GA - 1) nbs[nbLen++] = k + 1;
        if (y2 > 0) nbs[nbLen++] = k - GA;
        if (y2 < GB - 1) nbs[nbLen++] = k + GA;
        for (var t = 0; t < nbLen; t++) {
          var kk = nbs[t];
          if (!seal[kk] && !outside[kk] && !seen[kk]) { seen[kk] = 1; compStack[csp++] = kk; }
        }
      }
      if (cells >= minCells) {
        var rid = roomList.length;
        for (var m = 0; m < mlen; m++) inside[members[m]] = rid;
        roomList.push({ cells: cells, cx: sx / cells, cy: sy / cells, index: rid });
      }
    }
    return { rooms: roomList, inside: inside };
  }

  /* ---------- 栅格着色 ---------- */
  function planPixels(data) {
    var cv = document.createElement('canvas');
    cv.width = data.GA; cv.height = data.GB;
    var ctx = cv.getContext('2d');
    var img = ctx.createImageData(data.GA, data.GB);
    var px = img.data;
    var palette = [[223, 233, 255], [230, 246, 236], [255, 242, 223],
      [253, 232, 240], [238, 230, 255], [227, 244, 248]];
    var N = data.GA * data.GB;
    for (var i = 0; i < N; i++) {
      var o = i * 4, r = 0, g = 0, b = 0, a = 0;
      if (data.wall[i]) { r = 47; g = 58; b = 87; a = 255; }
      else if (data.inside[i] >= 0) {
        var p = palette[data.inside[i] % palette.length];
        r = p[0]; g = p[1]; b = p[2]; a = 255;
      } else if (data.furn[i]) { r = 197; g = 206; b = 222; a = 150; }
      px[o] = r; px[o + 1] = g; px[o + 2] = b; px[o + 3] = a;
    }
    ctx.putImageData(img, 0, 0);
    return cv;
  }

  function planHeatColor(t) {
    // 顺序色带：浅蓝 → 蓝 → 橙 → 深红
    var stops = [
      [0.00, 240, 246, 255],
      [0.22, 198, 219, 239],
      [0.45, 107, 174, 214],
      [0.68, 253, 174, 107],
      [0.86, 230, 85, 13],
      [1.00, 166, 54, 3]
    ];
    if (t <= 0) return stops[0];
    if (t >= 1) return stops[stops.length - 1];
    for (var i = 1; i < stops.length; i++) {
      if (t <= stops[i][0]) {
        var a = stops[i - 1], b = stops[i];
        var f = (t - a[0]) / (b[0] - a[0] || 1);
        return [0, Math.round(a[1] + (b[1] - a[1]) * f),
          Math.round(a[2] + (b[2] - a[2]) * f), Math.round(a[3] + (b[3] - a[3]) * f)];
      }
    }
    return stops[stops.length - 1];
  }

  function planHeatPixels(data) {
    var cv = document.createElement('canvas');
    cv.width = data.GA; cv.height = data.GB;
    var ctx = cv.getContext('2d');
    var img = ctx.createImageData(data.GA, data.GB);
    var px = img.data;
    var N = data.GA * data.GB;
    var maxC = Math.max(1, data.maxCount);
    var logMax = Math.log(1 + maxC);
    for (var i = 0; i < N; i++) {
      var o = i * 4;
      if (!data.count[i]) { px[o + 3] = 0; continue; }
      // 对数归一：低密度区也可见，密度峰值区不过曝
      var t = Math.log(1 + data.count[i]) / logMax;
      var c = planHeatColor(t);
      var a = 90 + Math.round(165 * t);
      px[o] = c[1]; px[o + 1] = c[2]; px[o + 2] = c[3]; px[o + 3] = a;
    }
    ctx.putImageData(img, 0, 0);
    return cv;
  }

  /* ---------- 画布与渲染 ---------- */
  function planSyncCanvas() {
    var cv = planCanvasEl;
    if (!cv) return false;
    var w = cv.clientWidth || 0, h = cv.clientHeight || 0;
    if (w < 40 || h < 40) return false;
    var dpr = Math.min(2, window.devicePixelRatio || 1);
    var pw = Math.round(w * dpr), ph = Math.round(h * dpr);
    if (cv.width !== pw || cv.height !== ph) { cv.width = pw; cv.height = ph; }
    return true;
  }

  function planRoundRect(ctx, x, y, w, h, r) {
    if (w < 2 * r) r = w / 2;
    if (h < 2 * r) r = h / 2;
    ctx.beginPath();
    ctx.moveTo(x + r, y);
    ctx.arcTo(x + w, y, x + w, y + h, r);
    ctx.arcTo(x + w, y + h, x, y + h, r);
    ctx.arcTo(x, y + h, x, y, r);
    ctx.arcTo(x, y, x + w, y, r);
    ctx.closePath();
  }

  function planModeName(mode) {
    return mode === 'heat' ? '环境热力图' : (mode === 'schematic' ? '区域示意图' : '房屋平面图');
  }

  function planBandName(band) {
    return band === 'full' ? '全高' : (band === 'low' ? '下部' : (band === 'high' ? '上部' : '中段'));
  }

  function planFmtDist(v) {
    if (!isFinite(v)) return '—';
    if (v < 1) return Math.round(v * 100) + ' cm';
    if (v < 10) return (Math.round(v * 10) / 10) + ' m';
    return Math.round(v) + ' m';
  }

  function planNiceLen(target) {
    if (!(target > 0)) return 1;
    var p = Math.pow(10, Math.floor(Math.log(target) / Math.LN10));
    var m = target / p;
    var f = m < 1.5 ? 1 : (m < 3.5 ? 2 : (m < 7.5 ? 5 : 10));
    return f * p;
  }

  function planRender() {
    var cv = planCanvasEl, data = planState.data;
    if (!cv || !data) return;
    if (!planSyncCanvas()) { setTimeout(planRender, 80); return; }
    var dpr = Math.min(2, window.devicePixelRatio || 1);
    var W = cv.width / dpr, H = cv.height / dpr;
    var ctx = cv.getContext('2d');
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    ctx.clearRect(0, 0, W, H);

    // 纸张
    ctx.fillStyle = '#ffffff';
    ctx.fillRect(0, 0, W, H);
    ctx.strokeStyle = '#dfe6f2';
    ctx.lineWidth = 1;
    ctx.strokeRect(0.5, 0.5, W - 1, H - 1);

    var pad = 14, axisPad = 26, titleH = 66;
    var x0 = pad + axisPad, y0 = pad + axisPad;
    var x1 = W - pad - 6, y1 = H - pad - titleH - 10;
    var rot = ((planState.rotate % 360) + 360) % 360;
    var rotated = rot % 180 !== 0;
    var GW = rotated ? data.GB : data.GA;
    var GH = rotated ? data.GA : data.GB;
    var s = Math.max(0.5, Math.min((x1 - x0) / GW, (y1 - y0) / GH));
    var cw = GW * s, ch = GH * s;
    var ox = x0 + ((x1 - x0) - cw) / 2;
    var oy = y0 + ((y1 - y0) - ch) / 2;

    function proj(gx, gy) {
      if (rot === 90) return [ox + (data.GB - gy) * s, oy + gx * s];
      if (rot === 180) return [ox + (data.GA - gx) * s, oy + (data.GB - gy) * s];
      if (rot === 270) return [ox + gy * s, oy + (data.GA - gx) * s];
      return [ox + gx * s, oy + gy * s];
    }

    var mode = planState.mode;

    ctx.save();
    ctx.beginPath();
    ctx.rect(ox, oy, cw, ch);
    ctx.clip();
    ctx.fillStyle = '#fbfcff';
    ctx.fillRect(ox, oy, cw, ch);

    if (mode === 'schematic') {
      planDrawSchematic(ctx, data, proj);
    } else if (planState.pix) {
      ctx.save();
      ctx.translate(ox, oy);
      if (rot === 90) { ctx.translate(data.GB * s, 0); ctx.rotate(Math.PI / 2); }
      else if (rot === 180) { ctx.translate(data.GA * s, data.GB * s); ctx.rotate(Math.PI); }
      else if (rot === 270) { ctx.translate(0, data.GA * s); ctx.rotate(Math.PI * 1.5); }
      ctx.imageSmoothingEnabled = true;
      if ('imageSmoothingQuality' in ctx) ctx.imageSmoothingQuality = 'high';
      ctx.drawImage(planState.pix, 0, 0, data.GA * s, data.GB * s);
      ctx.restore();
    }

    // 参考网格
    if (planState.grid) planDrawGrid(ctx, data, proj, ox, oy, cw, ch, s);

    // 房间标注（平面图 / 示意图）
    if (mode !== 'heat' && data.roomList.length) {
      ctx.textAlign = 'center';
      ctx.textBaseline = 'middle';
      var fontPx = Math.max(9, Math.min(13, s * 4));
      for (var ri = 0; ri < data.roomList.length; ri++) {
        var room = data.roomList[ri];
        var pt = proj(room.cx + 0.5, room.cy + 0.5);
        var label = '区域' + (ri + 1);
        var sub = data.unitMeter
          ? (Math.round(room.cells * data.cellWorld * data.cellWorld * 10) / 10) + ' ㎡'
          : room.cells + ' 格';
        ctx.font = '600 ' + fontPx + 'px "Microsoft YaHei",sans-serif';
        ctx.lineWidth = 3;
        ctx.strokeStyle = 'rgba(255,255,255,.9)';
        ctx.strokeText(label, pt[0], pt[1] - fontPx * 0.62);
        ctx.fillStyle = '#3a4763';
        ctx.fillText(label, pt[0], pt[1] - fontPx * 0.62);
        ctx.font = Math.max(8, fontPx - 2) + 'px "Microsoft YaHei",sans-serif';
        ctx.strokeText(sub, pt[0], pt[1] + fontPx * 0.55);
        ctx.fillStyle = '#6b7894';
        ctx.fillText(sub, pt[0], pt[1] + fontPx * 0.55);
      }
    }
    ctx.restore();

    // 图例
    planDrawLegend(ctx, data, x0, y1 + 2, mode);

    // 比例尺
    planDrawScale(ctx, data, x1, y1 + 10, s, mode);

    // 标题栏
    planDrawTitle(ctx, data, W, H, pad, titleH, mode);

    // 标注数量提示
    if (annotations.length) {
      ctx.font = '10px "Microsoft YaHei",sans-serif';
      ctx.textAlign = 'right';
      ctx.textBaseline = 'top';
      ctx.fillStyle = '#8a97ad';
      ctx.fillText('现场标注 ' + annotations.length + ' 条（画面点选定位，未映射到平面）',
        x1, y0 - 20);
    }
  }

  function planGridLetter(k) {
    var L = 'ABCDEFGHJKLMNPQRSTUVWXYZ';
    if (k < L.length) return L.charAt(k);
    return L.charAt(k % L.length) + Math.floor(k / L.length);
  }

  function planDrawGrid(ctx, data, proj, ox, oy, cw, ch, s) {
    var step = Math.max(1, Math.ceil(Math.max(data.GA, data.GB) / 10));
    ctx.save();
    ctx.strokeStyle = 'rgba(120,140,180,.16)';
    ctx.lineWidth = 0.7;
    ctx.font = '9.5px "Microsoft YaHei",sans-serif';
    ctx.fillStyle = '#93a0b6';
    var gx, gy, p, q;
    ctx.beginPath();
    for (gx = 0; gx <= data.GA; gx += step) {
      p = proj(gx, 0); q = proj(gx, data.GB);
      ctx.moveTo(p[0], p[1]); ctx.lineTo(q[0], q[1]);
    }
    for (gy = 0; gy <= data.GB; gy += step) {
      p = proj(0, gy); q = proj(data.GA, gy);
      ctx.moveTo(p[0], p[1]); ctx.lineTo(q[0], q[1]);
    }
    ctx.stroke();

    // 顶部坐标字母 / 左侧数字
    ctx.textBaseline = 'bottom';
    ctx.textAlign = 'center';
    for (gx = 0; gx < data.GA; gx += step) {
      p = proj(gx + 0.5, 0); q = proj(gx + 0.5, data.GB);
      var top = p[1] <= q[1] ? p : q;
      ctx.fillText(planGridLetter(gx / step), top[0], top[1] - 3);
    }
    ctx.textAlign = 'right';
    ctx.textBaseline = 'middle';
    for (gy = 0; gy < data.GB; gy += step) {
      p = proj(0, gy + 0.5); q = proj(data.GA, gy + 0.5);
      var left = p[0] <= q[0] ? p : q;
      ctx.fillText(String(gy / step + 1), left[0] - 4, left[1]);
    }
    ctx.restore();
  }

  function planDrawSchematic(ctx, data, proj) {
    var B = 30;
    var span = Math.max(data.GA, data.GB);
    var bw = span / B;
    var nbA = Math.ceil(data.GA / bw), nbB = Math.ceil(data.GB / bw);
    var bx, by;
    for (by = 0; by < nbB; by++) {
      for (bx = 0; bx < nbA; bx++) {
        var wallN = 0, occN = 0, totN = 0;
        var xa = Math.floor(bx * bw), xb = Math.min(data.GA, Math.ceil((bx + 1) * bw));
        var ya = Math.floor(by * bw), yb = Math.min(data.GB, Math.ceil((by + 1) * bw));
        for (var y = ya; y < yb; y++) {
          for (var x = xa; x < xb; x++) {
            var k = y * data.GA + x;
            totN++;
            if (data.wall[k]) wallN++;
            if (data.count[k] >= data.occThr) occN++;
          }
        }
        if (!totN) continue;
        var wf = wallN / totN, of = occN / totN;
        var fill = null;
        if (wf >= 0.30) fill = '#33405c';
        else if (data.inside && data.inside[ya * data.GA + xa] >= 0) fill = null; // 房间区域交给底色
        else if (of >= 0.45) fill = '#c3ccdd';
        else if (of >= 0.18) fill = '#e3e9f4';
        if (!fill) continue;
        var p1 = proj(xa, ya), p2 = proj(xb, yb);
        var px0 = Math.min(p1[0], p2[0]) + 0.8;
        var py0 = Math.min(p1[1], p2[1]) + 0.8;
        var pw = Math.abs(p2[0] - p1[0]) - 1.6;
        var ph = Math.abs(p2[1] - p1[1]) - 1.6;
        ctx.fillStyle = fill;
        planRoundRect(ctx, px0, py0, pw, ph, Math.min(4, pw / 2, ph / 2));
        ctx.fill();
      }
    }
  }

  function planDrawLegend(ctx, data, x, y, mode) {
    ctx.save();
    ctx.font = '10px "Microsoft YaHei",sans-serif';
    ctx.textBaseline = 'middle';
    ctx.textAlign = 'left';
    var cx = x;
    function sw(color, text) {
      ctx.fillStyle = color;
      ctx.fillRect(cx, y - 5, 10, 10);
      ctx.fillStyle = '#5f6c85';
      ctx.fillText(text, cx + 14, y + 1);
      cx += 14 + ctx.measureText(text).width + 14;
    }
    if (mode === 'heat') {
      var gx0 = cx;
      var grad = ctx.createLinearGradient(gx0, 0, gx0 + 90, 0);
      grad.addColorStop(0, 'rgb(240,246,255)');
      grad.addColorStop(0.45, 'rgb(107,174,214)');
      grad.addColorStop(0.86, 'rgb(230,85,13)');
      grad.addColorStop(1, 'rgb(166,54,3)');
      ctx.fillStyle = grad;
      ctx.fillRect(gx0, y - 5, 90, 10);
      ctx.fillStyle = '#5f6c85';
      ctx.fillText('密度 低→高', gx0 + 98, y + 1);
      if (data.roomList.length) {
        ctx.fillText('· 房间 ' + data.roomList.length + ' 个', gx0 + 176, y + 1);
      }
    } else {
      sw('#33405c', '墙体');
      sw('rgba(197,206,222,.75)', '设施/陈设');
      if (data.roomList.length) sw('#dfe9ff', '房间区域');
      ctx.fillStyle = '#5f6c85';
      ctx.fillText('注：由点云自动识别，仅供示意', x + 218, y + 1);
    }
    ctx.restore();
  }

  function planDrawScale(ctx, data, rightX, y, s, mode) {
    var target = data.spanWorld / 5;
    var len = planNiceLen(target);
    var barPx = (len / data.cellWorld) * s;
    // 过长时降一档，保证不超过图面宽度
    var guard = 0;
    while (barPx > 220 && guard++ < 8) { len /= 2; barPx = (len / data.cellWorld) * s; }
    if (!(barPx > 8)) barPx = 60;
    var x = rightX - barPx;
    ctx.save();
    ctx.strokeStyle = '#4c5a76';
    ctx.fillStyle = '#4c5a76';
    ctx.lineWidth = 1.2;
    ctx.fillRect(x, y, barPx, 2);
    ctx.beginPath();
    ctx.moveTo(x, y - 4); ctx.lineTo(x, y + 5);
    ctx.moveTo(x + barPx, y - 4); ctx.lineTo(x + barPx, y + 5);
    ctx.stroke();
    ctx.font = '10px "Microsoft YaHei",sans-serif';
    ctx.textAlign = 'center';
    ctx.textBaseline = 'top';
    var label = data.unitMeter ? planFmtDist(len) : (Math.round(len * 100) / 100 + ' 模型单位');
    ctx.fillText(label, x + barPx / 2, y + 7);
    ctx.textAlign = 'right';
    ctx.fillStyle = '#98a4b8';
    ctx.fillText(data.unitMeter ? '推定单位：米' : '单位：模型单位', rightX, y - 16);
    ctx.restore();
  }

  function planDrawTitle(ctx, data, W, H, pad, titleH, mode) {
    var x = pad, y = H - pad - titleH, w = W - pad * 2;
    ctx.save();
    ctx.fillStyle = '#f7f9fd';
    ctx.fillRect(x, y, w, titleH);
    ctx.strokeStyle = '#d8e0ee';
    ctx.lineWidth = 1;
    ctx.strokeRect(x + 0.5, y + 0.5, w - 1, titleH - 1);

    // 左侧：图名 + 项目信息
    var meta = planState.meta || {};
    ctx.textAlign = 'left';
    ctx.textBaseline = 'alphabetic';
    ctx.fillStyle = '#1f2a40';
    ctx.font = '600 16px "Microsoft YaHei",sans-serif';
    ctx.fillText(planModeName(mode) + '（自动生成）', x + 14, y + 26);
    ctx.fillStyle = '#6b7894';
    ctx.font = '10.5px "Microsoft YaHei",sans-serif';
    var line2 = [];
    if (meta.caseName) line2.push('案件：' + meta.caseName);
    if (meta.modelName) line2.push('模型：' + meta.modelName);
    line2.push('生成：' + (meta.time || planTimeStr()));
    ctx.fillText(line2.join('   ·   '), x + 14, y + 46);
    ctx.fillStyle = '#9aa6ba';
    ctx.font = '9.5px "Microsoft YaHei",sans-serif';
    ctx.fillText('由现场点云自动识别绘制，仅供办案辅助示意，不作为测绘成果使用。', x + 14, y + 60);

    // 右侧：技术参数
    ctx.textAlign = 'right';
    ctx.fillStyle = '#46536e';
    ctx.font = '10.5px "Microsoft YaHei",sans-serif';
    var ua = data.unitMeter ? ' m' : ' 单位';
    var dimsTxt = '水平范围 ' + (Math.round(data.spanWorldA * 100) / 100) + ' × ' +
      (Math.round(data.spanWorldB * 100) / 100) + ua;
    var statTxt = '栅格 ' + data.GA + '×' + data.GB + ' · 墙体格 ' + planCountWall(data) +
      ' · 房间 ' + data.roomList.length + ' · 点 ' + data.kept;
    ctx.fillText(dimsTxt, x + w - 14, y + 26);
    ctx.fillStyle = '#7d899f';
    ctx.fillText(statTxt, x + w - 14, y + 44);
    ctx.fillStyle = '#a3aec1';
    ctx.fillText('制图模式：' + planModeName(mode) + ' · 竖轴 ' + ['X', 'Y', 'Z'][data.up] +
      ' · 高度带 ' + planBandName(planState.band), x + w - 14, y + 60);
    ctx.restore();
  }

  function planCountWall(data) {
    var n = 0;
    for (var i = 0; i < data.wall.length; i++) if (data.wall[i]) n++;
    return n;
  }

  function updatePlanStat() {
    var el = $('planStat');
    if (!el) return;
    var d = planState.data;
    if (!d) { el.textContent = '尚未生成'; return; }
    var u = d.unitMeter ? ' m' : ' 单位';
    var lines = [];
    lines.push('竖轴：' + ['X', 'Y', 'Z'][d.up] + ' · 高度带：' + planBandName(planState.band));
    lines.push('高度范围：' + (Math.round(d.heightWorld * 100) / 100) + u);
    lines.push('水平范围：' + (Math.round(d.spanWorldA * 100) / 100) + ' × ' +
      (Math.round(d.spanWorldB * 100) / 100) + u);
    lines.push('栅格：' + d.GA + '×' + d.GB + ' · 参与点：' + d.kept);
    if (planState.mode === 'floor') lines.push('墙体格：' + planCountWall(d) + ' · 房间：' + d.roomList.length);
    else if (planState.mode === 'heat') lines.push('峰值格点数：' + d.maxCount);
    else lines.push('区块：30 级网格 · 房间：' + d.roomList.length);
    el.textContent = lines.join('\n');
  }

  function updatePlanAnn() {
    var c = $('planAnnCount'), info = $('planAnnInfo');
    if (!info) return;
    if (!annotations.length) {
      if (c) c.textContent = '';
      info.textContent = '暂无现场标注';
      return;
    }
    var map = {};
    for (var i = 0; i < annotations.length; i++) {
      var k = annotations[i].kind || '其他';
      map[k] = (map[k] || 0) + 1;
    }
    var parts = [];
    for (var kk in map) if (Object.prototype.hasOwnProperty.call(map, kk)) parts.push(kk + ' ' + map[kk]);
    if (c) c.textContent = '共 ' + annotations.length + ' 条';
    info.textContent = parts.join('，') + '\n（标注按画面点选定位，暂未映射到平面坐标）';
  }

  /* ---------- 生成 / 导出 / 开关 ---------- */
  function planGenerate() {
    if (!model) { planStatusMsg('请先加载三维模型', true); return; }
    try {
      planStatusMsg('正在分析点云并生成图纸…');
      planState.meta = {
        caseName: planSelectedText($('s3Case')),
        modelName: planSelectedText($('s3Model')),
        time: planTimeStr()
      };
      var d = planCompute(model.positions, model.count, model.dims,
        model.world || model.dims, { up: planState.up, band: planState.band, res: planState.res });
      planState.data = d;
      if (planState.mode === 'heat') planState.pix = planHeatPixels(d);
      else if (planState.mode === 'floor') planState.pix = planPixels(d);
      else planState.pix = null;
      planRender();
      planStatusMsg('');
      updatePlanStat();
    } catch (e) {
      planStatusMsg('生成失败：' + (e && e.message ? e.message : e), true);
    }
  }

  function planExport() {
    if (!planState.data || !planCanvasEl) { planStatusMsg('请先生成图纸', true); return; }
    planStatusMsg('正在导出 PNG…');
    try {
      planCanvasEl.toBlob(function (blob) {
        if (!blob) { planStatusMsg('导出失败：无法生成图片', true); return; }
        var url = URL.createObjectURL(blob);
        var a = document.createElement('a');
        var stamp = planTimeStr().replace(/[^\d]/g, '').slice(0, 12);
        a.href = url;
        a.download = '犀照_' + planModeName(planState.mode) + '_' + stamp + '.png';
        document.body.appendChild(a);
        a.click();
        setTimeout(function () {
          try { URL.revokeObjectURL(url); } catch (e2) {}
          if (a.parentNode) a.parentNode.removeChild(a);
        }, 1200);
        planStatusMsg('');
      }, 'image/png');
    } catch (e) {
      planStatusMsg('导出失败：' + (e && e.message ? e.message : e), true);
    }
  }

  function planOpen() {
    planLayerEl = planLayerEl || $('planLayer');
    planCanvasEl = planCanvasEl || $('planCanvas');
    if (!model) { status('请先加载三维模型，再使用自动制图', true); return; }
    if (!planLayerEl) return;
    /* 现场3D 在浏览器级全屏（Top Layer）下会遮挡 body 层弹窗：先退出浏览器全屏再显示制图弹窗 */
    try { if (document.fullscreenElement && document.exitFullscreen) { var _pf = document.exitFullscreen(); if (_pf && _pf.catch) _pf.catch(function () {}); } } catch (eF) {}
    planLayerEl.classList.add('show');
    planState.open = true;
    if (opened) stopLoop();
    updatePlanAnn();
    planGenerate();
  }

  function planClose() {
    var l = $('planLayer');
    if (l) l.classList.remove('show');
    planState.open = false;
    if (opened) startLoop();
  }

  function planSetMode(mode) {
    planState.mode = mode;
    var tabs = document.querySelectorAll('#planTabs button');
    for (var i = 0; i < tabs.length; i++) {
      tabs[i].classList.toggle('on', tabs[i].getAttribute('data-mode') === mode);
    }
    if (planState.open) planGenerate();
  }

  /* ================= 现场户型图：图纸 → 3D 户型 → 区域匹配 =================
   * 户型数据（米制）：walls[{id,x1,y1,x2,y2,t,h}]，rooms[{id,name,poly:[[u,v]...]}]
   * 底图压缩为 dataURL 随户型入库；match 变换把户型米坐标映射到模型归一化 XZ 坐标：
   *   x = tx + scale*(u*cos - v*sin), z = tz + scale*(u*sin + v*cos)
   */
  var FP_INGEST = 'http://127.0.0.1:8767';
  var fp = {
    open: false, tab: 'edit', list: [], curId: '', name: '',
    data: null, img: null,
    tool: 'select', wallT: 0.24, wallH: 2.8,
    sel: null, selRoom: '',
    view: { k: 80, ox: 60, oy: 60 },
    drag: null, wallA: null, draftRoom: null, calibPts: [], hover: null,
    show3d: true,
    match: { tx: 0, tz: 0, rot: 0, scale: 1 },
    matchDirty: false, savedMatch: null,
    assignments: {}, photos: [], scan: null
  };
  var fpCanvasEl = null, fpCtx = null;
  var fpProg = null, fpAttrPos = -1, fpUniMVP = null, fpUniColor = null;
  var fpBufWall = null, fpBufFloor = null, fpBufSel = null, fpGeom = null, fpGeomDirty = true;

  function fpDefaultData() {
    return { version: 1, base_image: '', img_w: 0, img_h: 0, mpp: 0.01, wall_height: 2.8, walls: [], rooms: [] };
  }
  function fpEnsure() {
    if (!fp.data) fp.data = fpDefaultData();
    var d = fp.data;
    if (!Array.isArray(d.walls)) d.walls = [];
    if (!Array.isArray(d.rooms)) d.rooms = [];
    if (!(Number(d.mpp) > 0)) d.mpp = 0.01;
    if (!(Number(d.wall_height) > 0)) d.wall_height = 2.8;
    return d;
  }
  function fpDataNormalize(data) {
    var d = fpDefaultData();
    if (!data || typeof data !== 'object') return d;
    d.base_image = typeof data.base_image === 'string' ? data.base_image : '';
    d.img_w = Number(data.img_w) || 0;
    d.img_h = Number(data.img_h) || 0;
    d.mpp = Number(data.mpp) > 0 ? Number(data.mpp) : 0.01;
    d.wall_height = Number(data.wall_height) > 0 ? Number(data.wall_height) : 2.8;
    d.walls = Array.isArray(data.walls) ? data.walls.filter(function (w) {
      return w && isFinite(Number(w.x1)) && isFinite(Number(w.y1)) && isFinite(Number(w.x2)) && isFinite(Number(w.y2));
    }).map(function (w) {
      return {
        id: String(w.id || ''), x1: Number(w.x1), y1: Number(w.y1), x2: Number(w.x2), y2: Number(w.y2),
        t: Number(w.t) > 0 ? Number(w.t) : 0.24, h: Number(w.h) > 0 ? Number(w.h) : d.wall_height
      };
    }) : [];
    d.rooms = Array.isArray(data.rooms) ? data.rooms.filter(function (r) {
      return r && Array.isArray(r.poly) && r.poly.length >= 3;
    }).map(function (r) {
      return {
        id: String(r.id || ''), name: String(r.name || '房间'),
        poly: r.poly.map(function (p) { return [Number(p[0]) || 0, Number(p[1]) || 0]; })
      };
    }) : [];
    return d;
  }
  function fpStatus(text, isErr) {
    var el = $('fpStatus');
    if (!el) return;
    if (!text) { el.textContent = ''; el.classList.remove('show', 'err'); return; }
    el.textContent = text;
    el.classList.toggle('err', !!isErr);
    el.classList.add('show');
  }
  function fpIdNum(prefix, arr) {
    var max = 0;
    for (var i = 0; i < arr.length; i++) {
      var m = /^[a-zA-Z]+(\d+)/.exec(String(arr[i].id || ''));
      if (m) max = Math.max(max, parseInt(m[1], 10) || 0);
    }
    return prefix + (max + 1) + '_' + Math.floor(Math.random() * 900 + 100);
  }
  function fpTouch() { fpGeomDirty = true; dirty = true; }

  /* ---------- 视图坐标（米 ↔ 屏幕 CSS 像素） ---------- */
  function fpViewToScreen(u, v) { return [fp.view.ox + u * fp.view.k, fp.view.oy + v * fp.view.k]; }
  function fpScreenToView(x, y) { return [(x - fp.view.ox) / fp.view.k, (y - fp.view.oy) / fp.view.k]; }
  function fpContentBounds() {
    var d = fpEnsure();
    var minU = Infinity, minV = Infinity, maxU = -Infinity, maxV = -Infinity;
    function add(u, v) {
      if (u < minU) minU = u; if (u > maxU) maxU = u;
      if (v < minV) minV = v; if (v > maxV) maxV = v;
    }
    var i, j, k;
    for (i = 0; i < d.walls.length; i++) { var w = d.walls[i]; add(w.x1, w.y1); add(w.x2, w.y2); }
    for (j = 0; j < d.rooms.length; j++) {
      var poly = d.rooms[j].poly || [];
      for (k = 0; k < poly.length; k++) add(poly[k][0], poly[k][1]);
    }
    if (d.base_image && d.img_w > 0 && d.img_h > 0) { add(0, 0); add(d.img_w * d.mpp, d.img_h * d.mpp); }
    if (!isFinite(minU)) return null;
    return { minU: minU, minV: minV, maxU: maxU, maxV: maxV };
  }
  function fpFitView() {
    var cv = fpCanvasEl;
    var w = (cv && cv.clientWidth) || 800, h = (cv && cv.clientHeight) || 500;
    var b = fpContentBounds();
    if (!b) { fp.view = { k: 80, ox: 60, oy: 60 }; return; }
    var bw = Math.max(0.5, b.maxU - b.minU), bh = Math.max(0.5, b.maxV - b.minV);
    var k = Math.min((w - 80) / bw, (h - 80) / bh);
    if (!isFinite(k) || k <= 0) k = 80;
    fp.view.k = k;
    fp.view.ox = (w - bw * k) / 2 - b.minU * k;
    fp.view.oy = (h - bh * k) / 2 - b.minV * k;
  }
  function fpSyncCanvas() {
    var cv = fpCanvasEl;
    if (!cv) return false;
    var w = cv.clientWidth || 0, h = cv.clientHeight || 0;
    if (w <= 0 || h <= 0) return false;
    var dpr = Math.min(2, (typeof window !== 'undefined' && window.devicePixelRatio) || 1);
    var pw = Math.round(w * dpr), ph = Math.round(h * dpr);
    if (cv.width !== pw || cv.height !== ph) { cv.width = pw; cv.height = ph; }
    if (!fpCtx) fpCtx = cv.getContext('2d');
    if (!fpCtx) return false;
    fpCtx.setTransform(dpr, 0, 0, dpr, 0, 0);
    return true;
  }
  function fpCanvasPoint(e) {
    var r = fpCanvasEl.getBoundingClientRect();
    return [e.clientX - r.left, e.clientY - r.top];
  }

  /* ---------- 几何工具 ---------- */
  function fpPolyCentroid(poly) {
    var sx = 0, sy = 0, n = poly.length || 1;
    for (var i = 0; i < poly.length; i++) { sx += poly[i][0]; sy += poly[i][1]; }
    return [sx / n, sy / n];
  }
  function fpPolyArea(poly) {
    var s = 0;
    for (var i = 0; i < poly.length; i++) {
      var a = poly[i], b = poly[(i + 1) % poly.length];
      s += a[0] * b[1] - b[0] * a[1];
    }
    return Math.abs(s) / 2;
  }
  function fpPointInPoly(poly, u, v) {
    var inside = false;
    for (var i = 0, j = poly.length - 1; i < poly.length; j = i++) {
      var xi = poly[i][0], yi = poly[i][1], xj = poly[j][0], yj = poly[j][1];
      if (((yi > v) !== (yj > v)) && (u < (xj - xi) * (v - yi) / ((yj - yi) || 1e-12) + xi)) inside = !inside;
    }
    return inside;
  }
  /* 简单多边形耳切三角化，返回 [u,v] 三元组数组 */
  function fpTriangulate(poly) {
    var idx = [];
    var i;
    for (i = 0; i < poly.length; i++) idx.push(i);
    var area = 0;
    for (i = 0; i < poly.length; i++) {
      var a = poly[i], b = poly[(i + 1) % poly.length];
      area += a[0] * b[1] - b[0] * a[1];
    }
    if (area < 0) idx.reverse();
    function cross(o, a, b) { return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0]); }
    function inTri(p, a, b, c) {
      var d1 = cross(a, b, p), d2 = cross(b, c, p), d3 = cross(c, a, p);
      return d1 >= 0 && d2 >= 0 && d3 >= 0;
    }
    var out = [], guard = 0;
    while (idx.length > 3 && guard++ < poly.length * poly.length + 16) {
      var clipped = false;
      for (i = 0; i < idx.length; i++) {
        var i0 = idx[(i + idx.length - 1) % idx.length], i1 = idx[i], i2 = idx[(i + 1) % idx.length];
        var A = poly[i0], B = poly[i1], C = poly[i2];
        if (cross(A, B, C) <= 1e-12) continue;    // 凹顶点/退化
        var hasIn = false;
        for (var j = 0; j < idx.length; j++) {
          var pj = idx[j];
          if (pj === i0 || pj === i1 || pj === i2) continue;
          if (inTri(poly[pj], A, B, C)) { hasIn = true; break; }
        }
        if (hasIn) continue;
        out.push(A, B, C);
        idx.splice(i, 1);
        clipped = true;
        break;
      }
      if (!clipped) break;
    }
    if (idx.length === 3) out.push(poly[idx[0]], poly[idx[1]], poly[idx[2]]);
    return out;
  }
  function fpDistToSeg(px, py, ax, ay, bx, by) {
    var dx = bx - ax, dy = by - ay;
    var l2 = dx * dx + dy * dy;
    var t = l2 > 1e-12 ? ((px - ax) * dx + (py - ay) * dy) / l2 : 0;
    t = Math.max(0, Math.min(1, t));
    var qx = ax + dx * t, qy = ay + dy * t;
    return Math.hypot(px - qx, py - qy);
  }

  /* ---------- 2D 绘制 ---------- */
  function fpDrawPlan2D(ctx, w, h, matchMode) {
    var d = fpEnsure();
    var i, k;
    // 底图
    if (fp.img && d.mpp > 0) {
      var p0 = fpViewToScreen(0, 0);
      var iw = d.img_w * d.mpp * fp.view.k, ih = d.img_h * d.mpp * fp.view.k;
      ctx.globalAlpha = matchMode ? 0.35 : 0.78;
      try { ctx.drawImage(fp.img, p0[0], p0[1], iw, ih); } catch (e) {}
      ctx.globalAlpha = 1;
    }
    // 房间
    for (i = 0; i < d.rooms.length; i++) {
      var rm = d.rooms[i], poly = rm.poly;
      if (!poly || poly.length < 3) continue;
      var isSel = fp.sel && fp.sel.type === 'room' && fp.sel.id === rm.id;
      ctx.beginPath();
      for (k = 0; k < poly.length; k++) {
        var pp = fpViewToScreen(poly[k][0], poly[k][1]);
        if (k === 0) ctx.moveTo(pp[0], pp[1]); else ctx.lineTo(pp[0], pp[1]);
      }
      ctx.closePath();
      ctx.fillStyle = isSel ? 'rgba(255,152,60,0.25)' : 'rgba(86,132,255,0.13)';
      ctx.fill();
      ctx.strokeStyle = isSel ? '#e0761c' : 'rgba(52,82,160,0.72)';
      ctx.lineWidth = isSel ? 2 : 1.2;
      ctx.stroke();
      var c = fpPolyCentroid(poly), cp = fpViewToScreen(c[0], c[1]);
      ctx.fillStyle = '#1b2436';
      ctx.font = '600 12px "Microsoft YaHei",sans-serif';
      ctx.textAlign = 'center';
      ctx.fillText(rm.name || '房间', cp[0], cp[1] + 4);
    }
    // 墙体
    for (i = 0; i < d.walls.length; i++) {
      var wl = d.walls[i];
      var a = fpViewToScreen(wl.x1, wl.y1), b2 = fpViewToScreen(wl.x2, wl.y2);
      var wsel = fp.sel && fp.sel.type === 'wall' && fp.sel.id === wl.id;
      ctx.strokeStyle = wsel ? '#e0761c' : (matchMode ? 'rgba(51,64,92,0.85)' : '#33405c');
      ctx.lineWidth = Math.max(2, (wl.t || 0.24) * fp.view.k);
      ctx.lineCap = 'butt';
      ctx.beginPath(); ctx.moveTo(a[0], a[1]); ctx.lineTo(b2[0], b2[1]); ctx.stroke();
      if (wsel) {
        ctx.fillStyle = '#e0761c';
        ctx.fillRect(a[0] - 4, a[1] - 4, 8, 8);
        ctx.fillRect(b2[0] - 4, b2[1] - 4, 8, 8);
      }
    }
    if (!matchMode) {
      // 草稿：画墙预览
      if (fp.wallA && fp.hover) {
        var s1 = fpViewToScreen(fp.wallA[0], fp.wallA[1]);
        var s2 = fpViewToScreen(fp.hover[0], fp.hover[1]);
        ctx.save();
        ctx.strokeStyle = '#7c5cff';
        ctx.lineWidth = Math.max(2, (fp.wallT || 0.24) * fp.view.k * 0.6);
        ctx.setLineDash([6, 4]);
        ctx.beginPath(); ctx.moveTo(s1[0], s1[1]); ctx.lineTo(s2[0], s2[1]); ctx.stroke();
        ctx.restore();
      }
      // 草稿：房间矩形
      if (fp.draftRoom) {
        var r0 = fpViewToScreen(Math.min(fp.draftRoom.u0, fp.draftRoom.u1), Math.min(fp.draftRoom.v0, fp.draftRoom.v1));
        var r1 = fpViewToScreen(Math.max(fp.draftRoom.u0, fp.draftRoom.u1), Math.max(fp.draftRoom.v0, fp.draftRoom.v1));
        ctx.save();
        ctx.fillStyle = 'rgba(255,152,60,0.18)';
        ctx.strokeStyle = '#e0761c';
        ctx.lineWidth = 1.5;
        ctx.setLineDash([6, 4]);
        ctx.fillRect(r0[0], r0[1], r1[0] - r0[0], r1[1] - r0[1]);
        ctx.strokeRect(r0[0], r0[1], r1[0] - r0[0], r1[1] - r0[1]);
        ctx.restore();
      }
      // 标定点
      if (fp.calibPts.length) {
        ctx.save();
        ctx.fillStyle = '#0f9d6a';
        for (k = 0; k < fp.calibPts.length; k++) {
          var cpk = fpViewToScreen(fp.calibPts[k][0], fp.calibPts[k][1]);
          ctx.beginPath(); ctx.arc(cpk[0], cpk[1], 5, 0, Math.PI * 2); ctx.fill();
        }
        if (fp.calibPts.length === 2) {
          var c0 = fpViewToScreen(fp.calibPts[0][0], fp.calibPts[0][1]);
          var c1 = fpViewToScreen(fp.calibPts[1][0], fp.calibPts[1][1]);
          ctx.strokeStyle = '#0f9d6a';
          ctx.lineWidth = 2;
          ctx.beginPath(); ctx.moveTo(c0[0], c0[1]); ctx.lineTo(c1[0], c1[1]); ctx.stroke();
        }
        ctx.restore();
      }
    }
    // HUD
    ctx.fillStyle = 'rgba(23,38,74,.72)';
    ctx.font = '11px sans-serif';
    ctx.textAlign = 'left';
    ctx.fillText(matchMode ? '俯视对齐：拖动平移扫描点 · 滚轮缩放' : ('比例：1 米 ≈ ' + Math.round(fp.view.k) + ' 像素'), 12, h - 12);
  }
  function fpRender() {
    if (!fp.open || fp.tab === 'match') return;
    if (!fpSyncCanvas()) return;
    var ctx = fpCtx, cv = fpCanvasEl;
    var w = cv.clientWidth, h = cv.clientHeight;
    ctx.clearRect(0, 0, w, h);
    ctx.fillStyle = '#eef2f9';
    ctx.fillRect(0, 0, w, h);
    fpDrawPlan2D(ctx, w, h, false);
  }

  /* ---------- 命中测试 / 吸附 ---------- */
  function fpHitTest(x, y) {
    var d = fpEnsure();
    var u, v;
    // 先测墙（屏幕距离）
    var bestW = -1, bestD = 7;
    for (var i = 0; i < d.walls.length; i++) {
      var wl = d.walls[i];
      var a = fpViewToScreen(wl.x1, wl.y1), b = fpViewToScreen(wl.x2, wl.y2);
      var dd = fpDistToSeg(x, y, a[0], a[1], b[0], b[1]);
      if (dd < bestD) { bestD = dd; bestW = i; }
    }
    if (bestW >= 0) return { type: 'wall', id: d.walls[bestW].id };
    v = fpScreenToView(x, y);
    for (var j = d.rooms.length - 1; j >= 0; j--) {
      if (fpPointInPoly(d.rooms[j].poly, v[0], v[1])) return { type: 'room', id: d.rooms[j].id };
    }
    return null;
  }
  function fpSnap(u, v) {
    var d = fpEnsure();
    // 端点吸附（屏幕 10px 内）
    var tol = 10 / Math.max(1e-6, fp.view.k);
    var best = null, bestD = tol;
    function tryPt(x, y) {
      var dd = Math.hypot(x - u, y - v);
      if (dd < bestD) { bestD = dd; best = [x, y]; }
    }
    for (var i = 0; i < d.walls.length; i++) {
      var w = d.walls[i];
      tryPt(w.x1, w.y1); tryPt(w.x2, w.y2);
    }
    for (var j = 0; j < d.rooms.length; j++) {
      var poly = d.rooms[j].poly || [];
      for (var k = 0; k < poly.length; k++) tryPt(poly[k][0], poly[k][1]);
    }
    if (best) return best;
    // 正交吸附（误差 < 屏幕 8px 以内）
    var g = 0.05; // 5cm 栅格
    u = Math.round(u / g) * g;
    v = Math.round(v / g) * g;
    if (fp.wallA) {
      var ax = fp.wallA[0], ay = fp.wallA[1];
      var px = 8 / Math.max(1e-6, fp.view.k);
      if (Math.abs(u - ax) < px || Math.abs(v - ay) < px) {
        if (Math.abs(u - ax) < px) u = ax; else v = ay;
      }
    }
    return [u, v];
  }

  /* ---------- 数据编辑操作 ---------- */
  function fpAddWall(x1, y1, x2, y2, t, h) {
    var d = fpEnsure();
    if (Math.hypot(x2 - x1, y2 - y1) < 0.08) return null;
    var w = {
      id: fpIdNum('w', d.walls), x1: x1, y1: y1, x2: x2, y2: y2,
      t: t || fp.wallT || 0.24, h: h || fp.wallH || d.wall_height || 2.8
    };
    d.walls.push(w);
    return w;
  }
  function fpAddRoomRect(u0, v0, u1, v1, name) {
    var d = fpEnsure();
    var a = Math.min(u0, u1), b = Math.min(v0, v1), c = Math.max(u0, u1), e = Math.max(v0, v1);
    if ((c - a) < 0.15 || (e - b) < 0.15) return null;
    var rm = { id: fpIdNum('r', d.rooms), name: name || ('房间 ' + (d.rooms.length + 1)), poly: [[a, b], [c, b], [c, e], [a, e]] };
    d.rooms.push(rm);
    return rm;
  }
  function fpDeleteSel() {
    var d = fpEnsure();
    if (!fp.sel) { fpStatus('请先选中一面墙或一个房间', true); return; }
    if (fp.sel.type === 'wall') {
      d.walls = d.walls.filter(function (w) { return w.id !== fp.sel.id; });
    } else if (fp.sel.type === 'room') {
      d.rooms = d.rooms.filter(function (r) { return r.id !== fp.sel.id; });
      if (fp.selRoom === fp.sel.id) fp.selRoom = '';
    }
    fp.sel = null;
    fpDataChanged();
  }
  function fpClearAll() {
    if (typeof confirm === 'function' && !confirm('清空当前户型的墙体和房间？（底图保留）')) return;
    var d = fpEnsure();
    d.walls = []; d.rooms = [];
    fp.sel = null; fp.selRoom = '';
    fpDataChanged();
  }
  function fpRoomAreaText(rm) {
    var a = fpPolyArea(rm.poly || []);
    return a > 0 ? (a.toFixed(1) + '㎡') : '';
  }
  function fpDataChanged() {
    fpRenderRoomList();
    fpTouch();
    if (fp.tab === 'match') { fpRenderMatchRooms(); fpMatchRender(); }
    else fpRender();
  }
  function fpRenderRoomList() {
    var d = fpEnsure();
    var el = $('fpRoomList');
    var cnt = $('fpRoomCount');
    if (cnt) cnt.textContent = d.rooms.length ? ('共 ' + d.rooms.length + ' 间') : '';
    if (!el) return;
    el.innerHTML = '';
    if (!d.rooms.length) {
      el.innerHTML = '<div class="plan-stat">暂无房间，用「画矩形房间」在图纸上拖出房间</div>';
      return;
    }
    d.rooms.forEach(function (rm) {
      var row = document.createElement('div');
      row.className = 'fp-room-item' + (fp.sel && fp.sel.type === 'room' && fp.sel.id === rm.id ? ' on' : '');
      var input = document.createElement('input');
      input.value = rm.name || '';
      input.addEventListener('input', function () { rm.name = input.value; fpTouch(); });
      input.addEventListener('focus', function () { fp.sel = { type: 'room', id: rm.id }; fpRender(); });
      var meta = document.createElement('span');
      meta.className = 'fp-room-meta';
      meta.textContent = fpRoomAreaText(rm);
      var del = document.createElement('button');
      del.className = 'fp-room-del';
      del.title = '删除房间';
      del.textContent = '×';
      del.addEventListener('click', function (e) {
        e.stopPropagation();
        d.rooms = d.rooms.filter(function (r) { return r.id !== rm.id; });
        if (fp.sel && fp.sel.id === rm.id) fp.sel = null;
        if (fp.selRoom === rm.id) fp.selRoom = '';
        fpDataChanged();
      });
      row.addEventListener('click', function () {
        fp.sel = { type: 'room', id: rm.id };
        fpRender(); fpRenderRoomList();
      });
      row.appendChild(input); row.appendChild(meta); row.appendChild(del);
      el.appendChild(row);
    });
  }

  /* ---------- 底图导入与比例标定 ---------- */
  function fpSetBaseImage(dataUrl, w, h) {
    var d = fpEnsure();
    d.base_image = dataUrl; d.img_w = w; d.img_h = h;
    var img = new Image();
    img.onload = function () {
      fp.img = img;
      fpFitView();
      fpDataChanged();
      fpStatus('底图已载入（' + w + '×' + h + '）。若已知实际尺寸，请用「两点标定」标定比例。');
    };
    img.onerror = function () { fpStatus('底图载入失败', true); };
    img.src = dataUrl;
  }
  function fpReadImage(file) {
    if (!file) return;
    var reader = new FileReader();
    reader.onload = function () {
      var url = String(reader.result || '');
      var img = new Image();
      img.onload = function () {
        // 底图最长边限制 1400px，压缩为 JPEG dataURL 随户型入库
        var maxSide = 1400;
        var s = Math.min(1, maxSide / Math.max(img.width, img.height));
        var cw = Math.max(1, Math.round(img.width * s)), ch = Math.max(1, Math.round(img.height * s));
        var cv = document.createElement('canvas');
        cv.width = cw; cv.height = ch;
        cv.getContext('2d').drawImage(img, 0, 0, cw, ch);
        var out = cv.toDataURL('image/jpeg', 0.86);
        fpSetBaseImage(out, cw, ch);
      };
      img.onerror = function () { fpStatus('图片读取失败', true); };
      img.src = url;
    };
    reader.onerror = function () { fpStatus('图片读取失败', true); };
    reader.readAsDataURL(file);
  }
  function fpCalibApply() {
    if (fp.calibPts.length < 2) { fpStatus('请先在画面依次点击两个已知距离的点', true); return; }
    var lenEl = $('fpCalibLen');
    var len = parseFloat((lenEl && lenEl.value) || '0');
    if (!(len > 0)) { fpStatus('请先填写两点的实际距离（米）', true); return; }
    var a = fp.calibPts[0], b = fp.calibPts[1];
    var distM = Math.hypot(b[0] - a[0], b[1] - a[1]);
    if (!(distM > 1e-6)) { fpStatus('两点太近，请重新选点', true); return; }
    var d = fpEnsure();
    var scale = len / distM;
    // 已有墙体/房间等比缩放，保持与底图相对位置
    var i, k;
    for (i = 0; i < d.walls.length; i++) {
      var w = d.walls[i];
      w.x1 *= scale; w.y1 *= scale; w.x2 *= scale; w.y2 *= scale;
    }
    for (i = 0; i < d.rooms.length; i++) {
      var p = d.rooms[i].poly || [];
      for (k = 0; k < p.length; k++) { p[k][0] *= scale; p[k][1] *= scale; }
    }
    d.mpp *= scale;
    fp.calibPts = [];
    fpFitView();
    fpDataChanged();
    var info = $('fpCalibInfo');
    if (info) info.textContent = '已标定：1 像素 ≈ ' + (d.mpp * 1000).toFixed(2) + ' 毫米（1 米 ≈ ' + (1 / d.mpp).toFixed(1) + ' 像素）';
    fpStatus('比例已标定：1 像素 ≈ ' + (d.mpp * 1000).toFixed(2) + ' 毫米');
  }

  /* ---------- DXF 解析（LINE / LWPOLYLINE / POLYLINE+VERTEX） ---------- */
  function fpParseDXF(text, unit) {
    var raw = String(text || '').split(/\r?\n/);
    var pairs = [];
    for (var i = 0; i < raw.length; i++) {
      var s = raw[i].trim();
      if (!/^-?\d+$/.test(s)) continue;
      var code = parseInt(s, 10);
      var val = (i + 1 < raw.length) ? raw[i + 1].trim() : '';
      // 值行也可能是下一个组码行（异常文件保护）
      pairs.push([code, val]);
      i++;
    }
    var entities = [];
    var cur = null;
    for (var p = 0; p < pairs.length; p++) {
      var c = pairs[p][0], v = pairs[p][1];
      if (c === 0) {
        if (cur) entities.push(cur);
        cur = { type: v.toUpperCase(), data: [] };
      } else if (cur) {
        cur.data.push([c, v]);
      }
    }
    if (cur) entities.push(cur);
    function first(e, code) {
      for (var k = 0; k < e.data.length; k++) if (e.data[k][0] === code) return parseFloat(e.data[k][1]);
      return NaN;
    }
    var segs = [];
    var u = (Number(unit) > 0) ? Number(unit) : 1;
    var polyVerts = null;
    for (var e2 = 0; e2 < entities.length; e2++) {
      var ent = entities[e2];
      if (ent.type === 'LINE') {
        var x1 = first(ent, 10), y1 = first(ent, 20), x2 = first(ent, 11), y2 = first(ent, 21);
        if (isFinite(x1) && isFinite(y1) && isFinite(x2) && isFinite(y2)) {
          segs.push({ x1: x1 * u, y1: y1 * u, x2: x2 * u, y2: y2 * u });
        }
      } else if (ent.type === 'LWPOLYLINE') {
        // 顶点按 10(x)/20(y) 成对解析
        var pts = [];
        for (var d2 = 0; d2 < ent.data.length; d2++) {
          if (ent.data[d2][0] !== 10) continue;
          var px = parseFloat(ent.data[d2][1]);
          var py = NaN;
          for (var d3 = d2 + 1; d3 < ent.data.length; d3++) {
            if (ent.data[d3][0] === 10) break;
            if (ent.data[d3][0] === 20) { py = parseFloat(ent.data[d3][1]); break; }
          }
          if (isFinite(px) && isFinite(py)) pts.push([px * u, py * u]);
        }
        for (var q = 0; q + 1 < pts.length; q++) {
          segs.push({ x1: pts[q][0], y1: pts[q][1], x2: pts[q + 1][0], y2: pts[q + 1][1] });
        }
      } else if (ent.type === 'POLYLINE') {
        polyVerts = [];
      } else if (ent.type === 'VERTEX') {
        var vx = first(ent, 10), vy = first(ent, 20);
        if (polyVerts && isFinite(vx) && isFinite(vy)) polyVerts.push([vx * u, vy * u]);
      } else if (ent.type === 'SEQEND') {
        if (polyVerts) {
          for (var q2 = 0; q2 + 1 < polyVerts.length; q2++) {
            segs.push({ x1: polyVerts[q2][0], y1: polyVerts[q2][1], x2: polyVerts[q2 + 1][0], y2: polyVerts[q2 + 1][1] });
          }
        }
        polyVerts = null;
      }
    }
    return segs;
  }
  function fpImportDXF(file) {
    if (!file) return;
    var unitEl = $('fpDxfUnit');
    var unit = parseFloat((unitEl && unitEl.value) || '0.001') || 0.001;
    var reader = new FileReader();
    reader.onload = function () {
      try {
        var segs = fpParseDXF(String(reader.result || ''), unit);
        if (!segs.length) { fpStatus('DXF 中没有找到 LINE / LWPOLYLINE / POLYLINE 实体', true); return; }
        var minU = Infinity, minV = Infinity, maxU = -Infinity, maxV = -Infinity;
        for (var i = 0; i < segs.length; i++) {
          var s = segs[i];
          if (s.x1 < minU) minU = s.x1; if (s.x1 > maxU) maxU = s.x1;
          if (s.y1 < minV) minV = s.y1; if (s.y1 > maxV) maxV = s.y1;
          if (s.x2 < minU) minU = s.x2; if (s.x2 > maxU) maxU = s.x2;
          if (s.y2 < minV) minV = s.y2; if (s.y2 > maxV) maxV = s.y2;
        }
        var cx = (minU + maxU) / 2, cy = (minV + maxV) / 2;
        var b = fpContentBounds();
        var tx = b ? ((b.minU + b.maxU) / 2 - cx) : -cx;
        var ty = b ? ((b.minV + b.maxV) / 2 - cy) : -cy;
        var h = fp.wallH || 2.8, t = fp.wallT || 0.24;
        var added = 0;
        for (var j = 0; j < segs.length; j++) {
          var sg = segs[j];
          if (Math.hypot(sg.x2 - sg.x1, sg.y2 - sg.y1) < 0.05) continue;
          fpAddWall(sg.x1 + tx, sg.y1 + ty, sg.x2 + tx, sg.y2 + ty, t, h);
          added++;
        }
        fpFitView();
        fpDataChanged();
        fpStatus('已从 DXF 导入 ' + added + ' 段墙体（共解析 ' + segs.length + ' 条线）。请核对 DXF 单位设置。');
      } catch (e) {
        fpStatus('DXF 解析失败：' + (e && e.message ? e.message : e), true);
      }
    };
    reader.onerror = function () { fpStatus('DXF 读取失败', true); };
    reader.readAsText(file);
  }

  /* ---------- 从扫描平面图导入房间（真实米制） ---------- */
  function fpImportScanRooms() {
    if (!model) { fpStatus('请先加载现场 3D 模型', true); return; }
    try {
      var d = planState.data;
      if (!d) {
        d = planCompute(model.positions, model.count, model.dims, model.world || model.dims,
          { up: planState.up || 'auto', band: planState.band || 'mid', res: planState.res || 240 });
        planState.data = d;
      }
      if (!d || !d.roomList || !d.roomList.length) {
        fpStatus('扫描平面图中没有识别到封闭房间（可先到「自动制图」调整高度带/栅格后重试）', true);
        return;
      }
      // 与 planCompute 相同：2%–98% 分位求水平原点，把房间栅格换算为真实米
      var P = model.positions, n = model.count;
      var a1 = d.a1, a2 = d.a2, cell = d.cell, GA = d.GA, GB = d.GB;
      var step = Math.max(1, Math.floor(n / 20000));
      var va = [], vb = [];
      for (var i = 0; i < n; i += step) {
        va.push(P[i * 3 + a1]);
        vb.push(P[i * 3 + a2]);
      }
      va.sort(function (x, y) { return x - y; });
      vb.sort(function (x, y) { return x - y; });
      function qp(arr, q) {
        var k = Math.round(q * (arr.length - 1));
        return arr[Math.max(0, Math.min(arr.length - 1, k))];
      }
      var loA = qp(va, 0.02), loB = qp(vb, 0.02);
      var unitM = (model.unitMeters > 0) ? model.unitMeters : 1;
      var fd = fpEnsure();
      var b0 = fpContentBounds();
      var baseU = b0 ? b0.maxU : 0, baseV = b0 ? b0.maxV : 0;
      var added = 0;
      for (var r = 0; r < d.roomList.length; r++) {
        var rminX = GA, rminY = GB, rmaxX = -1, rmaxY = -1;
        for (var gb = 0; gb < GB; gb++) {
          for (var ga = 0; ga < GA; ga++) {
            if (d.inside[gb * GA + ga] !== r) continue;
            if (ga < rminX) rminX = ga; if (ga > rmaxX) rmaxX = ga;
            if (gb < rminY) rminY = gb; if (gb > rmaxY) rmaxY = gb;
          }
        }
        if (rmaxX < 0) continue;
        var u0 = (rminX * cell - 0) * unitM;
        var v0 = (rminY * cell - 0) * unitM;
        var u1 = ((rmaxX + 1) * cell - 0) * unitM;
        var v1 = ((rmaxY + 1) * cell - 0) * unitM;
        // 统一放到现有内容右侧，避免与已有图纸重叠
        fpAddRoomRect(baseU + u0, baseV + v0, baseU + u1, baseV + v1, '区域 ' + (fd.rooms.length + 1));
        added++;
      }
      // loA/loB 仅用于一致性基准；房间相对尺寸正确即可
      fpFitView();
      fpDataChanged();
      fpStatus('已从扫描平面图导入 ' + added + ' 个房间（真实米制）。可在「区域匹配」中与扫描对齐。');
    } catch (e) {
      fpStatus('导入失败：' + (e && e.message ? e.message : e), true);
    }
  }

  /* ---------- 户型保存 / 加载 / 删除 ---------- */
  function fpSourceType() {
    var d = fpEnsure();
    if (d.base_image) return 'image';
    if (d.walls.length || d.rooms.length) return 'manual';
    return 'image';
  }
  function fpNew(silent) {
    fp.curId = ''; fp.name = '';
    fp.data = fpDefaultData();
    fp.img = null;
    fp.wallH = 2.8; fp.wallT = 0.24;
    fp.sel = null; fp.selRoom = '';
    fp.wallA = null; fp.draftRoom = null; fp.calibPts = [];
    fp.match = { tx: 0, tz: 0, rot: 0, scale: 1 };
    fp.matchDirty = false; fp.savedMatch = null;
    fp.assignments = {};
    var n = $('fpName'); if (n) n.value = '';
    var wh = $('fpWallH'); if (wh) wh.value = '2.8';
    var sel = $('fpList'); if (sel && silent) sel.value = '';
    var hint = $('fpSavedHint'); if (hint) hint.textContent = '';
    fpFitView();
    if (!silent) { fpDataChanged(); fpRender(); }
  }
  function fpLoadList(selectId) {
    if (!caseId) return;
    api('/scene/floorplans?case_id=' + encodeURIComponent(caseId)).then(function (res) {
      var list = Array.isArray(res.floorplans) ? res.floorplans : [];
      fp.list = list;
      var sel = $('fpList');
      if (!sel) return;
      sel.innerHTML = '<option value="">（新户型）</option>';
      list.forEach(function (it) {
        var o = document.createElement('option');
        o.value = String(it.id);
        o.textContent = (it.name || '未命名户型') + (it.updated_at ? (' · ' + it.updated_at) : '');
        sel.appendChild(o);
      });
      if (selectId) sel.value = String(selectId);
      else if (fp.curId) sel.value = fp.curId;
    }).catch(function (e) {
      fpStatus('户型列表加载失败：' + (e && e.message ? e.message : e), true);
    });
  }
  function fpLoadOne(id) {
    if (!id) { fpNew(); return; }
    api('/scene/floorplan/get?id=' + encodeURIComponent(id)).then(function (res) {
      if (!res || !res.data) throw new Error('户型数据为空');
      fpNew(true);
      fp.curId = String(res.id);
      fp.name = res.name || '';
      var nameEl = $('fpName'); if (nameEl) nameEl.value = fp.name;
      fp.data = fpDataNormalize(res.data);
      var d = fpEnsure();
      fp.wallH = d.wall_height || 2.8;
      var wh = $('fpWallH'); if (wh) wh.value = String(fp.wallH);
      if (d.base_image) {
        var img = new Image();
        img.onload = function () { fp.img = img; fpFitView(); fpRender(); };
        img.src = d.base_image;
      } else fp.img = null;
      var hint = $('fpSavedHint'); if (hint) hint.textContent = '已保存';
      fpMatchLoadForCurrent();
      fpFitView();
      fpDataChanged();
      fpStatus('已加载户型：' + (fp.name || id));
    }).catch(function (e) {
      fpStatus('加载户型失败：' + (e && e.message ? e.message : e), true);
    });
  }
  function fpSave() {
    if (!caseId) { fpStatus('请先选择案件', true); return; }
    var nameEl = $('fpName');
    fp.name = ((nameEl && nameEl.value) || '').trim() || '未命名户型';
    var d = fpEnsure();
    d.wall_height = fp.wallH || 2.8;
    var body = { case_id: caseId, name: fp.name, source_type: fpSourceType(), data: d };
    if (fp.curId) body.id = fp.curId;
    fpStatus('正在保存户型…');
    api('/scene/floorplan', {
      method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body)
    }).then(function (res) {
      if (!res || res.ok === false) throw new Error((res && (res.error || res.message)) || '保存失败');
      fp.curId = String(res.id || fp.curId);
      var hint = $('fpSavedHint'); if (hint) hint.textContent = '已保存';
      fpStatus('户型已保存到案件：' + fp.name + '（墙 ' + d.walls.length + ' 段 · 房间 ' + d.rooms.length + ' 间）');
      fpLoadList(fp.curId);
      try { assistPush('floorplan_saved'); } catch (e0) {}
    }).catch(function (e) {
      fpStatus('保存失败：' + (e && e.message ? e.message : e), true);
    });
  }
  function fpDelete() {
    if (!fp.curId) { fpStatus('当前户型尚未保存', true); return; }
    if (typeof confirm === 'function' && !confirm('删除已保存的户型及其匹配记录？')) return;
    var id = fp.curId;
    api('/scene/floorplan/delete', {
      method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ id: id })
    }).then(function () {
      fpStatus('户型已删除');
      fpNew();
      fpLoadList();
    }).catch(function (e) {
      fpStatus('删除失败：' + (e && e.message ? e.message : e), true);
    });
  }

  /* ---------- 3D 白模渲染（原生 WebGL） ---------- */
  function fpInitGL() {
    if (!gl || fpProg) return;
    var vs = [
      'attribute vec3 aPos;',
      'uniform mat4 uMVP;',
      'void main(){ gl_Position = uMVP * vec4(aPos, 1.0); }'
    ].join('\n');
    var fs = [
      'precision mediump float;',
      'uniform vec4 uColor;',
      'void main(){ gl_FragColor = uColor; }'
    ].join('\n');
    fpProg = createProgram(vs, fs);
    fpAttrPos = gl.getAttribLocation(fpProg, 'aPos');
    fpUniMVP = gl.getUniformLocation(fpProg, 'uMVP');
    fpUniColor = gl.getUniformLocation(fpProg, 'uColor');
    fpBufWall = gl.createBuffer();
    fpBufFloor = gl.createBuffer();
    fpBufSel = gl.createBuffer();
  }
  function fp2ModelXZ(u, v) {
    var t = fp.match, a = (t.rot || 0) * Math.PI / 180, c = Math.cos(a), s = Math.sin(a);
    var sc = t.scale || 1;
    return [t.tx + sc * (u * c - v * s), t.tz + sc * (u * s + v * c)];
  }
  function fpModelToFp(x, z) {
    var t = fp.match, a = (t.rot || 0) * Math.PI / 180, c = Math.cos(a), s = Math.sin(a);
    var sc = t.scale || 1;
    if (!(Math.abs(sc) > 1e-9)) sc = 1e-9;
    var dx = (x - t.tx) / sc, dz = (z - t.tz) / sc;
    return [dx * c + dz * s, -dx * s + dz * c];
  }
  function fpBaseY() { return model ? (-model.dims.y / 2) : -0.5; }
  function fpPushQuad(out, a, b, c, d) {
    out.push(a[0], a[1], a[2], b[0], b[1], b[2], c[0], c[1], c[2]);
    out.push(a[0], a[1], a[2], c[0], c[1], c[2], d[0], d[1], d[2]);
  }
  function fpWallBox(out, w, baseY, sc) {
    var a = fp2ModelXZ(w.x1, w.y1), b = fp2ModelXZ(w.x2, w.y2);
    var dx = b[0] - a[0], dz = b[1] - a[1];
    var len = Math.hypot(dx, dz);
    if (!(len > 1e-6)) return;
    var hw = ((w.t || 0.24) * sc) / 2;
    var nx = -dz / len * hw, nz = dx / len * hw;
    var y0 = baseY, y1 = baseY + (w.h || 2.8) * sc;
    var c1 = [a[0] + nx, a[1] + nz], c2 = [a[0] - nx, a[1] - nz];
    var c3 = [b[0] - nx, b[1] - nz], c4 = [b[0] + nx, b[1] + nz];
    var p1lo = [c1[0], y0, c1[1]], p1hi = [c1[0], y1, c1[1]];
    var p2lo = [c2[0], y0, c2[1]], p2hi = [c2[0], y1, c2[1]];
    var p3lo = [c3[0], y0, c3[1]], p3hi = [c3[0], y1, c3[1]];
    var p4lo = [c4[0], y0, c4[1]], p4hi = [c4[0], y1, c4[1]];
    fpPushQuad(out, p1lo, p1hi, p4hi, p4lo);   // 侧面1
    fpPushQuad(out, p2lo, p3lo, p3hi, p2hi);   // 侧面2
    fpPushQuad(out, p1lo, p2lo, p3lo, p4lo);   // 端面1
    fpPushQuad(out, p1hi, p4hi, p3hi, p2hi);   // 顶面
  }
  function fpRebuild3D() {
    fpGeom = null;
    if (!gl || !fpProg || !model) return;
    var d = fpEnsure();
    var baseY = fpBaseY();
    var sc = fp.match.scale || 1;
    var walls = [], floors = [], sel = [];
    var i, k;
    for (i = 0; i < d.walls.length; i++) {
      var w = d.walls[i];
      fpWallBox(walls, w, baseY, sc);
      if (fp.sel && fp.sel.type === 'wall' && fp.sel.id === w.id) fpWallBox(sel, w, baseY, sc);
    }
    for (i = 0; i < d.rooms.length; i++) {
      var rm = d.rooms[i];
      var fpIsSel = fp.sel && fp.sel.type === 'room' && fp.sel.id === rm.id;
      var fpIsFocus = fp.focusRoomId && rm.id === fp.focusRoomId;
      // 语义聚焦：其它房间地板透明隐藏，只显示聚焦房间
      if (fp.focusRoomId && !fpIsFocus) continue;
      var tris = fpTriangulate(rm.poly || []);
      var target = (fpIsSel || fpIsFocus) ? sel : floors;
      for (k = 0; k < tris.length; k++) {
        var p = fp2ModelXZ(tris[k][0], tris[k][1]);
        target.push(p[0], baseY + 0.003, p[1]);
      }
    }
    function upload(buf, arr) {
      if (!arr.length) return 0;
      gl.bindBuffer(gl.ARRAY_BUFFER, buf);
      gl.bufferData(gl.ARRAY_BUFFER, new Float32Array(arr), gl.DYNAMIC_DRAW);
      return arr.length / 3;
    }
    fpGeom = { wallN: upload(fpBufWall, walls), floorN: upload(fpBufFloor, floors), selN: upload(fpBufSel, sel) };
  }
  function drawFloorplan3D(mvp) {
    if (!fpGeom || !fpProg) return;
    if (!(fpGeom.wallN || fpGeom.floorN || fpGeom.selN)) return;
    gl.useProgram(fpProg);
    gl.uniformMatrix4fv(fpUniMVP, false, mvp);
    // 关闭其它程序的属性数组，避免跨程序指针校验报错
    if (gAttrPos >= 0) gl.disableVertexAttribArray(gAttrPos);
    if (gAttrColor >= 0) gl.disableVertexAttribArray(gAttrColor);
    if (gAttrGauss >= 0) gl.disableVertexAttribArray(gAttrGauss);
    if (attrPos >= 0) gl.disableVertexAttribArray(attrPos);
    if (attrColor >= 0) gl.disableVertexAttribArray(attrColor);
    if (spAttrPos >= 0 && spAttrPos !== fpAttrPos) gl.disableVertexAttribArray(spAttrPos);
    if (spAttrCovA >= 0 && spAttrCovA !== fpAttrPos) gl.disableVertexAttribArray(spAttrCovA);
    if (spAttrCovB >= 0 && spAttrCovB !== fpAttrPos) gl.disableVertexAttribArray(spAttrCovB);
    if (spAttrColor >= 0 && spAttrColor !== fpAttrPos) gl.disableVertexAttribArray(spAttrColor);
    if (spAttrOp >= 0 && spAttrOp !== fpAttrPos) gl.disableVertexAttribArray(spAttrOp);
    if (spAttrCorner >= 0 && spAttrCorner !== fpAttrPos) gl.disableVertexAttribArray(spAttrCorner);
    if (fpAttrPos >= 0) gl.enableVertexAttribArray(fpAttrPos);
    gl.enable(gl.DEPTH_TEST);
    gl.depthMask(true);
    gl.enable(gl.BLEND);
    gl.blendFunc(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA);
    if (fpGeom.floorN) {
      gl.bindBuffer(gl.ARRAY_BUFFER, fpBufFloor);
      gl.vertexAttribPointer(fpAttrPos, 3, gl.FLOAT, false, 0, 0);
      gl.depthMask(false);
      gl.uniform4f(fpUniColor, 0.42, 0.58, 1.0, (fp.floorAlpha === undefined ? 0.26 : fp.floorAlpha));
      gl.drawArrays(gl.TRIANGLES, 0, fpGeom.floorN);
      gl.depthMask(true);
    }
    if (fpGeom.wallN) {
      gl.bindBuffer(gl.ARRAY_BUFFER, fpBufWall);
      gl.vertexAttribPointer(fpAttrPos, 3, gl.FLOAT, false, 0, 0);
      gl.uniform4f(fpUniColor, 0.80, 0.84, 0.95, (fp.wallAlpha === undefined ? 0.62 : fp.wallAlpha));
      gl.drawArrays(gl.TRIANGLES, 0, fpGeom.wallN);
    }
    if (fpGeom.selN) {
      gl.bindBuffer(gl.ARRAY_BUFFER, fpBufSel);
      gl.vertexAttribPointer(fpAttrPos, 3, gl.FLOAT, false, 0, 0);
      gl.depthMask(false);
      gl.uniform4f(fpUniColor, 1.0, 0.55, 0.16, 0.78);
      gl.drawArrays(gl.TRIANGLES, 0, fpGeom.selN);
      gl.depthMask(true);
    }
    if (fpAttrPos >= 0) gl.disableVertexAttribArray(fpAttrPos);
    gl.disable(gl.BLEND);
  }

  /* ---------- 区域匹配：自动对齐 + 手动修正 ---------- */
  function fpQuantile(arr, q) {
    var a = arr.slice().sort(function (x, y) { return x - y; });
    var k = Math.round(q * (a.length - 1));
    return a[Math.max(0, Math.min(a.length - 1, k))];
  }
  function fpScanSamplePts(maxN) {
    if (!model) return null;
    if (fp.scan && fp.scan.model === model) return fp.scan;
    var P = model.positions, C = model.colors, n = model.count;
    var step = Math.max(1, Math.floor(n / (maxN || 30000)));
    var xs = [], zs = [], cs = [];
    for (var i = 0; i < n; i += step) {
      xs.push(P[i * 3]);
      zs.push(P[i * 3 + 2]);
      if (C) {
        cs.push('rgb(' + Math.round(Math.max(0, Math.min(1, C[i * 3])) * 255) + ',' +
          Math.round(Math.max(0, Math.min(1, C[i * 3 + 1])) * 255) + ',' +
          Math.round(Math.max(0, Math.min(1, C[i * 3 + 2])) * 255) + ')');
      } else cs.push('rgba(60,80,120,0.7)');
    }
    fp.scan = { model: model, xs: xs, zs: zs, cs: cs };
    return fp.scan;
  }
  function fpScanOccupancy(sc) {
    var loX = fpQuantile(sc.xs, 0.02), hiX = fpQuantile(sc.xs, 0.98);
    var loZ = fpQuantile(sc.zs, 0.02), hiZ = fpQuantile(sc.zs, 0.98);
    var N = 96;
    var cell = Math.max(hiX - loX, hiZ - loZ, 1e-6) / N;
    var grid = new Uint8Array(N * N);
    var i, x, z;
    for (i = 0; i < sc.xs.length; i++) {
      var gx = Math.floor((sc.xs[i] - loX) / cell), gz = Math.floor((sc.zs[i] - loZ) / cell);
      if (gx < 0 || gz < 0 || gx >= N || gz >= N) continue;
      grid[gz * N + gx] = 1;
    }
    var dg = new Uint8Array(N * N);
    for (z = 0; z < N; z++) {
      for (x = 0; x < N; x++) {
        if (!grid[z * N + x]) continue;
        for (var dz = -1; dz <= 1; dz++) {
          for (var dx = -1; dx <= 1; dx++) {
            var xx = x + dx, zz = z + dz;
            if (xx >= 0 && zz >= 0 && xx < N && zz < N) dg[zz * N + xx] = 1;
          }
        }
      }
    }
    return { grid: dg, loX: loX, loZ: loZ, cell: cell, N: N };
  }
  function fpEdgeSegments(d) {
    var segs = [];
    var i, k;
    for (i = 0; i < d.walls.length; i++) {
      var w = d.walls[i];
      segs.push([w.x1, w.y1, w.x2, w.y2]);
    }
    if (!segs.length) {
      for (i = 0; i < d.rooms.length; i++) {
        var poly = d.rooms[i].poly || [];
        for (k = 0; k < poly.length; k++) {
          var a = poly[k], b = poly[(k + 1) % poly.length];
          segs.push([a[0], a[1], b[0], b[1]]);
        }
      }
    }
    return segs;
  }
  function fpAlignScore(d, t, occ) {
    var saved = fp.match;
    fp.match = t;
    var segs = fpEdgeSegments(d);
    var total = 0, hit = 0;
    for (var i = 0; i < segs.length; i++) {
      var sg = segs[i];
      var L = Math.hypot(sg[2] - sg[0], sg[3] - sg[1]);
      var steps = Math.max(1, Math.round(L / 0.2));
      for (var s = 0; s <= steps; s++) {
        var u = sg[0] + (sg[2] - sg[0]) * s / steps, v = sg[1] + (sg[3] - sg[1]) * s / steps;
        var p = fp2ModelXZ(u, v);
        total++;
        var gx = Math.floor((p[0] - occ.loX) / occ.cell), gz = Math.floor((p[1] - occ.loZ) / occ.cell);
        if (gx >= 0 && gz >= 0 && gx < occ.N && gz < occ.N && occ.grid[gz * occ.N + gx]) hit++;
      }
    }
    fp.match = saved;
    return total ? hit / total : 0;
  }
  function fpAutoAlign() {
    if (!model) { fpStatus('请先加载现场 3D 模型', true); return null; }
    var d = fpEnsure();
    if (!d.walls.length && !d.rooms.length) { fpStatus('请先绘制或导入户型墙体/房间', true); return null; }
    var sc = fpScanSamplePts(20000);
    var loX = fpQuantile(sc.xs, 0.02), hiX = fpQuantile(sc.xs, 0.98);
    var loZ = fpQuantile(sc.zs, 0.02), hiZ = fpQuantile(sc.zs, 0.98);
    var scx = (loX + hiX) / 2, scz = (loZ + hiZ) / 2;
    var sex = Math.max(1e-6, hiX - loX), sez = Math.max(1e-6, hiZ - loZ);
    // 扫描点平面主轴方向（协方差）
    var mx = 0, mz = 0, cnt = sc.xs.length, i;
    for (i = 0; i < cnt; i++) { mx += sc.xs[i]; mz += sc.zs[i]; }
    mx /= cnt; mz /= cnt;
    var sxx = 0, szz = 0, sxz = 0;
    for (i = 0; i < cnt; i++) {
      var ddx = sc.xs[i] - mx, ddz = sc.zs[i] - mz;
      sxx += ddx * ddx; szz += ddz * ddz; sxz += ddx * ddz;
    }
    var thetaScan = 0.5 * Math.atan2(2 * sxz, sxx - szz);
    var b = fpContentBounds();
    if (!b) { fpStatus('户型为空', true); return null; }
    var fcx = (b.minU + b.maxU) / 2, fcy = (b.minV + b.maxV) / 2;
    var feu = Math.max(1e-6, b.maxU - b.minU), fev = Math.max(1e-6, b.maxV - b.minV);
    var occ = fpScanOccupancy(sc);
    function makeCand(rotDeg) {
      var a = rotDeg * Math.PI / 180, c = Math.cos(a), s = Math.sin(a);
      var eu = Math.abs(feu * c) + Math.abs(fev * s);
      var ev = Math.abs(feu * s) + Math.abs(fev * c);
      var scl = (sex / eu + sez / ev) / 2;
      return {
        tx: scx - scl * (fcx * c - fcy * s),
        tz: scz - scl * (fcx * s + fcy * c),
        rot: rotDeg, scale: scl
      };
    }
    var best = null;
    for (var k = 0; k < 4; k++) {
      var cand = makeCand(-thetaScan * 180 / Math.PI + k * 90);
      var score = fpAlignScore(d, cand, occ);
      if (!best || score > best.score) { best = cand; best.score = score; }
    }
    // 在最优朝向附近细搜（±40°，步长 5°），兼容非正交布局
    var baseRot = best.rot;
    for (var dg2 = -8; dg2 <= 8; dg2++) {
      if (!dg2) continue;
      var cand2 = makeCand(baseRot + dg2 * 5);
      var score2 = fpAlignScore(d, cand2, occ);
      if (score2 > best.score) { best = cand2; best.score = score2; }
    }
    var rotN = ((best.rot + 180) % 360 + 360) % 360 - 180;
    fp.match = { tx: best.tx, tz: best.tz, rot: rotN, scale: best.scale };
    fp.matchDirty = true;
    fpTouch();
    fpSyncMatchInputs();
    fpRenderMatchRooms();
    fpMatchRender();
    fpStatus('自动对齐完成：旋转 ' + Math.round(fp.match.rot) + '°，缩放 ' + fp.match.scale.toFixed(3) +
      '，墙线贴合度约 ' + Math.round(best.score * 100) + '%。可拖动/滑杆手动微调。');
    try { assistPush('auto_aligned', { align_score: Math.round(best.score * 100) }); } catch (e0) {}
    return best;
  }
  function fpMatchReset() {
    fp.match = { tx: 0, tz: 0, rot: 0, scale: 1 };
    fp.matchDirty = true;
    fpTouch();
    fpSyncMatchInputs();
    fpRenderMatchRooms();
    fpMatchRender();
    fpStatus('已重置对齐变换');
  }
  function fpSetMatchRot(newRot) {
    var t = fp.match;
    var b = fpContentBounds();
    var cu = b ? (b.minU + b.maxU) / 2 : 0, cvv = b ? (b.minV + b.maxV) / 2 : 0;
    var pBefore = fp2ModelXZ(cu, cvv);
    t.rot = newRot;
    var pAfter = fp2ModelXZ(cu, cvv);
    t.tx += pBefore[0] - pAfter[0];
    t.tz += pBefore[1] - pAfter[1];
    fpMatchChanged();
  }
  function fpSetMatchScale(newScale) {
    if (!(newScale > 0.01)) return;
    var t = fp.match;
    var b = fpContentBounds();
    var cu = b ? (b.minU + b.maxU) / 2 : 0, cvv = b ? (b.minV + b.maxV) / 2 : 0;
    var pBefore = fp2ModelXZ(cu, cvv);
    t.scale = newScale;
    var pAfter = fp2ModelXZ(cu, cvv);
    t.tx += pBefore[0] - pAfter[0];
    t.tz += pBefore[1] - pAfter[1];
    fpMatchChanged();
  }
  function fpMatchChanged() {
    fp.matchDirty = true;
    fpTouch();
    fpSyncMatchInputs();
    fpRenderMatchRooms();
    if (fp.tab === 'match') fpMatchRender();
  }
  function fpSyncMatchInputs() {
    var r = $('fpmRot'), s = $('fpmScale');
    if (r) {
      var rot = Math.round(((fp.match.rot + 180) % 360 + 360) % 360 - 180);
      r.value = String(rot);
    }
    if (s) s.value = String(Math.max(30, Math.min(300, Math.round((fp.match.scale || 1) * 100))));
  }
  function fpMatchRender() {
    if (!fp.open || fp.tab !== 'match') return;
    if (!fpSyncCanvas()) return;
    var ctx = fpCtx, cv = fpCanvasEl;
    var w = cv.clientWidth, h = cv.clientHeight;
    ctx.clearRect(0, 0, w, h);
    ctx.fillStyle = '#eef2f9';
    ctx.fillRect(0, 0, w, h);
    fpDrawPlan2D(ctx, w, h, true);
    // 扫描点投影（模型归一化 → 户型米）
    var sc = fpScanSamplePts(14000);
    if (sc && model) {
      for (var i = 0; i < sc.xs.length; i++) {
        var q = fpModelToFp(sc.xs[i], sc.zs[i]);
        var p = fpViewToScreen(q[0], q[1]);
        if (p[0] < 0 || p[1] < 0 || p[0] > w || p[1] > h) continue;
        ctx.fillStyle = sc.cs[i];
        ctx.fillRect(p[0] - 1, p[1] - 1, 2.2, 2.2);
      }
    }
    // 覆盖度文字
    var d = fpEnsure();
    var txt = '房间 ' + d.rooms.length + ' 间';
    if (sc && model) txt += ' · 扫描采样 ' + sc.xs.length + ' 点';
    var el = $('fpmStat');
    if (el) el.textContent = txt + '\n' + (fp.matchDirty ? '（有未保存的调整）' : '');
  }
  function fpAnnsInRoom(rm) {
    var out = [];
    for (var i = 0; i < annotations.length; i++) {
      var a = annotations[i];
      var p = annToModel(a);
      var q = fpModelToFp(p[0], p[2]);
      if (fpPointInPoly(rm.poly, q[0], q[1])) out.push(a);
    }
    return out;
  }
  function fpRoomCoverage(rm, scan) {
    if (!scan || !model || !scan.xs.length) return 0;
    var inC = 0;
    for (var i = 0; i < scan.xs.length; i++) {
      var q = fpModelToFp(scan.xs[i], scan.zs[i]);
      if (fpPointInPoly(rm.poly, q[0], q[1])) inC++;
    }
    return Math.round(inC * 1000 / scan.xs.length) / 10;
  }
  function fpRenderMatchRooms() {
    var d = fpEnsure();
    var el = $('fpmRoomList');
    var cnt = $('fpmRoomCount');
    if (cnt) cnt.textContent = d.rooms.length ? ('共 ' + d.rooms.length + ' 间') : '';
    if (!el) return;
    el.innerHTML = '';
    if (!d.rooms.length) {
      el.innerHTML = '<div class="plan-stat">暂无房间，请先在「图纸编辑」中绘制</div>';
      fpRenderRoomDetail();
      return;
    }
    var scan = fpScanSamplePts(14000);
    d.rooms.forEach(function (rm) {
      var row = document.createElement('div');
      row.className = 'fp-room-item' + (fp.selRoom === rm.id ? ' on' : '');
      var nm = document.createElement('span');
      nm.style.flex = '1';
      nm.textContent = rm.name || '房间';
      var meta = document.createElement('span');
      meta.className = 'fp-room-meta';
      var asg = fp.assignments[rm.id] || {};
      var cov = fpRoomCoverage(rm, scan);
      meta.textContent = fpRoomAreaText(rm) + ' · 点 ' + cov + '%' + ((asg.photos && asg.photos.length) ? (' · 照 ' + asg.photos.length) : '');
      row.appendChild(nm); row.appendChild(meta);
      row.addEventListener('click', function () {
        fp.selRoom = rm.id;
        fp.sel = { type: 'room', id: rm.id };
        fpTouch();
        fpRenderMatchRooms();
        if (fp.tab === 'match') fpMatchRender();
      });
      el.appendChild(row);
    });
    fpRenderRoomDetail();
  }
  function fpRenderRoomDetail() {
    var el = $('fpmRoomDetail');
    if (!el) return;
    var d = fpEnsure();
    var rm = null;
    for (var i = 0; i < d.rooms.length; i++) if (d.rooms[i].id === fp.selRoom) rm = d.rooms[i];
    if (!rm) {
      el.textContent = '点击上方房间查看匹配详情';
      return;
    }
    var scan = fpScanSamplePts(14000);
    var cov = fpRoomCoverage(rm, scan);
    var anns = fpAnnsInRoom(rm);
    var asg = fp.assignments[rm.id] || (fp.assignments[rm.id] = { photos: [] });
    if (!Array.isArray(asg.photos)) asg.photos = [];
    el.innerHTML = '';
    var head = document.createElement('div');
    head.textContent = rm.name + '：' + fpRoomAreaText(rm) + ' · 扫描点覆盖 ' + cov + '%\n自动归属标注 ' + anns.length + ' 条' +
      (anns.length ? '：' + anns.map(function (a) { return a.label || a.kind; }).slice(0, 6).join('、') : '');
    el.appendChild(head);
    if (!fp.photos.length) {
      var p0 = document.createElement('div');
      p0.textContent = '案件暂无可用照片（证物照片入库后自动出现在此）';
      el.appendChild(p0);
      return;
    }
    var lab = document.createElement('div');
    lab.textContent = '照片归属（勾选关联到本房间）：';
    el.appendChild(lab);
    fp.photos.forEach(function (ph) {
      var row = document.createElement('label');
      row.className = 'fp-photo-item';
      var cb = document.createElement('input');
      cb.type = 'checkbox';
      cb.checked = asg.photos.some(function (x) { return x.id === ph.id; });
      cb.addEventListener('change', function () {
        if (cb.checked) {
          if (!asg.photos.some(function (x) { return x.id === ph.id; })) asg.photos.push({ id: ph.id, name: ph.label, url: ph.url || '' });
        } else {
          asg.photos = asg.photos.filter(function (x) { return x.id !== ph.id; });
        }
        fp.matchDirty = true;
        fpTouch();
        fpRenderMatchRooms();
      });
      row.appendChild(cb);
      row.appendChild(document.createTextNode(ph.label));
      el.appendChild(row);
    });
  }
  function fpLoadPhotos() {
    if (!caseId) return;
    var out = [];
    var p1 = api('/scene/annotations?case_id=' + encodeURIComponent(caseId)).then(function (res) {
      var list = Array.isArray(res.annotations) ? res.annotations : [];
      list.forEach(function (a) {
        var kind = String(a.kind || '');
        var mt = String(a.media_type || '');
        if ((a.media_url && mt.indexOf('image') >= 0) || kind === '照片' || kind === 'photo') {
          out.push({ id: 'ann:' + a.id, label: (a.label || kind || '照片'), url: a.media_url || '' });
        }
      });
    }).catch(function () {});
    var p2 = fetch(FP_INGEST + '/ingest/list?case_id=' + encodeURIComponent(caseId), { cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(function (res) {
        var list = Array.isArray(res.files) ? res.files : [];
        list.forEach(function (f) {
          if (String(f.mime || '').toLowerCase().indexOf('image/') !== 0) return;
          out.push({ id: 'file:' + f.id, label: f.title || f.name || '照片', url: FP_INGEST + '/ingest/file?name=' + encodeURIComponent(f.name || '') });
        });
      }).catch(function () {});
    Promise.all([p1, p2]).then(function () {
      fp.photos = out;
      if (fp.tab === 'match') fpRenderRoomDetail();
    });
  }
  function fpMatchLoadForCurrent() {
    if (!caseId || !fp.curId) {
      fp.match = { tx: 0, tz: 0, rot: 0, scale: 1 };
      fp.assignments = {};
      fp.savedMatch = null;
      fpSyncMatchInputs();
      return;
    }
    var q = '/scene/matches?case_id=' + encodeURIComponent(caseId) + '&floorplan_id=' + encodeURIComponent(fp.curId) +
      (mainModelId ? '&model_id=' + encodeURIComponent(mainModelId) : '');
    api(q).then(function (res) {
      var list = Array.isArray(res.matches) ? res.matches : [];
      var m = list[0];
      if (m && m.data) {
        var md = m.data;
        if (md.transform) {
          fp.match = {
            tx: Number(md.transform.tx) || 0, tz: Number(md.transform.tz) || 0,
            rot: Number(md.transform.rot) || 0,
            scale: Number(md.transform.scale) > 0 ? Number(md.transform.scale) : 1
          };
        }
        fp.assignments = (md.assignments && typeof md.assignments === 'object') ? md.assignments : {};
        fp.savedMatch = m.id;
        fp.matchDirty = false;
      }
      fpTouch();
      fpSyncMatchInputs();
      fpRenderMatchRooms();
      if (fp.tab === 'match') fpMatchRender();
    }).catch(function () {});
  }
  function fpMatchSave() {
    if (!caseId) { fpStatus('请先选择案件', true); return; }
    if (!fp.curId) { fpStatus('请先在「图纸编辑」保存户型', true); return; }
    var d = fpEnsure();
    // 汇总每个房间的自动归属标注（按当前对齐变换计算）
    for (var i = 0; i < d.rooms.length; i++) {
      var rm = d.rooms[i];
      var asg = fp.assignments[rm.id] || (fp.assignments[rm.id] = { photos: [] });
      if (!Array.isArray(asg.photos)) asg.photos = [];
      asg.ann = fpAnnsInRoom(rm).map(function (a) { return a.id; });
    }
    var data = {
      transform: { tx: fp.match.tx, tz: fp.match.tz, rot: fp.match.rot, scale: fp.match.scale },
      assignments: fp.assignments,
      saved_at: new Date().toISOString()
    };
    fpStatus('正在保存匹配…');
    api('/scene/match', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ case_id: caseId, floorplan_id: fp.curId, model_id: mainModelId || '', data: data })
    }).then(function (res) {
      if (!res || res.ok === false) throw new Error((res && (res.error || res.message)) || '保存失败');
      fp.savedMatch = res.id || true;
      fp.matchDirty = false;
      fpStatus('区域匹配结果已保存到案件');
      fpMatchRender();
      try { assistPush('match_saved'); } catch (e0) {}
    }).catch(function (e) {
      fpStatus('保存匹配失败：' + (e && e.message ? e.message : e), true);
    });
  }

  /* ---------- 面板开关 / 页签 ---------- */
  function fpSetTab(tab) {
    fp.tab = tab === 'match' ? 'match' : 'edit';
    var tabs = document.querySelectorAll('#fpTabs button');
    for (var i = 0; i < tabs.length; i++) {
      tabs[i].classList.toggle('on', tabs[i].getAttribute('data-fptab') === fp.tab);
    }
    var editEls = document.querySelectorAll('#floorplanLayer .fp-edit-only');
    var matchEls = document.querySelectorAll('#floorplanLayer .fp-match-only');
    for (var j = 0; j < editEls.length; j++) editEls[j].style.display = (fp.tab === 'edit') ? '' : 'none';
    for (var k = 0; k < matchEls.length; k++) matchEls[k].style.display = (fp.tab === 'match') ? '' : 'none';
    if (fp.tab === 'match') {
      if (!fp.savedMatch && fp.curId && caseId) fpMatchLoadForCurrent();
      fpSyncMatchInputs();
      fpRenderMatchRooms();
      fpMatchRender();
    } else {
      fpRender();
    }
  }
  function fpOpen() {
    fpCanvasEl = fpCanvasEl || $('fpCanvas');
    var layer = $('floorplanLayer');
    if (!layer) return;
    /* 同上：先退出浏览器级全屏，避免户型图弹窗被全屏层遮挡 */
    try { if (document.fullscreenElement && document.exitFullscreen) { var _ff = document.exitFullscreen(); if (_ff && _ff.catch) _ff.catch(function () {}); } } catch (eF2) {}
    fpEnsure();
    layer.classList.add('show');
    fp.open = true;
    if (opened) stopLoop();
    if (caseId) { fpLoadList(); fpLoadPhotos(); }
    fpSetTab(fp.tab || 'edit');
    fpGeomDirty = true;
    dirty = true;
    try { assistPush('floorplan_open'); } catch (e0) {}
  }
  function fpClose() {
    var l = $('floorplanLayer');
    if (l) l.classList.remove('show');
    fp.open = false;
    if (opened) startLoop();
  }
  function fpOnCaseChange() {
    fpNew(true);
    if (fp.open) {
      fpLoadList();
      fpLoadPhotos();
      fpRender();
    }
  }

  /* ---------- 画布交互 ---------- */
  function fpBindEvents() {
    fpCanvasEl = $('fpCanvas');
    if (!fpCanvasEl) return;
    fpCanvasEl.addEventListener('contextmenu', function (e) { e.preventDefault(); });
    fpCanvasEl.addEventListener('wheel', function (e) {
      if (!fp.open) return;
      e.preventDefault();
      var pt = fpCanvasPoint(e);
      var f = Math.exp((e.deltaY || 0) * -0.0012);
      if (fp.tab === 'match') {
        // 匹配视图：以光标处为不动点缩放户型/扫描的相对比例
        var q0 = fpScreenToView(pt[0], pt[1]);
        var p0 = fp2ModelXZ(q0[0], q0[1]);
        var t = fp.match;
        var ns = Math.max(0.05, Math.min(20, (t.scale || 1) * f));
        t.scale = ns;
        t.tx = p0[0] - ns * (q0[0] * Math.cos(t.rot * Math.PI / 180) - q0[1] * Math.sin(t.rot * Math.PI / 180));
        t.tz = p0[1] - ns * (q0[0] * Math.sin(t.rot * Math.PI / 180) + q0[1] * Math.cos(t.rot * Math.PI / 180));
        fpMatchChanged();
        return;
      }
      var before = fpScreenToView(pt[0], pt[1]);
      fp.view.k = Math.max(4, Math.min(4000, fp.view.k * f));
      var after = fpScreenToView(pt[0], pt[1]);
      fp.view.ox += (after[0] - before[0]) * fp.view.k;
      fp.view.oy += (after[1] - before[1]) * fp.view.k;
      fpRender();
    }, { passive: false });
    fpCanvasEl.addEventListener('mousedown', function (e) {
      if (!fp.open) return;
      var pt = fpCanvasPoint(e);
      if (e.button === 2) {
        fp.wallA = null; fp.calibPts = []; fp.draftRoom = null; fp.drag = null;
        fpRender();
        return;
      }
      if (e.button !== 0) return;
      if (fp.tab === 'match') {
        fp.drag = { mode: 'matchpan', x: pt[0], y: pt[1] };
        return;
      }
      var v = fpScreenToView(pt[0], pt[1]);
      if (fp.tool === 'wall') {
        var sp = fpSnap(v[0], v[1]);
        if (!fp.wallA) {
          fp.wallA = sp;
        } else {
          fpAddWall(fp.wallA[0], fp.wallA[1], sp[0], sp[1], fp.wallT, fp.wallH);
          fp.wallA = null;
          fpDataChanged();
        }
        fpRender();
        return;
      }
      if (fp.tool === 'room') {
        fp.draftRoom = { u0: v[0], v0: v[1], u1: v[0], v1: v[1] };
        fp.drag = { mode: 'rect' };
        return;
      }
      if (fp.tool === 'calib') {
        fp.calibPts.push([v[0], v[1]]);
        if (fp.calibPts.length > 2) fp.calibPts = fp.calibPts.slice(-2);
        if (fp.calibPts.length === 2) fpCalibApply();
        fpRender();
        return;
      }
      // 选择工具：命中选中，否则平移
      var hit = fpHitTest(pt[0], pt[1]);
      if (hit) {
        fp.sel = hit;
        fpRenderRoomList();
        if (hit.type === 'wall') {
          var w = null;
          var d = fpEnsure();
          for (var wi = 0; wi < d.walls.length; wi++) if (d.walls[wi].id === hit.id) w = d.walls[wi];
          if (w) fp.drag = { mode: 'movewall', w: w, u: v[0], v: v[1], ox1: w.x1, oy1: w.y1, ox2: w.x2, oy2: w.y2 };
        } else if (hit.type === 'room') {
          var d2 = fpEnsure();
          var rm = null;
          for (var ri = 0; ri < d2.rooms.length; ri++) if (d2.rooms[ri].id === hit.id) rm = d2.rooms[ri];
          if (rm) fp.drag = { mode: 'movepoly', rm: rm, u: v[0], v: v[1], poly: rm.poly.map(function (p) { return [p[0], p[1]]; }) };
        }
        fpRender();
      } else {
        fp.sel = null;
        fp.drag = { mode: 'pan', x: pt[0], y: pt[1], ox: fp.view.ox, oy: fp.view.oy };
        fpRenderRoomList();
        fpRender();
      }
    });
    fpCanvasEl.addEventListener('mousemove', function (e) {
      if (!fp.open) return;
      var pt = fpCanvasPoint(e);
      fp.hover = fpScreenToView(pt[0], pt[1]);
      if (fp.drag) {
        if (fp.drag.mode === 'matchpan') {
          var du = (pt[0] - fp.drag.x) / fp.view.k, dv = (pt[1] - fp.drag.y) / fp.view.k;
          fp.drag.x = pt[0]; fp.drag.y = pt[1];
          var t = fp.match, sc = t.scale || 1, a = (t.rot || 0) * Math.PI / 180;
          var c = Math.cos(a), s = Math.sin(a);
          t.tx -= sc * (du * c - dv * s);
          t.tz -= sc * (du * s + dv * c);
          fp.matchDirty = true;
          fpTouch();
          fpMatchRender();
          return;
        }
        if (fp.drag.mode === 'pan') {
          fp.view.ox = fp.drag.ox + (pt[0] - fp.drag.x);
          fp.view.oy = fp.drag.oy + (pt[1] - fp.drag.y);
          fpRender();
          return;
        }
        if (fp.drag.mode === 'rect' && fp.draftRoom) {
          var v2 = fpScreenToView(pt[0], pt[1]);
          fp.draftRoom.u1 = v2[0]; fp.draftRoom.v1 = v2[1];
          fpRender();
          return;
        }
        if (fp.drag.mode === 'movewall') {
          var v3 = fpScreenToView(pt[0], pt[1]);
          var dx = v3[0] - fp.drag.u, dy = v3[1] - fp.drag.v;
          var w2 = fp.drag.w;
          w2.x1 = fp.drag.ox1 + dx; w2.y1 = fp.drag.oy1 + dy;
          w2.x2 = fp.drag.ox2 + dx; w2.y2 = fp.drag.oy2 + dy;
          fpGeomDirty = true; dirty = true;
          fpRender();
          return;
        }
        if (fp.drag.mode === 'movepoly') {
          var v4 = fpScreenToView(pt[0], pt[1]);
          var dx2 = v4[0] - fp.drag.u, dy2 = v4[1] - fp.drag.v;
          var rm2 = fp.drag.rm;
          for (var pk = 0; pk < rm2.poly.length; pk++) {
            rm2.poly[pk][0] = fp.drag.poly[pk][0] + dx2;
            rm2.poly[pk][1] = fp.drag.poly[pk][1] + dy2;
          }
          fpGeomDirty = true; dirty = true;
          fpRender();
          return;
        }
      }
      if (fp.tab === 'edit' && (fp.wallA || fp.tool === 'wall')) fpRender();
    });
    window.addEventListener('mouseup', function () {
      if (!fp.drag) return;
      var mode = fp.drag.mode;
      fp.drag = null;
      if (mode === 'rect' && fp.draftRoom) {
        var r = fp.draftRoom;
        fp.draftRoom = null;
        var rm = fpAddRoomRect(r.u0, r.v0, r.u1, r.v1);
        if (!rm) fpStatus('房间太小，请拖拽出更大的矩形', true);
        fpDataChanged();
      } else if (mode === 'movewall' || mode === 'movepoly' || mode === 'matchpan') {
        fp.matchDirty = fp.matchDirty || (mode === 'matchpan');
        fpDataChanged();
        if (fp.tab === 'match') fpMatchRender();
      }
    });
    window.addEventListener('resize', function () {
      if (fp.open) { if (fp.tab === 'match') fpMatchRender(); else fpRender(); }
    });
  }

  /* ================= 语义智能层：界面指令 / 动态现场还原 / 主动建议 =================
   * 大模型（/agent/chat 或 bridge chat）理解自然语言后调用 ui_scene_action，
   * 后端把动作写入 agent_ui_commands，本模块轮询执行并回执；
   * 同时把界面状态快照推给 /agent/assist/context 获取主动建议。
   */
  fp.wallAlpha = 0.62;
  fp.floorAlpha = 0.26;
  fp.focusRoomId = '';

  /* ---------- 动态现场还原（嫌疑人动作 / 碰撞 / 血迹 / 证物运动 推演回放） ---------- */
  var dyn = { script: null, playing: false, t: 0, duration: 10, lastTs: 0, posBuf: null, colBuf: null };
  function dynParse(script) {
    if (typeof script === 'string') {
      try { script = JSON.parse(script); } catch (e) { return null; }
    }
    if (!script || typeof script !== 'object') return null;
    var actors = Array.isArray(script.actors) ? script.actors : [];
    var events = Array.isArray(script.events) ? script.events : [];
    var dur = Number(script.duration) > 0 ? Number(script.duration) : 10;
    return {
      duration: dur, actors: actors, events: events,
      branch: script.branch || null, branches: Array.isArray(script.branches) ? script.branches : null,
      provenance: script.provenance || null, meta: script.meta || null,
      summary: script.summary || '', instruction: script.instruction || ''
    };
  }
  function dynHexColor(s) {
    var m = /^#?([0-9a-f]{6})$/i.exec(String(s || ''));
    if (!m) return [1, 0.35, 0.4];
    var v = parseInt(m[1], 16);
    return [((v >> 16) & 255) / 255, ((v >> 8) & 255) / 255, (v & 255) / 255];
  }
  function dynSetScript(script, autoplay) {
    var s = dynParse(script);
    if (!s) { status('动态还原脚本格式无效', true); return false; }
    dyn.script = s;
    dyn.duration = s.duration;
    dyn.t = 0;
    dyn.lastTs = 0;
    dyn.playing = !!autoplay;
    var panel = $('s3DynPanel'); if (panel) { hideToolPanels('s3DynPanel'); panel.classList.add('show'); }
    var ta = $('s3DynScript');
    if (ta) ta.value = typeof script === 'string' ? script : JSON.stringify(s, null, 2);
    var sl = $('s3DynTime'); if (sl) { sl.max = String(Math.round(dyn.duration * 10) / 10); sl.value = '0'; }
    var st = $('s3DynState'); if (st) st.textContent = dyn.playing ? '播放中' : '已载入';
    dirty = true;
    status('动态现场还原' + (dyn.playing ? '播放中' : '已载入') + '：' + s.actors.length + ' 个主体 · ' + s.events.length + ' 个事件');
    return true;
  }
  function dynStop() {
    dyn.playing = false;
    var st = $('s3DynState'); if (st) st.textContent = '已暂停';
    dirty = true;
    status('动态还原已暂停');
  }
  function dynClear() {
    dyn.script = null; dyn.playing = false; dyn.t = 0; dyn.lastTs = 0;
    var st = $('s3DynState'); if (st) st.textContent = '未载入';
    dirty = true;
  }
  function dynActorPos(actor, t) {
    var path = Array.isArray(actor.path) ? actor.path : [];
    if (!path.length) return null;
    if (path.length === 1) return path[0];
    var t0 = Number(actor.t0) || 0;
    var t1 = Number(actor.t1) > 0 ? Number(actor.t1) : dyn.duration;
    var f = (t - t0) / Math.max(1e-6, (t1 - t0));
    f = Math.max(0, Math.min(1, f));
    var seg = f * (path.length - 1);
    var i = Math.min(path.length - 2, Math.floor(seg));
    var k = seg - i;
    var a = path[i], b = path[i + 1];
    return [Number(a[0]) + (Number(b[0]) - Number(a[0])) * k, Number(a[1]) + (Number(b[1]) - Number(a[1])) * k];
  }
  function drawDynamic(mvp, dpr) {
    if (!dyn.script || !model || !prog) return;
    if (gl && !dyn.posBuf) { dyn.posBuf = gl.createBuffer(); dyn.colBuf = gl.createBuffer(); }
    if (!dyn.posBuf) return;
    var P = [], C = [];
    var dims = model.dims;
    var baseY = -dims.y / 2;
    var midY = baseY + dims.y * 0.45;
    var i, k;
    for (i = 0; i < dyn.script.actors.length; i++) {
      var ac = dyn.script.actors[i];
      var col = dynHexColor(ac.color);
      var path = Array.isArray(ac.path) ? ac.path : [];
      // 轨迹点（暗色，标出路径）
      for (k = 0; k < path.length; k++) {
        P.push((Number(path[k][0]) - 0.5) * dims.x, baseY + 0.01 * dims.y, (Number(path[k][1]) - 0.5) * dims.z);
        C.push(col[0] * 0.5, col[1] * 0.5, col[2] * 0.5);
      }
      var cur = dynActorPos(ac, dyn.t);
      if (cur) {
        // 主体当前位置（竖直三点柱）
        for (var r = 0; r < 3; r++) {
          P.push((Number(cur[0]) - 0.5) * dims.x, midY + (r - 1) * dims.y * 0.12, (Number(cur[1]) - 0.5) * dims.z);
          C.push(col[0], col[1], col[2]);
        }
      }
    }
    for (i = 0; i < dyn.script.events.length; i++) {
      var ev = dyn.script.events[i];
      var te = Number(ev.t) || 0;
      if (te > dyn.t + 0.001) continue;   // 事件按时间先后出现
      var pos = Array.isArray(ev.pos) ? ev.pos : [0.5, 0.5];
      var ec = dynHexColor(ev.color || (ev.type === 'blood' ? '#c0182a' : (ev.type === 'strike' ? '#ffd23e' : '#ff7a3c')));
      P.push((Number(pos[0]) - 0.5) * dims.x, baseY + dims.y * 0.5, (Number(pos[1]) - 0.5) * dims.z);
      C.push(ec[0], ec[1], ec[2]);
    }
    if (!P.length) return;
    gl.useProgram(prog);
    gl.uniformMatrix4fv(uniMVP, false, mvp);
    gl.uniform3f(uniMulPoint, 1, 1, 1);
    gl.uniform3f(uniAddPoint, 0, 0, 0);
    setClipUniform(uniClip, null);
    if (gAttrPos >= 0) gl.disableVertexAttribArray(gAttrPos);
    if (gAttrColor >= 0) gl.disableVertexAttribArray(gAttrColor);
    if (gAttrGauss >= 0) gl.disableVertexAttribArray(gAttrGauss);
    if (fpAttrPos >= 0) gl.disableVertexAttribArray(fpAttrPos);
    if (spAttrPos >= 0 && spAttrPos !== attrPos) gl.disableVertexAttribArray(spAttrPos);
    if (spAttrCovA >= 0 && spAttrCovA !== attrPos) gl.disableVertexAttribArray(spAttrCovA);
    if (spAttrCovB >= 0 && spAttrCovB !== attrPos) gl.disableVertexAttribArray(spAttrCovB);
    if (spAttrColor >= 0 && spAttrColor !== attrPos) gl.disableVertexAttribArray(spAttrColor);
    if (spAttrOp >= 0 && spAttrOp !== attrPos) gl.disableVertexAttribArray(spAttrOp);
    if (spAttrCorner >= 0 && spAttrCorner !== attrPos) gl.disableVertexAttribArray(spAttrCorner);
    gl.bindBuffer(gl.ARRAY_BUFFER, dyn.posBuf);
    gl.bufferData(gl.ARRAY_BUFFER, new Float32Array(P), gl.DYNAMIC_DRAW);
    gl.enableVertexAttribArray(attrPos);
    gl.vertexAttribPointer(attrPos, 3, gl.FLOAT, false, 0, 0);
    gl.bindBuffer(gl.ARRAY_BUFFER, dyn.colBuf);
    gl.bufferData(gl.ARRAY_BUFFER, new Float32Array(C), gl.DYNAMIC_DRAW);
    gl.enableVertexAttribArray(attrColor);
    gl.vertexAttribPointer(attrColor, 3, gl.FLOAT, false, 0, 0);
    gl.disable(gl.DEPTH_TEST);
    gl.uniform1f(uniPointSize, Math.max(6, 12 * (dpr || 1)));
    gl.drawArrays(gl.POINTS, 0, P.length / 3);
    gl.enable(gl.DEPTH_TEST);
  }
  function dynSaveToCase() {
    if (!caseId || !dyn.script) { status('没有可保存的动态还原脚本', true); return; }
    api('/scene/annotation', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({
        case_id: caseId, kind: 'other', label: '动态还原', note: '动态现场还原推演脚本',
        x: 0.5, y: 0.5, z: 0.5, metadata: { script: dyn.script }
      })
    }).then(function () { loadAnnotations(); status('动态还原脚本已保存到案件'); })
      .catch(function (e) { status('保存动态还原失败：' + ((e && e.message) || e), true); });
  }
  function dynLoadFromCase() {
    for (var i = annotations.length - 1; i >= 0; i--) {
      var a = annotations[i];
      if (a.label !== '动态还原') continue;
      var m = a.metadata;
      if (typeof m === 'string') { try { m = JSON.parse(m); } catch (e) { m = null; } }
      if (m && m.script) { dynSetScript(m.script, false); return true; }
    }
    return false;
  }

  /* ---------- 模拟画像参考现场：scene 画像实体 → 3D 占位点标记（不同 kind 不同几何/颜色）+ 覆盖层标签
   * 仅在已加载现场 3D 模型时绘制真实空间标记；无模型时 state() 返回 hasModel:false，由面板做清单说明，不做假渲染 */
  var portraitSketch = null;
  var portraitPosBuf = null, portraitColBuf = null;
  var PORTRAIT_POS = {
    '画面左侧前景': [0.22, 0.78], '画面左侧中景': [0.22, 0.62], '画面中央前景': [0.5, 0.8],
    '画面中央': [0.5, 0.68], '画面中央中景': [0.5, 0.62], '画面右侧前景': [0.78, 0.78],
    '画面右侧中景': [0.78, 0.62], '画面远景': [0.5, 0.35], '背景左侧': [0.18, 0.35], '背景右侧': [0.82, 0.35]
  };
  var PORTRAIT_KIND = {
    suspect: { label: '嫌疑人', col: [1, 0.36, 0.48] },
    vehicle: { label: '车辆', col: [0.26, 0.78, 1] },
    evidence: { label: '物证', col: [1, 0.82, 0.24] }
  };
  function portraitMapPos(t) {
    var s = String(t == null ? '' : t);
    if (Object.prototype.hasOwnProperty.call(PORTRAIT_POS, s)) return PORTRAIT_POS[s];
    if (/背景左侧|左后方/.test(s)) return [0.18, 0.35];
    if (/背景右侧|右后方/.test(s)) return [0.82, 0.35];
    if (/背景|远景|远处/.test(s)) return [0.5, 0.35];
    var x = /左/.test(s) ? 0.25 : (/右/.test(s) ? 0.75 : 0.5);
    var z = /前景|近景|前方/.test(s) ? 0.78 : (/中景/.test(s) ? 0.62 : 0.55);
    return [x, z];
  }
  function portraitState() {
    return {
      active: !!portraitSketch,
      name: portraitSketch ? portraitSketch.name : '',
      count: portraitSketch ? portraitSketch.entities.length : 0,
      entities: portraitSketch ? portraitSketch.entities.map(function (e) {
        return { kind: e.kind, name: e.name, role: e.role, position: e.position, action: e.action, x: e.px, z: e.pz };
      }) : [],
      hasModel: !!model
    };
  }
  function portraitSetSketch(sk) {
    if (!sk || typeof sk !== 'object') { portraitClear(); return portraitState(); }
    var entities = Array.isArray(sk.entities) ? sk.entities : (Array.isArray(sk) ? sk : []);
    var list = [];
    for (var i = 0; i < entities.length && i < 24; i++) {
      var e = entities[i] || {};
      var kind = String(e.kind || 'suspect');
      if (kind !== 'suspect' && kind !== 'vehicle' && kind !== 'evidence') kind = 'suspect';
      var pz = portraitMapPos(e.position);
      var nm = String(e.name || e.role || '').trim() || (PORTRAIT_KIND[kind] ? PORTRAIT_KIND[kind].label : '实体');
      list.push({ kind: kind, name: nm, role: String(e.role || ''), position: String(e.position || ''), action: String(e.action || ''), px: pz[0], pz: pz[1] });
    }
    portraitSketch = { name: String(sk.name || sk.title || '画像参考现场'), entities: list };
    dirty = true;
    if (typeof status === 'function') status('已载入模拟画像参考现场：' + list.length + ' 个实体（' + portraitSketch.name + '）');
    return portraitState();
  }
  function portraitClear() {
    if (!portraitSketch) return portraitState();
    portraitSketch = null;
    dirty = true;
    if (typeof status === 'function') status('已清除模拟画像参考现场标记');
    return portraitState();
  }
  /* 按实体类型生成不同几何点簇：suspect 人形竖列 / vehicle 宽体车身框架 / evidence 小菱形 */
  function portraitEntityPoints(e, dims, baseY, P, C) {
    var kc = PORTRAIT_KIND[e.kind] || PORTRAIT_KIND.suspect;
    var cx = (e.px - 0.5) * dims.x;
    var cz = (e.pz - 0.5) * dims.z;
    var H = dims.y;
    var col = kc.col;
    var i;
    if (e.kind === 'vehicle') {
      var lx = Math.min(dims.x * 0.18, 1.5), lz = Math.min(dims.z * 0.12, 0.7), hy = Math.max(H * 0.08, 0.25);
      var pts = [
        [-lx, -lz, 0], [lx, -lz, 0], [lx, lz, 0], [-lx, lz, 0],
        [-lx, -lz, hy * 2], [lx, -lz, hy * 2], [lx, lz, hy * 2], [-lx, lz, hy * 2],
        [-lx * 0.5, 0, hy * 2.6], [lx * 0.5, 0, hy * 2.6]
      ];
      for (i = 0; i < pts.length; i++) {
        P.push(cx + pts[i][0], baseY + hy + pts[i][2], cz + pts[i][1]);
        C.push(col[0], col[1], col[2]);
      }
    } else if (e.kind === 'evidence') {
      var r = Math.max(Math.min(dims.x, dims.y, dims.z) * 0.035, 0.12);
      var cy = baseY + r * 2;
      var dia = [[0, r * 1.6, 0], [r, 0, 0], [-r, 0, 0], [0, 0, r], [0, 0, -r], [0, -r, 0]];
      for (i = 0; i < dia.length; i++) {
        P.push(cx + dia[i][0], cy + dia[i][1], cz + dia[i][2]);
        C.push(col[0], col[1], col[2]);
      }
    } else {
      var hgt = Math.min(H * 0.55, 1.8);
      var lv = [0, 0.22, 0.45, 0.68, 0.88, 1];
      for (i = 0; i < lv.length; i++) {
        var yy = baseY + hgt * lv[i] + 0.02 * H;
        if (i === 4) {
          var sp = Math.min(dims.x * 0.03, 0.18);
          P.push(cx - sp, yy, cz); C.push(col[0], col[1], col[2]);
          P.push(cx + sp, yy, cz); C.push(col[0], col[1], col[2]);
        } else {
          P.push(cx, yy, cz); C.push(col[0], col[1], col[2]);
        }
      }
    }
  }
  function drawPortraitEntities(mvp, dpr) {
    if (!portraitSketch || !model || !prog) return;
    if (gl && !portraitPosBuf) { portraitPosBuf = gl.createBuffer(); portraitColBuf = gl.createBuffer(); }
    if (!portraitPosBuf) return;
    var P = [], C = [];
    var dims = model.dims;
    var baseY = -dims.y / 2;
    for (var i = 0; i < portraitSketch.entities.length; i++) portraitEntityPoints(portraitSketch.entities[i], dims, baseY, P, C);
    if (!P.length) return;
    gl.useProgram(prog);
    gl.uniformMatrix4fv(uniMVP, false, mvp);
    gl.uniform3f(uniMulPoint, 1, 1, 1);
    gl.uniform3f(uniAddPoint, 0, 0, 0);
    setClipUniform(uniClip, null);
    if (gAttrPos >= 0) gl.disableVertexAttribArray(gAttrPos);
    if (gAttrColor >= 0) gl.disableVertexAttribArray(gAttrColor);
    if (gAttrGauss >= 0) gl.disableVertexAttribArray(gAttrGauss);
    if (fpAttrPos >= 0) gl.disableVertexAttribArray(fpAttrPos);
    if (spAttrPos >= 0 && spAttrPos !== attrPos) gl.disableVertexAttribArray(spAttrPos);
    if (spAttrCovA >= 0 && spAttrCovA !== attrPos) gl.disableVertexAttribArray(spAttrCovA);
    if (spAttrCovB >= 0 && spAttrCovB !== attrPos) gl.disableVertexAttribArray(spAttrCovB);
    if (spAttrColor >= 0 && spAttrColor !== attrPos) gl.disableVertexAttribArray(spAttrColor);
    if (spAttrOp >= 0 && spAttrOp !== attrPos) gl.disableVertexAttribArray(spAttrOp);
    if (spAttrCorner >= 0 && spAttrCorner !== attrPos) gl.disableVertexAttribArray(spAttrCorner);
    gl.bindBuffer(gl.ARRAY_BUFFER, portraitPosBuf);
    gl.bufferData(gl.ARRAY_BUFFER, new Float32Array(P), gl.DYNAMIC_DRAW);
    gl.enableVertexAttribArray(attrPos);
    gl.vertexAttribPointer(attrPos, 3, gl.FLOAT, false, 0, 0);
    gl.bindBuffer(gl.ARRAY_BUFFER, portraitColBuf);
    gl.bufferData(gl.ARRAY_BUFFER, new Float32Array(C), gl.DYNAMIC_DRAW);
    gl.enableVertexAttribArray(attrColor);
    gl.vertexAttribPointer(attrColor, 3, gl.FLOAT, false, 0, 0);
    gl.disable(gl.DEPTH_TEST);
    gl.uniform1f(uniPointSize, Math.max(7, 13 * (dpr || 1)));
    gl.drawArrays(gl.POINTS, 0, P.length / 3);
    gl.enable(gl.DEPTH_TEST);
  }

  /* ---------- 界面状态快照（供大模型语义理解当前进度） ---------- */
  function uiContextSnapshot() {
    var d = fpEnsure();
    return {
      panel: fp.open ? 'floorplan' : (opened ? 'scene3d' : 'app'),
      tab: fp.tab,
      case_id: caseId || '',
      model_id: mainModelId || '',
      has_model: model ? 1 : 0,
      case_has_model: modelsList.length ? 1 : 0,
      has_floorplan: (d.walls.length || d.rooms.length) ? 1 : 0,
      walls: d.walls.length,
      rooms: d.rooms.length,
      room_names: d.rooms.map(function (r) { return r.name; }).slice(0, 12),
      floorplan_id: fp.curId || '',
      floorplan_saved: fp.curId ? 1 : 0,
      aligned: (fp.savedMatch || fp.matchDirty) ? 1 : 0,
      match_saved: fp.savedMatch ? 1 : 0,
      match: { tx: Math.round(fp.match.tx * 1000) / 1000, tz: Math.round(fp.match.tz * 1000) / 1000, rot: Math.round(fp.match.rot * 10) / 10, scale: Math.round(fp.match.scale * 10000) / 10000 },
      wall_alpha: fp.wallAlpha,
      focus_room: fp.focusRoomId || '',
      annotations: annotations.length,
      dynamic: dyn.script ? 1 : 0,
      dynamic_playing: dyn.playing ? 1 : 0,
      quality: quality
    };
  }
  try { if (typeof window !== 'undefined') window.__xzUiContext = function () { return JSON.stringify(uiContextSnapshot()); }; } catch (e) {}

  /* ---------- 界面指令执行器（ui_scene_action 的落点） ---------- */
  function uiDo(action, params) {
    params = params || {};
    var d = fpEnsure();
    var i, k;
    switch (action) {
      case 'open_scene3d':
        if (!opened) open();
        return '已打开现场3D';
      case 'open_floorplan':
        if (!opened) open();
        fpOpen();
        return '已打开户型图面板';
      case 'open_plan':
        if (!model) throw new Error('尚未加载现场3D模型');
        planOpen();
        return '已打开自动制图';
      case 'switch_tab':
        fpSetTab(params.tab === 'match' ? 'match' : 'edit');
        return '已切换到' + (fp.tab === 'match' ? '区域匹配' : '图纸编辑') + '页签';
      case 'set_tool': {
        var tool = String(params.tool || 'select');
        if (['select', 'wall', 'room', 'calib'].indexOf(tool) < 0) throw new Error('未知工具：' + tool);
        fp.tool = tool;
        var ts = $('fpTool'); if (ts) ts.value = tool === 'calib' ? 'select' : tool;
        if (fp.open) fpRender();
        return '当前绘制工具：' + tool;
      }
      case 'add_wall': {
        var wl = fpAddWall(Number(params.x1) || 0, Number(params.y1) || 0, Number(params.x2) || 0, Number(params.y2) || 0,
          Number(params.t) || fp.wallT, Number(params.h) || fp.wallH);
        if (!wl) throw new Error('墙体长度过短');
        fpDataChanged();
        return '已添加墙体：(' + wl.x1 + ',' + wl.y1 + ') → (' + wl.x2 + ',' + wl.y2 + ')';
      }
      case 'add_room': {
        var rm = null;
        if (Array.isArray(params.poly) && params.poly.length >= 3) {
          rm = {
            id: fpIdNum('r', d.rooms), name: params.name || ('房间 ' + (d.rooms.length + 1)),
            poly: params.poly.map(function (p) { return [Number(p[0]) || 0, Number(p[1]) || 0]; })
          };
          d.rooms.push(rm);
        } else {
          rm = fpAddRoomRect(Number(params.u0) || 0, Number(params.v0) || 0, Number(params.u1) || 0, Number(params.v1) || 0, params.name);
        }
        if (!rm) throw new Error('房间过小或参数缺失');
        fpDataChanged();
        return '已添加房间：' + rm.name;
      }
      case 'delete_selected':
        fpDeleteSel();
        return '已删除选中的墙/房间';
      case 'clear_floorplan':
        d.walls = []; d.rooms = []; fp.sel = null; fp.selRoom = ''; fp.focusRoomId = '';
        fpDataChanged();
        return '已清空户型墙体和房间';
      case 'import_scan_rooms':
        fpImportScanRooms();
        return '已从扫描平面图导入房间';
      case 'save_floorplan':
        fpSave();
        return '已触发保存户型';
      case 'load_floorplan':
        fpLoadOne(params.id);
        return '正在载入户型：' + (params.id || '');
      case 'auto_align': {
        if (!model) throw new Error('尚未加载现场3D模型');
        var r = fpAutoAlign();
        if (!r) throw new Error('自动对齐失败');
        if (fp.tab !== 'match') fpSetTab('match');
        return '自动对齐完成：旋转 ' + Math.round(fp.match.rot) + '°，缩放 ' + fp.match.scale.toFixed(3) +
          '，墙线贴合度约 ' + Math.round(r.score * 100) + '%';
      }
      case 'set_match': {
        if (!model) throw new Error('尚未加载现场3D模型');
        if (fp.tab !== 'match') fpSetTab('match');
        var t = fp.match;
        if (params.reset) { fp.match = { tx: 0, tz: 0, rot: 0, scale: 1 }; }
        // 支持相对微调：drot 度 / dscale 倍数 / dtx、dtz 模型坐标平移
        if (Number(params.drot)) fpSetMatchRot((fp.match.rot || 0) + Number(params.drot));
        if (Number(params.dscale)) fpSetMatchScale((fp.match.scale || 1) * Number(params.dscale));
        if (Number(params.dtx) || Number(params.dtz)) { fp.match.tx += Number(params.dtx) || 0; fp.match.tz += Number(params.dtz) || 0; }
        if (params.tx !== undefined && isFinite(Number(params.tx))) fp.match.tx = Number(params.tx);
        if (params.tz !== undefined && isFinite(Number(params.tz))) fp.match.tz = Number(params.tz);
        if (params.rot !== undefined && isFinite(Number(params.rot))) fpSetMatchRot(Number(params.rot));
        if (params.scale !== undefined && isFinite(Number(params.scale))) fpSetMatchScale(Number(params.scale));
        fpMatchChanged();
        return '对齐已调整：旋转 ' + Math.round(fp.match.rot) + '°，缩放 ' + fp.match.scale.toFixed(3) +
          '，平移 tx=' + fp.match.tx.toFixed(3) + ' tz=' + fp.match.tz.toFixed(3);
      }
      case 'reset_match':
        fpMatchReset();
        return '已重置对齐';
      case 'save_match':
        fpMatchSave();
        return '已触发保存区域匹配';
      case 'set_wall_alpha': {
        var wa = Number(params.alpha);
        if (!isFinite(wa)) throw new Error('缺少 alpha（0~1）');
        wa = Math.max(0.03, Math.min(1, wa));
        fp.wallAlpha = wa;
        var slw = $('fpAlphaWall'); if (slw) slw.value = String(Math.round(wa * 100));
        fpGeomDirty = true; dirty = true;
        return '墙体透明度已设为 ' + Math.round(wa * 100) + '%';
      }
      case 'set_floor_alpha': {
        var fa = Number(params.alpha);
        if (!isFinite(fa)) throw new Error('缺少 alpha（0~1）');
        fa = Math.max(0.03, Math.min(1, fa));
        fp.floorAlpha = fa;
        var slf = $('fpAlphaFloor'); if (slf) slf.value = String(Math.round(fa * 100));
        fpGeomDirty = true; dirty = true;
        return '地板透明度已设为 ' + Math.round(fa * 100) + '%';
      }
      case 'focus_room': {
        var name = String(params.name || '');
        var found = null;
        for (i = 0; i < d.rooms.length; i++) {
          if (d.rooms[i].name === name || (name && d.rooms[i].name && d.rooms[i].name.indexOf(name) >= 0)) { found = d.rooms[i]; break; }
        }
        if (!found) throw new Error('未找到房间：' + name);
        fp.focusRoomId = found.id;
        fp.sel = { type: 'room', id: found.id };
        fp.selRoom = found.id;
        fpGeomDirty = true; dirty = true;
        if (fp.open) fpRenderMatchRooms();
        return '已聚焦房间：' + found.name + '（其他区域透明化）';
      }
      case 'unfocus_room':
        fp.focusRoomId = '';
        fpGeomDirty = true; dirty = true;
        return '已取消房间聚焦';
      case 'reenact_play': {
        // 动态还原需要在 3D 视图中播放：关闭户型面板、确保现场3D已打开
        if (fp.open) fpClose();
        if (!opened) open();
        var okd = dynSetScript(params.script || params, true);
        if (!okd) throw new Error('动态还原脚本无效');
        dyn.lastTs = 0;
        return '动态现场还原开始播放：' + dyn.script.actors.length + ' 个主体，' + dyn.script.events.length + ' 个事件';
      }
      case 'reenact_stop':
        dynStop();
        return '已暂停动态还原';
      case 'reenact_clear':
        dynClear();
        return '已清除动态还原';
      case 'reenact_save':
        dynSaveToCase();
        return '动态还原脚本保存中';
      case 'reenact_load':
        return dynLoadFromCase() ? '已载入案件的动态还原脚本' : '案件中没有已保存的动态还原脚本';
      case 'set_camera': {
        if (params.reset) { resetView(); return '视角已复位'; }
        if (params.yaw !== undefined && isFinite(Number(params.yaw))) yaw = Number(params.yaw);
        if (params.pitch !== undefined && isFinite(Number(params.pitch))) pitch = Number(params.pitch);
        if (Number(params.dyaw)) yaw += Number(params.dyaw);
        if (Number(params.dpitch)) pitch += Number(params.dpitch);
        if (params.dist !== undefined && isFinite(Number(params.dist))) dist = Math.max(0.03, Number(params.dist));
        if (Number(params.ddist)) dist = Math.max(0.03, dist * Number(params.ddist));
        if (params.panx !== undefined && isFinite(Number(params.panx))) panX = Number(params.panx);
        if (params.pany !== undefined && isFinite(Number(params.pany))) panY = Number(params.pany);
        if (params.panX !== undefined && isFinite(Number(params.panX))) panX = Number(params.panX);
        if (params.panY !== undefined && isFinite(Number(params.panY))) panY = Number(params.panY);
        dirty = true;
        return '视角已调整';
      }
      case 'add_annotation': {
        if (!caseId) throw new Error('尚未选择案件');
        if (!opened) open();
        var ax = Number(params.x), ay = Number(params.y), az = Number(params.z);
        var kindA = annKindNormalize(params.kind || 'evidence');
        var labelA = String(params.label || params.kind || '标注');
        var annBody = {
          case_id: caseId, kind: kindA, label: labelA, note: params.note || '',
          x: isFinite(ax) ? ax : 0.5, y: isFinite(ay) ? ay : 0.5, z: isFinite(az) ? az : 0.5
        };
        /* 返回 Promise：调用方（命令总线 / 界面指令轮询）会等待后端真实结果后再回执，失败时不假装成功 */
        return api('/scene/annotation', {
          method: 'POST', headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify(annBody)
        }).then(function (res) {
          if (res && res.ok === false) throw new Error(res.error || res.message || '后端拒绝保存标注');
          loadAnnotations();
          try { assistPush('annotation_saved'); } catch (e0) {}
          return '已添加标注：' + labelA;
        });
      }
      case 'select_annotation': {
        var idx = Math.max(1, parseInt(params.index, 10) || 1) - 1;
        if (idx >= annotations.length) throw new Error('标注序号超出范围');
        selectedAnn = idx;
        renderAnnList();
        dirty = true;
        return '已选中标注：' + (annotations[idx].label || annotations[idx].kind);
      }
      case 'toggle_quality': {
        var ntq = cycleTier();
        return '画质已切换为' + TIERS[ntq].name + (ntq === 'fast' ? '点云' : '泼溅');
      }
      case 'toggle_fullscreen':
        toggleSceneFull();
        return sceneFull ? '已进入全屏' : '已退出全屏';
      case 'env_apply': {
        var et = $('s3EnvTime'), es = $('s3EnvScene'), ew = $('s3EnvWeather'), el2 = $('s3EnvLight');
        if (params.time && et) et.value = params.time;
        if (params.scene && es) es.value = params.scene;
        if (params.weather && ew) ew.value = params.weather;
        if (params.light && el2) el2.value = params.light;
        envApply(false);
        return '已应用现场环境氛围';
      }
      case 'speak': {
        var txt = String(params.text || '');
        if (!txt) throw new Error('缺少播报文本');
        voiceSpeak('', txt);
        var dv = (typeof window !== 'undefined') ? window.XZDuplexVoice : null;
        if (!dv || typeof dv.speak !== 'function') {
          try { status('全双工语音模块未加载，无法语音播报'); } catch (e2) {}
          throw new Error('全双工语音模块未加载，无法语音播报');
        }
        /* 等待真实播报结果，失败时不回执“已播报” */
        return Promise.resolve(dv.speak(txt)).then(function (r) {
          if (r && r.ok === false) throw new Error(r.error || '语音播报失败');
          return '已播报';
        });
      }
      case 'open_voice_panel':
        if (!opened) open();
        var vp = $('s3VoicePanel');
        if (vp) { hideToolPanels('s3VoicePanel'); vp.classList.add('show'); }
        if (!voice.on) voiceStart();
        return '已打开语音面板';
      case 'plan_open': {
        if (!model) throw new Error('尚未加载现场3D模型');
        planOpen();
        if (params.mode) planSetMode(params.mode === 'heat' || params.mode === 'schematic' ? params.mode : 'floor');
        return '已打开自动制图';
      }
      case 'plan_generate':
        planGenerate();
        return '已重新生成图纸';
      case 'plan_export':
        if (!planState.data) planGenerate();
        planExport();
        return '已导出图纸 PNG';
      case 'measure': {
        if (!opened) open();
        var mp = $('s3MeasurePanel'); if (mp) { hideToolPanels('s3MeasurePanel'); mp.classList.add('show'); }
        if (params.off) { setMeasureActive(false); return '已关闭量测'; }
        if (!setMeasureMode(params.mode || 'distance')) throw new Error('未知量测类型：' + params.mode);
        return '已开启' + measureTypeName(measureState.mode) + '模式';
      }
      case 'section': {
        if (params.on !== undefined) sectionState.on = !!params.on;
        if (params.axis !== undefined) { var sax = parseInt(params.axis, 10); if (sax >= 0 && sax <= 2) sectionState.axis = sax; }
        if (params.pos !== undefined && isFinite(Number(params.pos))) sectionState.pos = Number(params.pos);
        if (params.flip !== undefined) sectionState.flip = !!params.flip;
        if (typeof syncSectionUI === 'function') syncSectionUI();
        dirty = true;
        return '剖面：' + (sectionState.on ? ('开（轴 ' + sectionState.axis + '，位置 ' + sectionState.pos + '）') : '关');
      }
      case 'gesture_open': {
        var gp = $('s3GesturePanel'); if (gp) { hideToolPanels('s3GesturePanel'); gp.classList.add('show'); }
        if (!gesture.on && !gesture.starting) gestureStart();
        return '已打开手势面板并启动手势识别';
      }
      case 'gesture_stop':
        gestureStop();
        return '已停止手势控制';
      case 'persona_open': {
        var pp = $('s3PersonaPanel'); if (pp) { hideToolPanels('s3PersonaPanel'); pp.classList.add('show'); }
        if (!persona.analysis && caseId) personaLoadFromCase();
        return '已打开嫌疑人再现面板';
      }
      case 'persona_place':
        if (!persona.personUrl && !persona.dataUrl) throw new Error('还没有模拟人照片，请先上传参考照或摄像头拍摄');
        personaPlaceCurrent();
        return '已把模拟人放入现场';
      case 'persona_remove':
        persona.placed = false; dirty = true;
        return '已移除模拟人';
      case 'persona_speak':
        personaSpeak();
        return '已播报嫌疑人再现指引';
      case 'persona_save':
        personaSave();
        return '已保存嫌疑人再现到案件';
      case 'env_save':
        envSave();
        return '已保存现场环境到案件';
      case 'env_reset':
        envReset();
        return '已重置现场环境';
      case 'export_view':
        exportViewPNG();
        return '已导出当前三维视图 PNG';
      case 'export_ortho':
        exportOrthoTopPNG();
        return '已导出正射顶视图 PNG';
      case 'reload_annotations':
        loadAnnotations();
        return '已刷新标注列表';
      case 'navigate': {
        var mod = String(params.module || '');
        var labelMap = { cases: '案件', persons: '人员', evidence: '证据', documents: '文书', deadlines: '期限', properties: '财物', agents: '编排', meetings: '会议', audit: '审计', assistant: '助手' };
        var lab = labelMap[mod] || mod;
        if (lab && typeof window.xzNavMod === 'function') {
          var okn = window.xzNavMod(lab);
          if (!okn) throw new Error('未找到模块：' + mod);
          return '已切换到「' + lab + '」模块';
        }
        throw new Error('未知模块：' + mod);
      }
      case 'open_settings': {
        var grp = String(params.group || 'common');
        var elMap = { common: 'setGroupCommon', deepseek: 'setGroupAi', voice: 'setGroupCommon', vision: 'setGroupAi', recon: 'setGroupAi', sync: 'setGroupSecurity', permissions: 'setGroupPerm', advanced: 'setGroupAi' };
        if (window.XZCmd && typeof window.XZCmd.openSettingsGroup === 'function') {
          window.XZCmd.openSettingsGroup(elMap[grp] || elMap.common);
          return '已打开设置面板（' + grp + '）';
        }
        throw new Error('设置面板未加载');
      }
      default:
        throw new Error('未知界面动作：' + action);
    }
    return '';
  }

  /* ---------- 界面指令轮询与回执 ---------- */
  var uiCmd = { seq: 0, timer: 0, busy: false };
  function uiAck(id, ok, result) {
    if (!id) return;
    api('/agent/ui/ack', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ id: id, ok: !!ok, result: String(result || '') })
    }).catch(function () {});
  }
  function uiExecOne(c) {
    try {
      Promise.resolve(uiDo(c.action, c.params || {})).then(function (r) {
        uiAck(c.id, true, r || '已执行');
      }, function (e) {
        var msg = String((e && e.message) || e);
        uiAck(c.id, false, msg);
        status('界面指令执行失败：' + msg, true);
      });
    } catch (e) {
      var msg = String((e && e.message) || e);
      uiAck(c.id, false, msg);
      status('界面指令执行失败：' + msg, true);
    }
  }
  function uiPoll() {
    if (uiCmd.busy) return;
    uiCmd.busy = true;
    api('/agent/ui/pending?case_id=' + encodeURIComponent(caseId || '') + '&after_seq=' + uiCmd.seq).then(function (res) {
      var list = (res && res.commands) || [];
      for (var i = 0; i < list.length; i++) {
        var c = list[i];
        uiCmd.seq = Math.max(uiCmd.seq, Number(c.seq) || 0);
        uiExecOne(c);
      }
    }).catch(function () {}).then(function () { uiCmd.busy = false; });
  }
  function uiPollStart() {
    if (uiCmd.timer) return;
    uiCmd.timer = setInterval(uiPoll, 1500);
  }

  /* ---------- 主动建议（界面动作完成时推送上下文，展示/播报下一步提醒） ---------- */
  var assist = { lastKey: '', lastAt: 0 };
  function uiHintShow(text) {
    var el = $('s3Tip');
    if (el) {
      el.textContent = '智能建议：' + text;
      el.classList.add('show');
      el.onclick = function () {
        el.classList.remove('show');
        if (typeof window !== 'undefined' && window.XZDuplexVoice && typeof window.XZDuplexVoice.speak === 'function') {
          try { window.XZDuplexVoice.speak(text); } catch (e) {}
        }
      };
      clearTimeout(uiHintShow._t);
      uiHintShow._t = setTimeout(function () { el.classList.remove('show'); }, 16000);
    }
    status('智能建议：' + text);
  }
  function assistPush(event, extra) {
    if (!caseId) return;
    try {
      var d = fpEnsure();
      var ctx = {
        event: event || '',
        panel: fp.open ? 'floorplan' : (opened ? 'scene3d' : 'app'),
        tab: fp.tab,
        has_model: model ? 1 : 0,
        case_has_model: modelsList.length ? 1 : 0,
        has_floorplan: (d.walls.length || d.rooms.length) ? 1 : 0,
        walls: d.walls.length,
        rooms: d.rooms.length,
        floorplan_saved: fp.curId ? 1 : 0,
        aligned: (fp.savedMatch || fp.matchDirty) ? 1 : 0,
        match_saved: fp.savedMatch ? 1 : 0,
        annotations: annotations.length
      };
      if (extra) for (var k in extra) if (Object.prototype.hasOwnProperty.call(extra, k)) ctx[k] = extra[k];
      var key = [ctx.event, ctx.walls, ctx.rooms, ctx.floorplan_saved, ctx.aligned, ctx.match_saved, ctx.annotations].join('|');
      var now = Date.now();
      if (key === assist.lastKey && now - assist.lastAt < 60000) return;
      assist.lastKey = key; assist.lastAt = now;
      api('/agent/assist/context', {
        method: 'POST', headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({ case_id: caseId, context: ctx })
      }, 20000).then(function (res) {
        var hint = res && res.hint;
        if (hint) uiHintShow(hint);
      }).catch(function () {});
    } catch (e) {}
  }

  /* ---------- 纯语义对话（语音/文字共用，带界面状态） ---------- */
  function semanticChat(text, extraUi) {
    var ctx = uiContextSnapshot();
    if (extraUi) for (var k in extraUi) if (Object.prototype.hasOwnProperty.call(extraUi, k)) ctx[k] = extraUi[k];
    return api('/agent/chat', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ text: text, case_id: caseId || '', ui_context: JSON.stringify(ctx) })
    }, 120000).then(function (res) {
      if (res && res.ok === false) throw new Error(res.error || res.message || '对话失败');
      return String((res && res.reply) || '');
    });
  }

  /* ================= 全屏浏览 ================= */
  var sceneFull = false;
  function toggleSceneFull(force) {
    var layer = $('scene3dLayer');
    if (!layer) return;
    var on = (typeof force === 'boolean') ? force : !sceneFull;
    sceneFull = on;
    layer.classList.toggle('fullscreen', on);
    var btn = $('s3Full');
    if (btn) { btn.textContent = on ? '退出全屏' : '全屏'; btn.classList.toggle('on', on); }
    // 原生窗口同步最大化（使用明确的 maximize/restore，避免窗口已最大化时被误解还原）
    try { if (typeof bridge !== 'undefined' && hasBridge) bridge.call('window', on ? 'maximize' : 'restore'); } catch (e) {}
    // 浏览器级全屏（WebView2 支持时）；鸿蒙端由原生窗口最大化承载，
    // 避免 ArkWeb 进入 Web 全屏后覆盖系统 Dock 区域导致底部按钮被遮挡
    try {
      var xzOhos = !!(window.xzNative);
      if (xzOhos) {
        if (document.fullscreenElement) {
          var p0 = document.exitFullscreen();
          if (p0 && p0.catch) p0.catch(function () {});
        }
      } else if (on) {
        if (layer.requestFullscreen && !document.fullscreenElement) {
          var p = layer.requestFullscreen();
          if (p && p.catch) p.catch(function () {});
        }
      } else if (document.fullscreenElement) {
        var p2 = document.exitFullscreen();
        if (p2 && p2.catch) p2.catch(function () {});
      }
    } catch (e) {}
    dirty = true;
    setTimeout(function () { try { syncCanvasSize(); } catch (e) {} dirty = true; }, 160);
  }

  /* ================= 摄像头手势控制（MediaPipe HandLandmarker，本地离线模型） =================
   * 手势：手掌移动=旋转视角；拇食指捏合=缩放；握拳 0.65s=选择视线中心最近的现场标注/证物。
   * 模型与 wasm 全部打包在 ui/assets/mp，不访问外网。
   */
  var gesture = {
    on: false, starting: false, stream: null, video: null, canvas: null, detector: null,
    raf: 0, lastTs: 0, prevPinch: 0, pinchActive: false, prevPalm: null, prevTwo: null,
    fistSince: 0, cooldownUntil: 0,
    candKind: '', candSince: 0, candPos: null, actionCooldownUntil: 0
  };
  var HAND_BONES = [[0, 1], [1, 2], [2, 3], [3, 4], [0, 5], [5, 6], [6, 7], [7, 8],
    [5, 9], [9, 10], [10, 11], [11, 12], [9, 13], [13, 14], [14, 15], [15, 16],
    [13, 17], [17, 18], [18, 19], [19, 20], [0, 17]];

  function gestureSetState(text) {
    var el = $('s3GestureState');
    if (el) el.textContent = text;
  }
  function gestureSetHint(text) {
    var el = $('s3GestureHint');
    if (el) el.textContent = text;
  }
  function gestureSetStatus(text) {
    var el = $('s3GestureStatus');
    if (el) el.textContent = text;
  }
  function gDist(a, b) {
    var dx = a.x - b.x, dy = a.y - b.y;
    return Math.sqrt(dx * dx + dy * dy);
  }

  /* 纯函数：从 21 点手部关键点分类手势（openness / 手指伸展 / 捏合比）
   * 返回：open_palm / victory / ok_sign / thumbs_up / fist / pinch / palm_move / unknown */
  function classifyHand(lm) {
    if (!lm || lm.length < 21) return 'unknown';
    var wrist = lm[0];
    function fdist(a, b) { var dx = a.x - b.x, dy = a.y - b.y; return Math.sqrt(dx * dx + dy * dy); }
    function isExt(tip, pip) { return fdist(lm[tip], wrist) > fdist(lm[pip], wrist) * 1.12; }
    var idxExt = isExt(8, 6), midExt = isExt(12, 10), ringExt = isExt(16, 14), pinkyExt = isExt(20, 18);
    var ext = (idxExt ? 1 : 0) + (midExt ? 1 : 0) + (ringExt ? 1 : 0) + (pinkyExt ? 1 : 0);
    var palmW = fdist(lm[5], lm[17]);
    if (!(palmW > 1e-4)) return 'unknown';
    var pinch = fdist(lm[4], lm[8]) / palmW;
    var thumbOut = fdist(lm[4], lm[17]) > fdist(lm[3], lm[17]) * 1.12;
    var thumbUp = thumbOut && (lm[4].y < lm[3].y - 0.025) && (lm[4].y < lm[5].y - 0.02);
    if (ext >= 4 && pinch > 0.42) return 'open_palm';
    if (ext === 2 && idxExt && midExt && !ringExt && !pinkyExt && pinch > 0.3) return 'victory';
    if (pinch < 0.34 && ext >= 3) return 'ok_sign';
    if (ext <= 1) return thumbUp ? 'thumbs_up' : 'fist';
    if (pinch < 0.42) return 'pinch';
    if (ext >= 3) return 'palm_move';
    return 'unknown';
  }

  /* 手势指令默认映射（优先走 window.XZCmd.resolve 语义解析；接口失败回退本地映射 exec，均经权限注册表校验） */
  var GESTURE_CMDS = {
    open_palm: { cmd: 'ui.palette', label: '打开命令面板', desc: '用户做出张开手掌手势，想要打开命令面板', hold: 1200, moveTol: 0.03 },
    thumbs_up: { cmd: 'settings.open', label: '打开设置', desc: '用户竖起大拇指，想要打开设置', hold: 350, moveTol: 0.08 },
    victory: { cmd: 'scene.fullscreen.toggle', label: '切换全屏', desc: '用户做出胜利手势（比耶），想要切换全屏', hold: 350, moveTol: 0.08 }
  };

  function gestureFireCommand(kind) {
    var def = GESTURE_CMDS[kind];
    if (!def) return;
    if (!window.XZCmd || (typeof window.XZCmd.exec !== 'function' && typeof window.XZCmd.resolve !== 'function')) {
      gestureSetStatus('指令总线未就绪，无法执行手势指令');
      return;
    }
    gestureSetStatus('手势指令：' + def.label + ' …');
    status('手势指令：' + def.label);
    function report(r) {
      if (r && r.denied) {
        gestureSetStatus('手势权限不足：' + (r.reply || '请开启对应权限'));
        status('手势权限不足：' + (r.reply || ''), true);
      } else if (r && r.needConfirm) {
        gestureSetStatus('手势指令待确认：' + (r.reply || def.label));
      } else if (r && (r.ok || r.executed)) {
        gestureSetStatus('手势已执行：' + (r.reply || def.label));
      } else {
        gestureSetStatus('手势指令未执行：' + ((r && r.reply) || def.label));
      }
    }
    function fallbackLocal() {
      if (typeof window.XZCmd.exec !== 'function') {
        gestureSetStatus('指令总线未就绪，无法执行手势指令');
        return;
      }
      try {
        Promise.resolve(window.XZCmd.exec(def.cmd, { source: 'gesture' })).then(report).catch(function (e) {
          gestureSetStatus('手势指令失败：' + (e && e.message ? e.message : e));
        });
      } catch (e) {
        gestureSetStatus('手势指令失败：' + (e && e.message ? e.message : e));
      }
    }
    if (typeof window.XZCmd.resolve === 'function' && def.desc) {
      try {
        Promise.resolve(window.XZCmd.resolve(def.desc, 'gesture')).then(function (r) {
          if (r && r.handled) { report(r); return; }
          fallbackLocal();
        }).catch(function () {
          fallbackLocal();
        });
      } catch (e) {
        fallbackLocal();
      }
    } else {
      fallbackLocal();
    }
  }

  /* 稳定判定：同一手势需保持 hold 毫秒且冷却 1.5 秒；open_palm 移动即重置；
   * 触发后置 done:kind，须先改变手势（或丢失跟踪）才能再次触发，避免持续保持时连发 */
  function gestureActionTick(kind, cx, cy, now) {
    var def = GESTURE_CMDS[kind];
    if (!def) { gesture.candKind = ''; gesture.candSince = 0; gesture.candPos = null; return; }
    if (gesture.candKind === 'done:' + kind) return;
    if (gesture.candKind !== kind) {
      gesture.candKind = kind; gesture.candSince = now; gesture.candPos = { x: cx, y: cy };
      return;
    }
    var mv = Math.abs(cx - gesture.candPos.x) + Math.abs(cy - gesture.candPos.y);
    if (mv > def.moveTol) { gesture.candSince = now; gesture.candPos = { x: cx, y: cy }; }
    if (now - gesture.candSince >= def.hold && now > gesture.actionCooldownUntil) {
      gesture.actionCooldownUntil = now + 1500;
      gesture.candKind = 'done:' + kind; gesture.candSince = 0; gesture.candPos = null;
      gestureFireCommand(kind);
    }
  }

  function syncGestureCanvas() {
    var cv = gesture.canvas, v = gesture.video;
    if (!cv || !v) return;
    var w = v.videoWidth || 640, h = v.videoHeight || 480;
    if (cv.width !== w || cv.height !== h) { cv.width = w; cv.height = h; }
  }

  function drawHand(ctx, lm, cv) {
    if (!ctx) return;
    ctx.strokeStyle = 'rgba(66,198,255,.92)';
    ctx.lineWidth = 2;
    ctx.beginPath();
    for (var i = 0; i < HAND_BONES.length; i++) {
      var a = lm[HAND_BONES[i][0]], b = lm[HAND_BONES[i][1]];
      ctx.moveTo(a.x * cv.width, a.y * cv.height);
      ctx.lineTo(b.x * cv.width, b.y * cv.height);
    }
    ctx.stroke();
    ctx.fillStyle = '#ff7fb2';
    for (var j = 0; j < lm.length; j++) {
      ctx.beginPath();
      ctx.arc(lm[j].x * cv.width, lm[j].y * cv.height, 2.2, 0, Math.PI * 2);
      ctx.fill();
    }
  }

  /* 握拳选择：把各标注投影到屏幕，取离画面中心最近者 */
  function gesturePickNearest() {
    if (!model || !canvas) return;
    if (!annotations.length) { status('手势选择：当前没有可选的标注/证物', true); return; }
    var aspect = canvas.width / Math.max(1, canvas.height);
    var projM = perspective(45 * Math.PI / 180, aspect, 0.01, 100);
    var viewM = mul(translate(0, 0, -dist), mul(rotX(pitch), mul(rotY(yaw), translate(panX, panY, 0))));
    var mvp = mul(projM, viewM);
    var best = -1, bestD = 1e9;
    for (var i = 0; i < annotations.length; i++) {
      var p = annToModel(annotations[i]);
      var x = mvp[0] * p[0] + mvp[4] * p[1] + mvp[8] * p[2] + mvp[12];
      var y = mvp[1] * p[0] + mvp[5] * p[1] + mvp[9] * p[2] + mvp[13];
      var w = mvp[3] * p[0] + mvp[7] * p[1] + mvp[11] * p[2] + mvp[15];
      if (w <= 0.0001) continue;
      var nx = x / w, ny = y / w;
      if (nx < -1 || nx > 1 || ny < -1 || ny > 1) continue;
      var dd = nx * nx + ny * ny;
      if (dd < bestD) { bestD = dd; best = i; }
    }
    if (best >= 0 && bestD < 0.6) {
      selectedAnn = best;
      renderAnnList();
      var a = annotations[best];
      status('手势已选择：' + (a.label || a.kind || '标注'));
      gestureSetStatus('已选择：' + (a.label || a.kind || '标注'));
    } else {
      status('手势选择：视线中心附近没有标注，请旋转视角对准', true);
      gestureSetStatus('未命中标注：请把目标转到画面中心');
    }
  }

  function handleHands(res) {
    var cv = gesture.canvas;
    syncGestureCanvas();
    var ctx = cv ? cv.getContext('2d') : null;
    if (ctx) ctx.clearRect(0, 0, cv.width, cv.height);
    var hands = (res && res.landmarks) ? res.landmarks : [];
    if (!hands.length) {
      gestureSetHint('未检测到手，请让手掌进入画面');
      gesture.prevPalm = null; gesture.prevTwo = null;
      gesture.prevPinch = 0;
      gesture.pinchActive = false;
      gesture.fistSince = 0;
      gesture.candKind = ''; gesture.candSince = 0; gesture.candPos = null;
      return;
    }
    for (var hd = 0; hd < hands.length; hd++) drawHand(ctx, hands[hd], cv);
    // 双掌：距离缩放、中点移动平移（更符合直觉）
    if (hands.length >= 2) {
      var a0 = hands[0], b0 = hands[1];
      function palmCenter(lm0) {
        return {
          x: (lm0[0].x + lm0[5].x + lm0[9].x + lm0[13].x + lm0[17].x) / 5,
          y: (lm0[0].y + lm0[5].y + lm0[9].y + lm0[13].y + lm0[17].y) / 5
        };
      }
      var ca = palmCenter(a0), cb = palmCenter(b0);
      var mx = (ca.x + cb.x) / 2, my = (ca.y + cb.y) / 2;
      var spread = Math.sqrt((ca.x - cb.x) * (ca.x - cb.x) + (ca.y - cb.y) * (ca.y - cb.y));
      if (gesture.prevTwo && spread > 1e-4 && gesture.prevTwo.spread > 1e-4) {
        var fz = gesture.prevTwo.spread / spread;
        if (fz < 0.85) fz = 0.85;
        if (fz > 1.15) fz = 1.15;
        dist *= Math.pow(fz, 2.2);
        if (dist < 0.4) dist = 0.4;
        if (dist > 20) dist = 20;
        var mdx = mx - gesture.prevTwo.mx, mdy = my - gesture.prevTwo.my;
        if (Math.abs(mdx) > 0.003) panX += mdx * 3.2;
        if (Math.abs(mdy) > 0.003) panY += mdy * 3.2;
        if (panX > 3) panX = 3; if (panX < -3) panX = -3;
        if (panY > 3) panY = 3; if (panY < -3) panY = -3;
        dirty = true;
      }
      gesture.prevTwo = { mx: mx, my: my, spread: spread };
      gesture.prevPalm = null; gesture.prevPinch = 0; gesture.pinchActive = false; gesture.fistSince = 0;
      gesture.candKind = ''; gesture.candSince = 0; gesture.candPos = null;
      gestureSetHint('🤲 双掌：张开/靠拢=缩放，移动=平移');
      gestureSetStatus('双掌手势：缩放 ' + dist.toFixed(2) + ' · 平移 ' + panX.toFixed(2) + ',' + panY.toFixed(2));
      return;
    }
    gesture.prevTwo = null;
    var lm = hands[0];
    var wrist = lm[0], thumb = lm[4], idxTip = lm[8];
    var palm = gDist(lm[5], lm[17]);
    if (!(palm > 1e-4)) return;
    var pinch = gDist(thumb, idxTip) / palm;

    var kind = classifyHand(lm);
    var ext = 0;
    var pairs = [[8, 6], [12, 10], [16, 14], [20, 18]];
    for (var i = 0; i < pairs.length; i++) {
      var tip = lm[pairs[i][0]], pip = lm[pairs[i][1]];
      if (gDist(tip, wrist) > gDist(pip, wrist) * 1.12) ext++;
    }
    var fist = (kind === 'fist');
    var palmCx = (lm[0].x + lm[5].x + lm[9].x + lm[13].x + lm[17].x) / 5;
    var palmCy = (lm[0].y + lm[5].y + lm[9].y + lm[13].y + lm[17].y) / 5;
    var now = Date.now();

    if (fist) {
      gesture.candKind = ''; gesture.candSince = 0; gesture.candPos = null;
      if (gesture.fistSince === 0) gesture.fistSince = now;
      if (now - gesture.fistSince > 650 && now > gesture.cooldownUntil) {
        gesture.cooldownUntil = now + 1600;
        gesturePickNearest();
      }
      gestureSetHint('✊ 握拳：选择画面中心最近的证物/标注');
      gesture.prevPalm = null; gesture.prevPinch = 0; gesture.pinchActive = false;
      return;
    }
    gesture.fistSince = 0;

    /* 手势指令：竖大拇指=打开设置 · 胜利=切换全屏（稳定 0.35s + 1.5s 冷却，权限由 XZCmd 校验） */
    if (kind === 'thumbs_up' || kind === 'victory') {
      gesture.prevPalm = null; gesture.prevPinch = 0; gesture.pinchActive = false;
      gestureActionTick(kind, palmCx, palmCy, now);
      gestureSetHint(kind === 'thumbs_up' ? '👍 竖大拇指：打开设置（保持 0.35 秒）' : '✌ 胜利手势：切换全屏（保持 0.35 秒）');
      return;
    }
    if (kind === 'ok_sign') {
      gesture.candKind = ''; gesture.candSince = 0; gesture.candPos = null;
      gesture.prevPalm = null; gesture.prevPinch = 0; gesture.pinchActive = false;
      gestureSetHint('👌 OK 手势已识别（未绑定指令）');
      return;
    }

    if (pinch < 0.42) {
      gesture.candKind = ''; gesture.candSince = 0; gesture.candPos = null;
      if (gesture.pinchActive && gesture.prevPinch > 0) {
        var f = pinch / gesture.prevPinch;
        if (f < 0.9) f = 0.9;
        if (f > 1.1) f = 1.1;
        dist *= Math.pow(f, 6);
        if (dist < 0.4) dist = 0.4;
        if (dist > 20) dist = 20;
        dirty = true;
      }
      gesture.pinchActive = true;
      gesture.prevPinch = pinch;
      gesture.prevPalm = null;
      gestureSetHint('🤏 捏合缩放中（' + pinch.toFixed(2) + '）');
      return;
    }
    gesture.pinchActive = false;
    gesture.prevPinch = 0;

    if (ext >= 3) {
      /* 张开五指静止 1.2 秒 → 打开命令面板（移动仍用于旋转，移动即重置计时） */
      if (kind === 'open_palm') gestureActionTick('open_palm', palmCx, palmCy, now);
      else { gesture.candKind = ''; gesture.candSince = 0; gesture.candPos = null; }
      if (gesture.prevPalm) {
        var dx = palmCx - gesture.prevPalm.x;
        var dy = palmCy - gesture.prevPalm.y;
        if (dx > 0.03) dx = 0.03; if (dx < -0.03) dx = -0.03;
        if (dy > 0.03) dy = 0.03; if (dy < -0.03) dy = -0.03;
        if (Math.abs(dx) > 0.004) yaw += dx * 7;
        if (Math.abs(dy) > 0.004) {
          pitch += dy * 7;
          var lim = Math.PI / 2 - 0.05;
          if (pitch > lim) pitch = lim;
          if (pitch < -lim) pitch = -lim;
        }
        dirty = true;
      }
      gesture.prevPalm = { x: palmCx, y: palmCy };
      gestureSetHint(kind === 'open_palm' ? '✋ 手掌移动=旋转 · 静止 1.2 秒=打开命令面板' : '✋ 手掌移动：旋转视角');
    } else {
      gesture.prevPalm = null;
      gesture.candKind = ''; gesture.candSince = 0; gesture.candPos = null;
      gestureSetHint('识别中…张开手掌旋转 / 捏合缩放 / 握拳选择');
    }
  }

  function gestureLoop() {
    if (!gesture.on) return;
    gesture.raf = requestAnimationFrame(gestureLoop);
    var v = gesture.video, d = gesture.detector;
    if (!v || !d || v.readyState < 2) return;
    var now = performance.now();
    if (now - gesture.lastTs < 66) return; // ≈15fps，降低占用
    gesture.lastTs = now;
    try {
      var res = d.detectForVideo(v, now);
      handleHands(res);
    } catch (e) { /* 单帧异常不中断 */ }
  }

  async function gestureStart() {
    if (gesture.on || gesture.starting) return;
    gesture.starting = true;
    var panel = $('s3GesturePanel');
    if (panel) panel.classList.add('show');
    gestureSetState('初始化中…');
    gestureSetStatus('');
    try {
      gesture.video = $('s3GestureVideo');
      gesture.canvas = $('s3GestureCanvas');
      var toggle = $('s3GestureToggle');
      if (toggle) toggle.textContent = '停止手势';
      if (!navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) {
        throw new Error('当前环境不支持摄像头');
      }
      var stream = await navigator.mediaDevices.getUserMedia({
        video: { width: 640, height: 480, facingMode: 'user' }, audio: false
      });
      gesture.stream = stream;
      gesture.video.srcObject = stream;
      await gesture.video.play();
      gestureSetState('加载手势模型…');
      var mod = await import('https://app.local/assets/mp/vision_bundle.mjs');
      var fileset = await mod.FilesetResolver.forVisionTasks('https://app.local/assets/mp/wasm');
      var opts = {
        baseOptions: { modelAssetPath: 'https://app.local/assets/mp/hand_landmarker.task', delegate: 'GPU' },
        runningMode: 'VIDEO', numHands: 2,
        minHandDetectionConfidence: 0.5, minHandPresenceConfidence: 0.5, minTrackingConfidence: 0.5
      };
      try {
        gesture.detector = await mod.HandLandmarker.createFromOptions(fileset, opts);
      } catch (eGpu) {
        opts.baseOptions.delegate = 'CPU';
        gesture.detector = await mod.HandLandmarker.createFromOptions(fileset, opts);
      }
      gesture.on = true;
      gesture.prevPalm = null; gesture.prevPinch = 0; gesture.pinchActive = false;
      gesture.fistSince = 0; gesture.cooldownUntil = 0;
      gesture.candKind = ''; gesture.candSince = 0; gesture.candPos = null; gesture.actionCooldownUntil = 0;
      gestureSetState('运行中 · 摄像头手势');
      gestureSetStatus('离线识别：手掌旋转 / 捏合缩放 / 握拳选择；抬手势指令见下方说明。');
      gestureLoop();
    } catch (e) {
      // 失败时保留面板显示原因，只释放摄像头与推理资源
      gestureSetState('启动失败');
      gestureSetStatus('手势启动失败：' + (e && e.message ? e.message : e));
      var t2 = $('s3GestureToggle');
      if (t2) t2.textContent = '重试启动';
      gesture.on = false;
      if (gesture.raf) { cancelAnimationFrame(gesture.raf); gesture.raf = 0; }
      if (gesture.stream) {
        var tr = gesture.stream.getTracks();
        for (var ti = 0; ti < tr.length; ti++) tr[ti].stop();
        gesture.stream = null;
      }
      if (gesture.video) gesture.video.srcObject = null;
      gesture.detector = null;
    } finally {
      gesture.starting = false;
    }
  }

  function gestureStop(silent) {
    gesture.on = false;
    if (gesture.raf) { cancelAnimationFrame(gesture.raf); gesture.raf = 0; }
    if (gesture.stream) {
      var tracks = gesture.stream.getTracks();
      for (var i = 0; i < tracks.length; i++) tracks[i].stop();
      gesture.stream = null;
    }
    if (gesture.video) gesture.video.srcObject = null;
    gesture.detector = null;
    gesture.prevPalm = null;
    gesture.prevPinch = 0;
    gesture.pinchActive = false;
    gesture.fistSince = 0;
    gesture.candKind = ''; gesture.candSince = 0; gesture.candPos = null;
    var panel = $('s3GesturePanel');
    if (panel) panel.classList.remove('show');
    var toggle = $('s3GestureToggle');
    if (toggle) toggle.textContent = '启动手势';
    if (!silent) gestureSetState('已停止');
  }

  /* 自检：验证本地 wasm + 模型可加载并推理（无需摄像头） */
  async function gestureSelfTest() {
    try {
      var mod = await import('https://app.local/assets/mp/vision_bundle.mjs');
      var fileset = await mod.FilesetResolver.forVisionTasks('https://app.local/assets/mp/wasm');
      var det = await mod.HandLandmarker.createFromOptions(fileset, {
        baseOptions: { modelAssetPath: 'https://app.local/assets/mp/hand_landmarker.task' },
        runningMode: 'IMAGE', numHands: 1
      });
      var c = document.createElement('canvas');
      c.width = 320; c.height = 240;
      var g = c.getContext('2d');
      g.fillStyle = '#8c8c8c';
      g.fillRect(0, 0, 320, 240);
      var res = det.detect(c);
      var n = (res && res.landmarks) ? res.landmarks.length : 0;
      if (det.close) det.close();
      return { ok: true, hands: n };
    } catch (e) {
      return { ok: false, error: String(e && e.message ? e.message : e) };
    }
  }

  /* ================= 视角复位 / 画质 ================= */
  function resetView() {
    yaw = 0.6; pitch = -0.45; dist = 1.9; panX = 0; panY = 0;
    if (model && model.gs) model.gs.orderKey = '';
    dirty = true;
    status('视角已复位');
  }
  /* ================= 创新功能桥接：镜头飞行 / 标注投影 ================= */
  var innovFlyAnim = null;
  function innovNow() {
    return (typeof performance !== 'undefined' && performance.now) ? performance.now() : Date.now();
  }
  function innovFlyToNorm(x, y, z, opts) {
    if (!model || !model.dims) return null;
    opts = opts || {};
    var p = annToModel({ x: Number(x), y: Number(y), z: Number(z) });
    var px = p[0], py = p[1], pz = p[2];
    var r = Math.sqrt(px * px + pz * pz);
    var tyaw = Math.atan2(-px, pz);
    var tpitch = Math.atan2(py, r);
    if (tpitch > 1.45) tpitch = 1.45;
    if (tpitch < -1.45) tpitch = -1.45;
    var L = Math.sqrt(px * px + py * py + pz * pz);
    var tdist = opts.dist ? Number(opts.dist) : Math.max(0.75, Math.min(4.2, L + 0.85));
    var ms = opts.ms !== undefined ? Number(opts.ms) : 650;
    var dyaw = tyaw - yaw;
    while (dyaw > Math.PI) dyaw -= Math.PI * 2;
    while (dyaw < -Math.PI) dyaw += Math.PI * 2;
    var from = { yaw: yaw, pitch: pitch, dist: dist, panX: panX, panY: panY };
    var to = { yaw: yaw + dyaw, pitch: tpitch, dist: tdist, panX: 0, panY: 0 };
    if (innovFlyAnim && innovFlyAnim.raf && typeof cancelAnimationFrame === 'function') cancelAnimationFrame(innovFlyAnim.raf);
    innovFlyAnim = { raf: 0 };
    if (ms <= 0 || typeof requestAnimationFrame !== 'function') {
      yaw = to.yaw; pitch = to.pitch; dist = to.dist; panX = 0; panY = 0;
      innovFlyAnim = null; dirty = true;
      return to;
    }
    var t0 = innovNow();
    function step() {
      var k = Math.min(1, (innovNow() - t0) / Math.max(1, ms));
      var e = 1 - Math.pow(1 - k, 3);
      yaw = from.yaw + (to.yaw - from.yaw) * e;
      pitch = from.pitch + (to.pitch - from.pitch) * e;
      dist = from.dist + (to.dist - from.dist) * e;
      panX = from.panX + (to.panX - from.panX) * e;
      panY = from.panY + (to.panY - from.panY) * e;
      dirty = true;
      if (k < 1) innovFlyAnim.raf = requestAnimationFrame(step);
      else innovFlyAnim = null;
    }
    innovFlyAnim.raf = requestAnimationFrame(step);
    return to;
  }
  function innovProjectNorm(x, y, z) {
    if (!canvas || !model) return { visible: false, x: 0, y: 0, nx: 0, ny: 0 };
    var p = annToModel({ x: Number(x), y: Number(y), z: Number(z) });
    var cam = currentCameraMatrices();
    var s = projectToScreen(cam.mvp, { x: p[0], y: p[1], z: p[2] }, cam.W, cam.H);
    if (!s.visible) return { visible: false, x: 0, y: 0, nx: 0, ny: 0 };
    var rect = canvas.getBoundingClientRect();
    var nx = s.x / cam.W, ny = s.y / cam.H;
    return { visible: true, nx: nx, ny: ny, x: rect.left + nx * rect.width, y: rect.top + ny * rect.height };
  }
  function innovOpenCase(cid) {
    if (cid) {
      var sel = $('s3Case');
      if (sel) {
        var has = false;
        for (var i = 0; i < sel.options.length; i++) {
          if (String(sel.options[i].value) === String(cid)) { has = true; break; }
        }
        if (!has) {
          var o = document.createElement('option');
          o.value = String(cid); o.textContent = String(cid);
          sel.appendChild(o);
        }
        if (String(caseId) !== String(cid) || !model) {
          caseId = String(cid); sel.value = caseId;
          loadModels();
          try { fpOnCaseChange(); } catch (e) {}
        }
      }
    }
    if (!opened) open();
    return caseId;
  }
  function setQualityMode(mode) {
    // 兼容旧调用：'point' → fast；'splat' → high
    setTier(mode === 'point' ? 'fast' : 'high');
  }
  /* —— 画质档：高清(2x DPR + AA + SH1) / 标准(1.5x DPR + AA + SH1) / 流畅(点云 1x DPR) —— */
  function setTier(t) {
    var nt = (t === 'balanced') ? 'balanced' : (t === 'fast' ? 'fast' : 'high');
    tier = nt;
    quality = (nt === 'fast') ? 'point' : 'splat';
    if (model && model.gs) model.gs.orderKey = '';
    dirty = true;
    var b = $('s3Quality');
    if (b) b.textContent = '画质：' + TIERS[nt].name;
    status(nt === 'fast' ? '已切换流畅点云模式' : ('已切换' + TIERS[nt].name + '泼溅' + (aaEnabled ? '（抗锯齿开）' : '')));
    return nt;
  }
  function cycleTier() {
    var order = ['high', 'balanced', 'fast'];
    var i = order.indexOf(tier);
    return setTier(order[(i + 1) % order.length]);
  }
  /* —— 相机：读取 / 直接设置（供书签、预设视角、自动巡游使用） —— */
  function getCameraView() {
    return { yaw: yaw, pitch: pitch, dist: dist, panX: panX, panY: panY };
  }
  function setCameraView(o) {
    o = o || {};
    if (o.reset) { resetView(); return getCameraView(); }
    if (o.yaw !== undefined && isFinite(Number(o.yaw))) yaw = Number(o.yaw);
    if (o.pitch !== undefined && isFinite(Number(o.pitch))) pitch = Math.max(-1.5, Math.min(1.5, Number(o.pitch)));
    if (o.dist !== undefined && isFinite(Number(o.dist))) dist = Math.max(0.03, Math.min(20, Number(o.dist)));
    if (o.panX !== undefined && isFinite(Number(o.panX))) panX = Math.max(-3, Math.min(3, Number(o.panX)));
    if (o.panY !== undefined && isFinite(Number(o.panY))) panY = Math.max(-3, Math.min(3, Number(o.panY)));
    dirty = true;
    return getCameraView();
  }

  /* ================= 现场环境还原（案发时间/环境/天气/光照） ================= */
  function envPad2(n) { return n < 10 ? '0' + n : '' + n; }
  function envNowLocal() {
    var d = new Date();
    return d.getFullYear() + '-' + envPad2(d.getMonth() + 1) + '-' + envPad2(d.getDate()) +
      'T' + envPad2(d.getHours()) + ':' + envPad2(d.getMinutes());
  }
  function envComputeGrade(timeStr, scene, weather, light) {
    var mul = [1, 1, 1], add = [0, 0, 0], bg = [0.941, 0.957, 0.984];
    var hour = 12;
    if (timeStr) { var d = new Date(timeStr); if (!isNaN(d.getTime())) hour = d.getHours() + d.getMinutes() / 60; }
    if (light === '夜间') { mul = [0.58, 0.64, 0.88]; add = [0.004, 0.008, 0.02]; bg = [0.045, 0.06, 0.10]; }
    else if (light === '黄昏') { mul = [1.06, 0.94, 0.82]; add = [0.012, 0.008, 0]; bg = [0.28, 0.25, 0.24]; }
    else if (light === '人工照明') { mul = [1.06, 0.99, 0.88]; add = [0.02, 0.014, 0.004]; bg = [0.14, 0.135, 0.13]; }
    else if (light === '昏暗') { mul = [0.62, 0.64, 0.72]; add = [0, 0, 0.008]; bg = [0.10, 0.11, 0.14]; }
    else {
      if (hour < 6 || hour >= 20) { mul = [0.62, 0.68, 0.90]; add = [0.004, 0.008, 0.018]; bg = [0.06, 0.08, 0.13]; }
      else if (hour < 8 || hour >= 17) { mul = [1.03, 0.92, 0.80]; add = [0.014, 0.008, 0]; bg = [0.30, 0.27, 0.26]; }
    }
    if (weather === '阴') { mul[0] *= 0.86; mul[1] *= 0.88; mul[2] *= 0.92; bg[0] *= 0.85; bg[1] *= 0.87; bg[2] *= 0.90; }
    else if (weather === '雨') { mul[0] *= 0.78; mul[1] *= 0.82; mul[2] *= 0.90; add[2] += 0.02; bg[0] *= 0.75; bg[1] *= 0.78; bg[2] *= 0.84; }
    else if (weather === '雪') { mul[0] *= 1.05; mul[1] *= 1.07; mul[2] *= 1.10; add[0] += 0.05; add[1] += 0.05; add[2] += 0.06; }
    else if (weather === '雾') { mul[0] *= 0.90; mul[1] *= 0.92; mul[2] *= 0.96; add[0] += 0.06; add[1] += 0.065; add[2] += 0.072; bg = [0.68, 0.71, 0.74]; }
    if (scene === '仓库' || scene === '地下') { mul[0] *= 0.92; mul[1] *= 0.90; mul[2] *= 0.86; }
    return { mul: mul, add: add, bg: bg };
  }
  function envApply(silent) {
    var timeStr = (($('s3EnvTime') || {}).value || '').trim();
    var scene = (($('s3EnvScene') || {}).value || '室内');
    var weather = (($('s3EnvWeather') || {}).value || '晴');
    var light = (($('s3EnvLight') || {}).value || '日光');
    var g = envComputeGrade(timeStr, scene, weather, light);
    grade.mul = g.mul; grade.add = g.add; grade.bg = g.bg;
    dirty = true;
    var st = $('s3EnvState'); if (st && !silent) st.textContent = '已应用（未保存）';
    var info = $('s3EnvInfo');
    if (info) info.textContent = '氛围近似：' + (timeStr || '未填时间') + ' · ' + scene + ' · ' + weather +
      ' · ' + light + '（仅调色/背景，不改变几何）。';
  }
  function envReset() {
    grade = { mul: [1, 1, 1], add: [0, 0, 0], bg: [0.941, 0.957, 0.984] };
    dirty = true;
    var st = $('s3EnvState'); if (st) st.textContent = '已重置';
    var info = $('s3EnvInfo'); if (info) info.textContent = '已恢复默认氛围。';
  }
  function envSave() {
    var cid = caseId; if (!cid) { status('请先选择案件', true); return; }
    var body = {
      case_id: cid, kind: 'other', label: '现场环境', x: -1, y: -1, z: 0.5,
      note: '案发时间/环境/天气/光照（用于现场氛围还原）',
      metadata: {
        incident_time: (($('s3EnvTime') || {}).value || ''),
        scene: (($('s3EnvScene') || {}).value || ''),
        weather: (($('s3EnvWeather') || {}).value || ''),
        lighting: (($('s3EnvLight') || {}).value || '')
      }
    };
    status('正在保存现场环境…');
    api('/scene/annotation', {
      method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body)
    }).then(function (d) {
      if (d && d.ok === false) throw new Error(d.error || d.message || '保存失败');
      var st = $('s3EnvState'); if (st) st.textContent = '已保存到案件';
      status('现场环境已保存');
    }).catch(function (e) {
      status('保存失败：' + (e && e.message ? e.message : e), true);
    });
  }
  function envLoad() {
    var tEl = $('s3EnvTime'); if (tEl && !tEl.value) tEl.value = envNowLocal();
    var cid = caseId; if (!cid) return;
    api('/scene/annotations?case_id=' + encodeURIComponent(cid)).then(function (d) {
      var list = Array.isArray(d.annotations) ? d.annotations : [];
      for (var i = list.length - 1; i >= 0; i--) {
        var a = list[i];
        if (a.label !== '现场环境') continue;
        var m = null;
        try { m = (typeof a.metadata === 'string') ? JSON.parse(a.metadata) : a.metadata; } catch (e) { m = a.metadata; }
        if (!m || typeof m !== 'object') continue;
        if (tEl) tEl.value = m.incident_time || tEl.value;
        var se = $('s3EnvScene'); if (se && m.scene) se.value = m.scene;
        var we = $('s3EnvWeather'); if (we && m.weather) we.value = m.weather;
        var li = $('s3EnvLight'); if (li && m.lighting) li.value = m.lighting;
        envApply(true);
        var st = $('s3EnvState'); if (st) st.textContent = '已从案件加载';
        return;
      }
    }).catch(function () {});
  }

  /* ================= 全程语音控制与交流（统一走全局豆包全双工实时语音，不走 TTS） ================= */
  var voice = { on: false, starting: false };
  function voiceSet(state, text, reply) {
    if (state !== null && state !== undefined) { var e1 = $('s3VoiceState'); if (e1) e1.textContent = state; }
    if (text !== null && text !== undefined) { var e2 = $('s3VoiceText'); if (e2) e2.textContent = text; }
    if (reply !== null && reply !== undefined) { var e3 = $('s3VoiceReply'); if (e3) e3.textContent = reply; }
  }
  async function voiceStart() {
    if (voice.on || voice.starting) return;
    voice.starting = true;
    try {
      if (typeof cStart !== 'function') throw new Error('语音模块未加载');
      await cStart();
      if (typeof cActive === 'undefined' || !cActive) { voiceStop(true); return; }
      voice.on = true;
      var btn = $('s3VoiceToggle'); if (btn) btn.textContent = '停止语音';
      voiceSet('全双工实时语音中 · 直接说话', '正在聆听…直接说话即可，豆包实时应答。', '');
    } catch (e) {
      voiceSet('启动失败', '语音启动失败：' + (e && e.message ? e.message : e), '');
      voiceStop(true);
    } finally { voice.starting = false; }
  }
  function voiceStop(silent) {
    if (typeof cActive !== 'undefined' && cActive && typeof cTeardown === 'function') { try { cTeardown(); } catch (e) {} }
    voice.on = false;
    var btn = $('s3VoiceToggle'); if (btn) btn.textContent = '开始语音';
    if (!silent) voiceSet('已停止', '', '');
  }
  function voiceSpeak(audioB64, text) {
    if (text) voiceSet(null, null, String(text));
  }
  function voiceSelectIndex(n) {
    if (!annotations.length) return false;
    var i = Math.max(0, Math.min(annotations.length - 1, n - 1));
    selectedAnn = i; renderAnnList(); dirty = true;
    status('已选择：' + (annotations[i].label || annotations[i].kind));
    return true;
  }
  function voiceCommand(text) {
    var t = String(text || '').replace(/\s/g, '');
    if (!t) return null;
    if (/(停止|关闭).*语音/.test(t)) return function () { voiceStop(); };
    if (/(复位|重置视角|回正|回到原位)/.test(t)) return function () { resetView(); };
    if (/(退出全屏|还原窗口)/.test(t)) return function () { toggleSceneFull(false); };
    if (/(全屏|满屏)/.test(t)) return function () { toggleSceneFull(true); };
    if (/(高清|泼溅|真实感|高画质)/.test(t)) return function () { setQualityMode('splat'); };
    if (/(点云|流畅|低画质)/.test(t)) return function () { setQualityMode('point'); };
    if (/(平面图|环境图|示意图|制图)/.test(t)) return function () { planOpen(); };
    if (/(手势|摄像头控制)/.test(t)) return function () { gestureStart(); };
    if (/(放大|拉近|近一点|靠近)/.test(t)) return function () { dist *= 0.82; if (dist < 0.4) dist = 0.4; dirty = true; };
    if (/(缩小|拉远|远一点|远离)/.test(t)) return function () { dist *= 1.22; if (dist > 20) dist = 20; dirty = true; };
    if (/(左转|向左)/.test(t)) return function () { yaw -= 0.3; dirty = true; };
    if (/(右转|向右)/.test(t)) return function () { yaw += 0.3; dirty = true; };
    if (/(上抬|抬高|往上看|抬头)/.test(t)) return function () { pitch -= 0.12; dirty = true; };
    if (/(下压|往下看|低头)/.test(t)) return function () { pitch += 0.12; dirty = true; };
    if (/(选择|选中).*(最近|中心)/.test(t)) return function () { gesturePickNearest(); };
    var m = t.match(/选择第([一二三四五六七八九十\d]+)个/);
    if (m) {
      var map = { '一': 1, '二': 2, '三': 3, '四': 4, '五': 5, '六': 6, '七': 7, '八': 8, '九': 9, '十': 10 };
      var n = map[m[1]] || parseInt(m[1], 10) || 1;
      return function () { voiceSelectIndex(n); };
    }
    if (/(朗读|念一下|播报).*(标注|现场|信息|情况)/.test(t)) return function () {
      var parts = [];
      for (var i = 0; i < Math.min(6, annotations.length); i++) {
        var a = annotations[i];
        parts.push((a.kind || '') + (a.label || ''));
      }
      var txt = annotations.length ? ('现场共' + annotations.length + '条标注：' + parts.join('，')) : '现场暂无标注';
      voiceSet(voice.on ? '监听中' : '已停止', '', txt);
      voiceSpeak('', txt);
    };
    return null;
  }
  /* 语音/文字统一语义入口：与主聊天框、豆包全双工语音完全同源（XZCmd.resolve → DeepSeek 全部工具对话） */
  function semanticAskText(t, source) {
    if (typeof window !== 'undefined' && typeof window.xzSemanticAsk === 'function') {
      return window.xzSemanticAsk(t, source || 'text').then(function (r) {
        return String((r && r.reply) || '');
      });
    }
    return semanticChat(t);
  }
  function voiceAskText(text) {
    var t = String(text || '').trim();
    if (!t) return;
    /* 纯语义理解：与语音同源（统一入口），不再依赖固定指令词 */
    voiceSet(voice.on ? '监听中' : '已停止', '交流：' + t, '思考中…');
    semanticAskText(t, 'text').then(function (reply) {
      voiceSet(voice.on ? '监听中' : '已停止', '交流：' + t, reply || '');
      voiceSpeak('', reply || '');
    }).catch(function (e) {
      // 后端不可用时才退回本地固定指令兜底
      var cmd = voiceCommand(t);
      if (cmd) { cmd(); voiceSpeak('', '好的：' + t); voiceSet(voice.on ? '监听中' : '已停止', '指令：' + t, ''); return; }
      voiceSet('', '', '问答失败：' + ((e && e.message) || '后端未连接'));
    });
  }
  function voiceHandleText(text, backendReply, audio) {
    var t = String(text || '').trim();
    voiceSet(voice.on ? '监听中' : '已停止', t ? ('识别：' + t) : '', backendReply || '');
    if (!t) { if (backendReply) voiceSpeak(audio, backendReply); return; }
    /* 纯语义理解：语音识别文本走统一入口（与文字完全一致的能力与工具） */
    semanticAskText(t, 'voice').then(function (reply) {
      voiceSet(voice.on ? '监听中' : '已停止', '交流：' + t, reply || '');
      if (!backendReply) voiceSpeak('', reply || '');
    }).catch(function () {
      var cmd = voiceCommand(t);
      if (cmd) { cmd(); if (!backendReply) voiceSpeak('', '好的：' + t); return; }
      if (backendReply) voiceSpeak(audio, backendReply);
    });
  }
  function hideToolPanels(exceptId) {
    var ids = ['s3EnvPanel', 's3VoicePanel', 's3GesturePanel', 's3PersonaPanel',
      's3MeasurePanel', 's3AlignPanel', 's3SectionPanel'];
    for (var i = 0; i < ids.length; i++) {
      if (ids[i] === exceptId) continue;
      var el = $(ids[i]);
      if (el) el.classList.remove('show');
    }
    if (exceptId !== 's3MeasurePanel' && measureState.on) setMeasureActive(false);
  }

  /* ================= 嫌疑人再现：投放模拟人到现场3D ================= */
  function personaState(text) { var el = $('s3PersonaState'); if (el) el.textContent = text; }
  function personaInfo(text) { var el = $('s3PersonaInfo'); if (el) el.textContent = text; }
  function personaStepsText() {
    var el = $('s3PersonaSteps');
    if (!el) return;
    if (!persona.steps.length) {
      el.textContent = persona.clothing.length ? ('衣着：' + persona.clothing.join('；')) : '';
      return;
    }
    var cur = persona.steps[persona.stepIdx || 0] || '';
    el.textContent = '动作指引 ' + ((persona.stepIdx || 0) + 1) + '/' + persona.steps.length + '：' + cur +
      (persona.clothing.length ? ('\n衣着：' + persona.clothing.slice(0, 4).join('；')) : '');
  }
  function personaSetImage(dataUrl, autoPlace) {
    var img = new Image();
    img.onload = function () {
      var c = document.createElement('canvas');
      var maxSide = 512;
      var ratio = Math.min(1, maxSide / Math.max(img.width, img.height));
      c.width = Math.max(1, Math.round(img.width * ratio));
      c.height = Math.max(1, Math.round(img.height * ratio));
      var g = c.getContext('2d');
      g.drawImage(img, 0, 0, c.width, c.height);
      persona.img = img;
      persona.dataUrl = dataUrl;
      if (gl && personaTex) {
        gl.bindTexture(gl.TEXTURE_2D, personaTex);
        gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, true);
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, c);
        gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, false);
      }
      if (autoPlace) { persona.placed = true; personaState('已放入现场'); }
      dirty = true;
      status('模拟人图像已载入' + (autoPlace ? '并放入现场' : ''));
    };
    img.onerror = function () { status('图像载入失败', true); };
    img.src = dataUrl;
  }
  function personaReadFile(file, cb) {
    if (!file) return;
    var rd = new FileReader();
    rd.onload = function () { cb(String(rd.result || '')); };
    rd.readAsDataURL(file);
  }
  function personaAnalyzeFromUrl(dataUrl) {
    var cid = caseId;
    if (!cid) { status('请先选择案件', true); }
    var b64 = String(dataUrl || '').replace(/^data:[^,]*,/, '');
    var mime = 'image/jpeg';
    status('正在分析嫌疑人衣着与动作…');
    api('/vision/analyze', {
      method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ image: b64, mime: mime, mode: 'suspect' })
    }, 90000).then(function (d) {
      var text = String((d && d.text) || '');
      persona.analysis = text;
      personaParseAnalysis(text);
      personaInfo('分析完成：' + (persona.clothing.length ? persona.clothing.join('；') : '见图'));
      personaStepsText();
      status('嫌疑人分析完成');
    }).catch(function (e) {
      personaInfo('分析失败：' + (e && e.message ? e.message : e));
      status('分析失败：' + (e && e.message ? e.message : e), true);
    });
  }
  function personaParseAnalysis(text) {
    var a = text.indexOf('{'), b = text.lastIndexOf('}');
    persona.steps = []; persona.clothing = []; persona.posture = '';
    if (a >= 0 && b > a) {
      try {
        var o = JSON.parse(text.substring(a, b + 1));
        if (Array.isArray(o.clothing)) {
          for (var i = 0; i < o.clothing.length; i++) {
            var it = o.clothing[i];
            if (typeof it === 'string') persona.clothing.push(it);
            else if (it) persona.clothing.push([it.item || '', it.color || '', it.detail || ''].join(' ').trim());
          }
        }
        if (o.primary_color) persona.primary = String(o.primary_color);
        if (o.secondary_color) persona.secondary = String(o.secondary_color);
        if (o.posture) persona.posture = String(o.posture);
        var arr = Array.isArray(o.steps) && o.steps.length ? o.steps : (Array.isArray(o.actions) ? o.actions : []);
        for (var j = 0; j < arr.length; j++) {
          if (typeof arr[j] === 'string') persona.steps.push(arr[j]);
        }
        persona.stepIdx = 0;
        return;
      } catch (e) {}
    }
    persona.steps = text.split(/\n+/).map(function (l) { return l.trim(); }).filter(function (l) { return l; }).slice(0, 12);
    persona.stepIdx = 0;
  }
  function personaHeight() {
    if (!model) return 0.3;
    var unit = 1;
    var w = model.world || model.dims;
    if (model.dims && model.dims.y > 1e-9) unit = w.y / model.dims.y;
    var h = (unit >= 0.5 && unit <= 200) ? (1.7 / unit) : (model.dims.y * 0.55);
    var lo = model.dims.y * 0.2, hi = model.dims.y * 0.95;
    if (h < lo) h = lo;
    if (h > hi) h = hi;
    return h;
  }
  function drawPersona(mvp, view) {
    if (!persona.placed || !persona.img || !personaProg || !personaTex || !model) return;
    var h = personaHeight() * (persona.scale || 1);
    var aspect = (persona.img.height > 0) ? (persona.img.width / persona.img.height) : 0.55;
    var wdt = h * Math.max(0.25, Math.min(1.6, aspect));
    var floorY = -model.dims.y / 2;
    var cx = (persona.x || 0) * model.dims.x;
    var cz = (persona.z || 0) * model.dims.z;
    gl.useProgram(personaProg);
    gl.uniformMatrix4fv(pUniMVP, false, mvp);
    gl.uniformMatrix4fv(pUniView, false, view);
    gl.uniform3f(pUniCenter, cx, floorY, cz);
    gl.uniform2f(pUniSize, wdt, h);
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, personaTex);
    gl.uniform1i(pUniTex, 0);
    gl.enable(gl.BLEND);
    gl.blendFunc(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA);
    gl.disable(gl.DEPTH_TEST);
    gl.bindBuffer(gl.ARRAY_BUFFER, personaBuf);
    gl.enableVertexAttribArray(pAttrCorner);
    gl.vertexAttribPointer(pAttrCorner, 2, gl.FLOAT, false, 0, 0);
    gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4);
    gl.disableVertexAttribArray(pAttrCorner);
    gl.disable(gl.BLEND);
    gl.enable(gl.DEPTH_TEST);
  }
  function personaSpeak() {
    var parts = [];
    if (persona.clothing.length) parts.push('衣着：' + persona.clothing.slice(0, 4).join('，'));
    if (persona.steps.length) parts.push('动作指引：' + persona.steps.join('；'));
    var text = parts.join('。') || '暂无指引';
    status('已生成再现指引文本：' + text);
    if (!(typeof cActive !== 'undefined' && cActive)) { try { voiceStart(); } catch (e) {} }
  }
  function personaSave() {
    var cid = caseId;
    if (!cid) { status('请先选择案件', true); return; }
    var meta = {
      clothing: persona.clothing, primary_color: persona.primary, secondary_color: persona.secondary,
      posture: persona.posture, steps: persona.steps, analysis: persona.analysis || '',
      placement: { x: persona.x, z: persona.z, scale: persona.scale }
    };
    var body = {
      case_id: cid, kind: 'other', label: '嫌疑人再现',
      x: 0.5 + (persona.x || 0) * 0.4, y: 0.5, z: 0.5 + (persona.z || 0) * 0.4,
      note: '模拟人投射到现场3D（衣着/动作再现）', metadata: meta
    };
    status('正在保存再现记录…');
    api('/scene/annotation', {
      method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body)
    }).then(function (d) {
      if (d && d.ok === false) throw new Error(d.error || d.message || '保存失败');
      status('再现记录已保存到案件');
      // 同步模拟人图像到文件库（失败不影响记录）
      if (persona.dataUrl) {
        try {
          var arr = atob(String(persona.dataUrl).split(',')[1] || '');
          var u8 = new Uint8Array(arr.length);
          for (var i = 0; i < arr.length; i++) u8[i] = arr.charCodeAt(i);
          var name = encodeURIComponent('嫌疑人再现-模拟人.jpg');
          fetch('http://127.0.0.1:8767/ingest/file?case_id=' + encodeURIComponent(cid) + '&name=' + name, {
            method: 'POST', headers: { 'Content-Type': 'application/octet-stream' }, body: u8
          }).catch(function () {});
        } catch (e) {}
      }
    }).catch(function (e) { status('保存失败：' + (e && e.message ? e.message : e), true); });
  }
  function personaLoadFromCase() {
    if (!caseId) return;
    api('/scene/annotations?case_id=' + encodeURIComponent(caseId)).then(function (d) {
      var list = Array.isArray(d.annotations) ? d.annotations : [];
      for (var i = list.length - 1; i >= 0; i--) {
        var a = list[i];
        if (a.label !== '嫌疑人再现') continue;
        var m = null;
        try { m = (typeof a.metadata === 'string') ? JSON.parse(a.metadata) : a.metadata; } catch (e) { m = null; }
        if (!m) continue;
        persona.clothing = Array.isArray(m.clothing) ? m.clothing : [];
        persona.steps = Array.isArray(m.steps) ? m.steps : [];
        persona.primary = m.primary_color || persona.primary;
        persona.secondary = m.secondary_color || persona.secondary;
        persona.posture = m.posture || '';
        persona.analysis = m.analysis || '';
        if (m.placement) {
          persona.x = Number(m.placement.x) || 0;
          persona.z = Number(m.placement.z) || 0;
          persona.scale = Number(m.placement.scale) || 1;
          var sx = $('s3PersonaX'), sz = $('s3PersonaZ'), ss = $('s3PersonaScale');
          if (sx) sx.value = String(Math.round(persona.x * 40));
          if (sz) sz.value = String(Math.round(persona.z * 40));
          if (ss) ss.value = String(Math.round(persona.scale * 100));
        }
        personaStepsText();
        personaInfo('已从案件加载再现参数');
        return;
      }
    }).catch(function () {});
  }
  function personaStartCam() {
    if (!navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) { status('当前环境不支持摄像头', true); return; }
    var v = $('s3PersonaVideo');
    if (!v) return;
    if (v.srcObject) {
      var tr = v.srcObject.getTracks();
      for (var i = 0; i < tr.length; i++) tr[i].stop();
      v.srcObject = null;
      v.style.display = 'none';
      status('摄像头已关闭');
      return;
    }
    navigator.mediaDevices.getUserMedia({ video: { width: 640, height: 480, facingMode: 'user' }, audio: false })
      .then(function (st) {
        v.srcObject = st;
        v.style.display = 'block';
        v.play();
        status('摄像头已开启：站到画面中后点「放入现场」可抓拍并投射');
      }).catch(function (e) { status('摄像头失败：' + (e && e.message ? e.message : e), true); });
  }
  function personaPlaceCurrent() {
    var v = $('s3PersonaVideo');
    if (!model) { status('请先加载现场三维模型', true); return; }
    if (v && v.srcObject && v.videoWidth > 0) {
      var c = document.createElement('canvas');
      c.width = v.videoWidth;
      c.height = v.videoHeight;
      var g = c.getContext('2d');
      g.drawImage(v, 0, 0, c.width, c.height);
      personaSetImage(c.toDataURL('image/jpeg', 0.9), true);
      return;
    }
    if (persona.img) { persona.placed = true; personaState('已放入现场'); dirty = true; status('已放入现场'); return; }
    status('请先选择模拟人照片或开启摄像头', true);
  }

  /* ---------------- 最小矩阵工具（列主序，与 WebGL 一致） ---------------- */
  function mat4() {
    return new Float32Array([1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]);
  }
  function mul(a, b) {
    var o = new Float32Array(16);
    for (var c = 0; c < 4; c++) {
      for (var r = 0; r < 4; r++) {
        var s = 0;
        for (var k = 0; k < 4; k++) s += a[k * 4 + r] * b[c * 4 + k];
        o[c * 4 + r] = s;
      }
    }
    return o;
  }
  function perspective(fovy, aspect, near, far) {
    var m = new Float32Array(16);
    var f = 1 / Math.tan(fovy / 2);
    m[0] = f / aspect;
    m[5] = f;
    m[10] = (far + near) / (near - far);
    m[11] = -1;
    m[14] = (2 * far * near) / (near - far);
    return m;
  }
  function translate(x, y, z) {
    var m = mat4(); m[12] = x; m[13] = y; m[14] = z; return m;
  }
  function rotX(a) {
    var m = mat4(); var c = Math.cos(a), s = Math.sin(a);
    m[5] = c; m[6] = s; m[9] = -s; m[10] = c; return m;
  }
  function rotY(a) {
    var m = mat4(); var c = Math.cos(a), s = Math.sin(a);
    m[0] = c; m[2] = -s; m[8] = s; m[10] = c; return m;
  }
  function ortho(l, r, b, t, n, f) {
    var m = new Float32Array(16);
    m[0] = 2 / (r - l);
    m[5] = 2 / (t - b);
    m[10] = -2 / (f - n);
    m[12] = -(r + l) / (r - l);
    m[13] = -(t + b) / (t - b);
    m[14] = -(f + n) / (f - n);
    m[15] = 1;
    return m;
  }
  /* 俯视正射视图矩阵：世界 +X → 屏幕右，世界 -Z → 屏幕上方（世界 +Y 为竖轴） */
  function topViewMatrix() {
    return new Float32Array([1, 0, 0, 0, 0, 0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 1]);
  }
  function transformMat4(m, x, y, z) {
    return [
      m[0] * x + m[4] * y + m[8] * z + m[12],
      m[1] * x + m[5] * y + m[9] * z + m[13],
      m[2] * x + m[6] * y + m[10] * z + m[14],
      m[3] * x + m[7] * y + m[11] * z + m[15]
    ];
  }
  function cloudTransformMatrix(transform, baseScale) {
    var k = (transform && transform.scale !== undefined ? Number(transform.scale) : 1) * (baseScale || 1);
    if (!isFinite(k) || k === 0) k = baseScale || 1;
    var yaw = Number(transform && transform.yaw) || 0;
    var c = Math.cos(yaw), sn = Math.sin(yaw);
    return new Float32Array([
      c * k, 0, -sn * k, 0,
      0, k, 0, 0,
      sn * k, 0, c * k, 0,
      (transform && Number(transform.x)) || 0,
      (transform && Number(transform.y)) || 0,
      (transform && Number(transform.z)) || 0, 1
    ]);
  }
  /* 把场景空间裁剪平面 (n·p + d >= 0 保留) 变换到附加模型局部空间 */
  function planeToLocal(n, d, transform, baseScale) {
    var k = (transform && transform.scale !== undefined ? Number(transform.scale) : 1) * (baseScale || 1);
    if (!isFinite(k) || k === 0) k = baseScale || 1;
    var yaw = Number(transform && transform.yaw) || 0;
    var c = Math.cos(yaw), sn = Math.sin(yaw);
    var tx = (transform && Number(transform.x)) || 0;
    var ty = (transform && Number(transform.y)) || 0;
    var tz = (transform && Number(transform.z)) || 0;
    return {
      n: [k * (c * n[0] - sn * n[2]), k * n[1], k * (sn * n[0] + c * n[2])],
      d: d + tx * n[0] + ty * n[1] + tz * n[2]
    };
  }

  /* ---------------- 纯函数：量测计算（离线可测） ---------------- */
  function measureDistance(a, b) {
    var dx = b.x - a.x, dy = b.y - a.y, dz = b.z - a.z;
    return Math.sqrt(dx * dx + dy * dy + dz * dz);
  }
  /* Newell 法：任意 3D 平面多边形面积（不要求点共面误差为零，取最佳平均平面） */
  function measurePolygonArea(pts) {
    if (!pts || pts.length < 3) return 0;
    var nx = 0, ny = 0, nz = 0;
    for (var i = 0; i < pts.length; i++) {
      var a = pts[i], b = pts[(i + 1) % pts.length];
      nx += (a.y - b.y) * (a.z + b.z);
      ny += (a.z - b.z) * (a.x + b.x);
      nz += (a.x - b.x) * (a.y + b.y);
    }
    return 0.5 * Math.sqrt(nx * nx + ny * ny + nz * nz);
  }
  /* 角度：第 2 点（b）为顶点，返回 0..180 度 */
  function measureAngleDeg(a, v, c) {
    if (!a || !v || !c) return 0;
    var ux = a.x - v.x, uy = a.y - v.y, uz = a.z - v.z;
    var wx = c.x - v.x, wy = c.y - v.y, wz = c.z - v.z;
    var lu = Math.sqrt(ux * ux + uy * uy + uz * uz);
    var lw = Math.sqrt(wx * wx + wy * wy + wz * wz);
    if (lu < 1e-12 || lw < 1e-12) return 0;
    var cosv = (ux * wx + uy * wy + uz * wz) / (lu * lw);
    if (cosv > 1) cosv = 1;
    if (cosv < -1) cosv = -1;
    return Math.acos(cosv) * 180 / Math.PI;
  }
  /* 两点垂直高差（沿 Y 轴） */
  function measureHeightDiff(a, b) {
    return Math.abs((b.y || 0) - (a.y || 0));
  }
  /* 点集轴对齐包围盒体积：返回长宽高与体积 */
  function measureBBoxVolume(pts) {
    if (!pts || !pts.length) return { width: 0, height: 0, depth: 0, volume: 0 };
    var minX = Infinity, minY = Infinity, minZ = Infinity;
    var maxX = -Infinity, maxY = -Infinity, maxZ = -Infinity;
    for (var i = 0; i < pts.length; i++) {
      var p = pts[i];
      if (p.x < minX) minX = p.x; if (p.x > maxX) maxX = p.x;
      if (p.y < minY) minY = p.y; if (p.y > maxY) maxY = p.y;
      if (p.z < minZ) minZ = p.z; if (p.z > maxZ) maxZ = p.z;
    }
    var w = maxX - minX, h = maxY - minY, d = maxZ - minZ;
    return { width: w, height: h, depth: d, volume: w * h * d };
  }

  /* ---------------- 纯函数：量测不确定度 / 计量可信度（离线可测） ---------------- */
  /* 估算点云点间距（场景单位）：
   * 1) 采样若干点（最多 maxSample）计算采样点间最近邻距离中位数 sampleNn；
   * 2) 包围盒体积 / 点数^(1/3) 的密度估算 densitySpacing（dims 缺省时用采样包围盒）；
   * 取二者中较小者作为有效点间距（保守估计局部采样分辨率）。 */
  function estimatePointSpacing(positions, count, dims, opts) {
    opts = opts || {};
    var n = (count !== undefined && count > 0) ? count : (positions ? Math.floor(positions.length / 3) : 0);
    if (!positions || !(n > 0)) {
      return { value: 0, sampleNn: 0, densitySpacing: 0, sampled: 0, count: 0 };
    }
    var maxSample = Math.max(4, Math.min(opts.maxSample || 512, 2048));
    var target = Math.min(maxSample, n);
    var step = Math.max(1, Math.floor(n / target));
    var sx = [], sy = [], sz = [];
    var minX = Infinity, minY = Infinity, minZ = Infinity, maxX = -Infinity, maxY = -Infinity, maxZ = -Infinity;
    for (var i = 0; i < n && sx.length < maxSample; i += step) {
      var s = i * 3;
      if (s + 2 >= positions.length) break;
      var x = positions[s], y = positions[s + 1], z = positions[s + 2];
      if (!isFinite(x) || !isFinite(y) || !isFinite(z)) continue;
      sx.push(x); sy.push(y); sz.push(z);
      if (x < minX) minX = x; if (x > maxX) maxX = x;
      if (y < minY) minY = y; if (y > maxY) maxY = y;
      if (z < minZ) minZ = z; if (z > maxZ) maxZ = z;
    }
    var S = sx.length;
    if (S < 2) {
      var vol0 = dims ? (Number(dims.x) || 0) * (Number(dims.y) || 0) * (Number(dims.z) || 0) : 0;
      var d0 = vol0 > 0 ? Math.pow(vol0 / Math.max(1, n), 1 / 3) : 0;
      return { value: d0, sampleNn: 0, densitySpacing: d0, sampled: S, count: n };
    }
    var nnd = new Array(S);
    for (var a = 0; a < S; a++) {
      var best2 = Infinity;
      for (var b = 0; b < S; b++) {
        if (a === b) continue;
        var dx = sx[a] - sx[b], dy = sy[a] - sy[b], dz = sz[a] - sz[b];
        var d2 = dx * dx + dy * dy + dz * dz;
        if (d2 < best2) best2 = d2;
      }
      nnd[a] = best2 < Infinity ? Math.sqrt(best2) : 0;
    }
    nnd.sort(function (p, q) { return p - q; });
    var mid = Math.floor(S / 2);
    var sampleNn = (S % 2) ? nnd[mid] : 0.5 * (nnd[mid - 1] + nnd[mid]);
    var bx = (dims && Number(dims.x) > 0) ? Number(dims.x) : (maxX - minX);
    var by = (dims && Number(dims.y) > 0) ? Number(dims.y) : (maxY - minY);
    var bz = (dims && Number(dims.z) > 0) ? Number(dims.z) : (maxZ - minZ);
    var vol = bx * by * bz;
    var densitySpacing = vol > 0 ? Math.pow(vol / n, 1 / 3) : 0;
    var value = 0;
    if (sampleNn > 0 && densitySpacing > 0) value = Math.min(sampleNn, densitySpacing);
    else if (sampleNn > 0) value = sampleNn;
    else if (densitySpacing > 0) value = densitySpacing;
    return { value: value, sampleNn: sampleNn, densitySpacing: densitySpacing, sampled: S, count: n };
  }

  /* 量测不确定度估计（纯函数）：
   * 误差源：模型尺度 unitMeters（换算）、点云点间距（点位置分辨率）、
   * 拾取像素半径投影换算 pxToWorld、相机深度范围 cameraDistance、面积/多边形顶点数。
   * 距离/高度：abs ≈ √2 · σp；面积：abs ≈ 0.5 · 周长 · σp（顶点数参与独立合成下界）；
   * 角度：abs ≈ Σ atan(σp/臂长)（等臂时 = 2·atan(σp/边长)）。
   * confidence 完全由 rel 与阈值（默认 goodRel=2%、fairRel=5%）推导，不按类型写死。 */
  function estimateMeasurementUncertainty(type, points, opts) {
    opts = opts || {};
    points = points || [];
    var t = (type === 'area' || type === 'angle' || type === 'height') ? type : 'distance';
    var unitProvided = opts.unitMeters !== undefined && Number(opts.unitMeters) > 0;
    var unit = unitProvided ? Number(opts.unitMeters) : 1;
    var calibrated = opts.scaleCalibrated !== undefined ? !!opts.scaleCalibrated : unitProvided;
    var samplingFactor = opts.samplingFactor !== undefined ? Number(opts.samplingFactor) : 1;
    if (!isFinite(samplingFactor) || samplingFactor < 0) samplingFactor = 1;
    var pickPx = opts.pickPixelRadius !== undefined ? Number(opts.pickPixelRadius) : 1;
    if (!isFinite(pickPx) || pickPx < 0) pickPx = 1;
    var depthRel = opts.depthRelative !== undefined ? Number(opts.depthRelative) : 0.002;
    if (!isFinite(depthRel) || depthRel < 0) depthRel = 0.002;

    // 1) 点间距（场景单位）
    var spacingScene = 0;
    var spacingSource = 'none';
    if (opts.spacing && Number(opts.spacing.value) > 0) {
      spacingScene = Number(opts.spacing.value); spacingSource = 'spacing-object';
    } else if (Number(opts.pointSpacing) > 0) {
      spacingScene = Number(opts.pointSpacing); spacingSource = 'pointSpacing';
    } else if (opts.positions && opts.positions.length) {
      var sp = estimatePointSpacing(opts.positions, opts.pointCount, opts.dims, { maxSample: opts.maxSample });
      if (sp.value > 0) { spacingScene = sp.value; spacingSource = 'estimated-from-points'; }
    }
    if (!(spacingScene > 0) && Number(opts.fallbackSpacing) > 0) {
      spacingScene = Number(opts.fallbackSpacing); spacingSource = 'fallback';
    }

    var spacingM = spacingScene * unit;
    var spacingSigma = spacingM * samplingFactor;          // 单点由点间距引入的位置不确定度 (m)
    var pxToWorldScene = 0;
    if (Number(opts.pxToWorldMeters) > 0) pxToWorldScene = Number(opts.pxToWorldMeters) / unit;
    else if (Number(opts.pxToWorld) > 0) pxToWorldScene = Number(opts.pxToWorld);  // 场景单位/px
    var pickSigma = pickPx * pxToWorldScene * unit;        // 单点由拾取像素引入 (m)
    var camDistScene = Number(opts.cameraDistance);
    var depthSigma = (camDistScene > 0) ? camDistScene * unit * depthRel : 0;    // 单点由深度范围引入 (m)
    var sigmaPoint = Math.sqrt(spacingSigma * spacingSigma + pickSigma * pickSigma + depthSigma * depthSigma);
    var insufficient = !(spacingSigma > 0) && !(pickSigma > 0) && !(depthSigma > 0);

    var spacingNote = spacingScene > 0
      ? ('点间距 ' + spacingScene.toFixed(4) + ' 场景单位 ≈ ' + spacingM.toFixed(4) + ' m × 采样系数 ' + samplingFactor + '（来源 ' + spacingSource + '）')
      : '缺少点云点间距（未提供 pointSpacing/positions）';
    var pickNote = pickSigma > 0
      ? ('拾取像素 ±' + pickPx + 'px × ' + (pxToWorldScene * unit).toFixed(5) + ' m/px')
      : '未提供像素投影比例 px->world，拾取像素项按 0 计';
    var depthNote = depthSigma > 0
      ? ('相机深度 ' + camDistScene.toFixed(3) + ' 场景单位 ≈ ' + (camDistScene * unit).toFixed(3) + ' m × 相对深度误差 ' + (depthRel * 100).toFixed(2) + '%')
      : '未提供相机距离，深度项按 0 计';

    var value = 0, abs = 0, unitLabel = 'm';
    var factors = [];
    var i, a, b, L, perim, sqSum;

    if (t === 'distance') {
      if (points.length >= 2) value = measureDistance(points[0], points[1]) * unit;
      abs = Math.SQRT2 * sigmaPoint;
      unitLabel = 'm';
      factors.push({ name: 'pointSpacing', contribution: Math.SQRT2 * spacingSigma, note: spacingNote + ' · 两端点距离按 √2 合成' });
      factors.push({ name: 'pickPixel', contribution: Math.SQRT2 * pickSigma, note: pickNote });
      factors.push({ name: 'depthRange', contribution: Math.SQRT2 * depthSigma, note: depthNote });
    } else if (t === 'height') {
      if (points.length >= 2) value = measureHeightDiff(points[0], points[1]) * unit;
      abs = Math.SQRT2 * sigmaPoint;
      unitLabel = 'm';
      factors.push({ name: 'pointSpacing', contribution: Math.SQRT2 * spacingSigma, note: spacingNote + ' · 垂直高差两端点按 √2 合成' });
      factors.push({ name: 'pickPixel', contribution: Math.SQRT2 * pickSigma, note: pickNote });
      factors.push({ name: 'depthRange', contribution: Math.SQRT2 * depthSigma, note: depthNote });
    } else if (t === 'area') {
      if (points.length >= 3) value = measurePolygonArea(points) * unit * unit;
      unitLabel = 'm²';
      perim = 0; sqSum = 0;
      for (i = 0; i < points.length; i++) {
        a = points[i]; b = points[(i + 1) % points.length];
        L = measureDistance(a, b) * unit;
        perim += L; sqSum += L * L;
      }
      abs = 0.5 * perim * sigmaPoint;
      factors.push({ name: 'pointSpacing', contribution: 0.5 * perim * spacingSigma, note: spacingNote + ' · 多边形周长 ' + perim.toFixed(3) + ' m' });
      factors.push({ name: 'pickPixel', contribution: 0.5 * perim * pickSigma, note: pickNote });
      factors.push({ name: 'depthRange', contribution: 0.5 * perim * depthSigma, note: depthNote });
      factors.push({
        name: 'vertexCount',
        contribution: 0.5 * sigmaPoint * Math.sqrt(sqSum),
        note: '多边形 ' + points.length + ' 个顶点/' + points.length + ' 条边：独立误差平方和合成下界，总误差取线性周长保守上界 0.5×周长×σ'
      });
    } else { // angle
      unitLabel = '°';
      if (points.length >= 3) {
        value = measureAngleDeg(points[0], points[1], points[2]);
        var l1 = measureDistance(points[0], points[1]) * unit;
        var l2 = measureDistance(points[2], points[1]) * unit;
        var angTerm = function (sig) {
          var s = 0;
          if (l1 > 1e-9) s += Math.atan(sig / l1);
          if (l2 > 1e-9) s += Math.atan(sig / l2);
          return s * 180 / Math.PI;
        };
        abs = angTerm(sigmaPoint);
        factors.push({
          name: 'pointSpacing', contribution: angTerm(spacingSigma),
          note: spacingNote + ' · 两臂长 ' + l1.toFixed(3) + ' / ' + l2.toFixed(3) + ' m，按 Σ atan(σ/臂长) 估算（等臂≈2·atan(σ/边长)）'
        });
        factors.push({ name: 'pickPixel', contribution: angTerm(pickSigma), note: pickNote });
        factors.push({ name: 'depthRange', contribution: angTerm(depthSigma), note: depthNote });
      } else {
        factors.push({ name: 'pointSpacing', contribution: 0, note: spacingNote + ' · 角度量测需要 3 点' });
        factors.push({ name: 'pickPixel', contribution: 0, note: pickNote });
        factors.push({ name: 'depthRange', contribution: 0, note: depthNote });
      }
    }

    factors.push({
      name: 'modelScale', contribution: 0,
      note: calibrated
        ? ('尺度单位：unitMeters=' + unit + '（已标定，换算为真实单位）')
        : '未标定尺度：unitMeters 缺省为 1，绝对误差按场景单位；未标定尺度时误差为相对值'
    });

    var rel;
    if (Math.abs(value) > 1e-12) rel = abs / Math.abs(value) * 100;
    else rel = abs > 0 ? 100 : 0;
    if (!isFinite(rel)) rel = 0;
    var goodRel = (opts.goodRel !== undefined && isFinite(Number(opts.goodRel))) ? Number(opts.goodRel) : 2;
    var fairRel = (opts.fairRel !== undefined && isFinite(Number(opts.fairRel))) ? Number(opts.fairRel) : 5;
    if (!(fairRel >= goodRel)) fairRel = goodRel;
    var confidence;
    if (insufficient || !isFinite(abs)) confidence = 'poor';
    else if (rel <= goodRel) confidence = 'good';
    else if (rel <= fairRel) confidence = 'fair';
    else confidence = 'poor';

    return {
      abs: abs,
      rel: rel,
      confidence: confidence,
      factors: factors,
      unit: unitLabel,
      value: value,
      scaleCalibrated: calibrated,
      unitMeters: unit,
      spacing: { scene: spacingScene, meters: spacingM, source: spacingSource },
      sigmaPoint: sigmaPoint,
      thresholds: { goodRel: goodRel, fairRel: fairRel },
      insufficientInputs: insufficient,
      note: calibrated ? '' : '未标定尺度时误差为相对值'
    };
  }
  function confidenceLabel(c) {
    if (c === 'good') return '良好';
    if (c === 'fair') return '一般';
    return '较差';
  }
  function formatUncertaintyShort(u, type) {
    if (!u || !isFinite(Number(u.abs))) return '';
    var a = Number(u.abs);
    var rel = Number(u.rel);
    if (!isFinite(rel)) rel = 0;
    var tu = u.unit || (type === 'angle' ? '°' : (type === 'area' ? 'm²' : 'm'));
    var absTxt;
    if (tu === '°') absTxt = a.toFixed(1) + '°';
    else if (tu === 'm²') absTxt = (a >= 0.01 ? a.toFixed(2) : a.toFixed(4)) + ' m²';
    else absTxt = (a >= 0.01 ? a.toFixed(2) : a.toFixed(4)) + ' m';
    if (u.scaleCalibrated === false) {
      if (tu !== '°') absTxt = absTxt.replace(' m²', ' 场景单位²').replace(' m', ' 场景单位');
      return '±' + absTxt + ' (相对 ' + rel.toFixed(1) + '% ' + confidenceLabel(u.confidence) + '·未标定尺度)';
    }
    return '±' + absTxt + ' (' + rel.toFixed(1) + '% ' + confidenceLabel(u.confidence) + ')';
  }
  function projectToScreen(mvp, p, W, H) {
    var cx = mvp[0] * p.x + mvp[4] * p.y + mvp[8] * p.z + mvp[12];
    var cy = mvp[1] * p.x + mvp[5] * p.y + mvp[9] * p.z + mvp[13];
    var cw = mvp[3] * p.x + mvp[7] * p.y + mvp[11] * p.z + mvp[15];
    if (!(cw > 1e-6)) return { visible: false, w: cw, x: 0, y: 0, ndcX: 0, ndcY: 0 };
    var ndcX = cx / cw, ndcY = cy / cw;
    return {
      visible: true, w: cw, ndcX: ndcX, ndcY: ndcY,
      x: (ndcX * 0.5 + 0.5) * W,
      y: (1 - (ndcY * 0.5 + 0.5)) * H
    };
  }
  /* 屏幕射线附近点云拾取（纯 CPU，真实透视投影）。
   * clouds: [{positions, count?, matrix?}]；返回场景坐标与相机深度（w 越大越远）。 */
  function pickNearestPoint(clouds, mvp, ndcX, ndcY, W, H, opts) {
    opts = opts || {};
    var radiusPx = opts.radiusPx || 16;
    var maxRadiusPx = opts.maxRadiusPx || 56;
    var clipPlane = opts.clipPlane || null;
    var r2 = radiusPx * radiusPx, mr2 = maxRadiusPx * maxRadiusPx;
    var bestNear = null;   // 半径内、最近相机（最小 w）的点
    var bestFallback = null; // 半径外但更近屏幕的点
    if (!clouds || !mvp) return null;
    for (var ci = 0; ci < clouds.length; ci++) {
      var cl = clouds[ci];
      if (!cl || !cl.positions) continue;
      var P = cl.positions;
      var n = cl.count !== undefined ? cl.count : Math.floor(P.length / 3);
      var M = cl.matrix || null;
      var step = opts.step || (n > 220000 ? 2 : 1);
      for (var i = 0; i < n; i += step) {
        var s = i * 3;
        var x = P[s], y = P[s + 1], z = P[s + 2];
        if (M) {
          var t = transformMat4(M, x, y, z);
          x = t[0]; y = t[1]; z = t[2];
        }
        if (clipPlane) {
          if (clipPlane.n[0] * x + clipPlane.n[1] * y + clipPlane.n[2] * z + clipPlane.d < 0) continue;
        }
        var cxp = mvp[0] * x + mvp[4] * y + mvp[8] * z + mvp[12];
        var cyp = mvp[1] * x + mvp[5] * y + mvp[9] * z + mvp[13];
        var cwp = mvp[3] * x + mvp[7] * y + mvp[11] * z + mvp[15];
        if (!(cwp > 1e-5)) continue;
        var sx = cxp / cwp, sy = cyp / cwp;
        var dx = (sx - ndcX) * W * 0.5;
        var dy = (sy - ndcY) * H * 0.5;
        var d2 = dx * dx + dy * dy;
        if (d2 <= r2) {
          if (!bestNear || cwp < bestNear.depth || (cwp === bestNear.depth && d2 < bestNear._d2)) {
            bestNear = { x: x, y: y, z: z, depth: cwp, distPx: Math.sqrt(d2), index: i, modelIndex: ci, _d2: d2 };
          }
        } else if (d2 <= mr2) {
          if (!bestFallback || d2 < bestFallback._d2) {
            bestFallback = { x: x, y: y, z: z, depth: cwp, distPx: Math.sqrt(d2), index: i, modelIndex: ci, _d2: d2 };
          }
        }
      }
    }
    var best = bestNear || bestFallback;
    if (!best) return null;
    delete best._d2;
    return best;
  }
  /* XZ 平面质心 + 主轴角度（PCA，2×2 协方差解析解） */
  function pcaYawFromPoints(pos, count, stride) {
    var n = count !== undefined ? count : Math.floor(pos.length / 3);
    if (!(n > 0)) return { cx: 0, cy: 0, cz: 0, angle: 0, spread: 0 };
    var step = stride || Math.max(1, Math.floor(n / 24000));
    var mx = 0, my = 0, mz = 0, c = 0;
    for (var i = 0; i < n; i += step) {
      mx += pos[i * 3]; my += pos[i * 3 + 1]; mz += pos[i * 3 + 2]; c++;
    }
    if (!c) return { cx: 0, cy: 0, cz: 0, angle: 0, spread: 0 };
    mx /= c; my /= c; mz /= c;
    var xx = 0, xz = 0, zz = 0;
    for (var j = 0; j < n; j += step) {
      var dx = pos[j * 3] - mx, dz = pos[j * 3 + 2] - mz;
      xx += dx * dx; xz += dx * dz; zz += dz * dz;
    }
    xx /= c; xz /= c; zz /= c;
    var angle = 0.5 * Math.atan2(2 * xz, xx - zz);
    return { cx: mx, cy: my, cz: mz, angle: angle, spread: Math.sqrt(Math.max(0, xx + zz)) };
  }
  /* 自动配准初始估计：把 src 点云质心/主轴对齐到 dst 点云。
   * src/dst 为各自归一化坐标点云，srcUnit/dstUnit 为其各归一化单位对应的原模型尺度。
   * 返回 {x,y,z,yaw,scale,baseScale}（场景坐标系中的额外模型变换）。 */
  function pcaAlignParams(srcPos, srcCount, srcUnit, dstPos, dstCount, dstUnit) {
    var s = pcaYawFromPoints(srcPos, srcCount);
    var d = pcaYawFromPoints(dstPos, dstCount);
    var yaw = s.angle - d.angle;   // rotY(yaw) 使源主轴角度 phi → phi - yaw
    while (yaw > Math.PI / 2) yaw -= Math.PI;
    while (yaw < -Math.PI / 2) yaw += Math.PI;
    var baseScale = (srcUnit > 0 && dstUnit > 0) ? (srcUnit / dstUnit) : 1;
    var c = Math.cos(yaw), sn = Math.sin(yaw);
    var ex = s.cx * baseScale, ey = s.cy * baseScale, ez = s.cz * baseScale;
    var rx = c * ex + sn * ez;
    var rz = -sn * ex + c * ez;
    return {
      x: d.cx - rx,
      y: d.cy - ey,
      z: d.cz - rz,
      yaw: yaw,
      scale: 1,
      baseScale: baseScale
    };
  }

  /* 当前剖面裁剪平面（场景坐标，dot(n,p)+d >= 0 保留）；未开启返回 null */
  function currentSectionPlane() {
    if (!sectionState.on) return null;
    var axis = sectionState.axis | 0;
    if (axis < 0 || axis > 2) axis = 1;
    var sign = sectionState.flip ? -1 : 1;
    var n = [0, 0, 0];
    n[axis] = sign;
    return { n: n, d: -sign * (Number(sectionState.pos) || 0) };
  }
  function setClipUniform(loc, plane) {
    if (!gl || !loc) return;
    if (!plane) gl.uniform4f(loc, 0, 0, 0, 1);
    else gl.uniform4f(loc, plane.n[0], plane.n[1], plane.n[2], plane.d);
  }

  /* ---------------- WebGL ---------------- */
  function compileShader(type, src) {
    var sh = gl.createShader(type);
    gl.shaderSource(sh, src);
    gl.compileShader(sh);
    if (!gl.getShaderParameter(sh, gl.COMPILE_STATUS)) {
      var log = gl.getShaderInfoLog(sh);
      gl.deleteShader(sh);
      throw new Error('着色器编译失败：' + log);
    }
    return sh;
  }

  function createProgram(vsSrc, fsSrc) {
    var vs = compileShader(gl.VERTEX_SHADER, vsSrc);
    var fs = compileShader(gl.FRAGMENT_SHADER, fsSrc);
    var p = gl.createProgram();
    gl.attachShader(p, vs);
    gl.attachShader(p, fs);
    gl.linkProgram(p);
    gl.deleteShader(vs);
    gl.deleteShader(fs);
    if (!gl.getProgramParameter(p, gl.LINK_STATUS)) {
      throw new Error('着色器链接失败：' + gl.getProgramInfoLog(p));
    }
    return p;
  }

  function initGL() {
    canvas = $('s3Canvas');
    if (!canvas) throw new Error('缺少画布');
    try {
      gl = canvas.getContext('webgl', {
        alpha: false, antialias: false, premultipliedAlpha: true,
        powerPreference: 'high-performance', desynchronized: true,
        preserveDrawingBuffer: false
      });
    } catch (e) { gl = null; }
    if (!gl) gl = canvas.getContext('experimental-webgl');
    if (!gl) throw new Error('当前环境不支持 WebGL');

    var vsSrc = [
      'attribute vec3 aPos;',
      'attribute vec3 aColor;',
      'uniform mat4 uMVP;',
      'uniform float uPointSize;',
      'uniform vec4 uClip;',
      'varying vec3 vColor;',
      'varying float vClip;',
      'void main(){',
      '  vColor = aColor;',
      '  vClip = dot(aPos, uClip.xyz) + uClip.w;',
      '  gl_PointSize = uPointSize;',
      '  gl_Position = uMVP * vec4(aPos, 1.0);',
      '}'
    ].join('\n');
    var fsSrc = [
      'precision mediump float;',
      'varying vec3 vColor;',
      'varying float vClip;',
      'uniform vec3 uMul;',
      'uniform vec3 uAdd;',
      'void main(){',
      '  if (vClip < 0.0) discard;',
      '  gl_FragColor = vec4(clamp(vColor * uMul + uAdd, 0.0, 1.0), 1.0);',
      '}'
    ].join('\n');

    prog = createProgram(vsSrc, fsSrc);
    attrPos = gl.getAttribLocation(prog, 'aPos');
    attrColor = gl.getAttribLocation(prog, 'aColor');
    uniMVP = gl.getUniformLocation(prog, 'uMVP');
    uniPointSize = gl.getUniformLocation(prog, 'uPointSize');
    uniMulPoint = gl.getUniformLocation(prog, 'uMul');
    uniAddPoint = gl.getUniformLocation(prog, 'uAdd');
    uniClip = gl.getUniformLocation(prog, 'uClip');

    // 高斯泼溅程序：点精灵按深度/尺度缩放，圆形软边乘 opacity
    var gvsSrc = [
      'attribute vec3 aPos;',
      'attribute vec3 aColor;',
      'attribute vec2 aGauss;',        // x = 归一化半径, y = opacity
      'uniform mat4 uMVP;',
      'uniform float uPointScale;',
      'uniform vec4 uClip;',
      'varying vec3 vColor;',
      'varying float vOpacity;',
      'varying float vClip;',
      'void main(){',
      '  vColor = aColor;',
      '  vOpacity = aGauss.y;',
      '  vClip = dot(aPos, uClip.xyz) + uClip.w;',
      '  vec4 clip = uMVP * vec4(aPos, 1.0);',
      '  float w = max(clip.w, 0.0001);',
      '  gl_PointSize = clamp(uPointScale * aGauss.x / w, 1.0, ' + SPLAT_POINT_MAX.toFixed(1) + ');',
      '  gl_Position = clip;',
      '}'
    ].join('\n');
    var gfsSrc = [
      'precision mediump float;',
      'varying vec3 vColor;',
      'varying float vOpacity;',
      'varying float vClip;',
      'uniform vec3 uMul;',
      'uniform vec3 uAdd;',
      'void main(){',
      '  if (vClip < 0.0) discard;',
      '  vec2 pc = gl_PointCoord * 2.0 - 1.0;',
      '  float d2 = dot(pc, pc);',
      '  if (d2 > 1.0) discard;',
      '  float r = sqrt(d2);',
      '  float a = vOpacity * exp(-2.5 * d2) * (1.0 - smoothstep(0.75, 1.0, r));',
      '  if (a < 0.001) discard;',
      '  gl_FragColor = vec4(clamp(vColor * uMul + uAdd, 0.0, 1.0), a);',
      '}'
    ].join('\n');
    gaussProg = createProgram(gvsSrc, gfsSrc);
    gAttrPos = gl.getAttribLocation(gaussProg, 'aPos');
    gAttrColor = gl.getAttribLocation(gaussProg, 'aColor');
    gAttrGauss = gl.getAttribLocation(gaussProg, 'aGauss');
    gUniMVP = gl.getUniformLocation(gaussProg, 'uMVP');
    gUniScale = gl.getUniformLocation(gaussProg, 'uPointScale');
    gUniMul = gl.getUniformLocation(gaussProg, 'uMul');
    gUniAdd = gl.getUniformLocation(gaussProg, 'uAdd');
    gUniClip = gl.getUniformLocation(gaussProg, 'uClip');

    // EWA 高斯椭球泼溅：实例化四边形 + 2D 协方差投影 + 深度排序
    instExt = gl.getExtension('ANGLE_instanced_arrays');
    if (instExt) {
      var svs = [
        'attribute vec3 aPos;',
        'attribute vec3 aCovA;',      // Σxx, Σxy, Σxz
        'attribute vec3 aCovB;',      // Σyy, Σyz, Σzz
        'attribute vec3 aColor;',
        'attribute float aOpacity;',
        'attribute vec3 aShR;',       // SH1 一阶系数（R 通道 3 项）
        'attribute vec3 aShG;',       // SH1（G 通道）
        'attribute vec3 aShB;',       // SH1（B 通道）
        'attribute vec2 aCorner;',
        'uniform mat4 uMVP;',
        'uniform mat4 uView;',
        'uniform vec2 uViewport;',
        'uniform float uFocal;',
        'uniform float uMaxR;',
        'uniform vec4 uClip;',
        'uniform vec3 uCamPos;',      // 相机在模型空间的位置（SH1 视线方向）
        'uniform float uSH;',         // >0.5 启用 SH1 视角相关颜色
        'uniform float uDilate;',     // 抗锯齿低通（默认 0.5；AA 模式 0.3）
        'uniform float uAAComp;',     // >0.5 启用 sqrt(detBase/detNew) 不透明度补偿
        'varying vec3 vColor;',
        'varying float vAlpha;',
        'varying vec2 vLocal;',
        'varying float vClip;',
        'void main(){',
        '  vec4 cam = uView * vec4(aPos, 1.0);',
        '  vec4 clip = uMVP * vec4(aPos, 1.0);',
        '  float tz = -cam.z;',
        '  if (tz < 0.05 || clip.w <= 0.0001) {',
        '    gl_Position = vec4(0.0, 0.0, 2.0, 1.0); vAlpha = 0.0; vLocal = vec2(0.0); vColor = vec3(0.0); vClip = -1.0;',
        '    return;',
        '  }',
        '  vClip = dot(aPos, uClip.xyz) + uClip.w;',
        '  mat3 W = mat3(uView);',
        '  mat3 S = mat3(aCovA.x, aCovA.y, aCovA.z, aCovA.y, aCovB.x, aCovB.y, aCovA.z, aCovB.y, aCovB.z);',
        '  float fx = uFocal / tz;',
        '  float fy = uFocal / tz;',
        '  vec3 J0 = vec3(fx, 0.0, -fx * cam.x / tz);',
        '  vec3 J1 = vec3(0.0, fy, -fy * cam.y / tz);',
        '  vec3 K0 = vec3(dot(J0, W[0]), dot(J0, W[1]), dot(J0, W[2]));',
        '  vec3 K1 = vec3(dot(J1, W[0]), dot(J1, W[1]), dot(J1, W[2]));',
        '  vec3 S0 = S[0];',
        '  vec3 S1 = S[1];',
        '  vec3 S2 = S[2];',
        '  vec3 t0 = vec3(dot(S0, K0), dot(S1, K0), dot(S2, K0));',
        '  vec3 t1 = vec3(dot(S0, K1), dot(S1, K1), dot(S2, K1));',
        '  float T00 = dot(K0, t0);',
        '  float T01 = dot(K0, t1);',
        '  float T11 = dot(K1, t1);',
        '  float b = T01;',
        '  float detBase = max(T00 * T11 - b * b, 1e-12);',
        '  float a = T00 + uDilate;',
        '  float c = T11 + uDilate;',
        '  float detNew = max(a * c - b * b, 1e-12);',
        '  float mid = 0.5 * (a + c);',
        '  float rad = sqrt(max(mid * mid - a * c + b * b, 0.0));',
        '  float l1 = mid + rad;',
        '  float l2 = max(mid - rad, 0.1);',
        '  float r1 = min(sqrt(l1), uMaxR);',
        '  float r2 = min(sqrt(l2), uMaxR);',
        '  vec2 e1 = (abs(b) > 0.00001) ? normalize(vec2(b, l1 - a)) : vec2(1.0, 0.0);',
        '  vec2 e2 = vec2(-e1.y, e1.x);',
        '  vec2 off = e1 * (aCorner.x * r1 * 3.0) + e2 * (aCorner.y * r2 * 3.0);',
        '  vec2 ndc = clip.xy / clip.w + off * 2.0 / uViewport;',
        '  gl_Position = vec4(ndc * clip.w, clip.z, clip.w);',
        '  vec3 col = aColor;',
        '  if (uSH > 0.5) {',
        '    vec3 dir = normalize(aPos - uCamPos);',
        '    vec3 yb = vec3(-0.4886025119029199 * dir.y, 0.4886025119029199 * dir.z, -0.4886025119029199 * dir.x);',
        '    col += vec3(dot(aShR, yb), dot(aShG, yb), dot(aShB, yb));',
        '  }',
        '  vColor = col;',
        '  vAlpha = aOpacity * mix(1.0, sqrt(detBase / detNew), uAAComp);',
        '  vLocal = aCorner * 3.0;',
        '}'
      ].join('\n');
      var sfs = [
        'precision mediump float;',
        'varying vec3 vColor;',
        'varying float vAlpha;',
        'varying vec2 vLocal;',
        'varying float vClip;',
        'uniform vec3 uMul;',
        'uniform vec3 uAdd;',
        'void main(){',
        '  if (vClip < 0.0) discard;',
        '  float d = dot(vLocal, vLocal);',
        '  if (d > 9.0) discard;',
        '  float a = vAlpha * exp(-0.5 * d);',
        '  if (a < 0.001) discard;',
        '  vec3 c = clamp(vColor * uMul + uAdd, 0.0, 1.0);',
        '  gl_FragColor = vec4(c * a, a);',   // 预乘 alpha
        '}'
      ].join('\n');
      splatProg = createProgram(svs, sfs);
      spAttrPos = gl.getAttribLocation(splatProg, 'aPos');
      spAttrCovA = gl.getAttribLocation(splatProg, 'aCovA');
      spAttrCovB = gl.getAttribLocation(splatProg, 'aCovB');
      spAttrColor = gl.getAttribLocation(splatProg, 'aColor');
      spAttrOp = gl.getAttribLocation(splatProg, 'aOpacity');
      spAttrCorner = gl.getAttribLocation(splatProg, 'aCorner');
      spUniMVP = gl.getUniformLocation(splatProg, 'uMVP');
      spUniView = gl.getUniformLocation(splatProg, 'uView');
      spUniViewport = gl.getUniformLocation(splatProg, 'uViewport');
      spUniFocal = gl.getUniformLocation(splatProg, 'uFocal');
      spUniMaxR = gl.getUniformLocation(splatProg, 'uMaxR');
      spUniMul = gl.getUniformLocation(splatProg, 'uMul');
      spUniAdd = gl.getUniformLocation(splatProg, 'uAdd');
      spUniClip = gl.getUniformLocation(splatProg, 'uClip');
      spAttrShR = gl.getAttribLocation(splatProg, 'aShR');
      spAttrShG = gl.getAttribLocation(splatProg, 'aShG');
      spAttrShB = gl.getAttribLocation(splatProg, 'aShB');
      spUniCam = gl.getUniformLocation(splatProg, 'uCamPos');
      spUniSH = gl.getUniformLocation(splatProg, 'uSH');
      spUniDilate = gl.getUniformLocation(splatProg, 'uDilate');
      spUniComp = gl.getUniformLocation(splatProg, 'uAAComp');
      spLocList = [spAttrPos, spAttrCovA, spAttrCovB, spAttrColor, spAttrOp, spAttrCorner, spAttrShR, spAttrShG, spAttrShB];
      spInstBuf = gl.createBuffer();
      spCornerBuf = gl.createBuffer();
      gl.bindBuffer(gl.ARRAY_BUFFER, spCornerBuf);
      gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1, -1, 1, -1, -1, 1, 1, 1]), gl.STATIC_DRAW);
    }

    // 嫌疑人再现：广告牌人物（相机朝向的贴图四边形）
    var pvs = [
      'attribute vec2 aCorner;',
      'uniform mat4 uMVP;',
      'uniform mat4 uView;',
      'uniform vec3 uCenter;',
      'uniform vec2 uSize;',
      'varying vec2 vUv;',
      'void main(){',
      '  vec3 right = vec3(uView[0][0], uView[1][0], uView[2][0]);',
      '  vec3 up = vec3(0.0, 1.0, 0.0);',
      '  vec3 pos = uCenter + right * (aCorner.x * uSize.x * 0.5) + up * (aCorner.y * uSize.y);',
      '  vUv = vec2(aCorner.x * 0.5 + 0.5, aCorner.y);',
      '  gl_Position = uMVP * vec4(pos, 1.0);',
      '}'
    ].join('\n');
    var pfs = [
      'precision mediump float;',
      'uniform sampler2D uTex;',
      'varying vec2 vUv;',
      'void main(){',
      '  vec4 c = texture2D(uTex, vUv);',
      '  if (c.a < 0.25) discard;',
      '  float edge = smoothstep(0.0, 0.04, vUv.x) * smoothstep(0.0, 0.04, 1.0 - vUv.x);',
      '  gl_FragColor = vec4(c.rgb, c.a * edge);',
      '}'
    ].join('\n');
    personaProg = createProgram(pvs, pfs);
    if (personaProg) {
      pAttrCorner = gl.getAttribLocation(personaProg, 'aCorner');
      pUniMVP = gl.getUniformLocation(personaProg, 'uMVP');
      pUniView = gl.getUniformLocation(personaProg, 'uView');
      pUniCenter = gl.getUniformLocation(personaProg, 'uCenter');
      pUniSize = gl.getUniformLocation(personaProg, 'uSize');
      pUniTex = gl.getUniformLocation(personaProg, 'uTex');
      personaBuf = gl.createBuffer();
      gl.bindBuffer(gl.ARRAY_BUFFER, personaBuf);
      gl.bufferData(gl.ARRAY_BUFFER, new Float32Array([-1, 0, 1, 0, -1, 1, 1, 1]), gl.STATIC_DRAW);
      personaTex = gl.createTexture();
      gl.bindTexture(gl.TEXTURE_2D, personaTex);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 1, 1, 0, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array([124, 92, 255, 180]));
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    }

    posBuf = gl.createBuffer();
    colBuf = gl.createBuffer();
    sizeOpBuf = gl.createBuffer();
    annPosBuf = gl.createBuffer();
    annColBuf = gl.createBuffer();
    selColBuf = gl.createBuffer();
    gl.bindBuffer(gl.ARRAY_BUFFER, selColBuf);
    gl.bufferData(gl.ARRAY_BUFFER, new Float32Array(ANN_SELECTED_COLOR), gl.STATIC_DRAW);

    if (!eventsBound) { bindInputs(); eventsBound = true; }
    try { fpInitGL(); } catch (e3) { try { console.warn('[fp] 户型着色器初始化失败', e3); } catch (e4) {} }
    glReady = true;
  }

  function bindInputs() {
    canvas.addEventListener('contextmenu', function (e) { e.preventDefault(); });
    canvas.addEventListener('pointerdown', function (e) {
      lastX = e.clientX; lastY = e.clientY; dragMoved = 0;
      if (e.button === 2 || e.shiftKey) {
        panning = true;
        canvas.classList.add('dragging');
        try { canvas.setPointerCapture(e.pointerId); } catch (_) {}
        return;
      }
      if (e.button !== 0) return;
      dragging = true;
      canvas.classList.add('dragging');
      try { canvas.setPointerCapture(e.pointerId); } catch (_) {}
    });
    canvas.addEventListener('pointermove', function (e) {
      if (!dragging && !panning) return;
      var dx = e.clientX - lastX, dy = e.clientY - lastY;
      lastX = e.clientX; lastY = e.clientY;
      dragMoved += Math.abs(dx) + Math.abs(dy);
      if (panning) {
        var k = 0.0016 * dist;
        panX -= dx * k;
        panY += dy * k;
        if (panX > 3) panX = 3; if (panX < -3) panX = -3;
        if (panY > 3) panY = 3; if (panY < -3) panY = -3;
      } else {
        yaw += dx * 0.008;
        pitch += dy * 0.008;
        var lim = Math.PI / 2 - 0.05;
        if (pitch > lim) pitch = lim;
        if (pitch < -lim) pitch = -lim;
      }
      dirty = true;
    });
    canvas.addEventListener('pointerup', function (e) {
      var wasDrag = dragging || panning;
      dragging = false; panning = false;
      canvas.classList.remove('dragging');
      if (!wasDrag) return;
      if (model && model.gs) model.gs.orderKey = '';   // 松手强制重排一次
      dirty = true;
      if (dragMoved < 6 && !e.shiftKey && e.button !== 2) {
        if (measureState.on) {
          handleMeasureCanvasClick(e);
        } else {
          recordPick(e);
          pickPoiAt(e);
        }
      }
    });
    canvas.addEventListener('pointercancel', function () {
      dragging = false; panning = false;
      if (canvas) canvas.classList.remove('dragging');
    });
    canvas.addEventListener('dblclick', function () { resetView(); });
    canvas.addEventListener('wheel', function (e) {
      e.preventDefault();
      dist *= Math.exp((e.deltaY || 0) * 0.0012);
      if (dist < 0.4) dist = 0.4;
      if (dist > 20) dist = 20;
      dirty = true;
    }, { passive: false });
  }

  function syncCanvasSize() {
    if (!canvas) return;
    var w = canvas.clientWidth || 0;
    var h = canvas.clientHeight || 0;
    if (w <= 0 || h <= 0) return;
    var tcfg = TIERS[tier] || TIERS.high;
    var maxDpr = (quality === 'point') ? Math.min(tcfg.dpr, 1) : tcfg.dpr;
    var dpr = Math.min(maxDpr, window.devicePixelRatio || 1);
    if (adaptiveRes && (dragging || panning)) dpr *= 0.7;   // 交互期自适应降分辨率，松手恢复
    var pw = Math.max(1, Math.round(w * dpr));
    var ph = Math.max(1, Math.round(h * dpr));
    if (canvas.width !== pw || canvas.height !== ph) {
      canvas.width = pw;
      canvas.height = ph;
    }
  }

  function draw() {
    if (!gl || !canvas) return;
    var off = renderOverride;
    if (!off) syncCanvasSize();
    if (canvas.width <= 1 || canvas.height <= 1) return;
    // 空闲跳过：相机/模型/标注无变化时不再重绘，节省 GPU 与 CPU
    var wantKey = yaw.toFixed(3) + '|' + pitch.toFixed(3) + '|' + dist.toFixed(3);
    var wantSplatNow = (quality === 'splat');
    // 只有高清泼溅模式需要重排；点云模式不更新 orderKey，否则空闲时会每帧全速重绘
    var pendingSort = !off && !!(wantSplatNow && model && model.gs && splatProg && (model.gs.orderKey !== wantKey) &&
      (performance.now() - model.gs.lastSort > 450));
    if (!off && !dirty && !pendingSort) return;
    dirty = false;
    var __t0 = performance.now();
    gl.viewport(0, 0, canvas.width, canvas.height);
    gl.clearColor(grade.bg[0], grade.bg[1], grade.bg[2], 1);
    gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT);
    if (!model || !prog || !pointCount) {
      if (!off) { viewSnapshot = null; drawOverlay(); }
      return;
    }

    var aspect = canvas.width / Math.max(1, canvas.height);
    var fov = 45 * Math.PI / 180;
    var proj, view;
    if (off && off.proj && off.view) {
      proj = off.proj; view = off.view;
    } else {
      proj = perspective(fov, aspect, 0.01, 100);
      view = mul(translate(0, 0, -dist),
        mul(rotX(pitch), mul(rotY(yaw), translate(panX, panY, 0))));
    }
    var mvp = mul(proj, view);
    var clipPlane = off && off.ignoreSection ? null : currentSectionPlane();

    var dpr = off ? (off.pointSizeDpr || 1)
      : ((canvas.clientWidth > 0) ? (canvas.width / canvas.clientWidth) : Math.min(2, window.devicePixelRatio || 1));

    var wantSplat = (quality === 'splat');
    if (off && off.ortho) {
      drawPointCloud(mvp, dpr, clipPlane);
    } else if (compareMode && !off && wantSplat && model.gs && splatProg) {
      // 分屏对比：左半屏 3DGS 椭圆泼溅 / 右半屏 点云
      var halfW = Math.floor(canvas.width / 2);
      gl.enable(gl.SCISSOR_TEST);
      gl.scissor(0, 0, halfW, canvas.height);
      drawEwaSplats(mvp, view, fov, clipPlane);
      gl.scissor(halfW, 0, canvas.width - halfW, canvas.height);
      drawPointCloud(mvp, dpr, clipPlane);
      gl.disable(gl.SCISSOR_TEST);
    } else if (wantSplat && model.gs && splatProg) {
      // 高清模式：拖动时限制半径并暂缓重排，松手后完整重排
      drawEwaSplats(mvp, view, fov, clipPlane);
    } else if (wantSplat && model.gaussian && gaussProg && model.sizeOp) {
      drawSplats(mvp, fov, clipPlane);
    } else {
      drawPointCloud(mvp, dpr, clipPlane);
    }

    // 多扫描对齐：附加模型使用各自 MVP 与同一着色器绘制
    drawExtraModels(mvp, view, fov, dpr, clipPlane, off);

    if (!off && layers.person) {
      // 嫌疑人再现：把模拟人贴图投射为场景中的广告牌
      drawPersona(mvp, view);
    }

    // 现场户型图：3D 白模（墙/地板/选中高亮），按匹配变换叠加到现场扫描
    if (!off && layers.fp && fp.show3d && model && fpProg) {
      if (fpGeomDirty) { fpRebuild3D(); fpGeomDirty = false; }
      if (fpGeom && (fpGeom.wallN || fpGeom.floorN || fpGeom.selN)) drawFloorplan3D(mvp);
    }

    // 动态现场还原：嫌疑人/证物运动轨迹与碰撞/血迹事件回放
    if (!off && layers.dyn && dyn.script && model) drawDynamic(mvp, dpr);

    // 模拟画像参考现场：按画像场景实体方位绘制的占位 3D 标记
    if (!off && portraitSketch && model) drawPortraitEntities(mvp, dpr);

    // 标注标记（关闭深度测试，确保始终可见）——始终用点云程序
    gl.useProgram(prog);
    gl.uniformMatrix4fv(uniMVP, false, mvp);
    gl.uniform3f(uniMulPoint, 1, 1, 1);
    gl.uniform3f(uniAddPoint, 0, 0, 0);
    setClipUniform(uniClip, null);
    gl.enable(gl.DEPTH_TEST);
    gl.disable(gl.BLEND);
    if (gAttrPos >= 0) gl.disableVertexAttribArray(gAttrPos);
    if (gAttrColor >= 0) gl.disableVertexAttribArray(gAttrColor);
    if (gAttrGauss >= 0) gl.disableVertexAttribArray(gAttrGauss);
    ensureAnnBuffers();
    if (annMarkerCount > 0 && layers.ann) {
      gl.disable(gl.DEPTH_TEST);
      gl.bindBuffer(gl.ARRAY_BUFFER, annPosBuf);
      gl.enableVertexAttribArray(attrPos);
      gl.vertexAttribPointer(attrPos, 3, gl.FLOAT, false, 0, 0);
      gl.bindBuffer(gl.ARRAY_BUFFER, annColBuf);
      gl.enableVertexAttribArray(attrColor);
      gl.vertexAttribPointer(attrColor, 3, gl.FLOAT, false, 0, 0);
      gl.uniform1f(uniPointSize, Math.max(6, 11 * dpr));
      gl.drawArrays(gl.POINTS, 0, annMarkerCount);

      if (selectedAnn >= 0 && selectedAnn < annMarkerCount) {
        gl.bindBuffer(gl.ARRAY_BUFFER, annPosBuf);
        gl.vertexAttribPointer(attrPos, 3, gl.FLOAT, false, 0, selectedAnn * 12);
        gl.bindBuffer(gl.ARRAY_BUFFER, selColBuf);
        gl.vertexAttribPointer(attrColor, 3, gl.FLOAT, false, 0, 0);
        gl.uniform1f(uniPointSize, Math.max(9, 18 * dpr));
        gl.drawArrays(gl.POINTS, 0, 1);
      }
    }
    gl.enable(gl.DEPTH_TEST);
    if (!off) {
      viewSnapshot = { mvp: mvp, view: view, proj: proj, W: canvas.width, H: canvas.height, dpr: dpr };
      drawOverlay();
    }
    lastDrawMs = performance.now() - __t0;
    if (!off) {
      var nowPerf = performance.now();
      if (perf.lastTs) {
        var perfDt = nowPerf - perf.lastTs;
        if (perfDt > 0 && perfDt < 400) {
          perf.ema = perf.ema ? (perf.ema * 0.8 + perfDt * 0.2) : perfDt;
          perf.fps = Math.round(1000 / perf.ema);
        } else {
          perf.fps = 0;
        }
      }
      perf.lastTs = nowPerf;
    }
    drawFrames++;
  }

  function drawPointCloud(mvp, dpr, clipPlane) {
    gl.useProgram(prog);
    gl.uniformMatrix4fv(uniMVP, false, mvp);
    gl.uniform3f(uniMulPoint, grade.mul[0], grade.mul[1], grade.mul[2]);
    gl.uniform3f(uniAddPoint, grade.add[0], grade.add[1], grade.add[2]);
    setClipUniform(uniClip, clipPlane || null);
    gl.enable(gl.DEPTH_TEST);
    gl.depthMask(true);
    gl.disable(gl.BLEND);
    // 关闭高斯程序的属性数组，避免跨程序指针校验报错
    if (gAttrPos >= 0) gl.disableVertexAttribArray(gAttrPos);
    if (gAttrColor >= 0) gl.disableVertexAttribArray(gAttrColor);
    if (gAttrGauss >= 0) gl.disableVertexAttribArray(gAttrGauss);

    gl.bindBuffer(gl.ARRAY_BUFFER, posBuf);
    gl.enableVertexAttribArray(attrPos);
    gl.vertexAttribPointer(attrPos, 3, gl.FLOAT, false, 0, 0);
    gl.bindBuffer(gl.ARRAY_BUFFER, colBuf);
    gl.enableVertexAttribArray(attrColor);
    gl.vertexAttribPointer(attrColor, 3, gl.FLOAT, false, 0, 0);
    gl.uniform1f(uniPointSize, Math.max(1.2, 2.0 * dpr));
    gl.drawArrays(gl.POINTS, 0, pointCount);
  }

  /* 视空间深度桶排序（O(n) 计数排序，远→近）。
   * 优化点（与旧版排序结果严格一致，桶内稳定）：
   *  1) 4096 个深度桶（旧版 512，桶更细、层序更准，实测耗时不增）；
   *  2) 桶号存 Uint16Array（避免 Float32 来回转换），计数数组复用为写入游标；
   *  3) 融合“散射+实例填充”：按顺序读源数组、按桶位直接写 inst，
   *     省掉 order 中间数组的二次搬运与乱序源数组读取（缓存友好，约 4x 提速）。 */
  function ewaSort(gs, view) {
    var tStart = performance.now();
    var B = 4096;
    var N = gs.count, P = gs.positions, C = gs.covs, K = gs.colors, A = gs.alphas, S1 = gs.sh1;
    var inst = gs.inst, depths = gs.depths;
    var useSH = !!(S1 && gs.hasSH1);
    var m2 = view[2], m6 = view[6], m10 = view[10], m14 = view[14];
    var minD = Infinity, maxD = -Infinity, i, i3;
    // 1) 视空间深度（远→近）：d = -(view 第三行 · pos + m14)
    for (i = 0, i3 = 0; i < N; i++, i3 += 3) {
      var d = -(m2 * P[i3] + m6 * P[i3 + 1] + m10 * P[i3 + 2] + m14);
      depths[i] = d;
      if (d < minD) minD = d;
      if (d > maxD) maxD = d;
    }
    // 2) 桶映射：dv<=0（相机身后/无效）固定落 B 桶；其余 bi = clamp(floor((maxD-dv)*scaleB), 0, B-1)
    var counts = gs.bucket;
    if (!counts || counts.length !== B + 1) counts = gs.bucket = new Uint32Array(B + 1);
    counts.fill(0);
    var keys = gs.keys;
    if (!keys || keys.length !== N) keys = gs.keys = new Uint16Array(N);
    var span = (maxD - minD) || 1;
    var scaleB = B / span;
    for (i = 0; i < N; i++) {
      var dv = depths[i];
      var bi;
      if (!(dv > 0)) bi = B;
      else {
        bi = (((maxD - dv) * scaleB) | 0);
        if (bi < 0) bi = 0; else if (bi >= B) bi = B - 1;
      }
      keys[i] = bi;
      counts[bi]++;
    }
    // 3) 前缀和：counts 就地变为各桶写入起始游标
    var acc = 0;
    for (var b = 0; b <= B; b++) { var c0 = counts[b]; counts[b] = acc; acc += c0; }
    // 4) 按原索引顺序扫描（保证同桶内稳定），直接写到 inst 的目标槽位
    if (useSH) {
      for (i = 0, i3 = 0; i < N; i++, i3 += 3) {
        var pos = counts[keys[i]]++;
        var o = pos * 22, p = i3, c = i * 6, s = i * 9;
        inst[o] = P[p]; inst[o + 1] = P[p + 1]; inst[o + 2] = P[p + 2];
        inst[o + 3] = C[c]; inst[o + 4] = C[c + 1]; inst[o + 5] = C[c + 2];
        inst[o + 6] = C[c + 3]; inst[o + 7] = C[c + 4]; inst[o + 8] = C[c + 5];
        inst[o + 9] = K[p]; inst[o + 10] = K[p + 1]; inst[o + 11] = K[p + 2];
        inst[o + 12] = A[i];
        inst[o + 13] = S1[s]; inst[o + 14] = S1[s + 1]; inst[o + 15] = S1[s + 2];
        inst[o + 16] = S1[s + 3]; inst[o + 17] = S1[s + 4]; inst[o + 18] = S1[s + 5];
        inst[o + 19] = S1[s + 6]; inst[o + 20] = S1[s + 7]; inst[o + 21] = S1[s + 8];
      }
    } else {
      for (i = 0, i3 = 0; i < N; i++, i3 += 3) {
        var pos2 = counts[keys[i]]++;
        var o2 = pos2 * 22, p2 = i3, c2 = i * 6;
        inst[o2] = P[p2]; inst[o2 + 1] = P[p2 + 1]; inst[o2 + 2] = P[p2 + 2];
        inst[o2 + 3] = C[c2]; inst[o2 + 4] = C[c2 + 1]; inst[o2 + 5] = C[c2 + 2];
        inst[o2 + 6] = C[c2 + 3]; inst[o2 + 7] = C[c2 + 4]; inst[o2 + 8] = C[c2 + 5];
        inst[o2 + 9] = K[p2]; inst[o2 + 10] = K[p2 + 1]; inst[o2 + 11] = K[p2 + 2];
        inst[o2 + 12] = A[i];
        inst[o2 + 13] = 0; inst[o2 + 14] = 0; inst[o2 + 15] = 0;
        inst[o2 + 16] = 0; inst[o2 + 17] = 0; inst[o2 + 18] = 0;
        inst[o2 + 19] = 0; inst[o2 + 20] = 0; inst[o2 + 21] = 0;
      }
    }
    gl.bindBuffer(gl.ARRAY_BUFFER, spInstBuf);
    gl.bufferData(gl.ARRAY_BUFFER, gs.inst, gl.DYNAMIC_DRAW);
    gs.lastSort = performance.now();
    gs.sortMs = gs.lastSort - tStart;
  }

  function drawEwaSplats(mvp, view, fov, clipPlane) {
    var gs = model.gs;
    var key = yaw.toFixed(3) + '|' + pitch.toFixed(3) + '|' + dist.toFixed(3);
    var keyChanged = gs.orderKey !== key;
    // 运动预览：拖拽期间不重排、限制半径，保证流畅；松手后完整重排
    if (!gs.uploaded || (keyChanged && !dragging)) {
      ewaSort(gs, view);
      gs.orderKey = key;
      gs.uploaded = true;
    }
    if (dragging) gs.orderKey = '';   // 松手时强制重排
    gl.useProgram(splatProg);
    gl.uniformMatrix4fv(spUniMVP, false, mvp);
    gl.uniform3f(spUniMul, grade.mul[0], grade.mul[1], grade.mul[2]);
    gl.uniform3f(spUniAdd, grade.add[0], grade.add[1], grade.add[2]);
    setClipUniform(spUniClip, clipPlane || null);
    gl.uniformMatrix4fv(spUniView, false, view);
    gl.uniform2f(spUniViewport, canvas.width, canvas.height);
    gl.uniform1f(spUniFocal, (canvas.height * 0.5) / Math.tan(fov / 2));
    var tcfg = TIERS[tier] || TIERS.high;
    gl.uniform1f(spUniMaxR, dragging ? Math.min(64, tcfg.maxR) : tcfg.maxR);
    if (spUniDilate) gl.uniform1f(spUniDilate, aaEnabled ? tcfg.dilate : 0.5);
    if (spUniComp) gl.uniform1f(spUniComp, aaEnabled ? 1.0 : 0.0);
    if (spUniSH) gl.uniform1f(spUniSH, (shEnabled && tcfg.sh && gs.hasSH1) ? 1.0 : 0.0);
    if (spUniCam) {
      // 相机在模型空间的位置 = -R^T·t（view 为列主序 mat4）
      gl.uniform3f(spUniCam,
        -(view[0] * view[12] + view[1] * view[13] + view[2] * view[14]),
        -(view[4] * view[12] + view[5] * view[13] + view[6] * view[14]),
        -(view[8] * view[12] + view[9] * view[13] + view[10] * view[14]));
    }
    // 关闭其它程序的属性数组
    if (attrPos >= 0) gl.disableVertexAttribArray(attrPos);
    if (attrColor >= 0) gl.disableVertexAttribArray(attrColor);
    if (gAttrPos >= 0) gl.disableVertexAttribArray(gAttrPos);
    if (gAttrColor >= 0) gl.disableVertexAttribArray(gAttrColor);
    if (gAttrGauss >= 0) gl.disableVertexAttribArray(gAttrGauss);

    gl.bindBuffer(gl.ARRAY_BUFFER, spCornerBuf);
    gl.enableVertexAttribArray(spAttrCorner);
    gl.vertexAttribPointer(spAttrCorner, 2, gl.FLOAT, false, 0, 0);
    instExt.vertexAttribDivisorANGLE(spAttrCorner, 0);

    gl.bindBuffer(gl.ARRAY_BUFFER, spInstBuf);
    var stride = 22 * 4;
    gl.enableVertexAttribArray(spAttrPos);
    gl.vertexAttribPointer(spAttrPos, 3, gl.FLOAT, false, stride, 0);
    instExt.vertexAttribDivisorANGLE(spAttrPos, 1);
    gl.enableVertexAttribArray(spAttrCovA);
    gl.vertexAttribPointer(spAttrCovA, 3, gl.FLOAT, false, stride, 12);
    instExt.vertexAttribDivisorANGLE(spAttrCovA, 1);
    gl.enableVertexAttribArray(spAttrCovB);
    gl.vertexAttribPointer(spAttrCovB, 3, gl.FLOAT, false, stride, 24);
    instExt.vertexAttribDivisorANGLE(spAttrCovB, 1);
    gl.enableVertexAttribArray(spAttrColor);
    gl.vertexAttribPointer(spAttrColor, 3, gl.FLOAT, false, stride, 36);
    instExt.vertexAttribDivisorANGLE(spAttrColor, 1);
    gl.enableVertexAttribArray(spAttrOp);
    gl.vertexAttribPointer(spAttrOp, 1, gl.FLOAT, false, stride, 48);
    instExt.vertexAttribDivisorANGLE(spAttrOp, 1);
    if (spAttrShR >= 0) {
      gl.enableVertexAttribArray(spAttrShR);
      gl.vertexAttribPointer(spAttrShR, 3, gl.FLOAT, false, stride, 52);
      instExt.vertexAttribDivisorANGLE(spAttrShR, 1);
    }
    if (spAttrShG >= 0) {
      gl.enableVertexAttribArray(spAttrShG);
      gl.vertexAttribPointer(spAttrShG, 3, gl.FLOAT, false, stride, 64);
      instExt.vertexAttribDivisorANGLE(spAttrShG, 1);
    }
    if (spAttrShB >= 0) {
      gl.enableVertexAttribArray(spAttrShB);
      gl.vertexAttribPointer(spAttrShB, 3, gl.FLOAT, false, stride, 76);
      instExt.vertexAttribDivisorANGLE(spAttrShB, 1);
    }

    gl.disable(gl.DEPTH_TEST);
    gl.depthMask(false);
    gl.enable(gl.BLEND);
    gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);   // 预乘 alpha，从远到近
    instExt.drawArraysInstancedANGLE(gl.TRIANGLE_STRIP, 0, 4, gs.count);

    var locs = spLocList;
    if (locs) {
      for (var li = 0; li < locs.length; li++) {
        var lc = locs[li];
        if (lc >= 0) {
          instExt.vertexAttribDivisorANGLE(lc, 0);
          gl.disableVertexAttribArray(lc);
        }
      }
    }
    gl.disable(gl.BLEND);
    gl.depthMask(true);
    gl.enable(gl.DEPTH_TEST);
  }

  function drawSplats(mvp, fov, clipPlane) {
    gl.useProgram(gaussProg);
    gl.uniformMatrix4fv(gUniMVP, false, mvp);
    gl.uniform3f(gUniMul, grade.mul[0], grade.mul[1], grade.mul[2]);
    gl.uniform3f(gUniAdd, grade.add[0], grade.add[1], grade.add[2]);
    setClipUniform(gUniClip, clipPlane || null);
    // 屏幕像素直径 = 归一化半径 * H / (w * tan(fov/2))，SPLAT_BOOST 整体增益
    var pointScale = (canvas.height / Math.tan(fov / 2)) * SPLAT_BOOST;
    gl.uniform1f(gUniScale, pointScale);
    // 无序半透明叠加：关闭深度测试与深度写入，避免排序问题与白爆
    gl.disable(gl.DEPTH_TEST);
    gl.depthMask(false);
    gl.enable(gl.BLEND);
    gl.blendFunc(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA);
    // 关闭点云程序的属性数组，避免跨程序指针校验报错
    if (attrPos >= 0) gl.disableVertexAttribArray(attrPos);
    if (attrColor >= 0) gl.disableVertexAttribArray(attrColor);

    gl.bindBuffer(gl.ARRAY_BUFFER, posBuf);
    gl.enableVertexAttribArray(gAttrPos);
    gl.vertexAttribPointer(gAttrPos, 3, gl.FLOAT, false, 0, 0);
    gl.bindBuffer(gl.ARRAY_BUFFER, colBuf);
    gl.enableVertexAttribArray(gAttrColor);
    gl.vertexAttribPointer(gAttrColor, 3, gl.FLOAT, false, 0, 0);
    gl.bindBuffer(gl.ARRAY_BUFFER, sizeOpBuf);
    gl.enableVertexAttribArray(gAttrGauss);
    gl.vertexAttribPointer(gAttrGauss, 2, gl.FLOAT, false, 0, 0);
    gl.drawArrays(gl.POINTS, 0, pointCount);

    // 恢复状态，交给标注阶段
    gl.disable(gl.BLEND);
    gl.depthMask(true);
    gl.enable(gl.DEPTH_TEST);
  }

  /* ---------------- 多扫描对齐：附加模型缓冲 / 绘制 ---------------- */
  function ensureExtraBuffers(ex) {
    if (!gl || !ex || !ex.cloud) return;
    if (ex.bufs) return;
    var c = ex.cloud;
    var bufs = {
      pos: gl.createBuffer(),
      col: gl.createBuffer(),
      sizeOp: null
    };
    gl.bindBuffer(gl.ARRAY_BUFFER, bufs.pos);
    gl.bufferData(gl.ARRAY_BUFFER, c.positions, gl.STATIC_DRAW);
    gl.bindBuffer(gl.ARRAY_BUFFER, bufs.col);
    gl.bufferData(gl.ARRAY_BUFFER, c.colors, gl.STATIC_DRAW);
    if (c.gaussian && c.sizeOp) {
      bufs.sizeOp = gl.createBuffer();
      gl.bindBuffer(gl.ARRAY_BUFFER, bufs.sizeOp);
      gl.bufferData(gl.ARRAY_BUFFER, c.sizeOp, gl.STATIC_DRAW);
    }
    ex.bufs = bufs;
  }
  function drawExtraCloudPoints(ex, mvp, dpr, localPlane) {
    gl.useProgram(prog);
    gl.uniformMatrix4fv(uniMVP, false, mvp);
    gl.uniform3f(uniMulPoint, grade.mul[0], grade.mul[1], grade.mul[2]);
    gl.uniform3f(uniAddPoint, grade.add[0], grade.add[1], grade.add[2]);
    setClipUniform(uniClip, localPlane || null);
    gl.enable(gl.DEPTH_TEST);
    gl.depthMask(true);
    gl.disable(gl.BLEND);
    if (gAttrPos >= 0) gl.disableVertexAttribArray(gAttrPos);
    if (gAttrColor >= 0) gl.disableVertexAttribArray(gAttrColor);
    if (gAttrGauss >= 0) gl.disableVertexAttribArray(gAttrGauss);
    gl.bindBuffer(gl.ARRAY_BUFFER, ex.bufs.pos);
    gl.enableVertexAttribArray(attrPos);
    gl.vertexAttribPointer(attrPos, 3, gl.FLOAT, false, 0, 0);
    gl.bindBuffer(gl.ARRAY_BUFFER, ex.bufs.col);
    gl.enableVertexAttribArray(attrColor);
    gl.vertexAttribPointer(attrColor, 3, gl.FLOAT, false, 0, 0);
    gl.uniform1f(uniPointSize, Math.max(1.2, 2.0 * dpr));
    gl.drawArrays(gl.POINTS, 0, ex.cloud.count);
    gl.disableVertexAttribArray(attrPos);
    gl.disableVertexAttribArray(attrColor);
  }
  function drawExtraCloudGauss(ex, mvp, fov, localPlane, scaleK) {
    gl.useProgram(gaussProg);
    gl.uniformMatrix4fv(gUniMVP, false, mvp);
    gl.uniform3f(gUniMul, grade.mul[0], grade.mul[1], grade.mul[2]);
    gl.uniform3f(gUniAdd, grade.add[0], grade.add[1], grade.add[2]);
    setClipUniform(gUniClip, localPlane || null);
    var k = (isFinite(scaleK) && scaleK > 0) ? scaleK : 1;
    gl.uniform1f(gUniScale, (canvas.height / Math.tan(fov / 2)) * SPLAT_BOOST * k);
    gl.disable(gl.DEPTH_TEST);
    gl.depthMask(false);
    gl.enable(gl.BLEND);
    gl.blendFunc(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA);
    if (attrPos >= 0) gl.disableVertexAttribArray(attrPos);
    if (attrColor >= 0) gl.disableVertexAttribArray(attrColor);
    gl.bindBuffer(gl.ARRAY_BUFFER, ex.bufs.pos);
    gl.enableVertexAttribArray(gAttrPos);
    gl.vertexAttribPointer(gAttrPos, 3, gl.FLOAT, false, 0, 0);
    gl.bindBuffer(gl.ARRAY_BUFFER, ex.bufs.col);
    gl.enableVertexAttribArray(gAttrColor);
    gl.vertexAttribPointer(gAttrColor, 3, gl.FLOAT, false, 0, 0);
    gl.bindBuffer(gl.ARRAY_BUFFER, ex.bufs.sizeOp);
    gl.enableVertexAttribArray(gAttrGauss);
    gl.vertexAttribPointer(gAttrGauss, 2, gl.FLOAT, false, 0, 0);
    gl.drawArrays(gl.POINTS, 0, ex.cloud.count);
    gl.disableVertexAttribArray(gAttrPos);
    gl.disableVertexAttribArray(gAttrColor);
    gl.disableVertexAttribArray(gAttrGauss);
    gl.disable(gl.BLEND);
    gl.depthMask(true);
    gl.enable(gl.DEPTH_TEST);
  }
  function recomputeExtraMatrices() {
    var mainUnit = (model && model.unitMeters > 0) ? model.unitMeters : 1;
    for (var i = 0; i < extraModels.length; i++) {
      var ex = extraModels[i];
      if (!ex.cloud) continue;
      ex.baseScale = (ex.cloud.unitMeters > 0) ? (ex.cloud.unitMeters / mainUnit) : 1;
      ex.matrix = cloudTransformMatrix(ex.transform, ex.baseScale);
    }
  }
  function drawExtraModels(mvp, view, fov, dpr, clipPlane, off) {
    if (!extraModels.length) return;
    var forcePoints = !!(off && off.ortho);
    for (var i = 0; i < extraModels.length; i++) {
      var ex = extraModels[i];
      if (!ex || !ex.cloud || ex.visible === false) continue;
      if (!ex.matrix) recomputeExtraMatrices();
      ensureExtraBuffers(ex);
      if (!ex.bufs) continue;
      var emvp = mul(mvp, ex.matrix);
      var localPlane = clipPlane ? planeToLocal(clipPlane.n, clipPlane.d, ex.transform, ex.baseScale) : null;
      var useSplat = !forcePoints && quality === 'splat' && ex.cloud.gaussian && ex.cloud.sizeOp && ex.bufs.sizeOp && gaussProg;
      if (useSplat) {
        var kScale = ex.baseScale * ((ex.transform && Number(ex.transform.scale)) || 1);
        drawExtraCloudGauss(ex, emvp, fov, localPlane, kScale);
      } else {
        drawExtraCloudPoints(ex, emvp, dpr, localPlane);
      }
    }
  }

  function startLoop() {
    if (rafId) return;
    var tick = function () {
      rafId = requestAnimationFrame(tick);
      if (!opened) return;
      // 动态现场还原时间推进（播放时每帧标脏重绘）
      if (dyn.playing && dyn.script) {
        var nowTs = performance.now();
        if (dyn.lastTs) dyn.t += (nowTs - dyn.lastTs) / 1000;
        dyn.lastTs = nowTs;
        if (dyn.t >= dyn.duration) { dyn.t = dyn.duration; dyn.playing = false; var dst = $('s3DynState'); if (dst) dst.textContent = '播放完成'; }
        var dsl = $('s3DynTime'); if (dsl) dsl.value = String(Math.round(dyn.t * 10) / 10);
        dirty = true;
      } else if (dyn.lastTs) {
        dyn.lastTs = 0;
      }
      try { draw(); } catch (e) { /* 渲染异常不打断界面 */ }
    };
    rafId = requestAnimationFrame(tick);
  }

  function stopLoop() {
    if (rafId) { cancelAnimationFrame(rafId); rafId = 0; }
  }

  /* ================= 3D 空间量测（距离 / 面积 / 角度 / 高度） ================= */
  function unitMetersMain() {
    return (model && model.unitMeters > 0) ? model.unitMeters : 1;
  }
  function measureTypeName(t) {
    if (t === 'distance') return '距离量测';
    if (t === 'area') return '面积量测';
    if (t === 'angle') return '角度量测';
    if (t === 'height') return '高度量测';
    return '量测';
  }
  function measureTypeShort(t) {
    if (t === 'distance') return '距离';
    if (t === 'area') return '面积';
    if (t === 'angle') return '角度';
    if (t === 'height') return '高度';
    return '量测';
  }
  function formatMeasureValue(m) {
    var v = Number(m.value);
    if (!isFinite(v)) v = 0;
    if (m.type === 'angle') return v.toFixed(1) + '°';
    if (m.type === 'area') return v.toFixed(2) + ' m²';
    return v.toFixed(2) + ' m';
  }
  function computeMeasuredValue(type, pts, unit) {
    if (!pts || !pts.length) return 0;
    if (type === 'area' && pts.length >= 3) return measurePolygonArea(pts) * unit * unit;
    if (type === 'angle' && pts.length >= 3) return measureAngleDeg(pts[0], pts[1], pts[2]);
    if (type === 'height' && pts.length >= 2) return measureHeightDiff(pts[0], pts[1]) * unit;
    if (pts.length >= 2) return measureDistance(pts[0], pts[1]) * unit;
    return 0;
  }

  /* ---------------- 量测不确定度 / 计量信息 / 重复性（场景集成） ---------------- */
  function fmtMeasureNumber(v, type) {
    var n = Number(v);
    if (!isFinite(n)) return '—';
    if (type === 'angle') return n.toFixed(2) + '°';
    if (type === 'area') return n.toFixed(4) + ' m²';
    return n.toFixed(4) + ' m';
  }
  function currentModelSpacing() {
    if (!model || !model.positions || !(model.count > 0)) {
      return { value: 0, sampleNn: 0, densitySpacing: 0, sampled: 0, count: 0 };
    }
    if (spacingCache && spacingCache.model === model) return spacingCache.result;
    var res = estimatePointSpacing(model.positions, model.count, model.dims, { maxSample: 512 });
    spacingCache = { model: model, result: res };
    return res;
  }
  /* 识别尺度来源：标注 metadata unitMeters / 模型 model.unitMeters；否则不假装精度 */
  function getScaleInfo(m) {
    if (m && Number(m.unitMeters) > 0 && m.unitMetersSource === 'annotation') {
      return {
        unitMeters: Number(m.unitMeters), source: 'annotation', calibrated: true,
        note: '标注 metadata.unitMeters = ' + Number(m.unitMeters).toFixed(4)
      };
    }
    if (m && Number(m.unitMeters) > 0 && m.unitMetersSource === 'model') {
      return {
        unitMeters: Number(m.unitMeters), source: 'model', calibrated: true,
        note: '模型 model.unitMeters = ' + Number(m.unitMeters).toFixed(4) + '（PLY 包络归一化换算）'
      };
    }
    if (m && m.unitMetersSource === 'none') {
      return {
        unitMeters: Number(m.unitMeters) > 0 ? Number(m.unitMeters) : 1, source: 'none', calibrated: false,
        note: '未标定尺度（该量测无真实 unitMeters 来源），未标定尺度时误差为相对值'
      };
    }
    if (model && Number(model.unitMeters) > 0) {
      return {
        unitMeters: Number(model.unitMeters), source: 'model', calibrated: true,
        note: '模型 model.unitMeters = ' + Number(model.unitMeters).toFixed(4) + '（PLY 包络归一化换算）'
      };
    }
    if (m && Number(m.unitMeters) > 0) {
      return {
        unitMeters: Number(m.unitMeters), source: 'annotation', calibrated: true,
        note: '标注 metadata.unitMeters = ' + Number(m.unitMeters).toFixed(4)
      };
    }
    return {
      unitMeters: 1, source: 'none', calibrated: false,
      note: '未标定尺度：缺少 model.unitMeters / 标注 metadata.unitMeters，未标定尺度时误差为相对值'
    };
  }
  /* 当前相机下测量点质心的深度 w 与像素->场景单位比例（透视：1px = w·2·tan(fov/2)/H） */
  function measurementCameraInfo(pts) {
    var cam = null;
    if (viewSnapshot && viewSnapshot.mvp) cam = viewSnapshot;
    else if (model && typeof canvas !== 'undefined' && canvas) cam = currentCameraMatrices();
    if (!cam || !cam.mvp || !pts || !pts.length) return { cameraDistance: 0, pxToWorld: 0, hasCamera: false };
    var c = centroidOfPoints(pts);
    var W = cam.W || (typeof canvas !== 'undefined' && canvas ? canvas.width : 1) || 1;
    var H = cam.H || (typeof canvas !== 'undefined' && canvas ? canvas.height : 1) || 1;
    var s = projectToScreen(cam.mvp, c, W, H);
    if (!s.visible) return { cameraDistance: 0, pxToWorld: 0, hasCamera: false };
    var pxToWorldScene = s.w * 2 * Math.tan(45 * Math.PI / 180 / 2) / H;
    return { cameraDistance: s.w, pxToWorld: pxToWorldScene, hasCamera: true };
  }
  function measureUncertaintyFor(m) {
    if (!m || !m.type) return null;
    var scale = getScaleInfo(m);
    var sp = currentModelSpacing();
    var cam = measurementCameraInfo(m.points);
    return estimateMeasurementUncertainty(m.type, m.points, {
      unitMeters: scale.unitMeters,
      scaleCalibrated: scale.calibrated,
      pointSpacing: sp.value,
      spacing: sp,
      pxToWorld: cam.pxToWorld,
      cameraDistance: cam.cameraDistance,
      pickPixelRadius: 1
    });
  }
  function ensureMeasurementUncertainty(m) {
    if (!m) return null;
    if (m.uncertainty && isFinite(Number(m.uncertainty.abs))) return m.uncertainty;
    var u = measureUncertaintyFor(m);
    // 模型尚未加载且缺少任何误差源时只返回临时占位结果，不固化到 m.uncertainty，等模型加载后重算
    if (u && (model || !u.insufficientInputs)) m.uncertainty = u;
    return u;
  }
  function resolveMeasurementTarget(target) {
    if (target === undefined || target === null) return measurements.length ? measurements[measurements.length - 1] : null;
    if (typeof target === 'number') return measurements[target] || null;
    if (typeof target === 'string') {
      for (var i = 0; i < measurements.length; i++) if (measurements[i].id === target) return measurements[i];
      return null;
    }
    if (target && target.points) return target;
    return null;
  }
  /* 重复性检查：同一量测各点在屏幕上加 ±1px 抖动后重新拾取最近点云并重算，
   * N=5 次得到重复性标准差。opts 可注入 clouds/mvp/W/H 供离线测试（否则使用当前场景模型与相机）。 */
  function measureRepeatability(target, opts) {
    opts = opts || {};
    var m = resolveMeasurementTarget(target);
    if (!m) return { ok: false, reason: '没有可检查的量测项', n: 0, values: [] };
    var type = m.type || 'distance';
    var pts = m.points || [];
    var need = (type === 'area' || type === 'angle') ? 3 : 2;
    if (pts.length < need) return { ok: false, reason: '量测点数不足（' + pts.length + '/' + need + '），无法重复性检查', n: 0, values: [] };
    var N = Math.max(2, Math.round(Number(opts.n) || 5));
    var jitterPx = opts.pixelJitter !== undefined ? Number(opts.pixelJitter) : 1;
    if (!isFinite(jitterPx) || jitterPx < 0) jitterPx = 1;
    var clouds = opts.clouds || null;
    var mvp = opts.mvp || null;
    var W = Number(opts.W) || 0, H = Number(opts.H) || 0;
    var clipPlane = opts.clipPlane !== undefined ? opts.clipPlane : currentSectionPlane();
    if (!clouds || !mvp) {
      if (!model || typeof canvas === 'undefined' || !canvas) {
        return { ok: false, reason: '未加载点云模型或画布，无法自动重测（需要真实点云与当前相机投影）', n: 0, values: [] };
      }
      var cam = (viewSnapshot && viewSnapshot.mvp) ? viewSnapshot : currentCameraMatrices();
      mvp = cam.mvp;
      W = cam.W || canvas.width;
      H = cam.H || canvas.height;
      clouds = [{ positions: model.positions, count: model.count, matrix: null }];
      for (var ei = 0; ei < extraModels.length; ei++) {
        var ex = extraModels[ei];
        if (!ex.cloud || ex.visible === false) continue;
        if (!ex.matrix) recomputeExtraMatrices();
        clouds.push({ positions: ex.cloud.positions, count: ex.cloud.count, matrix: ex.matrix });
      }
    }
    if (!(W > 0) || !(H > 0)) return { ok: false, reason: '缺少有效视口尺寸，无法进行屏幕抖动重投影', n: 0, values: [] };

    // 确定性伪随机 ±1px 抖动偏移（固定种子，便于复核；每个点独立抖动）
    var seed = 1234567;
    function rnd() {
      seed = (seed * 1664525 + 1013904223) >>> 0;
      return seed / 4294967296;
    }

    var unit = Number(m.unitMeters) > 0 ? Number(m.unitMeters) : unitMetersMain();
    var values = [];
    var pxToNdcX = 2 / W, pxToNdcY = 2 / H;
    var radiusPx = opts.radiusPx || 18;
    var maxRadiusPx = opts.maxRadiusPx || 64;
    for (var ti = 0; ti < N; ti++) {
      var trialPts = [];
      var failed = '';
      for (var pi = 0; pi < pts.length; pi++) {
        var s = projectToScreen(mvp, pts[pi], W, H);
        if (!s.visible) { failed = '第 ' + (pi + 1) + ' 点不在当前视野内'; break; }
        var jitterX = (rnd() * 2 - 1) * jitterPx;
        var jitterY = (rnd() * 2 - 1) * jitterPx;
        var ndcX = s.ndcX + jitterX * pxToNdcX;
        var ndcY = s.ndcY + jitterY * pxToNdcY;
        var p = pickNearestPoint(clouds, mvp, ndcX, ndcY, W, H, {
          radiusPx: radiusPx, maxRadiusPx: maxRadiusPx, clipPlane: clipPlane, step: opts.step
        });
        if (!p) {
          failed = '第 ' + (pi + 1) + ' 点 ±' + jitterPx.toFixed(1) + 'px 抖动后未命中点云';
          break;
        }
        trialPts.push({ x: p.x, y: p.y, z: p.z });
      }
      if (failed) {
        return { ok: false, reason: failed + '（第 ' + (ti + 1) + '/' + N + ' 次尝试）', n: N, done: ti, values: values.slice() };
      }
      values.push(computeMeasuredValue(type, trialPts, unit));
    }
    var mean = 0;
    for (var mi = 0; mi < N; mi++) mean += values[mi];
    mean /= N;
    var sq = 0;
    for (var qi = 0; qi < N; qi++) { var dv = values[qi] - mean; sq += dv * dv; }
    var std = Math.sqrt(sq / Math.max(1, N - 1));
    var relStd = Math.abs(mean) > 1e-12 ? std / Math.abs(mean) * 100 : 0;
    return {
      ok: true, n: N, values: values, mean: mean, std: std, relStd: relStd,
      unit: m.unit || (type === 'angle' ? '°' : (type === 'area' ? 'm²' : 'm')),
      pixelJitter: jitterPx,
      method: '同一点位屏幕抖动 ±' + jitterPx + 'px 后重新拾取最近点云并重算（N=' + N + '）',
      checkedAt: new Date().toISOString(), reason: ''
    };
  }
  function updateMetricInfo() {
    if (typeof document === 'undefined') return;
    var el = $('s3MetricInfo');
    if (!el) return;
    var sp = currentModelSpacing();
    var latest = measurements.length ? measurements[measurements.length - 1] : null;
    var scale = getScaleInfo(latest);
    var cam = latest ? measurementCameraInfo(latest.points) : { cameraDistance: 0, pxToWorld: 0, hasCamera: false };
    var lines = [];
    if (model && sp.value > 0) {
      lines.push('点间距估计：' + sp.value.toFixed(4) + ' 场景单位 ≈ ' + (sp.value * scale.unitMeters).toFixed(4) +
        ' m（中位最近邻 ' + sp.sampleNn.toFixed(4) + ' / 密度 cbrt ' + sp.densitySpacing.toFixed(4) +
        '，采样 ' + sp.sampled + '/' + sp.count + ' 点）');
    } else if (model) {
      lines.push('点间距估计：不可用（点云为空或估算失败）');
    } else {
      lines.push('点间距估计：未加载模型');
    }
    if (scale.calibrated) {
      lines.push('尺度单位：1 场景单位 = ' + scale.unitMeters.toFixed(4) + ' m（' + scale.note + '）');
    } else {
      lines.push('尺度单位：未标定（缺少 model.unitMeters / 标注 metadata.unitMeters）');
      lines.push('未标定尺度时误差为相对值，绝对误差按场景单位，不能当作真实米制精度');
    }
    if (model && Number(model.unitMeters) > 0 && (!scale.calibrated || scale.source !== 'model')) {
      lines.push('当前模型尺度：1 场景单位 = ' + Number(model.unitMeters).toFixed(4) + ' m（source: model.unitMeters，PLY 包络归一化）');
    }
    if (cam.hasCamera) {
      lines.push('当前拾取换算：±1px ≈ ' + (cam.pxToWorld * scale.unitMeters).toFixed(5) + ' m，相机深度 ' + (cam.cameraDistance * scale.unitMeters).toFixed(3) + ' m');
    } else {
      lines.push('当前拾取换算：无相机投影信息（拾取像素/深度项按 0 计）');
    }
    lines.push('误差来源：点云密度（点间距）、拾取像素（±1px 投影换算）、深度范围（相机距离），面积另计顶点数；误差带为派生估计，需人工复核');
    el.textContent = lines.join('\n');
  }
  function runRepeatabilityCheck() {
    var outEl = $('s3RepeatInfo');
    var m = resolveMeasurementTarget(null);
    if (!m) {
      if (outEl) outEl.textContent = '重复性检查：暂无量测项，请先完成一个量测';
      status('重复性检查：暂无量测项', true);
      return null;
    }
    var res;
    try { res = measureRepeatability(m, {}); }
    catch (e) { res = { ok: false, reason: '重复性检查异常：' + (e && e.message ? e.message : e), n: 0, values: [] }; }
    m.repeatability = {
      ok: !!res.ok, n: res.n || 0,
      std: res.std, mean: res.mean, relStd: res.relStd,
      values: res.values || [], unit: res.unit || m.unit || 'm',
      pixelJitter: res.pixelJitter !== undefined ? res.pixelJitter : 1,
      method: res.method || '', reason: res.reason || '',
      checkedAt: res.checkedAt || new Date().toISOString()
    };
    if (!m.uncertainty) ensureMeasurementUncertainty(m);
    if (res.ok) {
      if (outEl) {
        outEl.textContent = '重复性检查（N=' + res.n + '，±' + res.pixelJitter + 'px 抖动重拾取）：σ = ' +
          fmtMeasureNumber(res.std, m.type) + '（相对 σ ' + Number(res.relStd || 0).toFixed(2) + '%），均值 ' +
          fmtMeasureNumber(res.mean, m.type);
      }
      status('重复性检查完成：σ = ' + fmtMeasureNumber(res.std, m.type) + '（' + Number(res.relStd || 0).toFixed(2) + '%）');
    } else {
      if (outEl) outEl.textContent = '重复性检查失败：' + (res.reason || '未知原因');
      status('重复性检查失败：' + (res.reason || '未知原因'), true);
    }
    if (m.serverId) {
      // 后端 /scene/annotation/update 不支持 metadata 字段更新：同步到本会话标注 metadata
      for (var i = 0; i < annotations.length; i++) {
        if (annotations[i].id === m.serverId) {
          var meta = parseAnnMetadata(annotations[i]) || {};
          meta.repeatability = m.repeatability;
          if (!meta.uncertainty && m.uncertainty) meta.uncertainty = m.uncertainty;
          annotations[i].metadata = meta;
          break;
        }
      }
    } else if (!m.saved) {
      autoSaveMeasurement(m);
    }
    renderMeasureList();
    updatePoiInfo();
    dirty = true;
    return res;
  }
  function centroidOfPoints(pts) {
    var x = 0, y = 0, z = 0, n = Math.max(1, pts.length);
    for (var i = 0; i < pts.length; i++) { x += pts[i].x; y += pts[i].y; z += pts[i].z; }
    return { x: x / n, y: y / n, z: z / n };
  }
  /* 场景坐标 → 标注归一化坐标（与 annToModel 互逆） */
  function sceneToAnnNorm(p) {
    if (!model || !model.dims) return { x: 0.5, y: 0.5, z: 0.5 };
    var dx = model.dims.x || 1, dy = model.dims.y || 1, dz = model.dims.z || 1;
    return {
      x: p.x / dx + 0.5,
      y: 0.5 - p.y / dy,
      z: p.z / dz + 0.5
    };
  }
  function currentCameraMatrices() {
    var W = canvas ? canvas.width : 1;
    var H = canvas ? canvas.height : 1;
    var aspect = W / Math.max(1, H);
    var fov = 45 * Math.PI / 180;
    var proj = perspective(fov, aspect, 0.01, 100);
    var view = mul(translate(0, 0, -dist),
      mul(rotX(pitch), mul(rotY(yaw), translate(panX, panY, 0))));
    return { mvp: mul(proj, view), view: view, proj: proj, W: W, H: H };
  }
  function pickScenePoint(clientX, clientY) {
    if (!canvas || !model) return null;
    var rect = canvas.getBoundingClientRect();
    if (rect.width <= 0 || rect.height <= 0) return null;
    var nx = (clientX - rect.left) / rect.width;
    var ny = (clientY - rect.top) / rect.height;
    if (nx < 0 || nx > 1 || ny < 0 || ny > 1) return null;
    var ndcX = nx * 2 - 1, ndcY = 1 - ny * 2;
    var cam = currentCameraMatrices();
    var clouds = [{ positions: model.positions, count: model.count, matrix: null }];
    for (var i = 0; i < extraModels.length; i++) {
      var ex = extraModels[i];
      if (!ex.cloud || ex.visible === false) continue;
      if (!ex.matrix) recomputeExtraMatrices();
      clouds.push({ positions: ex.cloud.positions, count: ex.cloud.count, matrix: ex.matrix });
    }
    var p = pickNearestPoint(clouds, cam.mvp, ndcX, ndcY, cam.W, cam.H, {
      radiusPx: 18,
      maxRadiusPx: 64,
      clipPlane: currentSectionPlane()
    });
    return p;
  }
  function handleMeasureCanvasClick(e) {
    if (!model) { status('请先加载三维模型', true); return; }
    var p = pickScenePoint(e.clientX, e.clientY);
    if (!p) { status('未命中点云：请点击模型表面附近', true); return; }
    measureDraft.push({ x: p.x, y: p.y, z: p.z });
    var mode = measureState.mode;
    if ((mode === 'distance' || mode === 'height') && measureDraft.length >= 2) completeMeasureDraft();
    else if (mode === 'angle' && measureDraft.length >= 3) completeMeasureDraft();
    else if (mode === 'area') {
      updateMeasureHint();
      status('面积量测：已取 ' + measureDraft.length + ' 点，继续点选或点击「完成(闭合)」');
    } else {
      updateMeasureHint();
      status(measureTypeName(mode) + '：已取 ' + measureDraft.length + ' 点');
    }
    dirty = true;
  }
  function completeMeasureDraft() {
    if (!model) return;
    var type = measureState.mode;
    if (type === 'area' && measureDraft.length < 3) { status('面积量测至少需要 3 个点', true); return; }
    if ((type === 'distance' || type === 'height') && measureDraft.length < 2) { status('至少需要 2 个点', true); return; }
    if (type === 'angle' && measureDraft.length < 3) { status('角度量测需要 3 个点（第 2 点为顶点）', true); return; }
    var pts = measureDraft.slice();
    var unit = unitMetersMain();
    var value = computeMeasuredValue(type, pts, unit);
    var unitStr = type === 'angle' ? '°' : (type === 'area' ? 'm²' : 'm');
    var scaleInfo = getScaleInfo(null);
    var m = {
      id: 'm' + (++measureSeq) + '_' + Date.now(),
      type: type,
      points: pts,
      value: value,
      unit: unitStr,
      unitMeters: unit,
      unitMetersSource: scaleInfo.source,
      visible: true,
      saved: false,
      serverId: null,
      note: '',
      uncertainty: null,
      repeatability: null,
      createdAt: new Date().toISOString()
    };
    m.uncertainty = measureUncertaintyFor(m);
    measurements.push(m);
    measureDraft = [];
    renderMeasureList();
    var uncTxt = m.uncertainty ? (' ' + formatUncertaintyShort(m.uncertainty, type)) : '';
    status('已完成' + measureTypeName(type) + '：' + formatMeasureValue(m) + uncTxt);
    autoSaveMeasurement(m);
    dirty = true;
  }
  function autoSaveMeasurement(m) {
    if (!caseId) return;
    if (m.saving) return;
    m.saving = true;
    var centroid = centroidOfPoints(m.points);
    var anchor = sceneToAnnNorm(centroid);
    var label = measureTypeShort(m.type) + ' ' + formatMeasureValue(m);
    if (!m.uncertainty) ensureMeasurementUncertainty(m);
    var meta = {
      type: m.type,
      points: m.points.map(function (p) { return { x: p.x, y: p.y, z: p.z }; }),
      value: m.value,
      unit: m.unit,
      unitMeters: m.unitMeters,
      unitMetersSource: m.unitMetersSource || (getScaleInfo(m).source),
      scaleCalibrated: m.uncertainty ? (m.uncertainty.scaleCalibrated !== false) : getScaleInfo(m).calibrated,
      measureId: m.id,
      uncertainty: m.uncertainty || null
    };
    if (m.repeatability) meta.repeatability = m.repeatability;
    var body = {
      case_id: caseId,
      kind: 'measurement',
      label: label,
      x: Math.max(0, Math.min(1, anchor.x)),
      y: Math.max(0, Math.min(1, anchor.y)),
      z: Math.max(0, Math.min(1, anchor.z)),
      note: m.note || '',
      metadata: meta
    };
    api('/scene/annotation', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body)
    }).then(function (d) {
      if (d && d.ok === false) throw new Error(d.error || d.message || '保存失败');
      m.saving = false;
      m.saved = true;
      if (d && d.annotation) {
        m.serverId = d.annotation.id || null;
        var exists = false;
        for (var i = 0; i < annotations.length; i++) if (annotations[i].id === m.serverId) { exists = true; break; }
        if (!exists) { annotations.push(d.annotation); annDirty = true; renderAnnList(); updatePoiInfo(); }
      }
      renderMeasureList();
    }).catch(function (e) {
      m.saving = false;
      m.saved = false;
      renderMeasureList();
      status('量测已记录在本地，保存到案件失败：' + (e && e.message ? e.message : e), true);
    });
  }
  function deleteMeasurement(idOrIndex) {
    var idx = typeof idOrIndex === 'number' ? idOrIndex : -1;
    if (idx < 0) {
      for (var i = 0; i < measurements.length; i++) if (measurements[i].id === idOrIndex) { idx = i; break; }
    }
    if (idx < 0 || idx >= measurements.length) return false;
    var removed = measurements[idx];
    measurements.splice(idx, 1);
    if (removed && removed.serverId) {
      // 后端暂无删除标注接口：本会话内同步移除本地标注列表中的对应项
      for (var ai = annotations.length - 1; ai >= 0; ai--) {
        if (annotations[ai].id === removed.serverId) {
          annotations.splice(ai, 1);
          if (selectedAnn === ai) selectedAnn = -1;
          else if (selectedAnn > ai) selectedAnn--;
          if (poiPick === ai) poiPick = -1;
          else if (poiPick > ai) poiPick--;
          annDirty = true;
          populateAnnFilter();
          renderAnnList();
          updatePoiInfo();
          break;
        }
      }
    }
    renderMeasureList();
    dirty = true;
    return true;
  }
  function clearMeasurements() {
    measurements = [];
    measureDraft = [];
    renderMeasureList();
    dirty = true;
  }
  function setMeasureMode(mode) {
    if (['distance', 'area', 'angle', 'height'].indexOf(mode) < 0) return false;
    measureState.mode = mode;
    measureDraft = [];
    measureState.on = true;
    updateMeasureHint();
    syncMeasureButtons();
    if (canvas) canvas.classList.add('measuring');
    dirty = true;
    status(measureTypeName(mode) + '：请在模型上点击选点（拖动仍可旋转视角）');
    return true;
  }
  function setMeasureActive(on) {
    measureState.on = !!on;
    if (!measureState.on) measureDraft = [];
    if (canvas) canvas.classList.toggle('measuring', measureState.on);
    updateMeasureHint();
    syncMeasureButtons();
    dirty = true;
  }
  function syncMeasureButtons() {
    if (typeof document === 'undefined') return;
    var btns = document.querySelectorAll('#s3MeasureModes button');
    for (var i = 0; i < btns.length; i++) {
      btns[i].classList.toggle('on', btns[i].getAttribute('data-mm') === measureState.mode);
      btns[i].classList.toggle('active', measureState.on);
    }
    var hb = $('s3MeasureHide');
    if (hb) hb.textContent = measureState.hidden ? '显示量测' : '隐藏量测';
  }
  function updateMeasureHint() {
    if (typeof document === 'undefined') return;
    var el = $('s3MeasureHint');
    if (!el) return;
    var mode = measureState.mode;
    var need = mode === 'area' ? '≥3 点后点「完成(闭合)」' : (mode === 'angle' ? '3 点（第 2 点为顶点）' : '2 点');
    var draftTxt = measureDraft.length ? (' · 已取 ' + measureDraft.length + ' 点') : '';
    el.textContent = (measureState.on ? '拾取中：' : '未启用：') + measureTypeShort(mode) +
      '需 ' + need + draftTxt + ' · 拖动旋转，轻点选点';
  }
  function makeMeasureItem(m) {
    var row = document.createElement('div');
    row.className = 's3-mrow';
    var info = document.createElement('div');
    info.className = 's3-minfo';
    var b = document.createElement('b');
    b.textContent = measureTypeShort(m.type) + ' ' + formatMeasureValue(m);
    var st = document.createElement('span');
    st.textContent = m.saved ? '已存' : '本地';
    info.appendChild(b);
    var unc = ensureMeasurementUncertainty(m);
    if (unc) {
      var uSpan = document.createElement('span');
      uSpan.className = 's3-munc ' + (unc.confidence === 'poor' ? 'poor' : (unc.confidence === 'fair' ? 'fair' : 'good'));
      uSpan.textContent = formatUncertaintyShort(unc, m.type);
      uSpan.title = '量测不确定度估计（点间距/拾取像素/深度范围），派生可视化，需人工复核';
      info.appendChild(uSpan);
    }
    if (m.repeatability && m.repeatability.ok) {
      var rSpan = document.createElement('span');
      rSpan.className = 's3-mrep';
      rSpan.textContent = '重复性 σ=' + fmtMeasureNumber(m.repeatability.std, m.type) +
        ' (' + Number(m.repeatability.relStd || 0).toFixed(2) + '%, N=' + m.repeatability.n + ')';
      info.appendChild(rSpan);
    }
    info.appendChild(st);
    row.appendChild(info);
    if (!m.saved) {
      var sb = document.createElement('button');
      sb.className = 's3-mbtn';
      sb.textContent = '保存';
      sb.onclick = function (ev) { ev.stopPropagation(); autoSaveMeasurement(m); };
      row.appendChild(sb);
    }
    var db = document.createElement('button');
    db.className = 's3-mbtn del';
    db.textContent = '×';
    db.title = '删除量测';
    db.onclick = function (ev) { ev.stopPropagation(); deleteMeasurement(m.id); };
    row.appendChild(db);
    return row;
  }
  function renderMeasureList() {
    if (typeof document === 'undefined') return;
    var list = $('s3MeasureList');
    if (!list) return;
    list.innerHTML = '';
    if (!measurements.length) {
      var em = document.createElement('div');
      em.className = 's3-empty';
      em.style.color = '#9fb0cc';
      em.textContent = '暂无量测结果';
      list.appendChild(em);
    } else {
      for (var i = 0; i < measurements.length; i++) list.appendChild(makeMeasureItem(measurements[i]));
    }
    updateMeasureHint();
    updateMetricInfo();
    var hb = $('s3MeasureHide');
    if (hb) hb.textContent = measureState.hidden ? '显示量测' : '隐藏量测';
  }

  /* ---------------- 覆盖层（量测标记/连线/文字 + POI 编号） ---------------- */
  function ensureOverlayCanvas() {
    if (measureOverlay || typeof document === 'undefined') return measureOverlay;
    var view = $('s3View');
    if (!view) return null;
    var cv = document.createElement('canvas');
    cv.id = 's3Overlay';
    cv.setAttribute('aria-hidden', 'true');
    cv.style.cssText = 'position:absolute;inset:0;width:100%;height:100%;pointer-events:none;z-index:2';
    view.appendChild(cv);
    measureOverlay = cv;
    return cv;
  }
  function drawOverlay() {
    if (typeof document === 'undefined') return;
    var cv = ensureOverlayCanvas();
    if (!cv) return;
    if (!canvas) return;
    if (cv.width !== canvas.width || cv.height !== canvas.height) {
      cv.width = canvas.width;
      cv.height = canvas.height;
    }
    var ctx = cv.getContext('2d');
    if (!ctx) return;
    ctx.clearRect(0, 0, cv.width, cv.height);
    if (!model || !viewSnapshot) return;
    paintOverlay(ctx, cv.width, cv.height, viewSnapshot.mvp, { k: Math.max(1, Math.min(2.5, cv.width / 900)) });
  }
  function roundRectPath(ctx, x, y, w, h, r) {
    r = Math.min(r, w / 2, h / 2);
    ctx.beginPath();
    ctx.moveTo(x + r, y);
    ctx.arcTo(x + w, y, x + w, y + h, r);
    ctx.arcTo(x + w, y + h, x, y + h, r);
    ctx.arcTo(x, y + h, x, y, r);
    ctx.arcTo(x, y, x + w, y, r);
    ctx.closePath();
  }
  function drawLabel(ctx, x, y, text, opts) {
    opts = opts || {};
    var k = opts.k || 1;
    ctx.save();
    ctx.font = (opts.bold ? 'bold ' : '') + (12 * k) + 'px "Microsoft YaHei",system-ui,sans-serif';
    var tw = ctx.measureText(text).width;
    var padX = 6 * k, padY = 4 * k;
    var bw = tw + padX * 2, bh = 12 * k + padY * 2;
    var bx = x - bw / 2, by = y - bh / 2;
    ctx.fillStyle = opts.bg || 'rgba(16,22,38,0.82)';
    roundRectPath(ctx, bx, by, bw, bh, 5 * k);
    ctx.fill();
    ctx.fillStyle = opts.color || '#fff';
    ctx.textAlign = 'center';
    ctx.textBaseline = 'middle';
    ctx.fillText(text, x, y + 0.5 * k);
    ctx.restore();
  }
  function drawOverlayMeasurement(ctx, m, W, H, mvp, k) {
    var pts = m.points || [];
    if (!pts.length) return;
    var scr = [];
    for (var i = 0; i < pts.length; i++) scr.push(projectToScreen(mvp, pts[i], W, H));
    var color = m.type === 'area' ? '#42c6ff' : (m.type === 'angle' ? '#ffb020' : (m.type === 'height' ? '#7c5cff' : '#2fe08a'));
    ctx.save();
    ctx.lineWidth = 2 * k;
    ctx.strokeStyle = color;
    ctx.fillStyle = color;
    ctx.lineJoin = 'round';
    ctx.lineCap = 'round';
    if (m.type === 'area') {
      ctx.beginPath();
      var started = false;
      for (var a = 0; a < scr.length; a++) {
        if (!scr[a].visible) continue;
        if (!started) { ctx.moveTo(scr[a].x, scr[a].y); started = true; }
        else ctx.lineTo(scr[a].x, scr[a].y);
      }
      if (started) {
        ctx.closePath();
        ctx.fillStyle = 'rgba(66,198,255,0.16)';
        ctx.fill();
        ctx.stroke();
      }
    } else if (m.type === 'angle' && scr.length >= 3) {
      if (scr[1].visible) {
        if (scr[0].visible) { ctx.beginPath(); ctx.moveTo(scr[1].x, scr[1].y); ctx.lineTo(scr[0].x, scr[0].y); ctx.stroke(); }
        if (scr[2].visible) { ctx.beginPath(); ctx.moveTo(scr[1].x, scr[1].y); ctx.lineTo(scr[2].x, scr[2].y); ctx.stroke(); }
      }
    } else {
      for (var b = 0; b + 1 < scr.length; b++) {
        if (!scr[b].visible || !scr[b + 1].visible) continue;
        if (m.type === 'height') ctx.setLineDash([6 * k, 4 * k]);
        ctx.beginPath();
        ctx.moveTo(scr[b].x, scr[b].y);
        ctx.lineTo(scr[b + 1].x, scr[b + 1].y);
        ctx.stroke();
        ctx.setLineDash([]);
      }
    }
    for (var v = 0; v < scr.length; v++) {
      if (!scr[v].visible) continue;
      ctx.beginPath();
      ctx.arc(scr[v].x, scr[v].y, 4.5 * k, 0, Math.PI * 2);
      ctx.fillStyle = '#fff';
      ctx.fill();
      ctx.lineWidth = 2 * k;
      ctx.strokeStyle = color;
      ctx.stroke();
    }
    // 文字标注位置
    var lx = 0, ly = 0, cnt = 0;
    for (var q = 0; q < scr.length; q++) if (scr[q].visible) { lx += scr[q].x; ly += scr[q].y; cnt++; }
    if (cnt > 0) {
      lx /= cnt; ly /= cnt;
      var unc = ensureMeasurementUncertainty(m);
      var labelTxt = formatMeasureValue(m);
      var labelBg = 'rgba(16,22,38,0.86)';
      var labelColor = '#fff';
      if (unc) {
        labelTxt += ' ' + formatUncertaintyShort(unc, m.type);
        if (unc.confidence === 'poor') { labelBg = 'rgba(168,24,44,0.94)'; labelColor = '#fff'; }
        else if (unc.confidence === 'fair') { labelBg = 'rgba(122,86,10,0.94)'; labelColor = '#fff'; }
      }
      drawLabel(ctx, lx, ly - 14 * k, labelTxt, { k: k, bg: labelBg, color: labelColor, bold: true });
    }
    ctx.restore();
  }
  function drawOverlayDraft(ctx, W, H, mvp, k) {
    if (!measureDraft.length) return;
    var mode = measureState.mode;
    var scr = [];
    for (var i = 0; i < measureDraft.length; i++) scr.push(projectToScreen(mvp, measureDraft[i], W, H));
    ctx.save();
    ctx.lineWidth = 1.8 * k;
    ctx.strokeStyle = '#ff7fb2';
    ctx.fillStyle = '#ff7fb2';
    ctx.setLineDash([5 * k, 4 * k]);
    for (var j = 0; j + 1 < scr.length; j++) {
      if (!scr[j].visible || !scr[j + 1].visible) continue;
      ctx.beginPath(); ctx.moveTo(scr[j].x, scr[j].y); ctx.lineTo(scr[j + 1].x, scr[j + 1].y); ctx.stroke();
    }
    if (mode === 'area' && scr.length >= 3 && scr[0].visible && scr[scr.length - 1].visible) {
      ctx.beginPath(); ctx.moveTo(scr[scr.length - 1].x, scr[scr.length - 1].y); ctx.lineTo(scr[0].x, scr[0].y); ctx.stroke();
    }
    ctx.setLineDash([]);
    for (var q = 0; q < scr.length; q++) {
      if (!scr[q].visible) continue;
      ctx.beginPath(); ctx.arc(scr[q].x, scr[q].y, 4 * k, 0, Math.PI * 2);
      ctx.fillStyle = '#ff7fb2'; ctx.fill();
      ctx.strokeStyle = '#fff'; ctx.lineWidth = 1.5 * k; ctx.stroke();
    }
    var unit = unitMetersMain();
    var preview = '';
    if (mode === 'distance' && measureDraft.length >= 2) preview = measureDistance(measureDraft[0], measureDraft[1]) * unit;
    else if (mode === 'height' && measureDraft.length >= 2) preview = measureHeightDiff(measureDraft[0], measureDraft[1]) * unit;
    else if (mode === 'angle' && measureDraft.length >= 3) preview = measureAngleDeg(measureDraft[0], measureDraft[1], measureDraft[2]);
    else if (mode === 'area' && measureDraft.length >= 3) preview = measurePolygonArea(measureDraft) * unit * unit;
    if (preview !== '' && isFinite(preview)) {
      var txt = mode === 'angle' ? preview.toFixed(1) + '°' : (mode === 'area' ? preview.toFixed(2) + ' m²' : preview.toFixed(2) + ' m');
      var last = scr[scr.length - 1];
      if (last && last.visible) drawLabel(ctx, last.x, last.y - 16 * k, txt, { k: k, bg: 'rgba(255,127,178,0.92)', color: '#fff', bold: true });
    }
    ctx.restore();
  }
  function paintOverlay(ctx, W, H, mvp, opts) {
    opts = opts || {};
    var k = opts.k || 1;
    // 量测结果
    if (!measureState.hidden) {
      for (var i = 0; i < measurements.length; i++) {
        if (measurements[i].visible === false) continue;
        drawOverlayMeasurement(ctx, measurements[i], W, H, mvp, k);
      }
      drawOverlayDraft(ctx, W, H, mvp, k);
    }
    // POI 标注编号
    if (model && annotations.length) {
      for (var j = 0; j < annotations.length; j++) {
        var a = annotations[j];
        var p = annToModel(a);
        var s = projectToScreen(mvp, { x: p[0], y: p[1], z: p[2] }, W, H);
        if (!s.visible) continue;
        if (s.ndcX < -1.08 || s.ndcX > 1.08 || s.ndcY < -1.08 || s.ndcY > 1.08) continue;
        var ac = annKindColor(a.kind);
        var rgb = 'rgb(' + Math.round(ac[0] * 255) + ',' + Math.round(ac[1] * 255) + ',' + Math.round(ac[2] * 255) + ')';
        var sel = (j === selectedAnn || j === poiPick);
        ctx.save();
        ctx.beginPath();
        ctx.arc(s.x, s.y, (sel ? 7 : 5) * k, 0, Math.PI * 2);
        ctx.fillStyle = rgb; ctx.fill();
        ctx.lineWidth = (sel ? 2.5 : 1.5) * k;
        ctx.strokeStyle = '#fff'; ctx.stroke();
        var isMeasureAnn = String(a.kind || '').toLowerCase() === 'measurement';
        if (!isMeasureAnn) {
          drawLabel(ctx, s.x, s.y - 15 * k, 'P' + (j + 1), { k: k, bg: 'rgba(16,22,38,0.82)', color: '#fff', bold: true });
        }
        ctx.restore();
      }
    }
    // 模拟画像参考现场实体标签（按中文方位映射后投影到当前相机）
    if (portraitSketch && model && portraitSketch.entities.length) {
      var pdims = model.dims;
      var pbaseY = -pdims.y / 2;
      for (var pi = 0; pi < portraitSketch.entities.length; pi++) {
        var pe = portraitSketch.entities[pi];
        var pkc = PORTRAIT_KIND[pe.kind] || PORTRAIT_KIND.suspect;
        var pwx = (pe.px - 0.5) * pdims.x;
        var pwz = (pe.pz - 0.5) * pdims.z;
        var pwy = pbaseY + Math.min(pdims.y * 0.55, 1.8) + pdims.y * 0.1;
        var ps = projectToScreen(mvp, { x: pwx, y: pwy, z: pwz }, W, H);
        if (!ps.visible) continue;
        if (ps.ndcX < -1.15 || ps.ndcX > 1.15 || ps.ndcY < -1.15 || ps.ndcY > 1.15) continue;
        var pcss = 'rgb(' + Math.round(pkc.col[0] * 255) + ',' + Math.round(pkc.col[1] * 255) + ',' + Math.round(pkc.col[2] * 255) + ')';
        drawLabel(ctx, ps.x, ps.y - 12 * k, pkc.label + '·' + String(pe.name || '').slice(0, 10), { k: k, bg: 'rgba(16,22,38,0.82)', color: pcss, bold: true });
      }
    }
  }

  /* ---------------- POI：点击查看 / 类型过滤 / 标注同步 ---------------- */
  function parseAnnMetadata(a) {
    if (!a) return null;
    var raw = a.metadata;
    if (raw && typeof raw === 'object') return raw;
    if (typeof raw === 'string' && raw.trim()) {
      try { return JSON.parse(raw); } catch (e) { return null; }
    }
    return null;
  }
  function annKindLabel(kind) {
    var k = String(kind || '').trim();
    var low = k.toLowerCase();
    var map = {
      evidence: '证物', footprint: '足迹/痕迹', tool: '凶器工具', body: '尸体',
      camera: '摄像头/设备', trace: '痕迹', vehicle: '车辆', weapon: '凶器',
      document: '文档', photo: '照片', video: '视频', audio: '音频', witness: '证人',
      measurement: '量测', trajectory: '轨迹', sensor: '传感器', reconstruction: '重建',
      voiceprint: '声纹', fingerprint: '指纹', dna: 'DNA', blood: '血迹', drug: '毒品',
      money: '资金', phone: '手机', computer: '电脑', other: '其他'
    };
    if (map[low]) return map[low] + (k && k !== low ? ' · ' + k : '');
    return k || '标注';
  }
  function syncMeasurementsFromAnnotations() {
    var byId = {};
    var locals = [];
    var i;
    for (i = 0; i < measurements.length; i++) {
      if (measurements[i].serverId) byId[measurements[i].serverId] = measurements[i];
      else locals.push(measurements[i]);
    }
    var serverMs = [];
    for (i = 0; i < annotations.length; i++) {
      var a = annotations[i];
      if (String(a.kind || '').toLowerCase() !== 'measurement') continue;
      var meta = parseAnnMetadata(a);
      if (!meta || !Array.isArray(meta.points) || meta.points.length < 2) continue;
      var pts = [];
      for (var k = 0; k < meta.points.length; k++) {
        var p = meta.points[k];
        if (!p) continue;
        var x = Number(p.x !== undefined ? p.x : p[0]);
        var y = Number(p.y !== undefined ? p.y : p[1]);
        var z = Number(p.z !== undefined ? p.z : p[2]);
        if (isFinite(x) && isFinite(y) && isFinite(z)) pts.push({ x: x, y: y, z: z });
      }
      if (pts.length < 2) continue;
      var type = (meta.type === 'area' || meta.type === 'angle' || meta.type === 'height') ? meta.type : 'distance';
      var m = byId[a.id];
      if (!m) {
        m = {
          id: 'srv_' + a.id,
          serverId: a.id,
          type: type,
          points: pts,
          value: Number(meta.value),
          unit: meta.unit || (type === 'angle' ? '°' : (type === 'area' ? 'm²' : 'm')),
          unitMeters: Number(meta.unitMeters) > 0 ? Number(meta.unitMeters) : 1,
          unitMetersSource: Number(meta.unitMeters) > 0 ? 'annotation' : 'none',
          uncertainty: (meta.uncertainty && typeof meta.uncertainty === 'object') ? meta.uncertainty : null,
          repeatability: (meta.repeatability && typeof meta.repeatability === 'object') ? meta.repeatability : null,
          visible: true,
          saved: true,
          note: a.note || '',
          label: a.label || '',
          createdAt: a.created_at || ''
        };
      } else {
        m.type = type;
        m.points = pts;
        m.saved = true;
        m.unitMeters = Number(meta.unitMeters) > 0 ? Number(meta.unitMeters) : m.unitMeters;
        if (Number(meta.unitMeters) > 0) m.unitMetersSource = 'annotation';
        m.unit = meta.unit || m.unit;
        if (meta.value !== undefined && isFinite(Number(meta.value))) m.value = Number(meta.value);
        if (meta.uncertainty && typeof meta.uncertainty === 'object') m.uncertainty = meta.uncertainty;
        if (meta.repeatability && typeof meta.repeatability === 'object') m.repeatability = meta.repeatability;
        m.note = a.note || m.note || '';
      }
      if (!isFinite(Number(m.value))) m.value = computeMeasuredValue(m.type, m.points, m.unitMeters || 1);
      if (!m.uncertainty && model) m.uncertainty = measureUncertaintyFor(m);
      serverMs.push(m);
      byId[a.id] = m;
    }
    measurements = serverMs.concat(locals);
    renderMeasureList();
  }
  function pickPoiAt(e) {
    if (!canvas || !model || !annotations.length) return -1;
    var rect = canvas.getBoundingClientRect();
    if (rect.width <= 0 || rect.height <= 0) return -1;
    var nx = (e.clientX - rect.left) / rect.width;
    var ny = (e.clientY - rect.top) / rect.height;
    var cam = viewSnapshot || currentCameraMatrices();
    var W = cam.W || canvas.width, H = cam.H || canvas.height;
    var scaleX = W / rect.width, scaleY = H / rect.height;
    var best = -1, bestD = 16;
    for (var i = 0; i < annotations.length; i++) {
      var p = annToModel(annotations[i]);
      var s = projectToScreen(cam.mvp, { x: p[0], y: p[1], z: p[2] }, W, H);
      if (!s.visible) continue;
      var dx = (s.x / scaleX) - (e.clientX - rect.left);
      var dy = (s.y / scaleY) - (e.clientY - rect.top);
      var d = Math.sqrt(dx * dx + dy * dy);
      if (d < bestD) { bestD = d; best = i; }
    }
    if (best >= 0) {
      selectedAnn = best;
      poiPick = best;
      renderAnnList();
      updatePoiInfo();
      var a = annotations[best];
      status('POI P' + (best + 1) + '：' + (a.label || annKindLabel(a.kind)) +
        (a.evidence_id ? ' · 关联物证 ' + a.evidence_id : '') + (a.note ? ' · ' + a.note : ''));
      dirty = true;
    }
    return best;
  }
  function updatePoiInfo() {
    if (typeof document === 'undefined') return;
    var el = $('s3PoiInfo');
    if (!el) return;
    var idx = selectedAnn >= 0 ? selectedAnn : poiPick;
    if (idx < 0 || idx >= annotations.length) {
      el.style.display = 'none';
      el.textContent = '';
      return;
    }
    var a = annotations[idx];
    el.style.display = 'block';
    var lines = [
      'POI P' + (idx + 1) + ' · ' + annKindLabel(a.kind) + ' · ' + (a.label || '未命名'),
      '关联物证：' + (a.evidence_id || '—'),
      '备注：' + (a.note || '—')
    ];
    var meta = parseAnnMetadata(a);
    if (meta && meta.value !== undefined && String(a.kind || '').toLowerCase() === 'measurement') {
      lines.push('量测：' + formatMeasureValue({ type: meta.type || 'distance', value: Number(meta.value), unit: meta.unit }));
      if (meta.uncertainty && typeof meta.uncertainty === 'object') {
        lines.push('不确定度：' + formatUncertaintyShort(meta.uncertainty, meta.type || 'distance'));
      }
    }
    el.textContent = lines.join('\n');
  }
  function populateAnnFilter() {
    if (typeof document === 'undefined') return;
    var sel = $('s3AnnFilter');
    if (!sel) return;
    var cur = annFilterKind;
    var kinds = [];
    for (var i = 0; i < annotations.length; i++) {
      var k = String(annotations[i].kind || '其他');
      if (kinds.indexOf(k) < 0) kinds.push(k);
    }
    sel.innerHTML = '<option value="">全部类型</option>';
    for (var j = 0; j < kinds.length; j++) {
      var o = document.createElement('option');
      o.value = kinds[j];
      o.textContent = annKindLabel(kinds[j]);
      sel.appendChild(o);
    }
    if (cur && kinds.indexOf(cur) < 0) cur = '';
    annFilterKind = cur;
    sel.value = cur;
  }

  /* ================= 剖面 / 正射顶视图 / 视图导出 ================= */
  function stampStr() {
    var d = new Date();
    function p2(v) { return v < 10 ? '0' + v : '' + v; }
    return '' + d.getFullYear() + p2(d.getMonth() + 1) + p2(d.getDate()) + p2(d.getHours()) + p2(d.getMinutes());
  }
  function downloadCanvasBlob(cv, filename, statusFn) {
    try {
      cv.toBlob(function (blob) {
        if (!blob) { if (statusFn) statusFn('导出失败：无法生成图片', true); return; }
        var url = URL.createObjectURL(blob);
        var a = document.createElement('a');
        a.href = url;
        a.download = filename;
        document.body.appendChild(a);
        a.click();
        setTimeout(function () {
          try { URL.revokeObjectURL(url); } catch (e2) {}
          if (a.parentNode) a.parentNode.removeChild(a);
        }, 1200);
        if (statusFn) statusFn('已导出：' + filename);
      }, 'image/png');
    } catch (e) {
      if (statusFn) statusFn('导出失败：' + (e && e.message ? e.message : e), true);
    }
  }
  function readWebGLFrame(W, H) {
    var buf = new Uint8Array(W * H * 4);
    gl.readPixels(0, 0, W, H, gl.RGBA, gl.UNSIGNED_BYTE, buf);
    var out = document.createElement('canvas');
    out.width = W; out.height = H;
    var ctx = out.getContext('2d');
    var img = ctx.createImageData(W, H);
    var rowBytes = W * 4;
    for (var y = 0; y < H; y++) {
      var src = (H - 1 - y) * rowBytes;
      img.data.set(buf.subarray(src, src + rowBytes), y * rowBytes);
    }
    ctx.putImageData(img, 0, 0);
    return { canvas: out, ctx: ctx };
  }
  /* 导出图：底部“量测值与误差带”免责标注 + 右上角量测列表（含误差） */
  function drawMeasureExportAnnotations(ctx, W, H, k) {
    if (!ctx || typeof document === 'undefined') return;
    k = k || 1;
    ctx.save();
    ctx.font = 'bold ' + Math.round(12 * k) + 'px "Microsoft YaHei",system-ui,sans-serif';
    var foot = '量测值与误差带（派生可视化，需人工复核）';
    var anyUncal = false;
    var i;
    for (i = 0; i < measurements.length; i++) {
      var uu = ensureMeasurementUncertainty(measurements[i]);
      if (uu && uu.scaleCalibrated === false) anyUncal = true;
    }
    if (anyUncal) foot += ' · 未标定尺度时误差为相对值';
    var fw = ctx.measureText(foot).width + 24 * k;
    var fh = 24 * k;
    var fx = Math.max(8, (W - fw) / 2), fy = H - fh - 10 * k;
    ctx.fillStyle = 'rgba(255,255,255,0.9)';
    roundRectPath(ctx, fx, fy, fw, fh, 7 * k);
    ctx.fill();
    ctx.fillStyle = '#1b2436';
    ctx.textAlign = 'center';
    ctx.textBaseline = 'middle';
    ctx.fillText(foot, fx + fw / 2, fy + fh / 2 + 0.5);

    if (measurements.length) {
      var lines = [];
      var maxLines = 8;
      for (i = 0; i < measurements.length && i < maxLines; i++) {
        var m = measurements[i];
        var unc = ensureMeasurementUncertainty(m);
        var line = (i + 1) + '. ' + measureTypeShort(m.type) + ' ' + formatMeasureValue(m) +
          (unc ? ' ' + formatUncertaintyShort(unc, m.type) : '');
        lines.push(line);
      }
      if (measurements.length > maxLines) lines.push('… 共 ' + measurements.length + ' 项');
      var titleTxt = '量测列表（含误差）';
      var lh = 17 * k;
      var pad = 10 * k;
      ctx.font = 'bold ' + Math.round(11.5 * k) + 'px "Microsoft YaHei",system-ui,sans-serif';
      var boxW = ctx.measureText(titleTxt).width;
      ctx.font = Math.round(11 * k) + 'px "Microsoft YaHei",system-ui,sans-serif';
      for (i = 0; i < lines.length; i++) boxW = Math.max(boxW, ctx.measureText(lines[i]).width);
      boxW = Math.min(W - 28 * k, boxW + pad * 2);
      var boxH = (lines.length + 1) * lh + pad * 2;
      var bx = W - boxW - 14 * k, by = 14 * k;
      if (bx < 14 * k) bx = 14 * k;
      ctx.fillStyle = 'rgba(255,255,255,0.92)';
      roundRectPath(ctx, bx, by, boxW, boxH, 8 * k);
      ctx.fill();
      ctx.textAlign = 'left';
      ctx.textBaseline = 'middle';
      ctx.fillStyle = '#1b2436';
      ctx.font = 'bold ' + Math.round(11.5 * k) + 'px "Microsoft YaHei",system-ui,sans-serif';
      ctx.fillText(titleTxt, bx + pad, by + pad + lh / 2);
      ctx.font = Math.round(11 * k) + 'px "Microsoft YaHei",system-ui,sans-serif';
      for (i = 0; i < lines.length; i++) {
        ctx.fillStyle = lines[i].indexOf('较差') >= 0 ? '#b3122a' : '#1b2436';
        ctx.fillText(lines[i], bx + pad, by + pad + (i + 1) * lh + lh / 2);
      }
    }
    ctx.restore();
  }
  function exportViewPNG() {
    if (!model || !gl || !canvas) { status('请先加载三维模型，再导出视图', true); return; }
    try {
      dirty = true;
      draw();
      gl.finish();
      var W = canvas.width, H = canvas.height;
      var frame = readWebGLFrame(W, H);
      var vs = viewSnapshot || currentCameraMatrices();
      var k = Math.max(1, W / 900);
      paintOverlay(frame.ctx, W, H, vs.mvp, { k: k });
      drawMeasureExportAnnotations(frame.ctx, W, H, k);
      downloadCanvasBlob(frame.canvas, '犀照_现场3D_' + stampStr() + '.png', function (t, err) { status(t, err); });
    } catch (e) {
      status('导出视图失败：' + (e && e.message ? e.message : e), true);
    }
  }
  function sceneBoundsXZ() {
    var minX = -(model.dims.x || 0) / 2, maxX = (model.dims.x || 0) / 2;
    var minZ = -(model.dims.z || 0) / 2, maxZ = (model.dims.z || 0) / 2;
    for (var i = 0; i < extraModels.length; i++) {
      var ex = extraModels[i];
      if (!ex.cloud || ex.visible === false) continue;
      if (!ex.matrix) recomputeExtraMatrices();
      var k = ex.baseScale * (Number(ex.transform && ex.transform.scale) || 1);
      var rad = 0.5 * Math.max(ex.cloud.dims.x || 0, ex.cloud.dims.z || 0) * k;
      var tx = Number(ex.transform && ex.transform.x) || 0;
      var tz = Number(ex.transform && ex.transform.z) || 0;
      minX = Math.min(minX, tx - rad); maxX = Math.max(maxX, tx + rad);
      minZ = Math.min(minZ, tz - rad); maxZ = Math.max(maxZ, tz + rad);
    }
    return { minX: minX, maxX: maxX, minZ: minZ, maxZ: maxZ };
  }
  function exportOrthoTopPNG() {
    if (!model || !gl || !canvas) { status('请先加载三维模型，再导出正射顶视图', true); return; }
    var W = 1024, H = 1024;
    var oldW = canvas.width, oldH = canvas.height;
    try {
      var b = sceneBoundsXZ();
      var cx = (b.minX + b.maxX) / 2, cz = (b.minZ + b.maxZ) / 2;
      var span = Math.max(b.maxX - b.minX, b.maxZ - b.minZ, 0.2) * 1.12;
      var view = mul(topViewMatrix(), translate(-cx, 0, -cz));
      var proj = ortho(-span / 2, span / 2, -span / 2, span / 2, -100, 100);
      var mvp = mul(proj, view);
      canvas.width = W; canvas.height = H;
      renderOverride = { proj: proj, view: view, ortho: true, pointSizeDpr: 1.5, ignoreSection: false };
      dirty = true;
      draw();
      gl.finish();
      var frame = readWebGLFrame(W, H);
      renderOverride = null;
      canvas.width = oldW; canvas.height = oldH;
      // 背景：若逐像素全透明（极少见）铺浅色底
      var ctx = frame.ctx;
      paintOverlay(ctx, W, H, mvp, { k: 1.35 });
      // 顶部标题与比例尺
      ctx.save();
      ctx.font = 'bold 20px "Microsoft YaHei",system-ui,sans-serif';
      ctx.fillStyle = 'rgba(16,22,38,0.82)';
      var title = '正射顶视图（俯视正交） · ' + (planSelectedText($('s3Model')) || '现场3D');
      var tw = ctx.measureText(title).width;
      ctx.fillStyle = 'rgba(255,255,255,0.86)';
      roundRectPath(ctx, 16, 14, tw + 24, 34, 8);
      ctx.fill();
      ctx.fillStyle = '#1b2436';
      ctx.textAlign = 'left';
      ctx.textBaseline = 'middle';
      ctx.fillText(title, 28, 32);
      // 比例尺
      var metersPerPx = (span * unitMetersMain()) / W;
      if (metersPerPx > 0 && isFinite(metersPerPx)) {
        var targetMeters = metersPerPx * W * 0.16;
        var nice = 1;
        var steps = [0.1, 0.2, 0.5, 1, 2, 5, 10, 20, 50, 100];
        for (var si = 0; si < steps.length; si++) { if (steps[si] >= targetMeters) { nice = steps[si]; break; } nice = steps[si]; }
        var barPx = nice / metersPerPx;
        var bx = 24, by = H - 36;
        ctx.fillStyle = 'rgba(255,255,255,0.86)';
        roundRectPath(ctx, bx - 8, by - 22, barPx + 120, 38, 8);
        ctx.fill();
        ctx.strokeStyle = '#1b2436';
        ctx.lineWidth = 3;
        ctx.beginPath();
        ctx.moveTo(bx, by); ctx.lineTo(bx + barPx, by); ctx.stroke();
        ctx.beginPath(); ctx.moveTo(bx, by - 5); ctx.lineTo(bx, by + 5); ctx.stroke();
        ctx.beginPath(); ctx.moveTo(bx + barPx, by - 5); ctx.lineTo(bx + barPx, by + 5); ctx.stroke();
        ctx.font = 'bold 14px "Microsoft YaHei",system-ui,sans-serif';
        ctx.fillStyle = '#1b2436';
        ctx.textAlign = 'left';
        ctx.fillText(nice + ' m', bx + barPx + 10, by);
      }
      ctx.restore();
      drawMeasureExportAnnotations(ctx, W, H, 1.35);
      dirty = true;
      downloadCanvasBlob(frame.canvas, '犀照_正射顶视图_' + stampStr() + '.png', function (t, err) { status(t, err); });
    } catch (e) {
      renderOverride = null;
      canvas.width = oldW; canvas.height = oldH;
      dirty = true;
      status('正射顶视图导出失败：' + (e && e.message ? e.message : e), true);
    }
  }

  /* ================= 多扫描对齐 ================= */
  function alignStorageKey() {
    return alignStorePrefix + (caseId || 'default');
  }
  function loadSavedAlign() {
    try {
      if (typeof localStorage === 'undefined') return [];
      var raw = localStorage.getItem(alignStorageKey());
      if (!raw) return [];
      var arr = JSON.parse(raw);
      return Array.isArray(arr) ? arr : [];
    } catch (e) { return []; }
  }
  function saveAlign() {
    var out = [];
    for (var i = 0; i < extraModels.length; i++) {
      var ex = extraModels[i];
      if (!ex.modelId) continue;
      var t = ex.transform || {};
      out.push({
        modelId: String(ex.modelId),
        name: ex.name || '',
        x: Number(t.x) || 0,
        y: Number(t.y) || 0,
        z: Number(t.z) || 0,
        yaw: Number(t.yaw) || 0,
        scale: (t.scale === undefined || !isFinite(Number(t.scale))) ? 1 : Number(t.scale)
      });
    }
    try {
      if (typeof localStorage !== 'undefined') localStorage.setItem(alignStorageKey(), JSON.stringify(out));
    } catch (e) {}
    updateAlignHint('已保存 ' + out.length + ' 个附加模型对齐参数（localStorage）');
    return out;
  }
  function updateAlignHint(text, isErr) {
    if (typeof document === 'undefined') return;
    var el = $('s3AlignHint');
    if (!el) return;
    el.textContent = text || '';
    el.style.color = isErr ? '#ff9bb8' : '#9fb0cc';
  }
  function fetchModelParsed(modelId) {
    return api('/scene/model_file?id=' + encodeURIComponent(modelId), null, 60000).then(function (d) {
      if (!d || !d.base64) throw new Error('返回缺少 base64 点云数据');
      var b64 = String(d.base64).replace(/\s+/g, '');
      var bin = atob(b64);
      var bytes = new Uint8Array(bin.length);
      for (var i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
      return parsePLY(bytes);
    });
  }
  function findExtraIndex(key) {
    if (typeof key === 'number') return (key >= 0 && key < extraModels.length) ? key : -1;
    var s = String(key);
    for (var i = 0; i < extraModels.length; i++) {
      if (extraModels[i].id === s || String(extraModels[i].modelId) === s) return i;
    }
    return -1;
  }
  function addExtraModelById(modelId) {
    modelId = String(modelId || '');
    if (!modelId) return Promise.reject(new Error('缺少模型 id'));
    for (var k = 0; k < extraModels.length; k++) {
      if (String(extraModels[k].modelId) === modelId) {
        return Promise.resolve(extraModels[k]);
      }
    }
    var metaName = '';
    for (var m = 0; m < modelsList.length; m++) {
      if (String(modelsList[m].id) === modelId) { metaName = modelsList[m].name || ''; break; }
    }
    var seq = ++extraLoadSeq;
    status('正在下载附加模型…');
    updateAlignHint('正在加载附加模型…');
    return fetchModelParsed(modelId).then(function (parsed) {
      var cloud = buildExtraCloud(parsed);
      var ex = {
        id: 'ex' + Date.now() + '_' + (extraModels.length + 1),
        modelId: modelId,
        name: metaName || ('模型 ' + modelId),
        cloud: cloud,
        transform: { x: 0, y: 0, z: 0, yaw: 0, scale: 1 },
        visible: true,
        bufs: null,
        baseScale: 1,
        matrix: null
      };
      extraModels.push(ex);
      recomputeExtraMatrices();
      ensureExtraBuffers(ex);
      renderAlignList();
      updateAlignHint('已加载附加模型：' + ex.name + '（' + cloud.count.toLocaleString() + ' 点）');
      status('');
      dirty = true;
      return ex;
    }).catch(function (e) {
      updateAlignHint('附加模型加载失败：' + (e && e.message ? e.message : e), true);
      status('附加模型加载失败：' + (e && e.message ? e.message : e), true);
      throw e;
    });
  }
  function removeExtraModel(key) {
    var idx = findExtraIndex(key);
    if (idx < 0) return false;
    var ex = extraModels[idx];
    if (gl && ex.bufs) {
      try {
        if (ex.bufs.pos) gl.deleteBuffer(ex.bufs.pos);
        if (ex.bufs.col) gl.deleteBuffer(ex.bufs.col);
        if (ex.bufs.sizeOp) gl.deleteBuffer(ex.bufs.sizeOp);
      } catch (e) {}
    }
    extraModels.splice(idx, 1);
    renderAlignList();
    dirty = true;
    return true;
  }
  function setExtraTransform(key, transform, noRender) {
    if (key === undefined || key === null) key = 0;
    var idx = findExtraIndex(key);
    if (idx < 0 || !transform) return null;
    var ex = extraModels[idx];
    var t = ex.transform || (ex.transform = { x: 0, y: 0, z: 0, yaw: 0, scale: 1 });
    var fields = ['x', 'y', 'z', 'yaw', 'scale'];
    for (var i = 0; i < fields.length; i++) {
      var f = fields[i];
      if (transform[f] !== undefined && transform[f] !== null && isFinite(Number(transform[f]))) {
        t[f] = Number(transform[f]);
      }
    }
    if (t.scale === undefined || !(t.scale > 0.001)) t.scale = 1;
    recomputeExtraMatrices();
    if (!noRender) renderAlignList();
    dirty = true;
    return { x: t.x, y: t.y, z: t.z, yaw: t.yaw, scale: t.scale };
  }
  function autoAlignExtra(key) {
    if (key === undefined || key === null) key = 0;
    var idx = findExtraIndex(key);
    if (idx < 0) return null;
    if (!model) { updateAlignHint('请先加载主模型再进行自动配准', true); return null; }
    var ex = extraModels[idx];
    if (!ex.cloud) return null;
    var p = pcaAlignParams(ex.cloud.positions, ex.cloud.count, ex.cloud.unitMeters,
      model.positions, model.count, model.unitMeters);
    ex.transform = { x: p.x, y: p.y, z: p.z, yaw: p.yaw, scale: 1 };
    recomputeExtraMatrices();
    renderAlignList();
    updateAlignHint('已按质心 + 主轴(PCA) 自动配准：' + ex.name + '（yaw ' +
      (p.yaw * 180 / Math.PI).toFixed(1) + '°），可继续手动微调');
    dirty = true;
    return { x: p.x, y: p.y, z: p.z, yaw: p.yaw, scale: 1 };
  }
  function restoreSavedAlign() {
    var saved = loadSavedAlign();
    if (!saved.length) return;
    for (var i = 0; i < saved.length; i++) {
      (function (rec) {
        if (!rec || !rec.modelId) return;
        if (model && String(rec.modelId) === currentMainModelId()) return;
        addExtraModelById(rec.modelId).then(function (ex) {
          setExtraTransform(ex.id, { x: rec.x, y: rec.y, z: rec.z, yaw: rec.yaw, scale: rec.scale });
          updateAlignHint('已从本地记忆恢复附加模型对齐：' + ex.name);
        }).catch(function () {});
      })(saved[i]);
    }
  }
  var mainModelId = '';
  function currentMainModelId() { return mainModelId; }

  /* ================= 注入升级 UI（不改 index.html） ================= */
  function injectUpgradeUI() {
    if (typeof document === 'undefined') return;
    if ($('s3MeasureBtn')) return;
    var style = document.createElement('style');
    style.id = 's3up-style';
    style.textContent = [
      '#s3Canvas.measuring{cursor:crosshair}',
      '#scene3dLayer .s3-hint{z-index:3}',
      '#scene3dLayer .s3-status{z-index:4}',
      '#scene3dLayer .s3-cross{z-index:3}',
      '.s3up-filter{width:100%;height:28px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;font-size:11px;padding:0 8px;font-family:inherit;outline:none;margin-bottom:7px}',
      '.s3-poi-info{font-size:10.5px;color:#33405c;background:rgba(124,92,255,.06);border:1px solid rgba(124,92,255,.16);border-radius:8px;padding:7px 9px;margin-bottom:8px;white-space:pre-wrap;line-height:1.55}',
      '.s3-toolpanel.wide{width:326px}',
      '#s3MeasureModes{display:flex;gap:4px;flex-wrap:wrap}',
      '#s3MeasureModes button{flex:1;min-width:52px;height:26px;border-radius:7px;border:1px solid rgba(255,255,255,.18);background:rgba(255,255,255,.08);color:#e6ecf8;font-size:11px;font-family:inherit;cursor:pointer}',
      '#s3MeasureModes button.on{background:rgba(124,92,255,.35);border-color:rgba(124,92,255,.7);font-weight:600}',
      '#s3MeasureModes button.active{box-shadow:0 0 0 2px rgba(66,198,255,.35) inset}',
      '.s3-mlist{max-height:140px;overflow:auto;display:flex;flex-direction:column;gap:4px;margin-top:2px}',
      '.s3-mrow{display:flex;align-items:center;gap:4px;background:rgba(255,255,255,.06);border-radius:7px;padding:4px 6px}',
      '.s3-minfo{flex:1;min-width:0;font-size:11px;color:#e6ecf8;display:flex;flex-direction:column}',
      '.s3-minfo span{font-size:9.5px;color:#9fb0cc}',
      '.s3-minfo span.s3-munc{font-size:9.5px;color:#7be3a8}',
      '.s3-minfo span.s3-munc.fair{color:#ffd166}',
      '.s3-minfo span.s3-munc.poor{color:#ff5c6c;font-weight:700}',
      '.s3-minfo span.s3-mrep{font-size:9.5px;color:#8fd3ff}',
      '.s3-metric{margin-top:6px;padding:6px 7px;border:1px solid rgba(255,255,255,.14);border-radius:8px;background:rgba(255,255,255,.04);font-size:10px;color:#c7d3e6;white-space:pre-wrap;line-height:1.55}',
      '.s3-metric-title{font-size:11px;color:#e6ecf8;font-weight:600;margin-bottom:3px}',
      '.s3-metric .g-status{margin:0;min-height:0;white-space:pre-wrap}',
      '.s3-mbtn{flex:none;height:22px;padding:0 6px;border-radius:5px;border:1px solid rgba(255,255,255,.18);background:rgba(255,255,255,.1);color:#e6ecf8;font-size:10px;cursor:pointer;font-family:inherit}',
      '.s3-mbtn.del{color:#ff9bb8}',
      '.s3-align-entry{border:1px solid rgba(255,255,255,.14);border-radius:9px;padding:7px;background:rgba(255,255,255,.05);display:flex;flex-direction:column;gap:5px}',
      '.s3-align-entry .ae-head{display:flex;align-items:center;gap:5px;font-size:11px;color:#e6ecf8}',
      '.s3-align-entry .ae-head b{flex:1;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}',
      '.s3-align-entry .ae-row{display:flex;align-items:center;gap:6px;font-size:10px;color:#c7d3e6}',
      '.s3-align-entry .ae-row span{width:34px;flex:none;text-align:right}',
      '.s3-align-entry .ae-row input[type=range]{flex:1;min-width:0}',
      '.s3-align-entry .ae-row em{width:46px;flex:none;font-style:normal;text-align:right;color:#9fb0cc;font-size:9.5px}',
      '.s3-align-list{display:flex;flex-direction:column;gap:6px;max-height:210px;overflow:auto}',
      '.s3-align-addrow{display:flex;gap:6px}',
      '.s3-align-addrow select{flex:1;min-width:0;height:28px;border-radius:7px;border:1px solid rgba(255,255,255,.16);background:rgba(255,255,255,.08);color:#e6ecf8;font-size:11px;padding:0 6px;font-family:inherit;outline:none}',
      '.s3-align-addrow .plan-btn{flex:none;height:28px;background:rgba(255,255,255,.1);border-color:rgba(255,255,255,.18);color:#e6ecf8;font-size:11px}'
    ].join('\n');
    (document.head || document.documentElement).appendChild(style);

    // 顶部工具栏按钮
    var tools = document.querySelector('#scene3dLayer .s3-tools');
    if (tools) {
      var planBtn = $('s3PlanBtn');
      function addToolBtn(id, text, title) {
        var b = document.createElement('button');
        b.className = 'act';
        b.id = id;
        b.textContent = text;
        b.title = title || text;
        if (planBtn && planBtn.parentNode === tools) tools.insertBefore(b, planBtn);
        else tools.appendChild(b);
        return b;
      }
      addToolBtn('s3MeasureBtn', '量测', '空间量测：距离 / 面积 / 角度 / 高度');
      addToolBtn('s3AlignBtn', '多模型对齐', '同时加载多个模型并按质心+主轴(PCA)自动配准后手动微调');
      addToolBtn('s3SectionBtn', '剖面/正射', '剖切平面裁剪 + 正射顶视图导出');
      addToolBtn('s3ExportViewBtn', '导出视图', '导出当前 3D 视图 PNG（含标注 POI 与量测结果）');
    }

    // 标注列表：类型过滤 + POI 详情
    var annList = $('s3AnnList');
    if (annList && annList.parentNode) {
      var sec = annList.parentNode;
      var filter = document.createElement('select');
      filter.id = 's3AnnFilter';
      filter.className = 's3up-filter';
      filter.title = '按标注类型过滤';
      filter.innerHTML = '<option value="">全部类型</option>';
      filter.onchange = function () { annFilterKind = filter.value; renderAnnList(); dirty = true; };
      sec.insertBefore(filter, annList);
      var poiInfo = document.createElement('div');
      poiInfo.id = 's3PoiInfo';
      poiInfo.className = 's3-poi-info';
      poiInfo.style.display = 'none';
      sec.insertBefore(poiInfo, annList);
    }

    var card = document.querySelector('#scene3dLayer .scene3d-card') || document.body;
    function addPanel(id, html) {
      var d = document.createElement('div');
      d.id = id;
      d.innerHTML = html;
      card.appendChild(d);
      return d;
    }
    addPanel('s3MeasurePanel',
      '<div class="g-head"><b>空间量测</b><span id="s3MeasureState">未启用</span><button id="s3MeasureClose" title="关闭">×</button></div>' +
      '<div id="s3MeasureModes">' +
        '<button data-mm="distance" class="on">距离</button>' +
        '<button data-mm="area">面积</button>' +
        '<button data-mm="angle">角度</button>' +
        '<button data-mm="height">高度</button>' +
      '</div>' +
      '<div class="tp-actions">' +
        '<button class="plan-btn primary" id="s3MeasureFinish">完成(闭合)</button>' +
        '<button class="plan-btn" id="s3MeasureUndo">撤销点</button>' +
        '<button class="plan-btn" id="s3MeasureHide">隐藏量测</button>' +
      '</div>' +
      '<div class="g-status" id="s3MeasureHint"></div>' +
      '<div class="s3-metric">' +
        '<div class="s3-metric-title">计量信息</div>' +
        '<div class="g-status" id="s3MetricInfo"></div>' +
        '<div class="tp-actions"><button class="plan-btn" id="s3RepeatCheck">重复性检查</button></div>' +
        '<div class="g-status" id="s3RepeatInfo"></div>' +
      '</div>' +
      '<div class="s3-mlist" id="s3MeasureList"></div>');
    var mp = $('s3MeasurePanel');
    if (mp) mp.className = 's3-toolpanel wide';

    addPanel('s3AlignPanel',
      '<div class="g-head"><b>多模型对齐</b><span id="s3AlignState">附加 0 个</span><button id="s3AlignClose" title="关闭">×</button></div>' +
      '<div class="s3-align-addrow">' +
        '<select id="s3AlignModelSel" title="选择附加模型"></select>' +
        '<button class="plan-btn" id="s3AlignAdd">加载附加模型</button>' +
      '</div>' +
      '<div class="s3-align-list" id="s3AlignList"></div>' +
      '<div class="tp-actions"><button class="plan-btn primary" id="s3AlignSave">保存对齐</button></div>' +
      '<div class="g-status" id="s3AlignHint">选择模型列表中的其他 PLY/模型同时加载，可自动配准（质心+主轴 PCA）后手动微调。</div>');
    var ap = $('s3AlignPanel');
    if (ap) ap.className = 's3-toolpanel wide';

    addPanel('s3SectionPanel',
      '<div class="g-head"><b>剖面与正射</b><span id="s3SectionState">剖面关</span><button id="s3SectionClose" title="关闭">×</button></div>' +
      '<div class="tp-actions">' +
        '<button class="plan-btn primary" id="s3SectionOn">剖面：关</button>' +
        '<button class="plan-btn" id="s3SectionFlip">翻转保留侧</button>' +
      '</div>' +
      '<label><span>剖切轴</span>' +
        '<select id="s3SectionAxis"><option value="0">X 轴</option><option value="1" selected>Y 轴</option><option value="2">Z 轴</option></select>' +
      '</label>' +
      '<label><span>位置</span><input id="s3SectionPos" type="range" min="-0.75" max="0.75" step="0.005" value="0"></label>' +
      '<div class="g-status" id="s3SectionHint">位置 0.000（归一化场景坐标）</div>' +
      '<div class="tp-actions"><button class="plan-btn primary" id="s3OrthoExport">导出正射顶视图 PNG</button></div>');
    var sp = $('s3SectionPanel');
    if (sp) sp.className = 's3-toolpanel';

    bindUpgradeEvents();
    syncMeasureButtons();
    updateMeasureHint();
    syncSectionUI();
  }

  function populateAlignModelSelect() {
    if (typeof document === 'undefined') return;
    var sel = $('s3AlignModelSel');
    if (!sel) return;
    var cur = sel.value;
    sel.innerHTML = '';
    if (!modelsList.length) {
      var o0 = document.createElement('option');
      o0.value = '';
      o0.textContent = '（暂无模型列表）';
      sel.appendChild(o0);
      return;
    }
    for (var i = 0; i < modelsList.length; i++) {
      var m = modelsList[i];
      var o = document.createElement('option');
      o.value = String(m.id);
      o.textContent = (m.name || ('模型 ' + m.id)) + (String(m.id) === String(mainModelId) ? '（主模型）' : '');
      sel.appendChild(o);
    }
    if (cur) sel.value = cur;
  }
  function makeAlignRow(label, min, max, step, value, fmt, onChange) {
    var row = document.createElement('div');
    row.className = 'ae-row';
    var sp = document.createElement('span');
    sp.textContent = label;
    var inp = document.createElement('input');
    inp.type = 'range';
    inp.min = String(min); inp.max = String(max); inp.step = String(step);
    inp.value = String(value);
    var em = document.createElement('em');
    em.textContent = fmt(value);
    inp.oninput = function () {
      var v = Number(inp.value);
      em.textContent = fmt(v);
      onChange(v);
      dirty = true;
    };
    row.appendChild(sp); row.appendChild(inp); row.appendChild(em);
    return row;
  }
  function renderAlignList() {
    if (typeof document === 'undefined') return;
    var list = $('s3AlignList');
    var st = $('s3AlignState');
    if (st) st.textContent = '附加 ' + extraModels.length + ' 个';
    if (!list) return;
    list.innerHTML = '';
    if (!extraModels.length) {
      var em = document.createElement('div');
      em.className = 's3-minfo';
      em.innerHTML = '<span style="font-size:10px">尚未加载附加模型</span>';
      list.appendChild(em);
      return;
    }
    for (var i = 0; i < extraModels.length; i++) {
      (function (idx) {
        var ex = extraModels[idx];
        if (!ex.transform) ex.transform = { x: 0, y: 0, z: 0, yaw: 0, scale: 1 };
        var entry = document.createElement('div');
        entry.className = 's3-align-entry';
        var head = document.createElement('div');
        head.className = 'ae-head';
        var b = document.createElement('b');
        b.textContent = ex.name || ('模型 ' + ex.modelId);
        b.title = b.textContent + ' · ' + (ex.cloud ? ex.cloud.count : 0) + ' 点';
        var ab = document.createElement('button');
        ab.className = 's3-mbtn';
        ab.textContent = '自动对齐';
        ab.onclick = function () { autoAlignExtra(ex.id); };
        var rb = document.createElement('button');
        rb.className = 's3-mbtn del';
        rb.textContent = '移除';
        rb.onclick = function () { removeExtraModel(ex.id); };
        head.appendChild(b); head.appendChild(ab); head.appendChild(rb);
        entry.appendChild(head);
        var upd = function (patch) { setExtraTransform(ex.id, patch, true); };
        entry.appendChild(makeAlignRow('X', -1.5, 1.5, 0.005, ex.transform.x || 0,
          function (v) { return v.toFixed(2); }, function (v) { upd({ x: v }); }));
        entry.appendChild(makeAlignRow('Y', -1.5, 1.5, 0.005, ex.transform.y || 0,
          function (v) { return v.toFixed(2); }, function (v) { upd({ y: v }); }));
        entry.appendChild(makeAlignRow('Z', -1.5, 1.5, 0.005, ex.transform.z || 0,
          function (v) { return v.toFixed(2); }, function (v) { upd({ z: v }); }));
        entry.appendChild(makeAlignRow('Yaw', -180, 180, 1, (ex.transform.yaw || 0) * 180 / Math.PI,
          function (v) { return v.toFixed(0) + '°'; }, function (v) { upd({ yaw: v * Math.PI / 180 }); }));
        entry.appendChild(makeAlignRow('缩放', 0.2, 3, 0.01, ex.transform.scale === undefined ? 1 : ex.transform.scale,
          function (v) { return v.toFixed(2) + '×'; }, function (v) { upd({ scale: v }); }));
        list.appendChild(entry);
      })(i);
    }
  }
  function syncSectionUI() {
    if (typeof document === 'undefined') return;
    var onBtn = $('s3SectionOn');
    if (onBtn) onBtn.textContent = sectionState.on ? '剖面：开' : '剖面：关';
    var st = $('s3SectionState');
    if (st) st.textContent = sectionState.on ? '剖面开' : '剖面关';
    var axisSel = $('s3SectionAxis');
    if (axisSel) axisSel.value = String(sectionState.axis | 0);
    var posInp = $('s3SectionPos');
    if (posInp && document.activeElement !== posInp) posInp.value = String(sectionState.pos);
    var flipBtn = $('s3SectionFlip');
    if (flipBtn) flipBtn.textContent = sectionState.flip ? '翻转：保留较小侧' : '翻转：保留较大侧';
    var hint = $('s3SectionHint');
    if (hint) {
      var axisName = ['X', 'Y', 'Z'][sectionState.axis | 0] || 'Y';
      hint.textContent = '位置 ' + Number(sectionState.pos).toFixed(3) +
        ' · ' + axisName + ' 轴 · ' + (sectionState.on
          ? (sectionState.flip ? '保留 ' + axisName + ' ≤ ' + Number(sectionState.pos).toFixed(3) : '保留 ' + axisName + ' ≥ ' + Number(sectionState.pos).toFixed(3))
          : '剖面未启用');
    }
  }
  function setPanelVisible(id, show) {
    var el = $(id);
    if (!el) return;
    if (show) el.classList.add('show');
    else el.classList.remove('show');
  }
  function bindUpgradeEvents() {
    var mb = $('s3MeasureBtn');
    if (mb) mb.onclick = function () {
      var panel = $('s3MeasurePanel');
      var show = !(panel && panel.classList.contains('show'));
      hideToolPanels('s3MeasurePanel');
      setPanelVisible('s3MeasurePanel', show);
      if (show) {
        ensureOverlayCanvas();
        setMeasureActive(true);
        syncMeasureButtons();
        renderMeasureList();
        status(measureTypeName(measureState.mode) + '：请在模型上点击选点（拖动仍可旋转视角）');
      } else {
        setMeasureActive(false);
      }
    };
    var mc = $('s3MeasureClose');
    if (mc) mc.onclick = function () { setPanelVisible('s3MeasurePanel', false); setMeasureActive(false); };
    var modes = $('s3MeasureModes');
    if (modes) modes.addEventListener('click', function (e) {
      var t = e.target;
      if (!t || t.tagName !== 'BUTTON') return;
      var mm = t.getAttribute('data-mm');
      if (mm) setMeasureMode(mm);
    });
    var mf = $('s3MeasureFinish');
    if (mf) mf.onclick = function () { completeMeasureDraft(); };
    var mu = $('s3MeasureUndo');
    if (mu) mu.onclick = function () {
      if (!measureDraft.length) return;
      measureDraft.pop();
      updateMeasureHint();
      dirty = true;
      status('已撤销上一点，剩余 ' + measureDraft.length + ' 点');
    };
    var mh = $('s3MeasureHide');
    if (mh) mh.onclick = function () {
      measureState.hidden = !measureState.hidden;
      syncMeasureButtons();
      dirty = true;
    };
    var mrc = $('s3RepeatCheck');
    if (mrc) mrc.onclick = function () { runRepeatabilityCheck(); };

    var ab = $('s3AlignBtn');
    if (ab) ab.onclick = function () {
      var panel = $('s3AlignPanel');
      var show = !(panel && panel.classList.contains('show'));
      hideToolPanels('s3AlignPanel');
      setPanelVisible('s3AlignPanel', show);
      if (show) { populateAlignModelSelect(); renderAlignList(); }
    };
    var ac = $('s3AlignClose');
    if (ac) ac.onclick = function () { setPanelVisible('s3AlignPanel', false); };
    var aa = $('s3AlignAdd');
    if (aa) aa.onclick = function () {
      var sel = $('s3AlignModelSel');
      var id = sel ? sel.value : '';
      if (!id) { updateAlignHint('请先从模型列表选择模型', true); return; }
      addExtraModelById(id).then(function () { updateAlignHint('附加模型已加载，可点击「自动对齐」或拖动滑杆微调'); })
        .catch(function () {});
    };
    var as = $('s3AlignSave');
    if (as) as.onclick = function () { saveAlign(); };

    var sb = $('s3SectionBtn');
    if (sb) sb.onclick = function () {
      var panel = $('s3SectionPanel');
      var show = !(panel && panel.classList.contains('show'));
      hideToolPanels('s3SectionPanel');
      setPanelVisible('s3SectionPanel', show);
      if (show) syncSectionUI();
    };
    var sc = $('s3SectionClose');
    if (sc) sc.onclick = function () { setPanelVisible('s3SectionPanel', false); };
    var son = $('s3SectionOn');
    if (son) son.onclick = function () {
      sectionState.on = !sectionState.on;
      syncSectionUI();
      dirty = true;
    };
    var saxis = $('s3SectionAxis');
    if (saxis) saxis.onchange = function () {
      sectionState.axis = parseInt(saxis.value, 10);
      if (!(sectionState.axis >= 0 && sectionState.axis <= 2)) sectionState.axis = 1;
      syncSectionUI();
      dirty = true;
    };
    var spos = $('s3SectionPos');
    if (spos) spos.oninput = function () {
      sectionState.pos = Number(spos.value) || 0;
      syncSectionUI();
      dirty = true;
    };
    var sflip = $('s3SectionFlip');
    if (sflip) sflip.onclick = function () {
      sectionState.flip = !sectionState.flip;
      syncSectionUI();
      dirty = true;
    };
    var ortho = $('s3OrthoExport');
    if (ortho) ortho.onclick = function () { exportOrthoTopPNG(); };
    var ev = $('s3ExportViewBtn');
    if (ev) ev.onclick = function () { exportViewPNG(); };
  }

  /* ---------------- 初始化 ---------------- */
  /* 手势面板：补充手势指令说明与权限开关（复用 data-perm* 交由 command_bus 统一处理） */
  function injectGestureMapUI() {
    if (typeof document === 'undefined') return;
    var panel = $('s3GesturePanel');
    if (!panel || $('s3GestureMap')) return;
    var div = document.createElement('div');
    div.className = 'g-map';
    div.id = 's3GestureMap';
    div.innerHTML =
      '<div><b>手势指令</b>：✋ 张开静止 1.2 秒=命令面板 · 👍=打开设置 · ✌=切换全屏 · ✊=选择证物（👌 OK 手势已识别未绑定）</div>' +
      '<label><input type="checkbox" id="s3GestureCmdOn" data-perm-master="gesture"> 允许手势触发指令</label>' +
      '<label><input type="checkbox" id="s3GesturePermSettings" data-perm="gesture:settings"> 允许手势修改设置（如打开设置面板）</label>';
    var statusEl = $('s3GestureStatus');
    if (statusEl && statusEl.parentNode === panel) panel.insertBefore(div, statusEl);
    else panel.appendChild(div);
    var Perm = (typeof window !== 'undefined') ? window.XZPerm : null;
    if (Perm) {
      var c1 = $('s3GestureCmdOn'); if (c1) c1.checked = Perm.isMaster('gesture');
      var c2 = $('s3GesturePermSettings'); if (c2) c2.checked = Perm.get('gesture', 'settings');
    }
  }

  /* 自动检测新同步的 3DGS 模型：每 6 秒比对模型列表首位，若用户正查看最新模型则自动切换并提示 */
  var modelsPollTimer = null;
  function stopModelsPoll() {
    if (modelsPollTimer) { try { clearInterval(modelsPollTimer); } catch (e) {} modelsPollTimer = null; }
  }
  function startModelsPoll() {
    stopModelsPoll();
    modelsPollTimer = setInterval(function () {
      try {
        var layer = $('scene3dLayer');
        if (!layer || !layer.classList.contains('show') || !caseId) return;
        var sel = $('s3Model');
        if (!sel || !sel.options.length) return;
        api('/scene/models?case_id=' + encodeURIComponent(caseId), null, 8000).then(function (d) {
          var list = Array.isArray(d && d.models) ? d.models : [];
          if (!list.length) return;
          var topId = String(list[0].id);
          var firstId = String(sel.options[0].value || '');
          if (!firstId || topId === firstId) return; // 没有新模型
          var wasLatest = String(sel.value || '') === firstId;
          if (wasLatest) {
            loadModels();
            try { if (typeof toast === 'function') toast('检测到新同步的 3DGS 模型，已自动更新为最新扫描'); } catch (eT) {}
          } else {
            try { if (typeof toast === 'function') toast('检测到新同步的 3DGS 模型，可点「刷新」或在下拉中选择最新'); } catch (eT2) {}
          }
        }).catch(function () {});
      } catch (e) {}
    }, 6000);
  }

  function initPanel() {
    injectUpgradeUI();
    injectGestureMapUI();
    var btn = $('btnScene3D');
    if (btn) btn.onclick = open;
    var topBtn = $('btnScene3DTop');
    if (topBtn) topBtn.onclick = open;

    var closeBtn = $('s3Close');
    if (closeBtn) closeBtn.onclick = close;

    var layer = $('scene3dLayer');
    if (layer) layer.addEventListener('mousedown', function (e) { if (e.target === layer) close(); });

    var caseSel = $('s3Case');
    if (caseSel) caseSel.onchange = function () {
      caseId = caseSel.value;
      try { if (caseId) localStorage.setItem('xz_scene3d_case_v1', caseId); } catch (e) {}
      loadModels(); fpOnCaseChange();
    };

    var modelSel = $('s3Model');
    if (modelSel) modelSel.onchange = function () {
      // 切换模型：清空上一次的点云、错误状态与提示，再加载新模型
      if (planState.open) planClose();
      clearScene();
      setHint(DEFAULT_HINT);
      status('');
      loadModelFile(modelSel.value);
    };

    var reload = $('s3Reload');
    if (reload) reload.onclick = function () { loadModels(); };
    startModelsPoll();

    var save = $('s3Save');
    if (save) save.onclick = saveAnnotation;

    /* ----- 自动制图面板 ----- */
    planCanvasEl = $('planCanvas');
    var planBtn = $('s3PlanBtn');
    if (planBtn) planBtn.onclick = planOpen;
    var planCloseBtn = $('planClose');
    if (planCloseBtn) planCloseBtn.onclick = planClose;
    var planLayer = $('planLayer');
    if (planLayer) planLayer.addEventListener('mousedown', function (e) { if (e.target === planLayer) planClose(); });
    var planTabsEl = $('planTabs');
    if (planTabsEl) {
      planTabsEl.addEventListener('click', function (e) {
        var t = e.target;
        if (!t || t.tagName !== 'BUTTON') return;
        var mode = t.getAttribute('data-mode');
        if (mode) planSetMode(mode);
      });
    }
    var genBtn = $('planGen');
    if (genBtn) genBtn.onclick = planGenerate;
    var exportBtn = $('planExport');
    if (exportBtn) exportBtn.onclick = planExport;
    var rotBtn = $('planRotate');
    if (rotBtn) rotBtn.onclick = function () {
      planState.rotate = (planState.rotate + 90) % 360;
      if (planState.data) planRender();
    };
    var gridBtn = $('planGridTgl');
    if (gridBtn) gridBtn.onclick = function () {
      planState.grid = !planState.grid;
      gridBtn.textContent = '网格：' + (planState.grid ? '开' : '关');
      if (planState.data) planRender();
    };
    var upSel = $('planUp');
    if (upSel) upSel.onchange = function () {
      planState.up = upSel.value;
      if (planState.open) planGenerate();
    };
    var bandSel = $('planBand');
    if (bandSel) bandSel.onchange = function () {
      planState.band = bandSel.value;
      if (planState.open) planGenerate();
    };
    var resSel = $('planRes');
    if (resSel) resSel.onchange = function () {
      planState.res = parseInt(resSel.value, 10) || 240;
      if (planState.open) planGenerate();
    };
    window.addEventListener('resize', function () {
      if (planState.open && planState.data) planRender();
    });

    /* ----- 户型图面板（2D 编辑 / 3D 白模 / 区域匹配） ----- */
    fpCanvasEl = $('fpCanvas');
    if (fpCanvasEl) fpBindEvents();
    var floorBtn = $('s3FloorBtn');
    if (floorBtn) floorBtn.onclick = fpOpen;
    var fpCloseBtn = $('fpClose');
    if (fpCloseBtn) fpCloseBtn.onclick = fpClose;
    var fpLayer = $('floorplanLayer');
    if (fpLayer) fpLayer.addEventListener('mousedown', function (e) { if (e.target === fpLayer) fpClose(); });
    var fpTabsEl = $('fpTabs');
    if (fpTabsEl) {
      fpTabsEl.addEventListener('click', function (e) {
        var t = e.target;
        if (!t || t.tagName !== 'BUTTON') return;
        var tab = t.getAttribute('data-fptab');
        if (tab) fpSetTab(tab);
      });
    }
    var fpListEl = $('fpList');
    if (fpListEl) fpListEl.onchange = function () {
      if (fpListEl.value) fpLoadOne(fpListEl.value); else fpNew();
    };
    var fpSaveBtn = $('fpSave');
    if (fpSaveBtn) fpSaveBtn.onclick = fpSave;
    var fpDelBtn = $('fpDelete');
    if (fpDelBtn) fpDelBtn.onclick = fpDelete;
    var fpImgBtn = $('fpImage');
    if (fpImgBtn) fpImgBtn.onchange = function () {
      var f = fpImgBtn.files && fpImgBtn.files[0];
      fpReadImage(f);
      fpImgBtn.value = '';
    };
    var fpCalibBtn = $('fpCalib');
    if (fpCalibBtn) fpCalibBtn.onclick = function () {
      fp.tool = 'calib';
      fp.calibPts = [];
      var toolSel = $('fpTool');
      if (toolSel) toolSel.value = 'select';
      fpStatus('请在底图上依次点击两个已知距离的点（如一面标准墙的两端），然后会自动按「标定实际长度」换算比例');
      fpRender();
    };
    var fpFitBtn = $('fpFit');
    if (fpFitBtn) fpFitBtn.onclick = function () { fpFitView(); fpRender(); };
    var fpToolSel = $('fpTool');
    if (fpToolSel) fpToolSel.onchange = function () {
      fp.tool = fpToolSel.value || 'select';
      fp.wallA = null; fp.draftRoom = null; fp.calibPts = [];
      fpRender();
    };
    var fpWallTSel = $('fpWallT');
    if (fpWallTSel) fpWallTSel.onchange = function () {
      fp.wallT = parseFloat(fpWallTSel.value) || 0.24;
    };
    var fpWallHIn = $('fpWallH');
    if (fpWallHIn) fpWallHIn.onchange = function () {
      fp.wallH = parseFloat(fpWallHIn.value) || 2.8;
      var d = fpEnsure();
      d.wall_height = fp.wallH;
    };
    var fpDelSelBtn = $('fpDelSel');
    if (fpDelSelBtn) fpDelSelBtn.onclick = fpDeleteSel;
    var fpClearBtn = $('fpClear');
    if (fpClearBtn) fpClearBtn.onclick = fpClearAll;
    var fpDxfIn = $('fpDxf');
    if (fpDxfIn) fpDxfIn.onchange = function () {
      var f = fpDxfIn.files && fpDxfIn.files[0];
      fpImportDXF(f);
      fpDxfIn.value = '';
    };
    var fpImportScanBtn = $('fpImportScan');
    if (fpImportScanBtn) fpImportScanBtn.onclick = fpImportScanRooms;
    var fpShow3dCb = $('fpShow3d');
    if (fpShow3dCb) fpShow3dCb.onchange = function () {
      fp.show3d = !!fpShow3dCb.checked;
      fpGeomDirty = true;
      dirty = true;
    };
    var fpmAutoBtn = $('fpmAuto');
    if (fpmAutoBtn) fpmAutoBtn.onclick = fpAutoAlign;
    var fpmResetBtn = $('fpmReset');
    if (fpmResetBtn) fpmResetBtn.onclick = fpMatchReset;
    var fpmRotIn = $('fpmRot');
    if (fpmRotIn) fpmRotIn.oninput = function () {
      fpSetMatchRot(parseFloat(fpmRotIn.value) || 0);
    };
    var fpmScaleIn = $('fpmScale');
    if (fpmScaleIn) fpmScaleIn.oninput = function () {
      fpSetMatchScale((parseFloat(fpmScaleIn.value) || 100) / 100);
    };
    var fpmSaveBtn = $('fpmSave');
    if (fpmSaveBtn) fpmSaveBtn.onclick = fpMatchSave;

    /* ----- 户型透明度 / 动态现场还原 / 语义界面指令轮询 ----- */
    var fpAlphaWallIn = $('fpAlphaWall');
    if (fpAlphaWallIn) fpAlphaWallIn.oninput = function () {
      fp.wallAlpha = Math.max(0.03, Math.min(1, (parseFloat(fpAlphaWallIn.value) || 62) / 100));
      fpGeomDirty = true; dirty = true;
    };
    var fpAlphaFloorIn = $('fpAlphaFloor');
    if (fpAlphaFloorIn) fpAlphaFloorIn.oninput = function () {
      fp.floorAlpha = Math.max(0.03, Math.min(1, (parseFloat(fpAlphaFloorIn.value) || 26) / 100));
      fpGeomDirty = true; dirty = true;
    };
    var dynBtn = $('s3DynBtn');
    if (dynBtn) dynBtn.onclick = function () {
      var p = $('s3DynPanel'); if (!p) return;
      hideToolPanels('s3DynPanel');
      p.classList.add('show');
      if (!dyn.script) dynLoadFromCase();
      var ta = $('s3DynScript');
      if (ta && !ta.value && dyn.script) ta.value = JSON.stringify(dyn.script);
    };
    var dynClose = $('s3DynClose');
    if (dynClose) dynClose.onclick = function () { var p = $('s3DynPanel'); if (p) p.classList.remove('show'); };
    var dynLoadBtn = $('s3DynLoad');
    if (dynLoadBtn) dynLoadBtn.onclick = function () {
      var ta = $('s3DynScript');
      var ok = dynSetScript((ta && ta.value) || '', false);
      if (!ok) status('脚本 JSON 解析失败，请检查格式', true);
    };
    var dynPlayBtn = $('s3DynPlay');
    if (dynPlayBtn) dynPlayBtn.onclick = function () {
      if (!dyn.script) {
        var ta = $('s3DynScript');
        if (!dynSetScript((ta && ta.value) || '', false)) { status('请先填写并载入推演脚本', true); return; }
      }
      dyn.playing = !dyn.playing;
      if (dyn.playing && dyn.t >= dyn.duration) dyn.t = 0;
      dyn.lastTs = 0;
      var st = $('s3DynState'); if (st) st.textContent = dyn.playing ? '播放中' : '已暂停';
      dirty = true;
    };
    var dynSaveBtn = $('s3DynSave');
    if (dynSaveBtn) dynSaveBtn.onclick = function () { dynSaveToCase(); };
    var dynClearBtn = $('s3DynClear');
    if (dynClearBtn) dynClearBtn.onclick = function () { dynClear(); var ta = $('s3DynScript'); if (ta) ta.value = ''; };
    var dynTimeIn = $('s3DynTime');
    if (dynTimeIn) dynTimeIn.oninput = function () {
      dyn.t = Math.max(0, Math.min(dyn.duration, parseFloat(dynTimeIn.value) || 0));
      dyn.lastTs = 0;
      dirty = true;
    };
    // 语义界面指令轮询（大模型调用 ui_scene_action 后由这里执行）
    uiPollStart();

    /* ----- 全屏与摄像头手势 ----- */
    var qualityBtn = $('s3Quality');
    if (qualityBtn) {
      qualityBtn.textContent = '画质：' + (TIERS[tier] || TIERS.high).name;
      qualityBtn.title = '画质档：高清(2x DPR+抗锯齿+SH1) → 标准(1.5x)) → 流畅(点云)';
      qualityBtn.onclick = function () { cycleTier(); };
    }
    var fullBtn = $('s3Full');
    if (fullBtn) fullBtn.onclick = function () { toggleSceneFull(); };
    var gBtn = $('s3Gesture');
    if (gBtn) gBtn.onclick = function () {
      var panel = $('s3GesturePanel');
      if (gesture.on) { gestureStop(); return; }
      if (panel) panel.classList.add('show');
      gestureStart();
    };
    var gToggle = $('s3GestureToggle');
    if (gToggle) gToggle.onclick = function () {
      if (gesture.on) gestureStop(); else gestureStart();
    };
    var gClose = $('s3GestureClose');
    if (gClose) gClose.onclick = function () { gestureStop(); };

    /* ----- 嫌疑人再现（投射到现场3D） ----- */
    var personaBtn = $('s3PersonaBtn');
    if (personaBtn) personaBtn.onclick = function () {
      var p = $('s3PersonaPanel'); if (!p) return;
      hideToolPanels('s3PersonaPanel');
      p.classList.add('show');
      personaStepsText();
      if (!persona.analysis && caseId) personaLoadFromCase();
    };
    var personaClose = $('s3PersonaClose');
    if (personaClose) personaClose.onclick = function () { var p = $('s3PersonaPanel'); if (p) p.classList.remove('show'); };
    var personaRef = $('s3PersonaRef');
    if (personaRef) personaRef.onchange = function () {
      var f = personaRef.files && personaRef.files[0];
      personaReadFile(f, function (url) { persona.refUrl = url; status('参考照已选择，可点击分析'); });
    };
    var personaAnalyze = $('s3PersonaAnalyze');
    if (personaAnalyze) personaAnalyze.onclick = function () {
      if (!persona.refUrl) { status('请先选择嫌疑人参考照片', true); return; }
      personaAnalyzeFromUrl(persona.refUrl);
    };
    var personaImg = $('s3PersonaImg');
    if (personaImg) personaImg.onchange = function () {
      var f = personaImg.files && personaImg.files[0];
      personaReadFile(f, function (url) { persona.personUrl = url; personaSetImage(url, true); });
    };
    var personaCamBtn = $('s3PersonaCam');
    if (personaCamBtn) personaCamBtn.onclick = function () { personaStartCam(); };
    var personaPlaceBtn = $('s3PersonaPlace');
    if (personaPlaceBtn) personaPlaceBtn.onclick = function () { personaPlaceCurrent(); };
    var personaRemove = $('s3PersonaRemove');
    if (personaRemove) personaRemove.onclick = function () { persona.placed = false; personaState('未放置'); dirty = true; };
    var personaSpeakBtn = $('s3PersonaSpeak');
    if (personaSpeakBtn) personaSpeakBtn.onclick = function () { personaSpeak(); };
    var personaSaveBtn = $('s3PersonaSave');
    if (personaSaveBtn) personaSaveBtn.onclick = function () { personaSave(); };
    function personaSlider(id, apply) {
      var el = $(id);
      if (!el) return;
      el.oninput = function () { apply(Number(el.value)); dirty = true; };
    }
    personaSlider('s3PersonaX', function (v) { persona.x = v / 40; });
    personaSlider('s3PersonaZ', function (v) { persona.z = v / 40; });
    personaSlider('s3PersonaScale', function (v) { persona.scale = v / 100; });

    /* ----- 环境还原 / 语音控制 ----- */
    var envBtn = $('s3EnvBtn');
    if (envBtn) envBtn.onclick = function () {
      var p = $('s3EnvPanel'); if (!p) return;
      hideToolPanels('s3EnvPanel');
      p.classList.add('show');
      var t = $('s3EnvTime'); if (t && !t.value) t.value = envNowLocal();
      envLoad();
      try { personaLoadFromCase(); } catch (e) {}
    };
    var envClose = $('s3EnvClose');
    if (envClose) envClose.onclick = function () { var p = $('s3EnvPanel'); if (p) p.classList.remove('show'); };
    var envApplyBtn = $('s3EnvApply');
    if (envApplyBtn) envApplyBtn.onclick = function () { envApply(false); };
    var envSaveBtn = $('s3EnvSave');
    if (envSaveBtn) envSaveBtn.onclick = function () { envSave(); };
    var envResetBtn = $('s3EnvReset');
    if (envResetBtn) envResetBtn.onclick = function () { envReset(); };

    var voiceBtn = $('s3VoiceBtn');
    if (voiceBtn) voiceBtn.onclick = function () {
      var p = $('s3VoicePanel'); if (!p) return;
      hideToolPanels('s3VoicePanel');
      p.classList.add('show');
      if (!voice.on) voiceStart();
    };
    var voiceClose = $('s3VoiceClose');
    if (voiceClose) voiceClose.onclick = function () { voiceStop(); var p = $('s3VoicePanel'); if (p) p.classList.remove('show'); };
    var voiceToggle = $('s3VoiceToggle');
    if (voiceToggle) voiceToggle.onclick = function () { if (voice.on) voiceStop(); else voiceStart(); };
    var voiceInput = $('s3VoiceInput');
    if (voiceInput) voiceInput.addEventListener('keydown', function (e) {
      if (e.key === 'Enter') { var v = voiceInput.value; voiceInput.value = ''; voiceAskText(v); }
    });

    document.addEventListener('keydown', function (e) {
      if (e.key === 'Escape' && measureDraft.length) {
        measureDraft = [];
        updateMeasureHint();
        dirty = true;
        status('已取消当前量测选点');
        return;
      }
      if (e.key === 'Escape' && fp.open) { fpClose(); return; }
      if (e.key === 'Escape' && planState.open) { planClose(); return; }
      if (e.key === 'Escape' && sceneFull) { toggleSceneFull(false); return; }
      if (e.key === 'Escape' && opened) close();
    });
  }

  if (typeof document !== 'undefined') {
    if (document.readyState === 'loading') {
      document.addEventListener('DOMContentLoaded', initPanel);
    } else {
      initPanel();
    }
  }
  // 自检出口：便于离线验证 PLY 解析（不影响正常 UI 使用）
  try {
    if (typeof window !== 'undefined') {
      window.__XZScene3D = {
        parsePLY: parsePLY, open: open, close: close,
        camera: { get: getCameraView, set: setCameraView },
        render: {
          tier: function () { return tier; },
          setTier: function (t) { return setTier(t); },
          cycleTier: cycleTier,
          state: function () {
            var tcfg = TIERS[tier] || TIERS.high;
            return {
              tier: tier, name: tcfg.name, quality: quality,
              aa: aaEnabled, dilate: aaEnabled ? tcfg.dilate : 0.5,
              sh: shEnabled, hasSH1: !!(model && model.gs && model.gs.hasSH1),
              shActive: !!(shEnabled && tcfg.sh && model && model.gs && model.gs.hasSH1),
              adaptiveRes: adaptiveRes, compare: compareMode,
              layers: { ann: layers.ann, dyn: layers.dyn, person: layers.person, fp: layers.fp },
              canvas: canvas ? [canvas.width, canvas.height] : null,
              client: canvas ? [canvas.clientWidth, canvas.clientHeight] : null,
              dpr: (canvas && canvas.clientWidth > 0) ? (canvas.width / canvas.clientWidth) : 0,
              points: model ? (model.gs ? model.gs.count : model.count) : 0,
              fps: perf.fps, drawMs: lastDrawMs,
              sortMs: (model && model.gs && model.gs.sortMs) || 0
            };
          },
          setAA: function (v) { aaEnabled = !!v; dirty = true; return aaEnabled; },
          setSH: function (v) { shEnabled = !!v; dirty = true; return shEnabled; },
          setAdaptive: function (v) { adaptiveRes = !!v; dirty = true; return adaptiveRes; },
          setCompare: function (v) { compareMode = !!v; dirty = true; return compareMode; },
          setLayer: function (k, v) { if (k in layers) { layers[k] = !!v; dirty = true; } return layers; },
          setLayers: function (o) { if (o) { for (var k in layers) { if (k in o) layers[k] = !!o[k]; } dirty = true; } return layers; }
        },
        /* 测试/自检：直接解析并渲染一段 PLY（base64）。用于 SH1 合成数据与离线回归验证。 */
        devLoadPLY: function (b64) {
          var bin = atob(String(b64 || '').replace(/\s+/g, ''));
          var bytes = new Uint8Array(bin.length);
          for (var i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
          var parsed = parsePLY(bytes);
          buildModel(parsed);
          return { count: model ? model.count : 0, gsCount: model && model.gs ? model.gs.count : 0, hasSH1: !!(model && model.gs && model.gs.hasSH1), sh1Len: parsed.sh1 ? parsed.sh1.length : 0 };
        },
        sampleIndices: sampleIndices, MAX_RENDER_POINTS: MAX_RENDER_POINTS,
        detectGaussian: detectGaussian,
        _gaussianIndices: gaussianIndices,
        _math: {
          mat4: mat4, mul: mul, perspective: perspective, translate: translate,
          rotX: rotX, rotY: rotY, ortho: ortho, topViewMatrix: topViewMatrix,
          transformMat4: transformMat4, cloudTransformMatrix: cloudTransformMatrix,
          planeToLocal: planeToLocal
        },
        measure: {
          state: function () {
            return {
              on: measureState.on, mode: measureState.mode, hidden: measureState.hidden,
              draft: measureDraft.slice(),
              items: measurements.map(function (m) {
                return {
                  id: m.id, type: m.type, points: m.points, value: m.value,
                  unit: m.unit, unitMeters: m.unitMeters, saved: !!m.saved, serverId: m.serverId || null,
                  uncertainty: m.uncertainty || null, repeatability: m.repeatability || null
                };
              })
            };
          },
          list: function () { return measurements.slice(); },
          distance: measureDistance,
          area: measurePolygonArea,
          angleDeg: measureAngleDeg,
          height: measureHeightDiff,
          bboxVolume: measureBBoxVolume,
          pick: pickNearestPoint,
          project: projectToScreen,
          pickScene: pickScenePoint,
          computeValue: computeMeasuredValue,
          format: formatMeasureValue,
          setMode: setMeasureMode,
          setActive: setMeasureActive,
          complete: completeMeasureDraft,
          remove: deleteMeasurement,
          clear: clearMeasurements,
          uncertainty: estimateMeasurementUncertainty,
          repeatability: measureRepeatability,
          pointSpacing: estimatePointSpacing,
          modelSpacing: currentModelSpacing,
          scaleInfo: getScaleInfo,
          formatUncertainty: formatUncertaintyShort,
          confidenceLabel: confidenceLabel,
          metricInfo: updateMetricInfo,
          repeatabilityCheck: runRepeatabilityCheck
        },
        align: {
          addModel: addExtraModelById,
          setTransform: setExtraTransform,
          autoAlign: autoAlignExtra,
          save: saveAlign,
          loadSaved: loadSavedAlign,
          remove: removeExtraModel,
          state: function () {
            return extraModels.map(function (ex, i) {
              return {
                index: i, id: ex.id, modelId: ex.modelId, name: ex.name,
                count: ex.cloud ? ex.cloud.count : 0,
                transform: { x: ex.transform.x, y: ex.transform.y, z: ex.transform.z, yaw: ex.transform.yaw, scale: ex.transform.scale },
                baseScale: ex.baseScale, matrix: ex.matrix
              };
            });
          },
          _pca: pcaYawFromPoints,
          _pcaAlign: pcaAlignParams
        },
        section: {
          state: function () {
            return { on: sectionState.on, axis: sectionState.axis, pos: sectionState.pos, flip: sectionState.flip };
          },
          plane: currentSectionPlane,
          transformLocal: planeToLocal,
          set: function (o) {
            if (!o) return null;
            if (o.on !== undefined) sectionState.on = !!o.on;
            if (o.axis !== undefined) {
              var ax = parseInt(o.axis, 10);
              if (ax >= 0 && ax <= 2) sectionState.axis = ax;
            }
            if (o.pos !== undefined && isFinite(Number(o.pos))) sectionState.pos = Number(o.pos);
            if (o.flip !== undefined) sectionState.flip = !!o.flip;
            if (typeof syncSectionUI === 'function') syncSectionUI();
            dirty = true;
            return { on: sectionState.on, axis: sectionState.axis, pos: sectionState.pos, flip: sectionState.flip };
          }
        },
        view: { exportPNG: exportViewPNG, orthoTop: exportOrthoTopPNG },
        poi: {
          sync: syncMeasurementsFromAnnotations,
          info: function () {
            var idx = selectedAnn >= 0 ? selectedAnn : poiPick;
            return (idx >= 0 && idx < annotations.length) ? annotations[idx] : null;
          },
          filter: function (k) { annFilterKind = String(k || ''); renderAnnList(); return annFilterKind; }
        },
        plan: { compute: planCompute, dilate: planDilate, rooms: planRooms, open: planOpen, close: planClose },
        semantic: {
          uiDo: uiDo, poll: uiPoll, context: uiContextSnapshot, chat: semanticChat,
          hint: uiHintShow, assist: assistPush,
          dyn: {
            set: dynSetScript, stop: dynStop, clear: dynClear, save: dynSaveToCase, load: dynLoadFromCase,
            state: function () { return { playing: dyn.playing, t: dyn.t, duration: dyn.duration, actors: dyn.script ? dyn.script.actors.length : 0, events: dyn.script ? dyn.script.events.length : 0 }; }
          }
        },
        portrait: {
          set: portraitSetSketch,
          clear: portraitClear,
          state: portraitState,
          mapPosition: portraitMapPos
        },
        floorplan: {
          open: fpOpen, close: fpClose, setTab: fpSetTab,
          state: function () {
            var d = fpEnsure();
            return {
              open: fp.open, tab: fp.tab, curId: fp.curId, name: fp.name,
              walls: d.walls.length, rooms: d.rooms.length,
              match: { tx: fp.match.tx, tz: fp.match.tz, rot: fp.match.rot, scale: fp.match.scale },
              show3d: fp.show3d, hasImage: !!d.base_image
            };
          },
          data: function () { return fpEnsure(); },
          setData: function (data) { fp.data = fpDataNormalize(data); fpGeomDirty = true; dirty = true; fpDataChanged(); },
          addWall: fpAddWall, addRoom: fpAddRoomRect,
          autoAlign: fpAutoAlign, save: fpSave, loadOne: fpLoadOne, saveMatch: fpMatchSave,
          matchRender: fpMatchRender, render: fpRender,
          setMatch: function (m) { if (m) { fp.match = m; fpMatchChanged(); } return fp.match; },
          _parseDXF: fpParseDXF, _triangulate: fpTriangulate,
          _toModel: fp2ModelXZ, _fromModel: fpModelToFp, _inPoly: fpPointInPoly
        },
        fullscreen: toggleSceneFull,
        gesture: { start: gestureStart, stop: gestureStop, selfTest: gestureSelfTest, classify: classifyHand, actions: GESTURE_CMDS },
        persona: {
          placeUrl: function (url, autoPlace) { personaSetImage(url, autoPlace !== false); },
          analyzeUrl: function (url) { personaAnalyzeFromUrl(url); },
          remove: function () { persona.placed = false; dirty = true; },
          state: function () { return { placed: persona.placed, x: persona.x, z: persona.z, scale: persona.scale, clothing: persona.clothing, steps: persona.steps, primary: persona.primary }; }
        },
        innov: {
          state: function () {
            return {
              caseId: caseId, hasModel: !!model,
              portrait: portraitState(),
              dims: model ? { x: model.dims.x, y: model.dims.y, z: model.dims.z } : null,
              yaw: yaw, pitch: pitch, dist: dist, panX: panX, panY: panY,
              selectedAnn: selectedAnn, annCount: annotations.length,
              modelId: mainModelId,
              dyn: {
                has: !!dyn.script, playing: dyn.playing, t: dyn.t, duration: dyn.duration,
                script: dyn.script
              }
            };
          },
          modelId: function () { return mainModelId; },
          annotations: function () { return annotations; },
          reloadAnnotations: loadAnnotations,
          selectAnnotation: function (i) {
            i = parseInt(i, 10);
            if (i >= 0 && i < annotations.length) {
              selectedAnn = i; poiPick = i;
              renderAnnList(); updatePoiInfo(); dirty = true;
            }
            return selectedAnn;
          },
          clearSelection: function () {
            selectedAnn = -1; poiPick = -1;
            renderAnnList(); updatePoiInfo(); dirty = true;
          },
          flyToNorm: innovFlyToNorm,
          flyToAnnotation: function (i, opts) {
            var a = annotations[parseInt(i, 10)];
            return a ? innovFlyToNorm(a.x, a.y, a.z, opts) : null;
          },
          projectNorm: innovProjectNorm,
          annToModel: annToModel,
          pickScenePoint: pickScenePoint,
          sceneToAnnNorm: sceneToAnnNorm,
          pickAnnotationAt: pickPoiAt,
          openCase: innovOpenCase
        },
        debug: function () {
          return (model && model.gs)
            ? { count: model.gs.count, sortMs: model.gs.sortMs || 0, drawMs: lastDrawMs, frames: drawFrames, canvas: canvas ? [canvas.width, canvas.height] : null, cam: [yaw, pitch, dist, panX, panY] }
            : { count: model ? model.count : 0, sortMs: 0 };
        }
      };
    }
  } catch (e) {}
})();
