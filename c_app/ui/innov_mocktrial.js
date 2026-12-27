/* innov_mocktrial.js - 犀照「审查预演 / 质证沙盘（大模型模拟检方·辩方·法官视角 · 真实数据引用）」前端面板
 * 挂载：案件详情 → window.XzMockTrial.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/mocktrial/run'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /mocktrial/run -> XzMockTrial（只读计算）
 *      请求 { case_id, focus? }；响应见 c_app/xz_mocktrial.h
 * 展示：合规提示（模拟演练 · 非结论 · 须人工复核）、检方/辩方/法官三视角分区
 *       （观点/引用/强弱徽章/质证依据/争议焦点/归纳/建议）、薄弱点与补强卡片
 *       （优先级/原因/补强建议/refs）、summary、citations、复制/导出；
 *       加载/错误/空态真实显示；错误如实展示后端 message。
 * 合规：仅作审查演练、薄弱点发现与补强建议；不显示/不生成定罪量刑结论。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：buildPayload / normalizeResult / normalize* / buildMarkdown / safeFileName 挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzMockTrial && G.XzMockTrial.attachCaseDetail) return;

  var STYLE_ID = 'xzMockTrialStyle';
  var injected = false;
  var TYPE_LABEL = {
    case: '案件', evidence: '证据', document: '文书', deadline: '期限', world: '现场世界',
    annotation: '现场锚点', clue: '线索', issue: '问题', memory: '记忆', conflict: '矛盾',
    person: '人员', property: '财物', event: '事件', finding: '巡检发现', report: '询问报告',
    session: '询问会话', segment: '询问转写', qc: '质检告警', kgconflict: '图谱冲突', review: '审查修正'
  };
  var TYPE_CLS = {
    case: 'info', evidence: 'ok', document: 'warn', deadline: 'err', world: 'info',
    annotation: 'ok', clue: 'warn', issue: 'err', memory: 'muted', conflict: 'err',
    person: 'info', property: 'warn', event: 'info', finding: 'warn', report: 'muted',
    session: 'info', segment: 'muted', qc: 'err', kgconflict: 'err', review: 'warn'
  };
  var STRENGTH_LABEL = { strong: '强', medium: '中', weak: '弱' };
  var STRENGTH_CLS = { strong: 'ok', medium: 'warn', weak: 'err' };
  var PRIORITY_LABEL = { high: '高优先', medium: '中优先', low: '低优先' };
  var PRIORITY_CLS = { high: 'err', medium: 'warn', low: 'muted' };
  var MAX_CITS = 100;
  var DISCLAIMER = '本预演为 AI 辅助审查演练，不构成法律意见/定罪量刑结论';
  var COMPLIANCE_LINE = '模拟演练 · 非结论 · 须人工复核';

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }

  function typeLabel(t) { var k = str(t); return TYPE_LABEL[k] ? TYPE_LABEL[k] : (k || '条目'); }
  function typeCls(t) { var k = str(t); return TYPE_CLS[k] || 'muted'; }

  function normStrength(v) {
    var s = String(v == null ? '' : v).toLowerCase();
    if (s === 'strong' || s === 'high') return 'strong';
    if (s === 'medium' || s === 'mid') return 'medium';
    if (s === 'weak' || s === 'low') return 'weak';
    return 'weak';
  }
  function normPriority(v) {
    var s = String(v == null ? '' : v).toLowerCase();
    if (s === 'high' || s === 'urgent') return 'high';
    if (s === 'low') return 'low';
    if (s === 'medium' || s === 'mid') return 'medium';
    return 'medium';
  }
  function strengthLabel(v) { return STRENGTH_LABEL[normStrength(v)]; }
  function strengthCls(v) { return STRENGTH_CLS[normStrength(v)]; }
  function priorityLabel(v) { return PRIORITY_LABEL[normPriority(v)]; }
  function priorityCls(v) { return PRIORITY_CLS[normPriority(v)]; }

  /* refs 规范化：只保留非空字符串、去重、最多 maxRefs 个 */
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

  /* 字符串数组规范化：项可为 string 或 {text} */
  function normalizeStrings(raw, maxN) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var it = arr[i];
      var v = '';
      if (typeof it === 'string') v = trim(it);
      else if (it && typeof it === 'object') v = trim(it.text != null ? it.text : it.content);
      if (!v) continue;
      out.push(v);
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  /* 检方 arguments：{point, refs, strength} */
  function normalizeArgs(raw, maxN) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var it = arr[i];
      if (!it || typeof it !== 'object') continue;
      var point = trim(it.point != null ? it.point : it.text);
      if (!point) continue;
      out.push({ point: point, refs: normalizeRefs(it.refs, 8), strength: normStrength(it.strength) });
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  /* 辩方 challenges：{point, refs, basis, strength} */
  function normalizeChallenges(raw, maxN) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var it = arr[i];
      if (!it || typeof it !== 'object') continue;
      var point = trim(it.point != null ? it.point : it.text);
      if (!point) continue;
      out.push({
        point: point,
        refs: normalizeRefs(it.refs, 8),
        basis: trim(it.basis != null ? it.basis : it.reason),
        strength: normStrength(it.strength)
      });
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  /* 法官 findings：{text, refs} */
  function normalizeFindings(raw, maxN) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var it = arr[i];
      if (!it || typeof it !== 'object') continue;
      var text = trim(it.text != null ? it.text : it.point);
      if (!text) continue;
      out.push({ text: text, refs: normalizeRefs(it.refs, 8) });
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  /* 薄弱点：{issue, why_weak, how_to_strengthen, priority, refs} */
  function normalizeWeaknesses(raw, maxN) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var it = arr[i];
      if (!it || typeof it !== 'object') continue;
      var issue = trim(it.issue != null ? it.issue : it.weak_point);
      if (!issue) continue;
      out.push({
        issue: issue,
        why_weak: trim(it.why_weak != null ? it.why_weak : it.why),
        how_to_strengthen: trim(it.how_to_strengthen != null ? it.how_to_strengthen : it.suggestion),
        priority: normPriority(it.priority),
        refs: normalizeRefs(it.refs, 8)
      });
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  function normalizeProsecutor(o) {
    o = o && typeof o === 'object' ? o : {};
    return {
      arguments: normalizeArgs(o.arguments, 10),
      weak_points: normalizeStrings(o.weak_points, 10)
    };
  }
  function normalizeDefense(o) {
    o = o && typeof o === 'object' ? o : {};
    return {
      challenges: normalizeChallenges(o.challenges, 10),
      admissions: normalizeStrings(o.admissions, 10)
    };
  }
  function normalizeJudge(o) {
    o = o && typeof o === 'object' ? o : {};
    return {
      issues: normalizeStrings(o.issues, 10),
      findings: normalizeFindings(o.findings, 10),
      suggestions: normalizeStrings(o.suggestions, 10)
    };
  }

  /* citations 规范化：按 ref_id 去重；type/title/snippet 来自后端真实候选回填 */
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

  /* 构造请求体：{case_id, focus?}（focus 为空时省略） */
  function buildPayload(opts) {
    opts = opts || {};
    var cid = trim(opts.caseId != null ? opts.caseId : opts.case_id);
    var focus = trim(opts.focus);
    var payload = { case_id: cid };
    if (focus) payload.focus = clip(focus, 200);
    return payload;
  }

  /* 规范化后端响应（缺省字段补安全默认值，不做任何伪造） */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'mocktrial', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'mocktrial'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '审查预演失败')
      };
    }
    return {
      ok: true,
      tool: str(d.tool || 'mocktrial'),
      case_id: str(d.case_id),
      focus: str(d.focus),
      prosecutor: normalizeProsecutor(d.prosecutor),
      defense: normalizeDefense(d.defense),
      judge: normalizeJudge(d.judge),
      weaknesses: normalizeWeaknesses(d.weaknesses, 12),
      summary: str(d.summary),
      citations: normalizeCitations(d.citations),
      candidate_count: typeof d.candidate_count === 'number' ? d.candidate_count : 0,
      ai_enhanced: d.ai_enhanced !== false,
      ai_error: str(d.ai_error),
      requires_human_review: d.requires_human_review !== false,
      disclaimer: str(d.disclaimer) || DISCLAIMER
    };
  }

  function refsMd(refs) {
    var t = '';
    for (var i = 0; i < refs.length; i++) t += ' [' + refs[i] + ']';
    return t;
  }

  /* 由结构化字段拼 Markdown（供复制/导出） */
  function buildMarkdown(data) {
    data = data || {};
    var d = normalizeResult({ ok: true, tool: data.tool || 'mocktrial', case_id: data.case_id, focus: data.focus,
      prosecutor: data.prosecutor, defense: data.defense, judge: data.judge, weaknesses: data.weaknesses,
      summary: data.summary, citations: data.citations, candidate_count: data.candidate_count,
      ai_enhanced: data.ai_enhanced, ai_error: data.ai_error, requires_human_review: data.requires_human_review,
      disclaimer: data.disclaimer });
    var lines = [];
    var i, it;
    lines.push('# 审查预演 / 质证沙盘（模拟演练 · 非结论）');
    lines.push('');
    lines.push('- 案件：' + (d.case_id || '（未知）'));
    lines.push('- 关注焦点：' + (d.focus || '（未指定）'));
    lines.push('- 合规声明：' + d.disclaimer + '；' + COMPLIANCE_LINE);
    lines.push('');
    lines.push('## 检方（控方）举证');
    lines.push('### 举证要点');
    if (!d.prosecutor.arguments.length) lines.push('- （无）');
    for (i = 0; i < d.prosecutor.arguments.length; i++) {
      it = d.prosecutor.arguments[i];
      lines.push('- [' + strengthLabel(it.strength) + '] ' + it.point + refsMd(it.refs));
    }
    lines.push('### 控方薄弱点');
    if (!d.prosecutor.weak_points.length) lines.push('- （无）');
    for (i = 0; i < d.prosecutor.weak_points.length; i++) lines.push('- ' + d.prosecutor.weak_points[i]);
    lines.push('');
    lines.push('## 辩方质证');
    lines.push('### 质证意见');
    if (!d.defense.challenges.length) lines.push('- （无）');
    for (i = 0; i < d.defense.challenges.length; i++) {
      it = d.defense.challenges[i];
      lines.push('- [' + strengthLabel(it.strength) + '] ' + it.point +
        (it.basis ? '（依据：' + it.basis + '）' : '') + refsMd(it.refs));
    }
    lines.push('### 辩方认可的事实');
    if (!d.defense.admissions.length) lines.push('- （无）');
    for (i = 0; i < d.defense.admissions.length; i++) lines.push('- ' + d.defense.admissions[i]);
    lines.push('');
    lines.push('## 法官归纳');
    lines.push('### 争议焦点');
    if (!d.judge.issues.length) lines.push('- （无）');
    for (i = 0; i < d.judge.issues.length; i++) lines.push('- ' + d.judge.issues[i]);
    lines.push('### 事实/程序归纳（非裁判结论）');
    if (!d.judge.findings.length) lines.push('- （无）');
    for (i = 0; i < d.judge.findings.length; i++) {
      it = d.judge.findings[i];
      lines.push('- ' + it.text + refsMd(it.refs));
    }
    lines.push('### 需补充查明或完善事项');
    if (!d.judge.suggestions.length) lines.push('- （无）');
    for (i = 0; i < d.judge.suggestions.length; i++) lines.push('- ' + d.judge.suggestions[i]);
    lines.push('');
    lines.push('## 薄弱点与补强');
    if (!d.weaknesses.length) lines.push('- （无）');
    for (i = 0; i < d.weaknesses.length; i++) {
      it = d.weaknesses[i];
      lines.push('- 【' + priorityLabel(it.priority) + '】' + it.issue);
      if (it.why_weak) lines.push('  - 为何薄弱：' + it.why_weak);
      if (it.how_to_strengthen) lines.push('  - 补强建议：' + it.how_to_strengthen);
      if (it.refs.length) lines.push('  - 引用：' + it.refs.join('、'));
    }
    lines.push('');
    lines.push('## 预演总结（仅审查预演，不构成结论）');
    lines.push(d.summary || '（无）');
    lines.push('');
    lines.push('## 引用');
    if (!d.citations.length) lines.push('- （无）');
    for (i = 0; i < d.citations.length; i++) {
      var ct = d.citations[i];
      lines.push('- [' + ct.type + '] ' + ct.title + '（' + ct.ref_id + '）' + (ct.snippet ? '：' + ct.snippet : ''));
    }
    lines.push('');
    lines.push('> ' + COMPLIANCE_LINE + '：' + DISCLAIMER + '。');
    lines.push('');
    return lines.join('\n');
  }

  /* 安全文件名：审查预演_<caseId>_<YYYYMMDD_HHMM>.md */
  function safeFileName(caseId) {
    var s = String(caseId || 'case').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'case';
    if (s.length > 40) s = s.slice(0, 40);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '审查预演_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) +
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
      '.mt-root{margin:6px 0 4px;border:1px solid rgba(139,92,246,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(249,247,255,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.mt-root *{box-sizing:border-box}',
      '.mt-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.mt-title{font-size:14px;font-weight:700}',
      '.mt-sub{font-size:10.5px;color:#7a879f}',
      '.mt-head .mt-btn{margin-left:auto}',
      '.mt-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.mt-input{flex:1 1 240px;min-width:160px;height:32px;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:12px;padding:0 9px;outline:none}',
      '.mt-input:focus{border-color:rgba(139,92,246,.7);box-shadow:0 0 0 2px rgba(139,92,246,.12)}',
      '.mt-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.mt-btn:hover{border-color:rgba(139,92,246,.6);color:#5b21b6;background:rgba(139,92,246,.06)}',
      '.mt-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.mt-btn.primary{background:linear-gradient(120deg,#7c3aed,#8b5cf6);border-color:transparent;color:#fff;font-weight:700}',
      '.mt-btn.mini{height:26px;font-size:11px;padding:0 9px}',
      '.mt-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.mt-status.err{color:#a32857}.mt-status.ok{color:#1e7d4f}',
      '.mt-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.mt-comp{font-size:11px;font-weight:700;color:#7c2d12;background:rgba(251,146,60,.16);border:1px solid rgba(251,146,60,.5);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.mt-warn{font-size:11px;color:#8a6415;background:rgba(255,196,102,.16);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.mt-body{display:flex;flex-direction:column;gap:9px}',
      '.mt-sec{display:flex;flex-direction:column;gap:5px;border:1px solid rgba(23,38,74,.08);border-radius:10px;padding:7px 9px;background:rgba(255,255,255,.7)}',
      '.mt-sec.pros{border-left:3px solid #2563eb}',
      '.mt-sec.def{border-left:3px solid #db2777}',
      '.mt-sec.judge{border-left:3px solid #7c3aed}',
      '.mt-sec.weak{border-left:3px solid #dc2626;background:#fffafa}',
      '.mt-sec-h{font-size:12px;font-weight:800;color:#374151;display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.mt-sub-h{font-size:11px;font-weight:700;color:#44506a;margin-top:2px}',
      '.mt-card{border:1px solid rgba(23,38,74,.08);border-radius:8px;background:#fbfbff;padding:6px 8px;display:flex;flex-direction:column;gap:4px}',
      '.mt-card.weak-card{background:#fff;border-left:3px solid #ef4444}',
      '.mt-card-text{font-size:12px;word-break:break-word}',
      '.mt-card-sub{font-size:11px;color:#4a5670;word-break:break-word}',
      '.mt-weak-issue{display:flex;gap:6px;align-items:flex-start;flex-wrap:wrap}',
      '.mt-weak-title{font-size:12px;font-weight:700;word-break:break-word;flex:1 1 200px}',
      '.mt-refs{display:flex;gap:4px;flex-wrap:wrap}',
      '.mt-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(139,92,246,.08);border:1px solid rgba(139,92,246,.22);color:#5b21b6;word-break:break-all}',
      '.mt-list{margin:0;padding-left:18px;display:flex;flex-direction:column;gap:3px;font-size:12px}',
      '.mt-list li{word-break:break-word}',
      '.mt-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.mt-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.mt-badge.info{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.mt-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.mt-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.mt-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.mt-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.mt-summary{font-size:12px;color:#3730a3;background:rgba(99,102,241,.07);border:1px solid rgba(99,102,241,.22);border-radius:8px;padding:6px 9px;word-break:break-word;white-space:pre-wrap}',
      '.mt-cits{display:flex;flex-direction:column;gap:5px}',
      '.mt-cit{border:1px solid rgba(23,38,74,.08);border-left:3px solid #7c3aed;border-radius:8px;background:#fbfbff;padding:6px 8px;display:flex;flex-direction:column;gap:3px}',
      '.mt-cit-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.mt-cit-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.mt-cit-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.mt-cit-snip{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.mt-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.mt-tip{font-size:10.5px;color:#4a5670}',
      '.mt-hint{font-size:10px;color:#7c2d12;background:rgba(251,146,60,.12);border:1px solid rgba(251,146,60,.4);border-radius:8px;padding:4px 8px}',
      '.mt-loading{font-size:11px;color:#5b21b6}',
      '.mt-err{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
      '@media(max-width:760px){.mt-root{padding:10px}}'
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

  /* 调用后端预演接口：POST /mocktrial/run；返回 Promise<规范化结果对象>（不 reject，错误转 ok:false） */
  function run(opts) {
    return new Promise(function (resolve) {
      var payload = buildPayload(opts);
      if (!payload.case_id) {
        resolve({ ok: false, tool: 'mocktrial', code: 'BAD_REQUEST', message: '尚未绑定案件：请先 attachCaseDetail(box, caseId) 或传入 caseId' });
        return;
      }
      var url = String(apiBase()).replace(/\/+$/, '') + '/mocktrial/run';
      var body;
      try { body = JSON.stringify(payload); }
      catch (e0) {
        resolve({ ok: false, tool: 'mocktrial', code: 'BAD_REQUEST', message: '请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)) });
        return;
      }
      function finishHttp(status, okHttp, txt) {
        var o = null;
        try { o = txt ? JSON.parse(txt) : null; } catch (e1) { o = null; }
        if (!okHttp) {
          var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
          resolve({ ok: false, tool: 'mocktrial', code: 'HTTP_' + status, message: 'HTTP ' + status + '：' + msg });
          return;
        }
        if (!o || typeof o !== 'object') {
          resolve({ ok: false, tool: 'mocktrial', code: 'BAD_RESPONSE', message: '后端返回不是合法 JSON：' + clip(txt, 200) });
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
            resolve({ ok: false, tool: 'mocktrial', code: 'NETWORK', message: '请求失败：' + (err && err.message ? err.message : String(err)) });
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
            resolve({ ok: false, tool: 'mocktrial', code: 'NETWORK', message: '网络错误：无法连接 ' + url });
          };
          xhr.send(body);
        } catch (e3) {
          resolve({ ok: false, tool: 'mocktrial', code: 'NETWORK', message: '请求失败：' + (e3 && e3.message ? e3.message : String(e3)) });
        }
      }
    });
  }

  /* ================= 面板渲染 ================= */
  function renderRefTags(container, refs) {
    if (!refs || !refs.length) return;
    var box = el('div', 'mt-refs');
    for (var i = 0; i < refs.length; i++) box.appendChild(el('span', 'mt-ref', refs[i]));
    container.appendChild(box);
  }

  function renderBulletList(parent, title, items, emptyText) {
    parent.appendChild(el('div', 'mt-sub-h', title + '（' + items.length + ' 条）'));
    if (!items.length) {
      parent.appendChild(el('div', 'mt-empty', emptyText));
      return;
    }
    var ul = el('ul', 'mt-list');
    for (var i = 0; i < items.length; i++) ul.appendChild(el('li', '', items[i]));
    parent.appendChild(ul);
  }

  function renderCitations(box, cits) {
    var wrap = el('div', 'mt-sec');
    wrap.appendChild(el('div', 'mt-sec-h', '引用（' + cits.length + ' 条，ref_id 均来自本案真实候选数据）'));
    if (!cits.length) {
      wrap.appendChild(el('div', 'mt-empty', '无引用：模型未给出可追溯到本案候选数据的条目（编造 ref_id 已被剔除）。'));
    } else {
      var list = el('div', 'mt-cits');
      for (var i = 0; i < cits.length; i++) {
        (function (c) {
          var card = el('div', 'mt-cit');
          var top = el('div', 'mt-cit-top');
          top.appendChild(el('span', 'mt-badge ' + typeCls(c.type), typeLabel(c.type)));
          top.appendChild(el('span', 'mt-cit-title', c.title));
          card.appendChild(top);
          card.appendChild(el('div', 'mt-cit-ref', c.ref_id));
          if (c.snippet) card.appendChild(el('div', 'mt-cit-snip', c.snippet));
          list.appendChild(card);
        })(cits[i]);
      }
      wrap.appendChild(list);
    }
    box.appendChild(wrap);
  }

  function renderResult(box, d, caseId) {
    clear(box);
    var md = buildMarkdown(d);

    /* 醒目的合规声明 */
    box.appendChild(el('div', 'mt-comp',
      '模拟演练 · 非结论 · 须人工复核：' + d.disclaimer + '。以下为 AI 模拟检方/辩方/法官视角的质证演练，仅用于发现证据薄弱点与补强方向；引用 ref_id 可回库核对，须办案人员逐条复核，不得直接作为法律意见或结论。'));

    if (!d.ai_enhanced) {
      box.appendChild(el('div', 'mt-warn',
        '薄弱点与补强阶段未返回有效结果' + (d.ai_error ? '（' + d.ai_error + '）' : '') + '；以下仅保留三视角预演的真实结果，未编造薄弱点或总结。'));
    }

    var body = el('div', 'mt-body');
    var head = el('div', 'mt-badges');
    head.appendChild(el('span', 'mt-badge info', 'tool=' + (d.tool || 'mocktrial')));
    head.appendChild(el('span', 'mt-badge muted', '候选 ' + (d.candidate_count || 0) + ' 条'));
    head.appendChild(el('span', 'mt-badge ok', '引用 ' + d.citations.length + ' 条'));
    head.appendChild(el('span', 'mt-badge ' + (d.ai_enhanced ? 'ok' : 'warn'), d.ai_enhanced ? '两阶段 AI 预演' : '仅阶段1（AI 未完成阶段2）'));
    if (d.requires_human_review) head.appendChild(el('span', 'mt-badge warn', '须人工复核'));
    if (d.focus) head.appendChild(el('span', 'mt-badge muted', '焦点：' + clip(d.focus, 60)));
    body.appendChild(head);

    /* 检方 */
    var sp = el('div', 'mt-sec pros');
    sp.appendChild(el('div', 'mt-sec-h', '检方（控方）举证（' + d.prosecutor.arguments.length + ' 条）'));
    if (!d.prosecutor.arguments.length) {
      sp.appendChild(el('div', 'mt-empty', '模型未给出检方举证要点。'));
    } else {
      for (var i = 0; i < d.prosecutor.arguments.length; i++) {
        var a = d.prosecutor.arguments[i];
        var card = el('div', 'mt-card');
        var top = el('div', 'mt-badges');
        top.appendChild(el('span', 'mt-badge ' + strengthCls(a.strength), '强度 ' + strengthLabel(a.strength)));
        card.appendChild(top);
        card.appendChild(el('div', 'mt-card-text', a.point));
        renderRefTags(card, a.refs);
        sp.appendChild(card);
      }
    }
    renderBulletList(sp, '控方薄弱点', d.prosecutor.weak_points, '未列出控方薄弱点。');
    body.appendChild(sp);

    /* 辩方 */
    var sd = el('div', 'mt-sec def');
    sd.appendChild(el('div', 'mt-sec-h', '辩方质证（' + d.defense.challenges.length + ' 条）'));
    if (!d.defense.challenges.length) {
      sd.appendChild(el('div', 'mt-empty', '模型未给出辩方质证意见。'));
    } else {
      for (var k = 0; k < d.defense.challenges.length; k++) {
        var c = d.defense.challenges[k];
        var ccard = el('div', 'mt-card');
        var ctop = el('div', 'mt-badges');
        ctop.appendChild(el('span', 'mt-badge ' + strengthCls(c.strength), '强度 ' + strengthLabel(c.strength)));
        ccard.appendChild(ctop);
        ccard.appendChild(el('div', 'mt-card-text', c.point));
        if (c.basis) ccard.appendChild(el('div', 'mt-card-sub', '质证依据：' + c.basis));
        renderRefTags(ccard, c.refs);
        sd.appendChild(ccard);
      }
    }
    renderBulletList(sd, '辩方认可的事实', d.defense.admissions, '未列出辩方认可的事实。');
    body.appendChild(sd);

    /* 法官 */
    var sj = el('div', 'mt-sec judge');
    sj.appendChild(el('div', 'mt-sec-h', '法官归纳'));
    renderBulletList(sj, '争议焦点', d.judge.issues, '未列出争议焦点。');
    sj.appendChild(el('div', 'mt-sub-h', '事实/程序状态归纳（非裁判结论，' + d.judge.findings.length + ' 条）'));
    if (!d.judge.findings.length) {
      sj.appendChild(el('div', 'mt-empty', '模型未给出可追溯的归纳。'));
    } else {
      for (var q = 0; q < d.judge.findings.length; q++) {
        var f = d.judge.findings[q];
        var fcard = el('div', 'mt-card');
        fcard.appendChild(el('div', 'mt-card-text', f.text));
        renderRefTags(fcard, f.refs);
        sj.appendChild(fcard);
      }
    }
    renderBulletList(sj, '需补充查明或完善事项', d.judge.suggestions, '未给出补充建议。');
    body.appendChild(sj);

    /* 薄弱点与补强 */
    var sw = el('div', 'mt-sec weak');
    sw.appendChild(el('div', 'mt-sec-h', '薄弱点与补强（' + d.weaknesses.length + ' 条）'));
    if (!d.weaknesses.length) {
      sw.appendChild(el('div', 'mt-empty', d.ai_enhanced ? '模型未列出薄弱点。' : '阶段2未成功，无薄弱点与补强结果。'));
    } else {
      for (var w = 0; w < d.weaknesses.length; w++) {
        var wk = d.weaknesses[w];
        var wcard = el('div', 'mt-card weak-card');
        var wtop = el('div', 'mt-weak-issue');
        wtop.appendChild(el('span', 'mt-badge ' + priorityCls(wk.priority), priorityLabel(wk.priority)));
        wtop.appendChild(el('span', 'mt-weak-title', wk.issue));
        wcard.appendChild(wtop);
        if (wk.why_weak) wcard.appendChild(el('div', 'mt-card-sub', '为何薄弱：' + wk.why_weak));
        if (wk.how_to_strengthen) wcard.appendChild(el('div', 'mt-card-sub', '补强建议：' + wk.how_to_strengthen));
        else wcard.appendChild(el('div', 'mt-card-sub', '补强建议：（待核实）'));
        renderRefTags(wcard, wk.refs);
        sw.appendChild(wcard);
      }
    }
    body.appendChild(sw);

    /* summary */
    var ssum = el('div', 'mt-summary', '预演总结（仅审查预演，不构成结论）：' + (d.summary || '（模型未返回总结）'));
    body.appendChild(ssum);

    renderCitations(body, d.citations);

    /* 工具按钮 */
    var tools = el('div', 'mt-tools');
    var btnCopyJson = el('button', 'mt-btn mini', '复制 JSON');
    btnCopyJson.type = 'button';
    var btnCopy = el('button', 'mt-btn mini', '复制 Markdown');
    btnCopy.type = 'button';
    var btnExport = el('button', 'mt-btn mini', '导出 .md');
    btnExport.type = 'button';
    var tip = el('span', 'mt-tip', '');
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

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.mt-root') : null;
    if (existing && existing.__xzMT) {
      var old = existing.__xzMT;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.result.appendChild(el('div', 'mt-empty', '已切换到案件 ' + cid + '，请重新开始审查预演。'));
        old.status.className = 'mt-status';
        old.status.textContent = '';
        old.lastData = null;
      }
      return existing;
    }

    var root = el('div', 'mt-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, disposed: false, lastData: null,
      focusInput: null, runBtn: null, status: null, result: null
    };

    var head = el('div', 'mt-head');
    head.appendChild(el('b', 'mt-title', '审查预演 / 质证沙盘（模拟检方 · 辩方 · 法官）'));
    head.appendChild(el('span', 'mt-sub', '只读汇总本案真实数据；模拟演练 · 非结论 · 须人工复核'));
    var btnClear = el('button', 'mt-btn', '清空');
    btnClear.type = 'button';
    head.appendChild(btnClear);
    root.appendChild(head);

    var row = el('div', 'mt-row');
    var focusInput = document.createElement('input');
    focusInput.type = 'text';
    focusInput.className = 'mt-input';
    focusInput.placeholder = '关注焦点（可选，如：证据合法性 / 主观故意 / 金额认定 / 程序合规）';
    var runBtn = el('button', 'mt-btn primary', '开始预演');
    runBtn.type = 'button';
    row.appendChild(focusInput);
    row.appendChild(runBtn);
    root.appendChild(row);

    var status = el('div', 'mt-status');
    root.appendChild(status);

    var result = el('div', 'mt-result');
    result.appendChild(el('div', 'mt-empty', '点击「开始预演」：后端只读汇总本案真实证据/文书/期限/线索/事件/询问摘要等，交给大模型模拟检方举证、辩方质证、法官归纳，并给出证据薄弱点与补强建议（仅作审查演练，不构成结论）。'));
    root.appendChild(result);
    root.appendChild(el('div', 'mt-hint', '模拟演练 · 非结论 · 须人工复核：本预演为 AI 辅助审查演练，不构成法律意见/定罪量刑结论；不编造证据/法条，无依据写“待核实”，所有引用均可回库核对。'));

    st.focusInput = focusInput;
    st.runBtn = runBtn;
    st.status = status;
    st.result = result;

    function setBusy(b) {
      st.busy = b;
      runBtn.disabled = !!b;
      focusInput.disabled = !!b;
    }

    function doRun() {
      if (st.busy) return;
      if (!st.caseId) {
        status.className = 'mt-status err';
        status.textContent = '尚未绑定案件：请先 attachCaseDetail(box, caseId)。';
        return;
      }
      var focus = trim(focusInput.value);
      setBusy(true);
      clear(result);
      status.className = 'mt-status';
      status.textContent = '预演中…（只读汇总本案真实数据并调用大模型两阶段预演，稍候）';
      result.appendChild(el('div', 'mt-loading', '正在只读汇总本案真实数据并模拟检方/辩方/法官视角质证…'));
      run({ caseId: st.caseId, focus: focus }).then(function (d) {
        if (st.disposed) return;
        setBusy(false);
        if (d && d.ok) {
          st.lastData = d;
          renderResult(result, d, st.caseId);
          status.className = 'mt-status ok';
          status.textContent = '预演完成：候选 ' + (d.candidate_count || 0) + ' 条，可追溯引用 ' + d.citations.length +
            ' 条，薄弱点 ' + d.weaknesses.length + ' 条' + (d.ai_enhanced ? '（两阶段均来自大模型）' : '（阶段2未完成，已保留阶段1真实结果）') + '；须人工复核。';
        } else {
          st.lastData = null;
          clear(result);
          var msg = (d && d.message) ? d.message : '审查预演失败';
          result.appendChild(el('div', 'mt-err', msg + (d && d.code ? '（' + d.code + '）' : '')));
          status.className = 'mt-status err';
          status.textContent = '预演失败：' + msg;
        }
      });
    }

    runBtn.onclick = doRun;
    focusInput.onkeydown = function (ev) {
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
      result.appendChild(el('div', 'mt-empty', '已清空，请重新开始审查预演。'));
      focusInput.value = '';
      status.className = 'mt-status';
      status.textContent = '';
    };

    root.__xzMT = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    run: run,
    generate: run,
    state: function () { return { stylesInjected: injected }; },
    _core: {
      buildPayload: buildPayload,
      normalizeResult: normalizeResult,
      normalizeProsecutor: normalizeProsecutor,
      normalizeDefense: normalizeDefense,
      normalizeJudge: normalizeJudge,
      normalizeArgs: normalizeArgs,
      normalizeChallenges: normalizeChallenges,
      normalizeFindings: normalizeFindings,
      normalizeWeaknesses: normalizeWeaknesses,
      normalizeStrings: normalizeStrings,
      normalizeRefs: normalizeRefs,
      normalizeCitations: normalizeCitations,
      buildMarkdown: buildMarkdown,
      safeFileName: safeFileName,
      strengthLabel: strengthLabel,
      strengthCls: strengthCls,
      priorityLabel: priorityLabel,
      priorityCls: priorityCls,
      typeLabel: typeLabel,
      typeCls: typeCls
    }
  };
  G.XzMockTrial = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
