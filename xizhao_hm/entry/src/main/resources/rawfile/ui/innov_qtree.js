/* innov_qtree.js - 犀照「案件追问树（大模型 · 须人工审核）」前端面板（双端同源）
 * 挂载：案件详情 → window.XzQTree.attachCaseDetail(box, caseId)
 * 建议后端接口：POST /qtree/build（基址 window.__xzApiBase || 'http://127.0.0.1:8766'）
 * 说明：追问树由已配置大模型根据主题与背景生成（需先在后端配置大模型）；本面板不读取数据库、不访问文件。
 *       所有内容仅作办案思路辅助，须人工审核，不构成事实认定或法律意见。
 * 输入：追问主题（必填）、背景/已有问答/矛盾/线索（可选粘贴）、追问深度（1/2/3）、最多节点数（3-30）。
 * 输出：summary、可折叠追问树（问题/目的/依据/相关证据标签/子节点缩进）、node_count/max_depth/truncated 提示、
 *       醒目的「需人工审核」提示；支持一键展开/收起全部、复制 Markdown、导出 .md、复制 JSON（纯前端生成）。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof global !== 'undefined' ? global : this);
  if (G.XzQTree && G.XzQTree.attachCaseDetail) return;
  var STYLE_ID = 'xzQTreeStyle';
  var injected = false;

  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.qt-root{margin:6px 0 4px;border:1px solid rgba(56,189,248,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,250,253,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.qt-root *{box-sizing:border-box}',
      '.qt-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.qt-title{font-size:14px;font-weight:700}',
      '.qt-sub{font-size:10.5px;color:#7a879f}',
      '.qt-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.qt-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.qt-sec-h b{font-size:12.5px}',
      '.qt-field{display:flex;flex-direction:column;gap:3px;min-width:0}',
      '.qt-label{font-size:11px;font-weight:600;color:#44506a}',
      '.qt-input{width:100%;min-height:30px;resize:vertical;border:1px solid rgba(23,38,74,.14);border-radius:9px;padding:6px 9px;font-size:12px;font-family:inherit;color:#1b2436;background:#fff;outline:none}',
      '.qt-input:focus{border-color:rgba(56,189,248,.7);box-shadow:0 0 0 2px rgba(56,189,248,.12)}',
      '.qt-row2{display:flex;gap:10px;flex-wrap:wrap}',
      '.qt-row2 .qt-field{flex:1;min-width:150px}',
      '.qt-select{height:30px;border:1px solid rgba(23,38,74,.14);border-radius:9px;padding:0 8px;font-size:12px;font-family:inherit;color:#1b2436;background:#fff;outline:none}',
      '.qt-num{width:110px;text-align:left}',
      '.qt-actions{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.qt-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.qt-btn:hover{border-color:rgba(56,189,248,.6);color:#0b6a8a;background:rgba(56,189,248,.06)}',
      '.qt-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.qt-btn.primary{background:linear-gradient(120deg,#0ea5e9,#38bdf8);border-color:transparent;color:#fff;font-weight:700}',
      '.qt-btn.mini{height:24px;font-size:10.5px;padding:0 8px;border-radius:6px}',
      '.qt-status{font-size:11px;color:#4a5670;white-space:pre-wrap}',
      '.qt-status.err{color:#a32857}.qt-status.ok{color:#1e7d4f}',
      '.qt-hint{font-size:10px;color:#7a879f;line-height:1.5;word-break:break-word}',
      '.qt-review{font-size:11.5px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:9px;padding:6px 10px}',
      '.qt-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.qt-loading{color:#0b6a8a}',
      '.qt-errbox{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:9px;padding:7px 10px;word-break:break-word}',
      '.qt-summary{font-size:11.5px;color:#1b2436;background:rgba(47,107,255,.06);border:1px solid rgba(47,107,255,.18);border-radius:9px;padding:7px 9px;word-break:break-word}',
      '.qt-stats{font-size:10.5px;color:#4a5670;background:rgba(56,189,248,.07);border:1px solid rgba(56,189,248,.22);border-radius:8px;padding:4px 8px;word-break:break-word}',
      '.qt-stats.warn{color:#8a6415;background:rgba(245,158,11,.12);border-color:rgba(245,158,11,.45);font-weight:600}',
      '.qt-tree-tools{display:flex;align-items:center;gap:6px;flex-wrap:wrap;margin-left:auto}',
      '.qt-node{display:flex;flex-direction:column;gap:5px}',
      '.qt-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #38bdf8;border-radius:9px;padding:7px 10px;background:#fff;display:flex;flex-direction:column;gap:4px}',
      '.qt-node.depth2 > .qt-card{border-left-color:#818cf8}',
      '.qt-node.depth3 > .qt-card{border-left-color:#c084fc}',
      '.qt-node.depth4 > .qt-card{border-left-color:#f472b6}',
      '.qt-qrow{display:flex;align-items:flex-start;gap:6px;flex-wrap:wrap}',
      '.qt-toggle{flex-shrink:0;width:22px;height:22px;line-height:20px;text-align:center;padding:0;border-radius:6px;border:1px solid rgba(23,38,74,.14);background:#fff;color:#0b6a8a;cursor:pointer;font-size:11px;font-family:inherit}',
      '.qt-toggle:hover{border-color:rgba(56,189,248,.6);background:rgba(56,189,248,.08)}',
      '.qt-seq{flex-shrink:0;font-size:10px;font-weight:700;padding:1px 7px;border-radius:7px;background:rgba(56,189,248,.12);color:#0b6a8a;margin-top:1px}',
      '.qt-question{flex:1;min-width:0;font-size:12px;font-weight:700;word-break:break-word}',
      '.qt-meta{display:flex;gap:6px;align-items:flex-start;font-size:11px}',
      '.qt-meta-k{color:#7a879f;min-width:58px;font-size:10.5px;padding-top:1px;flex-shrink:0}',
      '.qt-meta-v{flex:1;min-width:0;word-break:break-word;color:#334155}',
      '.qt-chips{display:flex;gap:4px;flex-wrap:wrap}',
      '.qt-chip{font-size:10px;padding:0 6px;border-radius:6px;border:1px solid rgba(56,189,248,.3);background:rgba(56,189,248,.06);color:#0b6a8a;max-width:100%;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}',
      '.qt-children{margin-left:14px;padding-left:10px;border-left:1px dashed rgba(56,189,248,.4);display:flex;flex-direction:column;gap:5px}',
      '.qt-children.hidden{display:none}',
      '.qt-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '@media(max-width:760px){.qt-meta{flex-direction:column;gap:1px}.qt-tree-tools{margin-left:0}}'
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
  function clip(s, n) { s = String(s == null ? '' : s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return (typeof window !== 'undefined' && window.__xzApiBase) || 'http://127.0.0.1:8766'; }
  function trimStr(s) { return String(s == null ? '' : s).replace(/^\s+|\s+$/g, ''); }
  function isPlainObject(o) { return !!o && typeof o === 'object' && !Array.isArray(o); }

  /* 深度夹取：1-3，默认 2（非数字回退默认值） */
  function clampDepth(v) {
    var n = parseInt(v, 10);
    if (!isFinite(n) || isNaN(n)) return 2;
    if (n < 1) return 1;
    if (n > 3) return 3;
    return n;
  }

  /* 节点上限夹取：3-30，默认 12 */
  function clampMaxNodes(v) {
    var n = parseInt(v, 10);
    if (!isFinite(n) || isNaN(n)) return 12;
    if (n < 3) return 3;
    if (n > 30) return 30;
    return n;
  }

  /* 组装请求体：topic 必填；context 可选；depth / max_nodes 夹取 */
  function buildPayload(caseId, fields) {
    fields = fields || {};
    var topic = trimStr(fields.topic);
    if (!topic) {
      return { error: '请填写追问主题（必填），例如：核实仓库被盗案中嫌疑人的进出路线与时间。' };
    }
    var payload = {
      topic: topic,
      depth: clampDepth(fields.depth),
      max_nodes: clampMaxNodes(fields.maxNodes)
    };
    if (caseId) payload.case_id = String(caseId);
    var ctx = trimStr(fields.contextRaw);
    if (ctx) payload.context = ctx;
    return { payload: payload };
  }

  /* 规范化树节点（防御性，仅渲染/导出用）：丢弃无 question 的节点，补全数组与空字段 */
  function normalizeTree(raw) {
    if (!raw || !isPlainObject(raw)) return null;
    var q = trimStr(raw.question);
    if (!q) return null;
    var ev = [];
    if (typeof raw.evidence === 'string') {
      var one = trimStr(raw.evidence);
      if (one) ev.push(one);
    } else if (Array.isArray(raw.evidence)) {
      for (var i = 0; i < raw.evidence.length; i++) {
        if (typeof raw.evidence[i] !== 'string') continue;
        var e = trimStr(raw.evidence[i]);
        if (e) ev.push(e);
      }
    }
    var ch = [];
    if (Array.isArray(raw.children)) {
      for (var j = 0; j < raw.children.length; j++) {
        var c = normalizeTree(raw.children[j]);
        if (c) ch.push(c);
      }
    }
    return {
      question: q,
      purpose: (raw.purpose != null) ? String(raw.purpose) : '',
      basis: trimStr(raw.basis) || '待核实',
      evidence: ev,
      children: ch
    };
  }

  /* 统计节点总数与最大深度（root 为第 1 层） */
  function treeStats(tree) {
    var stat = { nodeCount: 0, maxDepth: 0 };
    function walk(n, d) {
      if (!n) return;
      stat.nodeCount++;
      if (d > stat.maxDepth) stat.maxDepth = d;
      var ch = Array.isArray(n.children) ? n.children : [];
      for (var i = 0; i < ch.length; i++) walk(ch[i], d + 1);
    }
    walk(tree, 1);
    return stat;
  }

  /* 纯前端生成 Markdown（内容均来自模型结果纯文本） */
  function mdOneLine(s) { return String(s == null ? '' : s).replace(/[\r\n]+/g, ' ').replace(/^\s+|\s+$/g, ''); }

  function mdWalk(lines, node, num, level) {
    var hashes = '';
    var lv = Math.min(level + 2, 6);
    for (var h = 0; h < lv; h++) hashes += '#';
    lines.push(hashes + ' ' + num + '. ' + mdOneLine(node.question));
    lines.push('');
    lines.push('- **目的**：' + (mdOneLine(node.purpose) || '（无）'));
    lines.push('- **依据**：' + (mdOneLine(node.basis) || '待核实'));
    var ev = Array.isArray(node.evidence) ? node.evidence : [];
    lines.push('- **相关证据 / 线索**：' + (ev.length ? ev.join('；') : '（无）'));
    lines.push('');
    var ch = Array.isArray(node.children) ? node.children : [];
    for (var i = 0; i < ch.length; i++) {
      mdWalk(lines, ch[i], num + '.' + (i + 1), level + 1);
    }
  }

  function buildMarkdown(data) {
    data = data || {};
    var tree = normalizeTree(data.tree);
    var stats = treeStats(tree);
    var lines = [];
    var nc = (data.node_count != null && !isNaN(parseInt(data.node_count, 10))) ? parseInt(data.node_count, 10) : stats.nodeCount;
    var md = (data.max_depth != null && !isNaN(parseInt(data.max_depth, 10))) ? parseInt(data.max_depth, 10) : stats.maxDepth;
    lines.push('# 案件追问树（大模型辅助 · 须人工审核）');
    lines.push('');
    lines.push('> 本追问树由大模型辅助生成，仅供办案思路参考，不构成事实认定或法律意见；使用前须由办案人员逐条核实问题、目的、依据与证据线索。');
    lines.push('');
    if (data.topic) {
      lines.push('**追问主题**：' + mdOneLine(data.topic));
      lines.push('');
    }
    lines.push('- 节点总数：' + nc);
    lines.push('- 最大深度：' + md + ' 层');
    if (data.truncated) lines.push('- 截断提示：已按深度 / 节点上限截断，仅保留前序部分节点（truncated=true），请补充追问或提高上限后重试。');
    lines.push('');
    lines.push('## 一、总述');
    lines.push('');
    lines.push(data.summary ? String(data.summary) : '（无）');
    lines.push('');
    lines.push('## 二、追问树');
    lines.push('');
    if (!tree) {
      lines.push('（无有效追问节点）');
    } else {
      mdWalk(lines, tree, '1', 1);
    }
    lines.push('---');
    lines.push('');
    lines.push('> 需人工审核：本追问树仅作办案思路辅助，不构成事实认定或法律意见；不得编造事实、证据编号或法条；表情 / 微表情等观察线索仅作待核实线索，不得据此推断说谎或情绪；所有问题、目的、依据与证据线索须由办案人员逐条审核。');
    lines.push('');
    return lines.join('\n');
  }

  function explainError(res) {
    res = res || {};
    var msg = String(res.message || res.error || '未知错误');
    if (res.notFound) {
      return '接口 /qtree/build 不可用（HTTP ' + (res.status || 404) + '）：后端可能尚未包含「案件追问树」模块或未重启。';
    }
    var code = (res.data && res.data.code) ? String(res.data.code) : '';
    return code ? ('[' + code + '] ' + msg) : msg;
  }

  /* 调用后端 POST /qtree/build；返回 { ok:true, data } 或 { ok:false, message, status, notFound, data } */
  function callBuild(payload) {
    var resp;
    return fetch(apiBase() + '/qtree/build', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(payload || {})
    }).then(function (r) {
      resp = r;
      return r.text();
    }).then(function (text) {
      var data = null;
      if (text) { try { data = JSON.parse(text); } catch (e) { data = null; } }
      if (!resp.ok) {
        var m1 = (data && (data.message || data.error || data.msg)) || '';
        return {
          ok: false, status: resp.status,
          notFound: resp.status === 404 || resp.status === 405,
          data: data || null,
          message: m1 || ('HTTP ' + resp.status)
        };
      }
      if (!data || typeof data !== 'object') {
        return { ok: false, status: resp.status, message: '后端返回内容不是有效 JSON：' + clip(text, 120) };
      }
      if (data.ok === false) {
        return { ok: false, status: resp.status, data: data, message: (data.message || data.error || data.msg || '后端返回 ok=false') };
      }
      return { ok: true, status: resp.status, data: data };
    }).catch(function (e) {
      return { ok: false, message: '网络请求失败：' + (e && e.message ? e.message : String(e)) };
    });
  }

  function build(payload) { return callBuild(payload || {}); }

  /* 复制文本：优先 Clipboard API，失败时回退到临时 textarea */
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

  function safeFileName(caseId) {
    var s = String(caseId || 'case').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'case';
    if (s.length > 40) s = s.slice(0, 40);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '案件追问树_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) + '_' + pad(d.getHours()) + pad(d.getMinutes()) + '.md';
  }

  /* ================= 结果渲染 ================= */

  function renderNode(node, num, depth, toggles) {
    var wrap = el('div', 'qt-node depth' + (depth > 4 ? 4 : depth));
    var card = el('div', 'qt-card');
    var qrow = el('div', 'qt-qrow');
    var ch = Array.isArray(node.children) ? node.children : [];
    var childrenBox = null;

    if (ch.length) {
      var btnToggle = el('button', 'qt-toggle', '▾');
      btnToggle.type = 'button';
      btnToggle.title = '收起 / 展开子追问';
      (function (b) {
        b.onclick = function () {
          var open = !childrenBox.__qtClosed;
          childrenBox.__qtClosed = !open;
          if (open) childrenBox.className = 'qt-children';
          else childrenBox.className = 'qt-children hidden';
          b.textContent = open ? '▾' : '▸';
        };
      })(btnToggle);
      qrow.appendChild(btnToggle);
    }
    qrow.appendChild(el('span', 'qt-seq', num));
    qrow.appendChild(el('span', 'qt-question', node.question));
    card.appendChild(qrow);

    function metaRow(label, text, isList) {
      var r = el('div', 'qt-meta');
      r.appendChild(el('span', 'qt-meta-k', label));
      var v = el('div', 'qt-meta-v');
      if (isList) {
        var arr = Array.isArray(text) ? text : [];
        if (!arr.length) {
          v.appendChild(el('span', '', '（无）'));
        } else {
          var chips = el('div', 'qt-chips');
          for (var k = 0; k < arr.length; k++) {
            var chip = el('span', 'qt-chip', arr[k]);
            chip.title = String(arr[k]);
            chips.appendChild(chip);
          }
          v.appendChild(chips);
        }
      } else {
        v.appendChild(el('span', '', (text != null && String(text) !== '') ? String(text) : '（无）'));
      }
      r.appendChild(v);
      return r;
    }

    card.appendChild(metaRow('目的', node.purpose, false));
    card.appendChild(metaRow('依据', node.basis, false));
    card.appendChild(metaRow('相关证据', node.evidence, true));
    wrap.appendChild(card);

    if (ch.length) {
      childrenBox = el('div', 'qt-children');
      childrenBox.__qtClosed = false;
      for (var i = 0; i < ch.length; i++) {
        childrenBox.appendChild(renderNode(ch[i], num + '.' + (i + 1), depth + 1, toggles));
      }
      wrap.appendChild(childrenBox);
      var cbox = childrenBox;
      toggles.push({
        btn: function () { return wrap.querySelector ? wrap.querySelector('.qt-toggle') : null; },
        box: cbox,
        setOpen: function (open) {
          cbox.__qtClosed = !open;
          cbox.className = open ? 'qt-children' : 'qt-children hidden';
          var b = wrap.querySelector ? wrap.querySelector('.qt-toggle') : null;
          if (b) b.textContent = open ? '▾' : '▸';
        }
      });
    }
    return wrap;
  }

  function setAllToggles(toggles, open) {
    for (var i = 0; i < toggles.length; i++) {
      try { toggles[i].setOpen(open); } catch (e) {}
    }
  }

  function renderResults(box, data, caseId) {
    clear(box);
    var tree = normalizeTree(data && data.tree);
    var stats = treeStats(tree);
    var nc = (data && data.node_count != null && !isNaN(parseInt(data.node_count, 10))) ? parseInt(data.node_count, 10) : stats.nodeCount;
    var md = (data && data.max_depth != null && !isNaN(parseInt(data.max_depth, 10))) ? parseInt(data.max_depth, 10) : stats.maxDepth;
    var truncated = !!(data && data.truncated);
    var toggles = [];

    /* 醒目的需人工审核提示 */
    box.appendChild(el('div', 'qt-review',
      '需人工审核：本追问树由大模型辅助生成，仅作办案思路参考，不构成事实认定或法律意见；' +
      '使用前须由办案人员逐条核实问题、目的、依据与证据线索，不得编造事实、证据编号或法条。'));

    /* 统计信息 */
    var statsText = '节点总数 ' + nc + ' 个 · 最大深度 ' + md + ' 层' + (truncated ? ' · 已截断（仅保留前序部分节点）' : '');
    box.appendChild(el('div', 'qt-stats' + (truncated ? ' warn' : ''), statsText));

    /* 总述 */
    var secSum = el('div', 'qt-sec');
    var hSum = el('div', 'qt-sec-h');
    hSum.appendChild(el('b', '', '总述（summary）'));
    secSum.appendChild(hSum);
    secSum.appendChild(el('div', 'qt-summary', (data && data.summary && String(data.summary)) ? String(data.summary) : '（无摘要）'));
    box.appendChild(secSum);

    /* 可折叠追问树 */
    var secTree = el('div', 'qt-sec');
    var hTree = el('div', 'qt-sec-h');
    hTree.appendChild(el('b', '', '追问树（主问题 → 子追问）'));
    var treeTools = el('div', 'qt-tree-tools');
    var btnExpand = el('button', 'qt-btn mini', '展开全部');
    btnExpand.type = 'button';
    var btnCollapse = el('button', 'qt-btn mini', '收起全部');
    btnCollapse.type = 'button';
    treeTools.appendChild(btnExpand);
    treeTools.appendChild(btnCollapse);
    hTree.appendChild(treeTools);
    secTree.appendChild(hTree);

    if (truncated) {
      secTree.appendChild(el('div', 'qt-hint', '提示：模型返回的追问树超出所设深度或节点上限，已按前序保留并截断；可提高「最多节点数」或「追问深度」重新生成。'));
    }
    if (!tree) {
      secTree.appendChild(el('div', 'qt-empty', '未返回有效追问节点，请人工检查输入或重试。'));
    } else {
      var treeBox = el('div', 'qt-tree');
      treeBox.appendChild(renderNode(tree, '1', 1, toggles));
      secTree.appendChild(treeBox);
    }
    btnExpand.onclick = function () { setAllToggles(toggles, true); };
    btnCollapse.onclick = function () { setAllToggles(toggles, false); };
    box.appendChild(secTree);

    /* 复制 Markdown / 导出 .md / 复制 JSON */
    var mdText = buildMarkdown(data || {});
    var jsonText = JSON.stringify(data || {}, null, 2);
    var tools = el('div', 'qt-tools');
    var btnCopy = el('button', 'qt-btn mini', '复制 Markdown');
    btnCopy.type = 'button';
    var btnExport = el('button', 'qt-btn mini', '导出 .md');
    btnExport.type = 'button';
    var btnJson = el('button', 'qt-btn mini', '复制 JSON');
    btnJson.type = 'button';
    var tip = el('span', 'qt-hint', '');
    btnCopy.onclick = function () {
      copyText(mdText, function (ok) {
        tip.textContent = ok ? '已复制 Markdown 到剪贴板。' : '复制失败：当前环境不支持剪贴板，请使用「导出 .md」。';
      });
    };
    btnExport.onclick = function () {
      var ok = exportMd(safeFileName(caseId), mdText);
      tip.textContent = ok ? '已开始导出 .md 文件。' : '导出失败：当前环境不支持文件下载。';
    };
    btnJson.onclick = function () {
      copyText(jsonText, function (ok) {
        tip.textContent = ok ? '已复制 JSON 到剪贴板。' : '复制失败：当前环境不支持剪贴板，请使用「导出 .md」。';
      });
    };
    tools.appendChild(btnCopy);
    tools.appendChild(btnExport);
    tools.appendChild(btnJson);
    tools.appendChild(tip);
    box.appendChild(tools);
    return mdText;
  }

  /* ================= 面板挂载 ================= */

  function attachCaseDetail(box, caseId) {
    if (!box) return null;
    injectStyle();
    var cid = caseId ? String(caseId) : '';

    /* 幂等：已挂载则复用；切换案件时更新 caseId 并清空旧结果 */
    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.qt-root') : null;
    if (existing && existing.__xzQTree) {
      var old = existing.__xzQTree;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        old.resetForCase();
      }
      return existing;
    }

    var root = el('div', 'qt-root');
    root.setAttribute('data-case', cid);
    var st = { disposed: false, caseId: cid, busy: false, data: null, markdown: '', toggles: [] };

    /* 头部 */
    var head = el('div', 'qt-head');
    head.appendChild(el('b', 'qt-title', '案件追问树（大模型 · 须人工审核）'));
    head.appendChild(el('span', 'qt-sub', '针对给定主题与背景，由已配置大模型生成层级式追问树；仅辅助办案思路，须人工审核'));
    root.appendChild(head);

    /* 输入区 */
    var secIn = el('div', 'qt-sec');
    var hIn = el('div', 'qt-sec-h');
    hIn.appendChild(el('b', '', '追问树输入'));
    secIn.appendChild(hIn);

    var fTopic = el('div', 'qt-field');
    fTopic.appendChild(el('div', 'qt-label', '追问主题（必填）'));
    var topicInput = document.createElement('input');
    topicInput.type = 'text';
    topicInput.className = 'qt-input';
    topicInput.placeholder = '例如：核实仓库被盗案中嫌疑人的进出路线与时间';
    fTopic.appendChild(topicInput);
    secIn.appendChild(fTopic);

    var fCtx = el('div', 'qt-field');
    fCtx.appendChild(el('div', 'qt-label', '背景 / 已有问答 / 矛盾 / 线索（可选，可粘贴多行文本）'));
    var ctxArea = document.createElement('textarea');
    ctxArea.className = 'qt-input';
    ctxArea.rows = 4;
    ctxArea.spellcheck = false;
    ctxArea.placeholder = '可直接粘贴案件背景、已有问答、矛盾点、证据线索等；例如：\n威海港口仓库被盗；监控显示案发当晚两名人员从东门进入；证人称 22 时左右看到一名男子推叉车经过；嫌疑人自称在宿舍但基站定位显示其在港区附近停留约 40 分钟。';
    fCtx.appendChild(ctxArea);
    fCtx.appendChild(el('div', 'qt-hint', '本面板不自动读取数据库；可将已有笔录问答、线索、矛盾点等粘贴到此作为生成依据。'));
    secIn.appendChild(fCtx);

    var row2 = el('div', 'qt-row2');
    var fDepth = el('div', 'qt-field');
    fDepth.appendChild(el('div', 'qt-label', '追问深度（层级）'));
    var depthSel = document.createElement('select');
    depthSel.className = 'qt-select';
    var depthOpts = [
      ['1', '1 层（仅主问题）'],
      ['2', '2 层（主问题 + 子追问）'],
      ['3', '3 层（主问题 + 子追问 + 深层追问）']
    ];
    for (var di = 0; di < depthOpts.length; di++) {
      var opt = document.createElement('option');
      opt.value = depthOpts[di][0];
      opt.textContent = depthOpts[di][1];
      depthSel.appendChild(opt);
    }
    depthSel.value = '2';
    fDepth.appendChild(depthSel);
    row2.appendChild(fDepth);

    var fNodes = el('div', 'qt-field');
    fNodes.appendChild(el('div', 'qt-label', '最多节点数（3-30，默认 12）'));
    var nodesInput = document.createElement('input');
    nodesInput.type = 'number';
    nodesInput.min = '3';
    nodesInput.max = '30';
    nodesInput.step = '1';
    nodesInput.value = '12';
    nodesInput.className = 'qt-input qt-num';
    fNodes.appendChild(nodesInput);
    row2.appendChild(fNodes);
    secIn.appendChild(row2);

    var actions = el('div', 'qt-actions');
    var btnRun = el('button', 'qt-btn primary', '生成追问树');
    btnRun.type = 'button';
    var btnClear = el('button', 'qt-btn', '清空');
    btnClear.type = 'button';
    actions.appendChild(btnRun);
    actions.appendChild(btnClear);
    secIn.appendChild(actions);

    var statusLine = el('div', 'qt-status', '就绪：填写追问主题后点击「生成追问树」。');
    secIn.appendChild(statusLine);
    secIn.appendChild(el('div', 'qt-hint', '提示：模型输出仅作办案思路辅助，须人工复核；不得编造事实、证据编号或法条；表情 / 微表情等观察线索只能作为待核实线索，不得据此推断说谎或情绪；超出深度或节点上限的部分会被截断。'));
    root.appendChild(secIn);

    /* 结果区 */
    var resultsBox = el('div', 'qt-results');
    resultsBox.appendChild(el('div', 'qt-empty', '尚未生成。'));
    root.appendChild(resultsBox);

    function setStatus(m, c) { statusLine.textContent = m || ''; statusLine.className = 'qt-status' + (c ? ' ' + c : ''); }

    function resetForCase() {
      st.busy = false;
      st.data = null;
      st.markdown = '';
      st.toggles = [];
      btnRun.disabled = false;
      btnRun.textContent = '生成追问树';
      topicInput.value = '';
      ctxArea.value = '';
      depthSel.value = '2';
      nodesInput.value = '12';
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'qt-empty', '已切换案件，请填写追问主题后点击「生成追问树」。'));
      setStatus('已切换案件（' + clip(st.caseId, 24) + '），就绪。', '');
    }
    st.resetForCase = resetForCase;

    function runBuild() {
      if (st.busy || st.disposed) return;
      var built = buildPayload(st.caseId, {
        topic: topicInput.value,
        contextRaw: ctxArea.value,
        depth: depthSel.value,
        maxNodes: nodesInput.value
      });
      if (built.error) {
        clear(resultsBox);
        resultsBox.appendChild(el('div', 'qt-errbox', built.error));
        setStatus(built.error, 'err');
        try { if (topicInput.focus) topicInput.focus(); } catch (e1) {}
        return;
      }
      var reqCase = String(st.caseId);
      st.busy = true;
      btnRun.disabled = true;
      btnRun.textContent = '生成中…';
      setStatus('正在调用大模型生成案件追问树…', '');
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'qt-empty qt-loading', '正在调用 /qtree/build …'));

      callBuild(built.payload).then(function (res) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '生成追问树';
        if (String(st.caseId) !== reqCase) return; /* 请求期间切换案件：丢弃旧响应 */
        if (!res || !res.ok) {
          st.data = null;
          st.markdown = '';
          clear(resultsBox);
          var msg = explainError(res);
          resultsBox.appendChild(el('div', 'qt-errbox', '生成失败：' + msg));
          setStatus('生成失败：' + msg, 'err');
          return;
        }
        var data = (res.data && typeof res.data === 'object') ? res.data : {};
        st.data = data;
        st.markdown = renderResults(resultsBox, data, st.caseId);
        var nc = data.node_count != null ? data.node_count : 0;
        setStatus('生成完成：共 ' + nc + ' 个节点' + (data.truncated ? '（已截断）' : '') + '。请人工逐条审核后使用。', 'ok');
      });
    }

    btnRun.onclick = runBuild;
    btnClear.onclick = function () {
      if (st.busy) return;
      topicInput.value = '';
      ctxArea.value = '';
      depthSel.value = '2';
      nodesInput.value = '12';
      st.data = null;
      st.markdown = '';
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'qt-empty', '已清空，请填写追问主题后重新生成。'));
      setStatus('已清空输入。', '');
    };

    root.__xzQTree = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') xregisterDetailCleanup(function () { st.disposed = true; });
    return root;
  }

  G.XzQTree = {
    attachCaseDetail: attachCaseDetail,
    build: build,
    state: function () { return { stylesInjected: injected }; },
    /* 纯逻辑（供 Node 自测与其它脚本复用） */
    _core: {
      clampDepth: clampDepth,
      clampMaxNodes: clampMaxNodes,
      buildPayload: buildPayload,
      normalizeTree: normalizeTree,
      treeStats: treeStats,
      buildMarkdown: buildMarkdown,
      explainError: explainError,
      safeFileName: safeFileName
    }
  };
  if (typeof module !== 'undefined' && module.exports) module.exports = G.XzQTree;
})();
