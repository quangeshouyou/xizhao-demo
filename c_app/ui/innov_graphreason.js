/* innov_graphreason.js - 犀照「关系/资金图谱推理」前端面板
 * 挂载：案件详情 → window.XzGraphReason.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/graph/reason'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /graph/reason -> XzGraphReason（只读计算）
 *      请求 { case_id?, nodes?, edges?, options? }；响应见 c_app/xz_graphreason.h
 * 展示：统计、clusters 卡片、central_nodes、paths（steps 箭头链）、anomalies（风险徽章/建议）、
 *       summary、citations、节点/边预览、warnings、「须人工复核」提示；
 *       支持可选手动节点/边 JSON（含「填入示例图谱」）、分析、清空、复制 JSON/Markdown、导出 .md。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：parseManualInput / buildPayload / preparePayload / normalizeResult / buildMarkdown /
 *         safeFileName 挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzGraphReason && G.XzGraphReason.attachCaseDetail) return;

  var STYLE_ID = 'xzGraphReasonStyle';
  var injected = false;
  var MAX_NODES_PREVIEW = 50;
  var MAX_EDGES_PREVIEW = 80;
  var MAX_CITS = 100;
  var REVIEW_LINE = '本图谱推理为 AI 辅助生成，仅作线索辅助，须人工复核';
  var NODE_TYPES = { person: 1, phone: 1, account: 1, property: 1, place: 1, other: 1 };
  var TYPE_LABEL = {
    person: '人员', phone: '电话', account: '账户', property: '财物', place: '地点', other: '其他',
    case: '案件', evidence: '证据', event: '事件', clue: '线索', actor: '参与人', manual: '手动', kg: '图谱'
  };
  var TYPE_CLS = {
    person: 'info', phone: 'info', account: 'warn', property: 'warn', place: 'ok', other: 'muted',
    case: 'info', evidence: 'ok', event: 'muted', clue: 'warn', actor: 'info', manual: 'info', kg: 'muted'
  };

  var SAMPLE_GRAPH = '{\n' +
    '  "nodes": [\n' +
    '    {"id":"n1","label":"张三","type":"person","detail":"团伙组织者，多次联络资金方"},\n' +
    '    {"id":"n2","label":"李四","type":"person","detail":"资金中转，联系上下游"},\n' +
    '    {"id":"n3","label":"王五","type":"person","detail":"取现人员"},\n' +
    '    {"id":"n4","label":"账户62220001","type":"account","detail":"涉案收款账户"},\n' +
    '    {"id":"n5","label":"东门仓库","type":"place","detail":"交接地点"}\n' +
    '  ],\n' +
    '  "edges": [\n' +
    '    {"from":"n1","to":"n2","relation":"通话","detail":"案发前后高频通话","weight":3},\n' +
    '    {"from":"n2","to":"n3","relation":"通话","detail":"取现前联系","weight":2},\n' +
    '    {"from":"n3","to":"n1","relation":"通话","detail":"闭环联系","weight":1},\n' +
    '    {"from":"n1","to":"n4","relation":"转账","detail":"向账户转入5万元","weight":5},\n' +
    '    {"from":"n4","to":"n3","relation":"转账","detail":"账户向王五转出","weight":4},\n' +
    '    {"from":"n2","to":"n5","relation":"同行","detail":"二人曾到东门仓库","weight":1}\n' +
    '  ]\n' +
    '}';

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }
  function typeLabel(t) { var k = str(t); return TYPE_LABEL[k] ? TYPE_LABEL[k] : (k || '节点'); }
  function typeCls(t) { var k = str(t); return TYPE_CLS[k] || 'muted'; }
  function confNorm(v) {
    var s = trim(v).toLowerCase();
    if (s === 'high' || s === '高') return 'high';
    if (s === 'medium' || s === 'mid' || s === '中') return 'medium';
    if (s === 'low' || s === '低') return 'low';
    return '';
  }
  function confLabel(c) { return c === 'high' ? '高置信' : (c === 'medium' ? '中置信' : (c === 'low' ? '低置信' : '未标注')); }
  function riskNorm(v) {
    var s = trim(v).toLowerCase();
    if (s === 'high' || s === '高') return 'high';
    if (s === 'medium' || s === 'mid' || s === '中') return 'medium';
    if (s === 'low' || s === '低') return 'low';
    return 'medium';
  }
  function riskLabel(r) { return r === 'high' ? '高风险' : (r === 'medium' ? '中风险' : '低风险'); }
  function riskCls(r) { return r === 'high' ? 'err' : (r === 'medium' ? 'warn' : 'muted'); }
  function nodeTypeNorm(t) {
    var s = trim(t);
    return NODE_TYPES[s] ? s : 'other';
  }

  /* 解析手动节点/边 JSON 文本：返回 {ok, nodes, edges, error} */
  function parseManualInput(text) {
    var raw = trim(text);
    if (!raw) return { ok: true, nodes: [], edges: [], error: '' };
    var obj;
    try { obj = JSON.parse(raw); }
    catch (e) {
      return { ok: false, nodes: [], edges: [], error: '手动节点/边 JSON 解析失败：' + (e && e.message ? e.message : String(e)) };
    }
    if (!obj || typeof obj !== 'object' || isArr(obj)) {
      return { ok: false, nodes: [], edges: [], error: '手动节点/边 JSON 必须是一个对象，形如 {"nodes":[...],"edges":[...]}' };
    }
    if (obj.nodes != null && !isArr(obj.nodes)) {
      return { ok: false, nodes: [], edges: [], error: '手动 JSON 的 nodes 字段必须为数组' };
    }
    if (obj.edges != null && !isArr(obj.edges)) {
      return { ok: false, nodes: [], edges: [], error: '手动 JSON 的 edges 字段必须为数组' };
    }
    var nodes = [];
    var srcN = isArr(obj.nodes) ? obj.nodes : [];
    for (var i = 0; i < srcN.length && i < 200; i++) {
      var n = srcN[i];
      if (!n || typeof n !== 'object') continue;
      var id = trim(n.id != null ? n.id : n.node_id);
      if (!id) continue;
      nodes.push({
        id: clip(id, 120),
        label: clip(trim(n.label) || id, 100),
        type: nodeTypeNorm(n.type),
        detail: clip(trim(n.detail != null ? n.detail : n.desc), 220)
      });
    }
    var edges = [];
    var srcE = isArr(obj.edges) ? obj.edges : [];
    for (var j = 0; j < srcE.length && j < 400; j++) {
      var e = srcE[j];
      if (!e || typeof e !== 'object') continue;
      var from = trim(e.from);
      var to = trim(e.to);
      if (!from || !to) continue;
      var w = Number(e.weight);
      if (!isFinite(w) || w <= 0) w = 1;
      edges.push({
        from: clip(from, 120),
        to: clip(to, 120),
        relation: clip(trim(e.relation != null ? e.relation : e.rel) || '关联', 40),
        detail: clip(trim(e.detail), 180),
        weight: w
      });
    }
    return { ok: true, nodes: nodes, edges: edges, error: '' };
  }

  /* 构造请求体：{case_id?, nodes?, edges?, options?}；支持手动 JSON 文本或已解析数组 */
  function preparePayload(opts) {
    opts = opts || {};
    var cid = trim(opts.caseId != null ? opts.caseId : opts.case_id);
    var payload = {};
    var parsed;
    if (opts.manualText != null) {
      parsed = parseManualInput(opts.manualText);
      if (!parsed.ok) return { ok: false, error: parsed.error, payload: null };
    } else {
      parsed = { nodes: [], edges: [] };
      if (isArr(opts.nodes)) {
        var tmp = parseManualInput(JSON.stringify({ nodes: opts.nodes, edges: isArr(opts.edges) ? opts.edges : [] }));
        if (!tmp.ok) return { ok: false, error: tmp.error, payload: null };
        parsed = tmp;
      } else if (isArr(opts.edges)) {
        var tmp2 = parseManualInput(JSON.stringify({ nodes: [], edges: opts.edges }));
        if (!tmp2.ok) return { ok: false, error: tmp2.error, payload: null };
        parsed = tmp2;
      }
    }
    if (!cid && !parsed.nodes.length && !parsed.edges.length) {
      return { ok: false, error: '缺少 case_id 且未提供手动节点/边：请绑定案件或填写手动图谱 JSON。', payload: null };
    }
    if (cid) payload.case_id = clip(cid, 128);
    if (parsed.nodes.length) payload.nodes = parsed.nodes;
    if (parsed.edges.length) payload.edges = parsed.edges;
    if (opts.options && typeof opts.options === 'object') {
      var mr = Number(opts.options.max_rounds);
      if (isFinite(mr)) {
        mr = Math.floor(mr);
        if (mr < 1) mr = 1;
        if (mr > 3) mr = 3;
        payload.options = { max_rounds: mr };
      }
    }
    return { ok: true, error: '', payload: payload };
  }

  function buildPayload(opts) {
    var p = preparePayload(opts);
    return p.ok ? p.payload : {};
  }

  function normalizeClusters(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length && out.length < 8; i++) {
      var c = arr[i];
      if (!c || typeof c !== 'object') continue;
      var members = [];
      var seen = {};
      var ms = isArr(c.members) ? c.members : [];
      for (var k = 0; k < ms.length && members.length < 12; k++) {
        var m = typeof ms[k] === 'string' ? trim(ms[k]) : (ms[k] && typeof ms[k] === 'object' ? trim(ms[k].id || ms[k].node_id) : '');
        if (!m || seen[m]) continue;
        seen[m] = true;
        members.push(m);
      }
      if (!members.length) continue;
      var conf = confNorm(c.confidence) || 'low';
      out.push({
        name: trim(c.name) || '聚类',
        members: members,
        evidence: str(c.evidence),
        confidence: conf
      });
    }
    return out;
  }

  function normalizeCentral(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    var seen = {};
    for (var i = 0; i < arr.length && out.length < 8; i++) {
      var c = arr[i];
      if (!c || typeof c !== 'object') continue;
      var id = typeof c === 'string' ? trim(c) : trim(c.id != null ? c.id : c.node_id);
      if (!id || seen[id]) continue;
      seen[id] = true;
      out.push({ id: id, reason: str(c.reason != null ? c.reason : c.why) });
    }
    return out;
  }

  function normalizePaths(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length && out.length < 6; i++) {
      var p = arr[i];
      if (!p || typeof p !== 'object') continue;
      var steps = [];
      var ss = isArr(p.steps) ? p.steps : [];
      for (var k = 0; k < ss.length && steps.length < 8; k++) {
        var v = typeof ss[k] === 'string' ? trim(ss[k]) : (ss[k] && typeof ss[k] === 'object' ? trim(ss[k].id) : '');
        if (v) steps.push(v);
      }
      if (!steps.length) {
        var f0 = trim(p.from), t0 = trim(p.to);
        if (f0 && t0) steps = [f0, t0];
      }
      if (!steps.length) continue;
      out.push({
        from: trim(p.from) || steps[0],
        to: trim(p.to) || steps[steps.length - 1],
        steps: steps,
        relation_chain: str(p.relation_chain),
        significance: str(p.significance)
      });
    }
    return out;
  }

  function normalizeAnomalies(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length && out.length < 8; i++) {
      var a = arr[i];
      if (!a || typeof a !== 'object') continue;
      var desc = trim(a.description);
      if (!desc) continue;
      var nodes = [];
      var ns = isArr(a.nodes) ? a.nodes : [];
      for (var k = 0; k < ns.length && nodes.length < 12; k++) {
        var n = typeof ns[k] === 'string' ? trim(ns[k]) : (ns[k] && typeof ns[k] === 'object' ? trim(ns[k].id) : '');
        if (n) nodes.push(n);
      }
      var edges = [];
      var es = isArr(a.edges) ? a.edges : [];
      for (var j = 0; j < es.length && edges.length < 12; j++) {
        var e = es[j];
        if (!e || typeof e !== 'object') continue;
        var f = trim(e.from), t = trim(e.to);
        if (f && t) edges.push({ from: f, to: t });
      }
      out.push({
        description: desc,
        nodes: nodes,
        edges: edges,
        risk: riskNorm(a.risk),
        suggestion: str(a.suggestion != null ? a.suggestion : a.advice)
      });
    }
    return out;
  }

  function normalizeNodes(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length && out.length < MAX_NODES_PREVIEW; i++) {
      var n = arr[i];
      if (!n || typeof n !== 'object') continue;
      var id = trim(n.id);
      if (!id) continue;
      out.push({ id: id, label: trim(n.label) || id, type: nodeTypeNorm(n.type), detail: str(n.detail) });
    }
    return out;
  }

  function normalizeEdges(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length && out.length < MAX_EDGES_PREVIEW; i++) {
      var e = arr[i];
      if (!e || typeof e !== 'object') continue;
      var from = trim(e.from), to = trim(e.to);
      if (!from || !to) continue;
      var w = Number(e.weight);
      if (!isFinite(w) || w <= 0) w = 1;
      out.push({ from: from, to: to, relation: trim(e.relation) || '关联', detail: str(e.detail), weight: w });
    }
    return out;
  }

  /* citations 规范化：保持契约；按 ref_id 去重；type/title/snippet 来自后端真实候选回填 */
  function normalizeCitations(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    var seen = {};
    for (var i = 0; i < arr.length && out.length < MAX_CITS; i++) {
      var c = arr[i];
      if (!c || typeof c !== 'object') continue;
      var ref = trim(c.ref_id);
      if (!ref || seen[ref]) continue;
      seen[ref] = true;
      out.push({
        ref_id: ref,
        type: trim(c.type) || 'node',
        title: trim(c.title) || ref,
        snippet: str(c.snippet)
      });
    }
    return out;
  }

  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'graph_reason', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'graph_reason'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '图谱推理失败')
      };
    }
    var warnings = [];
    if (isArr(d.warnings)) {
      for (var i = 0; i < d.warnings.length && warnings.length < 8; i++) {
        var w = trim(d.warnings[i]);
        if (w) warnings.push(w);
      }
    }
    return {
      ok: true,
      tool: str(d.tool || 'graph_reason'),
      case_id: str(d.case_id),
      node_count: typeof d.node_count === 'number' ? d.node_count : 0,
      edge_count: typeof d.edge_count === 'number' ? d.edge_count : 0,
      clusters: normalizeClusters(d.clusters),
      central_nodes: normalizeCentral(d.central_nodes),
      paths: normalizePaths(d.paths),
      anomalies: normalizeAnomalies(d.anomalies),
      summary: str(d.summary),
      nodes_preview: normalizeNodes(d.nodes_preview),
      edges_preview: normalizeEdges(d.edges_preview),
      citations: normalizeCitations(d.citations),
      candidate_count: typeof d.candidate_count === 'number' ? d.candidate_count : 0,
      manual_mode: d.manual_mode === true,
      max_rounds: typeof d.max_rounds === 'number' ? d.max_rounds : 1,
      ai_enhanced: d.ai_enhanced === true,
      ai_error: str(d.ai_error),
      warnings: warnings,
      requires_human_review: d.requires_human_review !== false
    };
  }

  /* 由结构化字段拼 Markdown（供复制/导出） */
  function buildMarkdown(data) {
    data = data || {};
    var d = normalizeResult(data);
    var lines = [];
    var i, k;
    if (!d.ok) return '';
    lines.push('# 关系/资金图谱推理');
    lines.push('');
    lines.push('- 案件：' + (d.case_id || '（纯手动图谱）'));
    lines.push('- 图谱规模：' + d.node_count + ' 个节点 / ' + d.edge_count + ' 条边（' + (d.manual_mode ? '手动模式' : '案件库 + 手动') + '）');
    lines.push('');
    lines.push('## 一句话总述');
    lines.push(d.summary || '（模型未给出总述）');
    lines.push('');
    lines.push('## 团伙/聚类结构（' + d.clusters.length + '）');
    if (!d.clusters.length) lines.push('- （无）');
    for (i = 0; i < d.clusters.length; i++) {
      var c = d.clusters[i];
      lines.push('### ' + c.name + '（' + confLabel(c.confidence) + '）');
      lines.push('- 成员：' + c.members.join('、'));
      if (c.evidence) lines.push('- 依据：' + c.evidence);
      lines.push('');
    }
    lines.push('## 中心节点（' + d.central_nodes.length + '）');
    if (!d.central_nodes.length) lines.push('- （无）');
    for (i = 0; i < d.central_nodes.length; i++) {
      lines.push('- ' + d.central_nodes[i].id + (d.central_nodes[i].reason ? '：' + d.central_nodes[i].reason : ''));
    }
    lines.push('');
    lines.push('## 关键路径（' + d.paths.length + '）');
    if (!d.paths.length) lines.push('- （无）');
    for (i = 0; i < d.paths.length; i++) {
      var p = d.paths[i];
      lines.push('- ' + p.steps.join(' → '));
      if (p.relation_chain) lines.push('  - 关系链：' + p.relation_chain);
      if (p.significance) lines.push('  - 意义：' + p.significance);
    }
    lines.push('');
    lines.push('## 异常闭环（' + d.anomalies.length + '）');
    if (!d.anomalies.length) lines.push('- （无）');
    for (i = 0; i < d.anomalies.length; i++) {
      var a = d.anomalies[i];
      lines.push('### [' + riskLabel(a.risk) + '] ' + a.description);
      if (a.nodes.length) lines.push('- 涉及节点：' + a.nodes.join('、'));
      if (a.edges.length) {
        var etxt = [];
        for (k = 0; k < a.edges.length; k++) etxt.push(a.edges[k].from + ' → ' + a.edges[k].to);
        lines.push('- 涉及边：' + etxt.join('；'));
      }
      if (a.suggestion) lines.push('- 核查建议：' + a.suggestion);
      lines.push('');
    }
    lines.push('## 引用（' + d.citations.length + '）');
    if (!d.citations.length) lines.push('- （无）');
    for (i = 0; i < d.citations.length; i++) {
      var ct = d.citations[i];
      lines.push('- [' + ct.type + '] ' + ct.title + '（' + ct.ref_id + '）' + (ct.snippet ? '：' + ct.snippet : ''));
    }
    lines.push('');
    lines.push('## 节点预览（' + d.nodes_preview.length + '）');
    for (i = 0; i < d.nodes_preview.length; i++) {
      var n = d.nodes_preview[i];
      lines.push('- [' + n.type + '] ' + n.label + '（' + n.id + '）' + (n.detail ? '：' + n.detail : ''));
    }
    lines.push('');
    lines.push('## 边预览（' + d.edges_preview.length + '）');
    for (i = 0; i < d.edges_preview.length; i++) {
      var e = d.edges_preview[i];
      lines.push('- ' + e.from + ' —[' + e.relation + ']→ ' + e.to + (e.detail ? '：' + e.detail : ''));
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
    return '图谱推理_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) +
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
      '.gr-root{margin:6px 0 4px;border:1px solid rgba(20,184,166,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(244,252,250,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.gr-root *{box-sizing:border-box}',
      '.gr-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.gr-title{font-size:14px;font-weight:700}',
      '.gr-sub{font-size:10.5px;color:#6b7b86}',
      '.gr-head .gr-btn{margin-left:auto}',
      '.gr-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.gr-textarea{width:100%;min-height:74px;max-height:220px;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:Consolas,Menlo,monospace;font-size:11px;padding:7px 9px;outline:none;resize:vertical}',
      '.gr-textarea:focus{border-color:rgba(20,184,166,.7);box-shadow:0 0 0 2px rgba(20,184,166,.12)}',
      '.gr-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.gr-btn:hover{border-color:rgba(20,184,166,.6);color:#0f766e;background:rgba(20,184,166,.06)}',
      '.gr-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.gr-btn.primary{background:linear-gradient(120deg,#0d9488,#14b8a6);border-color:transparent;color:#fff;font-weight:700}',
      '.gr-btn.mini{height:26px;font-size:11px;padding:0 9px}',
      '.gr-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.gr-status.err{color:#a32857}.gr-status.ok{color:#1e7d4f}',
      '.gr-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.gr-review{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.gr-body{display:flex;flex-direction:column;gap:8px}',
      '.gr-summary{font-size:11.5px;color:#0f766e;background:rgba(20,184,166,.08);border:1px solid rgba(20,184,166,.24);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.gr-sec{display:flex;flex-direction:column;gap:5px}',
      '.gr-sec-h{font-size:11px;font-weight:700;color:#44506a}',
      '.gr-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #14b8a6;border-radius:8px;background:#fbfffe;padding:6px 8px;display:flex;flex-direction:column;gap:4px}',
      '.gr-card.anom{border-left-color:#ef4444;background:#fffafa}',
      '.gr-card-top{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.gr-card-title{font-size:12px;font-weight:700;word-break:break-word}',
      '.gr-card-text{font-size:11.5px;word-break:break-word}',
      '.gr-chips{display:flex;gap:4px;flex-wrap:wrap}',
      '.gr-chip{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(20,184,166,.08);border:1px solid rgba(20,184,166,.24);color:#0f766e;word-break:break-all}',
      '.gr-arrow{font-size:10px;color:#8b96ab;align-self:center}',
      '.gr-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.gr-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.gr-badge.info{background:rgba(20,184,166,.12);border-color:rgba(20,184,166,.4);color:#0f766e}',
      '.gr-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.gr-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.gr-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.gr-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.gr-cits{display:flex;flex-direction:column;gap:5px}',
      '.gr-cit{border:1px solid rgba(23,38,74,.08);border-left:3px solid #0d9488;border-radius:8px;background:#fbfffe;padding:6px 8px;display:flex;flex-direction:column;gap:3px}',
      '.gr-cit-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.gr-cit-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.gr-cit-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.gr-cit-snip{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.gr-list{margin:0;padding-left:18px;display:flex;flex-direction:column;gap:3px;font-size:12px}',
      '.gr-list li{word-break:break-word}',
      '.gr-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.gr-tip{font-size:10.5px;color:#4a5670}',
      '.gr-hint{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px}',
      '.gr-loading{font-size:11px;color:#0f766e}',
      '.gr-err{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
      '@media(max-width:760px){.gr-root{padding:10px}}'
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

  /* 调用后端接口：POST /graph/reason；返回 Promise<规范化结果对象>（不 reject，错误转 ok:false） */
  function run(payload) {
    return new Promise(function (resolve) {
      var prep = preparePayload(payload || {});
      if (!prep.ok) {
        resolve({ ok: false, tool: 'graph_reason', code: 'BAD_REQUEST', message: prep.error });
        return;
      }
      var url = String(apiBase()).replace(/\/+$/, '') + '/graph/reason';
      var body;
      try { body = JSON.stringify(prep.payload); }
      catch (e0) {
        resolve({ ok: false, tool: 'graph_reason', code: 'BAD_REQUEST', message: '请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)) });
        return;
      }
      function finishHttp(status, okHttp, txt) {
        var o = null;
        try { o = txt ? JSON.parse(txt) : null; } catch (e1) { o = null; }
        if (!okHttp) {
          var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
          resolve({ ok: false, tool: 'graph_reason', code: 'HTTP_' + status, message: 'HTTP ' + status + '：' + msg });
          return;
        }
        if (!o || typeof o !== 'object') {
          resolve({ ok: false, tool: 'graph_reason', code: 'BAD_RESPONSE', message: '后端返回不是合法 JSON：' + clip(txt, 200) });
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
            resolve({ ok: false, tool: 'graph_reason', code: 'NETWORK', message: '请求失败：' + (err && err.message ? err.message : String(err)) });
          });
      } else if (typeof XMLHttpRequest !== 'undefined') {
        try {
          var xhr = new XMLHttpRequest();
          xhr.open('POST', url, true);
          xhr.setRequestHeader('Content-Type', 'application/json');
          xhr.onreadystatechange = function () {
            if (xhr.readyState !== 4) return;
            finishHttp(xhr.status, xhr.status >= 200 && xhr.status < 300, xhr.responseText || '');
          };
          xhr.onerror = function () {
            resolve({ ok: false, tool: 'graph_reason', code: 'NETWORK', message: '网络错误：无法连接 ' + url });
          };
          xhr.send(body);
        } catch (e3) {
          resolve({ ok: false, tool: 'graph_reason', code: 'NETWORK', message: '请求失败：' + (e3 && e3.message ? e3.message : String(e3)) });
        }
      } else {
        resolve({ ok: false, tool: 'graph_reason', code: 'NETWORK', message: '当前环境不支持网络请求。' });
      }
    });
  }

  /* ================= 面板渲染 ================= */
  function chips(list, cls) {
    var box = el('div', 'gr-chips');
    for (var i = 0; i < list.length; i++) box.appendChild(el('span', cls || 'gr-chip', list[i]));
    return box;
  }

  function renderStats(parent, d) {
    var badges = el('div', 'gr-badges');
    badges.appendChild(el('span', 'gr-badge info', '节点 ' + d.node_count));
    badges.appendChild(el('span', 'gr-badge info', '边 ' + d.edge_count));
    badges.appendChild(el('span', 'gr-badge muted', '聚类 ' + d.clusters.length));
    badges.appendChild(el('span', 'gr-badge muted', '中心 ' + d.central_nodes.length));
    badges.appendChild(el('span', 'gr-badge muted', '路径 ' + d.paths.length));
    badges.appendChild(el('span', 'gr-badge warn', '异常 ' + d.anomalies.length));
    badges.appendChild(el('span', 'gr-badge ok', '引用 ' + d.citations.length));
    badges.appendChild(el('span', 'gr-badge muted', d.manual_mode ? '手动模式' : '案件库 + 手动'));
    if (d.ai_enhanced) badges.appendChild(el('span', 'gr-badge ok', 'AI 推理'));
    if (d.requires_human_review) badges.appendChild(el('span', 'gr-badge warn', '需人工复核'));
    parent.appendChild(badges);
  }

  function renderClusters(box, d) {
    var sec = el('div', 'gr-sec');
    sec.appendChild(el('div', 'gr-sec-h', '团伙/聚类结构（' + d.clusters.length + '）'));
    if (!d.clusters.length) {
      sec.appendChild(el('div', 'gr-empty', '模型未给出可追溯到候选节点的聚类结构。'));
    } else {
      for (var i = 0; i < d.clusters.length; i++) {
        (function (c) {
          var card = el('div', 'gr-card');
          var top = el('div', 'gr-card-top');
          top.appendChild(el('span', 'gr-card-title', c.name));
          top.appendChild(el('span', 'gr-badge ' + (c.confidence === 'high' ? 'ok' : (c.confidence === 'medium' ? 'warn' : 'muted')), confLabel(c.confidence)));
          card.appendChild(top);
          card.appendChild(chips(c.members));
          if (c.evidence) card.appendChild(el('div', 'gr-card-text', '依据：' + c.evidence));
          sec.appendChild(card);
        })(d.clusters[i]);
      }
    }
    box.appendChild(sec);
  }

  function renderCentral(box, d) {
    var sec = el('div', 'gr-sec');
    sec.appendChild(el('div', 'gr-sec-h', '中心节点（' + d.central_nodes.length + '）'));
    if (!d.central_nodes.length) {
      sec.appendChild(el('div', 'gr-empty', '模型未给出中心节点。'));
    } else {
      var ul = el('ul', 'gr-list');
      for (var i = 0; i < d.central_nodes.length; i++) {
        var c = d.central_nodes[i];
        var li = el('li');
        li.appendChild(el('span', 'gr-chip', c.id));
        li.appendChild(el('span', '', c.reason ? '：' + c.reason : ''));
        ul.appendChild(li);
      }
      sec.appendChild(ul);
    }
    box.appendChild(sec);
  }

  function renderPaths(box, d) {
    var sec = el('div', 'gr-sec');
    sec.appendChild(el('div', 'gr-sec-h', '关键路径（' + d.paths.length + '）'));
    if (!d.paths.length) {
      sec.appendChild(el('div', 'gr-empty', '未找到可验证的路径（相邻步必须命中真实候选边）。'));
    } else {
      for (var i = 0; i < d.paths.length; i++) {
        (function (p) {
          var card = el('div', 'gr-card');
          var chain = el('div', 'gr-chips');
          for (var k = 0; k < p.steps.length; k++) {
            if (k > 0) chain.appendChild(el('span', 'gr-arrow', '→'));
            chain.appendChild(el('span', 'gr-chip', p.steps[k]));
          }
          card.appendChild(chain);
          if (p.relation_chain) card.appendChild(el('div', 'gr-card-text', '关系链：' + p.relation_chain));
          if (p.significance) card.appendChild(el('div', 'gr-card-text', '意义：' + p.significance));
          sec.appendChild(card);
        })(d.paths[i]);
      }
    }
    box.appendChild(sec);
  }

  function renderAnomalies(box, d) {
    var sec = el('div', 'gr-sec');
    sec.appendChild(el('div', 'gr-sec-h', '异常闭环（' + d.anomalies.length + '）'));
    if (!d.anomalies.length) {
      sec.appendChild(el('div', 'gr-empty', '模型未给出可追溯到候选节点/边的异常。'));
    } else {
      for (var i = 0; i < d.anomalies.length; i++) {
        (function (a) {
          var card = el('div', 'gr-card anom');
          var top = el('div', 'gr-card-top');
          top.appendChild(el('span', 'gr-badge ' + riskCls(a.risk), riskLabel(a.risk)));
          top.appendChild(el('span', 'gr-card-text', a.description));
          card.appendChild(top);
          if (a.nodes.length) card.appendChild(chips(a.nodes));
          if (a.edges.length) {
            var elist = [];
            for (var k = 0; k < a.edges.length; k++) elist.push(a.edges[k].from + ' → ' + a.edges[k].to);
            card.appendChild(el('div', 'gr-card-text', '涉及边：' + elist.join('；')));
          }
          if (a.suggestion) card.appendChild(el('div', 'gr-card-text', '核查建议：' + a.suggestion));
          sec.appendChild(card);
        })(d.anomalies[i]);
      }
    }
    box.appendChild(sec);
  }

  function renderCitations(box, d) {
    var wrap = el('div', 'gr-sec');
    wrap.appendChild(el('div', 'gr-sec-h', '引用（' + d.citations.length + ' 条，ref_id 均来自候选图谱真实节点）'));
    if (!d.citations.length) {
      wrap.appendChild(el('div', 'gr-empty', '无引用：模型未给出可追溯到候选节点的内容。'));
    } else {
      var list = el('div', 'gr-cits');
      for (var i = 0; i < d.citations.length; i++) {
        (function (c) {
          var card = el('div', 'gr-cit');
          var top = el('div', 'gr-cit-top');
          top.appendChild(el('span', 'gr-badge ' + typeCls(c.type), typeLabel(c.type)));
          top.appendChild(el('span', 'gr-cit-title', c.title));
          card.appendChild(top);
          card.appendChild(el('div', 'gr-cit-ref', c.ref_id));
          if (c.snippet) card.appendChild(el('div', 'gr-cit-snip', c.snippet));
          list.appendChild(card);
        })(d.citations[i]);
      }
      wrap.appendChild(list);
    }
    box.appendChild(wrap);
  }

  function renderNodesPreview(box, d) {
    var sec = el('div', 'gr-sec');
    sec.appendChild(el('div', 'gr-sec-h', '节点预览（显示 ' + d.nodes_preview.length + ' / 共 ' + d.node_count + ' 个）'));
    if (!d.nodes_preview.length) {
      sec.appendChild(el('div', 'gr-empty', '无节点预览。'));
    } else {
      for (var i = 0; i < d.nodes_preview.length; i++) {
        (function (n) {
          var card = el('div', 'gr-card');
          var top = el('div', 'gr-card-top');
          top.appendChild(el('span', 'gr-badge ' + typeCls(n.type), typeLabel(n.type)));
          top.appendChild(el('span', 'gr-card-title', n.label));
          top.appendChild(el('span', 'gr-cit-ref', n.id));
          card.appendChild(top);
          if (n.detail) card.appendChild(el('div', 'gr-card-text', n.detail));
          sec.appendChild(card);
        })(d.nodes_preview[i]);
      }
    }
    box.appendChild(sec);
  }

  function renderEdgesPreview(box, d) {
    var sec = el('div', 'gr-sec');
    sec.appendChild(el('div', 'gr-sec-h', '边预览（显示 ' + d.edges_preview.length + ' / 共 ' + d.edge_count + ' 条）'));
    if (!d.edges_preview.length) {
      sec.appendChild(el('div', 'gr-empty', '无关系边。'));
    } else {
      var ul = el('ul', 'gr-list');
      for (var i = 0; i < d.edges_preview.length; i++) {
        var e = d.edges_preview[i];
        var li = el('li');
        li.appendChild(el('span', 'gr-chip', e.from));
        li.appendChild(el('span', 'gr-arrow', ' —[' + e.relation + ']→ '));
        li.appendChild(el('span', 'gr-chip', e.to));
        if (e.detail) li.appendChild(el('span', '', '：' + e.detail));
        li.appendChild(el('span', 'gr-badge muted', '权重 ' + e.weight));
        ul.appendChild(li);
      }
      sec.appendChild(ul);
    }
    box.appendChild(sec);
  }

  function renderResult(box, d, caseId) {
    clear(box);
    var md = buildMarkdown(d);

    /* 醒目的「需人工复核」提示 */
    box.appendChild(el('div', 'gr-review',
      '需人工复核：本图谱推理由大模型基于候选图谱（节点 ' + d.node_count + ' 个、边 ' + d.edge_count + ' 条，引用 ' +
      d.citations.length + ' 条）生成，节点/边均经候选集合校验回填；关系结构、中心节点与异常闭环仅为辅助线索，不替代核查，须办案人员逐条人工复核。'));

    var body = el('div', 'gr-body');
    renderStats(body, d);

    if (d.summary) body.appendChild(el('div', 'gr-summary', '一句话总述：' + d.summary));
    else body.appendChild(el('div', 'gr-empty', '模型未给出总述。'));

    if (d.warnings.length) {
      var wsec = el('div', 'gr-sec');
      wsec.appendChild(el('div', 'gr-sec-h', '图谱构建提示（' + d.warnings.length + '）'));
      for (var w = 0; w < d.warnings.length; w++) wsec.appendChild(el('div', 'gr-hint', d.warnings[w]));
      body.appendChild(wsec);
    }

    renderClusters(body, d);
    renderCentral(body, d);
    renderPaths(body, d);
    renderAnomalies(body, d);
    renderCitations(body, d);
    renderNodesPreview(body, d);
    renderEdgesPreview(body, d);

    /* 复制 JSON / 复制 Markdown / 导出 .md */
    var tools = el('div', 'gr-tools');
    var btnCopyMd = el('button', 'gr-btn mini', '复制 Markdown');
    btnCopyMd.type = 'button';
    var btnExport = el('button', 'gr-btn mini', '导出 .md');
    btnExport.type = 'button';
    var btnCopyJson = el('button', 'gr-btn mini', '复制 JSON');
    btnCopyJson.type = 'button';
    var tip = el('span', 'gr-tip', '');
    btnCopyMd.onclick = function () {
      copyText(md, function (ok) {
        tip.textContent = ok ? '已复制 Markdown 到剪贴板。' : '复制失败：当前环境不支持剪贴板，请使用「导出 .md」。';
      });
    };
    btnExport.onclick = function () {
      var ok = exportMd(safeFileName(caseId || d.case_id), md);
      tip.textContent = ok ? '已开始导出 .md 文件。' : '导出失败：当前环境不支持文件下载。';
    };
    btnCopyJson.onclick = function () {
      var js = '';
      try { js = JSON.stringify(d, null, 2); } catch (e) { js = ''; }
      copyText(js, function (ok) {
        tip.textContent = ok ? '已复制 JSON 到剪贴板。' : '复制失败：当前环境不支持剪贴板。';
      });
    };
    tools.appendChild(btnCopyMd);
    tools.appendChild(btnExport);
    tools.appendChild(btnCopyJson);
    tools.appendChild(tip);
    body.appendChild(tools);

    box.appendChild(body);
    return md;
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.gr-root') : null;
    if (existing && existing.__xzGR) {
      var old = existing.__xzGR;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.result.appendChild(el('div', 'gr-empty', cid ? ('已切换到案件 ' + cid + '，请重新分析图谱。') : '已切换到纯手动模式，请填写手动图谱 JSON 或绑定案件。'));
        old.status.className = 'gr-status';
        old.status.textContent = '';
        old.lastData = null;
      }
      return existing;
    }

    var root = el('div', 'gr-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, disposed: false, lastData: null,
      manualInput: null, analyzeBtn: null, status: null, result: null
    };

    var head = el('div', 'gr-head');
    head.appendChild(el('b', 'gr-title', '关系/资金图谱推理（大模型 · 反幻觉引用）'));
    head.appendChild(el('span', 'gr-sub', '只读构建案件真实图谱（可叠加手动节点/边）；节点与边均经候选校验，仅作辅助线索'));
    var btnClear = el('button', 'gr-btn', '清空');
    btnClear.type = 'button';
    head.appendChild(btnClear);
    root.appendChild(head);

    var rowInfo = el('div', 'gr-row');
    rowInfo.appendChild(el('span', 'gr-sub', '手动节点/边 JSON（可选；留空则仅用案件库图谱；纯手动时绑定案件可留空）'));
    var btnSample = el('button', 'gr-btn mini', '填入示例图谱');
    btnSample.type = 'button';
    rowInfo.appendChild(btnSample);
    root.appendChild(rowInfo);

    var ta = document.createElement('textarea');
    ta.className = 'gr-textarea';
    ta.placeholder = '{"nodes":[{"id":"n1","label":"张三","type":"person|phone|account|property|place|other","detail":"..."}],"edges":[{"from":"n1","to":"n2","relation":"通话|转账|同行|亲属|共犯|持有|其他","detail":"...","weight":1}]}';
    root.appendChild(ta);

    var row = el('div', 'gr-row');
    var analyzeBtn = el('button', 'gr-btn primary', '分析图谱');
    analyzeBtn.type = 'button';
    row.appendChild(analyzeBtn);
    var tip = el('span', 'gr-tip', '');
    row.appendChild(tip);
    root.appendChild(row);

    var status = el('div', 'gr-status');
    root.appendChild(status);

    var result = el('div', 'gr-result');
    result.appendChild(el('div', 'gr-empty', '点击「分析图谱」：后端只读构建案件真实图谱（案件/人员/财物/证据/事件/账户/知识图谱）并叠加手动节点/边，交大模型推理团伙结构、中心节点、关键路径与异常闭环，C 侧回填可核对引用。'));
    root.appendChild(result);
    root.appendChild(el('div', 'gr-hint', '本图谱推理为 AI 辅助生成，仅作办案辅助线索，须办案人员人工复核；不编造节点/边/事实，不替代核查，不作定罪/量刑结论。'));

    st.manualInput = ta;
    st.analyzeBtn = analyzeBtn;
    st.status = status;
    st.result = result;

    function setBusy(b) {
      st.busy = b;
      analyzeBtn.disabled = !!b;
      btnSample.disabled = !!b;
      ta.disabled = !!b;
    }

    function doAnalyze() {
      if (st.busy) return;
      var manualText = trim(ta.value);
      var parsed = parseManualInput(manualText);
      if (!parsed.ok) {
        status.className = 'gr-status err';
        status.textContent = parsed.error;
        clear(result);
        result.appendChild(el('div', 'gr-err', parsed.error));
        return;
      }
      if (!st.caseId && !parsed.nodes.length && !parsed.edges.length) {
        status.className = 'gr-status err';
        status.textContent = '尚未绑定案件且未填写手动节点/边：请先 attachCaseDetail(box, caseId) 或填写手动图谱 JSON。';
        return;
      }
      setBusy(true);
      clear(result);
      status.className = 'gr-status';
      status.textContent = '分析中…（只读构建真实图谱并调用大模型，稍候）';
      result.appendChild(el('div', 'gr-loading', '正在只读构建图谱候选并调用大模型推理…'));
      run({ caseId: st.caseId, manualText: manualText }).then(function (d) {
        if (st.disposed) return;
        setBusy(false);
        if (d && d.ok) {
          st.lastData = d;
          renderResult(result, d, st.caseId);
          status.className = 'gr-status ok';
          status.textContent = '分析完成：节点 ' + d.node_count + ' 个、边 ' + d.edge_count + ' 条；聚类 ' +
            d.clusters.length + ' 个、中心节点 ' + d.central_nodes.length + ' 个、路径 ' + d.paths.length +
            ' 条、异常 ' + d.anomalies.length + ' 条；引用 ' + d.citations.length + ' 条；须人工复核。';
        } else {
          st.lastData = null;
          clear(result);
          var msg = (d && d.message) ? d.message : '图谱推理失败';
          result.appendChild(el('div', 'gr-err', msg + (d && d.code ? '（' + d.code + '）' : '')));
          status.className = 'gr-status err';
          status.textContent = '分析失败：' + msg;
        }
      });
    }

    analyzeBtn.onclick = doAnalyze;
    btnSample.onclick = function () {
      if (st.busy) return;
      ta.value = SAMPLE_GRAPH;
      status.className = 'gr-status';
      status.textContent = '已填入示例图谱（5 节点 6 边，含 甲-乙-丙 闭环，节点 id 为 n1..n5）。';
    };
    btnClear.onclick = function () {
      if (st.busy) return;
      st.lastData = null;
      clear(result);
      result.appendChild(el('div', 'gr-empty', '已清空，请填写手动图谱或点击「分析图谱」重新开始。'));
      ta.value = '';
      status.className = 'gr-status';
      status.textContent = '';
    };

    root.__xzGR = st;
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
      SAMPLE_GRAPH: SAMPLE_GRAPH,
      parseManualInput: parseManualInput,
      buildPayload: buildPayload,
      preparePayload: preparePayload,
      normalizeResult: normalizeResult,
      normalizeClusters: normalizeClusters,
      normalizeCentral: normalizeCentral,
      normalizePaths: normalizePaths,
      normalizeAnomalies: normalizeAnomalies,
      normalizeNodes: normalizeNodes,
      normalizeEdges: normalizeEdges,
      normalizeCitations: normalizeCitations,
      buildMarkdown: buildMarkdown,
      safeFileName: safeFileName,
      typeLabel: typeLabel,
      typeCls: typeCls,
      confNorm: confNorm,
      riskNorm: riskNorm
    }
  };
  G.XzGraphReason = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
