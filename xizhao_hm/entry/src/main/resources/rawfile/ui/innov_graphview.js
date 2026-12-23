/* innov_graphview.js - 犀照「案情知识图谱可视化 / 可追溯面板」前端面板（第 29 轮 方向 D）
 * 挂载：案件详情 → window.XzGraphView.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/graph/reason'
 *      请求 {"case_id": caseId}（可选 nodes/edges 原样透传）；响应见 c_app/xz_graphreason.h
 * 能力：真实数据图（nodes_preview<=50 / edges_preview<=80）确定性布局（纯 JS 力导向，无随机）
 *      + 原生 SVG 渲染（按 type 着色/图例、degree 半径、中心节点外圈星标、箭头与权重）
 *      + 交互（点击节点/边高亮邻接、聚类/中心/路径/异常/引用条目可追溯高亮、搜索/type 筛选、
 *        拖动平移 + 滚轮/按钮缩放、点击空白取消）
 *      + 侧栏（统计/总述/聚类/中心/路径/异常/引用/提示）+ 导出 SVG / 复制 JSON / 复制 Markdown / 导出 .md。
 * 安全：所有后端与用户文本一律通过 textContent / SVG text 渲染，禁用 innerHTML（防 XSS）；ES5 / IIFE。
 * 无第三方依赖；样式只注入一次且全部 gv- 前缀。
 * 纯逻辑：normalizeResult / buildModel / computeDegrees / layout / pathHighlight / computeHighlight /
 *         filterModel / buildMarkdown / safeFileName 挂载在 _core，供 Node 测试（无 DOM 也可 require）。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzGraphView && G.XzGraphView.attachCaseDetail) return;

  var STYLE_ID = 'xzGraphViewStyle';
  var SVGNS = 'http://www.w3.org/2000/svg';
  var injected = false;
  var activeState = null;
  var renderSeq = 0;
  var MAX_NODES_PREVIEW = 50;
  var MAX_EDGES_PREVIEW = 80;
  var MAX_CITS = 100;
  var REVIEW_LINE = '本图谱为 AI 辅助生成，仅作线索辅助，须人工复核';
  var LAYOUT_ITERATIONS = 220;

  var TYPE_ORDER = ['person', 'phone', 'account', 'property', 'place', 'evidence', 'event', 'case', 'clue', 'actor', 'manual', 'kg', 'other'];
  var TYPE_LABEL = {
    person: '人员', phone: '电话', account: '账户', property: '财物', place: '地点', evidence: '证据',
    event: '事件', case: '案件', clue: '线索', actor: '参与人', manual: '手动', kg: '知识图谱', other: '其他'
  };
  var TYPE_COLOR = {
    person: '#2563eb', phone: '#0891b2', account: '#d97706', property: '#b45309', place: '#16a34a',
    evidence: '#7c3aed', event: '#db2777', case: '#0f766e', clue: '#ea580c', actor: '#4f46e5',
    manual: '#64748b', kg: '#94a3b8', other: '#64748b'
  };
  var KNOWN_TYPE = { person: 1, phone: 1, account: 1, property: 1, place: 1, evidence: 1, event: 1, case: 1, clue: 1, actor: 1, manual: 1, kg: 1, other: 1 };

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function fmt(n) {
    var v = Number(n);
    if (!isFinite(v)) return '0';
    return String(Math.round(v * 100) / 100);
  }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }
  function typeLabel(t) { var k = trim(t); return TYPE_LABEL[k] ? TYPE_LABEL[k] : (k || '节点'); }
  function typeColor(t) { var k = trim(t); return TYPE_COLOR[k] || TYPE_COLOR.other; }
  function nodeKind(n) {
    var t = trim(n && n.type != null ? n.type : '').toLowerCase();
    if (t && t !== 'other' && TYPE_COLOR.hasOwnProperty(t)) return t;
    var id = trim(n && n.id);
    var p = id.indexOf(':') > 0 ? id.slice(0, id.indexOf(':')).toLowerCase() : '';
    if (p && TYPE_COLOR.hasOwnProperty(p) && p !== 'other') return p;
    if (t && TYPE_COLOR.hasOwnProperty(t)) return t;
    return 'other';
  }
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
  function riskCls(r) { return r === 'high' ? 'gv-badge-err' : (r === 'medium' ? 'gv-badge-warn' : 'gv-badge-muted'); }

  /* ================= 规范化 ================= */
  function normalizeNodes(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [], seen = {};
    for (var i = 0; i < arr.length && out.length < MAX_NODES_PREVIEW; i++) {
      var n = arr[i];
      if (!n || typeof n !== 'object') continue;
      var id = trim(n.id);
      if (!id || seen[id]) continue;
      seen[id] = true;
      out.push({ id: id, label: trim(n.label) || id, type: trim(n.type) || 'other', detail: str(n.detail) });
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

  function normalizeClusters(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length && out.length < 8; i++) {
      var c = arr[i];
      if (!c || typeof c !== 'object') continue;
      var members = [], seen = {};
      var ms = isArr(c.members) ? c.members : [];
      for (var k = 0; k < ms.length && members.length < 12; k++) {
        var m = typeof ms[k] === 'string' ? trim(ms[k]) : (ms[k] && typeof ms[k] === 'object' ? trim(ms[k].id || ms[k].node_id) : '');
        if (!m || seen[m]) continue;
        seen[m] = true;
        members.push(m);
      }
      if (!members.length) continue;
      out.push({
        name: trim(c.name) || '聚类',
        members: members,
        evidence: str(c.evidence),
        confidence: confNorm(c.confidence) || 'low'
      });
    }
    return out;
  }

  function normalizeCentral(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [], seen = {};
    for (var i = 0; i < arr.length && out.length < 8; i++) {
      var c = arr[i];
      if (!c || typeof c !== 'object') continue;
      var id = trim(c.id != null ? c.id : c.node_id);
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
      var steps = [], ss = isArr(p.steps) ? p.steps : [];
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
      var nodes = [], ns = isArr(a.nodes) ? a.nodes : [];
      for (var k = 0; k < ns.length && nodes.length < 12; k++) {
        var n = typeof ns[k] === 'string' ? trim(ns[k]) : (ns[k] && typeof ns[k] === 'object' ? trim(ns[k].id) : '');
        if (n) nodes.push(n);
      }
      var edges = [], es = isArr(a.edges) ? a.edges : [];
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

  function normalizeCitations(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [], seen = {};
    for (var i = 0; i < arr.length && out.length < MAX_CITS; i++) {
      var c = arr[i];
      if (!c || typeof c !== 'object') continue;
      var ref = trim(c.ref_id);
      if (!ref || seen[ref]) continue;
      seen[ref] = true;
      out.push({ ref_id: ref, type: trim(c.type) || 'node', title: trim(c.title) || ref, snippet: str(c.snippet) });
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

  /* ================= 图核心（纯逻辑，无 DOM） ================= */
  function edgeKey(from, to) { return String(from) + '\u0001' + String(to); }

  function computeDegrees(nodes, edges) {
    var deg = {};
    var xs = isArr(nodes) ? nodes : [];
    for (var i = 0; i < xs.length; i++) {
      var id = xs[i] && xs[i].id;
      if (id != null && id !== '') deg[id] = 0;
    }
    var es = isArr(edges) ? edges : [];
    for (var j = 0; j < es.length; j++) {
      var e = es[j];
      if (!e) continue;
      if (e.from === e.to) {
        if (deg.hasOwnProperty(e.from)) deg[e.from] += 1;
        continue;
      }
      if (deg.hasOwnProperty(e.from)) deg[e.from] += 1;
      if (deg.hasOwnProperty(e.to)) deg[e.to] += 1;
    }
    return deg;
  }

  function buildModel(d) {
    var data = (d && d.ok === false) ? normalizeResult(d) : normalizeResult(d);
    var nodes = isArr(data.nodes_preview) ? data.nodes_preview : [];
    var rawEdges = isArr(data.edges_preview) ? data.edges_preview : [];
    var nodeMap = {}, nodeById = {};
    for (var i = 0; i < nodes.length; i++) { nodeMap[nodes[i].id] = true; nodeById[nodes[i].id] = nodes[i]; }
    var edges = [], dangling = 0;
    for (var j = 0; j < rawEdges.length; j++) {
      var e = rawEdges[j];
      if (!e || !nodeMap[e.from] || !nodeMap[e.to]) { dangling++; continue; }
      edges.push({ from: e.from, to: e.to, relation: e.relation, detail: e.detail, weight: e.weight, index: edges.length });
    }
    var degree = computeDegrees(nodes, edges);
    return {
      nodes: nodes, edges: edges, dangling_edges: dangling, nodeMap: nodeMap, nodeById: nodeById, degree: degree,
      clusters: data.clusters || [], central_nodes: data.central_nodes || [], paths: data.paths || [],
      anomalies: data.anomalies || [], citations: data.citations || [], data: data
    };
  }

  /* 确定性力导向布局（Fruchterman-Reingold 风格：斥力 + 弹簧 + 向心力，无随机，种子由输入顺序决定）
   * 返回 { width, height, nodes:[{id,label,type,detail,x,y,radius,degree}], edges:[{from,to,relation,detail,weight,index,source_index,x1,y1,x2,y2}],
   *        positions:{id:{x,y,radius,degree}}, degree:{id:n}, dangling_edges:n, iterations:N } */
  function layout(nodes, edges, width, height) {
    var W = Number(width); if (!isFinite(W) || W <= 0) W = 900;
    var H = Number(height); if (!isFinite(H) || H <= 0) H = 560;
    var srcNodes = isArr(nodes) ? nodes : [];
    var outNodes = [], nodePos = {}, nodeIndex = {}, seen = {};
    var i, j, k;
    for (i = 0; i < srcNodes.length; i++) {
      var n = srcNodes[i];
      if (!n || typeof n !== 'object') continue;
      var id = trim(n.id);
      if (!id || seen[id]) continue;
      seen[id] = true;
      nodeIndex[id] = outNodes.length;
      var nn = { id: id, label: trim(n.label) || id, type: trim(n.type) || 'other', detail: str(n.detail), x: 0, y: 0, radius: 7, degree: 0 };
      outNodes.push(nn);
      nodePos[id] = nn;
    }
    var nCount = outNodes.length;
    var validEdges = [], dangling = 0;
    var srcEdges = isArr(edges) ? edges : [];
    for (j = 0; j < srcEdges.length; j++) {
      var e = srcEdges[j];
      if (!e || typeof e !== 'object') { dangling++; continue; }
      var f = trim(e.from), t = trim(e.to);
      if (!f || !t || !seen[f] || !seen[t]) { dangling++; continue; }
      var w = Number(e.weight);
      if (!isFinite(w) || w <= 0) w = 1;
      validEdges.push({ from: f, to: t, relation: trim(e.relation) || '关联', detail: str(e.detail), weight: w, source_index: j });
    }
    var deg = {};
    for (i = 0; i < nCount; i++) deg[outNodes[i].id] = 0;
    for (k = 0; k < validEdges.length; k++) {
      var ve = validEdges[k];
      if (ve.from === ve.to) deg[ve.from] += 1;
      else { deg[ve.from] += 1; deg[ve.to] += 1; }
    }
    for (i = 0; i < nCount; i++) {
      outNodes[i].degree = deg[outNodes[i].id];
      outNodes[i].radius = 7 + Math.min(15, deg[outNodes[i].id] * 2.2);
    }
    var cx = W / 2, cy = H / 2;
    var iterations = nCount > 1 ? LAYOUT_ITERATIONS : 0;
    var padUse = Math.min(42, W * 0.1, H * 0.1);
    if (nCount === 1) {
      outNodes[0].x = cx; outNodes[0].y = cy;
    } else if (nCount > 1) {
      var spread = Math.min(W, H) * 0.34;
      for (i = 0; i < nCount; i++) {
        var ang = i * 2.399963229728653; /* 黄金角，确定性初始分布 */
        var rad = spread * Math.sqrt((i + 0.5) / nCount);
        outNodes[i].x = cx + Math.cos(ang) * rad;
        outNodes[i].y = cy + Math.sin(ang) * rad;
      }
      var kk = Math.sqrt((W * H) / nCount) * 0.55;
      if (!(kk > 0)) kk = 50;
      var temp0 = Math.min(W, H) * 0.10;
      var dispX = new Array(nCount), dispY = new Array(nCount);
      for (var it = 0; it < iterations; it++) {
        for (i = 0; i < nCount; i++) { dispX[i] = 0; dispY[i] = 0; }
        /* 斥力 */
        for (i = 0; i < nCount; i++) {
          for (j = i + 1; j < nCount; j++) {
            var dx = outNodes[i].x - outNodes[j].x;
            var dy = outNodes[i].y - outNodes[j].y;
            var d2 = dx * dx + dy * dy;
            if (d2 < 1e-4) {
              dx = ((i % 7) - 3) * 0.7 + 0.31;
              dy = ((j % 5) - 2) * 0.7 + 0.27;
              d2 = dx * dx + dy * dy;
            }
            var d = Math.sqrt(d2);
            var f = (kk * kk) / d * 0.9;
            var ux = dx / d, uy = dy / d;
            dispX[i] += ux * f; dispY[i] += uy * f;
            dispX[j] -= ux * f; dispY[j] -= uy * f;
          }
        }
        /* 弹簧 */
        for (k = 0; k < validEdges.length; k++) {
          ve = validEdges[k];
          var a = nodePos[ve.from], b = nodePos[ve.to];
          var sx = b.x - a.x, sy = b.y - a.y;
          var sd2 = sx * sx + sy * sy;
          if (sd2 < 1e-4) { sx = 0.21; sy = 0.17; sd2 = sx * sx + sy * sy; }
          var sd = Math.sqrt(sd2);
          var wf = 0.6 + Math.min(2, ve.weight) * 0.12;
          var sf = (sd * sd) / kk * 0.5 * wf;
          var sux = sx / sd, suy = sy / sd;
          dispX[nodeIndex[ve.from]] += sux * sf; dispY[nodeIndex[ve.from]] += suy * sf;
          dispX[nodeIndex[ve.to]] -= sux * sf; dispY[nodeIndex[ve.to]] -= suy * sf;
        }
        var temp = temp0 * (1 - it / iterations) + 0.5;
        for (i = 0; i < nCount; i++) {
          /* 向心力 */
          dispX[i] += (cx - outNodes[i].x) * 0.04;
          dispY[i] += (cy - outNodes[i].y) * 0.04;
          var dl = Math.sqrt(dispX[i] * dispX[i] + dispY[i] * dispY[i]);
          if (dl > 1e-9) {
            var lim = Math.min(dl, temp);
            outNodes[i].x += (dispX[i] / dl) * lim;
            outNodes[i].y += (dispY[i] / dl) * lim;
          }
          if (!isFinite(outNodes[i].x)) outNodes[i].x = cx;
          if (!isFinite(outNodes[i].y)) outNodes[i].y = cy;
          if (outNodes[i].x < padUse) outNodes[i].x = padUse;
          if (outNodes[i].x > W - padUse) outNodes[i].x = W - padUse;
          if (outNodes[i].y < padUse) outNodes[i].y = padUse;
          if (outNodes[i].y > H - padUse) outNodes[i].y = H - padUse;
        }
      }
    }
    var positions = {}, outEdges = [];
    for (i = 0; i < nCount; i++) {
      if (!isFinite(outNodes[i].x)) outNodes[i].x = cx;
      if (!isFinite(outNodes[i].y)) outNodes[i].y = cy;
      outNodes[i].x = Math.round(outNodes[i].x * 100) / 100;
      outNodes[i].y = Math.round(outNodes[i].y * 100) / 100;
      outNodes[i].radius = Math.round(outNodes[i].radius * 100) / 100;
      positions[outNodes[i].id] = { x: outNodes[i].x, y: outNodes[i].y, radius: outNodes[i].radius, degree: outNodes[i].degree };
    }
    for (k = 0; k < validEdges.length; k++) {
      ve = validEdges[k];
      var pa = positions[ve.from], pb = positions[ve.to];
      outEdges.push({
        from: ve.from, to: ve.to, relation: ve.relation, detail: ve.detail, weight: ve.weight,
        index: k, source_index: ve.source_index, x1: pa.x, y1: pa.y, x2: pb.x, y2: pb.y
      });
    }
    return { width: W, height: H, nodes: outNodes, edges: outEdges, positions: positions, degree: deg, dangling_edges: dangling, iterations: iterations };
  }

  /* 路径高亮集合：返回去重节点序列 + 命中边索引（相邻步允许正反向匹配） */
  function pathHighlight(steps, edges) {
    var nodes = [], seenN = {}, edgeIndices = [], seenE = {};
    var ss = isArr(steps) ? steps : [];
    var i;
    for (i = 0; i < ss.length; i++) {
      var s = trim(ss[i]);
      if (!s || seenN[s]) continue;
      seenN[s] = true;
      nodes.push(s);
    }
    var es = isArr(edges) ? edges : [];
    for (i = 0; i + 1 < ss.length; i++) {
      var a = trim(ss[i]), b = trim(ss[i + 1]);
      if (!a || !b) continue;
      for (var j = 0; j < es.length; j++) {
        var e = es[j];
        if (!e) continue;
        if ((e.from === a && e.to === b) || (e.from === b && e.to === a)) {
          if (!seenE[j]) { seenE[j] = true; edgeIndices.push(j); }
        }
      }
    }
    return { nodes: nodes, edgeIndices: edgeIndices };
  }

  /* 可追溯高亮集合：kind ∈ node|edge|cluster|central|path|anomaly|citation
   * node 参数：node 传 node id 字符串，edge 传边索引，其余传条目索引。
   * 返回 {selKey, kind, index, title, rows:[{k,v}], note, nodes:{id:true}, edges:{edgeKey:true}} */
  function computeHighlight(model, kind, arg) {
    if (!model) return null;
    var nodesSet = {}, edgesSet = {};
    var title = '', rows = [], note = '';
    var selKey = kind + ':' + arg;
    var i, j, e, n;
    function addNode(id) { if (id != null && model.nodeMap[id]) nodesSet[id] = true; }
    function addAllEdgesInside() {
      for (i = 0; i < model.edges.length; i++) {
        e = model.edges[i];
        if (nodesSet[e.from] && nodesSet[e.to]) edgesSet[edgeKey(e.from, e.to)] = true;
      }
    }
    function addIncident(id) {
      addNode(id);
      for (i = 0; i < model.edges.length; i++) {
        e = model.edges[i];
        if (e.from === id || e.to === id) {
          edgesSet[edgeKey(e.from, e.to)] = true;
          addNode(e.from); addNode(e.to);
        }
      }
    }
    function nodeById(id) { return model.nodeById[id] || null; }
    function labelOf(id) { var x = nodeById(id); return x ? x.label : id; }

    if (kind === 'node') {
      var id = str(arg);
      n = nodeById(id);
      if (!n) {
        return {
          selKey: 'node:' + id, kind: kind, index: id, title: id,
          rows: [{ k: '节点', v: '该节点不在节点预览中（可能因节点超过 50 条被预览截断）' }],
          note: '', nodes: {}, edges: {}
        };
      }
      addIncident(id);
      title = n.label || n.id;
      rows.push({ k: '类型', v: typeLabel(nodeKind(n)) + '（' + (n.type || 'other') + '）' });
      rows.push({ k: 'ID', v: n.id });
      if (n.detail) rows.push({ k: '详情', v: n.detail });
      rows.push({ k: '关联度', v: '度数 ' + (model.degree[id] || 0) });
    } else if (kind === 'edge') {
      var ei = Number(arg);
      ei = isFinite(ei) ? Math.floor(ei) : -1;
      e = model.edges[ei];
      if (!e) return null;
      addNode(e.from); addNode(e.to);
      edgesSet[edgeKey(e.from, e.to)] = true;
      title = labelOf(e.from) + ' —[' + e.relation + ']→ ' + labelOf(e.to);
      rows.push({ k: '关系', v: e.relation });
      rows.push({ k: '起点', v: labelOf(e.from) + '（' + e.from + '）' });
      rows.push({ k: '终点', v: labelOf(e.to) + '（' + e.to + '）' });
      if (e.detail) rows.push({ k: '详情', v: e.detail });
      rows.push({ k: '权重', v: str(e.weight) });
      selKey = 'edge:' + ei;
    } else if (kind === 'cluster') {
      var c = model.clusters[arg];
      if (!c) return null;
      for (i = 0; i < c.members.length; i++) addNode(c.members[i]);
      addAllEdgesInside();
      title = c.name || '聚类';
      rows.push({ k: '置信度', v: confLabel(c.confidence) });
      rows.push({ k: '成员', v: c.members.join('、') || '（无）' });
      if (c.evidence) rows.push({ k: '依据', v: c.evidence });
    } else if (kind === 'central') {
      var ce = model.central_nodes[arg];
      if (!ce) return null;
      n = nodeById(ce.id);
      addIncident(ce.id);
      title = n ? (n.label || n.id) : ce.id;
      rows.push({ k: '类型', v: '中心节点' + (n ? '（' + typeLabel(nodeKind(n)) + '）' : '') });
      rows.push({ k: 'ID', v: ce.id });
      if (ce.reason) rows.push({ k: '中心性依据', v: ce.reason });
      rows.push({ k: '关联度', v: '度数 ' + (model.degree[ce.id] || 0) });
    } else if (kind === 'path') {
      var p = model.paths[arg];
      if (!p) return null;
      for (i = 0; i < p.steps.length; i++) addNode(p.steps[i]);
      var ph = pathHighlight(p.steps, model.edges);
      for (i = 0; i < ph.edgeIndices.length; i++) {
        e = model.edges[ph.edgeIndices[i]];
        if (e) edgesSet[edgeKey(e.from, e.to)] = true;
      }
      title = '关键路径 ' + (arg + 1);
      rows.push({ k: '路径', v: p.steps.join(' → ') });
      if (p.relation_chain) rows.push({ k: '关系链', v: p.relation_chain });
      if (p.significance) rows.push({ k: '意义', v: p.significance });
      if (!ph.edgeIndices.length && p.steps.length > 1) note = '相邻步骤之间未找到对应候选边（可能因边超过 80 条被预览截断）。';
    } else if (kind === 'anomaly') {
      var a = model.anomalies[arg];
      if (!a) return null;
      var epairs = [];
      for (i = 0; i < a.nodes.length; i++) addNode(a.nodes[i]);
      for (i = 0; i < a.edges.length; i++) {
        addNode(a.edges[i].from); addNode(a.edges[i].to);
        epairs.push(a.edges[i].from + ' → ' + a.edges[i].to);
      }
      addAllEdgesInside();
      title = '异常闭环 ' + (arg + 1);
      rows.push({ k: '风险', v: riskLabel(a.risk) });
      rows.push({ k: '描述', v: a.description });
      rows.push({ k: '涉及节点', v: a.nodes.join('、') || '（无）' });
      if (epairs.length) rows.push({ k: '涉及边', v: epairs.join('；') });
      if (a.suggestion) rows.push({ k: '核查建议', v: a.suggestion });
    } else if (kind === 'citation') {
      var ct = model.citations[arg];
      if (!ct) return null;
      var refId = str(ct.ref_id);
      var nid = '';
      if (refId.indexOf('node:') === 0) {
        var rest = refId.slice(5);
        if (model.nodeMap[rest]) nid = rest;
      }
      if (!nid && model.nodeMap[refId]) nid = refId;
      title = ct.title || refId;
      rows.push({ k: '类型', v: typeLabel(ct.type) });
      rows.push({ k: '引用', v: refId });
      if (ct.snippet) rows.push({ k: '摘要', v: ct.snippet });
      if (nid) {
        addIncident(nid);
        rows.push({ k: '图谱节点', v: nid });
      } else {
        note = '引用节点不在节点预览中（可能因节点超过 50 条被截断），无法在图上高亮。';
      }
    } else {
      return null;
    }
    return { selKey: selKey, kind: kind, index: arg, title: title, rows: rows, note: note, nodes: nodesSet, edges: edgesSet };
  }

  /* 筛选：types 为 null/undefined 表示全部；数组表示白名单；对象 map 表示 types[kind]===true 才显示；
   * query 对 label/id/detail 做大小写不敏感包含匹配；边仅在两端节点均可见时保留 */
  function filterModel(model, opts) {
    opts = opts || {};
    var types = opts.types;
    var q = trim(opts.query).toLowerCase();
    var nodes = [], vis = {}, hiddenNodes = 0;
    var i;
    for (i = 0; i < model.nodes.length; i++) {
      var n = model.nodes[i];
      var k = nodeKind(n);
      var okType = true;
      if (types != null) {
        if (isArr(types)) okType = types.indexOf(k) >= 0;
        else if (typeof types === 'object') okType = types[k] === true;
      }
      var okQ = true;
      if (q) {
        var hay = (str(n.label) + '\n' + str(n.id) + '\n' + str(n.detail)).toLowerCase();
        okQ = hay.indexOf(q) >= 0;
      }
      if (okType && okQ) { nodes.push(n); vis[n.id] = true; } else hiddenNodes++;
    }
    var edges = [], hiddenEdges = 0;
    for (i = 0; i < model.edges.length; i++) {
      var e = model.edges[i];
      if (vis[e.from] && vis[e.to]) edges.push(e); else hiddenEdges++;
    }
    return { nodes: nodes, edges: edges, hidden_nodes: hiddenNodes, hidden_edges: hiddenEdges };
  }

  function countKeys(o) {
    var c = 0;
    if (o) for (var k in o) { if (o.hasOwnProperty(k)) c++; }
    return c;
  }

  /* ================= Markdown ================= */
  function buildMarkdown(data) {
    var d = normalizeResult(data);
    if (!d.ok) return '';
    var lines = [];
    var i, k;
    lines.push('# 案情知识图谱');
    lines.push('');
    lines.push('- 案件：' + (d.case_id || '（手动/未标注）'));
    lines.push('- 图谱规模：' + d.node_count + ' 个节点 / ' + d.edge_count + ' 条边（候选 ' + d.candidate_count + '；预览 ' +
      d.nodes_preview.length + ' 节点 / ' + d.edges_preview.length + ' 边；' + (d.manual_mode ? '手动模式' : '案件库 + 手动') + '）');
    lines.push('- AI 增强：' + (d.ai_enhanced ? '是' : '否') + (d.ai_error ? '（' + d.ai_error + '）' : ''));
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
    lines.push('## 节点预览（' + d.nodes_preview.length + ' / 共 ' + d.node_count + '）');
    if (!d.nodes_preview.length) lines.push('- （无）');
    for (i = 0; i < d.nodes_preview.length; i++) {
      var n = d.nodes_preview[i];
      lines.push('- [' + n.type + '] ' + n.label + '（' + n.id + '）' + (n.detail ? '：' + n.detail : ''));
    }
    lines.push('');
    lines.push('## 边预览（' + d.edges_preview.length + ' / 共 ' + d.edge_count + '）');
    if (!d.edges_preview.length) lines.push('- （无）');
    for (i = 0; i < d.edges_preview.length; i++) {
      var e = d.edges_preview[i];
      lines.push('- ' + e.from + ' —[' + e.relation + ']→ ' + e.to + '（权重 ' + e.weight + '）' + (e.detail ? '：' + e.detail : ''));
    }
    lines.push('');
    lines.push('> ' + REVIEW_LINE + '；聚类、中心节点、路径、异常均为模型推断，不替代核查，不构成定罪/量刑结论。');
    lines.push('');
    return lines.join('\n');
  }

  function safePart(caseId) {
    var s = str(caseId || 'manual').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'manual';
    if (s.length > 40) s = s.slice(0, 40);
    return s;
  }
  function timeStamp() {
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) + '_' + pad(d.getHours()) + pad(d.getMinutes());
  }
  function safeFileName(caseId, ext) {
    var e = str(ext || 'md').replace(/^\.+/, '') || 'md';
    return '知识图谱_' + safePart(caseId) + '_' + timeStamp() + '.' + e;
  }

  /* ================= DOM 辅助 ================= */
  function setCls(node, cls) {
    if (!node) return;
    if (typeof node.setAttribute === 'function') node.setAttribute('class', cls);
    else node.className = cls;
  }
  function getCls(node) {
    if (!node) return '';
    if (typeof node.getAttribute === 'function') return node.getAttribute('class') || '';
    return typeof node.className === 'string' ? node.className : '';
  }
  function addClass(node, c) {
    if (!node) return;
    var cur = getCls(node);
    var parts = cur ? cur.split(/\s+/) : [];
    if (parts.indexOf(c) < 0) { parts.push(c); setCls(node, parts.join(' ')); }
  }
  function removeClass(node, c) {
    if (!node) return;
    var cur = getCls(node);
    if (!cur) return;
    var parts = cur.split(/\s+/), out = [];
    for (var i = 0; i < parts.length; i++) { if (parts[i] && parts[i] !== c) out.push(parts[i]); }
    setCls(node, out.join(' '));
  }
  function hasClass(node, c) {
    var cur = getCls(node);
    return (' ' + cur + ' ').indexOf(' ' + c + ' ') >= 0;
  }
  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) setCls(e, cls);
    if (text != null) e.textContent = String(text);
    return e;
  }
  function sEl(tag, cls, attrs, text) {
    var e = document.createElementNS(SVGNS, tag);
    if (cls) e.setAttribute('class', cls);
    if (attrs) { for (var k in attrs) { if (attrs.hasOwnProperty(k)) e.setAttribute(k, String(attrs[k])); } }
    if (text != null) e.textContent = String(text);
    return e;
  }
  function clear(n) { while (n && n.firstChild) n.removeChild(n.firstChild); }
  function findRoot(box) {
    if (!box) return null;
    if (typeof box.querySelector === 'function') {
      try { var q = box.querySelector('.gv-root'); if (q) return q; } catch (e) {}
    }
    var ch = box.children || [];
    for (var i = 0; i < ch.length; i++) { if (hasClass(ch[i], 'gv-root')) return ch[i]; }
    return null;
  }

  /* ================= 网络 ================= */
  function parseHttp(status, okHttp, txt) {
    var o = null;
    try { o = txt ? JSON.parse(txt) : null; } catch (e) { o = null; }
    if (!okHttp) {
      var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
      return { ok: false, tool: 'graph_reason', code: 'HTTP_' + status, message: 'HTTP ' + status + '：' + msg };
    }
    if (!o || typeof o !== 'object') {
      return { ok: false, tool: 'graph_reason', code: 'BAD_RESPONSE', message: '后端返回不是合法 JSON：' + clip(txt, 200) };
    }
    return normalizeResult(o);
  }

  /* 发起 POST /graph/reason；不 reject，错误转 ok:false 规范化对象 */
  function requestGraph(payload) {
    return new Promise(function (resolve) {
      var bodyObj = payload && typeof payload === 'object' ? payload : {};
      var url = String(apiBase()).replace(/\/+$/, '') + '/graph/reason';
      var body;
      try { body = JSON.stringify(bodyObj); }
      catch (e0) {
        resolve({ ok: false, tool: 'graph_reason', code: 'BAD_REQUEST', message: '请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)) });
        return;
      }
      if (typeof fetch === 'function') {
        fetch(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: body })
          .then(function (res) {
            return res.text().then(function (txt) {
              var okHttp = (res.ok === true) || (res.status >= 200 && res.status < 300);
              resolve(parseHttp(res.status, okHttp, txt));
            });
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
            resolve(parseHttp(xhr.status, xhr.status >= 200 && xhr.status < 300, xhr.responseText || ''));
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

  /* ================= 复制 / 导出 ================= */
  function fallbackCopy(text) {
    try {
      var ta = document.createElement('textarea');
      ta.value = text;
      ta.setAttribute('style', 'position:fixed;left:-9999px');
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
  function downloadBlob(filename, blob) {
    try {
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
  function downloadText(filename, text, mime) {
    try { return downloadBlob(filename, new Blob([text], { type: mime })); }
    catch (e) { return false; }
  }

  /* ================= 样式（全部 gv- 前缀，只注入一次） ================= */
  var SVG_RULES = [
    '.gv-svg{display:block;width:100%;height:auto;background:#f8fafc;border:1px solid rgba(15,23,42,.08);border-radius:10px;touch-action:none;user-select:none}',
    '.gv-bg{fill:transparent;cursor:grab}',
    '.gv-node{cursor:pointer}',
    '.gv-node .gv-node-dot{stroke:#ffffff;stroke-width:1.5}',
    '.gv-node .gv-node-label{font-size:10px;fill:#334155;font-family:inherit;pointer-events:none;text-anchor:middle;paint-order:stroke;stroke:#f8fafc;stroke-width:2.5px}',
    '.gv-node.gv-central .gv-node-ring{fill:none;stroke:#f59e0b;stroke-width:1.6px;stroke-dasharray:4 3}',
    '.gv-node .gv-node-star{font-size:12px;fill:#d97706;pointer-events:none;text-anchor:middle}',
    '.gv-node.gv-dim{opacity:.18}',
    '.gv-node.gv-hl .gv-node-dot{stroke:#f59e0b;stroke-width:2.5px}',
    '.gv-edge-group{cursor:pointer}',
    '.gv-edge-group.gv-dim{opacity:.1}',
    '.gv-edge-group .gv-edge{stroke:#94a3b8;stroke-linecap:round}',
    '.gv-edge-group.gv-hl .gv-edge{stroke:#f59e0b}',
    '.gv-edge-group.gv-hl .gv-edge-label{opacity:1;fill:#b45309}',
    '.gv-edge-hit{stroke:transparent;fill:none;pointer-events:stroke}',
    '.gv-edge-label{font-size:9px;fill:#64748b;text-anchor:middle;pointer-events:none;opacity:0;font-family:inherit;stroke:#f8fafc;stroke-width:2.5px;paint-order:stroke}',
    '.gv-edges-sparse .gv-edge-group .gv-edge-label{opacity:1}',
    '.gv-edge-group:hover .gv-edge-label{opacity:1}',
    '.gv-edge-group:hover .gv-edge{stroke:#475569}'
  ].join('\n');

  var CSS_TEXT = [
    '.gv-root{margin:6px 0 4px;border:1px solid rgba(20,184,166,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(244,252,250,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
    '.gv-root *{box-sizing:border-box}',
    '.gv-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
    '.gv-title{font-size:14px;font-weight:700}',
    '.gv-sub{font-size:10.5px;color:#6b7b86}',
    '.gv-head .gv-btn{margin-left:auto}',
    '.gv-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
    '.gv-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
    '.gv-btn:hover{border-color:rgba(20,184,166,.6);color:#0f766e;background:rgba(20,184,166,.06)}',
    '.gv-btn:disabled{opacity:.55;cursor:not-allowed}',
    '.gv-btn.gv-primary{background:linear-gradient(120deg,#0d9488,#14b8a6);border-color:transparent;color:#fff;font-weight:700}',
    '.gv-btn.mini{height:26px;font-size:11px;padding:0 9px}',
    '.gv-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
    '.gv-status.gv-err{color:#a32857}.gv-status.gv-ok{color:#1e7d4f}',
    '.gv-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
    '.gv-review{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:5px 8px;word-break:break-word}',
    '.gv-result{display:flex;flex-direction:column;gap:9px}',
    '.gv-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
    '.gv-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
    '.gv-badge-info{background:rgba(20,184,166,.12);border-color:rgba(20,184,166,.4);color:#0f766e}',
    '.gv-badge-ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
    '.gv-badge-warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
    '.gv-badge-err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
    '.gv-badge-muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
    '.gv-summary{font-size:11.5px;color:#0f766e;background:rgba(20,184,166,.08);border:1px solid rgba(20,184,166,.24);border-radius:8px;padding:5px 8px;word-break:break-word}',
    '.gv-hint{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px;word-break:break-word}',
    '.gv-toolbar{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
    '.gv-tip{font-size:10.5px;color:#4a5670}',
    '.gv-main{display:flex;gap:10px;align-items:flex-start;flex-wrap:wrap}',
    '.gv-graph-pane{flex:1 1 420px;min-width:300px;display:flex;flex-direction:column;gap:6px}',
    '.gv-controls{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
    '.gv-search{height:28px;flex:1 1 160px;min-width:120px;border:1px solid rgba(23,38,74,.16);border-radius:8px;background:#fff;color:#1b2436;font-size:11px;padding:0 8px;outline:none}',
    '.gv-search:focus{border-color:rgba(20,184,166,.7);box-shadow:0 0 0 2px rgba(20,184,166,.12)}',
    '.gv-type-chips{display:flex;gap:4px;flex-wrap:wrap}',
    '.gv-type-chip{height:24px;font-size:10px;padding:0 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;display:inline-flex;align-items:center;gap:4px}',
    '.gv-type-chip.gv-off{opacity:.4;background:rgba(148,163,184,.12)}',
    '.gv-type-dot{display:inline-block;width:8px;height:8px;border-radius:50%}',
    '.gv-zoom{display:flex;gap:4px;margin-left:auto}',
    '.gv-count{font-size:10px;color:#6b7b86}',
    '.gv-canvas{position:relative}',
    '.gv-detail{border:1px solid rgba(23,38,74,.08);border-left:3px solid #14b8a6;border-radius:8px;background:#fbfffe;padding:6px 8px;display:flex;flex-direction:column;gap:3px;min-height:44px}',
    '.gv-detail-empty{font-size:10.5px;color:#8b96ab}',
    '.gv-detail-title{font-size:12px;font-weight:700;word-break:break-word}',
    '.gv-detail-note{font-size:10.5px;color:#8a6415;word-break:break-word}',
    '.gv-detail-row{display:flex;gap:6px;font-size:11px;word-break:break-word}',
    '.gv-detail-k{flex:0 0 64px;color:#6b7b86}',
    '.gv-detail-v{flex:1 1 auto;color:#1b2436;word-break:break-word}',
    '.gv-detail-meta{font-size:9.5px;color:#6b7b86}',
    '.gv-side{flex:0 1 300px;min-width:240px;display:flex;flex-direction:column;gap:8px;max-height:640px;overflow:auto}',
    '.gv-sec{display:flex;flex-direction:column;gap:5px}',
    '.gv-sec-h{font-size:11px;font-weight:700;color:#44506a}',
    '.gv-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #14b8a6;border-radius:8px;background:#fbfffe;padding:6px 8px;display:flex;flex-direction:column;gap:4px}',
    '.gv-card.gv-clickable{cursor:pointer}',
    '.gv-card.gv-clickable:hover{border-color:rgba(20,184,166,.5);background:rgba(20,184,166,.05)}',
    '.gv-card.gv-active,.gv-cit.gv-active,.gv-lit.gv-active{border-color:#f59e0b;background:#fffbf0;box-shadow:0 0 0 1px rgba(245,158,11,.35)}',
    '.gv-card.gv-anom{border-left-color:#ef4444;background:#fffafa}',
    '.gv-card-top{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
    '.gv-card-title{font-size:12px;font-weight:700;word-break:break-word}',
    '.gv-card-text{font-size:11.5px;word-break:break-word}',
    '.gv-chips{display:flex;gap:4px;flex-wrap:wrap}',
    '.gv-chip{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(20,184,166,.08);border:1px solid rgba(20,184,166,.24);color:#0f766e;word-break:break-all}',
    '.gv-arrow{font-size:10px;color:#8b96ab;align-self:center}',
    '.gv-cits{display:flex;flex-direction:column;gap:5px}',
    '.gv-cit{border:1px solid rgba(23,38,74,.08);border-left:3px solid #0d9488;border-radius:8px;background:#fbfffe;padding:6px 8px;display:flex;flex-direction:column;gap:3px;cursor:pointer}',
    '.gv-cit:hover{border-color:rgba(20,184,166,.5)}',
    '.gv-cit-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
    '.gv-cit-title{font-size:11.5px;font-weight:700;word-break:break-word}',
    '.gv-cit-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
    '.gv-cit-snip{font-size:10.5px;color:#51607a;word-break:break-word}',
    '.gv-lit{border:1px solid rgba(23,38,74,.08);border-left:3px solid #14b8a6;border-radius:8px;background:#fbfffe;padding:5px 8px;font-size:11.5px;cursor:pointer;display:flex;flex-direction:column;gap:2px}',
    '.gv-lit:hover{border-color:rgba(20,184,166,.5);background:rgba(20,184,166,.04)}',
    '.gv-err{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
    '.gv-loading{font-size:11px;color:#0f766e}',
    SVG_RULES,
    '@media(max-width:760px){.gv-root{padding:10px}.gv-side{flex:1 1 100%;max-height:none}}'
  ].join('\n');

  function injectStyle() {
    if (injected) return false;
    if (typeof document === 'undefined') return false;
    try {
      if (typeof document.getElementById === 'function' && document.getElementById(STYLE_ID)) { injected = true; return false; }
    } catch (e0) {}
    var s = document.createElement('style');
    s.setAttribute('id', STYLE_ID);
    s.id = STYLE_ID;
    s.textContent = CSS_TEXT;
    var head = document.head || document.documentElement;
    if (head && typeof head.appendChild === 'function') head.appendChild(s);
    injected = true;
    return true;
  }

  /* ================= 渲染：图谱面板 ================= */
  function buildGraphPane(model, data) {
    var W = 900, H = 560;
    var pane = el('div', 'gv-graph-pane');
    var detailBox = el('div', 'gv-detail');
    var state = { hl: null, selKey: '', tx: 0, ty: 0, scale: 1 };
    var nodeItems = [], edgeItems = [], sideRegistry = [];
    var svg = null, bg = null, viewport = null, countEl = null, search = null;
    var visibleTypes = {};
    var canvas = el('div', 'gv-canvas');

    function resetDetail() {
      clear(detailBox);
      detailBox.appendChild(el('div', 'gv-detail-empty', '点击节点或连线查看详情；点击右侧「聚类 / 中心节点 / 路径 / 异常 / 引用」条目可高亮对应节点与边。'));
    }
    function showDetail(hl) {
      clear(detailBox);
      detailBox.appendChild(el('div', 'gv-detail-title', hl.title));
      if (hl.note) detailBox.appendChild(el('div', 'gv-detail-note', hl.note));
      var rows = hl.rows || [];
      for (var i = 0; i < rows.length; i++) {
        var row = el('div', 'gv-detail-row');
        row.appendChild(el('span', 'gv-detail-k', rows[i].k));
        row.appendChild(el('span', 'gv-detail-v', rows[i].v));
        detailBox.appendChild(row);
      }
      detailBox.appendChild(el('div', 'gv-detail-meta', '高亮节点 ' + countKeys(hl.nodes) + ' 个 / 高亮边 ' + countKeys(hl.edges) + ' 条'));
    }
    function applyHighlight(hl) {
      state.hl = hl;
      state.selKey = hl ? hl.selKey : '';
      var i, it;
      for (i = 0; i < nodeItems.length; i++) {
        it = nodeItems[i];
        var inN = !!(hl && hl.nodes[it.node.id]);
        var clsN = it.baseCls + (hl ? (inN ? ' gv-hl' : ' gv-dim') : '');
        it.g.setAttribute('class', clsN);
      }
      for (i = 0; i < edgeItems.length; i++) {
        it = edgeItems[i];
        var inE = !!(hl && hl.edges[edgeKey(it.edge.from, it.edge.to)]);
        var clsE = it.baseCls + (hl ? (inE ? ' gv-hl' : ' gv-dim') : '');
        it.g.setAttribute('class', clsE);
      }
      for (i = 0; i < sideRegistry.length; i++) {
        var reg = sideRegistry[i];
        var act = !!(hl && hl.selKey === reg.key);
        reg.el.setAttribute('class', reg.baseCls + (act ? ' gv-active' : ''));
      }
      if (hl) showDetail(hl); else resetDetail();
    }
    function parseKey(key) {
      key = str(key);
      var p = key.indexOf(':');
      if (p < 0) return null;
      return { kind: key.slice(0, p), rest: key.slice(p + 1) };
    }
    function toggleKey(key) {
      if (!key) return;
      if (state.selKey === key) { applyHighlight(null); return; }
      var pk = parseKey(key);
      if (!pk) return;
      var hl = null;
      if (pk.kind === 'node') hl = computeHighlight(model, 'node', pk.rest);
      else if (pk.kind === 'edge') hl = computeHighlight(model, 'edge', parseInt(pk.rest, 10));
      else if (pk.kind === 'cluster' || pk.kind === 'central' || pk.kind === 'path' || pk.kind === 'anomaly' || pk.kind === 'citation') {
        hl = computeHighlight(model, pk.kind, parseInt(pk.rest, 10));
      }
      if (hl) applyHighlight(hl);
    }

    if (model.nodes.length) {
      var lay = layout(model.nodes, model.edges, W, H);
      var centralMap = {};
      for (var ci = 0; ci < data.central_nodes.length; ci++) centralMap[data.central_nodes[ci].id] = true;
      var kindCounts = {};
      for (var ki = 0; ki < model.nodes.length; ki++) {
        var kd = nodeKind(model.nodes[ki]);
        kindCounts[kd] = (kindCounts[kd] || 0) + 1;
        visibleTypes[kd] = true;
      }
      var kinds = [];
      for (var ti = 0; ti < TYPE_ORDER.length; ti++) { if (kindCounts[TYPE_ORDER[ti]]) kinds.push(TYPE_ORDER[ti]); }

      /* 控件：搜索 + type 筛选 + 缩放 */
      var controls = el('div', 'gv-controls');
      search = document.createElement('input');
      search.setAttribute('type', 'text');
      search.setAttribute('class', 'gv-search');
      search.setAttribute('placeholder', '搜索节点（label / id / detail）');
      search.value = '';
      controls.appendChild(search);
      var chips = el('div', 'gv-type-chips');
      for (var cg = 0; cg < kinds.length; cg++) {
        (function (kind) {
          var chip = el('button', 'gv-type-chip');
          chip.setAttribute('type', 'button');
          var dot = el('span', 'gv-type-dot');
          dot.setAttribute('style', 'background:' + typeColor(kind));
          chip.appendChild(dot);
          chip.appendChild(el('span', 'gv-type-name', typeLabel(kind) + ' ' + kindCounts[kind]));
          chip.onclick = function () {
            visibleTypes[kind] = !visibleTypes[kind];
            if (visibleTypes[kind]) removeClass(chip, 'gv-off'); else addClass(chip, 'gv-off');
            applyFilter();
          };
          chips.appendChild(chip);
        })(kinds[cg]);
      }
      controls.appendChild(chips);
      var zoomWrap = el('div', 'gv-zoom');
      var btnIn = el('button', 'gv-btn mini', '＋'); btnIn.setAttribute('type', 'button');
      var btnOut = el('button', 'gv-btn mini', '－'); btnOut.setAttribute('type', 'button');
      var btnReset = el('button', 'gv-btn mini', '重置'); btnReset.setAttribute('type', 'button');
      zoomWrap.appendChild(btnIn); zoomWrap.appendChild(btnOut); zoomWrap.appendChild(btnReset);
      controls.appendChild(zoomWrap);
      pane.appendChild(controls);
      countEl = el('div', 'gv-count', '');
      pane.appendChild(countEl);

      /* SVG */
      svg = document.createElementNS(SVGNS, 'svg');
      svg.setAttribute('class', 'gv-svg');
      svg.setAttribute('viewBox', '0 0 ' + W + ' ' + H);
      svg.setAttribute('preserveAspectRatio', 'xMidYMid meet');
      svg.setAttribute('xmlns', SVGNS);
      var svgStyle = document.createElementNS(SVGNS, 'style');
      svgStyle.textContent = SVG_RULES;
      svg.appendChild(svgStyle);
      renderSeq++;
      var markerId = 'gv-arrow-' + renderSeq;
      var defs = document.createElementNS(SVGNS, 'defs');
      var marker = sEl('marker', '', {
        id: markerId, viewBox: '0 0 10 10', refX: '9', refY: '5',
        markerWidth: '6', markerHeight: '6', orient: 'auto-start-reverse'
      });
      marker.appendChild(sEl('path', '', { d: 'M0,0 L10,5 L0,10 z', fill: 'context-stroke' }));
      defs.appendChild(marker);
      svg.appendChild(defs);
      bg = sEl('rect', 'gv-bg', { x: 0, y: 0, width: W, height: H });
      svg.appendChild(bg);
      viewport = sEl('g', 'gv-viewport', {});
      svg.appendChild(viewport);
      var edgesLayer = sEl('g', model.edges.length <= 20 ? 'gv-edges gv-edges-sparse' : 'gv-edges', {});
      viewport.appendChild(edgesLayer);
      var nodesLayer = sEl('g', 'gv-nodes', {});
      viewport.appendChild(nodesLayer);

      function labelOf(id) { var nd = model.nodeById[id]; return nd ? nd.label : id; }

      for (var ei = 0; ei < lay.edges.length; ei++) {
        (function (geo) {
          var e = model.edges[geo.index];
          if (!e) return;
          var g = sEl('g', 'gv-edge-group', { 'data-edge-index': e.index, 'data-from': e.from, 'data-to': e.to });
          var tt = sEl('title', '', {}, labelOf(e.from) + ' —[' + e.relation + ']→ ' + labelOf(e.to) + (e.detail ? '：' + e.detail : ''));
          g.appendChild(tt);
          var lw = 1 + Math.min(3.5, (e.weight || 1) * 0.7);
          g.appendChild(sEl('line', 'gv-edge', {
            x1: fmt(geo.x1), y1: fmt(geo.y1), x2: fmt(geo.x2), y2: fmt(geo.y2),
            'stroke-width': fmt(lw), 'marker-end': 'url(#' + markerId + ')'
          }));
          g.appendChild(sEl('text', 'gv-edge-label', { x: fmt((geo.x1 + geo.x2) / 2), y: fmt((geo.y1 + geo.y2) / 2 - 3) }, clip(e.relation || '关联', 8)));
          g.appendChild(sEl('line', 'gv-edge-hit', {
            x1: fmt(geo.x1), y1: fmt(geo.y1), x2: fmt(geo.x2), y2: fmt(geo.y2), 'stroke-width': '12'
          }));
          g.onclick = function (ev) {
            if (ev && ev.stopPropagation) ev.stopPropagation();
            toggleKey('edge:' + e.index);
          };
          edgesLayer.appendChild(g);
          edgeItems.push({ edge: e, geo: geo, g: g, baseCls: 'gv-edge-group' });
        })(lay.edges[ei]);
      }

      for (var ni = 0; ni < lay.nodes.length; ni++) {
        (function (geo) {
          var nd = model.nodeById[geo.id];
          if (!nd) return;
          var kind = nodeKind(nd);
          var isCentral = !!centralMap[geo.id];
          var r = geo.radius + (isCentral ? 2 : 0);
          var baseCls = 'gv-node' + (isCentral ? ' gv-central' : '');
          var g = sEl('g', baseCls, { 'data-id': geo.id, 'data-kind': kind });
          g.appendChild(sEl('title', '', {}, nd.label + '\n类型：' + typeLabel(kind) + '\nID：' + nd.id + (nd.detail ? '\n' + nd.detail : '')));
          if (isCentral) g.appendChild(sEl('circle', 'gv-node-ring', { cx: fmt(geo.x), cy: fmt(geo.y), r: fmt(r + 5) }));
          g.appendChild(sEl('circle', 'gv-node-dot', {
            cx: fmt(geo.x), cy: fmt(geo.y), r: fmt(r), fill: typeColor(kind), 'fill-opacity': '0.92'
          }));
          if (isCentral) g.appendChild(sEl('text', 'gv-node-star', { x: fmt(geo.x), y: fmt(geo.y - r - 8) }, '★'));
          g.appendChild(sEl('text', 'gv-node-label', { x: fmt(geo.x), y: fmt(geo.y + r + 13) }, clip(nd.label, 9)));
          g.onclick = function (ev) {
            if (ev && ev.stopPropagation) ev.stopPropagation();
            toggleKey('node:' + nd.id);
          };
          nodesLayer.appendChild(g);
          nodeItems.push({ node: nd, geo: geo, g: g, baseCls: baseCls });
        })(lay.nodes[ni]);
      }

      function applyView() {
        if (!viewport) return;
        viewport.setAttribute('transform', 'translate(' + fmt(state.tx) + ',' + fmt(state.ty) + ') scale(' + fmt(state.scale) + ')');
      }
      function zoomAt(px, py, factor) {
        var ns = state.scale * factor;
        if (ns < 0.35) ns = 0.35;
        if (ns > 4) ns = 4;
        var f = ns / state.scale;
        state.tx = px - (px - state.tx) * f;
        state.ty = py - (py - state.ty) * f;
        state.scale = ns;
        applyView();
      }
      btnIn.onclick = function () { zoomAt(W / 2, H / 2, 1.25); };
      btnOut.onclick = function () { zoomAt(W / 2, H / 2, 0.8); };
      btnReset.onclick = function () { state.tx = 0; state.ty = 0; state.scale = 1; applyView(); };

      /* 平移 + 滚轮缩放（仅背景起拖；节点/边点击不触发） */
      var dragging = false, moved = false, lastX = 0, lastY = 0;
      function svgRect() {
        if (svg && typeof svg.getBoundingClientRect === 'function') {
          var r = svg.getBoundingClientRect();
          if (r && r.width > 0 && r.height > 0) return r;
        }
        return { left: 0, top: 0, width: W, height: H };
      }
      if (svg && typeof svg.addEventListener === 'function') {
        svg.addEventListener('mousedown', function (ev) {
          if (ev.button && ev.button !== 0) return;
          if (ev.target !== svg && ev.target !== bg) return;
          dragging = true; moved = false;
          lastX = ev.clientX; lastY = ev.clientY;
          if (ev.preventDefault) ev.preventDefault();
        });
        svg.addEventListener('mousemove', function (ev) {
          if (!dragging) return;
          var rect = svgRect();
          var kx = W / (rect.width || W), ky = H / (rect.height || H);
          var dx = ev.clientX - lastX, dy = ev.clientY - lastY;
          if (Math.abs(dx) + Math.abs(dy) > 1.5) moved = true;
          state.tx += dx * kx;
          state.ty += dy * ky;
          lastX = ev.clientX; lastY = ev.clientY;
          applyView();
          if (ev.preventDefault) ev.preventDefault();
        });
        function endDrag() { dragging = false; }
        svg.addEventListener('mouseup', endDrag);
        svg.addEventListener('mouseleave', endDrag);
        svg.addEventListener('wheel', function (ev) {
          if (ev.preventDefault) ev.preventDefault();
          var rect = svgRect();
          var px = (ev.clientX - rect.left) * (W / (rect.width || W));
          var py = (ev.clientY - rect.top) * (H / (rect.height || H));
          zoomAt(px, py, ev.deltaY < 0 ? 1.15 : (1 / 1.15));
        }, { passive: false });
      }
      bg.onclick = function () {
        if (moved) { moved = false; return; }
        applyHighlight(null);
      };

      function applyFilter() {
        var f = filterModel(model, { types: visibleTypes, query: search ? search.value : '' });
        var visN = {}, visE = {};
        for (var a = 0; a < f.nodes.length; a++) visN[f.nodes[a].id] = true;
        for (var b = 0; b < f.edges.length; b++) visE[f.edges[b].index] = true;
        for (var c = 0; c < nodeItems.length; c++) {
          if (visN[nodeItems[c].node.id]) nodeItems[c].g.removeAttribute('display');
          else nodeItems[c].g.setAttribute('display', 'none');
        }
        for (var d = 0; d < edgeItems.length; d++) {
          if (visE[edgeItems[d].edge.index]) edgeItems[d].g.removeAttribute('display');
          else edgeItems[d].g.setAttribute('display', 'none');
        }
        if (countEl) {
          countEl.textContent = '显示节点 ' + f.nodes.length + ' / ' + model.nodes.length + '，边 ' + f.edges.length + ' / ' + model.edges.length +
            (model.dangling_edges ? '（悬空边 ' + model.dangling_edges + ' 条已忽略）' : '');
        }
        // 标签密度随可见边数自适应
        if (edgesLayer) {
          if (f.edges.length <= 20) addClass(edgesLayer, 'gv-edges-sparse'); else removeClass(edgesLayer, 'gv-edges-sparse');
        }
      }
      if (search) search.oninput = function () { applyFilter(); };
      applyFilter();
      applyView();
      canvas.appendChild(svg);
    } else {
      var emptyMsg = '无节点数据：后端未返回可绘制的节点（nodes_preview 为空）。' + (data.node_count > 0 ? '（共 ' + data.node_count + ' 个节点，可能被截断。）' : '');
      canvas.appendChild(el('div', 'gv-empty', emptyMsg));
    }

    pane.appendChild(canvas);
    pane.appendChild(detailBox);
    resetDetail();

    return {
      el: pane,
      model: model,
      toggleKey: toggleKey,
      clearHighlight: function () { applyHighlight(null); },
      getSvg: function () { return svg; },
      setSideRegistry: function (reg) { sideRegistry = reg || []; },
      exportSvgText: function () {
        if (!svg) return '';
        try {
          if (typeof XMLSerializer !== 'undefined') return new XMLSerializer().serializeToString(svg);
        } catch (e) {}
        return svg.outerHTML || '';
      }
    };
  }

  /* ================= 渲染：侧栏 ================= */
  function buildSide(model, data, onPick) {
    var side = el('div', 'gv-side');
    var registry = [];
    function reg(key, elem, baseCls) { registry.push({ key: key, el: elem, baseCls: baseCls }); }

    /* 聚类 */
    var cSec = el('div', 'gv-sec');
    cSec.appendChild(el('div', 'gv-sec-h', '团伙/聚类结构（' + data.clusters.length + '）'));
    if (!data.clusters.length) cSec.appendChild(el('div', 'gv-empty', '模型未给出可追溯到候选节点的聚类结构。'));
    for (var i = 0; i < data.clusters.length; i++) {
      (function (c, idx) {
        var card = el('div', 'gv-card gv-clickable');
        var top = el('div', 'gv-card-top');
        top.appendChild(el('span', 'gv-card-title', c.name));
        top.appendChild(el('span', 'gv-badge ' + (c.confidence === 'high' ? 'gv-badge-ok' : (c.confidence === 'medium' ? 'gv-badge-warn' : 'gv-badge-muted')), confLabel(c.confidence)));
        card.appendChild(top);
        var chips = el('div', 'gv-chips');
        for (var m = 0; m < c.members.length; m++) {
          var mnode = model.nodeById[c.members[m]];
          chips.appendChild(el('span', 'gv-chip', mnode ? (mnode.label + '（' + c.members[m] + '）') : c.members[m]));
        }
        card.appendChild(chips);
        if (c.evidence) card.appendChild(el('div', 'gv-card-text', '依据：' + c.evidence));
        card.onclick = function () { onPick('cluster:' + idx); };
        reg('cluster:' + idx, card, 'gv-card gv-clickable');
        cSec.appendChild(card);
      })(data.clusters[i], i);
    }
    side.appendChild(cSec);

    /* 中心节点 */
    var ceSec = el('div', 'gv-sec');
    ceSec.appendChild(el('div', 'gv-sec-h', '中心节点（' + data.central_nodes.length + '）'));
    if (!data.central_nodes.length) ceSec.appendChild(el('div', 'gv-empty', '模型未给出中心节点。'));
    for (i = 0; i < data.central_nodes.length; i++) {
      (function (c, idx) {
        var item = el('div', 'gv-lit');
        var n = model.nodeById[c.id];
        var top = el('div', 'gv-card-top');
        top.appendChild(el('span', 'gv-badge gv-badge-warn', '中心'));
        top.appendChild(el('span', 'gv-card-title', n ? n.label : c.id));
        item.appendChild(top);
        item.appendChild(el('div', 'gv-cit-ref', c.id));
        if (c.reason) item.appendChild(el('div', 'gv-card-text', '理由：' + c.reason));
        item.onclick = function () { onPick('central:' + idx); };
        reg('central:' + idx, item, 'gv-lit');
        ceSec.appendChild(item);
      })(data.central_nodes[i], i);
    }
    side.appendChild(ceSec);

    /* 关键路径 */
    var pSec = el('div', 'gv-sec');
    pSec.appendChild(el('div', 'gv-sec-h', '关键路径（' + data.paths.length + '）'));
    if (!data.paths.length) pSec.appendChild(el('div', 'gv-empty', '未找到可验证的路径（相邻步必须命中真实候选边）。'));
    for (i = 0; i < data.paths.length; i++) {
      (function (p, idx) {
        var card = el('div', 'gv-card gv-clickable');
        var chain = el('div', 'gv-chips');
        for (var k = 0; k < p.steps.length; k++) {
          if (k > 0) chain.appendChild(el('span', 'gv-arrow', '→'));
          var sn = model.nodeById[p.steps[k]];
          chain.appendChild(el('span', 'gv-chip', sn ? sn.label : p.steps[k]));
        }
        card.appendChild(chain);
        if (p.relation_chain) card.appendChild(el('div', 'gv-card-text', '关系链：' + p.relation_chain));
        if (p.significance) card.appendChild(el('div', 'gv-card-text', '意义：' + p.significance));
        card.onclick = function () { onPick('path:' + idx); };
        reg('path:' + idx, card, 'gv-card gv-clickable');
        pSec.appendChild(card);
      })(data.paths[i], i);
    }
    side.appendChild(pSec);

    /* 异常闭环 */
    var aSec = el('div', 'gv-sec');
    aSec.appendChild(el('div', 'gv-sec-h', '异常闭环（' + data.anomalies.length + '）'));
    if (!data.anomalies.length) aSec.appendChild(el('div', 'gv-empty', '模型未给出可追溯到候选节点/边的异常。'));
    for (i = 0; i < data.anomalies.length; i++) {
      (function (a, idx) {
        var card = el('div', 'gv-card gv-anom gv-clickable');
        var top = el('div', 'gv-card-top');
        top.appendChild(el('span', 'gv-badge ' + riskCls(a.risk), riskLabel(a.risk)));
        top.appendChild(el('span', 'gv-card-text', a.description));
        card.appendChild(top);
        if (a.nodes.length) {
          var chips = el('div', 'gv-chips');
          for (var k = 0; k < a.nodes.length; k++) {
            var an = model.nodeById[a.nodes[k]];
            chips.appendChild(el('span', 'gv-chip', an ? an.label : a.nodes[k]));
          }
          card.appendChild(chips);
        }
        if (a.edges.length) {
          var elist = [];
          for (var e2 = 0; e2 < a.edges.length; e2++) elist.push(a.edges[e2].from + ' → ' + a.edges[e2].to);
          card.appendChild(el('div', 'gv-card-text', '涉及边：' + elist.join('；')));
        }
        if (a.suggestion) card.appendChild(el('div', 'gv-card-text', '核查建议：' + a.suggestion));
        card.onclick = function () { onPick('anomaly:' + idx); };
        reg('anomaly:' + idx, card, 'gv-card gv-anom gv-clickable');
        aSec.appendChild(card);
      })(data.anomalies[i], i);
    }
    side.appendChild(aSec);

    /* 引用 */
    var ctSec = el('div', 'gv-sec');
    ctSec.appendChild(el('div', 'gv-sec-h', '引用（' + data.citations.length + ' 条，ref_id 均来自真实候选节点）'));
    if (!data.citations.length) ctSec.appendChild(el('div', 'gv-empty', '无引用：模型未给出可追溯到候选节点的内容。'));
    for (i = 0; i < data.citations.length; i++) {
      (function (c, idx) {
        var card = el('div', 'gv-cit');
        var top = el('div', 'gv-cit-top');
        top.appendChild(el('span', 'gv-badge gv-badge-info', typeLabel(c.type)));
        top.appendChild(el('span', 'gv-cit-title', c.title));
        card.appendChild(top);
        card.appendChild(el('div', 'gv-cit-ref', c.ref_id));
        if (c.snippet) card.appendChild(el('div', 'gv-cit-snip', c.snippet));
        card.onclick = function () { onPick('citation:' + idx); };
        reg('citation:' + idx, card, 'gv-cit');
        ctSec.appendChild(card);
      })(data.citations[i], i);
    }
    side.appendChild(ctSec);

    return { el: side, registry: registry };
  }

  /* ================= 渲染：结果视图 ================= */
  function buildResultView(data, caseHint) {
    var view = el('div', 'gv-result');
    if (!data || data.ok === false) {
      var msg = (data && data.message) ? data.message : '图谱生成失败';
      var code = (data && data.code) ? '（' + data.code + '）' : '';
      view.appendChild(el('div', 'gv-err', msg + code));
      return view;
    }
    var caseId = data.case_id || caseHint || '';

    view.appendChild(el('div', 'gv-review',
      '需人工复核：本知识图谱基于案件真实数据（节点 ' + data.node_count + ' 个、边 ' + data.edge_count + ' 条；图上预览 ' +
      data.nodes_preview.length + ' 节点 / ' + data.edges_preview.length + ' 边）并由大模型给出结构解读；聚类、中心节点、关键路径、异常闭环均为辅助线索，不替代核查，须办案人员逐条人工复核。'));

    /* 统计徽章 */
    var badges = el('div', 'gv-badges');
    badges.appendChild(el('span', 'gv-badge gv-badge-info', '节点 ' + data.node_count));
    badges.appendChild(el('span', 'gv-badge gv-badge-info', '边 ' + data.edge_count));
    badges.appendChild(el('span', 'gv-badge gv-badge-muted', '候选 ' + data.candidate_count));
    badges.appendChild(el('span', 'gv-badge gv-badge-muted', '预览 ' + data.nodes_preview.length + '/' + data.edges_preview.length));
    badges.appendChild(el('span', 'gv-badge gv-badge-muted', '聚类 ' + data.clusters.length));
    badges.appendChild(el('span', 'gv-badge gv-badge-muted', '中心 ' + data.central_nodes.length));
    badges.appendChild(el('span', 'gv-badge gv-badge-muted', '路径 ' + data.paths.length));
    badges.appendChild(el('span', 'gv-badge gv-badge-warn', '异常 ' + data.anomalies.length));
    badges.appendChild(el('span', 'gv-badge gv-badge-ok', '引用 ' + data.citations.length));
    badges.appendChild(el('span', 'gv-badge gv-badge-muted', data.manual_mode ? '手动模式' : '案件库 + 手动'));
    badges.appendChild(el('span', 'gv-badge ' + (data.ai_enhanced ? 'gv-badge-ok' : 'gv-badge-muted'), data.ai_enhanced ? 'AI 增强' : '未启用 AI 增强'));
    if (data.requires_human_review) badges.appendChild(el('span', 'gv-badge gv-badge-warn', '需人工复核'));
    view.appendChild(badges);

    if (trim(data.summary)) view.appendChild(el('div', 'gv-summary', '一句话总述：' + data.summary));
    else view.appendChild(el('div', 'gv-empty', '模型未给出总述。'));
    if (data.ai_error) view.appendChild(el('div', 'gv-hint', 'AI 解读错误：' + data.ai_error));
    if (data.warnings.length) {
      for (var w = 0; w < data.warnings.length; w++) view.appendChild(el('div', 'gv-hint', '图谱构建提示：' + data.warnings[w]));
    }

    var model = buildModel(data);

    /* 工具栏（先占位，图谱面板建好后再填充导出逻辑） */
    var toolbar = el('div', 'gv-toolbar');
    view.appendChild(toolbar);

    var pane = buildGraphPane(model, data);
    var side = buildSide(model, data, function (key) { pane.toggleKey(key); });
    pane.setSideRegistry(side.registry);

    var main = el('div', 'gv-main');
    main.appendChild(pane.el);
    main.appendChild(side.el);
    view.appendChild(main);

    var tip = el('span', 'gv-tip', '');
    var btnSvg = el('button', 'gv-btn mini', '导出 SVG'); btnSvg.setAttribute('type', 'button');
    var btnJson = el('button', 'gv-btn mini', '复制 JSON'); btnJson.setAttribute('type', 'button');
    var btnMd = el('button', 'gv-btn mini', '复制 Markdown'); btnMd.setAttribute('type', 'button');
    var btnMdFile = el('button', 'gv-btn mini', '导出 .md'); btnMdFile.setAttribute('type', 'button');
    btnSvg.onclick = function () {
      var txt = pane.exportSvgText();
      if (!txt) { tip.textContent = '导出失败：当前没有可导出的图谱 SVG。'; return; }
      var ok = downloadText(safeFileName(caseId, 'svg'), txt, 'image/svg+xml;charset=utf-8');
      tip.textContent = ok ? '已开始导出 SVG 文件（' + safeFileName(caseId, 'svg') + '）。' : '导出失败：当前环境不支持文件下载。';
    };
    btnJson.onclick = function () {
      var js = '';
      try { js = JSON.stringify(data, null, 2); } catch (e) { js = ''; }
      if (!js) { tip.textContent = '复制失败：JSON 序列化失败。'; return; }
      copyText(js, function (ok) {
        tip.textContent = ok ? '已复制 JSON 到剪贴板。' : '复制失败：当前环境不支持剪贴板，请使用「导出 .md」。';
      });
    };
    btnMd.onclick = function () {
      var md = buildMarkdown(data);
      copyText(md, function (ok) {
        tip.textContent = ok ? '已复制 Markdown 到剪贴板。' : '复制失败：当前环境不支持剪贴板，请使用「导出 .md」。';
      });
    };
    btnMdFile.onclick = function () {
      var md = buildMarkdown(data);
      var ok = downloadText(safeFileName(caseId, 'md'), md, 'text/markdown;charset=utf-8');
      tip.textContent = ok ? '已开始导出 .md 文件。' : '导出失败：当前环境不支持文件下载。';
    };
    toolbar.appendChild(btnSvg);
    toolbar.appendChild(btnJson);
    toolbar.appendChild(btnMd);
    toolbar.appendChild(btnMdFile);
    toolbar.appendChild(tip);

    return view;
  }

  /* 纯渲染：接收已返回数据（原始或已规范化）；box 有效时清空并渲染进去并返回 box，
   * 否则返回一个独立 .gv-root（内含 .gv-result）。不发起任何网络请求。 */
  function render(payload, box) {
    if (typeof document === 'undefined') return null;
    injectStyle();
    var data = normalizeResult(payload);
    var view = buildResultView(data, '');
    if (box && typeof box.appendChild === 'function') {
      clear(box);
      box.appendChild(view);
      return box;
    }
    var wrap = el('div', 'gv-root gv-standalone');
    wrap.appendChild(view);
    return wrap;
  }

  /* run：发起 POST /graph/reason 并渲染。
   * payload 可为案件 id 字符串或 { caseId|case_id, box?, nodes?, edges? }。
   * 渲染目标优先级：payload.box > 最近的已挂载面板（若未被清空/销毁）> 仅返回结果数据（调用方可再 render(d, box)）。 */
  function run(payload) {
    var opts = (payload && typeof payload === 'object') ? payload : { caseId: payload };
    var cid = trim(opts.caseId != null ? opts.caseId : opts.case_id);
    var body = { case_id: cid };
    if (isArr(opts.nodes)) body.nodes = opts.nodes;
    if (isArr(opts.edges)) body.edges = opts.edges;
    return requestGraph(body).then(function (d) {
      var box = opts.box;
      if (box && typeof box.appendChild === 'function') {
        render(d, box);
        return d;
      }
      if (opts.render !== false && activeState && !activeState.disposed && activeState.result) {
        renderIntoState(activeState, d);
        return d;
      }
      return d;
    });
  }

  function renderIntoState(st, d) {
    clear(st.result);
    st.result.appendChild(buildResultView(d, st.caseId));
  }

  /* ================= 面板挂载 ================= */
  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = findRoot(box);
    if (existing && existing.__xzGV) {
      var old = existing.__xzGV;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        old.lastData = null;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.result.appendChild(el('div', 'gv-empty', cid ? ('已切换到案件 ' + cid + '，请点击「生成图谱」。') : '未绑定案件：请通过 attachCaseDetail(box, caseId) 传入案件 id。'));
        setCls(old.status, 'gv-status');
        old.status.textContent = '';
      }
      activeState = old;
      return existing;
    }

    var root = el('div', 'gv-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, disposed: false, lastData: null,
      runBtn: null, clearBtn: null, status: null, result: null
    };

    var head = el('div', 'gv-head');
    head.appendChild(el('b', 'gv-title', '案情知识图谱（真实数据 · 可追溯）'));
    head.appendChild(el('span', 'gv-sub', '只读读取案件真实图谱并由大模型解读；节点/边经候选校验，仅作辅助线索'));
    var btnClear = el('button', 'gv-btn', '清空');
    btnClear.setAttribute('type', 'button');
    head.appendChild(btnClear);
    root.appendChild(head);

    var row = el('div', 'gv-row');
    var runBtn = el('button', 'gv-btn gv-primary', '生成图谱');
    runBtn.setAttribute('type', 'button');
    row.appendChild(runBtn);
    var tip = el('span', 'gv-tip', '只读构建案件真实图谱并调用大模型解读；不修改案件数据');
    row.appendChild(tip);
    root.appendChild(row);

    var status = el('div', 'gv-status', '');
    root.appendChild(status);

    var result = el('div', 'gv-result');
    result.appendChild(el('div', 'gv-empty', '点击「生成图谱」：后端只读读取案件真实数据（案件/人员/财物/证据/事件/账户/知识图谱）构建图谱并交大模型解读，前端以原生 SVG 绘制可交互、可追溯关系图。'));
    root.appendChild(result);

    root.appendChild(el('div', 'gv-hint', '本图谱为 AI 辅助生成，仅作办案辅助线索，须办案人员人工复核；不编造节点/边/事实，不替代核查，不作定罪/量刑结论。'));

    st.runBtn = runBtn;
    st.clearBtn = btnClear;
    st.status = status;
    st.result = result;

    function setBusy(b) {
      st.busy = !!b;
      runBtn.disabled = !!b;
      btnClear.disabled = !!b;
    }

    function doRun() {
      if (st.busy) return;
      if (!st.caseId) {
        setCls(status, 'gv-status gv-err');
        status.textContent = '尚未绑定案件：请先 attachCaseDetail(box, caseId) 传入案件 id。';
        clear(result);
        result.appendChild(el('div', 'gv-err', '尚未绑定案件 caseId，无法生成图谱。'));
        return;
      }
      setBusy(true);
      clear(result);
      setCls(status, 'gv-status');
      status.textContent = '生成中…（只读构建真实图谱并调用大模型解读，稍候）';
      result.appendChild(el('div', 'gv-loading', '图谱生成中…（只读读取案件真实图谱并调用大模型解读）'));
      requestGraph({ case_id: st.caseId }).then(function (d) {
        if (st.disposed) return;
        setBusy(false);
        if (d && d.ok) {
          st.lastData = d;
          renderIntoState(st, d);
          setCls(status, 'gv-status gv-ok');
          status.textContent = '生成完成：节点 ' + d.node_count + ' 个、边 ' + d.edge_count + ' 条；聚类 ' + d.clusters.length +
            '、中心节点 ' + d.central_nodes.length + '、路径 ' + d.paths.length + '、异常 ' + d.anomalies.length +
            '；引用 ' + d.citations.length + ' 条；须人工复核。';
        } else {
          st.lastData = null;
          var msg = (d && d.message) ? d.message : '图谱生成失败';
          clear(result);
          result.appendChild(el('div', 'gv-err', msg + (d && d.code ? '（' + d.code + '）' : '')));
          setCls(status, 'gv-status gv-err');
          status.textContent = '生成失败：' + msg;
        }
      });
    }

    runBtn.onclick = doRun;
    btnClear.onclick = function () {
      if (st.busy) return;
      st.lastData = null;
      clear(result);
      result.appendChild(el('div', 'gv-empty', '已清空，请点击「生成图谱」重新开始。'));
      setCls(status, 'gv-status');
      status.textContent = '';
    };

    root.__xzGV = st;
    box.appendChild(root);
    activeState = st;
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; if (activeState === st) activeState = null; });
    }
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    render: render,
    run: run,
    state: function () { return { stylesInjected: injected }; },
    _core: {
      TYPE_ORDER: TYPE_ORDER,
      TYPE_LABEL: TYPE_LABEL,
      TYPE_COLOR: TYPE_COLOR,
      REVIEW_LINE: REVIEW_LINE,
      LAYOUT_ITERATIONS: LAYOUT_ITERATIONS,
      nodeKind: nodeKind,
      typeLabel: typeLabel,
      typeColor: typeColor,
      confNorm: confNorm,
      confLabel: confLabel,
      riskNorm: riskNorm,
      riskLabel: riskLabel,
      edgeKey: edgeKey,
      normalizeResult: normalizeResult,
      normalizeNodes: normalizeNodes,
      normalizeEdges: normalizeEdges,
      normalizeClusters: normalizeClusters,
      normalizeCentral: normalizeCentral,
      normalizePaths: normalizePaths,
      normalizeAnomalies: normalizeAnomalies,
      normalizeCitations: normalizeCitations,
      computeDegrees: computeDegrees,
      buildModel: buildModel,
      layout: layout,
      pathHighlight: pathHighlight,
      computeHighlight: computeHighlight,
      filterModel: filterModel,
      buildMarkdown: buildMarkdown,
      safeFileName: safeFileName,
      safePart: safePart
    }
  };
  G.XzGraphView = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
