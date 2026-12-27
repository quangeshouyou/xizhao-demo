/* 犀照创新功能：监控视频智能关联案件分析（前端面板）
 * 原生 JS，无外部依赖；只向案件详情 / 证据详情注入 .meeting-media 面板，不改动已有布局。
 * 双端一致：桌面 WebView2 与鸿蒙 ArkWeb 都通过 window.bridge.call('action', name, argsJson) 调后端。
 * 导出：window.XzInnovSurveil = { attachCaseDetail, attachEvidenceDetail, version }
 */
(function () {
  'use strict';
  if (window.XzInnovSurveil && window.XzInnovSurveil.__sv) return;

  var VERSION = '2.0.0';

  /* ---------------- 基础工具 ---------------- */
  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined && text !== null) e.textContent = String(text);
    return e;
  }
  function clear(e) { if (!e) return; while (e.firstChild) e.removeChild(e.firstChild); }
  function clip(s, n) {
    s = String(s == null ? '' : s).replace(/\s+/g, ' ').trim();
    return s.length > n ? s.slice(0, n) + '…' : s;
  }
  function escAttr(s) { return String(s == null ? '' : s).replace(/&/g, '&amp;').replace(/"/g, '&quot;').replace(/</g, '&lt;'); }
  function fmtSec(sec) {
    sec = Number(sec) || 0;
    var s = Math.floor(sec + 1e-6);
    return (s < 10 ? '0' : '') + Math.floor(s / 60) + ':' + (s % 60 < 10 ? '0' : '') + (s % 60);
  }
  function fmtBytes(n) {
    n = Number(n) || 0;
    if (n >= 1048576) return (n / 1048576).toFixed(2) + ' MB';
    if (n >= 1024) return (n / 1024).toFixed(1) + ' KB';
    return n + ' B';
  }
  function riskLabel(r) {
    var s = String(r || '').toLowerCase();
    if (s === 'high' || s === '高') return '高';
    if (s === 'medium' || s === '中') return '中';
    if (s === 'low' || s === '低') return '低';
    return r ? String(r) : '低';
  }
  function riskCls(r) {
    var s = riskLabel(r);
    return s === '高' ? 'sv-risk-high' : (s === '中' ? 'sv-risk-med' : 'sv-risk-low');
  }
  function reasonLabel(r) {
    var m = { scene_change: '场景变化', motion_peak: '运动峰值', sharpest: '最清晰', coverage: '时间覆盖', uniform: '均匀', motion: '运动' };
    return m[String(r || '')] || String(r || '采样');
  }
  function qualityFlagLabel(code) {
    var m = { night_lowlight: '夜间/低照度', low_light: '画面偏暗', blur: '画面模糊', low_resolution: '低分辨率', static_scene: '画面基本静止',
      osd_missing: '无OSD时间戳', osd_time_jump: 'OSD时间疑似跳变', osd_consistent: 'OSD首末一致', container_time_diff: '容器时间与OSD不一致' };
    return m[String(code || '')] || String(code || '');
  }
  function flagCode(it) {
    if (!it) return '';
    if (typeof it === 'string') return it;
    return it.code || '';
  }
  function pad2(n) { n = Number(n) || 0; return (n < 10 ? '0' : '') + n; }
  function fmtAbsAt(tl, sec) {
    if (!tl || !(Number(tl.osd_start_epoch) > 0)) return '';
    var ms = (Number(tl.osd_start_epoch) + (Number(sec) || 0)) * 1000;
    var d = new Date(ms);
    if (isNaN(d.getTime())) return '';
    return d.getFullYear() + '-' + pad2(d.getMonth() + 1) + '-' + pad2(d.getDate()) + ' ' +
      pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ':' + pad2(d.getSeconds());
  }
  function b64ToBlob(b64, mime) {
    var bin = atob(b64 || ''), len = bin.length, bytes = new Uint8Array(len), i;
    for (i = 0; i < len; i++) bytes[i] = bin.charCodeAt(i);
    return new Blob([bytes], { type: mime || 'application/octet-stream' });
  }
  function downloadBlob(blob, filename) {
    var url = URL.createObjectURL(blob);
    var a = document.createElement('a');
    a.href = url; a.download = filename;
    document.body.appendChild(a); a.click(); document.body.removeChild(a);
    setTimeout(function () { try { URL.revokeObjectURL(url); } catch (e) {} }, 4000);
  }
  function eventTypeLabel(t) {
    var m = {
      person: '案件人员', evidence: '证据', annotation: '现场标注', case: '案件', video: '视频',
      analysis: '其他视频分析', plate: '车牌', lead: '待核实线索', vehicle: '车辆', location: '地点'
    };
    return m[String(t || '')] || String(t || '线索');
  }
  function statusLabel(s) {
    var m = { pending: '待确认', confirmed: '已确认', rejected: '已取消', done: '完成', failed: '失败', running: '分析中', queued: '排队中', cancelled: '已取消' };
    return m[String(s || '')] || String(s || '');
  }
  function stageLabel(st) {
    var m = {
      queued: '排队等待', extract: '读取元信息与自适应选帧/拼图', vision: '逐帧视觉 AI 分析',
      vision_grid: '拼图多帧视觉 AI（网格单次分析）', ocr: 'OCR 时间戳/OSD 解析',
      aggregate: '事件聚合与风险评估', link: '关联案件实体与时间线', done: '分析完成', error: '分析失败',
      remote_upload: '上传视频到协同桌面端', remote_analyze: '协同桌面端分析中', cancelled: '已取消'
    };
    return m[String(st || '')] || String(st || '');
  }
  function toastMsg(msg) {
    if (!msg) return;
    try { if (typeof window.toast === 'function') { window.toast(msg); return; } } catch (e) {}
    try {
      var t = el('div', 'sv-toast', msg);
      document.body.appendChild(t);
      setTimeout(function () { if (t.parentNode) t.parentNode.removeChild(t); }, 2800);
    } catch (e2) {}
  }
  function arrayBufToB64(buf) {
    var bytes = new Uint8Array(buf), out = '', i, chunk = 0x8000;
    for (i = 0; i < bytes.length; i += chunk) {
      out += String.fromCharCode.apply(null, bytes.subarray(i, i + chunk));
    }
    return btoa(out);
  }
  function svAction(name, args) {
    if (typeof bridge === 'undefined' || !bridge || typeof bridge.call !== 'function') {
      return Promise.resolve({ ok: false, message: '宿主消息桥不可用' });
    }
    return bridge.call('action', name, JSON.stringify(args || {})).then(function (raw) {
      if (raw && typeof raw === 'object') return raw;
      var s = String(raw == null ? '' : raw);
      if (/^ERR[:：]/.test(s)) return { ok: false, message: s.replace(/^ERR[:：]\s*/, '') };
      try { return JSON.parse(s); } catch (e) { return { ok: false, message: s ? clip(s, 200) : '后端返回为空' }; }
    }).catch(function (e) {
      return { ok: false, message: '调用失败：' + (e && e.message ? e.message : e) };
    });
  }

  /* ---------------- 样式注入（一次） ---------------- */
  function injectStyle() {
    if (document.getElementById('sv-style')) return;
    var st = document.createElement('style');
    st.id = 'sv-style';
    st.textContent = [
      '.sv-panel{border-top:1px solid rgba(23,38,74,.10);margin-top:14px;padding-top:12px}',
      '.sv-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap;margin-bottom:8px}',
      '.sv-head .mm-title{margin:0;flex:1 1 auto;min-width:160px}',
      '.sv-row{display:flex;gap:8px;align-items:center;flex-wrap:wrap;margin-bottom:8px}',
      '.sv-input,.sv-select,.sv-ta{padding:6px 8px;border-radius:8px;border:1px solid rgba(23,38,74,.16);background:#fff;color:#1b2233;font-size:13px;font-family:inherit}',
      '.sv-input{min-width:200px;flex:1 1 200px}.sv-ta{width:100%;min-height:64px;resize:vertical;box-sizing:border-box}',
      '.sv-status{font-size:13px;color:#44506a;margin:6px 0;white-space:pre-wrap;word-break:break-all}',
      '.sv-status.err{color:#b3261e}.sv-status.ok{color:#1f7a3d}',
      '.sv-bar{height:6px;border-radius:4px;background:rgba(23,38,74,.08);overflow:hidden;margin:6px 0 10px}',
      '.sv-bar>i{display:block;height:100%;background:linear-gradient(90deg,#2f6bff,#4aa3ff);transition:width .3s}',
      '.sv-card{border:1px solid rgba(23,38,74,.12);border-radius:10px;padding:10px 12px;margin:8px 0;background:rgba(255,255,255,.72)}',
      '.sv-card.sel{border-color:#2f6bff;box-shadow:0 0 0 1px rgba(47,107,255,.25)}',
      '.sv-badge{display:inline-block;padding:1px 7px;border-radius:9px;font-size:11px;margin-right:4px;background:rgba(47,107,255,.10);color:#2a55c9}',
      '.sv-badge.gray{background:rgba(23,38,74,.08);color:#5a6580}',
      '.sv-badge.red{background:rgba(179,38,30,.12);color:#b3261e}',
      '.sv-badge.green{background:rgba(31,122,61,.12);color:#1f7a3d}',
      '.sv-badge.amber{background:rgba(161,92,0,.12);color:#a15c00}',
      '.sv-risk-high{color:#b3261e;font-weight:600}.sv-risk-med{color:#a15c00;font-weight:600}.sv-risk-low{color:#1f7a3d}',
      '.sv-timeline{display:flex;gap:8px;overflow-x:auto;padding:4px 2px 8px}',
      '.sv-frame{flex:0 0 auto;width:132px;cursor:pointer;border:1px solid rgba(23,38,74,.12);border-radius:8px;overflow:hidden;background:#fff}',
      '.sv-frame.active{border-color:#2f6bff;box-shadow:0 0 0 1px rgba(47,107,255,.35)}',
      '.sv-frame img{display:block;width:132px;height:88px;object-fit:cover;background:#0c1120}',
      '.sv-frame .cap{font-size:11px;padding:3px 6px;color:#44506a;display:flex;justify-content:space-between}',
      '.sv-frames-empty{font-size:12px;color:#6b7488;padding:6px 0}',
      '.sv-ev{border:1px solid rgba(23,38,74,.12);border-radius:10px;padding:10px 12px;margin:8px 0;background:rgba(255,255,255,.8)}',
      '.sv-ev .row1{display:flex;gap:6px;align-items:center;flex-wrap:wrap;margin-bottom:4px;font-size:12px;color:#5a6580}',
      '.sv-ev .desc{font-size:13.5px;color:#1b2233;line-height:1.55;margin:4px 0}',
      '.sv-ev .meta{font-size:12px;color:#5a6580;margin:3px 0}',
      '.sv-ev .acts{display:flex;gap:6px;flex-wrap:wrap;margin-top:6px}',
      '.sv-linkrow{display:flex;gap:6px;align-items:flex-start;flex-wrap:wrap;font-size:12.5px;padding:5px 0;border-bottom:1px dashed rgba(23,38,74,.10)}',
      '.sv-linkrow:last-child{border-bottom:none}',
      '.sv-small{font-size:12px;color:#6b7488}',
      '.sv-mono{font-family:Consolas,Menlo,monospace;font-size:11.5px;word-break:break-all}',
      '.sv-overlay{position:fixed;left:0;top:0;right:0;bottom:0;background:rgba(8,12,22,.72);z-index:99999;display:flex;align-items:center;justify-content:center}',
      '.sv-modal{background:#fff;border-radius:12px;max-width:86vw;max-height:88vh;overflow:auto;padding:14px 16px;min-width:320px;color:#1b2233;position:relative}',
      '.sv-modal img{max-width:100%;max-height:70vh;display:block;margin:8px auto;border-radius:6px}',
      '.sv-modal .x{position:absolute;right:10px;top:8px;border:none;background:rgba(23,38,74,.08);border-radius:8px;padding:4px 10px;cursor:pointer}',
      '.sv-list-item{display:flex;gap:8px;align-items:center;padding:7px 8px;border:1px solid rgba(23,38,74,.10);border-radius:8px;margin:6px 0;cursor:pointer;background:rgba(255,255,255,.7)}',
      '.sv-list-item:hover{background:rgba(47,107,255,.06)}',
      '.sv-list-item.sel{border-color:#2f6bff;background:rgba(47,107,255,.07)}',
      '.sv-list-item .nm{flex:1 1 auto;min-width:120px;font-size:13px}',
      '.sv-toast{position:fixed;left:50%;bottom:40px;transform:translateX(-50%);background:rgba(18,24,40,.92);color:#fff;padding:8px 14px;border-radius:8px;z-index:999999;font-size:13px}',
      '.sv-table{width:100%;border-collapse:collapse;font-size:12.5px;margin:6px 0}',
      '.sv-table th,.sv-table td{border:1px solid rgba(23,38,74,.12);padding:5px 7px;text-align:left;vertical-align:top}',
      '.sv-table th{background:rgba(23,38,74,.04);color:#44506a;font-weight:600}',
      '.sv-pre{white-space:pre-wrap;word-break:break-word;font-size:12px;max-height:56vh;overflow:auto;background:rgba(23,38,74,.03);padding:8px;border-radius:8px}'
    ].join('\n');
    document.head.appendChild(st);
  }

  /* ---------------- 大图 / 结果浮层 ---------------- */
  function openOverlay(builder) {
    var ov = el('div', 'sv-overlay');
    var modal = el('div', 'sv-modal');
    var x = el('button', 'x', '关闭');
    x.onclick = function () { if (ov.parentNode) ov.parentNode.removeChild(ov); };
    ov.onclick = function (ev) { if (ev.target === ov) { if (ov.parentNode) ov.parentNode.removeChild(ov); } };
    modal.appendChild(x);
    builder(modal);
    ov.appendChild(modal);
    document.body.appendChild(ov);
    return ov;
  }

  /* ---------------- 主面板（每个挂载点一个独立实例） ---------------- */
  function createPanel(caseId, opts) {
    opts = opts || {};
    injectStyle();
    var S = {
      caseId: String(caseId || ''),
      videos: [],
      analyses: [],
      currentId: '',
      currentData: null,
      frameCache: {},        /* aid -> { idx: dataUrl } */
      polling: null,
      disposed: false,
      ctx: null,
      busy: false,
      ls: null,
      focusEvidenceId: opts.focusEvidenceId || '',
      suggestions: null,
      batchPoll: null
    };
    var wrap = el('div', 'meeting-media sv-panel');
    var head = el('div', 'sv-head');
    var title = el('div', 'mm-title', '监控视频智能分析（导入 → 抽帧视觉AI → 事件聚合 → 关联案件时间线/证据/待办）');
    head.appendChild(title);
    var btnUpload = el('button', 'act', '上传监控视频');
    var btnPath = el('button', 'act', '导入路径');
    var btnRefresh = el('button', 'act', '刷新');
    var btnCross = el('button', 'act', '跨视频碰撞');
    var btnBatch = el('button', 'act', '批量分析未分析');
    var btnCaps = el('button', 'act', '分析引擎');
    var fileInput = el('input');
    fileInput.type = 'file'; fileInput.accept = 'video/*'; fileInput.multiple = true; fileInput.style.display = 'none';
    head.appendChild(btnUpload); head.appendChild(btnPath); head.appendChild(btnRefresh); head.appendChild(btnBatch); head.appendChild(btnCross); head.appendChild(btnCaps);
    wrap.appendChild(head); wrap.appendChild(fileInput);

    /* 导入行 */
    var importRow = el('div', 'sv-row');
    var pathInp = el('input', 'sv-input');
    pathInp.placeholder = '本地视频路径（桌面端）或入库文件 ID（ingested_id）';
    pathInp.spellcheck = false;
    var btnImportPath = el('button', 'act', '从路径/入库导入');
    importRow.appendChild(pathInp); importRow.appendChild(btnImportPath);
    wrap.appendChild(importRow);

    /* 状态行 + 进度条 */
    var status = el('div', 'sv-status');
    var bar = el('div', 'sv-bar'); var barI = el('i'); barI.style.width = '0%'; bar.appendChild(barI);
    bar.style.display = 'none';
    wrap.appendChild(status); wrap.appendChild(bar);

    /* 主动提示区 */
    var proactive = el('div', 'sv-card');
    proactive.style.display = 'none';
    wrap.appendChild(proactive);

    /* 列表区 */
    var listBox = el('div');
    wrap.appendChild(listBox);

    /* 详情区 */
    var detailBox = el('div');
    wrap.appendChild(detailBox);

    function setStatus(msg, cls) {
      status.textContent = msg || '';
      status.className = 'sv-status' + (cls ? ' ' + cls : '');
    }
    function setBar(p) {
      p = Math.max(0, Math.min(1, Number(p) || 0));
      if (p <= 0) { bar.style.display = 'none'; return; }
      bar.style.display = 'block';
      barI.style.width = (p * 100).toFixed(1) + '%';
    }
    function active() { return !S.disposed && document.body.contains(wrap); }

    /* ---------- 列表/刷新 ---------- */
    async function refreshList(keepSel) {
      if (!active()) return;
      var r = await svAction('surveil.list', { case_id: S.caseId });
      if (!active()) return;
      if (!r || r.ok === false) { setStatus('读取监控视频列表失败：' + ((r && r.message) || '未知错误'), 'err'); return; }
      S.videos = Array.isArray(r.videos) ? r.videos : [];
      S.analyses = Array.isArray(r.analyses) ? r.analyses : [];
      renderList();
      if (keepSel && S.currentId && !S.currentData) loadAnalysis(S.currentId, true);
      refreshSuggestions();
      if (S.analyses.some(function (a) { return a.status === 'running' || a.status === 'queued'; })) startBatchPoll();
    }
    function startBatchPoll() {
      if (S.batchPoll) return;
      S.batchPoll = setInterval(async function () {
        if (!active()) { clearInterval(S.batchPoll); S.batchPoll = null; return; }
        await refreshList(true);
        var busy = S.analyses.some(function (a) { return a.status === 'running' || a.status === 'queued'; });
        if (!busy) { clearInterval(S.batchPoll); S.batchPoll = null; }
      }, 2500);
    }
    async function refreshSuggestions() {
      if (!active()) return;
      var r = await svAction('surveil.suggestions', { case_id: S.caseId });
      if (!active() || !r || r.ok === false) return;
      S.suggestions = r;
      renderProactive(r);
    }
    function renderProactive(r) {
      clear(proactive);
      var stats = r.stats || {};
      var has = (r.links && r.links.length) || (r.cross_links && r.cross_links.length) || (r.todos && r.todos.length) ||
        (r.missing_periods && r.missing_periods.length) || (r.suggestions && r.suggestions.length);
      if (!has && !(stats.analyses > 0)) { proactive.style.display = 'none'; return; }
      proactive.style.display = 'block';
      var h = el('div', 'sv-head');
      h.appendChild(el('div', 'mm-title', '主动智能提示（监控线索 / 跨视频关联 / 待核实）'));
      var rb = el('button', 'act', '刷新提示'); rb.onclick = function () { refreshSuggestions(); };
      h.appendChild(rb);
      proactive.appendChild(h);
      var line = el('div', 'sv-small',
        '已分析视频 ' + (stats.done || 0) + '/' + (stats.analyses || 0) + ' · 高风险事件 ' + (stats.high_risk_events || 0) +
        ' · 待确认关联 ' + (stats.pending_links || 0) + ' · 监控待办 ' + (stats.pending_todos || 0) +
        ' · 跨视频关联 ' + (stats.cross_links || 0));
      proactive.appendChild(line);
      var list = el('div'); list.style.marginTop = '6px';
      var i;
      (r.cross_links || []).slice(0, 6).forEach(function (c) {
        var row = el('div', 'sv-linkrow');
        row.appendChild(el('span', 'sv-badge amber', '跨视频'));
        row.appendChild(el('span', '', '《' + (c.video_name || '?') + '》' + (c.relation || '') + '：' + clip(c.basis || c.entity_name || '', 110)));
        list.appendChild(row);
      });
      (r.links || []).slice(0, 6).forEach(function (c) {
        var row = el('div', 'sv-linkrow');
        row.appendChild(el('span', 'sv-badge', eventTypeLabel(c.entity_type)));
        row.appendChild(el('span', '', '《' + (c.video_name || '?') + '》 → ' + (c.entity_name || '') + '（' + (c.relation || '') + '，置信 ' + Math.round((Number(c.confidence) || 0) * 100) + '%）'));
        list.appendChild(row);
      });
      (r.todos || []).slice(0, 6).forEach(function (t) {
        var row = el('div', 'sv-linkrow');
        row.appendChild(el('span', 'sv-badge gray', '待办'));
        row.appendChild(el('span', '', clip(t.title || '', 120)));
        list.appendChild(row);
      });
      (r.missing_periods || []).slice(0, 4).forEach(function (m) {
        var row = el('div', 'sv-linkrow');
        row.appendChild(el('span', 'sv-badge amber', '缺失时段'));
        row.appendChild(el('span', '', clip(m, 120)));
        list.appendChild(row);
      });
      proactive.appendChild(list);
    }
    function renderList() {
      clear(listBox);
      if (!S.videos.length && !S.analyses.length) {
        listBox.appendChild(el('div', 'sv-small', '本案件暂无监控视频。点击「上传监控视频」选择 mp4/mov/avi/mkv 等视频，或输入本地路径 / 入库文件 ID 导入。'));
        return;
      }
      var headRow = el('div', 'sv-small', '监控视频与分析结果（点击查看 / 编辑 / 关联）');
      listBox.appendChild(headRow);
      if (S.analyses.length) {
        S.analyses.forEach(function (a) {
          var item = el('div', 'sv-list-item' + (a.id === S.currentId ? ' sel' : ''));
          var nm = el('div', 'nm');
          nm.appendChild(el('b', '', a.video_name || '未命名视频 '));
          nm.appendChild(el('span', 'sv-badge ' + (a.status === 'done' ? 'green' : (a.status === 'failed' ? 'red' : 'amber')), statusLabel(a.status)));
          if (a.risk_level) nm.appendChild(el('span', 'sv-badge ' + (riskLabel(a.risk_level) === '高' ? 'red' : (riskLabel(a.risk_level) === '中' ? 'amber' : 'green')), '风险 ' + riskLabel(a.risk_level)));
          nm.appendChild(el('span', 'sv-small', ' ' + (a.created_at || '') + ' · 事件 ' + (a.event_count || 0) + ' · 待确认关联 ' + (a.pending_links || 0)));
          if (a.review_count) nm.appendChild(el('span', 'sv-badge amber', '需复核 ' + a.review_count));
          if ((a.status === 'running' || a.status === 'queued') && a.stage) nm.appendChild(el('div', 'sv-small', stageLabel(a.stage) + ' ' + Math.round((Number(a.progress) || 0) * 100) + '%'));
          if (a.status === 'failed' && a.error) nm.appendChild(el('div', 'sv-small', '失败：' + clip(a.error, 120)));
          item.appendChild(nm);
          var act = el('button', 'act', a.status === 'done' ? '查看' : (a.status === 'failed' ? '重试' : (a.status === 'cancelled' ? '重新分析' : '进度')));
          act.onclick = function (ev) {
            ev.stopPropagation();
            if (a.status === 'failed' || a.status === 'cancelled') startAnalyze(a.id, a.video_id);
            else { S.currentId = a.id; loadAnalysis(a.id); renderList(); }
          };
          item.appendChild(act);
          if (a.status === 'running' || a.status === 'queued') {
            var bCancel = el('button', 'act', '取消');
            bCancel.onclick = async function (ev) {
              ev.stopPropagation();
              var rr = await svAction('surveil.cancel', { id: a.id });
              toastMsg(rr && rr.ok ? (rr.message || '已取消') : ('取消失败：' + ((rr && rr.message) || '')));
              await refreshList(true);
            };
            item.appendChild(bCancel);
          }
          item.onclick = function () { S.currentId = a.id; loadAnalysis(a.id); renderList(); };
          listBox.appendChild(item);
        });
      }
      /* 尚未分析的视频 */
      var hasAn = {};
      S.analyses.forEach(function (a) { if (a.video_id) hasAn[a.video_id] = true; });
      S.videos.forEach(function (v) {
        if (hasAn[v.id]) return;
        var item = el('div', 'sv-list-item');
        var nm = el('div', 'nm');
        nm.appendChild(el('b', '', v.name || '未命名视频 '));
        nm.appendChild(el('span', 'sv-badge gray', '未分析'));
        nm.appendChild(el('span', 'sv-small', ' ' + fmtBytes(v.size_bytes) + (v.duration ? ' · ' + Number(v.duration).toFixed(2) + ' 秒' : '') +
          (v.width ? ' · ' + v.width + 'x' + v.height : '') + (v.fps ? ' · ' + Number(v.fps).toFixed(2) + ' fps' : '') + (v.codec ? ' · ' + v.codec : '')));
        if (v.sha256) nm.appendChild(el('div', 'sv-small sv-mono', 'SHA-256 ' + v.sha256));
        item.appendChild(nm);
        var act = el('button', 'act', '开始分析');
        act.onclick = function (ev) { ev.stopPropagation(); startAnalyze('', v.id); };
        item.appendChild(act);
        var del = el('button', 'act', '删除');
        del.onclick = async function (ev) {
          ev.stopPropagation();
          if (!window.confirm('确认删除视频《' + (v.name || '') + '》？')) return;
          var r = await svAction('surveil.video.delete', { id: v.id });
          if (!r.ok) { toastMsg('删除失败：' + (r.message || '')); return; }
          toastMsg('视频已删除'); S.currentId = ''; S.currentData = null; clear(detailBox); await refreshList();
        };
        item.appendChild(del);
        listBox.appendChild(item);
      });
    }

    /* ---------- 导入 ---------- */
    async function importPathOrIngest() {
      var val = (pathInp.value || '').trim();
      if (!val) { setStatus('请输入本地视频路径或入库文件 ID（ingested_id）', 'err'); return; }
      setStatus('正在导入监控视频…', '');
      var args = { case_id: S.caseId };
      if (/^(ing_|ingest_)/i.test(val)) args.ingested_id = val; else args.path = val;
      var r = await svAction('surveil.import', args);
      if (!active()) return;
      if (!r.ok) { setStatus('导入失败：' + (r.message || '未知错误'), 'err'); return; }
      pathInp.value = '';
      setStatus('导入成功：' + ((r.video && r.video.name) || '') + (r.video && r.video.duration ? ('（' + Number(r.video.duration).toFixed(2) + ' 秒，' + r.video.width + 'x' + r.video.height + '，编码 ' + (r.video.codec || '未知') + '）') : '（元信息将在分析时补全）'), 'ok');
      await refreshList();
      if (r.video && r.video.id) startAnalyze('', r.video.id);
    }
    async function uploadOne(file, idx, total) {
      setStatus('正在上传《' + file.name + '》' + (total > 1 ? '（' + (idx + 1) + '/' + total + '）' : '') + '…', '');
      setBar(0.001);
      var begin = await svAction('surveil.upload.begin', { name: file.name, case_id: S.caseId });
      if (!begin.ok) throw new Error('上传初始化失败：' + (begin.message || ''));
      var uid = begin.upload_id, CH = 1024 * 1024, off = 0;
      while (off < file.size) {
        var blob = file.slice(off, off + CH);
        var buf = await blob.arrayBuffer();
        var b64 = arrayBufToB64(buf);
        var cr = await svAction('surveil.upload.chunk', { upload_id: uid, data: b64 });
        if (!cr.ok) throw new Error('上传分块失败：' + (cr.message || ''));
        off += blob.size;
        setBar(off / Math.max(1, file.size));
      }
      var end = await svAction('surveil.upload.end', { upload_id: uid, case_id: S.caseId, name: file.name });
      if (!end.ok) throw new Error('上传完成但导入失败：' + (end.message || ''));
      return (end.video && end.video.id) || '';
    }
    async function uploadAndAnalyze(files) {
      var list = [];
      if (files && files.length !== undefined) { for (var i = 0; i < files.length; i++) list.push(files[i]); }
      else if (files) list.push(files);
      if (!list.length) return;
      var vids = [];
      try {
        for (var k = 0; k < list.length; k++) {
          var vid = await uploadOne(list[k], k, list.length);
          if (vid) vids.push(vid);
        }
      } catch (e) {
        setStatus('上传失败：' + (e && e.message ? e.message : e), 'err'); setBar(0); return;
      }
      if (!vids.length) { setStatus('未导入任何视频', 'err'); setBar(0); return; }
      if (vids.length === 1) {
        await refreshList();
        setStatus('已导入《' + list[0].name + '》，开始智能分析…', 'ok');
        startAnalyze('', vids[0]);
        return;
      }
      setStatus('已导入 ' + vids.length + ' 个视频，正在批量提交分析（并发上限 2，其余排队）…', 'ok');
      var r = await svAction('surveil.batch', { case_id: S.caseId, video_ids: vids });
      if (!r.ok) { setStatus('批量分析提交失败：' + (r.message || ''), 'err'); setBar(0); return; }
      setStatus('批量分析已提交 ' + (r.submitted || 0) + ' 个（跳过 ' + (r.skipped || 0) + ' 个）', 'ok');
      setBar(0);
      await refreshList(true);
      startBatchPoll();
      if (r.analysis_ids && r.analysis_ids.length) {
        S.currentId = r.analysis_ids[0];
        loadAnalysis(S.currentId, true);
      }
    }
    async function batchAnalyzeUnanalyzed() {
      var hasAn = {};
      S.analyses.forEach(function (a) { if (a.video_id) hasAn[a.video_id] = true; });
      var ids = S.videos.filter(function (v) { return !hasAn[v.id]; }).map(function (v) { return v.id; });
      if (!ids.length) { setStatus('没有未分析的视频', ''); return; }
      setStatus('正在批量提交 ' + ids.length + ' 个视频分析…', '');
      var r = await svAction('surveil.batch', { case_id: S.caseId, video_ids: ids });
      if (!r.ok) { setStatus('批量提交失败：' + (r.message || ''), 'err'); return; }
      setStatus('已批量提交 ' + (r.submitted || 0) + ' 个（跳过 ' + (r.skipped || 0) + ' 个）', 'ok');
      await refreshList(true);
      startBatchPoll();
    }

    /* ---------- 分析任务与轮询 ---------- */
    function stopPoll() { if (S.polling) { clearTimeout(S.polling); S.polling = null; } }
    async function startAnalyze(analysisId, videoId) {
      if (S.busy) { setStatus('当前有分析任务进行中，请稍候…', ''); return; }
      setStatus('提交分析任务…', '');
      var r = await svAction('surveil.analyze', analysisId ? { id: analysisId, case_id: S.caseId } : { video_id: videoId, case_id: S.caseId });
      if (!active()) return;
      if (!r.ok) { setStatus('启动分析失败：' + (r.message || ''), 'err'); return; }
      S.currentId = r.analysis_id || analysisId;
      S.busy = true;
      setStatus((r.message || '分析任务已提交') + '…', '');
      setBar(0.02);
      await refreshList(true);
      pollAnalysis(S.currentId);
    }
    async function pollAnalysis(aid) {
      if (!active() || !aid) { S.busy = false; return; }
      var r = await svAction('surveil.get', { id: aid });
      if (!active()) { S.busy = false; return; }
      if (!r.ok || !r.analysis) {
        setStatus('查询分析状态失败：' + ((r && r.message) || '分析记录不存在'), 'err');
        S.busy = false; setBar(0); stopPoll(); return;
      }
      S.currentData = r; S.currentId = aid;
      renderAnalysis(r);
      var st = r.analysis.status;
      if (st === 'done') {
        S.busy = false; setBar(1);
        setStatus('分析完成：' + clip(r.analysis.summary || '', 160), 'ok');
        setTimeout(function () { setBar(0); }, 1500);
        stopPoll();
        refreshList(true); refreshSuggestions();
      } else if (st === 'failed') {
        S.busy = false; setBar(0);
        setStatus('分析失败：' + (r.analysis.error || '未知错误'), 'err');
        stopPoll(); refreshList(true);
      } else {
        setStatus(stageLabel(r.analysis.stage) + '… ' + Math.round((Number(r.analysis.progress) || 0) * 100) + '%', '');
        setBar(Math.max(0.03, Number(r.analysis.progress) || 0.03));
        stopPoll();
        S.polling = setTimeout(function () { pollAnalysis(aid); }, 1800);
      }
    }
    async function loadAnalysis(aid, silent) {
      var r = await svAction('surveil.get', { id: aid });
      if (!active()) return;
      if (!r.ok) {
        if (!silent) setStatus('读取分析详情失败：' + (r.message || ''), 'err');
        return;
      }
      S.currentId = aid; S.currentData = r;
      renderAnalysis(r);
      if (r.analysis && r.analysis.status !== 'done' && r.analysis.status !== 'failed') {
        S.busy = true; pollAnalysis(aid);
      }
    }

    /* ---------- 帧图片懒加载 ---------- */
    function loadFrameInto(aid, idx, imgEl, frameKey) {
      var cache = S.frameCache[aid] || {};
      if (cache[idx]) { imgEl.src = cache[idx]; return; }
      imgEl.src = '';
      svAction('surveil.frame', { analysis_id: aid, idx: idx, frame_id: frameKey || '' }).then(function (r) {
        if (r && r.ok && r.data_url) {
          cache[idx] = r.data_url; S.frameCache[aid] = cache;
          imgEl.src = r.data_url;
        }
      });
    }
    function openFrameModal(aid, frame) {
      var ov = openOverlay(function (modal) {
        modal.appendChild(el('div', 'mm-title', '证据帧 · ' + fmtSec((frame.sec || 0) + 0.001) + '（第 ' + frame.idx + ' 帧 · ' + (frame.reason || '') + '）'));
        var img = el('img');
        img.alt = '监控证据帧';
        modal.appendChild(img);
        var meta = el('div', 'sv-small');
        var an = (S.currentData && S.currentData.analysis) || {};
        var tl0 = (an.extra && an.extra.timeline) || null;
        var abs0 = fmtAbsAt(tl0, frame.sec);
        meta.textContent = '来源：监控分析 ' + aid + ' · 视频《' + (an.video_name || '') + '》 · 帧时间 ' + Number(frame.sec || 0).toFixed(2) +
          ' 秒' + (abs0 ? '（绝对时间 ' + abs0 + '）' : '') + ' · 分辨率 ' + (frame.width || '?') + 'x' + (frame.height || '?') +
          ' · 采样原因 ' + reasonLabel(frame.reason) +
          ' · 帧 SHA-256 ' + (frame.sha256 || '—') + ' · 视频 SHA-256 ' + (an.sha256 || '');
        modal.appendChild(meta);
        var btnRow = el('div', 'sv-row');
        btnRow.style.marginTop = '8px';
        var act2 = el('button', 'act', '导出大图');
        act2.onclick = function () {
          var cache = S.frameCache[aid] || {};
          var url = cache[frame.idx] || img.src;
          if (!url) return;
          try {
            var a = document.createElement('a');
            a.href = url; a.download = 'surveil_' + aid + '_' + frame.idx + '.jpg';
            document.body.appendChild(a); a.click(); document.body.removeChild(a);
          } catch (e) { toastMsg('当前环境不支持直接下载，请长按/右键保存'); }
        };
        btnRow.appendChild(act2);
        modal.appendChild(btnRow);
        loadFrameInto(aid, frame.idx, img, frame.id);
      });
      return ov;
    }

    /* ---------- 渲染分析详情 ---------- */
    function renderAnalysis(data) {
      clear(detailBox);
      var a = data.analysis;
      if (!a) {
        detailBox.appendChild(el('div', 'sv-small', data.message || '该视频尚未分析，请点击「开始分析」。'));
        return;
      }
      var aid = a.id;
      var headCard = el('div', 'sv-card');
      var h1 = el('div', 'sv-head');
      h1.appendChild(el('div', 'mm-title', '分析结果：《' + (a.video_name || '未命名') + '》'));
      var bRe = el('button', 'act', '重新分析');
      bRe.onclick = function () {
        if (!window.confirm('重新分析将清除该分析现有事件/关联并重新调用视觉 AI（可能需要数十秒），是否继续？')) return;
        startAnalyze(aid, a.video_id);
      };
      var bDel = el('button', 'act', '删除分析');
      bDel.onclick = async function () {
        if (!window.confirm('确认删除该分析及其全部事件/片段/关联/证据帧文件？（视频保留）')) return;
        stopPoll();
        var r = await svAction('surveil.delete', { id: aid });
        if (!r.ok) { toastMsg('删除失败：' + (r.message || '')); return; }
        toastMsg('分析已删除'); S.currentId = ''; S.currentData = null; S.busy = false; clear(detailBox); await refreshList();
      };
      var bExpJ = el('button', 'act', '导出JSON');
      var bExpM = el('button', 'act', '导出Markdown');
      var bExpH = el('button', 'act', '导出HTML');
      var bExpP = el('button', 'act', '导出PDF');
      bExpJ.onclick = function () { exportReport(aid, 'json'); };
      bExpM.onclick = function () { exportReport(aid, 'md'); };
      bExpH.onclick = function () { exportReport(aid, 'html'); };
      bExpP.onclick = function () { exportReport(aid, 'pdf'); };
      if (a.status === 'done') {
        h1.appendChild(bExpJ); h1.appendChild(bExpM); h1.appendChild(bExpH); h1.appendChild(bExpP);
      }
      h1.appendChild(bRe); h1.appendChild(bDel);
      headCard.appendChild(h1);
      var exAll = a.extra || {};
      var tlAll = exAll.timeline || null;

      var badges = el('div', 'sv-row');
      badges.appendChild(el('span', 'sv-badge ' + (a.status === 'done' ? 'green' : (a.status === 'failed' ? 'red' : (a.status === 'cancelled' ? 'gray' : 'amber'))), '状态：' + statusLabel(a.status) + (a.status === 'running' ? (' / ' + stageLabel(a.stage)) : '')));
      if (a.risk_level) badges.appendChild(el('span', 'sv-badge ' + (riskLabel(a.risk_level) === '高' ? 'red' : (riskLabel(a.risk_level) === '中' ? 'amber' : 'green')), '风险：' + riskLabel(a.risk_level) + '（' + Math.round(Number(a.risk_score) || 0) + '/100）'));
      if (a.engine) badges.appendChild(el('span', 'sv-badge gray', '引擎：' + a.engine));
      if (exAll.quality) {
        var q0 = exAll.quality;
        badges.appendChild(el('span', 'sv-badge ' + (Number(q0.score) < 70 ? 'amber' : 'gray'), '画质 ' + Math.round(Number(q0.score) || 0) + '/100'));
        (q0.flags || []).forEach(function (fl) {
          var code = flagCode(fl);
          if (code === 'static_scene') return;
          badges.appendChild(el('span', 'sv-badge amber', qualityFlagLabel(code)));
        });
      }
      if (exAll.timeline && exAll.timeline.osd_present) {
        badges.appendChild(el('span', 'sv-badge ' + ((exAll.timeline.osd_consistent) ? 'green' : 'amber'), 'OSD ' + (exAll.timeline.osd_start || '') + (exAll.timeline.osd_consistent ? '（首末一致）' : (exAll.timeline.osd_time_jump ? '（疑似时间跳变）' : '（单锚点未校验）'))));
      }
      if (exAll.mesh_mode) badges.appendChild(el('span', 'sv-badge gray', '模式：' + (exAll.mesh_mode === 'grid' ? '网格拼图单次' : (exAll.mesh_mode === 'mixed' ? '网格+逐帧' : '逐帧')) + ' · 视觉调用 ' + (Number(exAll.vision_calls) || 0) + ' 次（缓存 ' + (Number(exAll.vision_cached) || 0) + ' 帧）'));
      if (a.evidence_id) badges.appendChild(el('span', 'sv-badge', '证据：' + ((data.evidence && data.evidence.code) || a.evidence_id)));
      headCard.appendChild(badges);
      if (exAll.timeline && (exAll.timeline.osd_present || exAll.timeline.container_created_at)) {
        var tline = el('div', 'sv-small');
        var tl = exAll.timeline;
        tline.textContent = '时间轴：OSD 起始 ' + (tl.osd_start || '未识别') + '（来源 ' + (tl.osd_source || '无') + '）' +
          ' · 首末一致 ' + (tl.osd_consistent ? '是' : '未校验') + ' · 时间跳变 ' + (tl.osd_time_jump ? ('疑似 ' + Number(tl.osd_jump_sec || 0).toFixed(1) + 's') : '无') +
          ' · 容器创建时间 ' + (tl.container_created_at || '未提供');
        var tfl = (tl.flags || []).map(flagCode).filter(function (c) { return c && c !== 'osd_consistent'; });
        if (tfl.length) tline.textContent += ' · 标记：' + tfl.map(qualityFlagLabel).join('、');
        headCard.appendChild(tline);
      }
      var metaLine = el('div', 'sv-small',
        '时长 ' + Number(a.duration || 0).toFixed(2) + ' 秒 · ' + (a.width || '?') + 'x' + (a.height || '?') + ' · ' + Number(a.fps || 0).toFixed(2) +
        ' fps · 编码 ' + (a.codec || '未知') + ' · ' + (a.frame_count || 0) + ' 帧 · ' + fmtBytes(a.size_bytes) +
        ' · 人员最多 ' + (a.people_max || 0) + ' · 车辆 ' + (a.vehicles_count || 0) + ' · 车牌 ' + (a.plates_count || 0));
      headCard.appendChild(metaLine);
      if (a.sha256) headCard.appendChild(el('div', 'sv-small sv-mono', '视频 SHA-256：' + a.sha256));
      if (a.error) headCard.appendChild(el('div', 'sv-status err', '错误：' + a.error));
      if (a.status === 'running' || a.status === 'queued') {
        headCard.appendChild(el('div', 'sv-small', '正在执行：' + stageLabel(a.stage) + '（进度 ' + Math.round((Number(a.progress) || 0) * 100) + '%）— 可等待自动刷新，关闭面板不影响后台任务'));
      }
      detailBox.appendChild(headCard);

      if (a.status !== 'done') return;

      /* 摘要 */
      if (a.summary) {
        var sc = el('div', 'sv-card');
        sc.appendChild(el('div', 'mm-title', '视频整体摘要'));
        var p = el('div', '', a.summary); p.style.whiteSpace = 'pre-wrap'; p.style.lineHeight = '1.6';
        sc.appendChild(p);
        var kws = Array.isArray(a.keywords) ? a.keywords : [];
        if (kws.length) {
          var kr = el('div', 'sv-row');
          kr.style.marginTop = '6px';
          kws.forEach(function (k) { kr.appendChild(el('span', 'sv-badge', k)); });
          sc.appendChild(kr);
        }
        var ex = a.extra || {};
        if (ex.clues && ex.clues.length) {
          sc.appendChild(el('div', 'sv-small', '侦查线索：' + ex.clues.map(function (c) { return clip(c, 160); }).join('；')));
        }
        if (ex.suggestions && ex.suggestions.length) {
          sc.appendChild(el('div', 'sv-small', '建议：' + ex.suggestions.map(function (c) { return clip(c, 140); }).join('；')));
        }
        if (ex.missing_periods && ex.missing_periods.length) {
          sc.appendChild(el('div', 'sv-small', '缺失监控时段建议调取：' + ex.missing_periods.map(function (c) { return clip(c, 140); }).join('；')));
        }
        detailBox.appendChild(sc);
      }

      /* 关键帧时间轴 */
      var frames = Array.isArray(data.frames) ? data.frames : [];
      var fcard = el('div', 'sv-card');
      fcard.appendChild(el('div', 'mm-title', '关键帧时间轴（证据帧 · 点击查看大图）'));
      if (!frames.length) fcard.appendChild(el('div', 'sv-frames-empty', '暂无证据帧'));
      else {
        var tl = el('div', 'sv-timeline');
        frames.forEach(function (fr) {
          var f = el('div', 'sv-frame');
          f.dataset.sec = String(fr.sec || 0);
          var img = el('img');
          img.alt = 'frame';
          f.appendChild(img);
          var cap = el('div', 'cap');
          cap.appendChild(el('span', '', fmtSec((fr.sec || 0) + 0.001)));
          cap.appendChild(el('span', '', reasonLabel(fr.reason)));
          f.appendChild(cap);
          var fi = fr.info || {};
          var absF = fmtAbsAt(tlAll, fr.sec);
          f.title = '秒：' + Number(fr.sec || 0).toFixed(2) + (absF ? ' · 绝对 ' + absF : '') +
            ' · 运动 ' + (Number(fi.motion) || 0).toFixed(3) + ' · 清晰度 ' + Math.round(Number(fi.sharpness) || 0) +
            ' · 亮度 ' + Math.round(Number(fi.brightness) || 0) + ' · 帧SHA ' + (fr.sha256 || '').slice(0, 12);
          f.onclick = function () { openFrameModal(aid, fr); };
          tl.appendChild(f);
          loadFrameInto(aid, fr.idx, img, fr.id);
        });
        fcard.appendChild(tl);
      }
      detailBox.appendChild(fcard);

      /* 事件列表 */
      var events = Array.isArray(data.events) ? data.events : [];
      var ecard = el('div', 'sv-card');
      ecard.appendChild(el('div', 'mm-title', '按时间段事件（可编辑 / 删除 / 确认 / 生成标注）'));
      if (!events.length) ecard.appendChild(el('div', 'sv-small', '未聚合出事件（可能模型未返回事件或画面无有效内容）'));
      events.forEach(function (ev, idx) {
        ecard.appendChild(renderEventCard(aid, ev, idx, data));
      });
      detailBox.appendChild(ecard);

      /* 车牌 */
      var plates = Array.isArray(data.plates) ? data.plates : [];
      if (plates.length) {
        var plcard = el('div', 'sv-card');
        plcard.appendChild(el('div', 'mm-title', '车辆与车牌线索'));
        var tb = el('table', 'sv-table');
        tb.innerHTML = '<tr><th>车牌</th><th>车型</th><th>颜色</th><th>出现时间</th><th>置信度</th></tr>';
        plates.forEach(function (pl) {
          var tr = el('tr');
          tr.appendChild(el('td', '', pl.plate_no || ''));
          tr.appendChild(el('td', '', pl.vehicle_type || '—'));
          tr.appendChild(el('td', '', pl.color || '—'));
          tr.appendChild(el('td', '', fmtSec((pl.start_sec || 0) + 0.001) + ' (' + Number(pl.start_sec || 0).toFixed(1) + 's)'));
          tr.appendChild(el('td', '', Math.round((Number(pl.confidence) || 0) * 100) + '%'));
          tb.appendChild(tr);
        });
        plcard.appendChild(tb);
        detailBox.appendChild(plcard);
      }

      /* 关联案件实体 */
      detailBox.appendChild(renderLinksCard(aid, a, data));

      /* 关键片段 */
      var segs = Array.isArray(data.segments) ? data.segments : [];
      if (segs.length) {
        var gcard = el('div', 'sv-card');
        gcard.appendChild(el('div', 'mm-title', '关键片段（起止秒）'));
        segs.forEach(function (sg) {
          var row = el('div', 'sv-linkrow');
          row.appendChild(el('span', 'sv-badge gray', fmtSec(sg.start_sec || 0) + ' - ' + fmtSec(sg.end_sec || 0)));
          row.appendChild(el('span', 'sv-badge ' + (riskLabel(sg.risk) === '高' ? 'red' : (riskLabel(sg.risk) === '中' ? 'amber' : 'green')), '风险 ' + riskLabel(sg.risk)));
          row.appendChild(el('span', '', (sg.label || '片段') + '：' + clip(sg.summary || '', 160)));
          gcard.appendChild(row);
        });
        detailBox.appendChild(gcard);
      }
    }

    /* ---------- 事件卡片 ---------- */
    function renderEventCard(aid, ev, idx, data) {
      var card = el('div', 'sv-ev');
      var row1 = el('div', 'row1');
      row1.appendChild(el('span', 'sv-badge gray', '#' + (idx + 1) + ' ' + fmtSec(ev.start_sec || 0) + '-' + fmtSec((ev.end_sec || ev.start_sec || 0)) +
        '（' + Number(ev.start_sec || 0).toFixed(1) + 's-' + Number(ev.end_sec || ev.start_sec || 0).toFixed(1) + 's）'));
      row1.appendChild(el('span', 'sv-badge ' + (riskLabel(ev.risk_level) === '高' ? 'red' : (riskLabel(ev.risk_level) === '中' ? 'amber' : 'green')), '风险 ' + riskLabel(ev.risk_level)));
      row1.appendChild(el('span', 'sv-badge ' + (ev.status === 'confirmed' ? 'green' : 'amber'), ev.status === 'confirmed' ? '已确认' : (ev.status === 'ignored' ? '已忽略' : '待确认')));
      row1.appendChild(el('span', 'sv-badge gray', '置信 ' + Math.round((Number(ev.confidence) || 0) * 100) + '%'));
      if (ev.review) row1.appendChild(el('span', 'sv-badge red', '建议人工复核'));
      if (ev.edited) row1.appendChild(el('span', 'sv-badge', '人工修订'));
      if (ev.occurred_at) row1.appendChild(el('span', '', '发生时间：' + ev.occurred_at));
      if (ev.location) row1.appendChild(el('span', '', '地点：' + ev.location));
      card.appendChild(row1);
      card.appendChild(el('div', 'desc', ev.description || '（无描述）'));
      if (ev.anomaly) card.appendChild(el('div', 'meta', '异常/可疑：' + ev.anomaly));
      if (ev.actions) card.appendChild(el('div', 'meta', '动作：' + ev.actions));
      if (ev.visible_text) card.appendChild(el('div', 'meta', '画面文字：' + ev.visible_text));
      if (ev.persons && ev.persons.length) {
        var pdesc = ev.persons.map(function (p) {
          var cloth = Array.isArray(p.clothing) ? p.clothing.map(function (c) {
            return (typeof c === 'string') ? c : ((c.color || '') + (c.item || '') + (c.detail ? '(' + c.detail + ')' : ''));
          }).join('、') : '';
          return (p.count ? p.count + '人 ' : '') + (cloth ? '衣着：' + cloth : '') + (Array.isArray(p.features) && p.features.length ? ' 特征：' + p.features.join('、') : '') +
            (Array.isArray(p.actions) && p.actions.length ? ' 动作：' + p.actions.join('、') : '');
        }).join(' | ');
        card.appendChild(el('div', 'meta', '人员：' + clip(pdesc, 240)));
      }
      if (ev.vehicles && ev.vehicles.length) {
        var vdesc = ev.vehicles.map(function (v) {
          return (v.type || '车辆') + (v.color ? '/' + v.color : '') + (v.plate ? ' 车牌 ' + v.plate : ' 车牌未读出');
        }).join('；');
        card.appendChild(el('div', 'meta', '车辆：' + clip(vdesc, 200)));
      }
      if (ev.objects && ev.objects.length) card.appendChild(el('div', 'meta', '物品：' + clip(ev.objects.map(function (o) { return typeof o === 'string' ? o : JSON.stringify(o); }).join('、'), 200)));
      if (ev.tags && ev.tags.length) {
        var tr = el('div', 'row1'); tr.style.marginTop = '4px';
        ev.tags.forEach(function (t) { tr.appendChild(el('span', 'sv-badge gray', t)); });
        card.appendChild(tr);
      }
      if (ev.evidence_frames && ev.evidence_frames.length) {
        card.appendChild(el('div', 'sv-small', '证据帧序号：' + ev.evidence_frames.join('、') + (ev.source_frame >= 0 ? '（主帧 ' + ev.source_frame + '）' : '')));
      }
      var linked = Array.isArray(ev.linked) ? ev.linked : [];
      if (linked.length) {
        var lr = el('div', 'meta');
        lr.textContent = '已关联：' + linked.map(function (l) { return eventTypeLabel(l.entity_type) + '「' + (l.entity_name || '') + '」(' + (l.relation || '') + ')'; }).join('；');
        card.appendChild(lr);
      }
      var acts = el('div', 'acts');
      var bEdit = el('button', 'act', '修改');
      var bDel = el('button', 'act', '删除');
      var bConf = el('button', 'act', '确认事件');
      var bAnchor = el('button', 'act', '生成监控帧标注');
      var eventsAll = (data && data.events) || [];
      var bSplit = el('button', 'act', '拆分');
      bSplit.onclick = async function () {
        var s0 = Number(ev.start_sec) || 0, e0 = Number(ev.end_sec) || s0;
        var mid = ((s0 + e0) / 2).toFixed(2);
        var v = window.prompt('在视频第几秒处拆分该事件？（' + s0.toFixed(2) + 's ~ ' + e0.toFixed(2) + 's）', mid);
        if (v === null) return;
        var sec = parseFloat(v);
        if (isNaN(sec)) { toastMsg('请输入有效秒数'); return; }
        var r = await svAction('surveil.event.split', { id: ev.id, sec: sec });
        if (!r.ok) { toastMsg('拆分失败：' + (r.message || '')); return; }
        toastMsg(r.message || '事件已拆分');
        await loadAnalysis(aid, true); refreshSuggestions();
      };
      var bMerge = null;
      if (idx + 1 < eventsAll.length) {
        bMerge = el('button', 'act', '合并到下一事件');
        bMerge.onclick = async function () {
          if (!window.confirm('将该事件与下一条事件合并为一条？（起止时间取并集，描述/人员/车辆/证据帧合并去重）')) return;
          var r = await svAction('surveil.event.merge', { ids: [ev.id, eventsAll[idx + 1].id] });
          if (!r.ok) { toastMsg('合并失败：' + (r.message || '')); return; }
          toastMsg(r.message || '事件已合并');
          await loadAnalysis(aid, true); refreshSuggestions();
        };
      }
      bConf.onclick = async function () {
        var r = await svAction('surveil.event.update', { id: ev.id, status: ev.status === 'confirmed' ? 'pending' : 'confirmed' });
        if (!r.ok) { toastMsg('操作失败：' + (r.message || '')); return; }
        await loadAnalysis(aid, true); toastMsg('事件状态已更新');
      };
      bAnchor.onclick = async function () {
        if (!window.confirm('将以该事件对应证据帧创建标注锚点（不指定空间位置，状态为待落位，需在3D现场人工确认位置）。是否继续？')) return;
        var args = { analysis_id: aid, event_id: ev.id };
        if (ev.source_frame >= 0) args.frame_idx = ev.source_frame;
        var r = await svAction('surveil.anchor.confirm', args);
        if (!r.ok) { toastMsg('创建标注失败：' + (r.message || '')); return; }
        toastMsg(r.message || '已创建监控帧标注');
      };
      bDel.onclick = async function () {
        if (!window.confirm('确认删除该事件？（同时删除其关联并写入案件时间线）')) return;
        var r = await svAction('surveil.event.delete', { id: ev.id });
        if (!r.ok) { toastMsg('删除失败：' + (r.message || '')); return; }
        await loadAnalysis(aid, true); refreshSuggestions(); toastMsg('事件已删除');
      };
      acts.appendChild(bEdit); acts.appendChild(bDel); acts.appendChild(bConf); acts.appendChild(bAnchor);
      if (bMerge) acts.appendChild(bMerge);
      acts.appendChild(bSplit);
      card.appendChild(acts);
      /* 编辑表单（隐藏） */
      var form = el('div');
      form.style.display = 'none';
      form.style.marginTop = '8px';
      var ta = el('textarea', 'sv-ta'); ta.value = ev.description || ''; ta.placeholder = '事件描述（谁在何时何地做了什么）';
      var r2 = el('div', 'sv-row');
      var stI = el('input', 'sv-input'); stI.type = 'number'; stI.step = '0.1'; stI.placeholder = '起始秒'; stI.value = Number(ev.start_sec || 0).toFixed(2); stI.style.minWidth = '90px';
      var enI = el('input', 'sv-input'); enI.type = 'number'; enI.step = '0.1'; enI.placeholder = '结束秒'; enI.value = Number(ev.end_sec != null ? ev.end_sec : (ev.start_sec || 0)).toFixed(2); enI.style.minWidth = '90px';
      var occ = el('input', 'sv-input'); occ.placeholder = '发生时间（如 2026-12-22 15:26:46）'; occ.value = ev.occurred_at || '';
      var loc = el('input', 'sv-input'); loc.placeholder = '地点/机位'; loc.value = ev.location || '';
      r2.appendChild(stI); r2.appendChild(enI); r2.appendChild(occ); r2.appendChild(loc);
      var r3 = el('div', 'sv-row');
      var tagsI = el('input', 'sv-input'); tagsI.placeholder = '标签（逗号分隔）'; tagsI.value = (ev.tags || []).join(',');
      var anomI = el('input', 'sv-input'); anomI.placeholder = '异常/可疑（可留空）'; anomI.value = ev.anomaly || '';
      var riskS = el('select', 'sv-select');
      ['low', 'medium', 'high'].forEach(function (v) {
        var o = el('option', '', v === 'low' ? '低风险' : (v === 'medium' ? '中风险' : '高风险'));
        o.value = v;
        if (riskLabel(ev.risk_level) === riskLabel(v)) o.selected = true;
        riskS.appendChild(o);
      });
      r3.appendChild(tagsI); r3.appendChild(anomI); r3.appendChild(riskS);
      var r4 = el('div', 'sv-row');
      var bSave = el('button', 'act', '保存修改');
      var bCancel = el('button', 'act', '取消');
      bCancel.onclick = function () { form.style.display = 'none'; };
      bSave.onclick = async function () {
        var rr = await svAction('surveil.event.update', {
          id: ev.id, description: ta.value, occurred_at: occ.value, location: loc.value,
          tags: tagsI.value, anomaly: anomI.value, risk_level: riskS.value,
          start_sec: parseFloat(stI.value), end_sec: parseFloat(enI.value)
        });
        if (!rr.ok) { toastMsg('保存失败：' + (rr.message || '')); return; }
        toastMsg('事件已保存');
        await loadAnalysis(aid, true); refreshSuggestions();
      };
      r4.appendChild(bSave); r4.appendChild(bCancel);
      form.appendChild(ta); form.appendChild(r2); form.appendChild(r3); form.appendChild(r4);
      card.appendChild(form);
      bEdit.onclick = function () { form.style.display = form.style.display === 'none' ? 'block' : 'none'; };
      /* 点击事件时高亮对应时间范围的证据帧 */
      card.addEventListener('click', function (e) {
        if (e.target && e.target.tagName && e.target.tagName.toLowerCase() === 'button') return;
        try {
          Array.prototype.forEach.call(detailBox.querySelectorAll('.sv-frame'), function (f) {
            var sec = Number(f.dataset.sec || 0);
            f.classList.toggle('active', sec >= (ev.start_sec || 0) - 0.5 && sec <= (ev.end_sec || ev.start_sec || 0) + 0.5);
          });
        } catch (err) {}
      });
      return card;
    }

    /* ---------- 关联卡片 ---------- */
    function renderLinksCard(aid, a, data) {
      var card = el('div', 'sv-card');
      card.appendChild(el('div', 'mm-title', '关联案件实体（确认 / 取消关联 / 删除 / 手动添加 / 关联已有证据）'));
      var links = Array.isArray(data.links) ? data.links : [];
      if (!links.length) card.appendChild(el('div', 'sv-small', '暂无关联记录（分析完成后自动按规则+AI生成，可手动添加）'));
      links.forEach(function (lk) {
        var row = el('div', 'sv-linkrow');
        row.appendChild(el('span', 'sv-badge ' + (lk.status === 'confirmed' ? 'green' : (lk.status === 'rejected' ? 'gray' : 'amber')), statusLabel(lk.status)));
        row.appendChild(el('span', 'sv-badge', eventTypeLabel(lk.entity_type)));
        var txt = el('span', '');
        txt.style.flex = '1 1 200px';
        txt.textContent = (lk.entity_name || '(未命名)') + ' · ' + (lk.relation || '') + ' · 置信 ' + Math.round((Number(lk.confidence) || 0) * 100) + '%' +
          ' · ' + (lk.source === 'ai' ? 'AI推理' : (lk.source === 'manual' ? '人工' : (lk.source === 'system' ? '系统' : '规则'))) +
          (lk.basis ? ' · ' + clip(lk.basis, 120) : '');
        row.appendChild(txt);
        if (lk.status === 'pending') {
          var bOk = el('button', 'act', '确认');
          bOk.onclick = async function () {
            var r = await svAction('surveil.link.update', { id: lk.id, status: 'confirmed' });
            if (!r.ok) { toastMsg('失败：' + (r.message || '')); return; }
            await loadAnalysis(aid, true); refreshSuggestions(); toastMsg('关联已确认并写入案件时间线');
          };
          row.appendChild(bOk);
        }
        if (lk.status !== 'rejected') {
          var bRej = el('button', 'act', '取消关联');
          bRej.onclick = async function () {
            var r = await svAction('surveil.link.update', { id: lk.id, status: 'rejected' });
            if (!r.ok) { toastMsg('失败：' + (r.message || '')); return; }
            await loadAnalysis(aid, true); refreshSuggestions();
          };
          row.appendChild(bRej);
        }
        var bDelL = el('button', 'act', '删除');
        bDelL.onclick = async function () {
          if (!window.confirm('确认删除该关联记录？')) return;
          var r = await svAction('surveil.link.delete', { id: lk.id });
          if (!r.ok) { toastMsg('失败：' + (r.message || '')); return; }
          await loadAnalysis(aid, true); refreshSuggestions();
        };
        row.appendChild(bDelL);
        card.appendChild(row);
      });

      /* 关联已有证据 */
      var evRow = el('div', 'sv-row');
      evRow.style.marginTop = '8px';
      var evSel = el('select', 'sv-select');
      evSel.appendChild(el('option', '', '选择案件已有证据…'));
      (S.ctx && S.ctx.evidence || []).forEach(function (e) {
        var o = el('option', '', (e.code || e.id) + ' · ' + clip(e.type || '', 10) + ' · ' + clip(e.description || '', 40));
        o.value = e.id;
        if (a.evidence_id === e.id) o.selected = true;
        evSel.appendChild(o);
      });
      var bAttach = el('button', 'act', '关联所选证据');
      bAttach.onclick = async function () {
        if (!evSel.value) { toastMsg('请先选择证据'); return; }
        var r = await svAction('surveil.evidence.attach', { analysis_id: aid, evidence_id: evSel.value });
        if (!r.ok) { toastMsg('关联失败：' + (r.message || '')); return; }
        toastMsg('已关联证据'); await loadAnalysis(aid, true);
      };
      evRow.appendChild(evSel); evRow.appendChild(bAttach);
      /* 当前证据 */
      if (a.evidence_id) {
        evRow.appendChild(el('span', 'sv-small', '当前关联证据：' + ((data.evidence && data.evidence.code) || a.evidence_id)));
      }
      card.appendChild(evRow);

      /* 手动添加关联 */
      var addRow = el('div', 'sv-row');
      var typeSel = el('select', 'sv-select');
      [['person', '案件人员'], ['evidence', '证据'], ['annotation', '现场标注'], ['case', '案件'], ['plate', '车牌'], ['lead', '待核实线索'], ['location', '地点']].forEach(function (p) {
        var o = el('option', '', p[1]); o.value = p[0]; typeSel.appendChild(o);
      });
      var entSel = el('select', 'sv-select');
      var nameInp = el('input', 'sv-input'); nameInp.placeholder = '对象名称（无实体列表时填写）';
      var relInp = el('input', 'sv-input'); relInp.placeholder = '关联关系（如 同一人/同一车/相同地点）';
      var bAdd = el('button', 'act', '手动添加关联');
      function refreshEntSel() {
        clear(entSel);
        var t = typeSel.value, arr = [];
        if (t === 'person') arr = (S.ctx && S.ctx.persons) || [];
        else if (t === 'evidence') arr = (S.ctx && S.ctx.evidence) || [];
        else if (t === 'annotation') arr = (S.ctx && S.ctx.annotations) || [];
        if (!arr.length) {
          entSel.style.display = 'none';
          return;
        }
        entSel.style.display = '';
        entSel.appendChild(el('option', '', '选择' + eventTypeLabel(t) + '…'));
        arr.forEach(function (x) {
          var o = el('option', '', (x.name || x.code || x.label || x.id));
          o.value = JSON.stringify({ id: x.id, name: x.name || x.code || x.label || x.id });
          entSel.appendChild(o);
        });
      }
      typeSel.onchange = refreshEntSel;
      refreshEntSel();
      typeSel.onchange();
      bAdd.onclick = async function () {
        var eid = '', ename = (nameInp.value || '').trim();
        if (entSel.style.display !== 'none' && entSel.value) {
          try { var j = JSON.parse(entSel.value); eid = j.id || ''; ename = j.name || ename; } catch (e) {}
        }
        if (typeSel.value === 'case') { eid = S.caseId; if (!ename) ename = (S.ctx && S.ctx.case && S.ctx.case.title) || S.caseId; }
        if (!ename && !eid) { toastMsg('请选择对象或填写名称'); return; }
        if (!relInp.value) { toastMsg('请填写关联关系'); return; }
        var r = await svAction('surveil.link.add', {
          analysis_id: aid, entity_type: typeSel.value, entity_id: eid, entity_name: ename,
          relation: relInp.value, confidence: 0.8, basis: '人工添加', status: 'confirmed'
        });
        if (!r.ok) { toastMsg('添加失败：' + (r.message || '')); return; }
        nameInp.value = ''; relInp.value = '';
        toastMsg(r.message || '关联已添加'); await loadAnalysis(aid, true); refreshSuggestions();
      };
      addRow.appendChild(typeSel); addRow.appendChild(entSel); addRow.appendChild(nameInp); addRow.appendChild(relInp); addRow.appendChild(bAdd);
      card.appendChild(addRow);
      return card;
    }

    /* ---------- 导出报告 ---------- */
    async function exportReport(aid, format) {
      setStatus('正在生成 ' + format.toUpperCase() + ' 报告…', '');
      var r = await svAction('surveil.export', { id: aid, format: format });
      if (!active()) return;
      if (!r.ok) { setStatus('导出失败：' + (r.message || ''), 'err'); return; }
      setStatus('报告已生成：' + (r.filename || '') + '（SHA-256 ' + clip(r.sha256 || '', 16) + '…）', 'ok');
      if (format === 'pdf') {
        try { if (r.data_base64) downloadBlob(b64ToBlob(r.data_base64, 'application/pdf'), r.filename || ('surveil_report_' + aid + '.pdf')); } catch (e) { toastMsg('当前环境不支持直接下载 PDF，请在后端导出目录获取'); }
        openOverlay(function (modal) {
          modal.appendChild(el('div', 'mm-title', '报告导出：' + (r.filename || '')));
          modal.appendChild(el('div', 'sv-small', '格式 PDF · 大小 ' + fmtBytes(r.bytes || 0) + ' · 报告 SHA-256：' + (r.sha256 || '')));
          modal.appendChild(el('div', 'sv-small', 'PDF 已保存到后端导出目录（data/surveil/exports/），并尝试在浏览器下载；含溯源信息、画质/OSD时间轴、事件证据帧与帧 SHA-256。'));
          var row = el('div', 'sv-row'); row.style.marginTop = '8px';
          var bAgain = el('button', 'act', '再次下载');
          bAgain.onclick = function () { try { if (r.data_base64) downloadBlob(b64ToBlob(r.data_base64, 'application/pdf'), r.filename || 'surveil_report.pdf'); } catch (e) { toastMsg('下载失败'); } };
          row.appendChild(bAgain);
          modal.appendChild(row);
        });
        return;
      }
      var content = r.content || '';
      /* 尝试浏览器下载 */
      try {
        var blob = new Blob([content], { type: r.mime || 'text/plain;charset=utf-8' });
        var url = URL.createObjectURL(blob);
        var aEl = document.createElement('a');
        aEl.href = url; aEl.download = r.filename || ('surveil_report.' + format);
        document.body.appendChild(aEl); aEl.click(); document.body.removeChild(aEl);
        setTimeout(function () { try { URL.revokeObjectURL(url); } catch (e) {} }, 3000);
      } catch (e) {}
      openOverlay(function (modal) {
        modal.appendChild(el('div', 'mm-title', '报告导出：' + (r.filename || '')));
        modal.appendChild(el('div', 'sv-small', '格式 ' + format.toUpperCase() + ' · 报告 SHA-256：' + (r.sha256 || '')));
        var pre = el('div', 'sv-pre');
        pre.textContent = format === 'json' ? clip(content, 20000) : content;
        modal.appendChild(pre);
        var row = el('div', 'sv-row');
        row.style.marginTop = '8px';
        var bCopy = el('button', 'act', '复制内容');
        bCopy.onclick = function () {
          try {
            if (navigator.clipboard && navigator.clipboard.writeText) {
              navigator.clipboard.writeText(content).then(function () { toastMsg('已复制报告内容'); }, function () { toastMsg('复制失败，请手动选择文本'); });
            } else {
              var ta = document.createElement('textarea');
              ta.value = content; document.body.appendChild(ta); ta.select();
              try { document.execCommand('copy'); toastMsg('已复制报告内容'); } catch (e) { toastMsg('复制失败'); }
              document.body.removeChild(ta);
            }
          } catch (e) { toastMsg('复制失败'); }
        };
        var bAgain = el('button', 'act', '再次下载');
        bAgain.onclick = function () {
          try {
            var blob = new Blob([content], { type: r.mime || 'text/plain;charset=utf-8' });
            var url = URL.createObjectURL(blob);
            var a2 = document.createElement('a'); a2.href = url; a2.download = r.filename || ('surveil_report.' + format);
            document.body.appendChild(a2); a2.click(); document.body.removeChild(a2);
          } catch (e) { toastMsg('当前环境不支持直接下载，请使用复制内容'); }
        };
        row.appendChild(bCopy); row.appendChild(bAgain);
        modal.appendChild(row);
      });
    }

    /* ---------- 跨视频轨迹与时空碰撞 ---------- */
    async function openCross() {
      setStatus('正在执行多路视频轨迹合并与时空碰撞…', '');
      var r = await svAction('surveil.cross', { case_id: S.caseId });
      if (!active()) return;
      if (!r.ok) { setStatus('跨视频分析失败：' + (r.message || ''), 'err'); return; }
      setStatus('跨视频分析完成：' + (r.analysis_count || 0) + ' 路视频，新增关联 ' + (r.links_added || 0) + ' 条', 'ok');
      refreshSuggestions();
      openOverlay(function (modal) {
        modal.style.minWidth = '560px';
        modal.appendChild(el('div', 'mm-title', '多路视频轨迹合并与时空碰撞'));
        modal.appendChild(el('div', 'sv-small', '参与分析 ' + (r.analysis_count || 0) + ' 路 · 新增跨视频关联 ' + (r.links_added || 0) + ' 条'));
        var cols = Array.isArray(r.collisions) ? r.collisions : [];
        var reviewItems = Array.isArray(r.review_items) ? r.review_items : [];
        var trackList = Array.isArray(r.tracks) ? r.tracks : [];
        modal.appendChild(el('div', 'sv-small', '【时空碰撞】共 ' + cols.length + ' 项' + (reviewItems.length ? '，待核查 ' + reviewItems.length + ' 项' : '') + (trackList.length ? '，轨迹链 ' + trackList.length + ' 条' : '') + (cols.length ? '' : '（需至少两路视频含相同车牌/近似车牌/同车型颜色/衣着特征/相同地点/相似关键词/重复哈希/24h 内事件时间）')));
        function crossTypeText(c) {
          switch (c.type) {
            case 'plate': return '同车牌 ' + (c.plate_no || '');
            case 'plate_fuzzy': return '近似车牌（待核查） ' + (c.plate_no || '') + ' ↔ ' + (c.plate_other || '');
            case 'vehicle_attribute': return '车辆属性相似（待核查） ' + (c.vehicle || '') + '/' + (c.color || '');
            case 'person_attribute': return '人员衣着/特征相似（待核查）';
            case 'location': return '相同地点/机位（待核查） ' + (c.location || '');
            case 'keyword': return '共同关键词「' + (c.keyword || '') + '」';
            case 'time': return '时间衔接：' + (c.detail || '');
            case 'duplicate_video': return '同一视频重复分析';
            default: return String(c.type || '关联');
          }
        }
        cols.forEach(function (c) {
          var box = el('div', 'sv-card');
          var row = el('div', 'row1');
          row.appendChild(el('b', '', crossTypeText(c)));
          if (c.confidence) row.appendChild(el('span', 'sv-badge gray', '置信 ' + Math.round(Number(c.confidence) * 100) + '%'));
          if (c.review) row.appendChild(el('span', 'sv-badge red', '待人工核查'));
          box.appendChild(row);
          if (c.basis) box.appendChild(el('div', 'sv-small', '依据：' + clip(c.basis, 240)));
          var vids = Array.isArray(c.videos) ? c.videos : [];
          box.appendChild(el('div', 'sv-small', vids.map(function (v) {
            return '《' + (v.video_name || '?') + '》' + (v.occurred_at ? ' @ ' + v.occurred_at : (v.start_sec !== undefined ? ' ' + Number(v.start_sec).toFixed(1) + 's' : '')) + (v.location ? ' · ' + v.location : '');
          }).join(' ↔ ')));
          modal.appendChild(box);
        });
        if (reviewItems.length) {
          modal.appendChild(el('div', 'mm-title', '【待核查项】（线索非结论，需人工核实）'));
          reviewItems.forEach(function (it) {
            var row = el('div', 'sv-linkrow');
            row.appendChild(el('span', 'sv-badge amber', '待核查'));
            row.appendChild(el('span', '', '[' + it.type + '] ' + clip(it.basis || '', 160) + (it.suggestion ? ' → 建议：' + clip(it.suggestion, 120) : '') + (it.confidence ? '（置信 ' + Math.round(Number(it.confidence) * 100) + '%）' : '')));
            modal.appendChild(row);
          });
        }
        if (trackList.length) {
          modal.appendChild(el('div', 'mm-title', '【跨视频轨迹链】'));
          trackList.forEach(function (tr) {
            var box = el('div', 'sv-card');
            var row = el('div', 'row1');
            row.appendChild(el('b', '', tr.label || tr.key || '轨迹'));
            row.appendChild(el('span', 'sv-badge gray', '置信 ' + Math.round((Number(tr.confidence) || 0) * 100) + '%'));
            if (tr.review) row.appendChild(el('span', 'sv-badge red', '待核查'));
            box.appendChild(row);
            if (tr.basis) box.appendChild(el('div', 'sv-small', '依据：' + clip(tr.basis, 200)));
            var pts = Array.isArray(tr.points) ? tr.points : [];
            box.appendChild(el('div', 'sv-small', pts.map(function (p) {
              return '《' + (p.video_name || '?') + '》' + (p.occurred_at ? ' @ ' + p.occurred_at : '') + (p.sec !== undefined ? '（' + Number(p.sec).toFixed(1) + 's）' : '') + (p.location ? ' · ' + p.location : '');
            }).join(' → ')));
            modal.appendChild(box);
          });
        }
        var tl = Array.isArray(r.timeline) ? r.timeline : [];
        modal.appendChild(el('div', 'sv-small', '【合并轨迹时间线】共 ' + tl.length + ' 条事件'));
        var tb = el('table', 'sv-table');
        tb.innerHTML = '<tr><th>视频</th><th>发生时间</th><th>视频内时段</th><th>地点</th><th>事件</th><th>风险</th></tr>';
        tl.forEach(function (e) {
          var tr = el('tr');
          tr.appendChild(el('td', '', e.video_name || ''));
          tr.appendChild(el('td', '', e.occurred_at || '未知'));
          tr.appendChild(el('td', '', fmtSec(e.start_sec || 0) + '-' + fmtSec(e.end_sec || e.start_sec || 0)));
          tr.appendChild(el('td', '', e.location || '—'));
          tr.appendChild(el('td', '', clip(e.description || '', 100)));
          tr.appendChild(el('td', '', riskLabel(e.risk_level)));
          tb.appendChild(tr);
        });
        modal.appendChild(tb);
        var miss = Array.isArray(r.missing_periods) ? r.missing_periods : [];
        if (miss.length) modal.appendChild(el('div', 'sv-small', '【建议调取的缺失时段】' + miss.map(function (m) { return clip(m, 120); }).join('；')));
      });
    }

    /* ---------- 分析引擎 / 协同配置 ---------- */
    async function showCaps() {
      var r = await svAction('surveil.capabilities', {});
      if (!r.ok) { setStatus('读取分析引擎能力失败：' + (r.message || ''), 'err'); return; }
      var loc = r.local || {}, rem = r.remote || {};
      openOverlay(function (modal) {
        modal.style.minWidth = '520px';
        modal.appendChild(el('div', 'mm-title', '监控分析引擎与运行环境'));
        modal.appendChild(el('div', 'sv-small', '平台：' + (r.platform_label || r.platform) + ' · 视觉服务：' + (r.vision_configured ? '已配置' : '未配置（将无法进行视觉AI，请先在设置中配置视觉服务）')));
        modal.appendChild(el('div', 'sv-small', '本机引擎：' + (loc.available ? '可用' : '不可用') + ' — ' + (loc.note || '')));
        modal.appendChild(el('div', 'sv-small', '协同桌面：' + (rem.peer_url || '') + ' — ' + (rem.note || '')));
        var row = el('div', 'sv-row');
        row.style.marginTop = '8px';
        var inp = el('input', 'sv-input'); inp.value = rem.peer_url || ''; inp.placeholder = '协同桌面地址 如 http://192.168.200.18:8766';
        var bSave = el('button', 'act', '保存协同地址');
        bSave.onclick = async function () {
          var rr = await svAction('surveil.config', { peer_url: inp.value.trim() });
          if (!rr.ok) { toastMsg('保存失败：' + (rr.message || '')); return; }
          toastMsg('已保存协同桌面地址：' + rr.peer_url);
        };
        var bTest = el('button', 'act', '测试本机 Python 环境');
        bTest.onclick = async function () {
          var rr = await svAction('surveil.import', { case_id: S.caseId, path: '' });
          toastMsg(rr && rr.message ? rr.message : '');
        };
        row.appendChild(inp); row.appendChild(bSave);
        modal.appendChild(row);
        modal.appendChild(el('div', 'sv-small', '说明：双端均可用系统/OpenCV 解码并自适应选帧（场景/运动/清晰度/去重），3 帧以上默认把关键帧拼成网格图一次调用视觉模型（surveil_grid），失败自动回退逐帧；帧级 SHA-256 缓存避免重复调用；首末帧 OCR 构建 OSD 绝对时间轴并检测时间跳变；画质低/夜间/模糊/多人遮挡时自动降低置信并标注“建议人工复核”。鸿蒙端无本地解码结果时仍可把视频分块转发到协同桌面端分析后拉回本机落库关联。'));
      });
    }

    /* ---------- 事件绑定 ---------- */
    btnUpload.onclick = function () { fileInput.click(); };
    fileInput.onchange = function () {
      if (fileInput.files && fileInput.files.length) {
        var fl = [];
        for (var fi = 0; fi < fileInput.files.length; fi++) fl.push(fileInput.files[fi]);
        fileInput.value = '';
        uploadAndAnalyze(fl);
      }
    };
    btnPath.onclick = function () { importPathOrIngest(); };
    btnImportPath.onclick = function () { importPathOrIngest(); };
    btnRefresh.onclick = function () { refreshList(true); };
    btnCross.onclick = function () { openCross(); };
    btnBatch.onclick = function () { batchAnalyzeUnanalyzed(); };
    btnCaps.onclick = function () { showCaps(); };

    /* 初始加载：案件上下文 + 列表 */
    (async function init() {
      var cr = await svAction('surveil.case_context', { case_id: S.caseId });
      if (cr && cr.ok) S.ctx = cr;
      await refreshList();
      if (S.focusEvidenceId) {
        var found = S.analyses.filter(function (a) { return a.evidence_id === S.focusEvidenceId && a.status === 'done'; });
        if (found.length) { S.currentId = found[0].id; loadAnalysis(S.currentId); renderList(); }
      }
    })();

    wrap.__svDispose = function () { S.disposed = true; stopPoll(); if (S.batchPoll) { clearInterval(S.batchPoll); S.batchPoll = null; } };
    return wrap;
  }

  /* ---------------- 挂载入口 ---------------- */
  function attachCaseDetail(box, caseId, detail) {
    if (!box || !caseId) return null;
    try {
      if (box.querySelector && box.querySelector('.sv-panel[data-sv-case="' + escAttr(caseId) + '"]')) return null;
      var panel = createPanel(caseId, {});
      panel.dataset.svCase = String(caseId);
      box.appendChild(panel);
      return panel;
    } catch (e) { return null; }
  }
  function attachEvidenceDetail(box, evidenceId, detail) {
    if (!box) return null;
    var caseId = '';
    try {
      if (detail && typeof detail === 'object') caseId = detail.case_id || detail.caseId || '';
      if (!caseId && detail && detail.fields && detail.fields.case_id) caseId = detail.fields.case_id;
    } catch (e) {}
    if (!caseId) {
      try {
        if (box.querySelector && box.querySelector('.sv-panel[data-sv-evidence="' + escAttr(evidenceId) + '"]')) return null;
        var tip = el('div', 'meeting-media sv-panel');
        tip.dataset.svEvidence = String(evidenceId);
        tip.appendChild(el('div', 'mm-title', '监控视频智能分析'));
        tip.appendChild(el('div', 'sv-small', '当前证据详情未携带案件信息，请在案件详情中使用「监控视频智能分析」面板（将视频关联到本证据）。'));
        box.appendChild(tip);
        return tip;
      } catch (e2) { return null; }
    }
    try {
      if (box.querySelector && box.querySelector('.sv-panel[data-sv-case="' + escAttr(caseId) + '"]')) return null;
      var panel = createPanel(caseId, { focusEvidenceId: evidenceId });
      panel.dataset.svCase = String(caseId);
      panel.dataset.svEvidence = String(evidenceId);
      box.appendChild(panel);
      return panel;
    } catch (e3) { return null; }
  }

  window.XzInnovSurveil = {
    __sv: true,
    version: VERSION,
    attachCaseDetail: attachCaseDetail,
    attachEvidenceDetail: attachEvidenceDetail
  };
})();
