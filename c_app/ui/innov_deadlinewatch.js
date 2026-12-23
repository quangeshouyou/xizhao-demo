/* innov_deadlinewatch.js - 犀照「案件到期期限督办（真实期限 · 分级预警）」前端面板
 * 挂载：案件详情 → window.XzDeadlineWatch.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/deadline/watch'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /deadline/watch -> XzDeadlineWatch
 *      请求 { case_id?, horizon_hours?, include_done?, use_ai? }
 *      响应见 c_app/xz_deadlinewatch.h
 * 展示：时间范围筛选（24h/72h/7天/30天/全部逾期）、大模型建议开关（默认开）、
 *      “仅当前案件”勾选、刷新按钮（loading 禁用）、总览徽章、按紧急度排序的督办列表、
 *      AI 建议卡片（ai_enhanced=false 如实显示 ai_error，不伪造建议）、summary_text、
 *      需人工复核提示、复制 Markdown / 导出 .md / 复制 JSON；错误如实显示后端 message。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：normalizeResult / buildPayload / formatRemaining / toMarkdown 等挂载在 _core。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzDeadlineWatch && G.XzDeadlineWatch.attachCaseDetail) return;

  var STYLE_ID = 'xzDeadlineWatchStyle';
  var injected = false;

  var RANGE_OPTIONS = [
    { key: '24h', label: '24 小时', hours: 24 },
    { key: '72h', label: '72 小时', hours: 72 },
    { key: '7d', label: '7 天', hours: 168 },
    { key: '30d', label: '30 天', hours: 720 },
    { key: 'overdue', label: '全部逾期', hours: 1 }
  ];

  var ALERT_ORDER = ['overdue', 'critical', 'high', 'medium', 'low', 'normal', 'unknown', 'done'];
  var ALERT_RANK = { overdue: 0, critical: 1, high: 2, medium: 3, low: 4, normal: 5, unknown: 6, done: 7 };
  var ALERT_LABEL = {
    overdue: '已逾期', critical: '特急(≤4h)', high: '紧急(≤12h)', medium: '较急(≤24h)',
    low: '关注(≤72h)', normal: '正常', unknown: '不可解析', done: '已完成'
  };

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
  function toNum(v) {
    if (typeof v === 'number' && isFinite(v)) return v;
    if (typeof v === 'string' && v !== '') {
      var n = parseFloat(v);
      if (!isNaN(n) && isFinite(n)) return n;
    }
    return null;
  }
  function normAlert(a) {
    var t = trim(a).toLowerCase();
    if (ALERT_RANK[t] != null) return t;
    if (t === 'urgent' || t === 'critical') return 'critical';
    return 'unknown';
  }
  function alertLabel(a) { var k = normAlert(a); return ALERT_LABEL[k] || '不可解析'; }
  function rangeOpt(key) {
    for (var i = 0; i < RANGE_OPTIONS.length; i++) {
      if (RANGE_OPTIONS[i].key === key) return RANGE_OPTIONS[i];
    }
    return RANGE_OPTIONS[2];
  }

  /* 格式化剩余小时：负数 -> 逾期 X 小时；null -> 不可解析 */
  function formatRemaining(h, overdue) {
    if (h == null || typeof h !== 'number' || !isFinite(h)) return '剩余时间不可解析';
    if (h < 0 || overdue) {
      var oh = Math.abs(h);
      if (oh >= 48) return '逾期 ' + (Math.round(oh / 24 * 10) / 10) + ' 天（' + (Math.round(oh * 10) / 10) + ' 小时）';
      return '逾期 ' + (Math.round(oh * 10) / 10) + ' 小时';
    }
    if (h < 1) return '剩余 ' + Math.round(h * 60) + ' 分钟';
    if (h >= 48) return '剩余 ' + (Math.round(h / 24 * 10) / 10) + ' 天（' + (Math.round(h * 10) / 10) + ' 小时）';
    return '剩余 ' + (Math.round(h * 10) / 10) + ' 小时';
  }

  /* 构造请求体：{case_id?, horizon_hours, include_done, use_ai} */
  function buildPayload(opts) {
    var o = opts || {};
    var payload = {};
    var cid = trim(o.caseId || o.case_id || '');
    if (cid && o.only_case !== false) payload.case_id = cid;
    payload.horizon_hours = clampInt(o.horizon_hours != null ? o.horizon_hours : (o.horizon != null ? o.horizon : 168), 1, 8760, 168);
    payload.include_done = !!o.include_done;
    payload.use_ai = o.use_ai !== false;
    return payload;
  }

  /* 规范化后端响应（保持契约字段；按紧急度稳定排序；不做任何伪造） */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, code: 'BAD_RESPONSE', message: '后端未返回有效结果。', error: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'deadline_watch'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '督办清单生成失败'),
        error: str(d.error || d.message || '督办清单生成失败')
      };
    }
    var out = {
      ok: true,
      tool: str(d.tool || 'deadline_watch'),
      now: str(d.now),
      horizon_hours: clampInt(d.horizon_hours, 1, 8760, 168),
      count: clampInt(d.count, 0, 1000000, 0),
      overdue_count: clampInt(d.overdue_count, 0, 1000000, 0),
      counts_by_alert: {},
      outside_count: clampInt(d.outside_count, 0, 1000000, 0),
      items: [],
      unparsable: [],
      summary_text: str(d.summary_text),
      ai_enhanced: d.ai_enhanced === true,
      ai: null,
      ai_error: str(d.ai_error),
      requires_human_review: true
    };
    var c = (d.counts_by_alert && typeof d.counts_by_alert === 'object') ? d.counts_by_alert : {};
    for (var ak in c) {
      if (Object.prototype.hasOwnProperty.call(c, ak)) out.counts_by_alert[ak] = clampInt(c[ak], 0, 1000000, 0);
    }
    var arr = isArr(d.items) ? d.items : [];
    for (var i = 0; i < arr.length; i++) {
      var it = arr[i];
      if (!it || typeof it !== 'object') continue;
      var rh = toNum(it.remaining_hours);
      var alert = normAlert(it.alert);
      var id = str(it.id);
      out.items.push({
        id: id,
        ref_id: str(it.ref_id) || (id ? 'deadline:' + id : ''),
        case_id: str(it.case_id),
        case_no: str(it.case_no),
        case_title: str(it.case_title),
        name: str(it.name),
        due: str(it.due),
        due_ts: str(it.due_ts),
        remaining_hours: rh,
        overdue: it.overdue === true || alert === 'overdue',
        alert: alert,
        done: it.done === true || alert === 'done',
        notes: str(it.notes)
      });
    }
    out.items = sortItems(out.items);
    var ua = isArr(d.unparsable) ? d.unparsable : [];
    for (var j = 0; j < ua.length; j++) {
      var u = ua[j];
      if (!u || typeof u !== 'object') continue;
      out.unparsable.push({
        id: str(u.id), ref_id: str(u.ref_id), case_id: str(u.case_id),
        case_no: str(u.case_no), case_title: str(u.case_title),
        name: str(u.name), due: str(u.due)
      });
    }
    if (out.ai_enhanced && d.ai && typeof d.ai === 'object') {
      var adv = [];
      var al = isArr(d.ai.advice) ? d.ai.advice : [];
      for (var k = 0; k < al.length && adv.length < 30; k++) {
        var a = al[k];
        if (!a || typeof a !== 'object') continue;
        var act = str(a.action);
        if (!act) continue;
        adv.push({
          ref_id: str(a.ref_id),
          action: act,
          priority: clampInt(a.priority, 1, 99, 3)
        });
      }
      out.ai = { summary: str(d.ai.summary), advice: adv };
    } else {
      out.ai_enhanced = false;
      out.ai = null;
    }
    return out;
  }

  /* 紧急度排序：按 remaining_hours 升序（逾期最久在前）；unknown 其后；done 最后 */
  function itemSortKey(it) {
    if (!it) return [3, 0, ''];
    if (it.done) return [2, 0, str(it.ref_id)];
    if (it.remaining_hours == null) return [1, 0, str(it.ref_id)];
    return [0, it.remaining_hours, str(it.ref_id)];
  }
  function cmpItems(a, b) {
    var ka = itemSortKey(a), kb = itemSortKey(b);
    if (ka[0] !== kb[0]) return ka[0] - kb[0];
    if (ka[1] !== kb[1]) return ka[1] - kb[1];
    return ka[2] < kb[2] ? -1 : (ka[2] > kb[2] ? 1 : 0);
  }
  function sortItems(items) {
    if (!isArr(items)) return [];
    var wrapped = [];
    for (var i = 0; i < items.length; i++) wrapped.push({ it: items[i], idx: i });
    wrapped.sort(function (x, y) {
      var c = cmpItems(x.it, y.it);
      return c !== 0 ? c : x.idx - y.idx;
    });
    var out = [];
    for (var j = 0; j < wrapped.length; j++) out.push(wrapped[j].it);
    return out;
  }

  /* 导出 Markdown 文本 */
  function toMarkdown(raw) {
    var d = normalizeResult(raw);
    if (!d.ok) return '# 期限督办清单\n\n生成失败（' + d.code + '）：' + d.message + '\n';
    var L = [];
    L.push('# 期限督办清单');
    L.push('');
    L.push('- 生成时间（UTC）：' + (d.now || '未知'));
    L.push('- 督办范围：未来 ' + d.horizon_hours + ' 小时及全部逾期项');
    L.push('- 待督办总数：' + d.count + '（逾期 ' + d.overdue_count + '；范围外 ' + d.outside_count + ' 项）');
    L.push('- 摘要：' + (d.summary_text || '（无）'));
    L.push('');
    L.push('## 分级统计');
    var keys = ['overdue', 'critical', 'high', 'medium', 'low', 'normal', 'unknown', 'done'];
    for (var i = 0; i < keys.length; i++) {
      if (d.counts_by_alert[keys[i]] != null) L.push('- ' + alertLabel(keys[i]) + '：' + d.counts_by_alert[keys[i]]);
    }
    if (d.ai_enhanced && d.ai) {
      L.push('');
      L.push('## 大模型督办建议');
      L.push('');
      if (d.ai.summary) L.push('总述：' + d.ai.summary);
      for (var a = 0; a < d.ai.advice.length; a++) {
        var ad = d.ai.advice[a];
        L.push('- [P' + ad.priority + '] ' + (ad.ref_id || '') + '：' + ad.action);
      }
    } else if (d.ai_enhanced === false && d.ai_error) {
      L.push('');
      L.push('## 大模型督办建议');
      L.push('');
      L.push('未生成：' + d.ai_error);
    }
    L.push('');
    L.push('## 督办清单（按紧急度排序）');
    L.push('');
    if (!d.items.length) {
      L.push('（暂无待督办期限）');
    } else {
      for (var j = 0; j < d.items.length; j++) {
        var it = d.items[j];
        var who = [it.case_no, it.case_title].filter(function (x) { return !!x; }).join(' ');
        L.push((j + 1) + '. [' + alertLabel(it.alert) + '] ' + (it.name || '（未命名期限）') +
          (who ? ' — ' + who : ''));
        L.push('   - 到期：' + (it.due || '（空）') + (it.due_ts ? '（UTC ' + it.due_ts + '）' : '') +
          '；' + formatRemaining(it.remaining_hours, it.overdue));
        L.push('   - 引用：' + it.ref_id + (it.notes ? '；备注：' + it.notes : ''));
      }
    }
    if (d.unparsable.length) {
      L.push('');
      L.push('## 到期时间不可解析（需人工核实）');
      for (var u = 0; u < d.unparsable.length; u++) {
        L.push('- ' + d.unparsable[u].ref_id + '：' + d.unparsable[u].name + '，due=' + d.unparsable[u].due);
      }
    }
    L.push('');
    L.push('> 以上为只读督办辅助结果，须由办案人员人工复核；不得作为定案、处罚或处分依据。');
    return L.join('\n') + '\n';
  }

  function toJson(raw) {
    var d = normalizeResult(raw);
    try { return JSON.stringify(d, null, 2); } catch (e) { return '{}'; }
  }

  function formatSummary(raw) {
    var d = normalizeResult(raw);
    if (!d.ok) return '督办失败（' + d.code + '）：' + d.message;
    var lines = [];
    lines.push('生成时间(UTC)：' + (d.now || '未知') + '；范围：' + d.horizon_hours + ' 小时');
    lines.push('摘要：' + (d.summary_text || '（无）'));
    lines.push('总数 ' + d.count + '，逾期 ' + d.overdue_count + '，范围外 ' + d.outside_count);
    for (var i = 0; i < d.items.length; i++) {
      var it = d.items[i];
      lines.push('  ' + (i + 1) + '. [' + it.alert + '] ' + it.ref_id + ' ' + it.name + ' due=' + it.due + ' ' +
        formatRemaining(it.remaining_hours, it.overdue));
    }
    if (d.ai_enhanced && d.ai) lines.push('AI：' + d.ai.summary + '（建议 ' + d.ai.advice.length + ' 条）');
    else if (d.ai_error) lines.push('AI 未增强：' + d.ai_error);
    return lines.join('\n');
  }

  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.dw-root{margin:6px 0 4px;border:1px solid rgba(220,38,38,.28);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(253,248,246,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.dw-root *{box-sizing:border-box}',
      '.dw-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.dw-title{font-size:14px;font-weight:700}',
      '.dw-sub{font-size:10.5px;color:#7a879f}',
      '.dw-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.dw-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.dw-btn:hover{border-color:rgba(220,38,38,.5);color:#a32857;background:rgba(220,38,38,.05)}',
      '.dw-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.dw-btn.primary{background:linear-gradient(120deg,#b91c1c,#ef4444);border-color:transparent;color:#fff;font-weight:700}',
      '.dw-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.dw-select{height:26px;font-size:11px;border:1px solid rgba(23,38,74,.14);border-radius:8px;background:#fff;color:#1b2436;padding:0 6px;font-family:inherit}',
      '.dw-chip{display:inline-flex;align-items:center;gap:4px;height:26px;padding:0 9px;border:1px solid rgba(23,38,74,.14);border-radius:8px;background:#fff;font-size:11px;color:#33405a;cursor:pointer;user-select:none}',
      '.dw-chip input{margin:0;width:12px;height:12px;cursor:pointer}',
      '.dw-chip.on{border-color:rgba(220,38,38,.55);background:rgba(220,38,38,.07);color:#a32857;font-weight:700}',
      '.dw-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.dw-status.err{color:#a32857}.dw-status.ok{color:#1e7d4f}',
      '.dw-hint{font-size:10px;color:#8b96ab}',
      '.dw-review{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.15);border:1px solid rgba(255,196,102,.45);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '.dw-results{display:flex;flex-direction:column;gap:8px}',
      '.dw-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.dw-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.dw-sec-h b{font-size:12.5px}',
      '.dw-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.dw-badge.overdue{background:rgba(220,38,38,.14);border-color:rgba(220,38,38,.5);color:#a32857}',
      '.dw-badge.critical{background:rgba(239,68,68,.16);border-color:rgba(239,68,68,.5);color:#b91c1c}',
      '.dw-badge.high{background:rgba(245,158,11,.18);border-color:rgba(245,158,11,.55);color:#92400e}',
      '.dw-badge.medium{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.dw-badge.low{background:rgba(59,130,246,.12);border-color:rgba(59,130,246,.4);color:#1d4ed8}',
      '.dw-badge.normal{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.dw-badge.unknown{background:rgba(148,163,184,.2);border-color:rgba(148,163,184,.45);color:#4b5563}',
      '.dw-badge.done{background:rgba(148,163,184,.14);border-color:rgba(148,163,184,.35);color:#64748b}',
      '.dw-badge.dim{background:rgba(14,165,233,.10);border-color:rgba(14,165,233,.35);color:#0b6a8a}',
      '.dw-overview{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.dw-explain{font-size:11px;color:#3d4a63;white-space:pre-wrap;word-break:break-word}',
      '.dw-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #94a3b8;border-radius:9px;background:#fff;padding:8px 10px;display:flex;flex-direction:column;gap:4px}',
      '.dw-card.overdue{border-left-color:#dc2626}.dw-card.critical{border-left-color:#ef4444}.dw-card.high{border-left-color:#f59e0b}',
      '.dw-card.medium{border-left-color:#facc15}.dw-card.low{border-left-color:#3b82f6}.dw-card.normal{border-left-color:#4ade80}',
      '.dw-card.unknown{border-left-color:#94a3b8}.dw-card.done{border-left-color:#cbd5e1;opacity:.8}',
      '.dw-card-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.dw-meta{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.dw-remain{font-size:10.5px;font-weight:700;color:#a32857;word-break:break-word}',
      '.dw-remain.calm{color:#1e7d4f}',
      '.dw-notes{font-size:10.5px;color:#64748b;word-break:break-word}',
      '.dw-tag{font-size:9.5px;padding:1px 6px;border-radius:6px;border:1px solid rgba(14,165,233,.3);background:rgba(14,165,233,.06);color:#0b6a8a;word-break:break-all}',
      '.dw-ai-sum{font-size:11px;color:#33405a;white-space:pre-wrap;word-break:break-word}',
      '.dw-ai-item{font-size:10.5px;color:#0b6a8a;background:rgba(14,165,233,.06);border-radius:7px;padding:4px 8px;display:flex;flex-direction:column;gap:2px}',
      '.dw-ai-act{word-break:break-word}',
      '.dw-ai-err{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.14);border-radius:7px;padding:5px 9px;word-break:break-word}',
      '.dw-empty{font-size:11px;color:#7a879f;padding:3px 2px}',
      '.dw-err{font-size:10.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.3);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '@media(max-width:760px){.dw-root{padding:10px}}'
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
      var blob = new Blob([text], { type: 'text/markdown;charset=utf-8' });
      var url = (typeof URL !== 'undefined' && URL.createObjectURL) ? URL.createObjectURL(blob) : '';
      if (!url) return false;
      var a = document.createElement('a');
      a.href = url;
      a.download = filename;
      a.style.display = 'none';
      (document.body || document.documentElement).appendChild(a);
      a.click();
      if (a.parentNode) a.parentNode.removeChild(a);
      setTimeout(function () { try { URL.revokeObjectURL(url); } catch (e0) {} }, 2000);
      return true;
    } catch (e1) { return false; }
  }

  /* 调用后端督办：POST /deadline/watch；opts 可为对象 {caseId, only_case, horizon_hours, use_ai, ...} */
  function run(opts) {
    return new Promise(function (resolve, reject) {
      var payload = buildPayload(opts);
      var url = String(apiBase()).replace(/\/+$/, '') + '/deadline/watch';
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

  function renderResult(container, raw) {
    clear(container);
    var d = normalizeResult(raw);
    if (!d.ok) {
      container.appendChild(el('div', 'dw-err', '督办失败：' + d.message + (d.code ? ('（' + d.code + '）') : '')));
      return;
    }
    /* 需人工复核提示（始终显示） */
    container.appendChild(el('div', 'dw-review',
      '以下为只读期限督办辅助结果，须由办案人员人工复核；不得作为定案、处罚或处分依据。期限与法律适用请以原始卷宗及现行规定为准。'));

    /* 总览徽章 */
    var secO = el('div', 'dw-sec');
    var oh = el('div', 'dw-sec-h');
    oh.appendChild(el('b', '', '督办总览'));
    oh.appendChild(el('span', 'dw-badge dim', '总数 ' + d.count));
    oh.appendChild(el('span', 'dw-badge overdue', '逾期 ' + (d.counts_by_alert.overdue != null ? d.counts_by_alert.overdue : d.overdue_count)));
    oh.appendChild(el('span', 'dw-badge critical', 'critical ' + (d.counts_by_alert.critical || 0)));
    oh.appendChild(el('span', 'dw-badge high', 'high ' + (d.counts_by_alert.high || 0)));
    oh.appendChild(el('span', 'dw-badge medium', 'medium ' + (d.counts_by_alert.medium || 0)));
    oh.appendChild(el('span', 'dw-badge low', 'low ' + (d.counts_by_alert.low || 0)));
    if (d.counts_by_alert.normal) oh.appendChild(el('span', 'dw-badge normal', 'normal ' + d.counts_by_alert.normal));
    if (d.counts_by_alert.unknown) oh.appendChild(el('span', 'dw-badge unknown', 'unknown ' + d.counts_by_alert.unknown));
    if (d.counts_by_alert.done) oh.appendChild(el('span', 'dw-badge done', '已完成 ' + d.counts_by_alert.done));
    if (d.outside_count) oh.appendChild(el('span', 'dw-badge', '范围外 ' + d.outside_count));
    secO.appendChild(oh);
    secO.appendChild(el('div', 'dw-meta', '生成时间（UTC）：' + (d.now || '未知') + '；督办范围：未来 ' + d.horizon_hours + ' 小时及全部逾期项'));
    if (d.summary_text) secO.appendChild(el('div', 'dw-explain', d.summary_text));
    container.appendChild(secO);

    /* AI 建议卡片 */
    var secA = el('div', 'dw-sec');
    var ah = el('div', 'dw-sec-h');
    ah.appendChild(el('b', '', '大模型督办建议'));
    if (d.ai_enhanced) ah.appendChild(el('span', 'dw-badge normal', '已增强'));
    else ah.appendChild(el('span', 'dw-badge unknown', '未增强'));
    secA.appendChild(ah);
    if (d.ai_enhanced && d.ai) {
      if (d.ai.summary) secA.appendChild(el('div', 'dw-ai-sum', d.ai.summary));
      if (!d.ai.advice.length) secA.appendChild(el('div', 'dw-empty', '模型未给出建议步骤。'));
      for (var i = 0; i < d.ai.advice.length; i++) {
        (function (ad) {
          var box = el('div', 'dw-ai-item');
          var r = el('div', 'dw-row');
          r.appendChild(el('span', 'dw-badge dim', 'P' + ad.priority));
          r.appendChild(el('span', 'dw-tag', ad.ref_id || '（无引用）'));
          box.appendChild(r);
          box.appendChild(el('div', 'dw-ai-act', ad.action));
          secA.appendChild(box);
        })(d.ai.advice[i]);
      }
    } else if (d.ai_error) {
      secA.appendChild(el('div', 'dw-ai-err', '未生成大模型建议：' + d.ai_error + '（不伪造建议，以下确定性督办清单仍可用）'));
    } else {
      secA.appendChild(el('div', 'dw-empty', '未启用大模型督办建议，仅显示确定性督办清单。'));
    }
    container.appendChild(secA);

    /* 督办列表（按紧急度排序） */
    var secL = el('div', 'dw-sec');
    secL.appendChild(el('b', 'dw-sec-h', '督办清单（按紧急度排序，' + d.items.length + ' 项）'));
    if (!d.items.length) {
      secL.appendChild(el('div', 'dw-empty', '当前督办范围（未来 ' + d.horizon_hours + ' 小时及全部逾期）内暂无待督办期限。' +
        (d.outside_count ? '（另有 ' + d.outside_count + ' 项在范围之外）' : '')));
    }
    for (var j = 0; j < d.items.length; j++) {
      (function (it) {
        var card = el('div', 'dw-card ' + it.alert);
        var row = el('div', 'dw-row');
        row.appendChild(el('span', 'dw-badge ' + it.alert, alertLabel(it.alert)));
        if (it.done) row.appendChild(el('span', 'dw-badge done', '已完成'));
        if (it.alert === 'unknown') row.appendChild(el('span', 'dw-badge unknown', '到期时间不可解析'));
        row.appendChild(el('span', 'dw-tag', it.ref_id || '（无引用）'));
        card.appendChild(row);
        var who = [it.case_no, it.case_title].filter(function (x) { return !!x; }).join(' · ');
        if (who) card.appendChild(el('div', 'dw-meta', '案件：' + who));
        card.appendChild(el('div', 'dw-card-title', (j + 1) + '. ' + (it.name || '（未命名期限）')));
        card.appendChild(el('div', 'dw-meta', '到期：' + (it.due || '（空）') + (it.due_ts ? '（UTC ' + it.due_ts + '）' : '')));
        var remCls = (it.remaining_hours != null && it.remaining_hours >= 0 && it.alert !== 'overdue') ? 'dw-remain calm' : 'dw-remain';
        card.appendChild(el('div', remCls, formatRemaining(it.remaining_hours, it.overdue)));
        if (it.notes) card.appendChild(el('div', 'dw-notes', '备注：' + it.notes));
        secL.appendChild(card);
      })(d.items[j]);
    }
    container.appendChild(secL);

    /* 不可解析列表 */
    if (d.unparsable.length) {
      var secU = el('div', 'dw-sec');
      secU.appendChild(el('b', 'dw-sec-h', '到期时间不可解析（' + d.unparsable.length + ' 项，需人工核实原始时间）'));
      for (var u = 0; u < d.unparsable.length; u++) {
        var it2 = d.unparsable[u];
        secU.appendChild(el('div', 'dw-meta', '· ' + (it2.ref_id || it2.id) + ' ' + (it2.name || '') + ' — due=' + (it2.due || '（空）')));
      }
      container.appendChild(secU);
    }

    /* 导出按钮 */
    var erow = el('div', 'dw-row');
    var btnMd = el('button', 'dw-btn mini', '复制 Markdown');
    btnMd.type = 'button';
    btnMd.onclick = function () {
      copyText(toMarkdown(raw)).then(function (ok) {
        btnMd.textContent = ok ? '已复制 Markdown' : '复制失败，请手动选择';
        if (ok) setTimeout(function () { try { btnMd.textContent = '复制 Markdown'; } catch (e0) {} }, 1800);
      });
    };
    var btnExport = el('button', 'dw-btn mini', '导出 .md');
    btnExport.type = 'button';
    btnExport.onclick = function () {
      var ok = downloadText('deadline_watch_' + (d.now || '').replace(/[^0-9]/g, '').slice(0, 14) + '.md', toMarkdown(raw));
      if (!ok) {
        btnExport.textContent = '导出失败';
        setTimeout(function () { try { btnExport.textContent = '导出 .md'; } catch (e1) {} }, 1800);
      }
    };
    var btnJson = el('button', 'dw-btn mini', '复制 JSON');
    btnJson.type = 'button';
    btnJson.onclick = function () {
      copyText(toJson(raw)).then(function (ok) {
        btnJson.textContent = ok ? '已复制 JSON' : '复制失败，请手动选择';
        if (ok) setTimeout(function () { try { btnJson.textContent = '复制 JSON'; } catch (e2) {} }, 1800);
      });
    };
    erow.appendChild(btnMd);
    erow.appendChild(btnExport);
    erow.appendChild(btnJson);
    container.appendChild(erow);
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.dw-root') : null;
    if (existing && existing.__xzDW) {
      var old = existing.__xzDW;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.status.className = 'dw-status';
        old.status.textContent = '';
        if (old.onlyCaseChip && old.onlyCase) {
          old.onlyCase.checked = !!cid;
          old.onlyCaseChip.className = old.onlyCase.checked ? 'dw-chip on' : 'dw-chip';
        }
      }
      return existing;
    }

    var root = el('div', 'dw-root');
    root.setAttribute('data-case', cid);
    var st = { caseId: cid, root: root, busy: false, disposed: false, result: null, status: null };

    var head = el('div', 'dw-head');
    head.appendChild(el('b', 'dw-title', '期限督办（真实期限 · 分级预警）'));
    head.appendChild(el('span', 'dw-sub', '只读汇总真实期限内未完成事项（含已逾期），计算剩余时间并按紧急度排序；不编造库外内容'));
    root.appendChild(head);

    /* 筛选行 */
    var frow = el('div', 'dw-row');
    frow.appendChild(el('span', 'dw-sub', '时间范围：'));
    var sel = el('select', 'dw-select');
    for (var ri = 0; ri < RANGE_OPTIONS.length; ri++) {
      var opt = document.createElement('option');
      opt.value = RANGE_OPTIONS[ri].key;
      opt.textContent = RANGE_OPTIONS[ri].label;
      if (RANGE_OPTIONS[ri].key === '7d') opt.selected = true;
      sel.appendChild(opt);
    }
    frow.appendChild(sel);

    var aiChip = el('label', 'dw-chip on');
    var cbAi = document.createElement('input');
    cbAi.type = 'checkbox';
    cbAi.checked = true;
    cbAi.onchange = function () { aiChip.className = cbAi.checked ? 'dw-chip on' : 'dw-chip'; };
    aiChip.appendChild(cbAi);
    aiChip.appendChild(el('span', '', '大模型督办建议'));
    frow.appendChild(aiChip);

    var onlyChip = el('label', 'dw-chip' + (cid ? ' on' : ''));
    var cbOnly = document.createElement('input');
    cbOnly.type = 'checkbox';
    cbOnly.checked = !!cid;
    cbOnly.disabled = !cid;
    cbOnly.onchange = function () { onlyChip.className = cbOnly.checked ? 'dw-chip on' : 'dw-chip'; };
    onlyChip.appendChild(cbOnly);
    onlyChip.appendChild(el('span', '', '仅当前案件'));
    frow.appendChild(onlyChip);

    var btnRun = el('button', 'dw-btn primary', '刷新督办清单');
    btnRun.type = 'button';
    var btnClear = el('button', 'dw-btn', '清空');
    btnClear.type = 'button';
    frow.appendChild(btnRun);
    frow.appendChild(btnClear);
    root.appendChild(frow);

    var status = el('div', 'dw-status');
    root.appendChild(status);
    root.appendChild(el('div', 'dw-hint',
      '仅只读真实期限数据库（不写库、不读密钥）；大模型未配置或失败时如实提示并返回确定性清单；结果仅作办案辅助，必须人工复核。'));

    var result = el('div', 'dw-results');
    root.appendChild(result);

    function doRun() {
      if (st.busy) return;
      var ro = rangeOpt(sel.value);
      var o = {
        caseId: st.caseId,
        only_case: !!(st.caseId && cbOnly.checked && !cbOnly.disabled),
        horizon_hours: ro.hours,
        use_ai: cbAi.checked,
        include_done: false
      };
      st.busy = true;
      btnRun.disabled = true;
      btnRun.textContent = '刷新中…';
      status.className = 'dw-status';
      status.textContent = cbAi.checked
        ? '正在只读汇总期限并调用大模型生成督办建议，请稍候…（可能需要数十秒）'
        : '正在只读汇总期限并计算分级预警…';
      run(o).then(function (d) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '刷新督办清单';
        renderResult(result, d);
        if (d && d.ok !== false) {
          status.className = 'dw-status ok';
          status.textContent = '督办清单已生成：共 ' + (d.count != null ? d.count : 0) + ' 项，逾期 ' +
            (d.overdue_count != null ? d.overdue_count : 0) + ' 项' +
            (d.ai_enhanced ? '；已附大模型建议' : '；未附大模型建议') + '（须人工复核）。';
        } else {
          status.className = 'dw-status err';
          status.textContent = '督办失败：' + String((d && (d.message || d.error)) || '后端返回 ok=false');
        }
      }).catch(function (err) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '刷新督办清单';
        status.className = 'dw-status err';
        status.textContent = '督办失败：' + (err && err.message ? err.message : String(err));
        clear(result);
        result.appendChild(el('div', 'dw-err', '后端不可用或返回异常：' + (err && err.message ? err.message : String(err))));
      });
    }

    btnRun.onclick = doRun;
    btnClear.onclick = function () {
      if (st.busy) return;
      clear(result);
      status.className = 'dw-status';
      status.textContent = '';
    };

    root.__xzDW = st;
    st.result = result;
    st.status = status;
    st.onlyCase = cbOnly;
    st.onlyCaseChip = onlyChip;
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
      normalizeResult: normalizeResult,
      buildPayload: buildPayload,
      sortItems: sortItems,
      cmpItems: cmpItems,
      alertLabel: alertLabel,
      normAlert: normAlert,
      formatRemaining: formatRemaining,
      toMarkdown: toMarkdown,
      toJson: toJson,
      formatSummary: formatSummary,
      clampInt: clampInt,
      RANGE_OPTIONS: RANGE_OPTIONS,
      ALERT_ORDER: ALERT_ORDER
    }
  };
  G.XzDeadlineWatch = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
