/* innov_swarmpanel.js - 犀照「蜂群专案组（多角色协同研判裁决）」前端面板
 * 挂载：案件详情 → window.XzSwarmPanel.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/swarm/debate'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /swarm/debate -> XzSwarmDebate（只读计算）
 *      请求 { case_id, question?, roles?:[2..6 个], options?:{max_tokens?} }；响应见 c_app/xz_swarmpanel.h
 * 展示：争议问题输入 + 角色多选（默认全选，至少 2 个）+ 运行按钮（primary）；
 *       角色卡片（立场/观点带 refs 标签/质疑/置信度）、裁决区（争议点+各方立场/共识/待核实/下一步）、
 *       引用列表（类型徽章/标题/ref_id/摘要）、「需人工复核」提示、裁决层部分失败提示；
 *       提供「清空 / 复制 JSON / 复制 Markdown / 导出 .md」；错误如实展示后端 message；
 *       加载中 / 错误 / 空态真实显示。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：buildPayload / normalizeResult / normalizeRoles / normalizeDisputes / normalizeCitations /
 *         buildMarkdown / safeFileName 挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzSwarmPanel && G.XzSwarmPanel.attachCaseDetail) return;

  var STYLE_ID = 'xzSwarmPanelStyle';
  var injected = false;
  var DEFAULT_ROLES = ['侦查员', '法医', '痕检技术员', '法制审核', '检察官视角', '辩护律师视角'];
  var CONF_LABEL = { high: '高', medium: '中', low: '低' };
  var CONF_CLS = { high: 'ok', medium: 'warn', low: 'err' };
  var TYPE_LABEL = {
    case: '案件', evidence: '证据', document: '文书', deadline: '期限', event: '事件',
    clue: '线索', session: '询问会话', segment: '询问发言', report: '询问报告', qc: '质检告警',
    conflict: '矛盾', kgconflict: '图谱冲突', person: '人员', property: '财物', world: '现场世界',
    issue: '问题', memory: '记忆', review: '审查记录'
  };
  var TYPE_CLS = {
    case: 'info', evidence: 'ok', document: 'warn', deadline: 'err', event: 'info',
    clue: 'warn', session: 'muted', segment: 'muted', report: 'info', qc: 'err',
    conflict: 'err', kgconflict: 'err', person: 'info', property: 'warn', world: 'info',
    issue: 'err', memory: 'muted', review: 'warn'
  };
  var MAX_ROLES = 6;
  var MAX_POINTS = 6;
  var MAX_CONCERNS = 6;
  var MAX_DISPUTES = 6;
  var MAX_POSITIONS = 6;
  var MAX_LIST = 8;
  var MAX_CITS = 140;
  var MAX_REFS = 8;
  var REVIEW_LINE = '本研判为 AI 辅助生成，须人工复核';

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }

  function typeLabel(t) {
    var k = str(t);
    return TYPE_LABEL[k] ? TYPE_LABEL[k] : (k || '条目');
  }
  function typeCls(t) {
    var k = str(t);
    return TYPE_CLS[k] || 'muted';
  }
  function confNorm(v) {
    var k = trim(v).toLowerCase();
    if (k === 'high' || k === 'medium' || k === 'low') return k;
    if (k.indexOf('高') >= 0) return 'high';
    if (k.indexOf('低') >= 0) return 'low';
    if (k.indexOf('中') >= 0) return 'medium';
    return 'low';
  }
  function confLabel(c) { return CONF_LABEL[c] || '低'; }
  function confCls(c) { return CONF_CLS[c] || 'err'; }

  function normalizeRefs(raw, maxRefs) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    var seen = {};
    for (var i = 0; i < arr.length; i++) {
      var r = typeof arr[i] === 'string' ? trim(arr[i]) : '';
      if (!r || seen[r]) continue;
      seen[r] = true;
      out.push(r);
      if (maxRefs && out.length >= maxRefs) break;
    }
    return out;
  }

  function normalizeStrList(raw, maxN) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var it = arr[i];
      var t = '';
      if (typeof it === 'string') t = trim(it);
      else if (it && typeof it === 'object') t = trim(it.text || it.content || '');
      if (!t) continue;
      out.push(t);
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  function normalizePoints(raw, maxN) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var it = arr[i];
      if (!it || typeof it !== 'object') continue;
      var text = trim(it.text);
      if (!text) continue;
      out.push({ text: text, refs: normalizeRefs(it.refs, MAX_REFS) });
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  function normalizeRoles(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    var seen = {};
    for (var i = 0; i < arr.length; i++) {
      var r = arr[i];
      if (!r || typeof r !== 'object') continue;
      var role = trim(r.role) || trim(r.name) || '未命名角色';
      if (seen[role]) continue;
      seen[role] = true;
      var st = trim(r.stance) || trim(r.position) || '';
      out.push({
        role: role,
        stance: st,
        points: normalizePoints(r.points, MAX_POINTS),
        concerns: normalizeStrList(r.concerns, MAX_CONCERNS),
        confidence: confNorm(r.confidence)
      });
      if (out.length >= MAX_ROLES) break;
    }
    return out;
  }

  function normalizeDisputes(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var d = arr[i];
      if (!d || typeof d !== 'object') continue;
      var topic = trim(d.topic) || trim(d.title) || trim(d.name);
      if (!topic) continue;
      var positions = [];
      var pa = isArr(d.positions) ? d.positions : [];
      for (var k = 0; k < pa.length && positions.length < MAX_POSITIONS; k++) {
        var p = pa[k];
        if (p && typeof p === 'object') {
          var pv = trim(p.view) || trim(p.position) || trim(p.text);
          if (!pv) continue;
          positions.push({ role: trim(p.role) || trim(p.name), view: pv });
        } else if (typeof p === 'string' && trim(p)) {
          positions.push({ role: '', view: trim(p) });
        }
      }
      out.push({ topic: topic, positions: positions, refs: normalizeRefs(d.refs, MAX_REFS) });
      if (out.length >= MAX_DISPUTES) break;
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

  /* 构造请求体：{case_id, question?, roles?[], options?} */
  function buildPayload(opts) {
    opts = opts || {};
    var cid = trim(opts.caseId != null ? opts.caseId : opts.case_id);
    var payload = { case_id: cid };
    var q = trim(opts.question);
    if (q) payload.question = clip(q, 200);
    if (isArr(opts.roles)) {
      var roles = [];
      var seen = {};
      for (var i = 0; i < opts.roles.length; i++) {
        var r = trim(opts.roles[i]);
        if (!r || seen[r]) continue;
        seen[r] = true;
        roles.push(clip(r, 30));
        if (roles.length >= MAX_ROLES) break;
      }
      if (roles.length) payload.roles = roles;
    }
    if (opts.options && typeof opts.options === 'object') {
      var mt = opts.options.max_tokens;
      if (typeof mt === 'number' && isFinite(mt)) {
        var v = Math.floor(mt);
        if (v < 1024) v = 1024;
        if (v > 16384) v = 16384;
        payload.options = { max_tokens: v };
      }
    }
    return payload;
  }

  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'swarm_debate', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'swarm_debate'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '专案组研判失败')
      };
    }
    return {
      ok: true,
      tool: str(d.tool || 'swarm_debate'),
      case_id: str(d.case_id),
      question: str(d.question),
      roles: normalizeRoles(d.roles),
      disputes: normalizeDisputes(d.disputes),
      consensus: normalizeStrList(d.consensus, MAX_LIST),
      to_verify: normalizeStrList(d.to_verify, MAX_LIST),
      next_steps: normalizeStrList(d.next_steps, MAX_LIST),
      citations: normalizeCitations(d.citations),
      candidate_count: typeof d.candidate_count === 'number' ? d.candidate_count : 0,
      summary: str(d.summary),
      ai_enhanced: d.ai_enhanced === true,
      adjudication_ok: d.adjudication_ok !== false,
      ai_error: str(d.ai_error),
      requires_human_review: d.requires_human_review !== false
    };
  }

  function refsMd(refs) {
    var t = '';
    for (var i = 0; i < refs.length; i++) t += ' [' + refs[i] + ']';
    return t;
  }

  function buildMarkdown(data) {
    data = data || {};
    var lines = [];
    var i, j;
    lines.push('# 蜂群专案组研判（多角色协同裁决）');
    lines.push('');
    lines.push('案件：' + (trim(data.case_id) || '（未知）'));
    lines.push('研判问题：' + (trim(data.question) || '（未填写）'));
    if (trim(data.summary)) {
      lines.push('');
      lines.push('## 裁决综述');
      lines.push(trim(data.summary));
    }
    lines.push('');
    lines.push('## 争议点');
    var ds = normalizeDisputes(data.disputes);
    if (!ds.length) lines.push('- （无）');
    for (i = 0; i < ds.length; i++) {
      var d = ds[i];
      lines.push('- ' + d.topic + refsMd(d.refs));
      for (j = 0; j < d.positions.length; j++) {
        var p = d.positions[j];
        lines.push('  - ' + (p.role ? p.role + '：' : '') + p.view);
      }
    }
    lines.push('');
    lines.push('## 共识');
    var cs = normalizeStrList(data.consensus, MAX_LIST);
    if (!cs.length) lines.push('- （无）');
    for (i = 0; i < cs.length; i++) lines.push('- ' + cs[i]);
    lines.push('');
    lines.push('## 待核实');
    var tv = normalizeStrList(data.to_verify, MAX_LIST);
    if (!tv.length) lines.push('- （无）');
    for (i = 0; i < tv.length; i++) lines.push('- ' + tv[i]);
    lines.push('');
    lines.push('## 下一步建议');
    var ns = normalizeStrList(data.next_steps, MAX_LIST);
    if (!ns.length) lines.push('- （无）');
    for (i = 0; i < ns.length; i++) lines.push('- ' + ns[i]);
    lines.push('');
    lines.push('## 各角色研判');
    var roles = normalizeRoles(data.roles);
    if (!roles.length) lines.push('- （无）');
    for (i = 0; i < roles.length; i++) {
      var r = roles[i];
      lines.push('### ' + r.role + '（置信度：' + confLabel(r.confidence) + '）');
      lines.push('立场：' + (r.stance || '（未给出）'));
      if (r.points.length) {
        lines.push('观点：');
        for (j = 0; j < r.points.length; j++) {
          lines.push('- ' + r.points[j].text + refsMd(r.points[j].refs));
        }
      }
      if (r.concerns.length) {
        lines.push('质疑/风险：');
        for (j = 0; j < r.concerns.length; j++) lines.push('- ' + r.concerns[j]);
      }
      lines.push('');
    }
    lines.push('## 引用');
    var cits = normalizeCitations(data.citations);
    if (!cits.length) lines.push('- （无）');
    for (i = 0; i < cits.length; i++) {
      var ct = cits[i];
      lines.push('- [' + ct.type + '] ' + ct.title + '（' + ct.ref_id + '）' + (ct.snippet ? '：' + ct.snippet : ''));
    }
    lines.push('');
    if (data.adjudication_ok === false) {
      lines.push('> 注意：裁决层未返回有效结果（' + (trim(data.ai_error) || '原因未知') + '），以上仅保留各角色真实研判输出。');
      lines.push('');
    }
    lines.push('> ' + REVIEW_LINE);
    lines.push('');
    return lines.join('\n');
  }

  function safeFileName(caseId) {
    var s = String(caseId || 'case').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'case';
    if (s.length > 40) s = s.slice(0, 40);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '蜂群研判_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) +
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
      '.swp-root{margin:6px 0 4px;border:1px solid rgba(20,184,166,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(244,252,250,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.swp-root *{box-sizing:border-box}',
      '.swp-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.swp-title{font-size:14px;font-weight:700}',
      '.swp-sub{font-size:10.5px;color:#7a879f}',
      '.swp-head .swp-btn{margin-left:auto}',
      '.swp-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.swp-input{flex:1 1 260px;min-width:160px;height:32px;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:12px;padding:0 9px;outline:none}',
      '.swp-input:focus{border-color:rgba(20,184,166,.7);box-shadow:0 0 0 2px rgba(20,184,166,.12)}',
      '.swp-roles{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.swp-roles-h{font-size:10.5px;color:#44506a;font-weight:700}',
      '.swp-rolechk{display:inline-flex;align-items:center;gap:3px;font-size:11px;padding:3px 8px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;cursor:pointer;user-select:none}',
      '.swp-rolechk.on{background:rgba(20,184,166,.09);border-color:rgba(20,184,166,.45);color:#0f766e}',
      '.swp-rolechk input{margin:0}',
      '.swp-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.swp-btn:hover{border-color:rgba(20,184,166,.6);color:#0f766e;background:rgba(20,184,166,.06)}',
      '.swp-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.swp-btn.primary{background:linear-gradient(120deg,#0d9488,#14b8a6);border-color:transparent;color:#fff;font-weight:700}',
      '.swp-btn.mini{height:26px;font-size:11px;padding:0 9px}',
      '.swp-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.swp-status.err{color:#a32857}.swp-status.ok{color:#1e7d4f}.swp-status.warn{color:#8a6415}',
      '.swp-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.swp-review{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.swp-partial{font-size:11px;color:#7c2d12;background:rgba(251,146,60,.14);border:1px solid rgba(251,146,60,.45);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.swp-body{display:flex;flex-direction:column;gap:9px}',
      '.swp-summary{font-size:12px;color:#0f3d3a;background:rgba(20,184,166,.08);border:1px solid rgba(20,184,166,.25);border-radius:9px;padding:6px 9px;word-break:break-word;white-space:pre-wrap}',
      '.swp-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.swp-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.swp-badge.info{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.swp-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.swp-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.swp-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.swp-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.swp-sec{display:flex;flex-direction:column;gap:5px}',
      '.swp-sec-h{font-size:11px;font-weight:700;color:#44506a}',
      '.swp-cards{display:flex;flex-direction:column;gap:6px}',
      '.swp-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #14b8a6;border-radius:9px;background:#fbfefd;padding:7px 9px;display:flex;flex-direction:column;gap:5px}',
      '.swp-card.disp{border-left-color:#6366f1;background:#fbfbff}',
      '.swp-card-top{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.swp-role-name{font-size:12.5px;font-weight:800;color:#1b2436}',
      '.swp-stance{font-size:12px;color:#243044;word-break:break-word;white-space:pre-wrap}',
      '.swp-subh{font-size:10.5px;font-weight:700;color:#51607a}',
      '.swp-list{margin:0;padding-left:17px;display:flex;flex-direction:column;gap:3px;font-size:12px}',
      '.swp-list li{word-break:break-word}',
      '.swp-pt{display:flex;flex-direction:column;gap:2px}',
      '.swp-refs{display:flex;gap:4px;flex-wrap:wrap}',
      '.swp-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(20,184,166,.08);border:1px solid rgba(20,184,166,.25);color:#0f766e;word-break:break-all}',
      '.swp-pos{display:flex;gap:5px;font-size:11.5px;align-items:baseline;flex-wrap:wrap}',
      '.swp-pos-role{font-weight:700;color:#3730a3;white-space:nowrap}',
      '.swp-cits{display:flex;flex-direction:column;gap:5px}',
      '.swp-cit{border:1px solid rgba(23,38,74,.08);border-left:3px solid #14b8a6;border-radius:8px;background:#fbfefd;padding:6px 8px;display:flex;flex-direction:column;gap:3px}',
      '.swp-cit-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.swp-cit-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.swp-cit-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.swp-cit-snip{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.swp-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.swp-tip{font-size:10.5px;color:#4a5670}',
      '.swp-hint{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px}',
      '.swp-loading{font-size:11px;color:#0f766e}',
      '.swp-err{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
      '@media(max-width:760px){.swp-root{padding:10px}}'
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

  /* 调用后端：POST /swarm/debate；返回 Promise<规范化结果对象>（不 reject，错误转 ok:false） */
  function run(payload) {
    return new Promise(function (resolve) {
      var p = buildPayload(payload || {});
      if (!p.case_id) {
        resolve({ ok: false, tool: 'swarm_debate', code: 'BAD_REQUEST', message: '尚未绑定案件：请传入 case_id 或先 attachCaseDetail(box, caseId)' });
        return;
      }
      var url = String(apiBase()).replace(/\/+$/, '') + '/swarm/debate';
      var body;
      try { body = JSON.stringify(p); }
      catch (e0) {
        resolve({ ok: false, tool: 'swarm_debate', code: 'BAD_REQUEST', message: '请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)) });
        return;
      }
      function finishHttp(status, okHttp, txt) {
        var o = null;
        try { o = txt ? JSON.parse(txt) : null; } catch (e1) { o = null; }
        if (!okHttp) {
          var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
          resolve({ ok: false, tool: 'swarm_debate', code: 'HTTP_' + status, message: 'HTTP ' + status + '：' + msg });
          return;
        }
        if (!o || typeof o !== 'object') {
          resolve({ ok: false, tool: 'swarm_debate', code: 'BAD_RESPONSE', message: '后端返回不是合法 JSON：' + clip(txt, 200) });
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
            resolve({ ok: false, tool: 'swarm_debate', code: 'NETWORK', message: '请求失败：' + (err && err.message ? err.message : String(err)) });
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
            resolve({ ok: false, tool: 'swarm_debate', code: 'NETWORK', message: '网络错误：无法连接 ' + url });
          };
          xhr.send(body);
        } catch (e3) {
          resolve({ ok: false, tool: 'swarm_debate', code: 'NETWORK', message: '请求失败：' + (e3 && e3.message ? e3.message : String(e3)) });
        }
      }
    });
  }

  /* ================= 面板渲染 ================= */
  function renderRefTags(container, refs) {
    if (!refs || !refs.length) return;
    var box = el('div', 'swp-refs');
    for (var i = 0; i < refs.length; i++) box.appendChild(el('span', 'swp-ref', refs[i]));
    container.appendChild(box);
  }

  function renderListSection(parent, title, items, emptyText) {
    var sec = el('div', 'swp-sec');
    sec.appendChild(el('div', 'swp-sec-h', title + '（' + items.length + ' 条）'));
    if (!items.length) {
      sec.appendChild(el('div', 'swp-empty', emptyText));
    } else {
      var ul = el('ul', 'swp-list');
      for (var i = 0; i < items.length; i++) ul.appendChild(el('li', '', items[i]));
      sec.appendChild(ul);
    }
    parent.appendChild(sec);
  }

  function renderRoleCard(body, r) {
    var card = el('div', 'swp-card');
    var top = el('div', 'swp-card-top');
    top.appendChild(el('span', 'swp-role-name', r.role));
    top.appendChild(el('span', 'swp-badge ' + confCls(r.confidence), '置信度：' + confLabel(r.confidence)));
    card.appendChild(top);
    card.appendChild(el('div', 'swp-stance', r.stance || '（该角色未给出总体立场）'));
    var ptsSec = el('div', 'swp-sec');
    ptsSec.appendChild(el('div', 'swp-subh', '观点（' + r.points.length + ' 条）'));
    if (!r.points.length) {
      ptsSec.appendChild(el('div', 'swp-empty', '未给出可展示的观点。'));
    } else {
      var ul = el('ul', 'swp-list');
      for (var i = 0; i < r.points.length; i++) {
        var li = el('li', 'swp-pt');
        li.appendChild(el('span', '', r.points[i].text));
        if (r.points[i].refs.length) renderRefTags(li, r.points[i].refs);
        ul.appendChild(li);
      }
      ptsSec.appendChild(ul);
    }
    card.appendChild(ptsSec);
    var cSec = el('div', 'swp-sec');
    cSec.appendChild(el('div', 'swp-subh', '质疑/风险（' + r.concerns.length + ' 条）'));
    if (!r.concerns.length) {
      cSec.appendChild(el('div', 'swp-empty', '未给出质疑/风险。'));
    } else {
      var cul = el('ul', 'swp-list');
      for (var j = 0; j < r.concerns.length; j++) cul.appendChild(el('li', '', r.concerns[j]));
      cSec.appendChild(cul);
    }
    card.appendChild(cSec);
    body.appendChild(card);
  }

  function renderDisputes(body, disputes) {
    var sec = el('div', 'swp-sec');
    sec.appendChild(el('div', 'swp-sec-h', '争议点（' + disputes.length + ' 条）'));
    if (!disputes.length) {
      sec.appendChild(el('div', 'swp-empty', '未识别到争议点（或裁决层未返回有效结果）。'));
    } else {
      var wrap = el('div', 'swp-cards');
      for (var i = 0; i < disputes.length; i++) {
        (function (d) {
          var card = el('div', 'swp-card disp');
          var top = el('div', 'swp-card-top');
          top.appendChild(el('span', 'swp-role-name', d.topic));
          card.appendChild(top);
          if (d.positions.length) {
            for (var k = 0; k < d.positions.length; k++) {
              var pos = el('div', 'swp-pos');
              if (d.positions[k].role) pos.appendChild(el('span', 'swp-pos-role', d.positions[k].role + '：'));
              pos.appendChild(el('span', '', d.positions[k].view));
              card.appendChild(pos);
            }
          } else {
            card.appendChild(el('div', 'swp-empty', '未列出各方立场。'));
          }
          if (d.refs.length) renderRefTags(card, d.refs);
          wrap.appendChild(card);
        })(disputes[i]);
      }
      sec.appendChild(wrap);
    }
    body.appendChild(sec);
  }

  function renderCitations(body, cits) {
    var wrap = el('div', 'swp-sec');
    wrap.appendChild(el('div', 'swp-sec-h', '引用（' + cits.length + ' 条，ref_id 均来自本案真实候选数据）'));
    if (!cits.length) {
      wrap.appendChild(el('div', 'swp-empty', '无引用：模型未给出可追溯到本案候选数据的 ref_id（编造引用已被后端剔除）。'));
    } else {
      var list = el('div', 'swp-cits');
      for (var i = 0; i < cits.length; i++) {
        (function (c) {
          var card = el('div', 'swp-cit');
          var top = el('div', 'swp-cit-top');
          top.appendChild(el('span', 'swp-badge ' + typeCls(c.type), typeLabel(c.type)));
          top.appendChild(el('span', 'swp-cit-title', c.title));
          card.appendChild(top);
          card.appendChild(el('div', 'swp-cit-ref', c.ref_id));
          if (c.snippet) card.appendChild(el('div', 'swp-cit-snip', c.snippet));
          list.appendChild(card);
        })(cits[i]);
      }
      wrap.appendChild(list);
    }
    body.appendChild(wrap);
  }

  function renderResult(box, d, caseId) {
    clear(box);

    box.appendChild(el('div', 'swp-review',
      '需人工复核：本研判由大模型基于本案真实数据（候选 ' + (d.candidate_count || 0) + ' 条，引用 ' +
      (d.citations ? d.citations.length : 0) + ' 条，角色 ' + (d.roles ? d.roles.length : 0) +
      ' 个）分两阶段生成，ref_id 可回库核对；仅作办案辅助，须办案人员逐条复核，不得直接作为结论。'));

    if (d.adjudication_ok === false) {
      box.appendChild(el('div', 'swp-partial',
        '裁决层未返回有效结果：' + (d.ai_error || '原因未知') + '。以下仅保留各角色真实研判输出，争议/共识/待核实/下一步为空，未编造任何裁决。'));
    }

    var body = el('div', 'swp-body');

    var head = el('div', 'swp-sec');
    head.appendChild(el('div', 'swp-sec-h', '研判问题'));
    head.appendChild(el('div', 'swp-stance', d.question || '（未填写）'));
    if (d.summary) head.appendChild(el('div', 'swp-summary', '裁决综述：' + d.summary));
    var badges = el('div', 'swp-badges');
    badges.appendChild(el('span', 'swp-badge info', 'tool=' + (d.tool || 'swarm_debate')));
    badges.appendChild(el('span', 'swp-badge muted', '候选 ' + (d.candidate_count || 0) + ' 条'));
    badges.appendChild(el('span', 'swp-badge ok', '引用 ' + d.citations.length + ' 条'));
    badges.appendChild(el('span', 'swp-badge ' + (d.adjudication_ok ? 'ok' : 'warn'), d.adjudication_ok ? '两阶段大模型' : '仅角色层'));
    if (d.requires_human_review) badges.appendChild(el('span', 'swp-badge warn', '需人工复核'));
    head.appendChild(badges);
    body.appendChild(head);

    /* 裁决区 */
    renderDisputes(body, d.disputes);
    renderListSection(body, '共识', d.consensus, '裁决层未返回共识条目。');
    renderListSection(body, '待核实', d.to_verify, '裁决层未返回待核实事项。');
    renderListSection(body, '下一步建议', d.next_steps, '裁决层未返回下一步建议。');

    /* 角色卡片 */
    var rsec = el('div', 'swp-sec');
    rsec.appendChild(el('div', 'swp-sec-h', '各角色研判（' + d.roles.length + ' 个角色）'));
    if (!d.roles.length) {
      rsec.appendChild(el('div', 'swp-empty', '模型未返回有效角色研判。'));
    } else {
      var rcards = el('div', 'swp-cards');
      for (var i = 0; i < d.roles.length; i++) renderRoleCard(rcards, d.roles[i]);
      rsec.appendChild(rcards);
    }
    body.appendChild(rsec);

    renderCitations(body, d.citations);
    box.appendChild(body);
    return buildMarkdown(d);
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.swp-root') : null;
    if (existing && existing.__xzSWP) {
      var old = existing.__xzSWP;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.result.appendChild(el('div', 'swp-empty', '已切换到案件 ' + cid + '，请重新运行专案组研判。'));
        old.status.className = 'swp-status';
        old.status.textContent = '';
        old.lastData = null;
        old.syncTools();
      }
      return existing;
    }

    var root = el('div', 'swp-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, disposed: false, lastData: null,
      questionInput: null, roleChecks: [], runBtn: null, btnClear: null,
      btnCopyJson: null, btnCopyMd: null, btnExport: null,
      status: null, result: null, tip: null
    };

    var head = el('div', 'swp-head');
    head.appendChild(el('b', 'swp-title', '蜂群专案组（多角色协同研判裁决）'));
    head.appendChild(el('span', 'swp-sub', '只读汇总本案真实数据；两阶段大模型（角色研判→主持裁决），引用 ref_id 可回库核对'));
    var btnClear = el('button', 'swp-btn', '清空');
    btnClear.type = 'button';
    head.appendChild(btnClear);
    root.appendChild(head);

    var qrow = el('div', 'swp-row');
    var qInput = document.createElement('input');
    qInput.type = 'text';
    qInput.className = 'swp-input';
    qInput.placeholder = '本次争议主题/研判问题（可选，如：现有证据是否足以移送审查起诉？）';
    qrow.appendChild(qInput);
    root.appendChild(qrow);

    var roleRow = el('div', 'swp-roles');
    roleRow.appendChild(el('span', 'swp-roles-h', '角色（多选，至少 2 个，最多 ' + MAX_ROLES + ' 个）：'));
    var checks = [];
    for (var i = 0; i < DEFAULT_ROLES.length; i++) {
      (function (rname) {
        var lab = el('label', 'swp-rolechk on');
        var cb = document.createElement('input');
        cb.type = 'checkbox';
        cb.value = rname;
        cb.checked = true;
        cb.onchange = function () {
          if (cb.checked) lab.className = 'swp-rolechk on';
          else lab.className = 'swp-rolechk';
        };
        lab.appendChild(cb);
        lab.appendChild(document.createTextNode(rname));
        roleRow.appendChild(lab);
        checks.push({ role: rname, input: cb, label: lab });
      })(DEFAULT_ROLES[i]);
    }
    root.appendChild(roleRow);

    var brow = el('div', 'swp-row swp-tools');
    var runBtn = el('button', 'swp-btn primary', '运行专案组研判');
    runBtn.type = 'button';
    var btnCopyJson = el('button', 'swp-btn mini', '复制 JSON');
    btnCopyJson.type = 'button';
    var btnCopyMd = el('button', 'swp-btn mini', '复制 Markdown');
    btnCopyMd.type = 'button';
    var btnExport = el('button', 'swp-btn mini', '导出 .md');
    btnExport.type = 'button';
    var tip = el('span', 'swp-tip', '');
    brow.appendChild(runBtn);
    brow.appendChild(btnCopyJson);
    brow.appendChild(btnCopyMd);
    brow.appendChild(btnExport);
    brow.appendChild(tip);
    root.appendChild(brow);

    var status = el('div', 'swp-status');
    root.appendChild(status);

    var result = el('div', 'swp-result');
    result.appendChild(el('div', 'swp-empty', '点击「运行专案组研判」：后端只读汇总本案真实数据（案件/证据/文书/期限/事件/线索/问题/矛盾等），先由各角色独立研判，再由主持裁决层汇总争议、共识、待核实与下一步，并回填可核对引用。'));
    root.appendChild(result);
    root.appendChild(el('div', 'swp-hint', '本研判为 AI 辅助生成，仅作办案辅助，须办案人员人工复核；不编造证据/日期/法条，不作定罪/量刑/情绪测谎结论。'));

    st.questionInput = qInput;
    st.roleChecks = checks;
    st.runBtn = runBtn;
    st.btnClear = btnClear;
    st.btnCopyJson = btnCopyJson;
    st.btnCopyMd = btnCopyMd;
    st.btnExport = btnExport;
    st.status = status;
    st.result = result;
    st.tip = tip;

    st.syncTools = function () {
      var has = !!st.lastData && !st.busy;
      btnCopyJson.disabled = !has;
      btnCopyMd.disabled = !has;
      btnExport.disabled = !has;
    };

    function setBusy(b) {
      st.busy = b;
      runBtn.disabled = !!b;
      qInput.disabled = !!b;
      for (var k = 0; k < checks.length; k++) checks[k].input.disabled = !!b;
      st.syncTools();
    }

    function selectedRoles() {
      var out = [];
      for (var k = 0; k < checks.length; k++) {
        if (checks[k].input.checked) out.push(checks[k].role);
      }
      return out;
    }

    function doRun() {
      if (st.busy) return;
      if (!st.caseId) {
        status.className = 'swp-status err';
        status.textContent = '尚未绑定案件：请先 attachCaseDetail(box, caseId)。';
        return;
      }
      var roles = selectedRoles();
      if (roles.length < 2) {
        status.className = 'swp-status err';
        status.textContent = '请至少选择 2 个角色（当前 ' + roles.length + ' 个）。';
        return;
      }
      var question = trim(qInput.value);
      setBusy(true);
      clear(result);
      st.lastData = null;
      status.className = 'swp-status';
      status.textContent = '研判中…（两阶段大模型：角色独立研判 + 主持裁决，只读汇总本案真实数据，稍候）';
      result.appendChild(el('div', 'swp-loading', '正在只读汇总本案真实数据并调用大模型进行多角色协同研判…'));
      st.tip.textContent = '';
      run({ caseId: st.caseId, question: question, roles: roles }).then(function (d) {
        if (st.disposed) return;
        setBusy(false);
        if (d && d.ok) {
          st.lastData = d;
          renderResult(result, d, st.caseId);
          if (d.adjudication_ok) {
            status.className = 'swp-status ok';
            status.textContent = '研判完成：角色 ' + d.roles.length + ' 个，争议点 ' + d.disputes.length + ' 条，可追溯引用 ' +
              d.citations.length + ' 条（候选 ' + (d.candidate_count || 0) + ' 条）；须人工复核。';
          } else {
            status.className = 'swp-status warn';
            status.textContent = '角色研判完成，但裁决层未返回有效结果（已保留真实角色输出，未编造裁决）；引用 ' +
              d.citations.length + ' 条；须人工复核。';
          }
          st.syncTools();
        } else {
          st.lastData = null;
          clear(result);
          var msg = (d && d.message) ? d.message : '专案组研判失败';
          result.appendChild(el('div', 'swp-err', msg + (d && d.code ? '（' + d.code + '）' : '')));
          status.className = 'swp-status err';
          status.textContent = '研判失败：' + msg;
          st.syncTools();
        }
      });
    }

    runBtn.onclick = doRun;
    qInput.onkeydown = function (ev) {
      ev = ev || (typeof event !== 'undefined' ? event : null);
      if (ev && (ev.key === 'Enter' || ev.keyCode === 13)) {
        if (ev.preventDefault) ev.preventDefault();
        doRun();
      }
    };
    btnClear.onclick = function () {
      if (st.busy) return;
      st.lastData = null;
      clear(result);
      result.appendChild(el('div', 'swp-empty', '已清空，请重新运行专案组研判。'));
      qInput.value = '';
      status.className = 'swp-status';
      status.textContent = '';
      st.tip.textContent = '';
      st.syncTools();
    };
    btnCopyMd.onclick = function () {
      if (!st.lastData) return;
      var md = buildMarkdown(st.lastData);
      copyText(md, function (ok) {
        st.tip.textContent = ok ? '已复制 Markdown 到剪贴板。' : '复制失败：当前环境不支持剪贴板，请使用「导出 .md」。';
      });
    };
    btnExport.onclick = function () {
      if (!st.lastData) return;
      var md = buildMarkdown(st.lastData);
      var ok = exportMd(safeFileName(st.caseId || st.lastData.case_id), md);
      st.tip.textContent = ok ? '已开始导出 .md 文件。' : '导出失败：当前环境不支持文件下载。';
    };
    btnCopyJson.onclick = function () {
      if (!st.lastData) return;
      var js = '';
      try { js = JSON.stringify(st.lastData, null, 2); } catch (e) { js = ''; }
      copyText(js, function (ok) {
        st.tip.textContent = ok ? '已复制 JSON 到剪贴板。' : '复制失败：当前环境不支持剪贴板。';
      });
    };
    st.syncTools();

    root.__xzSWP = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    run: run,
    state: function () { return { stylesInjected: injected, defaultRoles: DEFAULT_ROLES.slice(0) }; },
    _core: {
      DEFAULT_ROLES: DEFAULT_ROLES,
      buildPayload: buildPayload,
      normalizeResult: normalizeResult,
      normalizeRoles: normalizeRoles,
      normalizeDisputes: normalizeDisputes,
      normalizeCitations: normalizeCitations,
      normalizeStrList: normalizeStrList,
      normalizeRefs: normalizeRefs,
      buildMarkdown: buildMarkdown,
      safeFileName: safeFileName,
      typeLabel: typeLabel,
      typeCls: typeCls,
      confNorm: confNorm
    }
  };
  G.XzSwarmPanel = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
