/* innov_timeline.js - 犀照「案件时间线自动重建引擎」前端面板（只读真实数据 · 可选大模型增强）
 * 挂载：案件详情 → window.XzTimeline.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/timeline/build'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /timeline/build -> XzTimelineBuild
 *      请求 { case_id, use_ai?: true, max_items?: 200 }
 *      响应见 c_app/xz_timeline.h
 * 展示：总览（记录数/时间范围/来源统计）、AI 增强卡片（摘要/阶段/异常/关键时刻，仅 ai_enhanced=true 时展示）、
 *      按时间升序的竖向时间轴（时间/来源颜色徽章/标题/详情/ref_id 标签）、未定时间列表、
 *      复制 Markdown / 导出 .md / 复制 JSON；错误如实显示后端 message；始终提示需人工复核。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：normalizeResult / buildPayload / buildMarkdown / sortItems 等挂载于 _core，供 Node 测试。 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzTimeline && G.XzTimeline.attachCaseDetail) return;

  var STYLE_ID = 'xzTimelineStyle';
  var injected = false;
  var DEFAULT_MAX_ITEMS = 200;
  var MAX_ITEMS_HARD = 300;

  var SOURCE_META = {
    case: { label: '案件', cls: 'case' },
    evidence: { label: '证据', cls: 'evidence' },
    document: { label: '文书', cls: 'document' },
    deadline: { label: '期限', cls: 'deadline' },
    event: { label: '事件', cls: 'event' },
    annotation: { label: '现场标注', cls: 'annotation' },
    clue: { label: '线索', cls: 'clue' },
    memory: { label: '记忆', cls: 'memory' },
    meeting: { label: '会议/讯问', cls: 'meeting' },
    other: { label: '其他', cls: 'other' }
  };
  var SOURCE_ORDER = ['case', 'evidence', 'document', 'deadline', 'event', 'annotation', 'clue', 'memory', 'meeting', 'other'];

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }
  function clampInt(v, min, max, def) {
    var n = typeof v === 'number' ? v : parseInt(v, 10);
    if (isNaN(n)) return def;
    if (n < min) return min;
    if (n > max) return max;
    return n;
  }

  function normSource(t) {
    var k = trim(t).toLowerCase();
    if (SOURCE_META[k]) return k;
    return 'other';
  }
  function sourceLabel(t) { return SOURCE_META[normSource(t)].label; }
  function sourceClass(t) { return SOURCE_META[normSource(t)].cls; }

  function strArr(v) {
    var out = [];
    if (!isArr(v)) return out;
    for (var i = 0; i < v.length; i++) {
      if (typeof v[i] === 'string' && v[i]) out.push(v[i]);
    }
    return out;
  }

  /* 时间线条目规范化（保持后端字段；缺省安全兜底） */
  function normItem(it, dated) {
    var o = {
      ts: str(it && it.ts),
      source_type: normSource(it && it.source_type),
      title: str(it && it.title) || '（无标题）',
      detail: str(it && it.detail),
      ref_id: str(it && it.ref_id),
      created_at: str(it && it.created_at)
    };
    if (dated) {
      var n = (it && typeof it.ts_sort === 'number') ? it.ts_sort : parseInt(str(it && it.ts_sort), 10);
      o.ts_sort = isNaN(n) ? 0 : n;
    }
    return o;
  }

  /* 按时间升序稳定排序（同 ts_sort 按 ref_id / source_type / title 字典序，与后端一致） */
  function sortItems(items) {
    var arr = isArr(items) ? items.slice() : [];
    for (var i = 0; i < arr.length; i++) {
      arr[i] = { x: arr[i], idx: i };
    }
    arr.sort(function (a, b) {
      var x = a.x, y = b.x;
      var sx = typeof x.ts_sort === 'number' && !isNaN(x.ts_sort) ? x.ts_sort : 0;
      var sy = typeof y.ts_sort === 'number' && !isNaN(y.ts_sort) ? y.ts_sort : 0;
      if (sx !== sy) return sx - sy;
      var rx = str(x.ref_id), ry = str(y.ref_id);
      if (rx !== ry) return rx < ry ? -1 : 1;
      var ax = str(x.source_type), ay = str(y.source_type);
      if (ax !== ay) return ax < ay ? -1 : 1;
      var tx = str(x.title), ty = str(y.title);
      if (tx !== ty) return tx < ty ? -1 : 1;
      return a.idx - b.idx;
    });
    var out = [];
    for (var j = 0; j < arr.length; j++) out.push(arr[j].x);
    return out;
  }

  /* 规范化后端响应（不做任何伪造；AI 内容仅在 ai_enhanced=true 且 ai 为对象时保留） */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '时间线重建失败')
      };
    }
    var out = {
      ok: true,
      tool: str(d.tool || 'timeline_build'),
      case_id: str(d.case_id),
      count: clampInt(d.count, 0, 1000000, 0),
      count_dated: 0,
      count_undated: 0,
      items: [],
      undated: [],
      counts_by_source: {},
      time_range: { start: '', end: '' },
      ai_enhanced: d.ai_enhanced === true,
      ai: null,
      ai_error: str(d.ai_error),
      requires_human_review: true
    };
    var ra = isArr(d.items) ? d.items : [];
    for (var i = 0; i < ra.length; i++) {
      if (ra[i] && typeof ra[i] === 'object') out.items.push(normItem(ra[i], true));
    }
    out.items = sortItems(out.items);
    var ua = isArr(d.undated) ? d.undated : [];
    for (var j = 0; j < ua.length; j++) {
      if (ua[j] && typeof ua[j] === 'object') out.undated.push(normItem(ua[j], false));
    }
    out.count_dated = out.items.length;
    out.count_undated = out.undated.length;
    if (d.time_range && typeof d.time_range === 'object') {
      out.time_range.start = str(d.time_range.start);
      out.time_range.end = str(d.time_range.end);
    } else if (out.items.length) {
      out.time_range.start = out.items[0].ts;
      out.time_range.end = out.items[out.items.length - 1].ts;
    }
    if (d.counts_by_source && typeof d.counts_by_source === 'object') {
      for (var k in d.counts_by_source) {
        if (Object.prototype.hasOwnProperty.call(d.counts_by_source, k)) {
          var c = clampInt(d.counts_by_source[k], 0, 1000000, 0);
          if (c > 0) out.counts_by_source[k] = c;
        }
      }
    } else {
      /* 后端未给统计时按条目本地统计（仅统计真实条目） */
      for (var a = 0; a < out.items.length; a++) {
        var s1 = out.items[a].source_type;
        out.counts_by_source[s1] = (out.counts_by_source[s1] || 0) + 1;
      }
      for (var b = 0; b < out.undated.length; b++) {
        var s2 = out.undated[b].source_type;
        out.counts_by_source[s2] = (out.counts_by_source[s2] || 0) + 1;
      }
    }
    if (out.ai_enhanced && d.ai && typeof d.ai === 'object') {
      /* 防御性校验：仅保留逐字存在于本次时间线 items 中的 ref_id（与后端白名单一致） */
      var refSet = {};
      for (var ri = 0; ri < out.items.length; ri++) {
        if (out.items[ri].ref_id) refSet['$' + out.items[ri].ref_id] = true;
      }
      var filterRefs = function (arr) {
        var res = [];
        for (var fi = 0; fi < arr.length; fi++) {
          if (refSet['$' + arr[fi]] && res.indexOf(arr[fi]) < 0) res.push(arr[fi]);
        }
        return res;
      };
      var ai = {
        summary: str(d.ai.summary),
        phases: [],
        anomalies: [],
        key_moments: []
      };
      var pa = isArr(d.ai.phases) ? d.ai.phases : [];
      for (var p = 0; p < pa.length && ai.phases.length < 6; p++) {
        var ph = pa[p];
        if (!ph || typeof ph !== 'object') continue;
        if (!str(ph.label)) continue;
        ai.phases.push({ label: str(ph.label), start: str(ph.start), end: str(ph.end) });
      }
      var aa = isArr(d.ai.anomalies) ? d.ai.anomalies : [];
      for (var q = 0; q < aa.length && ai.anomalies.length < 8; q++) {
        var an = aa[q];
        if (!an || typeof an !== 'object') continue;
        var refs1 = filterRefs(strArr(an.refs));
        if (!refs1.length) continue; /* 无真实引用的异常不展示 */
        ai.anomalies.push({ ts: str(an.ts), description: str(an.description), refs: refs1 });
      }
      var ka = isArr(d.ai.key_moments) ? d.ai.key_moments : [];
      for (var r = 0; r < ka.length && ai.key_moments.length < 10; r++) {
        var km = ka[r];
        if (!km || typeof km !== 'object') continue;
        var refs2 = filterRefs(strArr(km.refs));
        if (!refs2.length) continue;
        ai.key_moments.push({ ts: str(km.ts), text: str(km.text), refs: refs2 });
      }
      out.ai = ai;
    } else {
      out.ai_enhanced = false;
    }
    if (!out.count) out.count = out.items.length + out.undated.length;
    return out;
  }

  /* 异常卡片色调：含“待核实”的为黄色提醒，其余为红色异常 */
  function anomalyTone(a) {
    var t = str(a && (a.description + a.ts));
    return t.indexOf('待核实') >= 0 ? 'warn' : 'high';
  }

  function buildPayload(opts) {
    var o = opts || {};
    var payload = { case_id: trim(o.caseId != null ? o.caseId : o.case_id) };
    if (o.useAi === false || o.use_ai === false) payload.use_ai = false;
    else payload.use_ai = true;
    var mi = o.maxItems != null ? o.maxItems : o.max_items;
    if (mi != null && !isNaN(parseInt(mi, 10))) payload.max_items = clampInt(mi, 1, MAX_ITEMS_HARD, DEFAULT_MAX_ITEMS);
    else payload.max_items = DEFAULT_MAX_ITEMS;
    return payload;
  }

  /* Markdown 导出文本（纯逻辑，供复制/导出与测试） */
  function buildMarkdown(raw) {
    var d = (raw && raw.ok === true && isArr(raw.items)) ? normalizeResult(raw) : normalizeResult(raw);
    if (!d.ok) return '# 案件时间线\n\n时间线重建失败（' + d.code + '）：' + d.message + '\n';
    var lines = [];
    lines.push('# 案件时间线 · ' + (d.case_id || '（未知案件）'));
    lines.push('');
    lines.push('- 记录总数：' + d.count + ' 条（可排序 ' + d.count_dated + ' 条，未定时间 ' + d.count_undated + ' 条）');
    if (d.time_range.start || d.time_range.end) {
      lines.push('- 时间范围：' + (d.time_range.start || '（无）') + ' ~ ' + (d.time_range.end || '（无）'));
    }
    var srcKeys = [];
    for (var s = 0; s < SOURCE_ORDER.length; s++) {
      if (d.counts_by_source[SOURCE_ORDER[s]]) srcKeys.push(SOURCE_ORDER[s]);
    }
    for (var sk in d.counts_by_source) {
      if (Object.prototype.hasOwnProperty.call(d.counts_by_source, sk) && srcKeys.indexOf(sk) < 0) srcKeys.push(sk);
    }
    if (srcKeys.length) {
      var parts = [];
      for (var i = 0; i < srcKeys.length; i++) parts.push(sourceLabel(srcKeys[i]) + ' ' + d.counts_by_source[srcKeys[i]]);
      lines.push('- 来源统计：' + parts.join('；'));
    }
    lines.push('- 大模型增强：' + (d.ai_enhanced && d.ai ? '已启用' : ('未启用/失败' + (d.ai_error ? ('（' + d.ai_error + '）') : ''))));
    lines.push('');
    if (d.ai_enhanced && d.ai) {
      lines.push('## 大模型增强（仅作参考，须人工复核）');
      lines.push('');
      lines.push('### 总述');
      lines.push(d.ai.summary || '（无）');
      lines.push('');
      if (d.ai.phases.length) {
        lines.push('### 阶段');
        for (var p = 0; p < d.ai.phases.length; p++) {
          var ph = d.ai.phases[p];
          lines.push('- ' + ph.label + '：' + (ph.start || '待核实') + ' ~ ' + (ph.end || '待核实'));
        }
        lines.push('');
      }
      if (d.ai.anomalies.length) {
        lines.push('### 异常 / 矛盾');
        for (var a = 0; a < d.ai.anomalies.length; a++) {
          var an = d.ai.anomalies[a];
          lines.push('- [' + (an.ts || '待核实') + '] ' + an.description + (an.refs.length ? ('（refs: ' + an.refs.join(', ') + '）') : ''));
        }
        lines.push('');
      }
      if (d.ai.key_moments.length) {
        lines.push('### 关键时刻');
        for (var k = 0; k < d.ai.key_moments.length; k++) {
          var km = d.ai.key_moments[k];
          lines.push('- [' + (km.ts || '待核实') + '] ' + km.text + (km.refs.length ? ('（refs: ' + km.refs.join(', ') + '）') : ''));
        }
        lines.push('');
      }
    }
    lines.push('## 时间线（按时间升序）');
    lines.push('');
    if (!d.items.length) lines.push('（无可排序时间条目）');
    for (var t = 0; t < d.items.length; t++) {
      var it = d.items[t];
      lines.push('- **' + it.ts + '** [' + sourceLabel(it.source_type) + '] ' + it.title);
      if (it.detail) lines.push('  - 详情：' + it.detail);
      if (it.ref_id) lines.push('  - ref: `' + it.ref_id + '`');
    }
    lines.push('');
    if (d.undated.length) {
      lines.push('## 未定时间记录（时间无法解析，保留原值）');
      lines.push('');
      for (var u = 0; u < d.undated.length; u++) {
        var ud = d.undated[u];
        lines.push('- [' + (ud.ts || '（空）') + '] [' + sourceLabel(ud.source_type) + '] ' + ud.title);
        if (ud.detail) lines.push('  - 详情：' + ud.detail);
        if (ud.ref_id) lines.push('  - ref: `' + ud.ref_id + '`');
      }
      lines.push('');
    }
    lines.push('---');
    lines.push('说明：本时间线由「犀照」只读汇总案件数据库内真实记录自动生成，仅作办案辅助，须由办案人员人工复核；AI 增强内容如未启用或失败不会伪造展示。');
    return lines.join('\n');
  }

  /* 可读文本摘要（用于测试/摘要） */
  function formatSummary(raw) {
    var d = normalizeResult(raw);
    if (!d.ok) return '时间线重建失败（' + d.code + '）：' + d.message;
    var lines = [];
    lines.push('案件：' + (d.case_id || '（未知）') + '，记录 ' + d.count + ' 条（可排序 ' + d.count_dated + '，未定时间 ' + d.count_undated + '）');
    if (d.time_range.start || d.time_range.end) lines.push('时间范围：' + d.time_range.start + ' ~ ' + d.time_range.end);
    lines.push('AI 增强：' + (d.ai_enhanced ? '已启用' : ('未启用（' + (d.ai_error || '未请求') + '）')));
    for (var i = 0; i < d.items.length && i < 8; i++) {
      lines.push('  ' + d.items[i].ts + ' [' + sourceLabel(d.items[i].source_type) + '] ' + d.items[i].title);
    }
    return lines.join('\n');
  }

  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.tl-root{margin:6px 0 4px;border:1px solid rgba(14,165,233,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,250,253,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.tl-root *{box-sizing:border-box}',
      '.tl-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.tl-title{font-size:14px;font-weight:700}',
      '.tl-sub{font-size:10.5px;color:#7a879f}',
      '.tl-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.tl-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.tl-btn:hover{border-color:rgba(14,165,233,.6);color:#0b6a8a;background:rgba(14,165,233,.06)}',
      '.tl-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.tl-btn.primary{background:linear-gradient(120deg,#0284c7,#38bdf8);border-color:transparent;color:#fff;font-weight:700}',
      '.tl-btn.mini{height:24px;font-size:10px;padding:0 8px;border-radius:6px}',
      '.tl-chip{display:inline-flex;align-items:center;gap:4px;height:26px;padding:0 9px;border:1px solid rgba(23,38,74,.14);border-radius:8px;background:#fff;font-size:11px;color:#33405a;cursor:pointer;user-select:none}',
      '.tl-chip input{margin:0;width:12px;height:12px;cursor:pointer}',
      '.tl-chip.on{border-color:rgba(14,165,233,.6);background:rgba(14,165,233,.08);color:#0b6a8a;font-weight:700}',
      '.tl-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.tl-status.err{color:#a32857}.tl-status.ok{color:#1e7d4f}',
      '.tl-hint{font-size:10px;color:#8b96ab}',
      '.tl-review{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.15);border:1px solid rgba(255,196,102,.45);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '.tl-results{display:flex;flex-direction:column;gap:8px}',
      '.tl-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.tl-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.tl-sec-h b{font-size:12.5px}',
      '.tl-badge{display:inline-block;font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.tl-badge.src-case{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.tl-badge.src-evidence{background:rgba(14,165,233,.12);border-color:rgba(14,165,233,.4);color:#0b6a8a}',
      '.tl-badge.src-document{background:rgba(16,185,129,.12);border-color:rgba(16,185,129,.4);color:#047857}',
      '.tl-badge.src-deadline{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.45);color:#a32857}',
      '.tl-badge.src-event{background:rgba(245,158,11,.14);border-color:rgba(245,158,11,.45);color:#92400e}',
      '.tl-badge.src-annotation{background:rgba(168,85,247,.12);border-color:rgba(168,85,247,.4);color:#6d28d9}',
      '.tl-badge.src-clue{background:rgba(20,184,166,.12);border-color:rgba(20,184,166,.4);color:#0f766e}',
      '.tl-badge.src-memory{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.45);color:#475569}',
      '.tl-badge.src-meeting{background:rgba(236,72,153,.12);border-color:rgba(236,72,153,.4);color:#9d174d}',
      '.tl-badge.src-other{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.tl-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.tl-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.tl-badge.dim{background:rgba(14,165,233,.10);border-color:rgba(14,165,233,.35);color:#0b6a8a}',
      '.tl-empty{font-size:11px;color:#7a879f;padding:3px 2px}',
      '.tl-ai-sum{font-size:11.5px;color:#2a3650;white-space:pre-wrap;word-break:break-word}',
      '.tl-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #94a3b8;border-radius:9px;background:#fff;padding:7px 10px;display:flex;flex-direction:column;gap:3px}',
      '.tl-card.high{border-left-color:#e11d48;background:rgba(254,226,226,.35)}',
      '.tl-card.warn{border-left-color:#f5b64b;background:rgba(255,251,235,.5)}',
      '.tl-card.ai{border-left-color:#38bdf8}',
      '.tl-card-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.tl-card-text{font-size:11px;color:#33405a;word-break:break-word;white-space:pre-wrap}',
      '.tl-tag{font-size:9.5px;padding:1px 6px;border-radius:6px;border:1px solid rgba(14,165,233,.3);background:rgba(14,165,233,.06);color:#0b6a8a;word-break:break-all}',
      '.tl-ai-warn{font-size:11px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '.tl-err{font-size:10.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.3);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '.tl-axis{position:relative;display:flex;flex-direction:column;gap:0;padding-left:4px}',
      '.tl-axis-item{position:relative;padding:0 0 10px 20px;border-left:2px solid rgba(14,165,233,.25);margin-left:5px}',
      '.tl-axis-item:last-child{border-left-color:transparent}',
      '.tl-axis-dot{position:absolute;left:-6px;top:4px;width:10px;height:10px;border-radius:50%;background:#38bdf8;border:2px solid #fff;box-shadow:0 0 0 1px rgba(14,165,233,.5)}',
      '.tl-axis-dot.src-deadline{background:#ff5da2}.tl-axis-dot.src-evidence{background:#0ea5e9}',
      '.tl-axis-dot.src-document{background:#10b981}.tl-axis-dot.src-annotation{background:#a855f7}',
      '.tl-axis-dot.src-memory{background:#94a3b8}.tl-axis-dot.src-meeting{background:#ec4899}',
      '.tl-axis-dot.src-case{background:#6366f1}.tl-axis-dot.src-event{background:#f59e0b}',
      '.tl-axis-date{font-size:10.5px;font-weight:700;color:#0b6a8a;margin:4px 0 6px;padding:2px 8px;border-radius:6px;background:rgba(14,165,233,.08);display:inline-block}',
      '.tl-axis-time{font-size:10.5px;color:#7a879f;font-family:Consolas,Menlo,monospace}',
      '.tl-axis-body{display:flex;flex-direction:column;gap:3px}',
      '.tl-axis-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.tl-axis-detail{font-size:10.5px;color:#51607a;word-break:break-word;white-space:pre-wrap}',
      '.tl-und{border:1px dashed rgba(23,38,74,.16);border-radius:8px;padding:5px 8px;display:flex;flex-direction:column;gap:2px}',
      '@media(max-width:760px){.tl-root{padding:10px}}'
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

  function copyText(text) {
    var s = str(text);
    if (!s) return Promise.resolve(false);
    try {
      if (typeof navigator !== 'undefined' && navigator && navigator.clipboard && navigator.clipboard.writeText) {
        return navigator.clipboard.writeText(s).then(function () { return true; }, function () { return fallbackCopy(s); });
      }
    } catch (e0) {}
    return Promise.resolve(fallbackCopy(s));
  }
  function fallbackCopy(s) {
    try {
      var ta = document.createElement('textarea');
      ta.value = s;
      ta.setAttribute('readonly', 'readonly');
      ta.style.position = 'fixed';
      ta.style.left = '-9999px';
      ta.style.top = '0';
      (document.body || document.documentElement).appendChild(ta);
      ta.select();
      var ok = false;
      try { ok = document.execCommand('copy'); } catch (e1) { ok = false; }
      if (ta.parentNode) ta.parentNode.removeChild(ta);
      return !!ok;
    } catch (e2) { return false; }
  }

  function downloadText(filename, text) {
    try {
      if (typeof Blob === 'undefined' || typeof URL === 'undefined' || !URL.createObjectURL) return false;
      var blob = new Blob([str(text)], { type: 'text/markdown;charset=utf-8' });
      var url = URL.createObjectURL(blob);
      var a = document.createElement('a');
      a.href = url;
      a.download = filename;
      a.style.display = 'none';
      (document.body || document.documentElement).appendChild(a);
      a.click();
      setTimeout(function () {
        try { if (a.parentNode) a.parentNode.removeChild(a); URL.revokeObjectURL(url); } catch (e0) {}
      }, 500);
      return true;
    } catch (e1) { return false; }
  }

  /* 调用后端：POST /timeline/build；返回 Promise<响应对象> */
  function build(opts) {
    return new Promise(function (resolve, reject) {
      var payload = buildPayload(opts);
      if (!payload.case_id) { reject(new Error('缺少案件 ID。')); return; }
      var url = String(apiBase()).replace(/\/+$/, '') + '/timeline/build';
      var body;
      try { body = JSON.stringify(payload); }
      catch (e0) { reject(new Error('请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)))); return; }
      if (typeof fetch === 'function') {
        fetch(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: body })
          .then(function (res) {
            return res.text().then(function (txt) {
              var o = null;
              try { o = JSON.parse(txt); } catch (e1) { o = null; }
              if (!res.ok) {
                var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
                reject(new Error('HTTP ' + res.status + '：' + msg));
                return;
              }
              if (!o || typeof o !== 'object') { reject(new Error('后端返回不是合法 JSON：' + clip(txt, 200))); return; }
              resolve(o);
            });
          })
          .catch(function (err) {
            reject(new Error('请求失败：' + (err && err.message ? err.message : String(err))));
          });
      } else {
        try {
          var xhr = new XMLHttpRequest();
          xhr.open('POST', url, true);
          xhr.setRequestHeader('Content-Type', 'application/json');
          xhr.onreadystatechange = function () {
            if (xhr.readyState !== 4) return;
            var txt = xhr.responseText || '';
            var o = null;
            try { o = JSON.parse(txt); } catch (e2) { o = null; }
            if (xhr.status < 200 || xhr.status >= 300) {
              var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
              reject(new Error('HTTP ' + xhr.status + '：' + msg));
              return;
            }
            if (!o || typeof o !== 'object') { reject(new Error('后端返回不是合法 JSON：' + clip(txt, 200))); return; }
            resolve(o);
          };
          xhr.onerror = function () { reject(new Error('网络错误：无法连接 ' + url)); };
          xhr.send(body);
        } catch (e3) {
          reject(new Error('请求失败：' + (e3 && e3.message ? e3.message : String(e3))));
        }
      }
    });
  }

  function renderRefs(parent, refs) {
    if (!refs || !refs.length) return;
    var row = el('div', 'tl-row');
    row.appendChild(el('span', 'tl-empty', '引用：'));
    for (var i = 0; i < refs.length; i++) row.appendChild(el('span', 'tl-tag', refs[i]));
    parent.appendChild(row);
  }

  function renderResult(container, raw, st) {
    clear(container);
    var d = normalizeResult(raw);
    if (!d.ok) {
      container.appendChild(el('div', 'tl-err', '时间线重建失败：' + d.message + (d.code ? ('（' + d.code + '）') : '')));
      return;
    }
    st.last = d;

    container.appendChild(el('div', 'tl-review',
      '本时间线由「犀照」只读汇总案件数据库内真实记录自动生成，仅作办案辅助，须由办案人员人工复核；AI 增强内容如未启用或失败不会伪造展示。'));

    /* 总览 */
    var secO = el('div', 'tl-sec');
    var oh = el('div', 'tl-sec-h');
    oh.appendChild(el('b', '', '总览'));
    oh.appendChild(el('span', 'tl-badge dim', '记录 ' + d.count + ' 条'));
    oh.appendChild(el('span', 'tl-badge ok', '可排序 ' + d.count_dated + ' 条'));
    if (d.count_undated > 0) oh.appendChild(el('span', 'tl-badge warn', '未定时间 ' + d.count_undated + ' 条'));
    if (d.ai_enhanced && d.ai) oh.appendChild(el('span', 'tl-badge ok', '大模型增强已启用'));
    else oh.appendChild(el('span', 'tl-badge warn', '大模型增强未启用/失败'));
    secO.appendChild(oh);
    var tr = el('div', 'tl-axis-time', '时间范围：' + ((d.time_range.start || d.time_range.end) ?
      ((d.time_range.start || '（无）') + ' ~ ' + (d.time_range.end || '（无）')) : '（无可排序时间条目）'));
    secO.appendChild(tr);
    var srcRow = el('div', 'tl-row');
    var anySrc = false;
    for (var so = 0; so < SOURCE_ORDER.length; so++) {
      var key = SOURCE_ORDER[so];
      if (d.counts_by_source[key]) {
        anySrc = true;
        srcRow.appendChild(el('span', 'tl-badge src-' + sourceClass(key), sourceLabel(key) + ' ' + d.counts_by_source[key]));
      }
    }
    for (var ek in d.counts_by_source) {
      if (Object.prototype.hasOwnProperty.call(d.counts_by_source, ek) && SOURCE_ORDER.indexOf(ek) < 0) {
        anySrc = true;
        srcRow.appendChild(el('span', 'tl-badge src-other', str(ek) + ' ' + d.counts_by_source[ek]));
      }
    }
    if (anySrc) secO.appendChild(srcRow);
    container.appendChild(secO);

    /* AI 增强区 */
    var secA = el('div', 'tl-sec');
    var ah = el('div', 'tl-sec-h');
    ah.appendChild(el('b', '', '大模型增强'));
    secA.appendChild(ah);
    if (d.ai_enhanced && d.ai) {
      secA.appendChild(el('div', 'tl-hint', '以下由大模型基于上述时间线条目归纳，已校验引用与时间；仅作参考，须人工复核。'));
      /* 摘要 */
      var sumBox = el('div', 'tl-card ai');
      sumBox.appendChild(el('div', 'tl-card-title', '时间线总述'));
      sumBox.appendChild(el('div', 'tl-ai-sum', d.ai.summary || '（模型未给出总述）'));
      secA.appendChild(sumBox);
      /* 阶段 */
      if (d.ai.phases.length) {
        var phWrap = el('div', 'tl-sec');
        phWrap.appendChild(el('b', '', '阶段划分（' + d.ai.phases.length + ' 个）'));
        for (var pi = 0; pi < d.ai.phases.length; pi++) {
          var ph = d.ai.phases[pi];
          var pc = el('div', 'tl-card ai');
          pc.appendChild(el('div', 'tl-card-title', ph.label || '（未命名阶段）'));
          pc.appendChild(el('div', 'tl-axis-time', (ph.start || '待核实') + ' ~ ' + (ph.end || '待核实')));
          phWrap.appendChild(pc);
        }
        secA.appendChild(phWrap);
      }
      /* 异常 / 矛盾（红/黄） */
      if (d.ai.anomalies.length) {
        var anWrap = el('div', 'tl-sec');
        anWrap.appendChild(el('b', '', '异常 / 矛盾（' + d.ai.anomalies.length + ' 条）'));
        for (var ai = 0; ai < d.ai.anomalies.length; ai++) {
          var an = d.ai.anomalies[ai];
          var tone = anomalyTone(an);
          var ac = el('div', 'tl-card ' + tone);
          var ar = el('div', 'tl-row');
          ar.appendChild(el('span', 'tl-badge ' + (tone === 'high' ? 'warn' : 'dim'), tone === 'high' ? '异常' : '待核实'));
          ar.appendChild(el('span', 'tl-axis-time', an.ts || '待核实'));
          ac.appendChild(ar);
          ac.appendChild(el('div', 'tl-card-text', an.description || '（无描述）'));
          renderRefs(ac, an.refs);
          anWrap.appendChild(ac);
        }
        secA.appendChild(anWrap);
      }
      /* 关键时刻 */
      if (d.ai.key_moments.length) {
        var kmWrap = el('div', 'tl-sec');
        kmWrap.appendChild(el('b', '', '关键时刻（' + d.ai.key_moments.length + ' 条）'));
        for (var ki = 0; ki < d.ai.key_moments.length; ki++) {
          var km = d.ai.key_moments[ki];
          var kc = el('div', 'tl-card ai');
          var kr = el('div', 'tl-row');
          kr.appendChild(el('span', 'tl-badge dim', '关键时刻'));
          kr.appendChild(el('span', 'tl-axis-time', km.ts || '待核实'));
          kc.appendChild(kr);
          kc.appendChild(el('div', 'tl-card-text', km.text || '（无内容）'));
          renderRefs(kc, km.refs);
          kmWrap.appendChild(kc);
        }
        secA.appendChild(kmWrap);
      }
    } else {
      var reason = d.ai_error || '未启用大模型增强（未勾选或模型不可用）';
      secA.appendChild(el('div', 'tl-ai-warn', '未展示大模型增强内容：' + reason + '。以下仅显示库内真实时间线记录。'));
    }
    container.appendChild(secA);

    /* 竖向时间轴 */
    var secT = el('div', 'tl-sec');
    secT.appendChild(el('b', 'tl-sec-h', '时间轴（按时间升序，共 ' + d.items.length + ' 条）'));
    if (!d.items.length) secT.appendChild(el('div', 'tl-empty', '无可排序时间条目。'));
    var axis = el('div', 'tl-axis');
    var lastDate = '';
    for (var i = 0; i < d.items.length; i++) {
      var it = d.items[i];
      var datePart = clsDate(it.ts);
      if (datePart && datePart !== lastDate) {
        lastDate = datePart;
        var dateBox = el('div', '');
        dateBox.appendChild(el('span', 'tl-axis-date', datePart));
        axis.appendChild(dateBox);
      }
      var node = el('div', 'tl-axis-item');
      node.appendChild(el('span', 'tl-axis-dot src-' + sourceClass(it.source_type)));
      var body = el('div', 'tl-axis-body');
      var headRow = el('div', 'tl-row');
      headRow.appendChild(el('span', 'tl-axis-time', it.ts));
      headRow.appendChild(el('span', 'tl-badge src-' + sourceClass(it.source_type), sourceLabel(it.source_type)));
      body.appendChild(headRow);
      body.appendChild(el('div', 'tl-axis-title', it.title));
      if (it.detail) body.appendChild(el('div', 'tl-axis-detail', it.detail));
      if (it.ref_id) {
        var rr = el('div', 'tl-row');
        rr.appendChild(el('span', 'tl-tag', it.ref_id));
        body.appendChild(rr);
      }
      node.appendChild(body);
      axis.appendChild(node);
    }
    secT.appendChild(axis);
    container.appendChild(secT);

    /* 未定时间列表 */
    var secU = el('div', 'tl-sec');
    secU.appendChild(el('b', 'tl-sec-h', '未定时间记录（时间无法解析，保留原值，共 ' + d.undated.length + ' 条）'));
    if (!d.undated.length) secU.appendChild(el('div', 'tl-empty', '无未定时间记录。'));
    for (var u = 0; u < d.undated.length; u++) {
      var ud = d.undated[u];
      var ub = el('div', 'tl-und');
      var ur = el('div', 'tl-row');
      ur.appendChild(el('span', 'tl-axis-time', ud.ts || '（空）'));
      ur.appendChild(el('span', 'tl-badge src-' + sourceClass(ud.source_type), sourceLabel(ud.source_type)));
      ub.appendChild(ur);
      ub.appendChild(el('div', 'tl-axis-title', ud.title));
      if (ud.detail) ub.appendChild(el('div', 'tl-axis-detail', ud.detail));
      if (ud.ref_id) {
        var rr2 = el('div', 'tl-row');
        rr2.appendChild(el('span', 'tl-tag', ud.ref_id));
        ub.appendChild(rr2);
      }
      secU.appendChild(ub);
    }
    container.appendChild(secU);
  }

  /* 从 "YYYY-MM-DD HH:MM:SS" 取日期部分用于时间轴分组（失败返回空串） */
  function clsDate(ts) {
    var m = /^(\d{4}-\d{2}-\d{2})/.exec(str(ts));
    return m ? m[1] : '';
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.tl-root') : null;
    if (existing && existing.__xzTL) {
      var old = existing.__xzTL;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        old.last = null;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.status.className = 'tl-status';
        old.status.textContent = '';
      }
      return existing;
    }

    var root = el('div', 'tl-root');
    root.setAttribute('data-case', cid);
    var st = { caseId: cid, root: root, busy: false, disposed: false, last: null, result: null, status: null };

    var head = el('div', 'tl-head');
    head.appendChild(el('b', 'tl-title', '案件时间线自动重建（真实数据·可选大模型增强）'));
    head.appendChild(el('span', 'tl-sub', '只读汇总本案带时间的真实记录，统一解析排序；可选大模型生成阶段/异常/关键时刻'));
    root.appendChild(head);

    var trow = el('div', 'tl-row');
    var btnRun = el('button', 'tl-btn primary', '重建时间线');
    btnRun.type = 'button';
    var chip = el('label', 'tl-chip on');
    var cbAi = document.createElement('input');
    cbAi.type = 'checkbox';
    cbAi.checked = true;
    cbAi.onchange = function () {
      chip.className = cbAi.checked ? 'tl-chip on' : 'tl-chip';
    };
    chip.appendChild(cbAi);
    chip.appendChild(el('span', '', '大模型增强'));
    var btnMd = el('button', 'tl-btn mini', '复制 Markdown');
    btnMd.type = 'button'; btnMd.disabled = true;
    var btnDl = el('button', 'tl-btn mini', '导出 .md');
    btnDl.type = 'button'; btnDl.disabled = true;
    var btnJson = el('button', 'tl-btn mini', '复制 JSON');
    btnJson.type = 'button'; btnJson.disabled = true;
    trow.appendChild(btnRun);
    trow.appendChild(chip);
    trow.appendChild(btnMd);
    trow.appendChild(btnDl);
    trow.appendChild(btnJson);
    root.appendChild(trow);

    var status = el('div', 'tl-status');
    root.appendChild(status);
    root.appendChild(el('div', 'tl-hint',
      '只读案件数据库（不写库）；大模型增强仅当已配置模型且勾选时调用，失败时如实提示并仅返回基础时间线；所有结果须人工复核。'));

    var result = el('div', 'tl-results');
    root.appendChild(result);

    function setButtons(enabled) {
      btnMd.disabled = !enabled;
      btnDl.disabled = !enabled;
      btnJson.disabled = !enabled;
    }

    function flash(btn, okText, origText) {
      btn.textContent = okText;
      setTimeout(function () { try { btn.textContent = origText; } catch (e0) {} }, 1800);
    }

    function doRun() {
      if (st.busy) return;
      if (!st.caseId) {
        status.className = 'tl-status err';
        status.textContent = '缺少案件 ID，无法重建时间线。';
        return;
      }
      st.busy = true;
      btnRun.disabled = true;
      btnRun.textContent = '重建中…';
      setButtons(false);
      status.className = 'tl-status';
      status.textContent = (cbAi.checked ? '正在只读汇总案件时间记录并调用大模型增强，请稍候…' : '正在只读汇总案件时间记录，请稍候…');
      build({ caseId: st.caseId, useAi: cbAi.checked, maxItems: DEFAULT_MAX_ITEMS }).then(function (d) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '重建时间线';
        renderResult(result, d, st);
        if (d && d.ok !== false) {
          setButtons(true);
          status.className = 'tl-status ok';
          status.textContent = '时间线重建完成：记录 ' + (d.count != null ? d.count : 0) + ' 条（可排序 ' +
            (d.count_dated != null ? d.count_dated : 0) + '，未定时间 ' + (d.count_undated != null ? d.count_undated : 0) +
            '）；大模型增强：' + (d.ai_enhanced === true ? '已启用' : ('未启用/失败' + (d.ai_error ? ('（' + d.ai_error + '）') : ''))) +
            '；须人工复核。';
        } else {
          st.last = null;
          status.className = 'tl-status err';
          status.textContent = '时间线重建失败：' + String((d && (d.message || d.error)) || '后端返回 ok=false');
        }
      }).catch(function (err) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '重建时间线';
        status.className = 'tl-status err';
        status.textContent = '时间线重建失败：' + (err && err.message ? err.message : String(err));
        clear(result);
        result.appendChild(el('div', 'tl-err', '后端不可用或返回异常：' + (err && err.message ? err.message : String(err))));
      });
    }

    btnRun.onclick = doRun;
    btnMd.onclick = function () {
      if (!st.last) return;
      copyText(buildMarkdown(st.last)).then(function (ok) {
        if (ok) flash(btnMd, '已复制', '复制 Markdown');
        else flash(btnMd, '复制失败', '复制 Markdown');
      });
    };
    btnDl.onclick = function () {
      if (!st.last) return;
      var name = 'timeline_' + String(st.last.case_id || 'case').replace(/[^\w.-]+/g, '_') + '.md';
      if (downloadText(name, buildMarkdown(st.last))) flash(btnDl, '已导出', '导出 .md');
      else flash(btnDl, '导出失败', '导出 .md');
    };
    btnJson.onclick = function () {
      if (!st.last) return;
      copyText(JSON.stringify(st.last, null, 2)).then(function (ok) {
        if (ok) flash(btnJson, '已复制', '复制 JSON');
        else flash(btnJson, '复制失败', '复制 JSON');
      });
    };

    root.__xzTL = st;
    st.result = result;
    st.status = status;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    build: build,
    state: function () { return { stylesInjected: injected }; },
    _core: {
      normalizeResult: normalizeResult,
      buildPayload: buildPayload,
      buildMarkdown: buildMarkdown,
      formatSummary: formatSummary,
      sortItems: sortItems,
      anomalyTone: anomalyTone,
      sourceLabel: sourceLabel,
      sourceClass: sourceClass,
      normSource: normSource,
      clsDate: clsDate,
      clampInt: clampInt,
      SOURCE_META: SOURCE_META,
      SOURCE_ORDER: SOURCE_ORDER
    }
  };
  G.XzTimeline = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
