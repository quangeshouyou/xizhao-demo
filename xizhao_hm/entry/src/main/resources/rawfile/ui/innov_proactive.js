/* innov_proactive.js - 犀照「案件主动助手（真实 DB 主动提醒 + 已读确认）」前端面板
 * 挂载：案件详情 → window.XzProactive.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/proactive/scan'（只读扫描）
 *       POST ... + '/proactive/ack'（确认已读：写 proactive_acks + 审计）
 *       run(payload) / ack(payload) 直接发送对应请求体；_core 暴露纯逻辑供测试。
 * 面板：扫描主动提醒（primary，自动带当前 caseId）、清空、显示已确认、复制 JSON、复制 Markdown、导出 .md；
 *       统计徽章（by_kind / by_severity / total / acked）、提醒卡片（severity 徽章、kind 标签、title、detail、
 *       case_no、ref、suggested_action、时间）、每条「已读/确认」按钮（成功后标记已读并按过滤移除/刷新，
 *       失败如实提示）、加载/错误/空态（暂无需要关注的提醒）、须人工复核提示。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzProactive && G.XzProactive.attachCaseDetail) return;

  var STYLE_ID = 'xzProactiveStyle';
  var injected = false;

  var KIND_ORDER = ['deadline', 'todo', 'conflict', 'evidence', 'document', 'recon', 'other'];
  var SEVERITY_ORDER = ['critical', 'high', 'medium', 'low'];
  var KIND_RANK = { deadline: 0, todo: 1, conflict: 2, evidence: 3, document: 4, recon: 5, other: 6 };
  var SEVERITY_RANK = { critical: 0, high: 1, medium: 2, low: 3 };
  var KIND_LABEL = {
    deadline: '期限', todo: '待办', conflict: '冲突', evidence: '证据',
    document: '文书', recon: '重建', other: '其他'
  };
  var SEVERITY_LABEL = { critical: '紧急', high: '高', medium: '中', low: '低' };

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
  function normSeverity(s) {
    var t = trim(s).toLowerCase();
    if (SEVERITY_RANK[t] != null) return t;
    if (t === 'urgent') return 'critical';
    if (t === 'warn' || t === 'warning') return 'medium';
    return 'low';
  }
  function normKind(k) {
    var t = trim(k).toLowerCase();
    if (KIND_RANK[t] != null) return t;
    return 'other';
  }
  function severityLabel(s) { var k = normSeverity(s); return SEVERITY_LABEL[k] || k; }
  function kindLabel(k) { var t = normKind(k); return KIND_LABEL[t] || t; }

  /* 构造 /proactive/scan 请求体 */
  function buildPayload(opts) {
    var o = opts || {};
    var payload = {};
    var cid = trim(o.caseId || o.case_id || '');
    if (cid) payload.case_id = cid;
    payload.limit = clampInt(o.limit != null ? o.limit : 50, 1, 500, 50);
    payload.options = {
      horizon_hours: clampInt(o.horizon_hours != null ? o.horizon_hours : 72, 1, 8760, 72),
      todo_timeout_hours: clampInt(o.todo_timeout_hours != null ? o.todo_timeout_hours : 24, 1, 720, 24),
      include_acked: !!o.include_acked
    };
    return payload;
  }

  function emptyCounts() {
    var c = { by_kind: {}, by_severity: {}, total: 0, acked: 0 };
    for (var i = 0; i < KIND_ORDER.length; i++) c.by_kind[KIND_ORDER[i]] = 0;
    for (var j = 0; j < SEVERITY_ORDER.length; j++) c.by_severity[SEVERITY_ORDER[j]] = 0;
    return c;
  }

  /* 规范化扫描响应（保持契约字段；按严重度稳定排序；不做任何伪造） */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return {
        ok: false, tool: 'proactive_scan', code: 'BAD_RESPONSE', message: '后端未返回有效结果。',
        error: '后端未返回有效结果。', case_id: '', generated_at: '', summary: '', warnings: [],
        items: [], total: 0, counts: emptyCounts(), requires_human_review: true
      };
    }
    if (d.ok === false) {
      return {
        ok: false, tool: str(d.tool || 'proactive_scan'), code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '主动扫描失败'),
        error: str(d.error || d.message || '主动扫描失败'),
        case_id: '', generated_at: '', summary: '', warnings: [],
        items: [], total: 0, counts: emptyCounts(), requires_human_review: true
      };
    }
    var out = {
      ok: true,
      tool: str(d.tool || 'proactive_scan'),
      case_id: str(d.case_id),
      generated_at: str(d.generated_at),
      summary: str(d.summary),
      warnings: [],
      items: [],
      total: 0,
      counts: emptyCounts(),
      requires_human_review: true
    };
    var wa = isArr(d.warnings) ? d.warnings : [];
    for (var w = 0; w < wa.length; w++) out.warnings.push(str(wa[w]));
    var arr = isArr(d.items) ? d.items : [];
    for (var i = 0; i < arr.length; i++) {
      var it = arr[i];
      if (!it || typeof it !== 'object') continue;
      var id = str(it.id);
      var ref = str(it.ref) || id;
      out.items.push({
        id: id || ref,
        kind: normKind(it.kind),
        severity: normSeverity(it.severity),
        title: str(it.title),
        detail: str(it.detail),
        case_id: str(it.case_id),
        case_no: str(it.case_no),
        case_title: str(it.case_title),
        source: str(it.source),
        ref: ref,
        suggested_action: str(it.suggested_action),
        created_at: str(it.created_at),
        acked: it.acked === true,
        acked_at: str(it.acked_at),
        acked_by: str(it.acked_by)
      });
    }
    out.items = sortItems(out.items);
    out.total = out.items.length;
    for (var a = 0; a < out.items.length; a++) {
      out.counts.by_kind[out.items[a].kind] = (out.counts.by_kind[out.items[a].kind] || 0) + 1;
      out.counts.by_severity[out.items[a].severity] = (out.counts.by_severity[out.items[a].severity] || 0) + 1;
    }
    out.counts.total = out.items.length;
    var dc = (d.counts && typeof d.counts === 'object') ? d.counts : null;
    if (dc && typeof dc.acked === 'number' && isFinite(dc.acked)) {
      out.counts.acked = clampInt(dc.acked, 0, 1000000, 0);
    } else {
      var ac = 0;
      for (var b = 0; b < out.items.length; b++) if (out.items[b].acked) ac++;
      out.counts.acked = ac;
    }
    return out;
  }

  /* 规范化确认响应 */
  function normalizeAck(r) {
    if (!r || typeof r !== 'object') {
      return { ok: false, tool: 'proactive_ack', code: 'BAD_RESPONSE', message: '后端未返回有效结果。', error: '后端未返回有效结果。' };
    }
    if (r.ok === false) {
      return {
        ok: false, tool: str(r.tool || 'proactive_ack'), code: str(r.code || 'ERROR'),
        message: str(r.message || r.error || '确认失败'),
        error: str(r.error || r.message || '确认失败')
      };
    }
    return {
      ok: true,
      tool: str(r.tool || 'proactive_ack'),
      id: str(r.id),
      acked: r.acked === true,
      kind: str(r.kind),
      severity: str(r.severity),
      case_id: str(r.case_id),
      ref: str(r.ref),
      actor: str(r.actor),
      note: str(r.note),
      acked_at: str(r.acked_at),
      audit: r.audit === true,
      message: str(r.message)
    };
  }

  /* 排序：severity → kind → created_at → id */
  function cmpItems(a, b) {
    var sa = SEVERITY_RANK[a.severity] != null ? SEVERITY_RANK[a.severity] : 9;
    var sb = SEVERITY_RANK[b.severity] != null ? SEVERITY_RANK[b.severity] : 9;
    if (sa !== sb) return sa - sb;
    var ka = KIND_RANK[a.kind] != null ? KIND_RANK[a.kind] : 9;
    var kb = KIND_RANK[b.kind] != null ? KIND_RANK[b.kind] : 9;
    if (ka !== kb) return ka - kb;
    var ca = str(a.created_at), cb = str(b.created_at);
    if (ca !== cb) return ca < cb ? -1 : 1;
    var ia = str(a.id), ib = str(b.id);
    return ia < ib ? -1 : (ia > ib ? 1 : 0);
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

  /* 导出 Markdown */
  function toMarkdown(raw) {
    var d = normalizeResult(raw);
    if (!d.ok) return '# 案件主动提醒清单\n\n生成失败（' + d.code + '）：' + d.message + '\n';
    var L = [];
    L.push('# 案件主动提醒清单');
    L.push('');
    L.push('- 生成时间：' + (d.generated_at || '未知'));
    L.push('- 限定案件：' + (d.case_id || '全部案件'));
    L.push('- 提醒总数：' + d.counts.total + '（已确认 ' + d.counts.acked + '）');
    L.push('- 按严重度：critical ' + d.counts.by_severity.critical + '、high ' + d.counts.by_severity.high +
      '、medium ' + d.counts.by_severity.medium + '、low ' + d.counts.by_severity.low);
    L.push('- 按类型：期限 ' + d.counts.by_kind.deadline + '、待办 ' + d.counts.by_kind.todo +
      '、冲突 ' + d.counts.by_kind.conflict + '、证据 ' + d.counts.by_kind.evidence +
      '、文书 ' + d.counts.by_kind.document + '、重建 ' + d.counts.by_kind.recon + '、其他 ' + d.counts.by_kind.other);
    L.push('- 摘要：' + (d.summary || '（无）'));
    L.push('');
    L.push('## 提醒清单（按严重度排序）');
    L.push('');
    if (!d.items.length) {
      L.push('（暂无需要关注的提醒）');
    } else {
      for (var j = 0; j < d.items.length; j++) {
        var it = d.items[j];
        var who = [it.case_no, it.case_title].filter(function (x) { return !!x; }).join(' ');
        L.push((j + 1) + '. [' + severityLabel(it.severity) + '/' + kindLabel(it.kind) + '] ' + (it.title || '（无标题）') +
          (it.acked ? ' [已确认]' : ''));
        if (who) L.push('   - 案件：' + who);
        L.push('   - 引用：' + (it.ref || it.id) + '；来源表：' + (it.source || '-') + '；时间：' + (it.created_at || '-'));
        if (it.detail) L.push('   - 说明：' + it.detail);
        if (it.suggested_action) L.push('   - 建议行动：' + it.suggested_action);
        if (it.acked && it.acked_at) L.push('   - 确认时间：' + it.acked_at + (it.acked_by ? '（' + it.acked_by + '）' : ''));
      }
    }
    if (d.warnings.length) {
      L.push('');
      L.push('## 扫描提示（warnings）');
      for (var w = 0; w < d.warnings.length; w++) L.push('- ' + d.warnings[w]);
    }
    L.push('');
    L.push('> 以上为基于真实数据库规则的主动提醒，须由办案人员人工复核；「已读/确认」仅记录已知悉，不代表问题已实际处置。');
    return L.join('\n') + '\n';
  }

  function toJson(raw) {
    var d = normalizeResult(raw);
    try { return JSON.stringify(d, null, 2); } catch (e) { return '{}'; }
  }

  function formatSummary(raw) {
    var d = normalizeResult(raw);
    if (!d.ok) return '主动扫描失败（' + d.code + '）：' + d.message;
    var lines = [];
    lines.push('生成时间：' + (d.generated_at || '未知') + '；' + (d.case_id ? '案件：' + d.case_id : '全部案件'));
    lines.push('摘要：' + (d.summary || '（无）'));
    lines.push('总数 ' + d.counts.total + '，已确认 ' + d.counts.acked);
    for (var i = 0; i < d.items.length; i++) {
      var it = d.items[i];
      lines.push('  ' + (i + 1) + '. [' + it.severity + '/' + it.kind + '] ' + it.ref + ' ' + it.title + (it.acked ? ' [已确认]' : ''));
    }
    if (d.warnings.length) lines.push('提示：' + d.warnings.join('；'));
    return lines.join('\n');
  }

  function postJson(path, payload) {
    return new Promise(function (resolve, reject) {
      var url = String(apiBase()).replace(/\/+$/, '') + path;
      var body;
      try { body = JSON.stringify(payload && typeof payload === 'object' ? payload : {}); }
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

  /* 调用后端：run(payload) 发送 /proactive/scan 请求体；ack(payload) 发送 /proactive/ack 请求体 */
  function run(payload) {
    var body = (payload && typeof payload === 'object') ? payload : {};
    return postJson('/proactive/scan', body);
  }
  function ack(payload) {
    var p = (payload && typeof payload === 'object') ? payload : {};
    var id = trim(p.id);
    if (!id) {
      return Promise.resolve(normalizeAck({
        tool: 'proactive_ack', ok: false, code: 'BAD_REQUEST', message: 'id 必须为非空字符串'
      }));
    }
    var body = { id: id };
    var actor = trim(p.actor);
    if (actor) body.actor = actor;
    var note = trim(p.note);
    if (note) body.note = note;
    return postJson('/proactive/ack', body);
  }

  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.pa-root{margin:6px 0 4px;border:1px solid rgba(37,99,235,.28);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(246,249,255,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.pa-root *{box-sizing:border-box}',
      '.pa-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.pa-title{font-size:14px;font-weight:700}',
      '.pa-sub{font-size:10.5px;color:#7a879f}',
      '.pa-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.pa-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.pa-btn:hover{border-color:rgba(37,99,235,.5);color:#1d4ed8;background:rgba(37,99,235,.05)}',
      '.pa-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.pa-btn.primary{background:linear-gradient(120deg,#1d4ed8,#3b82f6);border-color:transparent;color:#fff;font-weight:700}',
      '.pa-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.pa-chip{display:inline-flex;align-items:center;gap:4px;height:26px;padding:0 9px;border:1px solid rgba(23,38,74,.14);border-radius:8px;background:#fff;font-size:11px;color:#33405a;cursor:pointer;user-select:none}',
      '.pa-chip input{margin:0;width:12px;height:12px;cursor:pointer}',
      '.pa-chip.on{border-color:rgba(37,99,235,.55);background:rgba(37,99,235,.07);color:#1d4ed8;font-weight:700}',
      '.pa-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.pa-status.err{color:#a32857}.pa-status.ok{color:#1e7d4f}',
      '.pa-hint{font-size:10px;color:#8b96ab}',
      '.pa-review{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.15);border:1px solid rgba(255,196,102,.45);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '.pa-results{display:flex;flex-direction:column;gap:8px}',
      '.pa-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.pa-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.pa-sec-h b{font-size:12.5px}',
      '.pa-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.pa-badge.dim{background:rgba(14,165,233,.10);border-color:rgba(14,165,233,.35);color:#0b6a8a}',
      '.pa-badge.acked{background:rgba(74,222,128,.16);border-color:rgba(74,222,128,.5);color:#1e7d4f}',
      '.pa-badge.sev-critical{background:rgba(220,38,38,.15);border-color:rgba(220,38,38,.5);color:#a32857}',
      '.pa-badge.sev-high{background:rgba(245,158,11,.18);border-color:rgba(245,158,11,.55);color:#92400e}',
      '.pa-badge.sev-medium{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.pa-badge.sev-low{background:rgba(59,130,246,.12);border-color:rgba(59,130,246,.4);color:#1d4ed8}',
      '.pa-badge.kind-deadline{background:rgba(220,38,38,.08);border-color:rgba(220,38,38,.3);color:#a32857}',
      '.pa-badge.kind-todo{background:rgba(59,130,246,.10);border-color:rgba(59,130,246,.35);color:#1d4ed8}',
      '.pa-badge.kind-conflict{background:rgba(168,85,247,.10);border-color:rgba(168,85,247,.35);color:#6b21a8}',
      '.pa-badge.kind-evidence{background:rgba(14,165,233,.10);border-color:rgba(14,165,233,.35);color:#0b6a8a}',
      '.pa-badge.kind-document{background:rgba(16,185,129,.10);border-color:rgba(16,185,129,.35);color:#0f766e}',
      '.pa-badge.kind-recon{background:rgba(245,158,11,.10);border-color:rgba(245,158,11,.35);color:#92400e}',
      '.pa-badge.kind-other{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.45);color:#4b5563}',
      '.pa-badge.case{background:rgba(23,38,74,.06)}',
      '.pa-explain{font-size:11px;color:#3d4a63;white-space:pre-wrap;word-break:break-word}',
      '.pa-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #94a3b8;border-radius:9px;background:#fff;padding:8px 10px;display:flex;flex-direction:column;gap:4px}',
      '.pa-card.critical{border-left-color:#dc2626}.pa-card.high{border-left-color:#f59e0b}',
      '.pa-card.medium{border-left-color:#facc15}.pa-card.low{border-left-color:#3b82f6}',
      '.pa-card.acked{opacity:.82;background:rgba(246,255,249,.9)}',
      '.pa-card-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.pa-detail{font-size:10.5px;color:#33405a;white-space:pre-wrap;word-break:break-word}',
      '.pa-action{font-size:10.5px;color:#0b6a8a;background:rgba(14,165,233,.06);border-radius:7px;padding:4px 8px;word-break:break-word}',
      '.pa-meta{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.pa-meta.acked-meta{color:#1e7d4f}',
      '.pa-tag{font-size:9.5px;padding:1px 6px;border-radius:6px;border:1px solid rgba(14,165,233,.3);background:rgba(14,165,233,.06);color:#0b6a8a;word-break:break-all}',
      '.pa-warn{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.14);border-radius:7px;padding:4px 8px;word-break:break-word}',
      '.pa-empty{font-size:11px;color:#7a879f;padding:3px 2px}',
      '.pa-err{font-size:10.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.3);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '@media(max-width:760px){.pa-root{padding:10px}}'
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

  function doAck(item, btn, card, st, container) {
    if (st.acking) return;
    st.acking = true;
    btn.disabled = true;
    btn.textContent = '确认中…';
    ack({ id: item.id }).then(function (res) {
      st.acking = false;
      var a = normalizeAck(res);
      if (!a.ok) {
        btn.disabled = false;
        btn.textContent = '已读/确认';
        var emsg = '确认失败：' + a.message + (a.code ? '（' + a.code + '）' : '');
        card.appendChild(el('div', 'pa-err pa-card-err', emsg));
        if (st.status) { st.status.className = 'pa-status err'; st.status.textContent = emsg; }
        return;
      }
      var raw = st.lastRaw;
      if (raw && isArr(raw.items)) {
        if (!raw.counts || typeof raw.counts !== 'object') raw.counts = {};
        raw.counts.acked = clampInt(raw.counts.acked, 0, 1000000, 0) + 1;
        for (var i = raw.items.length - 1; i >= 0; i--) {
          var rit = raw.items[i];
          if (!rit || str(rit.id) !== item.id) continue;
          rit.acked = true;
          rit.acked_at = a.acked_at || str(rit.acked_at);
          rit.acked_by = a.actor || str(rit.acked_by);
          if (!st.includeAcked) raw.items.splice(i, 1);
        }
      }
      renderResult(container, raw, st);
      if (st.status) {
        st.status.className = 'pa-status ok';
        st.status.textContent = '已确认提醒 ' + (item.ref || item.id) +
          '：已写入 proactive_acks 并记录审计（audit=' + (a.audit ? 'true' : 'false') + '）。' +
          (st.includeAcked ? '已在清单中标记为已确认。' : '已从当前列表移除（勾选「显示已确认」可查看）。');
      }
    }).catch(function (err) {
      st.acking = false;
      btn.disabled = false;
      btn.textContent = '已读/确认';
      var msg = (err && err.message) ? err.message : String(err);
      var emsg2 = '确认失败：' + msg;
      card.appendChild(el('div', 'pa-err pa-card-err', emsg2));
      if (st.status) { st.status.className = 'pa-status err'; st.status.textContent = emsg2; }
    });
  }

  function renderResult(container, raw, st) {
    clear(container);
    var d = normalizeResult(raw);
    if (!d.ok) {
      container.appendChild(el('div', 'pa-err', '主动扫描失败：' + d.message + (d.code ? ('（' + d.code + '）') : '')));
      return d;
    }
    container.appendChild(el('div', 'pa-review',
      '以下为基于真实数据库规则生成的主动提醒，须由办案人员人工复核；「已读/确认」仅记录已知悉，不代表问题已实际处置。'));

    var secO = el('div', 'pa-sec');
    var oh = el('div', 'pa-sec-h');
    oh.appendChild(el('b', '', '扫描总览'));
    oh.appendChild(el('span', 'pa-badge dim', '总数 ' + d.counts.total));
    oh.appendChild(el('span', 'pa-badge acked', '已确认 ' + d.counts.acked));
    for (var si = 0; si < SEVERITY_ORDER.length; si++) {
      var sk = SEVERITY_ORDER[si];
      oh.appendChild(el('span', 'pa-badge sev-' + sk, severityLabel(sk) + ' ' + (d.counts.by_severity[sk] || 0)));
    }
    secO.appendChild(oh);
    secO.appendChild(el('div', 'pa-meta',
      '生成时间：' + (d.generated_at || '未知') + (d.case_id ? '；限定案件：' + d.case_id : '；范围：全部案件')));
    if (d.summary) secO.appendChild(el('div', 'pa-explain', d.summary));
    var kh = el('div', 'pa-row');
    for (var ki = 0; ki < KIND_ORDER.length; ki++) {
      var kk = KIND_ORDER[ki];
      kh.appendChild(el('span', 'pa-badge kind-' + kk, KIND_LABEL[kk] + ' ' + (d.counts.by_kind[kk] || 0)));
    }
    secO.appendChild(kh);
    for (var wi = 0; wi < d.warnings.length; wi++) {
      secO.appendChild(el('div', 'pa-warn', '提示：' + d.warnings[wi]));
    }
    container.appendChild(secO);

    var secL = el('div', 'pa-sec');
    secL.appendChild(el('b', 'pa-sec-h', '提醒清单（' + d.items.length + ' 条）'));
    if (!d.items.length) {
      var emptyMsg = '暂无需要关注的提醒';
      if (!st.includeAcked && d.counts.acked > 0) emptyMsg += '（已确认的 ' + d.counts.acked + ' 条已隐藏，勾选「显示已确认」可查看）';
      secL.appendChild(el('div', 'pa-empty', emptyMsg + '。'));
    }
    for (var j = 0; j < d.items.length; j++) {
      (function (it) {
        var card = el('div', 'pa-card ' + it.severity + (it.acked ? ' acked' : ''));
        var row = el('div', 'pa-row');
        row.appendChild(el('span', 'pa-badge sev-' + it.severity, severityLabel(it.severity)));
        row.appendChild(el('span', 'pa-badge kind-' + it.kind, kindLabel(it.kind)));
        if (it.case_no) row.appendChild(el('span', 'pa-badge case', '案件 ' + it.case_no));
        if (it.acked) row.appendChild(el('span', 'pa-badge acked', '已确认'));
        row.appendChild(el('span', 'pa-tag', it.ref || it.id || '（无引用）'));
        card.appendChild(row);
        card.appendChild(el('div', 'pa-card-title', it.title || '（无标题）'));
        if (it.detail) card.appendChild(el('div', 'pa-detail', it.detail));
        if (it.suggested_action) card.appendChild(el('div', 'pa-action', '建议行动：' + it.suggested_action));
        var who = [it.case_no, it.case_title].filter(function (x) { return !!x; }).join(' · ');
        var meta = '来源：' + (it.source || '-') + '；时间：' + (it.created_at || '-');
        if (who) meta = '案件：' + who + '；' + meta;
        card.appendChild(el('div', 'pa-meta', meta));
        if (it.acked) {
          card.appendChild(el('div', 'pa-meta acked-meta',
            '已于 ' + (it.acked_at || '未知时间') + ' 确认' + (it.acked_by ? '（' + it.acked_by + '）' : '')));
        } else {
          var brow = el('div', 'pa-row');
          var btn = el('button', 'pa-btn mini', '已读/确认');
          btn.type = 'button';
          btn.onclick = function () { doAck(it, btn, card, st, container); };
          brow.appendChild(btn);
          card.appendChild(brow);
        }
        secL.appendChild(card);
      })(d.items[j]);
    }
    container.appendChild(secL);
    return d;
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.pa-root') : null;
    if (existing && existing.__xzPA) {
      var old = existing.__xzPA;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.status.className = 'pa-status';
        old.status.textContent = '';
        old.lastRaw = null;
      }
      return existing;
    }

    var root = el('div', 'pa-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, disposed: false, lastRaw: null,
      includeAcked: false, acking: false, status: null, result: null
    };

    var head = el('div', 'pa-head');
    head.appendChild(el('b', 'pa-title', '主动助手（真实数据扫描）'));
    head.appendChild(el('span', 'pa-sub', '只读扫描真实数据库中的期限/待办/冲突/证据/文书/重建等事项并按严重度提醒；已读确认写入 proactive_acks 与审计'));
    root.appendChild(head);

    var frow = el('div', 'pa-row');
    var btnScan = el('button', 'pa-btn primary', '扫描主动提醒');
    btnScan.type = 'button';
    var btnClear = el('button', 'pa-btn', '清空');
    btnClear.type = 'button';
    frow.appendChild(btnScan);
    frow.appendChild(btnClear);

    var ackChip = el('label', 'pa-chip');
    var cbAck = document.createElement('input');
    cbAck.type = 'checkbox';
    cbAck.checked = false;
    cbAck.onchange = function () { ackChip.className = cbAck.checked ? 'pa-chip on' : 'pa-chip'; };
    ackChip.appendChild(cbAck);
    ackChip.appendChild(el('span', '', '显示已确认'));
    frow.appendChild(ackChip);

    var btnJson = el('button', 'pa-btn mini', '复制 JSON');
    btnJson.type = 'button';
    var btnMd = el('button', 'pa-btn mini', '复制 Markdown');
    btnMd.type = 'button';
    var btnExport = el('button', 'pa-btn mini', '导出 .md');
    btnExport.type = 'button';
    frow.appendChild(btnJson);
    frow.appendChild(btnMd);
    frow.appendChild(btnExport);
    root.appendChild(frow);

    var status = el('div', 'pa-status');
    root.appendChild(status);
    root.appendChild(el('div', 'pa-hint',
      '仅只读查询真实数据库（扫描不写库）；「已读/确认」会写入 proactive_acks 并记录审计日志；结果仅作办案辅助，必须人工复核。'));

    var result = el('div', 'pa-results');
    root.appendChild(result);
    st.status = status;
    st.result = result;

    function needResult(btn) {
      if (st.lastRaw) return true;
      status.className = 'pa-status err';
      status.textContent = '请先点击「扫描主动提醒」生成结果。';
      return false;
    }

    function doScan() {
      if (st.busy) return;
      st.includeAcked = !!cbAck.checked;
      var payload = buildPayload({
        caseId: st.caseId,
        include_acked: st.includeAcked,
        limit: 50,
        horizon_hours: 72,
        todo_timeout_hours: 24
      });
      st.busy = true;
      btnScan.disabled = true;
      btnScan.textContent = '扫描中…';
      status.className = 'pa-status';
      status.textContent = '正在只读扫描真实数据库中的期限/待办/冲突/证据/文书/重建等事项…';
      run(payload).then(function (d) {
        if (st.disposed) return;
        st.busy = false;
        btnScan.disabled = false;
        btnScan.textContent = '扫描主动提醒';
        st.lastRaw = d;
        var norm = renderResult(result, d, st);
        if (norm.ok) {
          status.className = 'pa-status ok';
          status.textContent = '主动扫描完成：共 ' + norm.counts.total + ' 条提醒（已确认 ' + norm.counts.acked + ' 条）；须人工复核。';
        } else {
          status.className = 'pa-status err';
          status.textContent = '主动扫描失败：' + norm.message + (norm.code ? '（' + norm.code + '）' : '');
        }
      }).catch(function (err) {
        if (st.disposed) return;
        st.busy = false;
        btnScan.disabled = false;
        btnScan.textContent = '扫描主动提醒';
        var msg = (err && err.message) ? err.message : String(err);
        status.className = 'pa-status err';
        status.textContent = '主动扫描失败：' + msg;
        clear(result);
        result.appendChild(el('div', 'pa-err', '后端不可用或返回异常：' + msg));
      });
    }

    btnScan.onclick = doScan;
    btnClear.onclick = function () {
      if (st.busy) return;
      st.lastRaw = null;
      clear(result);
      status.className = 'pa-status';
      status.textContent = '';
    };
    btnJson.onclick = function () {
      if (!needResult(btnJson)) return;
      copyText(toJson(st.lastRaw)).then(function (ok) {
        btnJson.textContent = ok ? '已复制 JSON' : '复制失败，请手动选择';
        if (ok) setTimeout(function () { try { btnJson.textContent = '复制 JSON'; } catch (e0) {} }, 1800);
      });
    };
    btnMd.onclick = function () {
      if (!needResult(btnMd)) return;
      copyText(toMarkdown(st.lastRaw)).then(function (ok) {
        btnMd.textContent = ok ? '已复制 Markdown' : '复制失败，请手动选择';
        if (ok) setTimeout(function () { try { btnMd.textContent = '复制 Markdown'; } catch (e1) {} }, 1800);
      });
    };
    btnExport.onclick = function () {
      if (!needResult(btnExport)) return;
      var d = normalizeResult(st.lastRaw);
      var ts = (d.generated_at || '').replace(/[^0-9]/g, '').slice(0, 14);
      var ok = downloadText('proactive_' + ts + '.md', toMarkdown(st.lastRaw));
      if (!ok) {
        btnExport.textContent = '导出失败';
        setTimeout(function () { try { btnExport.textContent = '导出 .md'; } catch (e2) {} }, 1800);
      }
    };

    root.__xzPA = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    run: run,
    ack: ack,
    state: function () { return { stylesInjected: injected }; },
    _core: {
      normalizeResult: normalizeResult,
      normalizeAck: normalizeAck,
      buildPayload: buildPayload,
      sortItems: sortItems,
      cmpItems: cmpItems,
      severityLabel: severityLabel,
      kindLabel: kindLabel,
      normSeverity: normSeverity,
      normKind: normKind,
      toMarkdown: toMarkdown,
      toJson: toJson,
      formatSummary: formatSummary,
      clampInt: clampInt,
      KIND_ORDER: KIND_ORDER,
      SEVERITY_ORDER: SEVERITY_ORDER
    }
  };
  G.XzProactive = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
