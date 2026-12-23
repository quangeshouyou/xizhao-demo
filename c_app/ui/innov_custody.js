/* innov_custody.js - 犀照「证据保管链 / 哈希链可视化审计」前端面板
 * 挂载：案件详情 → window.XzCustody.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/custody/audit'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /custody/audit -> XzCustodyAudit
 *      请求 { case_id, evidence_id? }；响应见 c_app/xz_custody.h
 * 展示：证据筛选（全部 / 指定 evidence_id）+ 开始审计/刷新、总览统计与链状态徽章、
 *      全局异常、每证据卡片（名称/类型/哈希完整显示+复制/来源/时间/检查徽章/异常/
 *      审计事件时间线可展开/保管记录可展开）、notes、人工复核提示；
 *      复制 Markdown / 导出 .md / 复制 JSON；错误如实显示后端 message。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：normalizeResult / buildPayload / toMarkdown / formatSummary 等挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzCustody && G.XzCustody.attachCaseDetail) return;

  var STYLE_ID = 'xzCustodyStyle';
  var injected = false;

  var ANOM_LABEL = {
    missing_hash: '缺哈希',
    missing_source: '缺来源',
    missing_time: '缺时间',
    no_audit_event: '无审计事件',
    no_custody_record: '缺保管记录',
    custody_chain_broken: '保管链异常',
    audit_chain_broken: '审计链异常',
    evidence_not_found: '证据未找到',
    no_evidence: '无证据',
    evidence_truncated: '证据截断'
  };

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }
  function boolOrNull(v) {
    if (v === true) return true;
    if (v === false) return false;
    return null;
  }
  function toInt(v, def) {
    var n = typeof v === 'number' ? v : parseInt(v, 10);
    if (isNaN(n)) return def;
    return Math.round(n);
  }
  function strArr(v) {
    var out = [];
    if (!isArr(v)) return out;
    for (var i = 0; i < v.length; i++) { if (typeof v[i] === 'string') out.push(v[i]); }
    return out;
  }
  function anomalyLabel(t) {
    var k = trim(t);
    if (ANOM_LABEL[k]) return ANOM_LABEL[k];
    return k || '异常';
  }
  function chainLabel(ok) {
    if (ok === true) return '哈希链完整';
    if (ok === false) return '哈希链断裂';
    return '未校验';
  }
  function chainClass(ok) {
    if (ok === true) return 'ok';
    if (ok === false) return 'high';
    return 'muted';
  }

  /* 构造请求体：{case_id, evidence_id?} */
  function buildPayload(caseId, evidenceId) {
    var payload = { case_id: trim(caseId) };
    var ev = trim(evidenceId);
    if (ev) payload.evidence_id = ev;
    return payload;
  }

  /* 规范化响应：保持后端契约字段，缺省补安全默认值，不伪造数据 */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'custody_audit', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'custody_audit'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '审计失败')
      };
    }
    var sm = (d.summary && typeof d.summary === 'object') ? d.summary : {};
    var out = {
      ok: true,
      tool: str(d.tool || 'custody_audit'),
      case_id: str(d.case_id),
      evidence_id: str(d.evidence_id),
      summary: {
        evidence_count: toInt(sm.evidence_count, 0),
        with_hash: toInt(sm.with_hash, 0),
        missing_hash: toInt(sm.missing_hash, 0),
        missing_source: toInt(sm.missing_source, 0),
        missing_time: toInt(sm.missing_time, 0),
        no_custody_count: toInt(sm.no_custody_count, 0),
        custody_records: toInt(sm.custody_records, 0),
        custody_chain_fail_count: toInt(sm.custody_chain_fail_count, 0),
        audit_event_count: toInt(sm.audit_event_count, 0),
        audit_total_events: toInt(sm.audit_total_events, 0),
        chain_ok: boolOrNull(sm.chain_ok),
        anomalies_count: toInt(sm.anomalies_count, 0)
      },
      items: [],
      global_anomalies: [],
      notes: strArr(d.notes),
      requires_human_review: true
    };
    var ia = isArr(d.items) ? d.items : [];
    for (var i = 0; i < ia.length; i++) {
      var it = ia[i];
      if (!it || typeof it !== 'object') continue;
      var e = (it.evidence && typeof it.evidence === 'object') ? it.evidence : {};
      var ck = (it.checks && typeof it.checks === 'object') ? it.checks : {};
      var item = {
        evidence: {
          id: str(e.id),
          name: str(e.name || e.code || e.id),
          code: str(e.code),
          type: str(e.type),
          status: str(e.status),
          hash: str(e.hash),
          hash_present: e.hash_present === true,
          hash_length: toInt(e.hash_length, str(e.hash).length),
          source: str(e.source),
          collected_at: str(e.collected_at),
          description: str(e.description)
        },
        checks: {
          hash_present: ck.hash_present === true,
          source_present: ck.source_present === true,
          time_present: ck.time_present === true,
          audit_event_count: toInt(ck.audit_event_count, 0),
          custody_record_count: (ck.custody_record_count == null) ? null : toInt(ck.custody_record_count, 0),
          custody_chain_ok: boolOrNull(ck.custody_chain_ok)
        },
        anomalies: [],
        timeline: [],
        timeline_total: toInt(it.timeline_total, 0),
        timeline_truncated: it.timeline_truncated === true,
        custody_records: [],
        custody_total: toInt(it.custody_total, 0),
        custody_truncated: it.custody_truncated === true,
        custody_chain_ok: boolOrNull(it.custody_chain_ok != null ? it.custody_chain_ok : ck.custody_chain_ok)
      };
      var an = isArr(it.anomalies) ? it.anomalies : [];
      for (var j = 0; j < an.length; j++) {
        if (!an[j] || typeof an[j] !== 'object') continue;
        item.anomalies.push({ type: str(an[j].type), detail: str(an[j].detail) });
      }
      var tl = isArr(it.timeline) ? it.timeline : [];
      for (var k = 0; k < tl.length; k++) {
        if (!tl[k] || typeof tl[k] !== 'object') continue;
        item.timeline.push({
          seq: tl[k].seq == null ? null : toInt(tl[k].seq, 0),
          ts: str(tl[k].ts),
          actor: str(tl[k].actor),
          action: str(tl[k].action),
          target: str(tl[k].target),
          detail: str(tl[k].detail),
          hash_prefix: str(tl[k].hash_prefix),
          prev_hash_prefix: str(tl[k].prev_hash_prefix)
        });
      }
      var cr = isArr(it.custody_records) ? it.custody_records : [];
      for (var m = 0; m < cr.length; m++) {
        if (!cr[m] || typeof cr[m] !== 'object') continue;
        item.custody_records.push({
          id: str(cr[m].id),
          action: str(cr[m].action),
          from_party: str(cr[m].from_party),
          to_party: str(cr[m].to_party),
          at: str(cr[m].at),
          verify_ok: boolOrNull(cr[m].verify_ok),
          hash_prefix: str(cr[m].hash_prefix),
          prev_hash_prefix: str(cr[m].prev_hash_prefix)
        });
      }
      out.items.push(item);
    }
    var ga = isArr(d.global_anomalies) ? d.global_anomalies : [];
    for (var p = 0; p < ga.length; p++) {
      if (!ga[p] || typeof ga[p] !== 'object') continue;
      out.global_anomalies.push({ type: str(ga[p].type), detail: str(ga[p].detail) });
    }
    return out;
  }

  /* 可读文本摘要（测试/状态栏用） */
  function formatSummary(raw) {
    var d = normalizeResult(raw);
    if (!d.ok) return '审计失败（' + d.code + '）：' + d.message;
    var s = d.summary;
    var lines = [];
    lines.push('案件：' + (d.case_id || '（未知）') + (d.evidence_id ? '（证据 ' + d.evidence_id + '）' : ''));
    lines.push('证据 ' + s.evidence_count + ' 项：有哈希 ' + s.with_hash + '，缺哈希 ' + s.missing_hash +
      '；审计事件 ' + s.audit_event_count + ' 条；链状态：' + chainLabel(s.chain_ok) +
      '；异常 ' + s.anomalies_count + ' 条');
    for (var i = 0; i < d.items.length; i++) {
      var it = d.items[i];
      var an = [];
      for (var j = 0; j < it.anomalies.length; j++) an.push(anomalyLabel(it.anomalies[j].type));
      lines.push('  - ' + (it.evidence.name || it.evidence.id) + ' [' + it.evidence.type + '] 哈希' +
        (it.evidence.hash_present ? '有' : '缺') + '，审计事件 ' + it.checks.audit_event_count +
        (an.length ? '，异常：' + an.join('/') : ''));
    }
    if (d.global_anomalies.length) {
      var ga = [];
      for (var k = 0; k < d.global_anomalies.length; k++) ga.push(anomalyLabel(d.global_anomalies[k].type));
      lines.push('全局异常：' + ga.join('/'));
    }
    lines.push('需人工复核：是');
    return lines.join('\n');
  }

  function mdCell(v) {
    return str(v).replace(/\|/g, '\\|').replace(/\r?\n/g, ' ');
  }

  /* 生成 Markdown（真实后端数据，不做推测性增补） */
  function toMarkdown(raw) {
    var d = normalizeResult(raw);
    if (!d.ok) {
      return '# 证据保管链 / 哈希链审计报告\n\n审计失败：' + d.message + '（' + d.code + '）\n';
    }
    var s = d.summary;
    var L = [];
    L.push('# 证据保管链 / 哈希链审计报告');
    L.push('');
    L.push('- 案件：' + (d.case_id || ''));
    if (d.evidence_id) L.push('- 证据筛选：' + d.evidence_id);
    L.push('- 生成时间：' + new Date().toISOString());
    L.push('- 工具：custody_audit（只读本地数据库，真实记录，未编造）');
    L.push('');
    L.push('## 总览');
    L.push('');
    L.push('| 指标 | 数值 |');
    L.push('| --- | --- |');
    L.push('| 证据数 | ' + s.evidence_count + ' |');
    L.push('| 有哈希 | ' + s.with_hash + ' |');
    L.push('| 缺哈希 | ' + s.missing_hash + ' |');
    L.push('| 缺来源 | ' + s.missing_source + ' |');
    L.push('| 缺采集时间 | ' + s.missing_time + ' |');
    L.push('| 无保管记录 | ' + s.no_custody_count + ' |');
    L.push('| 保管记录数 | ' + s.custody_records + ' |');
    L.push('| 保管链异常数 | ' + s.custody_chain_fail_count + ' |');
    L.push('| 审计事件（匹配） | ' + s.audit_event_count + ' |');
    L.push('| 审计链状态 | ' + chainLabel(s.chain_ok) + ' |');
    L.push('| 异常数 | ' + s.anomalies_count + ' |');
    L.push('');
    if (d.global_anomalies.length) {
      L.push('## 全局异常');
      L.push('');
      for (var g = 0; g < d.global_anomalies.length; g++) {
        L.push('- [' + anomalyLabel(d.global_anomalies[g].type) + '] ' + d.global_anomalies[g].detail);
      }
      L.push('');
    }
    L.push('## 证据明细');
    L.push('');
    for (var i = 0; i < d.items.length; i++) {
      var it = d.items[i];
      var e = it.evidence;
      var ck = it.checks;
      L.push('### ' + (i + 1) + '. ' + (e.name || e.id) + '（' + (e.type || '未知类型') + '）');
      L.push('');
      L.push('- 证据 id：' + e.id);
      L.push('- 状态：' + (e.status || '-'));
      L.push('- 哈希：' + (e.hash || '（缺失）') + '（' + e.hash_length + ' 字符）');
      L.push('- 来源：' + (e.source || '（缺失）'));
      L.push('- 采集时间：' + (e.collected_at || '（缺失）'));
      L.push('- 检查：哈希' + (ck.hash_present ? '有' : '缺失') + ' / 来源' + (ck.source_present ? '有' : '缺失') +
        ' / 时间' + (ck.time_present ? '有' : '缺失') + ' / 保管记录 ' +
        (ck.custody_record_count == null ? '未校验' : (ck.custody_record_count + ' 条')) +
        ' / 保管链 ' + chainLabel(ck.custody_chain_ok) + ' / 审计事件 ' + ck.audit_event_count + ' 条');
      if (e.description) L.push('- 说明：' + mdCell(e.description));
      if (it.anomalies.length) {
        L.push('- 异常：');
        for (var j = 0; j < it.anomalies.length; j++) {
          L.push('  - [' + anomalyLabel(it.anomalies[j].type) + '] ' + it.anomalies[j].detail);
        }
      }
      if (it.timeline.length) {
        L.push('');
        L.push('| seq | 时间 | 操作人 | 动作 | 目标 | 详情 | hash 前缀 | prev_hash 前缀 |');
        L.push('| --- | --- | --- | --- | --- | --- | --- | --- |');
        for (var k = 0; k < it.timeline.length; k++) {
          var t = it.timeline[k];
          L.push('| ' + (t.seq == null ? '' : t.seq) + ' | ' + mdCell(t.ts) + ' | ' + mdCell(t.actor) + ' | ' +
            mdCell(t.action) + ' | ' + mdCell(t.target) + ' | ' + mdCell(t.detail) + ' | ' +
            mdCell(t.hash_prefix) + ' | ' + mdCell(t.prev_hash_prefix) + ' |');
        }
        if (it.timeline_truncated) L.push('');
        if (it.timeline_truncated) L.push('（时间线仅显示前 50 条，共 ' + it.timeline_total + ' 条）');
      }
      L.push('');
    }
    if (d.notes.length) {
      L.push('## 说明（notes）');
      L.push('');
      for (var n = 0; n < d.notes.length; n++) L.push('- ' + d.notes[n]);
      L.push('');
    }
    L.push('## 人工复核');
    L.push('');
    L.push('本报告仅基于本地数据库只读查询与哈希重算，须由办案人员人工复核；不构成对线下实物保管真实性的证明。');
    L.push('');
    return L.join('\n');
  }

  function toJsonText(raw) {
    try { return JSON.stringify(raw, null, 2); } catch (e0) { return ''; }
  }

  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.cu-root{margin:6px 0 4px;border:1px solid rgba(14,165,233,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,250,253,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.cu-root *{box-sizing:border-box}',
      '.cu-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.cu-title{font-size:14px;font-weight:700}',
      '.cu-sub{font-size:10.5px;color:#7a879f}',
      '.cu-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.cu-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.cu-btn:hover{border-color:rgba(14,165,233,.6);color:#0b6a8a;background:rgba(14,165,233,.06)}',
      '.cu-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.cu-btn.primary{background:linear-gradient(120deg,#0284c7,#38bdf8);border-color:transparent;color:#fff;font-weight:700}',
      '.cu-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.cu-input{height:28px;font-size:11px;padding:0 8px;border-radius:8px;border:1px solid rgba(23,38,74,.16);background:#fff;color:#1b2436;font-family:inherit;min-width:240px;flex:1 1 240px}',
      '.cu-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.cu-status.err{color:#a32857}.cu-status.ok{color:#1e7d4f}',
      '.cu-hint{font-size:10px;color:#8b96ab}',
      '.cu-review{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.15);border:1px solid rgba(255,196,102,.45);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '.cu-results{display:flex;flex-direction:column;gap:8px}',
      '.cu-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.cu-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.cu-sec-h b{font-size:12.5px}',
      '.cu-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.cu-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.cu-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.cu-badge.high{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.45);color:#a32857}',
      '.cu-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.cu-badge.dim{background:rgba(14,165,233,.10);border-color:rgba(14,165,233,.35);color:#0b6a8a}',
      '.cu-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #94a3b8;border-radius:10px;background:#fff;padding:9px 10px;display:flex;flex-direction:column;gap:5px}',
      '.cu-card.bad{border-left-color:#ff5da2}.cu-card.good{border-left-color:#4ade80}',
      '.cu-card-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.cu-card-name{font-size:12.5px;font-weight:700;word-break:break-word}',
      '.cu-kv{font-size:10.5px;color:#3d4a63;word-break:break-word}',
      '.cu-kv b{color:#51607a;font-weight:700}',
      '.cu-hash{font-family:Consolas,Menlo,monospace;font-size:10px;color:#1b2436;background:rgba(23,38,74,.04);border-radius:6px;padding:3px 6px;word-break:break-all;line-height:1.4}',
      '.cu-anom{font-size:10.5px;color:#a32857;background:rgba(255,93,162,.07);border:1px solid rgba(255,93,162,.28);border-radius:7px;padding:4px 8px;word-break:break-word}',
      '.cu-details{border-top:1px dashed rgba(23,38,74,.12);padding-top:5px}',
      '.cu-details summary{cursor:pointer;font-size:11px;font-weight:700;color:#33405a;user-select:none}',
      '.cu-tl{display:flex;flex-direction:column;gap:4px;margin-top:5px}',
      '.cu-tl-item{border:1px solid rgba(23,38,74,.08);border-radius:7px;padding:4px 7px;background:rgba(247,250,253,.7);display:flex;flex-direction:column;gap:2px}',
      '.cu-tl-line{font-size:10.5px;color:#33405a;word-break:break-word}',
      '.cu-mono{font-family:Consolas,Menlo,monospace;font-size:9.5px;color:#51607a;word-break:break-all}',
      '.cu-note{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.cu-empty{font-size:11px;color:#7a879f;padding:3px 2px}',
      '.cu-err{font-size:10.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.3);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '.cu-ok-msg{font-size:10px;color:#1e7d4f}',
      '@media(max-width:760px){.cu-root{padding:10px}}'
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

  /* 复制文本：Clipboard API 优先，降级 textarea + execCommand */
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

  /* 导出 .md 文件（仅本地下载，不改任何文件/数据库） */
  function downloadMarkdown(md, caseId) {
    try {
      if (typeof Blob === 'undefined' || typeof URL === 'undefined' || typeof document === 'undefined') return false;
      var blob = new Blob([md], { type: 'text/markdown;charset=utf-8' });
      var url = URL.createObjectURL(blob);
      var a = document.createElement('a');
      a.href = url;
      a.download = 'custody_audit_' + String(caseId || 'case').replace(/[^A-Za-z0-9_.-]/g, '_') + '.md';
      (document.body || document.documentElement).appendChild(a);
      a.click();
      if (a.parentNode) a.parentNode.removeChild(a);
      setTimeout(function () { try { URL.revokeObjectURL(url); } catch (e0) {} }, 2000);
      return true;
    } catch (e1) { return false; }
  }

  /* 调用后端审计：POST /custody/audit；返回 Promise<响应对象>
   * 用法：audit({caseId, evidenceId}) 或 audit(caseId, evidenceId) */
  function audit(opts, evidenceId) {
    return new Promise(function (resolve, reject) {
      var cid = '', eid = '';
      if (opts && typeof opts === 'object') {
        cid = opts.caseId || opts.case_id || '';
        eid = opts.evidenceId || opts.evidence_id || '';
      } else {
        cid = opts || '';
        eid = evidenceId || '';
      }
      var payload = buildPayload(cid, eid);
      if (!payload.case_id) { reject(new Error('缺少案件 ID。')); return; }
      var url = String(apiBase()).replace(/\/+$/, '') + '/custody/audit';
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
          .catch(function (err) { reject(new Error('请求失败：' + (err && err.message ? err.message : String(err)))); });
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
        } catch (e3) { reject(new Error('请求失败：' + (e3 && e3.message ? e3.message : String(e3)))); }
      }
    });
  }

  function renderAnomalies(parent, list) {
    for (var i = 0; i < list.length; i++) {
      parent.appendChild(el('div', 'cu-anom', '[' + anomalyLabel(list[i].type) + '] ' + list[i].detail));
    }
  }

  function renderTimeline(it) {
    var det = el('details', 'cu-details');
    var sum = el('summary', '', '审计事件时间线（' + it.timeline.length + ' / ' + it.timeline_total + ' 条）');
    det.appendChild(sum);
    if (!it.timeline.length) {
      det.appendChild(el('div', 'cu-empty', '未匹配到与该证据相关的审计事件。'));
      return det;
    }
    var wrap = el('div', 'cu-tl');
    for (var i = 0; i < it.timeline.length; i++) {
      var t = it.timeline[i];
      var box = el('div', 'cu-tl-item');
      var line1 = el('div', 'cu-tl-line', '#' + (t.seq == null ? '-' : t.seq) + ' · ' + (t.ts || '-') + ' · ' +
        (t.actor || '-') + ' · ' + (t.action || '-'));
      box.appendChild(line1);
      if (t.target) box.appendChild(el('div', 'cu-tl-line', '目标：' + t.target));
      if (t.detail) box.appendChild(el('div', 'cu-tl-line', '详情：' + t.detail));
      box.appendChild(el('div', 'cu-mono', 'hash ' + (t.hash_prefix || '-') + '  prev ' + (t.prev_hash_prefix || '-')));
      wrap.appendChild(box);
    }
    det.appendChild(wrap);
    if (it.timeline_truncated) {
      det.appendChild(el('div', 'cu-empty', '仅显示前 50 条，共 ' + it.timeline_total + ' 条。'));
    }
    return det;
  }

  function renderCustody(it) {
    if (!it.custody_records.length && !it.custody_total) return null;
    var det = el('details', 'cu-details');
    var sum = el('summary', '', '保管/流转记录（' + it.custody_records.length + ' / ' + it.custody_total +
      ' 条，' + chainLabel(it.custody_chain_ok) + '）');
    det.appendChild(sum);
    if (!it.custody_records.length) {
      det.appendChild(el('div', 'cu-empty', '无保管记录。'));
      return det;
    }
    var wrap = el('div', 'cu-tl');
    for (var i = 0; i < it.custody_records.length; i++) {
      var c = it.custody_records[i];
      var box = el('div', 'cu-tl-item');
      var ok = c.verify_ok === true;
      var line1 = el('div', 'cu-tl-line', (c.at || '-') + ' · ' + (c.action || '-') + ' · ' +
        (c.from_party || '（空）') + ' -> ' + (c.to_party || '（空）') + ' · ' +
        (c.verify_ok == null ? '未校验' : (ok ? '校验通过' : '校验失败')));
      box.appendChild(line1);
      box.appendChild(el('div', 'cu-mono', 'hash ' + (c.hash_prefix || '-') + '  prev ' + (c.prev_hash_prefix || '-')));
      wrap.appendChild(box);
    }
    det.appendChild(wrap);
    if (it.custody_truncated) det.appendChild(el('div', 'cu-empty', '仅显示前 50 条，共 ' + it.custody_total + ' 条。'));
    return det;
  }

  function renderResult(container, raw, st) {
    clear(container);
    var d = normalizeResult(raw);
    if (!d.ok) {
      container.appendChild(el('div', 'cu-err', '审计失败：' + d.message + (d.code ? ('（' + d.code + '）') : '')));
      return;
    }
    st.lastResult = raw;

    /* 人工复核提示（始终显示） */
    container.appendChild(el('div', 'cu-review',
      '以下为只读审计结果（来自本地数据库真实记录与哈希重算），须由办案人员人工复核；链校验仅验证库内记录自洽，不能证明线下实物保管真实。'));

    /* 总览 */
    var s = d.summary;
    var secS = el('div', 'cu-sec');
    var sh = el('div', 'cu-sec-h');
    sh.appendChild(el('b', '', '审计总览'));
    sh.appendChild(el('span', 'cu-badge dim', '证据 ' + s.evidence_count + ' 项'));
    sh.appendChild(el('span', 'cu-badge ok', '有哈希 ' + s.with_hash));
    sh.appendChild(el('span', 'cu-badge ' + (s.missing_hash > 0 ? 'high' : 'muted'), '缺哈希 ' + s.missing_hash));
    sh.appendChild(el('span', 'cu-badge dim', '审计事件 ' + s.audit_event_count + ' 条'));
    sh.appendChild(el('span', 'cu-badge ' + chainClass(s.chain_ok), '审计哈希链：' + chainLabel(s.chain_ok)));
    sh.appendChild(el('span', 'cu-badge ' + (s.anomalies_count > 0 ? 'warn' : 'ok'), '异常 ' + s.anomalies_count + ' 条'));
    secS.appendChild(sh);
    var line = el('div', 'cu-kv', '缺来源 ' + s.missing_source + ' 项 · 缺采集时间 ' + s.missing_time +
      ' 项 · 无保管记录 ' + s.no_custody_count + ' 项 · 保管记录 ' + s.custody_records +
      ' 条 · 保管链异常 ' + s.custody_chain_fail_count + ' 项 · audit_events 总行数 ' + s.audit_total_events);
    secS.appendChild(line);
    container.appendChild(secS);

    /* 全局异常 */
    if (d.global_anomalies.length) {
      var secG = el('div', 'cu-sec');
      secG.appendChild(el('b', '', '全局异常（' + d.global_anomalies.length + ' 条）'));
      renderAnomalies(secG, d.global_anomalies);
      container.appendChild(secG);
    }

    /* 每证据卡片 */
    var secI = el('div', 'cu-sec');
    secI.appendChild(el('b', '', '证据明细（' + d.items.length + ' 项）'));
    if (!d.items.length) {
      secI.appendChild(el('div', 'cu-empty', '未找到证据记录（请查看全局异常与 notes）。'));
    }
    for (var i = 0; i < d.items.length; i++) {
      (function (it) {
        var e = it.evidence;
        var ck = it.checks;
        var hasAnom = it.anomalies.length > 0;
        var card = el('div', 'cu-card ' + (hasAnom ? 'bad' : 'good'));
        var head = el('div', 'cu-card-h');
        head.appendChild(el('b', 'cu-card-name', (i + 1) + '. ' + (e.name || e.id)));
        if (e.type) head.appendChild(el('span', 'cu-badge dim', e.type));
        if (e.status) head.appendChild(el('span', 'cu-badge muted', e.status));
        if (it.custody_chain_ok === true) head.appendChild(el('span', 'cu-badge ok', '保管链完整'));
        else if (it.custody_chain_ok === false) head.appendChild(el('span', 'cu-badge high', '保管链断裂'));
        head.appendChild(el('span', 'cu-badge ' + (ck.hash_present ? 'ok' : 'high'), ck.hash_present ? '哈希已有' : '缺哈希'));
        head.appendChild(el('span', 'cu-badge ' + (ck.source_present ? 'ok' : 'warn'), ck.source_present ? '来源已有' : '缺来源'));
        head.appendChild(el('span', 'cu-badge ' + (ck.time_present ? 'ok' : 'warn'), ck.time_present ? '时间已有' : '缺时间'));
        head.appendChild(el('span', 'cu-badge ' + (ck.custody_record_count === 0 ? 'warn' : (ck.custody_record_count == null ? 'muted' : 'ok')),
          ck.custody_record_count == null ? '保管记录未校验' : ('保管记录 ' + ck.custody_record_count + ' 条')));
        head.appendChild(el('span', 'cu-badge ' + (ck.audit_event_count > 0 ? 'dim' : 'warn'), '审计事件 ' + ck.audit_event_count + ' 条'));
        card.appendChild(head);

        card.appendChild(el('div', 'cu-kv', '证据 id：' + e.id));
        /* 哈希：完整显示（小字换行）+ 复制按钮 */
        var hrow = el('div', 'cu-row');
        hrow.appendChild(el('span', 'cu-kv', '哈希（' + e.hash_length + ' 字符）：'));
        if (e.hash) {
          var btnH = el('button', 'cu-btn mini', '复制哈希');
          btnH.type = 'button';
          btnH.onclick = function () {
            copyText(e.hash).then(function (ok) {
              btnH.textContent = ok ? '已复制' : '复制失败';
              if (ok) setTimeout(function () { try { btnH.textContent = '复制哈希'; } catch (e0) {} }, 1600);
            });
          };
          hrow.appendChild(btnH);
        }
        card.appendChild(hrow);
        card.appendChild(el('div', 'cu-hash', e.hash || '（缺失）'));
        card.appendChild(el('div', 'cu-kv', '来源：' + (e.source || '（缺失）')));
        card.appendChild(el('div', 'cu-kv', '采集时间：' + (e.collected_at || '（缺失）')));
        if (e.description) card.appendChild(el('div', 'cu-kv', '说明：' + clip(e.description, 300)));

        if (hasAnom) renderAnomalies(card, it.anomalies);
        card.appendChild(renderTimeline(it));
        var custodyDet = renderCustody(it);
        if (custodyDet) card.appendChild(custodyDet);
        secI.appendChild(card);
      })(d.items[i]);
    }
    container.appendChild(secI);

    /* notes */
    if (d.notes.length) {
      var secN = el('div', 'cu-sec');
      secN.appendChild(el('b', '', '说明（notes）'));
      for (var n = 0; n < d.notes.length; n++) secN.appendChild(el('div', 'cu-note', '· ' + d.notes[n]));
      container.appendChild(secN);
    }
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.cu-root') : null;
    if (existing && existing.__xzCU) {
      var old = existing.__xzCU;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.lastResult = null;
        if (old.status) { old.status.className = 'cu-status'; old.status.textContent = ''; }
        if (old.btnRun) old.btnRun.textContent = '开始审计';
      }
      return existing;
    }

    var root = el('div', 'cu-root');
    root.setAttribute('data-case', cid);
    var st = { caseId: cid, root: root, busy: false, disposed: false, result: null, status: null, lastResult: null, btnRun: null };

    var head = el('div', 'cu-head');
    head.appendChild(el('b', 'cu-title', '证据保管链 / 哈希链审计'));
    head.appendChild(el('span', 'cu-sub', '按案件证据列出哈希/来源/时间/保管检查状态，并关联审计日志与哈希链校验；只读真实数据，不编造'));
    root.appendChild(head);

    /* 筛选行：全部 / 指定 evidence_id + 开始审计/刷新 */
    var frow = el('div', 'cu-row');
    frow.appendChild(el('span', 'cu-kv', '证据筛选（留空=全部，或输入 evidence_id）：'));
    var input = document.createElement('input');
    input.type = 'text';
    input.className = 'cu-input';
    input.placeholder = '全部证据（留空）或输入 evidence_id';
    frow.appendChild(input);
    var btnRun = el('button', 'cu-btn primary', '开始审计');
    btnRun.type = 'button';
    var btnClear = el('button', 'cu-btn', '清空');
    btnClear.type = 'button';
    frow.appendChild(btnRun);
    frow.appendChild(btnClear);
    root.appendChild(frow);
    st.btnRun = btnRun;

    /* 导出按钮行 */
    var erow = el('div', 'cu-row');
    var btnMd = el('button', 'cu-btn', '复制 Markdown');
    btnMd.type = 'button';
    var btnDl = el('button', 'cu-btn', '导出 .md');
    btnDl.type = 'button';
    var btnJson = el('button', 'cu-btn', '复制 JSON');
    btnJson.type = 'button';
    erow.appendChild(btnMd);
    erow.appendChild(btnDl);
    erow.appendChild(btnJson);
    var msg = el('span', 'cu-ok-msg', '');
    erow.appendChild(msg);
    root.appendChild(erow);

    var status = el('div', 'cu-status');
    root.appendChild(status);
    st.status = status;
    root.appendChild(el('div', 'cu-hint',
      '审计仅只读本地数据库（evidence / evidence_custody / audit_events）并重算 SHA-256 哈希链，不写库、不联网；结果仅供办案辅助，必须人工复核。'));

    var result = el('div', 'cu-results');
    st.result = result;
    root.appendChild(result);

    function flash(t) {
      msg.textContent = t;
      setTimeout(function () { try { if (msg.textContent === t) msg.textContent = ''; } catch (e0) {} }, 1800);
    }

    function doRun() {
      if (st.busy) return;
      if (!st.caseId) {
        status.className = 'cu-status err';
        status.textContent = '缺少案件 ID，无法审计。';
        return;
      }
      st.busy = true;
      btnRun.disabled = true;
      btnRun.textContent = '审计中…';
      status.className = 'cu-status';
      status.textContent = '正在只读查询证据、保管记录与审计哈希链，请稍候…';
      audit({ caseId: st.caseId, evidenceId: input.value }).then(function (d) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '刷新';
        renderResult(result, d, st);
        if (d && d.ok !== false) {
          var sm = d.summary || {};
          status.className = 'cu-status ok';
          status.textContent = '审计完成：证据 ' + (sm.evidence_count || 0) + ' 项（有哈希 ' + (sm.with_hash || 0) +
            '，缺哈希 ' + (sm.missing_hash || 0) + '），审计事件 ' + (sm.audit_event_count || 0) +
            ' 条，链状态：' + chainLabel(boolOrNull(sm.chain_ok)) + '，异常 ' + (sm.anomalies_count || 0) + ' 条。';
        } else {
          status.className = 'cu-status err';
          status.textContent = '审计失败：' + String((d && (d.message || d.error)) || '后端返回 ok=false');
        }
      }).catch(function (err) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = st.lastResult ? '刷新' : '开始审计';
        status.className = 'cu-status err';
        status.textContent = '审计失败：' + (err && err.message ? err.message : String(err));
        clear(result);
        result.appendChild(el('div', 'cu-err', '后端不可用或返回异常：' + (err && err.message ? err.message : String(err))));
      });
    }

    btnRun.onclick = doRun;
    input.onkeydown = function (ev) { if (ev && ev.key === 'Enter') doRun(); };
    btnClear.onclick = function () {
      if (st.busy) return;
      input.value = '';
      st.lastResult = null;
      clear(result);
      status.className = 'cu-status';
      status.textContent = '';
      btnRun.textContent = '开始审计';
    };
    btnMd.onclick = function () {
      if (!st.lastResult) { flash('请先开始审计'); return; }
      copyText(toMarkdown(st.lastResult)).then(function (ok) { flash(ok ? 'Markdown 已复制' : '复制失败，请手动选择文本'); });
    };
    btnDl.onclick = function () {
      if (!st.lastResult) { flash('请先开始审计'); return; }
      var ok = downloadMarkdown(toMarkdown(st.lastResult), st.caseId);
      flash(ok ? '已导出 .md' : '导出失败（当前环境不支持下载）');
    };
    btnJson.onclick = function () {
      if (!st.lastResult) { flash('请先开始审计'); return; }
      copyText(toJsonText(st.lastResult)).then(function (ok) { flash(ok ? 'JSON 已复制' : '复制失败，请手动选择文本'); });
    };

    root.__xzCU = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    audit: audit,
    state: function () { return { stylesInjected: injected }; },
    _core: {
      normalizeResult: normalizeResult,
      buildPayload: buildPayload,
      formatSummary: formatSummary,
      toMarkdown: toMarkdown,
      toJsonText: toJsonText,
      anomalyLabel: anomalyLabel,
      chainLabel: chainLabel,
      ANOM_LABEL: ANOM_LABEL
    }
  };
  G.XzCustody = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
