/* 创新功能②：3D 现场 <-> 卷宗证据 双向时空锚定（空间证据链）
 * 原生 JS，无外部依赖；只向 #scene3dLayer / 卷宗证据详情注入 DOM，不改动已有布局文件。
 * 导出：window.XzInnovAnchor = { attachEvidenceDetail, openForEvidence, refresh, state, runSelfTest }
 */
(function () {
  'use strict';
  if (window.XzInnovAnchor && window.XzInnovAnchor.__innoAnchor) return;

  var VERSION = '1.0.0';
  var ST = {
    styleDone: false,
    layerEl: null,
    viewEl: null,
    toggleBtn: null,
    panelEl: null,
    listEl: null,
    selEl: null,
    statusEl: null,
    pickBtn: null,
    cancelBtn: null,
    cardEl: null,
    hlEl: null,
    hlTag: null,
    hlWrap: null,
    canvas: null,
    listCountEl: null,
    countEl: null,
    bound: false,
    caseId: '',
    anchors: [],
    evList: [],
    evMap: {},
    pending: null,
    placementMode: false,
    placing: false,
    highlight: null,
    activeEvidenceId: '',
    cardEvidenceId: '',
    cardContext: null,
    listSig: '',
    lastPanelRefresh: 0,
    rafStarted: false,
    ptrDown: null,
    evReqSeq: 0,
    observer: null
  };

  /* ---------------- 通用工具 ---------------- */
  function errMsg(e) {
    if (!e) return '未知错误';
    if (typeof e === 'string') return e;
    return String(e.message || e.err || e);
  }
  function sleep(ms) { return new Promise(function (r) { setTimeout(r, ms); }); }
  function clamp01(v) { v = Number(v); if (!isFinite(v)) return 0.5; return v < 0 ? 0 : (v > 1 ? 1 : v); }
  function fmtPct(v) { v = Number(v); if (!isFinite(v)) return '—'; return (Math.max(0, Math.min(1, v)) * 100).toFixed(1) + '%'; }
  function fmtConf(v) { v = Number(v); if (!isFinite(v)) return '—'; return Math.round(Math.max(0, Math.min(1, v)) * 100) + '%'; }
  function coordText(x, y, z) { return 'X ' + fmtPct(x) + ' · Z ' + fmtPct(z) + ' · 高度 ' + fmtPct(y); }
  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined && text !== null) e.textContent = String(text);
    return e;
  }
  function clearEl(e) { if (!e) return; while (e.firstChild) e.removeChild(e.firstChild); }
  function clipText(s, n) {
    s = String(s == null ? '' : s).replace(/\s+/g, ' ').trim();
    return s.length > n ? (s.slice(0, n) + '…') : s;
  }
  function toastMsg(msg) {
    if (!msg) return;
    try { if (typeof window.toast === 'function') { window.toast(msg); return; } } catch (e) {}
    try {
      var t = el('div', 'inno-toast', msg);
      document.body.appendChild(t);
      setTimeout(function () { if (t.parentNode) t.parentNode.removeChild(t); }, 2600);
    } catch (e2) {}
  }
  function lower(v) { return String(v == null ? '' : v).toLowerCase(); }
  function isPlacedAnn(a) {
    if (!a) return false;
    var x = Number(a.x), y = Number(a.y), z = Number(a.z);
    if (!isFinite(x) || !isFinite(y) || !isFinite(z)) return false;
    if (x < 0 || y < 0 || z < 0) return false;
    if (lower(a.status) === 'unplaced') return false;
    return true;
  }
  function isPlacedEvidenceAnn(a) {
    return !!(a && a.evidence_id && isPlacedAnn(a));
  }
  function kindLabel(k) {
    var map = {
      evidence: '证物', footprint: '足迹/痕迹', tool: '凶器工具', body: '尸体', camera: '摄像头/设备',
      trace: '痕迹', vehicle: '车辆', weapon: '凶器', document: '文书', photo: '照片', video: '视频',
      audio: '音频', witness: '证人', measurement: '量测', trajectory: '轨迹', sensor: '传感器',
      reconstruction: '重建', voiceprint: '声纹', fingerprint: '指纹', dna: 'DNA', blood: '血迹',
      drug: '毒品', money: '资金', phone: '手机', computer: '电脑', other: '其他'
    };
    return map[lower(k)] || String(k || '证物');
  }
  function evTypeLabel(t) {
    var map = { physical: '实物', biological: '生物检材', trace: '痕迹', digital: '电子数据', document: '文书', weapon: '凶器工具', photo: '照片', video: '视频', audio: '音频', other: '其他' };
    return map[lower(t)] || String(t || '—');
  }
  function statusLabel(s) {
    var map = { DISCOVERED: '发现', EXTRACTED: '提取', SEALED: '封存', SUBMITTED: '送检', TESTED: '鉴定', NOTIFIED: '告知', TRANSFERRED: '移送', ARCHIVED: '归档', REJECTED: '驳回' };
    return map[String(s || '').toUpperCase()] || String(s || '—');
  }
  function inferKindLocal(ev) {
    var t = ((ev && ev.type) || '') + ' ' + ((ev && ev.code) || '') + ' ' + ((ev && ev.description) || '');
    var rules = [
      [/血迹|血痕|血/, 'blood'], [/足迹|脚印|鞋印/, 'footprint'], [/指纹/, 'fingerprint'],
      [/凶器|水果刀|刀具|刀|枪械|弹壳/, 'weapon'], [/工具/, 'tool'], [/尸体|遗体/, 'body'],
      [/监控|摄像|摄像头/, 'camera'], [/车辆|汽车/, 'vehicle'], [/照片|图片/, 'photo'],
      [/视频|录像/, 'video'], [/音频|录音/, 'audio'], [/手机|电话/, 'phone'],
      [/电脑|计算机/, 'computer'], [/毒品|毒物/, 'drug'], [/资金|钱款/, 'money'],
      [/三维|点云|3DGS|重建/i, 'reconstruction'], [/痕迹/, 'trace'], [/文书|文档/, 'document']
    ];
    for (var i = 0; i < rules.length; i++) if (rules[i][0].test(t)) return rules[i][1];
    return 'evidence';
  }
  function buildLabelFromEvidence(ev) {
    if (!ev) return '物证';
    var code = String(ev.code || '').trim();
    var desc = clipText(ev.description || '', 24);
    if (code && desc) return code + ' ' + desc;
    if (code) return code;
    if (desc) return desc;
    return '物证 ' + String(ev.id || '');
  }

  /* ---------------- 桥接与 3D 桥 ---------------- */
  function getInnov() {
    try {
      if (window.__XZScene3D && window.__XZScene3D.innov) return window.__XZScene3D.innov;
    } catch (e) {}
    return null;
  }
  function bridgeAction(name, args) {
    return new Promise(function (resolve) {
      try {
        if (typeof bridge === 'undefined' || !bridge || typeof bridge.call !== 'function') {
          resolve({ ok: false, message: '消息桥不可用（请通过犀照桌面端运行）' });
          return;
        }
        Promise.resolve(bridge.call('action', name, JSON.stringify(args || {}))).then(function (raw) {
          if (raw && typeof raw === 'object') { resolve(raw); return; }
          if (typeof raw !== 'string' || !raw.trim()) { resolve({ ok: false, message: '后端未返回内容' }); return; }
          var s = raw.trim(), d = null;
          try { d = JSON.parse(s); }
          catch (e) {
            resolve({ ok: false, message: /^ERR/i.test(s) ? s.replace(/^ERR[:\s：]*/i, '') : ('后端返回无法解析：' + s.slice(0, 120)) });
            return;
          }
          resolve(d && typeof d === 'object' ? d : { ok: false, message: '后端返回格式异常' });
        }, function (err) {
          resolve({ ok: false, message: '调用失败：' + errMsg(err) });
        });
      } catch (e) {
        resolve({ ok: false, message: '调用失败：' + errMsg(e) });
      }
    });
  }
  async function waitForLayer(timeoutMs) {
    var t0 = Date.now(), lim = timeoutMs || 3000;
    while (Date.now() - t0 < lim) {
      if (document.getElementById('scene3dLayer') && document.getElementById('s3Canvas')) return true;
      await sleep(100);
    }
    return !!(document.getElementById('scene3dLayer') && document.getElementById('s3Canvas'));
  }
  async function waitForSceneReady(caseId, timeoutMs) {
    var t0 = Date.now(), lim = timeoutMs || 6500;
    while (Date.now() - t0 < lim) {
      var inn = getInnov();
      if (inn && typeof inn.state === 'function') {
        var s = inn.state() || {};
        if (String(s.caseId || '') === String(caseId || '') && s.hasModel) return true;
      }
      await sleep(120);
    }
    return false;
  }
  async function openCaseAndWait(caseId) {
    var inn = getInnov();
    if (!inn || typeof inn.openCase !== 'function') throw new Error('3D 现场模块尚未加载，请稍后重试');
    var before = {};
    try { before = inn.state ? (inn.state() || {}) : {}; } catch (e) { before = {}; }
    var already = String(before.caseId || '') === String(caseId) && !!before.hasModel;
    try { inn.openCase(caseId); } catch (e) { throw new Error('打开 3D 现场失败：' + errMsg(e)); }
    if (already) { await sleep(120); return { inn: inn, ready: true }; }
    var ready = await waitForSceneReady(caseId, 6500);
    return { inn: inn, ready: !!ready };
  }
  function findAnnIndex(inn, evidenceId, anchorId) {
    try {
      var anns = (inn && typeof inn.annotations === 'function') ? (inn.annotations() || []) : [];
      var i;
      if (anchorId) {
        for (i = 0; i < anns.length; i++) if (String(anns[i].id || '') === String(anchorId)) return i;
      }
      for (i = 0; i < anns.length; i++) {
        if (isPlacedEvidenceAnn(anns[i]) && String(anns[i].evidence_id) === String(evidenceId || '')) return i;
      }
      if (anchorId) {
        for (i = 0; i < anns.length; i++) if (String(anns[i].id || '') === String(anchorId)) return i;
      }
    } catch (e) {}
    return -1;
  }
  async function refreshAnnotationsAndWait(anchorId, evidenceId, timeoutMs) {
    var inn = getInnov();
    if (!inn) return -1;
    try { if (typeof inn.reloadAnnotations === 'function') inn.reloadAnnotations(); } catch (e) {}
    var t0 = Date.now(), lim = timeoutMs || 3000;
    while (Date.now() - t0 < lim) {
      var idx = findAnnIndex(inn, evidenceId, anchorId);
      if (idx >= 0) return idx;
      await sleep(120);
    }
    return findAnnIndex(inn, evidenceId, anchorId);
  }
  function selectAndFly(index, opts) {
    var inn = getInnov();
    if (!inn || index < 0) return false;
    try {
      var anns = (typeof inn.annotations === 'function') ? (inn.annotations() || []) : [];
      if (index >= anns.length) return false;
      if (typeof inn.selectAnnotation === 'function') inn.selectAnnotation(index);
      if (typeof inn.flyToAnnotation === 'function') inn.flyToAnnotation(index, { ms: (opts && opts.ms) || 650 });
      return true;
    } catch (e) { return false; }
  }

  /* ---------------- 样式注入 ---------------- */
  function injectStyle() {
    if (ST.styleDone && document.getElementById('inno-anchor-style')) return;
    var style = document.getElementById('inno-anchor-style');
    if (!style) {
      style = document.createElement('style');
      style.id = 'inno-anchor-style';
      (document.head || document.documentElement).appendChild(style);
    }
    style.textContent = `
.inno-hidden{display:none !important}
.inno-anchor-card .inno-head{display:flex;align-items:center;justify-content:space-between;gap:8px;margin-bottom:6px}
.inno-anchor-card .inno-title{margin-bottom:0;font-size:11.5px;color:#5b6fd8;font-weight:700;letter-spacing:.4px}
.inno-badge{font-size:10px;color:#4a53c0;background:rgba(124,92,255,.1);border:1px solid rgba(124,92,255,.28);border-radius:999px;padding:2px 8px;white-space:nowrap}
.inno-desc{font-size:11px;color:#67738b;line-height:1.65;margin-bottom:9px}
.inno-actions{display:flex;flex-wrap:wrap;gap:8px;align-items:center}
.inno-actions .act{height:32px;padding:0 12px;border-radius:9px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#33405c;font-size:12px;font-family:inherit;cursor:pointer;transition:.15s}
.inno-actions .act:hover{border-color:rgba(124,92,255,.42);color:#4a53c0;background:rgba(124,92,255,.05)}
.inno-actions .inno-btn-primary{border:0;color:#fff;font-weight:600;background:linear-gradient(120deg,#7c5cff,#42c6ff 62%,#ff7fb2);box-shadow:0 8px 18px rgba(100,120,255,.22)}
.inno-actions .inno-btn-primary:hover{filter:brightness(1.06);color:#fff}
.inno-actions .act:disabled{opacity:.55;cursor:default;filter:none}
.inno-status{font-size:11px;color:#67738b;margin-top:8px;min-height:16px;line-height:1.55;white-space:pre-wrap}
.inno-status.err{color:#a32857}
.inno-anchor-info{margin-top:7px;font-size:11px;line-height:1.6;color:#33405c;background:rgba(124,92,255,.055);border:1px solid rgba(124,92,255,.16);border-radius:9px;padding:7px 9px;white-space:pre-wrap}
.inno-anchor-info:empty{display:none}
.inno-anchor-info b{color:#4a53c0}
.inno-cands{margin-top:9px;display:flex;flex-direction:column;gap:7px}
.inno-cands:empty{display:none}
.inno-cand-head{font-size:11px;color:#4a53c0;font-weight:600;display:flex;align-items:center;justify-content:space-between;gap:8px;flex-wrap:wrap}
.inno-cand-note{font-size:10px;color:#8b96ab;font-weight:400}
.inno-cand{border:1px solid rgba(23,38,74,.1);background:#fff;border-radius:10px;padding:8px 9px;display:flex;flex-direction:column;gap:4px;box-shadow:0 3px 10px rgba(60,80,140,.05)}
.inno-cand-top{display:flex;align-items:center;gap:6px;flex-wrap:wrap}
.inno-cand-coord{font-size:11px;font-weight:600;color:#1b2436}
.inno-cand-src{font-size:9.5px;padding:1px 6px;border-radius:999px;background:rgba(66,198,255,.12);color:#2a7fb0;border:1px solid rgba(66,198,255,.28)}
.inno-cand-src.ai{background:rgba(124,92,255,.12);color:#5a45c7;border-color:rgba(124,92,255,.3)}
.inno-cand-conf{font-size:10.5px;color:#4a53c0;margin-left:auto;white-space:nowrap}
.inno-cand-reason{font-size:10.5px;color:#67738b;line-height:1.55;white-space:pre-wrap}
.inno-cand-btn{align-self:flex-start;height:27px;padding:0 11px;border-radius:8px;border:0;background:linear-gradient(120deg,#7c5cff,#42c6ff);color:#fff;font-size:11px;font-weight:600;font-family:inherit;cursor:pointer}
.inno-cand-btn:hover{filter:brightness(1.07)}
.inno-cand-btn:disabled{opacity:.55;cursor:default;filter:none}
.inno-anchor-card.inno-active{border-color:rgba(124,92,255,.45);box-shadow:0 0 0 3px rgba(124,92,255,.1)}
.inno-toast{position:fixed;left:50%;bottom:34px;transform:translateX(-50%);z-index:9999;background:rgba(16,22,38,.92);color:#fff;font-size:12px;padding:9px 16px;border-radius:12px;border:1px solid rgba(124,92,255,.5);box-shadow:0 12px 30px rgba(10,20,50,.35);max-width:76vw;line-height:1.5}
/* ==== 3D 现场内悬浮层 ==== */
.inno-layer{position:absolute;inset:0;z-index:9;pointer-events:none;overflow:hidden;font-family:"Microsoft YaHei","PingFang SC",system-ui,sans-serif;color:#e6ecf8}
.inno-layer button,.inno-layer select{font-family:inherit}
.inno-toggle{position:absolute;right:10px;top:10px;pointer-events:auto;height:30px;padding:0 12px;border-radius:999px;border:1px solid rgba(124,92,255,.55);background:rgba(16,22,38,.86);color:#e9edff;font-size:11.5px;font-weight:600;cursor:pointer;box-shadow:0 8px 22px rgba(8,14,32,.35);backdrop-filter:blur(6px);display:flex;align-items:center;gap:6px;transition:.15s}
.inno-toggle:hover{background:rgba(30,36,66,.92);border-color:rgba(124,92,255,.85)}
.inno-toggle.on{background:linear-gradient(120deg,rgba(124,92,255,.92),rgba(66,198,255,.86));border-color:transparent;color:#fff}
.inno-toggle .dot{width:7px;height:7px;border-radius:50%;background:#42c6ff;box-shadow:0 0 8px rgba(66,198,255,.9);flex:none}
.inno-panel{position:absolute;right:10px;top:46px;width:304px;max-width:calc(100% - 20px);max-height:calc(100% - 58px);display:none;flex-direction:column;pointer-events:auto;border-radius:14px;background:rgba(16,22,38,.9);border:1px solid rgba(124,92,255,.4);box-shadow:0 18px 42px rgba(8,14,32,.42);backdrop-filter:blur(10px);overflow:hidden}
.inno-panel.show{display:flex}
.inno-panel-head{display:flex;align-items:center;gap:8px;padding:9px 11px;border-bottom:1px solid rgba(255,255,255,.09);background:linear-gradient(120deg,rgba(124,92,255,.2),rgba(66,198,255,.08));flex:none}
.inno-panel-head b{font-size:12px;font-weight:600;color:#fff;white-space:nowrap}
.inno-panel-head span{flex:1;font-size:10px;color:#9fb0cc;text-align:right;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.inno-panel-head button{background:transparent;border:0;color:#9fb0cc;font-size:11px;cursor:pointer;padding:2px 4px;border-radius:6px}
.inno-panel-head button:hover{color:#fff;background:rgba(255,255,255,.08)}
.inno-panel-body{padding:9px 10px 10px;display:flex;flex-direction:column;gap:7px;overflow:auto;min-height:0}
.inno-row{display:flex;gap:6px;align-items:center}
.inno-row select{flex:1;min-width:0;height:28px;border-radius:8px;border:1px solid rgba(255,255,255,.16);background:rgba(255,255,255,.08);color:#e6ecf8;font-size:11px;padding:0 7px;outline:none}
.inno-row select option{background:#141a2c;color:#e6ecf8}
.inno-mini{height:28px;padding:0 9px;border-radius:8px;border:1px solid rgba(255,255,255,.16);background:rgba(255,255,255,.08);color:#dbe5f5;font-size:10.5px;cursor:pointer;white-space:nowrap}
.inno-mini:hover{border-color:rgba(124,92,255,.6);color:#fff}
.inno-actions-row{display:flex;gap:6px}
.inno-pickbtn{flex:1;height:29px;border-radius:8px;border:1px solid rgba(255,255,255,.16);background:rgba(255,255,255,.09);color:#e6ecf8;font-size:11px;font-weight:600;cursor:pointer;transition:.15s;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.inno-pickbtn:hover{border-color:rgba(124,92,255,.65);color:#fff}
.inno-pickbtn.active{background:linear-gradient(120deg,#ff5da2,#7c5cff);border-color:transparent;color:#fff;box-shadow:0 0 16px rgba(255,93,162,.35)}
.inno-pickbtn:disabled{opacity:.55;cursor:default}
.inno-panel-status{font-size:10.5px;color:#9fb0cc;line-height:1.55;min-height:14px;white-space:pre-wrap}
.inno-panel-status.err{color:#ff9fbe}
.inno-panel-status.ok{color:#8fe3c0}
.inno-sec-title{display:flex;justify-content:space-between;align-items:center;font-size:10.5px;color:#c7d3e6;font-weight:600;margin-top:2px}
.inno-sec-title span{font-size:9.5px;color:#7d8aa3;font-weight:400}
.inno-anchor-list{display:flex;flex-direction:column;gap:5px;max-height:230px;overflow:auto}
.inno-ann-item{display:flex;align-items:center;gap:7px;width:100%;text-align:left;border:1px solid rgba(255,255,255,.11);background:rgba(255,255,255,.06);color:#e6ecf8;border-radius:9px;padding:6px 8px;cursor:pointer;transition:.15s;font-family:inherit}
.inno-ann-item:hover{border-color:rgba(124,92,255,.65);background:rgba(124,92,255,.14)}
.inno-ann-item.active{border-color:rgba(255,93,162,.75);background:rgba(255,93,162,.13);box-shadow:0 0 14px rgba(255,93,162,.18)}
.inno-ann-dot{width:8px;height:8px;border-radius:50%;flex:none;background:#ff5da2;box-shadow:0 0 8px rgba(255,93,162,.8)}
.inno-ann-main{display:flex;flex-direction:column;gap:1px;min-width:0;flex:1}
.inno-ann-main b{font-size:11px;font-weight:600;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.inno-ann-main small{font-size:9.5px;color:#9fb0cc;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.inno-ann-arrow{font-size:9.5px;color:#8ea2ff;flex:none}
.inno-empty{font-size:10.5px;color:#8b98b3;line-height:1.65;padding:7px 2px;white-space:pre-wrap}
/* 场景内证据卡 */
.inno-card{position:absolute;left:12px;top:46px;width:296px;max-width:calc(100% - 24px);max-height:calc(100% - 64px);overflow:auto;pointer-events:auto;border-radius:14px;background:rgba(16,22,38,.92);border:1px solid rgba(124,92,255,.45);box-shadow:0 18px 44px rgba(8,14,32,.45);backdrop-filter:blur(10px);padding:10px 11px;display:flex;flex-direction:column;gap:7px}
.inno-card.inno-hidden{display:none}
.inno-card-head{display:flex;align-items:center;gap:8px}
.inno-card-head b{flex:1;font-size:12.5px;color:#fff;font-weight:600;line-height:1.4;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.inno-card-head button{background:transparent;border:0;color:#9fb0cc;font-size:15px;line-height:1;cursor:pointer;padding:2px 4px;border-radius:6px}
.inno-card-head button:hover{color:#fff;background:rgba(255,255,255,.08)}
.inno-card-sub{font-size:10px;color:#9fb0cc;line-height:1.5}
.inno-card-desc{font-size:11px;color:#dbe5f5;line-height:1.6;white-space:pre-wrap}
.inno-card-coord{font-size:10.5px;color:#8fe3c0;background:rgba(66,198,255,.09);border:1px solid rgba(66,198,255,.22);border-radius:8px;padding:5px 8px;line-height:1.5}
.inno-card-coord.warn{color:#ffd28f;background:rgba(255,178,66,.08);border-color:rgba(255,178,66,.25)}
.inno-card-sec{font-size:10.5px;color:#c7d3e6;line-height:1.6;border-top:1px solid rgba(255,255,255,.08);padding-top:6px}
.inno-card-sec b{color:#e9edff;font-weight:600}
.inno-card-sec ul{margin:3px 0 0;padding-left:15px}
.inno-card-sec li{margin:1px 0;color:#c7d3e6;word-break:break-all}
.inno-card-sec .dim{color:#7d8aa3}
.inno-card-actions{display:flex;gap:6px}
.inno-card-actions button{flex:1;height:29px;border-radius:8px;border:1px solid rgba(255,255,255,.16);background:rgba(255,255,255,.09);color:#e9edff;font-size:11px;font-weight:600;cursor:pointer}
.inno-card-actions button:hover{border-color:rgba(124,92,255,.65);color:#fff}
.inno-card-actions button.primary{background:linear-gradient(120deg,#7c5cff,#42c6ff 62%,#ff7fb2);border:0;color:#fff}
.inno-card .inno-cand{background:rgba(255,255,255,.07);border-color:rgba(255,255,255,.12);box-shadow:none}
.inno-card .inno-cand-coord{color:#fff}
.inno-card .inno-cand-reason{color:#b7c4da}
.inno-card .inno-cand-conf{color:#aeb8ff}
/* 高亮环 */
.inno-halo-wrap{position:absolute;left:0;top:0;width:0;height:0;pointer-events:none;display:none;z-index:5}
.inno-halo-wrap.show{display:block}
.inno-halo{position:absolute;left:-21px;top:-21px;width:42px;height:42px;border-radius:50%;border:2px solid #ff5da2;box-shadow:0 0 18px rgba(255,93,162,.85),inset 0 0 12px rgba(124,92,255,.5);animation:innoPulse 1.5s ease-in-out infinite}
.inno-halo.ring2{left:-27px;top:-27px;width:54px;height:54px;border-color:rgba(124,92,255,.75);box-shadow:0 0 18px rgba(124,92,255,.55);animation-delay:.45s}
.inno-halo::after{content:"";position:absolute;left:50%;top:50%;width:8px;height:8px;margin:-4px 0 0 -4px;border-radius:50%;background:#fff;box-shadow:0 0 10px #fff}
.inno-halo-tag{position:absolute;left:0;top:-52px;transform:translateX(-50%);max-width:230px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;background:rgba(16,22,38,.9);color:#fff;border:1px solid rgba(255,93,162,.65);border-radius:999px;padding:3px 10px;font-size:10.5px;line-height:1.4;box-shadow:0 8px 20px rgba(8,14,32,.4)}
.inno-halo-wrap.below .inno-halo-tag{top:30px;border-color:rgba(124,92,255,.65)}
@keyframes innoPulse{0%,100%{transform:scale(.88);opacity:.72}50%{transform:scale(1.16);opacity:1}}
@media (max-width:980px){
  .inno-panel{width:272px}
  .inno-card{width:264px}
}
`;
    ST.styleDone = true;
  }

  /* ---------------- 面板状态 / 定位辅助 ---------------- */
  function setPanelStatus(text, kind) {
    if (!ST.statusEl) return;
    ST.statusEl.textContent = text || '';
    ST.statusEl.className = 'inno-panel-status' + (kind === true || kind === 'err' ? ' err' : (kind === 'ok' ? ' ok' : ''));
  }
  function openPanel() {
    if (ST.panelEl) ST.panelEl.classList.add('show');
    if (ST.toggleBtn) ST.toggleBtn.classList.add('on');
    refreshCurrentCasePanel();
  }
  function closePanel() {
    if (ST.panelEl) ST.panelEl.classList.remove('show');
    if (ST.toggleBtn) ST.toggleBtn.classList.remove('on');
  }
  function updateActiveList() {
    if (!ST.listEl) return;
    var nodes = ST.listEl.querySelectorAll('.inno-ann-item');
    for (var i = 0; i < nodes.length; i++) {
      var id = nodes[i].getAttribute('data-evidence-id') || '';
      nodes[i].classList.toggle('active', !!ST.activeEvidenceId && id === String(ST.activeEvidenceId));
    }
  }
  function setActiveEvidence(id) {
    ST.activeEvidenceId = id ? String(id) : '';
    updateActiveList();
  }
  function updatePickUi() {
    if (ST.pickBtn) {
      ST.pickBtn.classList.toggle('active', ST.placementMode);
      ST.pickBtn.disabled = !!ST.placing;
      ST.pickBtn.textContent = ST.placementMode ? '落位模式：请在画面轻点' : '点选画面落位';
    }
    if (ST.cancelBtn) ST.cancelBtn.classList.toggle('inno-hidden', !ST.placementMode);
    if (ST.canvas) {
      try { ST.canvas.style.cursor = ST.placementMode ? 'crosshair' : ''; } catch (e) {}
    }
  }
  function exitPlacementMode(silent) {
    if (!ST.placementMode) { updatePickUi(); return; }
    ST.placementMode = false;
    updatePickUi();
    if (!silent) setPanelStatus('已退出落位模式。');
  }
  function setPendingFromContext(ctx) {
    var e = (ctx && ctx.evidence) || {};
    var pp = {
      id: String(e.id || (ctx && ctx.anchor && ctx.anchor.evidence_id) || ''),
      code: String(e.code || ''),
      label: String(e.suggested_label || (e.code ? buildLabelFromEvidence(e) : '')),
      kind: String(e.suggested_kind || inferKindLocal(e)),
      description: String(e.description || ''),
      anchored: !!(ctx && ctx.anchor)
    };
    if (!pp.id) return;
    ST.pending = pp;
    syncSelToPending();
  }
  function setPendingFromItem(item) {
    if (!item) { ST.pending = null; return; }
    ST.pending = {
      id: String(item.id || ''),
      code: String(item.code || ''),
      label: String(item.suggested_label || item.label || buildLabelFromEvidence(item)),
      kind: String(item.suggested_kind || item.kind || inferKindLocal(item)),
      description: String(item.description || ''),
      anchored: !!item.anchored
    };
    syncSelToPending();
  }
  function pendingDisplayName(p) {
    if (!p) return '未选择物证';
    if (p.code) return p.code;
    if (p.label) return p.label;
    return p.id || '未选择物证';
  }
  function syncSelToPending() {
    if (!ST.selEl) return;
    var id = ST.pending && ST.pending.id ? String(ST.pending.id) : '';
    if (!id) { try { ST.selEl.value = ''; } catch (e) {} return; }
    var found = false;
    for (var i = 0; i < ST.selEl.options.length; i++) {
      if (String(ST.selEl.options[i].value) === id) { found = true; break; }
    }
    if (!found) {
      var opt = document.createElement('option');
      opt.value = id;
      opt.textContent = (ST.pending.code || ST.pending.label || id) + '（当前物证）';
      ST.selEl.appendChild(opt);
    }
    try { ST.selEl.value = id; } catch (e2) {}
  }

  /* ---------------- 面板注入 ---------------- */
  function ensurePanel() {
    if (ST.layerEl && document.body && document.body.contains(ST.layerEl)) return true;
    var layer = document.getElementById('scene3dLayer');
    if (!layer) return false;
    var view = document.getElementById('s3View') || layer.querySelector('.scene3d-card') || layer;
    if (!view) return false;
    var old = document.getElementById('innoAnchorLayer');
    if (old && old.parentNode) old.parentNode.removeChild(old);
    ST.canvas = document.getElementById('s3Canvas');
    var root = document.createElement('div');
    root.id = 'innoAnchorLayer';
    root.className = 'inno-layer';
    root.innerHTML =
      '<div id="innoAnchorHighlight" class="inno-halo-wrap">' +
        '<span class="inno-halo"></span><span class="inno-halo ring2"></span>' +
        '<span id="innoAnchorTag" class="inno-halo-tag"></span>' +
      '</div>' +
      '<button type="button" id="innoAnchorToggle" class="inno-toggle" title="空间证据链：3D 现场与卷宗物证双向锚定"><span class="dot"></span>空间证据链</button>' +
      '<div id="innoAnchorPanel" class="inno-panel">' +
        '<div class="inno-panel-head"><b>空间证据链</b><span id="innoAnchorCount">0 个物证锚点</span><button type="button" id="innoAnchorCollapse" title="收起面板">收起</button></div>' +
        '<div class="inno-panel-body">' +
          '<div class="inno-row">' +
            '<select id="innoAnchorEvSel" title="选择待落位或需定位的物证"><option value="">选择物证…</option></select>' +
            '<button type="button" id="innoAnchorRefresh" class="inno-mini" title="刷新标注与物证列表">刷新</button>' +
          '</div>' +
          '<div class="inno-actions-row">' +
            '<button type="button" id="innoAnchorPickBtn" class="inno-pickbtn">点选画面落位</button>' +
            '<button type="button" id="innoAnchorCancelPick" class="inno-mini inno-hidden">取消</button>' +
          '</div>' +
          '<div class="inno-panel-status" id="innoAnchorStatus"></div>' +
          '<div class="inno-sec-title">已落位物证 <span id="innoAnchorListCount"></span></div>' +
          '<div class="inno-anchor-list" id="innoAnchorList"></div>' +
        '</div>' +
      '</div>' +
      '<div id="innoAnchorCard" class="inno-card inno-hidden"></div>';
    view.appendChild(root);
    ST.layerEl = root;
    ST.viewEl = view;
    ST.toggleBtn = document.getElementById('innoAnchorToggle');
    ST.panelEl = document.getElementById('innoAnchorPanel');
    ST.listEl = document.getElementById('innoAnchorList');
    ST.selEl = document.getElementById('innoAnchorEvSel');
    ST.statusEl = document.getElementById('innoAnchorStatus');
    ST.pickBtn = document.getElementById('innoAnchorPickBtn');
    ST.cancelBtn = document.getElementById('innoAnchorCancelPick');
    ST.cardEl = document.getElementById('innoAnchorCard');
    ST.hlEl = document.getElementById('innoAnchorHighlight');
    ST.hlWrap = ST.hlEl;
    ST.hlTag = document.getElementById('innoAnchorTag');
    ST.listCountEl = document.getElementById('innoAnchorListCount');
    ST.countEl = document.getElementById('innoAnchorCount');
    if (!ST.bound) bindPanelEvents();
    renderAnchorList(ST.anchors);
    startHighlightLoop();
    return true;
  }

  function bindPanelEvents() {
    if (ST.bound) return;
    ST.bound = true;
    if (ST.toggleBtn) {
      ST.toggleBtn.onclick = function () {
        try {
          if (ST.panelEl.classList.contains('show')) { closePanel(); return; }
          openPanel();
          var inn = getInnov();
          var s = inn && inn.state ? (inn.state() || {}) : {};
          if (!s.caseId) setPanelStatus('请先选择案件并加载现场模型。');
          else if (!s.hasModel) setPanelStatus('当前案件暂无可用 3D 模型；仍可查看物证锚点与卷宗信息。', true);
          else setPanelStatus('已加载案件物证锚点；选择物证后可定位或点选画面落位。');
        } catch (e) { setPanelStatus('打开空间证据链面板失败：' + errMsg(e), true); }
      };
    }
    var collapse = document.getElementById('innoAnchorCollapse');
    if (collapse) collapse.onclick = function () { closePanel(); };
    var refresh = document.getElementById('innoAnchorRefresh');
    if (refresh) refresh.onclick = function () {
      try {
        var inn = getInnov();
        if (inn && typeof inn.reloadAnnotations === 'function') inn.reloadAnnotations();
        refreshEvidenceList(ST.caseId);
        setTimeout(function () { refreshCurrentCasePanel(true); setPanelStatus('已刷新现场标注与物证列表。'); }, 450);
      } catch (e) { setPanelStatus('刷新失败：' + errMsg(e), true); }
    };
    if (ST.selEl) {
      ST.selEl.onchange = function () {
        var id = String(ST.selEl.value || '');
        if (!id) { ST.pending = null; return; }
        var item = ST.evMap[id];
        if (item) setPendingFromItem(item);
        else ST.pending = { id: id, code: '', label: '物证 ' + id, kind: 'evidence', description: '', anchored: false };
        if (item && item.anchored) {
          focusEvidenceInPanel(id, -1).catch(function (e) { setPanelStatus('定位物证失败：' + errMsg(e), true); });
        } else {
          if (ST.placementMode) exitPlacementMode(true);
          setPanelStatus('已选择物证「' + pendingDisplayName(ST.pending) + '」（尚未落位）。点击「点选画面落位」，再在 3D 画面上轻点物证所在位置。');
        }
      };
    }
    if (ST.pickBtn) {
      ST.pickBtn.onclick = function () {
        try {
          if (ST.placementMode) { exitPlacementMode(false); return; }
          if (!ST.pending || !ST.pending.id) {
            setPanelStatus('请先在上方选择待落位的物证。', true);
            toastMsg('请先选择待落位物证');
            return;
          }
          var inn = getInnov();
          var s = inn && inn.state ? (inn.state() || {}) : {};
          if (!s.hasModel) { setPanelStatus('当前案件暂无数据模型，无法点选落位。', true); return; }
          ST.placementMode = true;
          updatePickUi();
          setPanelStatus('落位模式：请在 3D 画面轻点「' + pendingDisplayName(ST.pending) + '」所在位置；按 Esc 或「取消」退出。');
        } catch (e) { setPanelStatus('进入落位模式失败：' + errMsg(e), true); }
      };
    }
    if (ST.cancelBtn) ST.cancelBtn.onclick = function () { exitPlacementMode(false); };
    bindCanvasEvents();
    try {
      document.addEventListener('keydown', function (e) {
        if (e.key === 'Escape' && ST.placementMode) {
          try { e.stopPropagation(); e.preventDefault(); } catch (e2) {}
          if (typeof e.stopImmediatePropagation === 'function') e.stopImmediatePropagation();
          exitPlacementMode(false);
        }
      }, true);
    } catch (e3) {}
  }

  function bindCanvasEvents() {
    var canvas = document.getElementById('s3Canvas');
    if (!canvas) return;
    ST.canvas = canvas;
    if (canvas.__innoAnchorBound) return;
    canvas.__innoAnchorBound = true;
    canvas.addEventListener('pointerdown', function (e) {
      try {
        if (e.button !== 0) { ST.ptrDown = null; return; }
        ST.ptrDown = { x: e.clientX, y: e.clientY, moved: false };
      } catch (e2) {}
    }, true);
    canvas.addEventListener('pointermove', function (e) {
      try {
        if (!ST.ptrDown) return;
        if (Math.abs(e.clientX - ST.ptrDown.x) + Math.abs(e.clientY - ST.ptrDown.y) > 6) ST.ptrDown.moved = true;
      } catch (e2) {}
    }, true);
    canvas.addEventListener('pointercancel', function () { ST.ptrDown = null; }, true);
    canvas.addEventListener('click', function (e) {
      try {
        var d = ST.ptrDown;
        ST.ptrDown = null;
        if (!ST.layerEl || !document.getElementById('scene3dLayer') || !document.getElementById('scene3dLayer').classList.contains('show')) return;
        if (e.button !== 0) return;
        if (d && (d.moved || Math.abs(e.clientX - d.x) + Math.abs(e.clientY - d.y) > 6)) return;
        if (ST.placementMode) {
          e.preventDefault(); e.stopPropagation();
          handlePlacementClick(e);
          return;
        }
        var inn = getInnov();
        if (!inn || typeof inn.pickAnnotationAt !== 'function') return;
        var idx = inn.pickAnnotationAt(e);
        if (idx >= 0) {
          var anns = (typeof inn.annotations === 'function') ? (inn.annotations() || []) : [];
          var a = anns[idx];
          if (a && a.evidence_id) {
            e.preventDefault(); e.stopPropagation();
            focusEvidenceInPanel(String(a.evidence_id), idx).catch(function (e2) { setPanelStatus('定位物证失败：' + errMsg(e2), true); });
          }
        }
      } catch (e3) {}
    }, true);
  }

  /* ---------------- 高亮环 ---------------- */
  function startHighlightLoop() {
    if (ST.rafStarted) return;
    ST.rafStarted = true;
    var tick = function () {
      try { updateHighlightPos(); } catch (e) {}
      try {
        if (typeof requestAnimationFrame === 'function') requestAnimationFrame(tick);
        else setTimeout(tick, 60);
      } catch (e2) { setTimeout(tick, 60); }
    };
    try {
      if (typeof requestAnimationFrame === 'function') requestAnimationFrame(tick);
      else setTimeout(tick, 60);
    } catch (e3) { setTimeout(tick, 60); }
  }
  function updateHighlightPos() {
    var wrap = ST.hlWrap;
    if (!wrap) return;
    var layer = document.getElementById('scene3dLayer');
    if (!ST.highlight || !layer || !layer.classList.contains('show') || !ST.viewEl) {
      wrap.classList.remove('show');
      return;
    }
    var inn = getInnov();
    if (!inn || typeof inn.projectNorm !== 'function') { wrap.classList.remove('show'); return; }
    var h = ST.highlight;
    var p = null;
    try { p = inn.projectNorm(Number(h.x), Number(h.y), Number(h.z)); } catch (e) { p = null; }
    if (!p || !p.visible) { wrap.classList.remove('show'); return; }
    var rect = ST.viewEl.getBoundingClientRect();
    var x = p.x - rect.left, y = p.y - rect.top;
    if (x < -24 || y < -24 || x > rect.width + 24 || y > rect.height + 24) { wrap.classList.remove('show'); return; }
    wrap.style.left = x + 'px';
    wrap.style.top = y + 'px';
    if (ST.hlTag) ST.hlTag.textContent = h.label || '物证锚点';
    wrap.classList.toggle('below', y < 72);
    wrap.classList.add('show');
  }
  function setHighlightRaw(hl) {
    ST.highlight = hl ? {
      id: String(hl.id || ''),
      evidenceId: String(hl.evidenceId || ''),
      x: Number(hl.x), y: Number(hl.y), z: Number(hl.z),
      label: String(hl.label || '物证锚点')
    } : null;
    try { updateHighlightPos(); } catch (e) {}
    updateActiveList();
  }
  function setHighlightFromAnn(ann, ctx) {
    if (!ann) { setHighlightRaw(null); return; }
    var e = (ctx && ctx.evidence) || {};
    var code = e.code || (ctx && ctx.anchor && ctx.anchor.metadata && ctx.anchor.metadata.evidence_code) || '';
    var name = code || ann.label || ann.evidence_id || '';
    setHighlightRaw({
      id: ann.id, evidenceId: ann.evidence_id || e.id || '',
      x: ann.x, y: ann.y, z: ann.z,
      label: '物证：' + name
    });
  }

  /* ---------------- 候选渲染与落位 ---------------- */
  function renderCandidates(container, candidates, ctx, onPlace, opts) {
    if (!container) return;
    clearEl(container);
    var list = Array.isArray(candidates) ? candidates : [];
    if (!list.length) {
      container.appendChild(el('div', 'inno-empty', '暂无可用推荐位置，可在 3D 现场直接点选落位。'));
      return;
    }
    opts = opts || {};
    var head = el('div', 'inno-cand-head');
    head.appendChild(el('span', '', '推荐落位候选（' + list.length + ' 个）'));
    if (opts.note) head.appendChild(el('span', 'inno-cand-note', opts.note));
    container.appendChild(head);
    list.forEach(function (c) {
      var row = el('div', 'inno-cand');
      var top = el('div', 'inno-cand-top');
      top.appendChild(el('span', 'inno-cand-coord', coordText(c.x, c.y, c.z)));
      var src = c.source === 'ai' ? 'AI 推荐' : (c.source === 'existing' ? '已落位参考' : (c.source === 'centroid' ? '同类均值' : (c.source === 'default' ? '默认中心' : '规则候选')));
      top.appendChild(el('span', 'inno-cand-src' + (c.source === 'ai' ? ' ai' : ''), src));
      top.appendChild(el('span', 'inno-cand-conf', '置信度 ' + fmtConf(c.confidence)));
      row.appendChild(top);
      row.appendChild(el('div', 'inno-cand-reason', c.reason || '—'));
      var btn = el('button', 'inno-cand-btn', '落位到此处');
      btn.type = 'button';
      btn.onclick = function () {
        if (btn.disabled) return;
        try { onPlace(c, btn, row); } catch (e) {}
      };
      row.appendChild(btn);
      container.appendChild(row);
    });
  }

  async function placeEvidenceCandidate(evidenceId, cand, ctx, sourceHint) {
    var e = (ctx && ctx.evidence) || {};
    var inn = getInnov();
    var caseId = String(e.case_id || (ctx && ctx.anchor && ctx.anchor.case_id) || ST.caseId || '');
    if (!caseId && inn && inn.state) { try { caseId = String((inn.state() || {}).caseId || ''); } catch (e2) {} }
    if (!caseId) throw new Error('缺少案件编号');
    var label = String(cand.suggested_label || e.suggested_label || buildLabelFromEvidence(e) || ('物证 ' + evidenceId));
    var kind = String(cand.annotation_kind || e.suggested_kind || inferKindLocal(e));
    var conf = Number(cand.confidence);
    if (!isFinite(conf)) conf = 0.5;
    conf = clamp01(conf);
    var srcDefault = cand.source === 'ai' ? 'ai_recommend' : (cand.source === 'existing' ? 'scene_anchor' : 'rule_recommend');
    var src = sourceHint || srcDefault;
    var modelId = '';
    try { if (inn && typeof inn.modelId === 'function') modelId = String(inn.modelId() || ''); } catch (e3) {}
    var metadata = {
      confidence: conf,
      source: src,
      role: 'evidence_anchor',
      recommend_source: String(cand.source || 'rule'),
      reason: String(cand.reason || ''),
      evidence_code: String(e.code || '')
    };
    if (modelId) metadata.model_id = modelId;
    var args = {
      case_id: caseId, evidence_id: String(evidenceId),
      x: clamp01(cand.x), y: clamp01(cand.y), z: clamp01(cand.z),
      label: label, note: String(e.description || ''), kind: kind,
      confidence: conf, source: src, metadata: metadata, model_id: modelId
    };
    var res = await bridgeAction('scene.anchor.save', args);
    if (!res || !res.ok) throw new Error((res && res.message) || '物证落位失败');
    var savedAnn = res.annotation || null;
    var savedId = savedAnn && savedAnn.id ? String(savedAnn.id) : '';
    await refreshAnnotationsAndWait(savedId, String(evidenceId), 3200);
    var idx = findAnnIndex(inn, String(evidenceId), savedId);
    if (idx >= 0) selectAndFly(idx, { ms: 650 });
    var fresh = null;
    try {
      var fr = await bridgeAction('evidence.context', { evidence_id: String(evidenceId), case_id: caseId });
      if (fr && fr.ok) fresh = fr;
    } catch (e4) {}
    if (fresh) {
      if (idx >= 0) {
        var ann = (typeof inn.annotations === 'function') ? (inn.annotations() || [])[idx] : null;
        if (ann) setHighlightFromAnn(ann, fresh); else if (fresh.anchor) setHighlightRaw({ id: fresh.anchor.id, evidenceId: String(evidenceId), x: fresh.anchor.x, y: fresh.anchor.y, z: fresh.anchor.z, label: '物证：' + ((fresh.evidence && fresh.evidence.code) || label) });
      } else if (fresh.anchor) {
        setHighlightRaw({ id: fresh.anchor.id, evidenceId: String(evidenceId), x: fresh.anchor.x, y: fresh.anchor.y, z: fresh.anchor.z, label: '物证：' + ((fresh.evidence && fresh.evidence.code) || label) });
      }
      setPendingFromContext(fresh);
    } else if (savedAnn) {
      setHighlightRaw({ id: savedAnn.id, evidenceId: String(evidenceId), x: savedAnn.x, y: savedAnn.y, z: savedAnn.z, label: '物证：' + (e.code || label) });
    }
    setActiveEvidence(String(evidenceId));
    try { refreshCurrentCasePanel(); refreshEvidenceList(caseId); } catch (e5) {}
    return { res: res, index: idx, context: fresh, annotation: savedAnn, caseId: caseId };
  }

  /* ---------------- 场景内证据卡 ---------------- */
  function closeSceneCard() {
    if (ST.cardEl) { ST.cardEl.classList.add('inno-hidden'); clearEl(ST.cardEl); }
    ST.cardEvidenceId = '';
    ST.cardContext = null;
  }
  function openInDossier(evidenceId) {
    try {
      var s3 = window.__XZScene3D;
      if (s3 && typeof s3.close === 'function') s3.close();
      else {
        var layer = document.getElementById('scene3dLayer');
        if (layer) layer.classList.remove('show');
      }
    } catch (e) {}
    setTimeout(function () {
      try {
        var navOk = false;
        if (typeof window.xzNavMod === 'function') navOk = !!window.xzNavMod('证据');
        if (!navOk && typeof window.xloadModule === 'function') window.xloadModule('evidence', '证据');
      } catch (e2) {}
      setTimeout(function () {
        try {
          if (typeof window.xopenDetail === 'function') window.xopenDetail(String(evidenceId));
          else toastMsg('无法打开卷宗详情：工作区尚未就绪');
        } catch (e3) { toastMsg('打开卷宗详情失败：' + errMsg(e3)); }
      }, 140);
    }, 70);
  }
  function appendCardSection(card, title, lines, emptyText) {
    var sec = el('div', 'inno-card-sec');
    var b = el('b', '', title);
    sec.appendChild(b);
    if (!lines || !lines.length) {
      sec.appendChild(el('div', 'dim', emptyText || '暂无'));
    } else {
      var ul = el('ul');
      lines.forEach(function (line) { ul.appendChild(el('li', '', line)); });
      sec.appendChild(ul);
    }
    card.appendChild(sec);
  }
  function renderSceneCard(ctx, rec, recNote) {
    ensurePanel();
    if (!ST.cardEl) return;
    var e = (ctx && ctx.evidence) || {};
    var anchor = ctx && ctx.anchor;
    var card = ST.cardEl;
    clearEl(card);
    card.classList.remove('inno-hidden');
    ST.cardEvidenceId = String(e.id || '');
    ST.cardContext = ctx || null;
    var head = el('div', 'inno-card-head');
    var title = '物证 ' + (e.code || e.id || '');
    head.appendChild(el('b', '', title));
    var xbtn = el('button', '', '×'); xbtn.type = 'button'; xbtn.title = '关闭证据卡';
    xbtn.onclick = function () { closeSceneCard(); };
    head.appendChild(xbtn);
    card.appendChild(head);
    var subParts = [];
    if (e.type) subParts.push(evTypeLabel(e.type));
    if (e.status) subParts.push(statusLabel(e.status));
    if (e.collected_at) subParts.push('提取于 ' + e.collected_at);
    subParts.push('ID ' + (e.id || '—'));
    card.appendChild(el('div', 'inno-card-sub', subParts.join(' · ')));
    card.appendChild(el('div', 'inno-card-desc', e.description || '（暂无物证描述）'));
    if (anchor) {
      card.appendChild(el('div', 'inno-card-coord', '已落位：' + coordText(anchor.x, anchor.y, anchor.z) + ' · 标注「' + (anchor.label || labelOr(e)) + '」'));
    } else {
      card.appendChild(el('div', 'inno-card-coord warn', '尚未在 3D 现场落位' + (rec && Array.isArray(rec.candidates) && rec.candidates.length ? '：请选择下方候选位置一键落位' : '。')));
    }
    var p = (ctx && ctx.photos) || {};
    var photoLines = [];
    (Array.isArray(p.items) ? p.items : []).slice(0, 6).forEach(function (it) {
      if (!it) return;
      photoLines.push((it.source === 'mobile_capture' ? '[现场采集] ' : '[关联附件] ') + (it.name || '未命名'));
    });
    appendCardSection(card, '现场照片与附件：' + (Number(p.captures) || 0) + ' 张现场采集 · ' + (Number(p.ingest) || 0) + ' 份附件', photoLines, '暂无关联照片或附件');
    var docs = Array.isArray(ctx && ctx.documents) ? ctx.documents : [];
    appendCardSection(card, '关联文书（' + docs.length + '）', docs.slice(0, 6).map(function (d) {
      return (d.title || d.id || '未命名文书') + (d.type ? ' · ' + d.type : '') + (d.status ? ' · ' + d.status : '');
    }), '暂无关联文书（按同案 + 证据编号/描述关键词匹配）');
    var tl = Array.isArray(ctx && ctx.timeline) ? ctx.timeline : [];
    appendCardSection(card, '关联时间线（最近 ' + tl.length + ' 条）', tl.slice(0, 5).map(function (t) {
      return (t.at || '') + ' · ' + (t.kind || '') + '：' + clipText(t.detail || '', 80);
    }), '暂无关联时间线');
    if (rec && Array.isArray(rec.candidates)) {
      var candBox = el('div', 'inno-cands');
      card.appendChild(candBox);
      renderCandidates(candBox, rec.candidates, ctx, function (cand, btn) {
        placeFromSceneCard(e.id, cand, btn, ctx);
      }, { note: recNote || (rec.ai_used ? 'AI 已参与推荐' : 'AI 未启用，规则候选') });
    }
    var actions = el('div', 'inno-card-actions');
    var bOpen = el('button', 'primary', '在卷宗中查看'); bOpen.type = 'button';
    bOpen.onclick = function () { openInDossier(e.id); };
    actions.appendChild(bOpen);
    var bRec = el('button', '', 'AI 推荐落位'); bRec.type = 'button';
    bRec.onclick = function () { recFromSceneCard(e.id, ctx, bRec); };
    actions.appendChild(bRec);
    card.appendChild(actions);
  }
  function labelOr(e) { return (e && (e.code || e.id)) || '物证'; }
  async function placeFromSceneCard(evidenceId, cand, btn, ctx) {
    if (!evidenceId) { toastMsg('缺少物证 ID'); return; }
    var all = ST.cardEl ? ST.cardEl.querySelectorAll('.inno-cand-btn') : [];
    for (var i = 0; i < all.length; i++) all[i].disabled = true;
    if (btn) btn.textContent = '正在落位…';
    setPanelStatus('正在将物证落位到 3D 现场…');
    try {
      var out = await placeEvidenceCandidate(evidenceId, cand, ctx, null);
      var fresh = out.context;
      if (fresh) {
        renderSceneCard(fresh, null, null);
      } else {
        var fakeCtx = { evidence: (ctx && ctx.evidence) || { id: evidenceId }, anchor: out.annotation || null };
        renderSceneCard(fakeCtx, null, null);
      }
      setPanelStatus('物证已落位到 3D 现场（' + coordText(cand.x, cand.y, cand.z) + '）。', 'ok');
      toastMsg('物证已落位到 3D 现场');
    } catch (e) {
      for (var j = 0; j < all.length; j++) all[j].disabled = false;
      if (btn) btn.textContent = '落位到此处';
      setPanelStatus('落位失败：' + errMsg(e), true);
      toastMsg('落位失败：' + errMsg(e));
    }
  }
  async function recFromSceneCard(evidenceId, ctx, btn) {
    var e = (ctx && ctx.evidence) || {};
    var caseId = String(e.case_id || ST.caseId || '');
    if (!caseId) { toastMsg('缺少案件编号，无法推荐落位'); return; }
    if (btn) { btn.disabled = true; btn.textContent = '推荐中…'; }
    setPanelStatus('正在生成推荐落位候选（规则 + AI）…');
    try {
      var rec = await bridgeAction('scene.anchor.recommend', { case_id: caseId, evidence_id: String(evidenceId) });
      if (!rec || !rec.ok) throw new Error((rec && rec.message) || '推荐落位失败');
      var fresh = ctx;
      try {
        var fr = await bridgeAction('evidence.context', { evidence_id: String(evidenceId), case_id: caseId });
        if (fr && fr.ok) fresh = fr;
      } catch (e2) {}
      renderSceneCard(fresh, rec, rec.ai_used ? 'AI 已参与推荐' : 'AI 暂不可用，已使用规则候选');
      setPanelStatus(rec.ai_used ? 'AI 已给出候选位置，请选择「落位到此处」。' : 'AI 暂不可用，已使用同案标注与规则生成候选。');
    } catch (e3) {
      setPanelStatus('推荐落位失败：' + errMsg(e3), true);
      toastMsg('推荐落位失败：' + errMsg(e3));
      if (btn) { btn.disabled = false; btn.textContent = 'AI 推荐落位'; }
    }
  }

  /* ---------------- 面板列表 / 物证列表 / 轮询 ---------------- */
  function populateEvidenceSelect() {
    if (!ST.selEl) return;
    var cur = ST.selEl.value || '';
    clearEl(ST.selEl);
    var first = document.createElement('option');
    first.value = ''; first.textContent = ST.evList.length ? ('选择物证…（本案 ' + ST.evList.length + ' 件）') : '选择物证…';
    ST.selEl.appendChild(first);
    ST.evList.forEach(function (it) {
      var o = document.createElement('option');
      o.value = String(it.id || '');
      var code = it.code || it.id || '';
      o.textContent = (it.anchored ? '● ' : '○ ') + code + ' · ' + (evTypeLabel(it.type)) + (it.anchored ? ' · 已落位' : '');
      ST.selEl.appendChild(o);
    });
    if (ST.pending && ST.pending.id) syncSelToPending();
    else if (cur) { try { ST.selEl.value = cur; } catch (e) {} }
  }
  async function refreshEvidenceList(caseId) {
    caseId = String(caseId || '');
    if (!caseId) { ST.evList = []; ST.evMap = {}; populateEvidenceSelect(); return; }
    var seq = ++ST.evReqSeq;
    var res = await bridgeAction('scene.anchor.evidence_list', { case_id: caseId });
    if (seq !== ST.evReqSeq) return;
    if (String(ST.caseId || '') !== caseId) return;
    if (!res || !res.ok) return;
    ST.evList = Array.isArray(res.items) ? res.items : [];
    ST.evMap = {};
    ST.evList.forEach(function (it) { if (it && it.id) ST.evMap[String(it.id)] = it; });
    populateEvidenceSelect();
    if (ST.pending && ST.pending.id) syncSelToPending();
    if (String(ST.caseId || '') === caseId) {
      ST.listSig = '';
      refreshCurrentCasePanel(false);
    }
  }
  function renderAnchorList(anchors) {
    if (!ST.listEl) return;
    anchors = Array.isArray(anchors) ? anchors : [];
    clearEl(ST.listEl);
    if (ST.listCountEl) ST.listCountEl.textContent = anchors.length ? (anchors.length + ' 条') : '';
    if (ST.countEl) ST.countEl.textContent = anchors.length + ' 个物证锚点';
    if (!anchors.length) {
      ST.listEl.appendChild(el('div', 'inno-empty', '当前案件暂无已落位物证锚点。\n可在卷宗证据详情点击「查看 3D 位置」/「AI 推荐落位」，或在面板选择物证后点选画面落位。'));
      return;
    }
    anchors.forEach(function (it) {
      var a = it.ann || {};
      var btn = el('button', 'inno-ann-item');
      btn.type = 'button';
      btn.setAttribute('data-evidence-id', String(it.evidenceId || ''));
      btn.setAttribute('data-ann-index', String(it.index));
      if (ST.activeEvidenceId && String(it.evidenceId) === String(ST.activeEvidenceId)) btn.classList.add('active');
      btn.appendChild(el('span', 'inno-ann-dot'));
      var main = el('span', 'inno-ann-main');
      var title = it.code || a.label || it.evidenceId || '物证';
      main.appendChild(el('b', '', title));
      var small = [];
      if (a.label && a.label !== title) small.push(a.label);
      small.push('物证 ' + (it.code || it.evidenceId));
      small.push(coordText(it.x, it.y, it.z));
      main.appendChild(el('small', '', small.join(' · ')));
      btn.appendChild(main);
      btn.appendChild(el('span', 'inno-ann-arrow', '定位'));
      btn.onclick = function () {
        try {
          focusEvidenceInPanel(String(it.evidenceId), it.index).catch(function (e) { setPanelStatus('定位物证失败：' + errMsg(e), true); });
        } catch (e2) { setPanelStatus('定位物证失败：' + errMsg(e2), true); }
      };
      ST.listEl.appendChild(btn);
    });
  }
  async function refreshCurrentCasePanel(force) {
    if (!ensurePanel()) return;
    var inn = getInnov();
    if (!inn || typeof inn.state !== 'function') return;
    var s = null;
    try { s = inn.state() || {}; } catch (e) { s = null; }
    if (!s) return;
    var cid = String(s.caseId || '');
    if (cid !== ST.caseId) {
      ST.caseId = cid;
      ST.highlight = null;
      ST.activeEvidenceId = '';
      ST.pending = null;
      ST.listSig = '';
      closeSceneCard();
      exitPlacementMode(true);
      ST.evList = []; ST.evMap = {};
      populateEvidenceSelect();
      if (cid) {
        refreshEvidenceList(cid);
        setPanelStatus('已切换到案件，正在加载现场物证锚点…');
      }
    }
    var anns = [];
    try { anns = (typeof inn.annotations === 'function') ? (inn.annotations() || []) : []; } catch (e2) { anns = []; }
    var anchors = [];
    var sigParts = [cid];
    for (var i = 0; i < anns.length; i++) {
      var a = anns[i];
      if (!isPlacedEvidenceAnn(a)) continue;
      var evId = String(a.evidence_id || '');
      var metaItem = ST.evMap[evId] || null;
      anchors.push({
        index: i, ann: a, evidenceId: evId,
        code: (metaItem && metaItem.code) || (a.metadata && a.metadata.evidence_code) || '',
        label: a.label || '', x: Number(a.x), y: Number(a.y), z: Number(a.z)
      });
      sigParts.push(String(a.id || '') + ':' + evId + ':' + a.x + ',' + a.y + ',' + a.z + ':' + (a.label || ''));
    }
    ST.anchors = anchors;
    var sig = sigParts.join('|');
    if (force || sig !== ST.listSig) {
      ST.listSig = sig;
      renderAnchorList(anchors);
    }
    if (ST.highlight) {
      var found = null;
      for (var j = 0; j < anchors.length; j++) {
        if (ST.highlight.id && String(anchors[j].ann.id || '') === String(ST.highlight.id)) { found = anchors[j]; break; }
        if (!ST.highlight.id && ST.highlight.evidenceId && anchors[j].evidenceId === String(ST.highlight.evidenceId)) { found = anchors[j]; break; }
      }
      if (found && found.ann) {
        ST.highlight.x = Number(found.ann.x); ST.highlight.y = Number(found.ann.y); ST.highlight.z = Number(found.ann.z);
      }
    }
  }

  /* ---------------- 场景内定位 ---------------- */
  async function focusEvidenceInPanel(evidenceId, indexHint) {
    evidenceId = String(evidenceId || '');
    if (!evidenceId) return;
    await ensurePanel();
    var inn = getInnov();
    if (!inn) { setPanelStatus('3D 现场模块尚未加载。', true); return; }
    setPanelStatus('正在读取物证空间信息…');
    var ctx = null;
    try {
      ctx = await bridgeAction('evidence.context', { evidence_id: evidenceId, case_id: ST.caseId || '' });
    } catch (e) { ctx = null; }
    if (ctx && ctx.ok) {
      setPendingFromContext(ctx);
    } else {
      if (ST.evMap[evidenceId]) setPendingFromItem(ST.evMap[evidenceId]);
    }
    var idx = -1;
    var anns = [];
    try { anns = (typeof inn.annotations === 'function') ? (inn.annotations() || []) : []; } catch (e2) { anns = []; }
    if (typeof indexHint === 'number' && indexHint >= 0 && indexHint < anns.length && String(anns[indexHint].evidence_id || '') === evidenceId && isPlacedAnn(anns[indexHint])) idx = indexHint;
    if (idx < 0) idx = findAnnIndex(inn, evidenceId, ctx && ctx.anchor && ctx.anchor.id);
    if (idx >= 0) {
      selectAndFly(idx, { ms: 650 });
      var ann = anns[idx];
      setHighlightFromAnn(ann, ctx);
      setActiveEvidence(evidenceId);
      if (ctx && ctx.ok) {
        renderSceneCard(ctx, null, null);
        setPanelStatus('已定位到物证「' + ((ctx.evidence && (ctx.evidence.code || ctx.evidence.id)) || evidenceId) + '」的 3D 现场位置。', 'ok');
      } else {
        setPanelStatus('已在 3D 现场定位该物证（卷宗详情读取失败，可稍后刷新）。');
      }
      return;
    }
    if (ctx && ctx.ok && ctx.anchor) {
      setHighlightRaw({ id: ctx.anchor.id, evidenceId: evidenceId, x: ctx.anchor.x, y: ctx.anchor.y, z: ctx.anchor.z, label: '物证：' + ((ctx.evidence && (ctx.evidence.code || ctx.evidence.id)) || evidenceId) });
      renderSceneCard(ctx, null, null);
      setActiveEvidence(evidenceId);
      setPanelStatus('已载入物证锚点坐标，但 3D 标注列表尚未同步，可点击「刷新」。', true);
      return;
    }
    if (ctx && ctx.ok) {
      setPanelStatus('该物证尚未落位，正在生成推荐位置…');
      var rec = await bridgeAction('scene.anchor.recommend', { case_id: ST.caseId || ctx.evidence.case_id || '', evidence_id: evidenceId });
      if (rec && rec.ok) {
        renderSceneCard(ctx, rec, rec.ai_used ? 'AI 已参与推荐' : 'AI 暂不可用，已使用规则候选');
        setPanelStatus(rec.ai_used ? '已生成 AI 推荐落位候选，请点击「落位到此处」。' : 'AI 暂不可用，已生成规则候选，请点击「落位到此处」。');
      } else {
        setPanelStatus('读取推荐落位失败：' + ((rec && rec.message) || '未知错误'), true);
      }
    } else {
      setPanelStatus('读取物证信息失败：' + ((ctx && ctx.message) || '未知错误'), true);
    }
  }

  /* ---------------- 点选画面落位 ---------------- */
  async function handlePlacementClick(e) {
    if (ST.placing) return;
    var inn = getInnov();
    if (!inn) { setPanelStatus('3D 现场模块尚未加载。', true); exitPlacementMode(true); return; }
    var pend = ST.pending;
    if (!pend || !pend.id) {
      setPanelStatus('请先选择待落位的物证。', true);
      exitPlacementMode(true);
      return;
    }
    setPanelStatus('正在拾取模型表面位置…');
    var pt = null;
    try { pt = inn.pickScenePoint(e.clientX, e.clientY); } catch (err) { pt = null; }
    if (!pt) {
      setPanelStatus('未命中现场模型表面，请点击点云/模型区域后重试。', true);
      return;
    }
    var norm = null;
    try { norm = inn.sceneToAnnNorm(pt); } catch (err2) { norm = null; }
    if (!norm) { setPanelStatus('坐标换算失败，请重试。', true); return; }
    var x = clamp01(norm.x), y = clamp01(norm.y), z = clamp01(norm.z);
    if (!isFinite(Number(norm.x)) || !isFinite(Number(norm.y)) || !isFinite(Number(norm.z))) { setPanelStatus('坐标换算结果非法，请重试。', true); return; }
    ST.placing = true;
    updatePickUi();
    setPanelStatus('正在将物证「' + pendingDisplayName(pend) + '」落位到 3D 现场…');
    try {
      var caseId = String(ST.caseId || (inn.state && inn.state().caseId) || '');
      if (!caseId) throw new Error('缺少案件编号');
      var item = ST.evMap[pend.id] || {};
      var label = String(item.suggested_label || pend.label || buildLabelFromEvidence({ code: pend.code, description: pend.description, id: pend.id }));
      var kind = String(item.suggested_kind || pend.kind || inferKindLocal({ code: pend.code, description: pend.description }));
      var modelId = '';
      try { if (typeof inn.modelId === 'function') modelId = String(inn.modelId() || ''); } catch (e3) {}
      var meta = {
        source: 'scene_pick', role: 'evidence_anchor', confidence: 1,
        evidence_code: pend.code || '', model_id: modelId
      };
      var args = {
        case_id: caseId, evidence_id: String(pend.id),
        x: x, y: y, z: z, label: label, note: String(pend.description || ''), kind: kind,
        confidence: 1, source: 'scene_pick', metadata: meta, model_id: modelId
      };
      var res = await bridgeAction('scene.anchor.save', args);
      if (!res || !res.ok) throw new Error((res && res.message) || '保存落位失败');
      var savedId = res.annotation && res.annotation.id ? String(res.annotation.id) : '';
      await refreshAnnotationsAndWait(savedId, String(pend.id), 3200);
      var idx = findAnnIndex(inn, String(pend.id), savedId);
      if (idx >= 0) selectAndFly(idx, { ms: 600 });
      var ctx = null;
      try {
        var fr = await bridgeAction('evidence.context', { evidence_id: String(pend.id), case_id: caseId });
        if (fr && fr.ok) ctx = fr;
      } catch (e4) {}
      if (ctx) {
        setPendingFromContext(ctx);
        var anns = (typeof inn.annotations === 'function') ? (inn.annotations() || []) : [];
        if (idx >= 0 && anns[idx]) setHighlightFromAnn(anns[idx], ctx);
        else if (ctx.anchor) setHighlightRaw({ id: ctx.anchor.id, evidenceId: String(pend.id), x: ctx.anchor.x, y: ctx.anchor.y, z: ctx.anchor.z, label: '物证：' + ((ctx.evidence && (ctx.evidence.code || ctx.evidence.id)) || pend.code || pend.id) });
        renderSceneCard(ctx, null, null);
      } else if (res.annotation) {
        setHighlightRaw({ id: res.annotation.id, evidenceId: String(pend.id), x: x, y: y, z: z, label: '物证：' + (pend.code || label) });
      }
      setActiveEvidence(String(pend.id));
      ST.placementMode = false;
      refreshCurrentCasePanel(true);
      refreshEvidenceList(caseId);
      setPanelStatus('物证「' + pendingDisplayName(pend) + '」已落位到 3D 现场（' + coordText(x, y, z) + '）。', 'ok');
      toastMsg('物证已落位到 3D 现场');
    } catch (err5) {
      setPanelStatus('落位失败：' + errMsg(err5), true);
      toastMsg('落位失败：' + errMsg(err5));
    } finally {
      ST.placing = false;
      updatePickUi();
    }
  }

  /* ---------------- 卷宗证据详情卡片：attachEvidenceDetail ---------------- */
  function attachEvidenceDetail(box, evidenceId, detail) {
    try {
      if (!box || evidenceId === null || evidenceId === undefined || evidenceId === '') return;
      injectStyle();
      var id = String(evidenceId);
      var dup = box.querySelector ? box.querySelector('.inno-anchor-card[data-evidence-id="' + id.replace(/"/g, '\\"') + '"]') : null;
      if (dup) dup.parentNode.removeChild(dup);
      var wrap = el('div', 'meeting-media inno-anchor-card');
      wrap.setAttribute('data-evidence-id', id);
      var head = el('div', 'inno-head');
      head.appendChild(el('div', 'mm-title inno-title', '空间证据链 · 3D 现场定位'));
      head.appendChild(el('span', 'inno-badge', '卷宗 ↔ 3D 现场'));
      wrap.appendChild(head);
      wrap.appendChild(el('div', 'inno-desc', '将卷宗物证与三维现场位置互相绑定：已落位物证可飞行定位并高亮；未落位物证可由规则 / AI 推荐候选现场位置后一键落位，落位结果同步写入 3D 标注与案件时间线。'));
      var actions = el('div', 'inno-actions');
      var btnLocate = el('button', 'act inno-btn-primary', '查看 3D 位置'); btnLocate.type = 'button';
      var btnRec = el('button', 'act', 'AI 推荐落位'); btnRec.type = 'button';
      actions.appendChild(btnLocate); actions.appendChild(btnRec);
      wrap.appendChild(actions);
      var statusEl = el('div', 'inno-status', '正在读取物证空间锚点…');
      wrap.appendChild(statusEl);
      var infoEl = el('div', 'inno-anchor-info');
      wrap.appendChild(infoEl);
      var candsEl = el('div', 'inno-cands');
      wrap.appendChild(candsEl);
      box.appendChild(wrap);

      var ctx = null;
      var rec = null;
      var busy = false;
      function setStatus(text, isErr) {
        statusEl.textContent = text || '';
        statusEl.className = 'inno-status' + (isErr ? ' err' : '');
      }
      function ctxCode(c) {
        var e = (c && c.evidence) || {};
        return e.code || e.id || id;
      }
      function renderInfo() {
        clearEl(infoEl);
        if (!ctx || !ctx.ok) { infoEl.textContent = ''; return; }
        var e = ctx.evidence || {};
        if (ctx.anchor) {
          var a = ctx.anchor;
          wrap.classList.add('inno-active');
          var line1 = '已落位到 3D 现场：' + coordText(a.x, a.y, a.z);
          infoEl.appendChild(el('b', '', line1));
          var extra = [];
          if (a.label) extra.push('标注「' + a.label + '」');
          if (a.metadata && a.metadata.confidence !== undefined) extra.push('置信度 ' + fmtConf(a.metadata.confidence));
          if (a.metadata && a.metadata.source) extra.push('来源 ' + a.metadata.source);
          if (a.created_at) extra.push('落位时间 ' + a.created_at);
          if (extra.length) infoEl.appendChild(el('div', '', extra.join(' · ')));
        } else {
          wrap.classList.remove('inno-active');
          var msg = '尚未落位到 3D 现场。';
          if (ctx.unplaced_annotations && ctx.unplaced_annotations.length) msg += '已有 ' + ctx.unplaced_annotations.length + ' 条待落位现场对象可复用。';
          if (ctx.stats && ctx.stats.photos_total) msg += ' 关联照片/附件 ' + ctx.stats.photos_total + ' 项。';
          infoEl.textContent = msg;
        }
      }
      async function reloadContext() {
        var r = await bridgeAction('evidence.context', { evidence_id: id, case_id: (ctx && ctx.evidence && ctx.evidence.case_id) || '' });
        if (!r || !r.ok) throw new Error((r && r.message) || '读取物证上下文失败');
        ctx = r;
        renderInfo();
        return r;
      }
      function renderRec() {
        clearEl(candsEl);
        if (!rec || !rec.ok) return;
        renderCandidates(candsEl, rec.candidates, ctx, function (cand, btn) {
          placeFromDetail(cand, btn);
        }, { note: rec.ai_used ? 'AI 已参与推荐' : 'AI 未启用或调用失败，已回退规则候选' });
      }
      async function placeFromDetail(cand, btn) {
        if (busy) return;
        busy = true;
        var btns = candsEl.querySelectorAll('.inno-cand-btn');
        for (var i = 0; i < btns.length; i++) btns[i].disabled = true;
        if (btn) btn.textContent = '正在落位…';
        setStatus('正在将物证落位到 3D 现场…');
        try {
          var out = await placeEvidenceCandidate(id, cand, ctx, null);
          if (out.context) { ctx = out.context; renderInfo(); }
          else { await reloadContext(); }
          clearEl(candsEl);
          rec = null;
          setStatus('已落位到 3D 现场（' + coordText(cand.x, cand.y, cand.z) + '）。');
          toastMsg('物证已落位到 3D 现场');
          try { refreshCurrentCasePanel(); } catch (e2) {}
        } catch (e) {
          for (var j = 0; j < btns.length; j++) btns[j].disabled = false;
          if (btn) btn.textContent = '落位到此处';
          setStatus('落位失败：' + errMsg(e), true);
        } finally {
          busy = false;
        }
      }
      async function doRecommend() {
        var caseId = String((ctx && ctx.evidence && ctx.evidence.case_id) || (ctx && ctx.anchor && ctx.anchor.case_id) || ((detail && detail.case_id) || ''));
        if (!caseId) {
          await reloadContext();
          caseId = String((ctx && ctx.evidence && ctx.evidence.case_id) || '');
        }
        if (!caseId) throw new Error('该物证未关联案件，无法推荐 3D 现场位置');
        var r = await bridgeAction('scene.anchor.recommend', { case_id: caseId, evidence_id: id });
        if (!r || !r.ok) throw new Error((r && r.message) || '推荐落位失败');
        rec = r;
        renderRec();
        return r;
      }
      btnRec.onclick = async function () {
        if (busy) return;
        busy = true; btnRec.disabled = true; btnLocate.disabled = true;
        setStatus('正在生成推荐落位候选（规则 + AI）…');
        try {
          if (!ctx) await reloadContext();
          var r = await doRecommend();
          setStatus(r.ai_used ? 'AI 已给出候选位置，请选择「落位到此处」。' : 'AI 暂不可用，已使用同案标注与规则生成候选位置。');
        } catch (e) {
          setStatus('推荐落位失败：' + errMsg(e), true);
        } finally {
          busy = false; btnRec.disabled = false; btnLocate.disabled = false;
        }
      };
      btnLocate.onclick = async function () {
        if (busy) return;
        busy = true; btnLocate.disabled = true; btnRec.disabled = true;
        try {
          setStatus('正在读取物证空间锚点…');
          await reloadContext();
          var caseId = String((ctx.evidence && ctx.evidence.case_id) || (ctx.anchor && ctx.anchor.case_id) || '');
          if (!caseId) throw new Error('该物证未关联案件，无法定位到 3D 现场');
          var inn = getInnov();
          if (!inn) throw new Error('3D 现场模块尚未加载，请稍后重试');
          var readyOk = await waitForLayer(3000);
          if (!readyOk) throw new Error('3D 现场页面尚未就绪');
          ensurePanel();
          setStatus('正在打开案件 3D 现场…');
          var opened = await openCaseAndWait(caseId);
          if (!opened.ready) {
            setStatus('该案件暂无可用的 3D 现场模型，无法飞行定位；仅展示物证信息。', true);
            return;
          }
          openPanel();
          if (ctx.anchor) {
            var idx = await refreshAnnotationsAndWait(ctx.anchor.id, id, 3500);
            if (idx < 0) idx = findAnnIndex(inn, id, ctx.anchor.id);
            if (idx >= 0) {
              selectAndFly(idx, { ms: 700 });
              var ann = (inn.annotations() || [])[idx];
              setHighlightFromAnn(ann, ctx);
              setActiveEvidence(id);
              setPendingFromContext(ctx);
              renderSceneCard(ctx, null, null);
              setPanelStatus('已定位并高亮物证「' + ctxCode(ctx) + '」的 3D 现场位置。', 'ok');
              setStatus('已在 3D 现场定位并高亮该物证。');
            } else {
              setHighlightRaw({ id: ctx.anchor.id, evidenceId: id, x: ctx.anchor.x, y: ctx.anchor.y, z: ctx.anchor.z, label: '物证：' + ctxCode(ctx) });
              renderSceneCard(ctx, null, null);
              setPanelStatus('已载入物证锚点，但 3D 标注列表尚未同步，可点击「刷新」。', true);
              setStatus('已打开 3D 现场并载入锚点坐标（标注列表正在同步）。');
            }
          } else {
            setStatus('该物证尚未在 3D 现场落位，正在生成推荐位置…');
            var r = await doRecommend();
            renderSceneCard(ctx, r, r.ai_used ? 'AI 已参与推荐' : 'AI 暂不可用，已使用规则候选');
            setPanelStatus(r.ai_used ? '已生成 AI 推荐落位候选，请点击「落位到此处」或在此卡片一键落位。' : 'AI 暂不可用，已生成规则候选，请点击「落位到此处」或在此卡片一键落位。');
            setStatus(r.ai_used ? '已生成 AI 推荐落位候选，可选择「落位到此处」。' : 'AI 暂不可用，已给出规则候选，可选择「落位到此处」。');
          }
        } catch (e) {
          setStatus('定位失败：' + errMsg(e), true);
        } finally {
          busy = false; btnLocate.disabled = false; btnRec.disabled = false;
        }
      };
      /* 初始预读锚点信息（不阻塞详情渲染） */
      (async function () {
        try {
          await reloadContext();
          setStatus(ctx && ctx.anchor ? '已读取空间锚点，可点击「查看 3D 位置」飞往现场。' : '已读取物证信息：尚未落位，可点击「AI 推荐落位」生成候选。');
        } catch (e) {
          setStatus('读取空间锚点失败：' + errMsg(e), true);
        }
      })();
    } catch (e) {
      try { if (box) box.appendChild(el('div', 'meeting-media inno-anchor-card', '空间证据链模块加载失败：' + errMsg(e))); } catch (e2) {}
    }
  }

  /* ---------------- 对外入口：openForEvidence ---------------- */
  async function openForEvidence(caseId, evidenceId, opts) {
    try {
      injectStyle();
      var rd = await waitForLayer(3000);
      if (!rd) {
        toastMsg('3D 现场页面尚未就绪，请先打开现场3D');
        return { ok: false, message: '3D 现场页面尚未就绪' };
      }
      ensurePanel();
      var inn = getInnov();
      if (!inn) {
        toastMsg('3D 现场模块尚未加载');
        return { ok: false, message: '3D 现场模块尚未加载' };
      }
      var cid = String(caseId || '');
      var evId = String(evidenceId || '');
      var preCtx = null;
      if (!cid && evId) {
        preCtx = await bridgeAction('evidence.context', { evidence_id: evId });
        if (preCtx && preCtx.ok && preCtx.evidence && preCtx.evidence.case_id) cid = String(preCtx.evidence.case_id);
      }
      if (!cid) {
        try { cid = String((inn.state ? (inn.state() || {}) : {}).caseId || ''); } catch (e) {}
      }
      if (!cid) throw new Error('缺少案件编号');
      ST.caseId = cid;
      setPanelStatus('正在打开案件 3D 现场…');
      var opened = await openCaseAndWait(cid);
      var ready = !!opened.ready;
      openPanel();
      await refreshEvidenceList(cid);
      refreshCurrentCasePanel(true);
      if (!evId) {
        setPanelStatus(ready ? '已打开 3D 现场，可选择物证进行定位或落位。' : '该案件暂无可用 3D 模型；仍可查看物证锚点与卷宗信息。', ready ? false : true);
        return { ok: true, caseId: cid, ready: ready };
      }
      var ctx = preCtx;
      if (!ctx || !ctx.ok || String((ctx.evidence && ctx.evidence.case_id) || '') !== cid) {
        ctx = await bridgeAction('evidence.context', { evidence_id: evId, case_id: cid });
      }
      if (!ctx || !ctx.ok) throw new Error((ctx && ctx.message) || '读取物证信息失败');
      setPendingFromContext(ctx);
      syncSelToPending();
      if (!ready) {
        renderSceneCard(ctx, null, null);
        setPanelStatus('该案件暂无可用 3D 模型，无法定位或点选落位；已载入物证信息。', true);
        return { ok: true, caseId: cid, ready: false, context: ctx };
      }
      if (ctx.anchor) {
        var idx = await refreshAnnotationsAndWait(ctx.anchor.id, evId, 3500);
        if (idx < 0) idx = findAnnIndex(inn, evId, ctx.anchor.id);
        if (idx >= 0) {
          selectAndFly(idx, { ms: 700 });
          var ann = (inn.annotations() || [])[idx];
          setHighlightFromAnn(ann, ctx);
          setActiveEvidence(evId);
          renderSceneCard(ctx, null, null);
          setPanelStatus('已定位到物证「' + (ctx.evidence.code || ctx.evidence.id || evId) + '」的 3D 现场位置。', 'ok');
          return { ok: true, caseId: cid, ready: true, index: idx, context: ctx };
        }
        setHighlightRaw({ id: ctx.anchor.id, evidenceId: evId, x: ctx.anchor.x, y: ctx.anchor.y, z: ctx.anchor.z, label: '物证：' + (ctx.evidence.code || evId) });
        renderSceneCard(ctx, null, null);
        setActiveEvidence(evId);
        setPanelStatus('已载入物证锚点坐标，但 3D 标注列表尚未同步，可点击「刷新」。', true);
        return { ok: true, caseId: cid, ready: true, index: -1, context: ctx };
      }
      setPanelStatus('该物证尚未落位，正在生成推荐位置…');
      var rec = await bridgeAction('scene.anchor.recommend', { case_id: cid, evidence_id: evId });
      if (!rec || !rec.ok) throw new Error((rec && rec.message) || '推荐落位失败');
      renderSceneCard(ctx, rec, rec.ai_used ? 'AI 已参与推荐' : 'AI 暂不可用，已使用规则候选');
      setPanelStatus(rec.ai_used ? '已生成 AI 推荐落位候选，请点击「落位到此处」。' : 'AI 暂不可用，已生成规则候选，请点击「落位到此处」。');
      return { ok: true, caseId: cid, ready: true, context: ctx, recommend: rec };
    } catch (e) {
      setPanelStatus('打开物证 3D 定位失败：' + errMsg(e), true);
      toastMsg('打开物证 3D 定位失败：' + errMsg(e));
      return { ok: false, message: errMsg(e) };
    }
  }

  /* ---------------- 轮询 / 初始化 ---------------- */
  function startPolling() {
    if (ST.pollTimer) return;
    ST.pollTimer = setInterval(function () {
      try {
        if (!ST.layerEl || !document.body.contains(ST.layerEl)) {
          if (!ensurePanel()) return;
        }
        var layer = document.getElementById('scene3dLayer');
        if (!layer || !layer.classList.contains('show')) return;
        refreshCurrentCasePanel(false);
      } catch (e) {}
    }, 750);
  }
  function observeLayer() {
    injectStyle();
    if (ensurePanel()) { startPolling(); return; }
    startPolling();
    if (typeof MutationObserver === 'undefined') return;
    try {
      if (ST.observer) ST.observer.disconnect();
      ST.observer = new MutationObserver(function () {
        try {
          if (ensurePanel()) {
            startPolling();
            if (ST.observer) { ST.observer.disconnect(); ST.observer = null; }
          }
        } catch (e) {}
      });
      ST.observer.observe(document.documentElement || document.body, { childList: true, subtree: true });
    } catch (e2) {}
  }
  function initWhenReady() {
    try { injectStyle(); } catch (e) {}
    observeLayer();
  }
  if (typeof document !== 'undefined') {
    if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', initWhenReady);
    else initWhenReady();
  }

  /* ---------------- 辅助导出 ---------------- */
  async function refresh() {
    try {
      var inn = getInnov();
      if (inn && typeof inn.reloadAnnotations === 'function') inn.reloadAnnotations();
      if (ST.caseId) await refreshEvidenceList(ST.caseId);
      await refreshCurrentCasePanel(true);
      return true;
    } catch (e) { return false; }
  }
  function exportState() {
    return {
      version: VERSION,
      injected: !!(ST.layerEl && document.body && document.body.contains(ST.layerEl)),
      panelOpen: !!(ST.panelEl && ST.panelEl.classList.contains('show')),
      caseId: ST.caseId,
      anchors: ST.anchors.map(function (a) {
        return { index: a.index, id: a.ann.id, evidenceId: a.evidenceId, code: a.code, label: a.label, x: a.x, y: a.y, z: a.z };
      }),
      pending: ST.pending ? { id: ST.pending.id, code: ST.pending.code, label: ST.pending.label, kind: ST.pending.kind } : null,
      placementMode: ST.placementMode,
      placing: ST.placing,
      highlight: ST.highlight ? { id: ST.highlight.id, evidenceId: ST.highlight.evidenceId, x: ST.highlight.x, y: ST.highlight.y, z: ST.highlight.z, label: ST.highlight.label } : null,
      activeEvidenceId: ST.activeEvidenceId,
      evidenceCount: ST.evList.length,
      cardEvidenceId: ST.cardEvidenceId,
      placementBound: !!(ST.canvas && ST.canvas.__innoAnchorBound)
    };
  }
  function runSelfTest() {
    return {
      ok: !!(document.getElementById('inno-anchor-style') &&
        document.getElementById('innoAnchorLayer') &&
        document.getElementById('innoAnchorPanel') &&
        document.getElementById('innoAnchorToggle') &&
        document.getElementById('innoAnchorList') &&
        document.getElementById('innoAnchorEvSel') &&
        document.getElementById('innoAnchorPickBtn') &&
        typeof attachEvidenceDetail === 'function' &&
        typeof openForEvidence === 'function'),
      version: VERSION,
      style: !!document.getElementById('inno-anchor-style'),
      panel: !!document.getElementById('innoAnchorPanel'),
      toggle: !!document.getElementById('innoAnchorToggle'),
      list: !!document.getElementById('innoAnchorList'),
      evSelect: !!document.getElementById('innoAnchorEvSel'),
      pickButton: !!document.getElementById('innoAnchorPickBtn'),
      cardHost: !!document.getElementById('innoAnchorCard'),
      highlightHost: !!document.getElementById('innoAnchorHighlight'),
      canvasBound: !!(ST.canvas && ST.canvas.__innoAnchorBound),
      sceneBridge: !!getInnov(),
      api: { attachEvidenceDetail: typeof attachEvidenceDetail === 'function', openForEvidence: typeof openForEvidence === 'function', refresh: typeof refresh === 'function', state: typeof exportState === 'function' }
    };
  }

  window.XzInnovAnchor = {
    __innoAnchor: true,
    version: VERSION,
    attachEvidenceDetail: attachEvidenceDetail,
    openForEvidence: openForEvidence,
    refresh: refresh,
    state: exportState,
    runSelfTest: runSelfTest,
    /* 测试辅助：仅暴露只读状态与安全刷新，不提供写库捷径 */
    _internals: {
      ensurePanel: ensurePanel,
      refreshCurrentCasePanel: function () { return refreshCurrentCasePanel(true); }
    }
  };
})();
