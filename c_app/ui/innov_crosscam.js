/* innov_crosscam.js - 犀照「跨镜轨迹串联（多路监控同主体时空链 · 可达性 · 大模型关联依据）」前端面板
 * 挂载：案件详情 → window.XzCrosscam.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/crosscam/link'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /crosscam/link -> XzCrosscamLink（只读计算）
 *      请求 { case_id?, observations?, window_minutes?, options? }；响应见 c_app/xz_crosscam.h
 * 输入：
 *   - 可选「手动观察 JSON」textarea（[ {...}, ... ] 或 {"observations":[...]}），示例按钮填入 4 条观察
 *     （3 个摄像头同主体：21:00 东门 -> 21:05 西门 可达 -> 21:06 远点不可达；另 1 条不同主体）；
 *   - 可选 window_minutes（时间窗，默认 180）与 max_gap_minutes（最大关联时间间隔，默认 120）；
 *   - 不填观察时按案件 id 只读汇总该案真实 DB 候选（事件/监控/线索）。
 * 展示：轨迹卡片（主体、置信、各镜点位序列 time/camera/place、关联依据、缺口）、links 可达性徽章与
 *       数值（时间差/距离/所需速度/解释/来源）、unlinked、summary、citations；加载/错误/空态如实显示；
 *       复制 JSON / 复制 Markdown / 导出 .md / 清空；「须人工复核原始监控」提示。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：buildPayload / parseManualJson / normalizeResult / buildMarkdown / safeFileName 等挂在 _core。 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzCrosscam && G.XzCrosscam.attachCaseDetail) return;

  var STYLE_ID = 'xzCrosscamStyle';
  var injected = false;

  var STATUS_META = {
    feasible: { label: '物理可达', cls: 'feasible' },
    tight: { label: '时间紧张', cls: 'tight' },
    impossible: { label: '物理不可达', cls: 'impossible' },
    unknown: { label: '无法判断', cls: 'unknown' }
  };
  var CONF_LABEL = { high: '高', medium: '中', low: '低' };
  var TYPE_LABEL = {
    obs: '人工观察', event: '案件事件', surveil: '监控分析', clue: '线索'
  };
  var SOURCE_LABEL = { rule: '规则判定', llm: '模型补充', merged: '规则+模型' };
  var MAX_TRACKS = 30;
  var MAX_LINKS = 200;
  var MAX_UNLINKED = 80;
  var MAX_CITS = 120;
  var MAX_GAPS = 8;
  var REVIEW_LINE = '本结果为 AI 辅助研判线索，须人工复核原始监控、时间戳与原始记录';

  var EXAMPLE_OBSERVATIONS = [
    { id: 'o1', camera: '东门监控', place: '东门', pos: [0, 0, 0], time: '2026-12-20 21:00:00',
      subject: '嫌疑人甲', appearance: '黑衣/口罩/身高175', source: '东门监控' },
    { id: 'o2', camera: '西门监控', place: '西门', pos: [0, 0, 300], time: '2026-12-20 21:05:00',
      subject: '嫌疑人甲', appearance: '黑衣/口罩/身高175', source: '西门监控' },
    { id: 'o3', camera: '北侧路口', place: '北侧路口', pos: [0, 0, 1500], time: '2026-12-20 21:06:00',
      subject: '嫌疑人甲', appearance: '黑衣/口罩/身高175', source: '北侧路口' },
    { id: 'o4', camera: '南门监控', place: '南门', pos: [0, 0, 50], time: '2026-12-20 21:02:00',
      subject: '李四', appearance: '白衣/背包', plate: '鲁B12345', source: '南门监控' }
  ];

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }

  function normNum(v) {
    if (typeof v === 'number' && !isNaN(v) && isFinite(v)) return v;
    return null;
  }
  function numText(v) {
    if (v == null || typeof v !== 'number' || isNaN(v)) return '未知';
    var r = Math.round(v * 1000) / 1000;
    return String(r);
  }
  function normStatus(s) {
    var t = trim(s).toLowerCase();
    if (STATUS_META[t]) return t;
    return 'unknown';
  }
  function statusLabel(s) { return STATUS_META[normStatus(s)].label; }
  function statusCls(s) { return STATUS_META[normStatus(s)].cls; }
  function normConf(s) {
    var t = trim(s).toLowerCase();
    if (CONF_LABEL[t]) return t;
    return 'low';
  }
  function confidenceLabel(s) { return CONF_LABEL[normConf(s)]; }
  function typeLabel(t) { var k = str(t); return TYPE_LABEL[k] ? TYPE_LABEL[k] : (k || '条目'); }
  function sourceLabel(s) { var k = str(s); return SOURCE_LABEL[k] ? SOURCE_LABEL[k] : (k || '未知'); }

  /* 解析手动观察 JSON 文本：支持数组或 {"observations":[...]}；返回 {ok, observations, error} */
  function parseManualJson(text) {
    var t = trim(text);
    var arr = null;
    var parsed = null;
    var out = [];
    var i;
    if (!t) return { ok: true, observations: [], error: '' };
    try { parsed = JSON.parse(t); }
    catch (e) {
      return { ok: false, observations: [], error: '手动观察不是合法 JSON：' + (e && e.message ? e.message : String(e)) };
    }
    if (isArr(parsed)) arr = parsed;
    else if (parsed && typeof parsed === 'object' && isArr(parsed.observations)) arr = parsed.observations;
    else return { ok: false, observations: [], error: '手动观察应为数组，或含 observations 数组的对象' };
    for (i = 0; i < arr.length; i++) {
      if (!arr[i] || typeof arr[i] !== 'object' || isArr(arr[i])) continue;
      out.push(arr[i]);
    }
    if (!out.length) return { ok: false, observations: [], error: '手动观察数组为空或没有有效对象' };
    return { ok: true, observations: out, error: '' };
  }

  /* 构造请求体：{case_id?, observations?, window_minutes?, options?}；手动 JSON 非法时抛 Error */
  function buildPayload(opts) {
    opts = opts || {};
    var cid = trim(opts.caseId != null ? opts.caseId : opts.case_id);
    var payload = {};
    var obs = null;
    var i, w, mg, raw;
    if (opts.observationsText != null && trim(opts.observationsText) !== '') {
      var pr = parseManualJson(opts.observationsText);
      if (!pr.ok) throw new Error(pr.error);
      obs = pr.observations;
    } else if (isArr(opts.observations)) {
      obs = opts.observations;
    }
    if (cid) payload.case_id = cid;
    if (obs && obs.length) payload.observations = obs;
    if (opts.windowMinutes != null && trim(opts.windowMinutes) !== '') {
      w = Number(opts.windowMinutes);
      if (!isNaN(w) && isFinite(w) && w >= 0) payload.window_minutes = Math.floor(w);
    }
    raw = opts.options || {};
    var o = {};
    var numKeys = ['max_gap_minutes', 'walk_mps', 'jog_mps', 'run_mps', 'drive_mps', 'same_place_radius'];
    if (opts.maxGapMinutes != null && trim(opts.maxGapMinutes) !== '') {
      mg = Number(opts.maxGapMinutes);
      if (!isNaN(mg) && isFinite(mg) && mg >= 0) o.max_gap_minutes = mg;
    }
    for (i = 0; i < numKeys.length; i++) {
      var k = numKeys[i];
      if (raw[k] != null && trim(raw[k]) !== '') {
        var n = Number(raw[k]);
        if (!isNaN(n) && isFinite(n) && n >= 0 && !(o[k] != null)) o[k] = n;
      }
    }
    var hasOpt = false;
    for (i = 0; i < numKeys.length; i++) { if (o[numKeys[i]] != null) { hasOpt = true; break; } }
    if (hasOpt) payload.options = o;
    return payload;
  }

  function normalizeSightings(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var s = arr[i];
      if (!s || typeof s !== 'object') continue;
      var id = trim(s.id);
      if (!id) continue;
      out.push({
        id: id,
        camera: trim(s.camera),
        time: trim(s.time),
        place: trim(s.place),
        quote: trim(s.quote)
      });
      if (out.length >= 30) break;
    }
    return out;
  }

  function normalizeTracks(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var tr = arr[i];
      if (!tr || typeof tr !== 'object') continue;
      var sightings = normalizeSightings(tr.sightings);
      if (!sightings.length) continue;
      var gaps = [];
      var graw = isArr(tr.gaps) ? tr.gaps : [];
      for (var g = 0; g < graw.length && gaps.length < MAX_GAPS; g++) {
        var gv = trim(graw[g]);
        if (gv) gaps.push(gv);
      }
      out.push({
        subject: trim(tr.subject) || '疑似同一主体',
        sightings: sightings,
        link_basis: trim(tr.link_basis),
        confidence: normConf(tr.confidence),
        gaps: gaps
      });
      if (out.length >= MAX_TRACKS) break;
    }
    return out;
  }

  function normalizeLinks(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var l = arr[i];
      if (!l || typeof l !== 'object') continue;
      var from = trim(l.from);
      var to = trim(l.to);
      if (!from || !to) continue;
      out.push({
        from: from,
        to: to,
        subject: trim(l.subject),
        status: normStatus(l.status),
        time_gap_s: normNum(l.time_gap_s),
        distance_m: normNum(l.distance_m),
        required_mps: normNum(l.required_mps),
        explanation: trim(l.explanation),
        source: trim(l.source),
        rule_status: trim(l.rule_status),
        transport: trim(l.transport)
      });
      if (out.length >= MAX_LINKS) break;
    }
    return out;
  }

  function normalizeUnlinked(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    var seen = {};
    for (var i = 0; i < arr.length; i++) {
      var u = arr[i];
      if (!u || typeof u !== 'object') continue;
      var id = trim(u.id);
      if (!id || seen[id]) continue;
      seen[id] = true;
      out.push({ id: id, reason: trim(u.reason) });
      if (out.length >= MAX_UNLINKED) break;
    }
    return out;
  }

  function normalizeCitations(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    var seen = {};
    for (var i = 0; i < arr.length; i++) {
      var c = arr[i];
      if (!c || typeof c !== 'object') continue;
      var ref = trim(c.ref_id);
      if (!ref || seen[ref]) continue;
      seen[ref] = true;
      out.push({
        ref_id: ref,
        type: trim(c.type) || 'item',
        title: trim(c.title) || ref,
        snippet: str(c.snippet)
      });
      if (out.length >= MAX_CITS) break;
    }
    return out;
  }

  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'crosscam_link', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'crosscam_link'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '跨镜轨迹串联失败')
      };
    }
    return {
      ok: true,
      tool: str(d.tool || 'crosscam_link'),
      case_id: str(d.case_id),
      observation_count: typeof d.observation_count === 'number' ? d.observation_count : 0,
      subject_count: typeof d.subject_count === 'number' ? d.subject_count : 0,
      tracks: normalizeTracks(d.tracks),
      links: normalizeLinks(d.links),
      unlinked: normalizeUnlinked(d.unlinked),
      summary: str(d.summary),
      citations: normalizeCitations(d.citations),
      ai_enhanced: d.ai_enhanced === true,
      ai_error: str(d.ai_error),
      candidate_count: typeof d.candidate_count === 'number' ? d.candidate_count : 0,
      requires_human_review: d.requires_human_review !== false
    };
  }

  function buildMarkdown(data) {
    data = data || {};
    var d = normalizeResult({ ok: true, tool: 'crosscam_link', case_id: data.case_id, observation_count: data.observation_count,
      subject_count: data.subject_count, tracks: data.tracks, links: data.links, unlinked: data.unlinked,
      summary: data.summary, citations: data.citations, ai_enhanced: data.ai_enhanced, ai_error: data.ai_error,
      candidate_count: data.candidate_count, requires_human_review: data.requires_human_review });
    if (d.ok === false) d = normalizeResult({ ok: true, tracks: [], links: [], unlinked: [], citations: [] });
    var lines = [];
    var i, j;
    lines.push('# 跨镜轨迹串联结果' + (d.case_id ? '（案件 ' + d.case_id + '）' : '（手动观察）'));
    lines.push('');
    lines.push('- 候选观察 ' + d.observation_count + ' 条，主体分组 ' + d.subject_count + ' 组，轨迹 ' + d.tracks.length +
      ' 条，关联链接 ' + d.links.length + ' 条，未关联 ' + d.unlinked.length + ' 条');
    if (d.summary) {
      lines.push('');
      lines.push('## 总结');
      lines.push(d.summary);
    }
    lines.push('');
    lines.push('## 疑似主体轨迹');
    if (!d.tracks.length) lines.push('- （无）');
    for (i = 0; i < d.tracks.length; i++) {
      var tr = d.tracks[i];
      lines.push('### ' + tr.subject + '（置信：' + confidenceLabel(tr.confidence) + '）');
      for (j = 0; j < tr.sightings.length; j++) {
        var s = tr.sightings[j];
        lines.push('- ' + (s.time || '时间未知') + ' ｜ ' + (s.camera || '镜头未知') + ' ｜ ' + (s.place || '地点未知') + '（' + s.id + '）' + (s.quote ? '：' + s.quote : ''));
      }
      if (tr.link_basis) lines.push('- 关联依据：' + tr.link_basis);
      if (tr.gaps.length) lines.push('- 缺口/待调取：' + tr.gaps.join('；'));
      lines.push('');
    }
    lines.push('## 可达性链接');
    if (!d.links.length) lines.push('- （无）');
    for (i = 0; i < d.links.length; i++) {
      var l = d.links[i];
      lines.push('- ' + l.from + ' → ' + l.to + ' 【' + statusLabel(l.status) + '】' +
        (l.subject ? ' 主体 ' + l.subject : '') +
        ' ｜ 时间差 ' + numText(l.time_gap_s) + ' 秒 ｜ 距离 ' + numText(l.distance_m) + ' 米 ｜ 所需速度 ' + numText(l.required_mps) + ' m/s' +
        (l.transport ? ' ｜ ' + l.transport : '') +
        (l.source ? ' ｜ 来源 ' + sourceLabel(l.source) : '') +
        (l.explanation ? '：' + l.explanation : ''));
    }
    lines.push('');
    lines.push('## 未关联观察');
    if (!d.unlinked.length) lines.push('- （无）');
    for (i = 0; i < d.unlinked.length; i++) lines.push('- ' + d.unlinked[i].id + '：' + (d.unlinked[i].reason || '未说明原因'));
    lines.push('');
    lines.push('## 引用（真实候选回填）');
    if (!d.citations.length) lines.push('- （无）');
    for (i = 0; i < d.citations.length; i++) {
      var ct = d.citations[i];
      lines.push('- [' + typeLabel(ct.type) + '/' + ct.type + '] ' + ct.title + '（' + ct.ref_id + '）' + (ct.snippet ? '：' + ct.snippet : ''));
    }
    lines.push('');
    lines.push('> ' + REVIEW_LINE);
    lines.push('');
    return lines.join('\n');
  }

  function safeFileName(caseId) {
    var s = String(caseId || 'manual').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'manual';
    if (s.length > 40) s = s.slice(0, 40);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '跨镜轨迹串联_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) +
      '_' + pad(d.getHours()) + pad(d.getMinutes()) + '.md';
  }

  function fallbackCopy(text) {
    try {
      var ta = document.createElement('textarea');
      ta.value = text;
      ta.style.position = 'fixed';
      ta.style.left = '-9999px';
      document.body.appendChild(ta);
      ta.select();
      var ok = false;
      try { ok = document.execCommand('copy'); } catch (e) { ok = false; }
      document.body.removeChild(ta);
      return ok;
    } catch (e2) { return false; }
  }

  function copyText(text, done) {
    if (typeof navigator !== 'undefined' && navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(text).then(function () { done(true); }, function () { done(fallbackCopy(text)); });
    } else {
      done(fallbackCopy(text));
    }
  }

  function exportMd(filename, text) {
    try {
      var blob = new Blob([text], { type: 'text/markdown;charset=utf-8' });
      var url = URL.createObjectURL(blob);
      var a = document.createElement('a');
      a.href = url;
      a.download = filename;
      document.body.appendChild(a);
      a.click();
      document.body.removeChild(a);
      setTimeout(function () { try { URL.revokeObjectURL(url); } catch (e) {} }, 1000);
      return true;
    } catch (e2) { return false; }
  }

  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.cc-root{margin:6px 0 4px;border:1px solid rgba(14,116,144,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(240,253,255,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#172033;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.cc-root *{box-sizing:border-box}',
      '.cc-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.cc-title{font-size:14px;font-weight:700}',
      '.cc-sub{font-size:10.5px;color:#7a879f}',
      '.cc-head .cc-btn{margin-left:auto}',
      '.cc-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.cc-label{font-size:10.5px;color:#44506a;white-space:nowrap}',
      '.cc-textarea{width:100%;min-height:92px;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#172033;font-family:Consolas,Menlo,monospace;font-size:11px;padding:7px 9px;outline:none;resize:vertical}',
      '.cc-textarea:focus{border-color:rgba(14,116,144,.7);box-shadow:0 0 0 2px rgba(14,116,144,.12)}',
      '.cc-input{height:30px;border:1px solid rgba(23,38,74,.16);border-radius:8px;background:#fff;color:#172033;font-family:inherit;font-size:11.5px;padding:0 8px;outline:none;width:96px}',
      '.cc-input.wide{width:150px}',
      '.cc-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#172033;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.cc-btn:hover{border-color:rgba(14,116,144,.6);color:#0e7490;background:rgba(14,116,144,.06)}',
      '.cc-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.cc-btn.primary{background:linear-gradient(120deg,#0e7490,#0891b2);border-color:transparent;color:#fff;font-weight:700}',
      '.cc-btn.mini{height:26px;font-size:11px;padding:0 9px}',
      '.cc-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.cc-status.err{color:#a32857}.cc-status.ok{color:#1e7d4f}',
      '.cc-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.cc-review{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.cc-body{display:flex;flex-direction:column;gap:8px}',
      '.cc-summary{font-size:11.5px;color:#0e4f63;background:rgba(14,116,144,.07);border:1px solid rgba(14,116,144,.22);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.cc-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.cc-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.cc-badge.info{background:rgba(14,116,144,.12);border-color:rgba(14,116,144,.4);color:#0e7490}',
      '.cc-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.cc-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.cc-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.cc-badge.feasible{background:rgba(74,222,128,.16);border-color:rgba(74,222,128,.45);color:#1e7d4f}',
      '.cc-badge.tight{background:rgba(255,196,102,.22);border-color:rgba(255,196,102,.55);color:#8a6415}',
      '.cc-badge.impossible{background:rgba(255,93,162,.16);border-color:rgba(255,93,162,.45);color:#a32857}',
      '.cc-badge.unknown{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.cc-sec{display:flex;flex-direction:column;gap:5px}',
      '.cc-sec-h{font-size:11px;font-weight:700;color:#44506a}',
      '.cc-track{border:1px solid rgba(23,38,74,.08);border-left:3px solid #0891b2;border-radius:8px;background:#fbfdff;padding:7px 9px;display:flex;flex-direction:column;gap:5px}',
      '.cc-track-top{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.cc-track-sub{font-size:12px;font-weight:700;word-break:break-word}',
      '.cc-sights{display:flex;flex-direction:column;gap:3px}',
      '.cc-sight{display:flex;gap:6px;align-items:baseline;flex-wrap:wrap;font-size:11.5px;border-left:2px solid rgba(8,145,178,.35);padding-left:7px}',
      '.cc-sight-time{font-family:Consolas,Menlo,monospace;font-size:10.5px;color:#0e7490;white-space:nowrap}',
      '.cc-sight-cam{font-weight:700}',
      '.cc-sight-place{color:#44506a}',
      '.cc-sight-id{font-family:Consolas,Menlo,monospace;font-size:9.5px;color:#7a879f}',
      '.cc-sight-quote{width:100%;font-size:10px;color:#64748b;word-break:break-word}',
      '.cc-basis{font-size:11.5px;color:#33405a;word-break:break-word}',
      '.cc-gaps{margin:0;padding-left:18px;font-size:11px;color:#8a6415;display:flex;flex-direction:column;gap:2px}',
      '.cc-gaps li{word-break:break-word}',
      '.cc-link{border:1px solid rgba(23,38,74,.08);border-radius:8px;background:#fff;padding:6px 8px;display:flex;flex-direction:column;gap:3px}',
      '.cc-link-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.cc-link-ends{font-family:Consolas,Menlo,monospace;font-size:10px;color:#33405a;word-break:break-all}',
      '.cc-link-nums{font-size:10.5px;color:#44506a;display:flex;gap:8px;flex-wrap:wrap}',
      '.cc-link-expl{font-size:11px;color:#33405a;word-break:break-word}',
      '.cc-unl{font-size:11.5px;border-left:3px solid #94a3b8;background:#f8fafc;border-radius:6px;padding:4px 8px;word-break:break-word}',
      '.cc-unl-id{font-family:Consolas,Menlo,monospace;font-size:10px;color:#4b5563;font-weight:700}',
      '.cc-cits{display:flex;flex-direction:column;gap:5px}',
      '.cc-cit{border:1px solid rgba(23,38,74,.08);border-left:3px solid #0e7490;border-radius:8px;background:#fbfdff;padding:6px 8px;display:flex;flex-direction:column;gap:3px}',
      '.cc-cit-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.cc-cit-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.cc-cit-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.cc-cit-snip{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.cc-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.cc-tip{font-size:10.5px;color:#4a5670}',
      '.cc-hint{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px}',
      '.cc-loading{font-size:11px;color:#0e7490}',
      '.cc-err{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
      '@media(max-width:760px){.cc-root{padding:10px}}'
    ].join('\n');
    (document.head || document.documentElement).appendChild(s);
    injected = true;
  }

  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text != null) e.textContent = String(text);
    return e;
  }
  function clear(n) { while (n && n.firstChild) n.removeChild(n.firstChild); }

  /* 请求封装：POST /crosscam/link；返回 Promise<规范化结果>（不 reject，错误转 ok:false） */
  function run(payload) {
    return new Promise(function (resolve) {
      var body;
      if (!payload || typeof payload !== 'object') {
        resolve({ ok: false, tool: 'crosscam_link', code: 'BAD_REQUEST', message: '请求体为空：请提供 case_id 或 observations' });
        return;
      }
      if (!trim(payload.case_id) && !(isArr(payload.observations) && payload.observations.length)) {
        resolve({ ok: false, tool: 'crosscam_link', code: 'BAD_REQUEST', message: '尚未绑定案件：请填写手动观察 JSON 或先 attachCaseDetail(box, caseId)' });
        return;
      }
      try { body = JSON.stringify(payload); }
      catch (e0) {
        resolve({ ok: false, tool: 'crosscam_link', code: 'BAD_REQUEST', message: '请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)) });
        return;
      }
      var url = String(apiBase()).replace(/\/+$/, '') + '/crosscam/link';
      function finishHttp(status, okHttp, txt) {
        var o = null;
        try { o = txt ? JSON.parse(txt) : null; } catch (e1) { o = null; }
        if (!okHttp) {
          var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
          resolve({ ok: false, tool: 'crosscam_link', code: 'HTTP_' + status, message: 'HTTP ' + status + '：' + msg });
          return;
        }
        if (!o || typeof o !== 'object') {
          resolve({ ok: false, tool: 'crosscam_link', code: 'BAD_RESPONSE', message: '后端返回不是合法 JSON：' + clip(txt, 200) });
          return;
        }
        resolve(normalizeResult(o));
      }
      if (typeof fetch === 'function') {
        fetch(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: body })
          .then(function (res) {
            return res.text().then(function (txt) { finishHttp(res.status, res.ok, txt); });
          })
          .catch(function (err) {
            resolve({ ok: false, tool: 'crosscam_link', code: 'NETWORK', message: '请求失败：' + (err && err.message ? err.message : String(err)) });
          });
      } else {
        try {
          var xhr = new XMLHttpRequest();
          xhr.open('POST', url, true);
          xhr.setRequestHeader('Content-Type', 'application/json');
          xhr.onreadystatechange = function () {
            if (xhr.readyState !== 4) return;
            finishHttp(xhr.status, xhr.status >= 200 && xhr.status < 300, xhr.responseText || '');
          };
          xhr.onerror = function () {
            resolve({ ok: false, tool: 'crosscam_link', code: 'NETWORK', message: '网络错误：无法连接 ' + url });
          };
          xhr.send(body);
        } catch (e3) {
          resolve({ ok: false, tool: 'crosscam_link', code: 'NETWORK', message: '请求失败：' + (e3 && e3.message ? e3.message : String(e3)) });
        }
      }
    });
  }

  /* ================= 面板渲染 ================= */
  function renderTrackCard(parent, tr) {
    var card = el('div', 'cc-track');
    var top = el('div', 'cc-track-top');
    top.appendChild(el('span', 'cc-track-sub', tr.subject));
    top.appendChild(el('span', 'cc-badge ' + (tr.confidence === 'high' ? 'ok' : (tr.confidence === 'medium' ? 'warn' : 'muted')), '置信：' + confidenceLabel(tr.confidence)));
    top.appendChild(el('span', 'cc-badge muted', '点位 ' + tr.sightings.length + ' 个'));
    card.appendChild(top);
    var seq = el('div', 'cc-sights');
    for (var i = 0; i < tr.sightings.length; i++) {
      var s = tr.sightings[i];
      var row = el('div', 'cc-sight');
      row.appendChild(el('span', 'cc-sight-time', (i + 1) + '. ' + (s.time || '时间未知')));
      row.appendChild(el('span', 'cc-sight-cam', s.camera || '镜头未知'));
      row.appendChild(el('span', 'cc-sight-place', s.place || '地点未知'));
      row.appendChild(el('span', 'cc-sight-id', s.id));
      if (s.quote) row.appendChild(el('div', 'cc-sight-quote', '原文：' + s.quote));
      seq.appendChild(row);
    }
    card.appendChild(seq);
    card.appendChild(el('div', 'cc-basis', '关联依据：' + (tr.link_basis || '（未给出）')));
    if (tr.gaps && tr.gaps.length) {
      var ul = el('ul', 'cc-gaps');
      for (var g = 0; g < tr.gaps.length; g++) ul.appendChild(el('li', '', tr.gaps[g]));
      card.appendChild(el('div', 'cc-basis', '缺口 / 待调取摄像头：'));
      card.appendChild(ul);
    }
    parent.appendChild(card);
  }

  function renderLinkCard(parent, l) {
    var card = el('div', 'cc-link');
    var top = el('div', 'cc-link-top');
    top.appendChild(el('span', 'cc-badge ' + statusCls(l.status), statusLabel(l.status)));
    top.appendChild(el('span', 'cc-link-ends', l.from + ' → ' + l.to));
    if (l.subject) top.appendChild(el('span', 'cc-badge muted', '主体 ' + l.subject));
    if (l.source) top.appendChild(el('span', 'cc-badge ' + (l.source === 'llm' ? 'warn' : (l.source === 'merged' ? 'info' : 'muted')),
      '来源：' + sourceLabel(l.source)));
    if (l.rule_status && l.rule_status !== l.status) top.appendChild(el('span', 'cc-badge muted', '规则判定：' + statusLabel(l.rule_status)));
    card.appendChild(top);
    var nums = el('div', 'cc-link-nums');
    nums.appendChild(el('span', '', '时间差 ' + numText(l.time_gap_s) + ' 秒'));
    nums.appendChild(el('span', '', '距离 ' + numText(l.distance_m) + ' 米'));
    nums.appendChild(el('span', '', '所需速度 ' + numText(l.required_mps) + ' m/s'));
    if (l.transport) nums.appendChild(el('span', '', '方式：' + l.transport));
    card.appendChild(nums);
    if (l.explanation) card.appendChild(el('div', 'cc-link-expl', l.explanation));
    parent.appendChild(card);
  }

  function renderCitations(box, cits) {
    var wrap = el('div', 'cc-sec');
    wrap.appendChild(el('div', 'cc-sec-h', '引用（' + cits.length + ' 条，ref_id 均来自真实候选观察）'));
    if (!cits.length) {
      wrap.appendChild(el('div', 'cc-empty', '无引用：模型未给出可追溯到候选观察的条目。'));
    } else {
      var list = el('div', 'cc-cits');
      for (var i = 0; i < cits.length; i++) {
        (function (c) {
          var card = el('div', 'cc-cit');
          var top = el('div', 'cc-cit-top');
          top.appendChild(el('span', 'cc-badge info', typeLabel(c.type) + '/' + c.type));
          top.appendChild(el('span', 'cc-cit-title', c.title));
          card.appendChild(top);
          card.appendChild(el('div', 'cc-cit-ref', c.ref_id));
          if (c.snippet) card.appendChild(el('div', 'cc-cit-snip', c.snippet));
          list.appendChild(card);
        })(cits[i]);
      }
      wrap.appendChild(list);
    }
    box.appendChild(wrap);
  }

  function renderResult(box, d, caseId) {
    clear(box);
    var counts = { feasible: 0, tight: 0, impossible: 0, unknown: 0 };
    for (var i = 0; i < d.links.length; i++) counts[d.links[i].status] = (counts[d.links[i].status] || 0) + 1;

    box.appendChild(el('div', 'cc-review',
      '须人工复核：本结果由大模型基于候选观察（' + d.observation_count + ' 条，分组 ' + d.subject_count + ' 组）与速度约束规则生成；' +
      '轨迹关联仅为疑似线索，不构成身份同一认定，请逐条核对原始监控、时间戳与原始记录。'));

    var body = el('div', 'cc-body');
    var badges = el('div', 'cc-badges');
    badges.appendChild(el('span', 'cc-badge info', '候选观察 ' + d.observation_count));
    badges.appendChild(el('span', 'cc-badge muted', '主体分组 ' + d.subject_count));
    badges.appendChild(el('span', 'cc-badge ok', '轨迹 ' + d.tracks.length));
    badges.appendChild(el('span', 'cc-badge feasible', '可达 ' + counts.feasible));
    badges.appendChild(el('span', 'cc-badge tight', '紧张 ' + counts.tight));
    badges.appendChild(el('span', 'cc-badge impossible', '不可达 ' + counts.impossible));
    badges.appendChild(el('span', 'cc-badge unknown', '未知 ' + counts.unknown));
    badges.appendChild(el('span', 'cc-badge warn', '未关联 ' + d.unlinked.length));
    badges.appendChild(el('span', 'cc-badge ' + (d.ai_enhanced ? 'info' : 'muted'), d.ai_enhanced ? 'AI 增强' : '仅规则'));
    if (d.requires_human_review) badges.appendChild(el('span', 'cc-badge warn', '需人工复核'));
    body.appendChild(badges);

    if (d.summary) body.appendChild(el('div', 'cc-summary', '总结：' + d.summary));

    /* 轨迹 */
    var secT = el('div', 'cc-sec');
    secT.appendChild(el('div', 'cc-sec-h', '疑似主体轨迹（' + d.tracks.length + ' 条）'));
    if (!d.tracks.length) {
      secT.appendChild(el('div', 'cc-empty', '未形成跨镜轨迹：候选观察多为无主体/无时空的日志类记录，或模型未能关联；可补充手动观察后重试。'));
    } else {
      for (i = 0; i < d.tracks.length; i++) renderTrackCard(secT, d.tracks[i]);
    }
    body.appendChild(secT);

    /* links */
    var secL = el('div', 'cc-sec');
    secL.appendChild(el('div', 'cc-sec-h', '可达性链接（' + d.links.length + ' 条：规则判定 + 模型补充合并去重）'));
    if (!d.links.length) {
      secL.appendChild(el('div', 'cc-empty', '无链接：同组相邻观察不足 2 条，或时间/位置信息不足。'));
    } else {
      for (i = 0; i < d.links.length; i++) renderLinkCard(secL, d.links[i]);
    }
    body.appendChild(secL);

    /* unlinked */
    var secU = el('div', 'cc-sec');
    secU.appendChild(el('div', 'cc-sec-h', '未关联观察（' + d.unlinked.length + ' 条）'));
    if (!d.unlinked.length) {
      secU.appendChild(el('div', 'cc-empty', '所有候选观察均已归入轨迹或链接。'));
    } else {
      for (i = 0; i < d.unlinked.length; i++) {
        var u = d.unlinked[i];
        var row = el('div', 'cc-unl');
        row.appendChild(el('span', 'cc-unl-id', u.id + ' '));
        row.appendChild(el('span', '', u.reason || '（未说明原因）'));
        secU.appendChild(row);
      }
    }
    body.appendChild(secU);

    renderCitations(body, d.citations);

    /* 工具：复制 JSON / 复制 Markdown / 导出 .md */
    var md = buildMarkdown(d);
    var tools = el('div', 'cc-tools');
    var btnCopyJson = el('button', 'cc-btn mini', '复制 JSON');
    btnCopyJson.type = 'button';
    var btnCopy = el('button', 'cc-btn mini', '复制 Markdown');
    btnCopy.type = 'button';
    var btnExport = el('button', 'cc-btn mini', '导出 .md');
    btnExport.type = 'button';
    var tip = el('span', 'cc-tip', '');
    btnCopyJson.onclick = function () {
      var js = '';
      try { js = JSON.stringify(d, null, 2); } catch (e) { js = ''; }
      copyText(js, function (ok) {
        tip.textContent = ok ? '已复制 JSON 到剪贴板。' : '复制失败：当前环境不支持剪贴板。';
      });
    };
    btnCopy.onclick = function () {
      copyText(md, function (ok) {
        tip.textContent = ok ? '已复制 Markdown 到剪贴板。' : '复制失败：当前环境不支持剪贴板，请使用「导出 .md」。';
      });
    };
    btnExport.onclick = function () {
      var ok = exportMd(safeFileName(caseId || d.case_id), md);
      tip.textContent = ok ? '已开始导出 .md 文件。' : '导出失败：当前环境不支持文件下载。';
    };
    tools.appendChild(btnCopyJson);
    tools.appendChild(btnCopy);
    tools.appendChild(btnExport);
    tools.appendChild(tip);
    body.appendChild(tools);

    box.appendChild(body);
    return md;
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.cc-root') : null;
    if (existing && existing.__xzCC) {
      var old = existing.__xzCC;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.result.appendChild(el('div', 'cc-empty', '已切换到案件 ' + (cid || '（未绑定）') + '，请重新开始串联。'));
        old.status.className = 'cc-status';
        old.status.textContent = '';
        old.lastData = null;
      }
      return existing;
    }

    var root = el('div', 'cc-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, disposed: false, lastData: null,
      obsInput: null, winInput: null, gapInput: null, runBtn: null, status: null, result: null
    };

    var head = el('div', 'cc-head');
    head.appendChild(el('b', 'cc-title', '跨镜轨迹串联（多镜同主体时空链 · 可达性 · 大模型关联依据）'));
    head.appendChild(el('span', 'cc-sub', '手动观察或只读汇总本案事件/监控/线索候选；全部 id 回填真实候选，仅供研判线索'));
    var btnClear = el('button', 'cc-btn', '清空');
    btnClear.type = 'button';
    head.appendChild(btnClear);
    root.appendChild(head);

    var obsRow = el('div', 'cc-row');
    obsRow.appendChild(el('span', 'cc-label', '手动观察 JSON（可选；留空则按案件只读汇总 DB 候选）：'));
    var btnExample = el('button', 'cc-btn mini', '填入示例（3 个摄像头同主体 + 1 个不同主体）');
    btnExample.type = 'button';
    obsRow.appendChild(btnExample);
    root.appendChild(obsRow);

    var obsInput = document.createElement('textarea');
    obsInput.className = 'cc-textarea';
    obsInput.placeholder = '[{"id":"o1","camera":"东门监控","place":"东门","pos":[0,0,0],"time":"2026-12-20 21:00:00","subject":"嫌疑人甲","appearance":"黑衣/口罩/身高175"}]';
    root.appendChild(obsInput);

    var row = el('div', 'cc-row');
    row.appendChild(el('span', 'cc-label', '时间窗(分钟)：'));
    var winInput = document.createElement('input');
    winInput.type = 'number';
    winInput.min = '0';
    winInput.className = 'cc-input';
    winInput.placeholder = '180';
    row.appendChild(winInput);
    row.appendChild(el('span', 'cc-label', '最大关联间隔(分钟)：'));
    var gapInput = document.createElement('input');
    gapInput.type = 'number';
    gapInput.min = '0';
    gapInput.className = 'cc-input';
    gapInput.placeholder = '120';
    row.appendChild(gapInput);
    var runBtn = el('button', 'cc-btn primary', '开始串联');
    runBtn.type = 'button';
    row.appendChild(runBtn);
    root.appendChild(row);

    var status = el('div', 'cc-status');
    root.appendChild(status);

    var result = el('div', 'cc-result');
    result.appendChild(el('div', 'cc-empty',
      '点击「开始串联」：可在上方粘贴多个摄像头的观察 JSON（或点「填入示例」），也可留空使用案件真实事件/监控/线索候选；' +
      '后端先做主体分组与速度可达性判定，再由大模型给出疑似主体跨镜轨迹与关联依据，最后 C 侧逐条校验 id 并回填真实引用。'));
    root.appendChild(result);
    root.appendChild(el('div', 'cc-hint',
      '跨镜关联基于外貌/衣着/车辆/号牌/时空可达等间接特征，不构成身份同一认定；须办案人员逐条核对原始监控与时间戳。'));

    st.obsInput = obsInput;
    st.winInput = winInput;
    st.gapInput = gapInput;
    st.runBtn = runBtn;
    st.status = status;
    st.result = result;

    function setBusy(b) {
      st.busy = b;
      runBtn.disabled = !!b;
      obsInput.disabled = !!b;
      winInput.disabled = !!b;
      gapInput.disabled = !!b;
    }

    function doRun() {
      if (st.busy) return;
      var payload;
      try {
        payload = buildPayload({
          caseId: st.caseId,
          observationsText: obsInput.value,
          windowMinutes: winInput.value,
          maxGapMinutes: gapInput.value
        });
      } catch (e) {
        status.className = 'cc-status err';
        status.textContent = '输入无效：' + (e && e.message ? e.message : String(e));
        return;
      }
      if (!payload.case_id && !(payload.observations && payload.observations.length)) {
        status.className = 'cc-status err';
        status.textContent = '尚未绑定案件且未填写手动观察 JSON：请先 attachCaseDetail(box, caseId) 或填写观察。';
        return;
      }
      setBusy(true);
      clear(result);
      status.className = 'cc-status';
      status.textContent = '串联中…（只读收集候选并调用大模型研判，稍候）';
      result.appendChild(el('div', 'cc-loading', '正在收集候选观察、计算可达性并调用大模型进行跨镜轨迹串联…'));
      run(payload).then(function (d) {
        if (st.disposed) return;
        setBusy(false);
        if (d && d.ok) {
          st.lastData = d;
          renderResult(result, d, st.caseId);
          status.className = 'cc-status ok';
          status.textContent = '串联完成：候选观察 ' + d.observation_count + ' 条，主体分组 ' + d.subject_count +
            ' 组，轨迹 ' + d.tracks.length + ' 条，链接 ' + d.links.length + ' 条，未关联 ' + d.unlinked.length + ' 条；须人工复核。';
        } else {
          st.lastData = null;
          clear(result);
          var msg = (d && d.message) ? d.message : '跨镜轨迹串联失败';
          result.appendChild(el('div', 'cc-err', msg + (d && d.code ? '（' + d.code + '）' : '')));
          status.className = 'cc-status err';
          status.textContent = '串联失败：' + msg;
        }
      });
    }

    runBtn.onclick = doRun;
    btnExample.onclick = function () {
      try { obsInput.value = JSON.stringify(EXAMPLE_OBSERVATIONS, null, 2); }
      catch (e) { obsInput.value = ''; }
      status.className = 'cc-status';
      status.textContent = '已填入示例观察（4 条：3 个摄像头同主体可达/不可达 + 1 条不同主体），可点击「开始串联」。';
    };
    btnClear.onclick = function () {
      if (st.busy) return;
      st.lastData = null;
      clear(result);
      result.appendChild(el('div', 'cc-empty', '已清空，请重新填写观察或点击「开始串联」。'));
      obsInput.value = '';
      winInput.value = '';
      gapInput.value = '';
      status.className = 'cc-status';
      status.textContent = '';
    };

    root.__xzCC = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    run: run,
    state: function () { return { stylesInjected: injected }; },
    _core: {
      EXAMPLE_OBSERVATIONS: EXAMPLE_OBSERVATIONS,
      parseManualJson: parseManualJson,
      buildPayload: buildPayload,
      normalizeResult: normalizeResult,
      normalizeTracks: normalizeTracks,
      normalizeSightings: normalizeSightings,
      normalizeLinks: normalizeLinks,
      normalizeUnlinked: normalizeUnlinked,
      normalizeCitations: normalizeCitations,
      buildMarkdown: buildMarkdown,
      safeFileName: safeFileName,
      normStatus: normStatus,
      statusLabel: statusLabel,
      statusCls: statusCls,
      normConf: normConf,
      confidenceLabel: confidenceLabel,
      numText: numText,
      typeLabel: typeLabel,
      sourceLabel: sourceLabel
    }
  };
  G.XzCrosscam = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
