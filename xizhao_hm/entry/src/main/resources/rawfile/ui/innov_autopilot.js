/* innov_autopilot.js - 犀照「Auto-Pilot 跨模块编排」前端面板（一句话 -> 规划 -> 真实调用只读能力 -> 报告 + 审计）
 * 挂载：案件详情 → window.XzAutopilot.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/autopilot/plan'  (只读规划 -> XzAutopilotPlan)
 *       POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/autopilot/run'   (执行 + 写审计 -> XzAutopilotRun)
 * 请求/响应契约见 c_app/xz_autopilot.h。
 * 展示：规划步骤列表（step/capability/label/reason/args 摘要）、执行结果（每步状态徽章 ok/error +
 *       耗时 + 摘要 + 错误码 + citations）、overall 徽章、report/highlights/next_actions、
 *       审计标记、AI 状态、加载/错误/空态、须人工复核提示；提供 复制 JSON / 复制 Markdown / 导出 .md / 清空。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：buildPlanPayload / buildRunPayload / normalizePlan / normalizeRun / normalizePlanStep /
 *         normalizeRunStep / normalizeCitations / normalizeStrList / buildMarkdown / safeFileName 挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzAutopilot && G.XzAutopilot.attachCaseDetail) return;

  var STYLE_ID = 'xzAutopilotStyle';
  var injected = false;
  var MAX_STEPS = 4;
  var MAX_CITS = 5;
  var MAX_LIST = 6;
  var REVIEW_LINE = 'Auto-Pilot 仅编排只读能力（不执行写入类操作）；执行会写入审计 audit_events；结果仅作办案辅助，须办案人员人工复核。';
  var EXAMPLES = [
    '帮我做一次期限督办、重建质检和案件终检',
    '帮我扫描一下当前案件的风险提醒，并做重建质检和案件终检'
  ];
  var OVERALL_LABEL = { ok: '全部成功', partial: '部分成功', error: '全部失败' };

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }

  function normalizeStrList(raw, maxN, maxChars) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var s = (arr[i] && typeof arr[i] === 'object') ? trim(arr[i].text || arr[i].content || arr[i].action) : trim(arr[i]);
      if (!s) continue;
      out.push(maxChars ? clip(s, maxChars) : s);
      if (maxN && out.length >= maxN) break;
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

  function normalizeArgs(raw) {
    if (!raw || typeof raw !== 'object' || isArr(raw)) return {};
    var out = {};
    for (var k in raw) {
      if (!Object.prototype.hasOwnProperty.call(raw, k)) continue;
      out[k] = raw[k];
    }
    return out;
  }

  function normalizePlanStep(s, idx) {
    s = (s && typeof s === 'object') ? s : {};
    var stepNo = (typeof s.step === 'number' && s.step > 0) ? s.step : (idx + 1);
    var cap = trim(s.capability);
    return {
      step: stepNo,
      capability: cap,
      label: trim(s.label) || cap || '步骤',
      args: normalizeArgs(s.args),
      reason: trim(s.reason)
    };
  }

  function normalizeRunStep(s, idx) {
    s = (s && typeof s === 'object') ? s : {};
    var stepNo = (typeof s.step === 'number' && s.step > 0) ? s.step : (idx + 1);
    var cap = trim(s.capability);
    var st = trim(s.status) === 'ok' ? 'ok' : 'error';
    var ms = (typeof s.elapsed_ms === 'number' && s.elapsed_ms >= 0) ? s.elapsed_ms : 0;
    var keys = [];
    if (isArr(s.result_keys)) {
      for (var i = 0; i < s.result_keys.length && i < 40; i++) {
        var kv = trim(s.result_keys[i]);
        if (kv) keys.push(kv);
      }
    }
    return {
      step: stepNo,
      capability: cap,
      label: trim(s.label) || cap || '步骤',
      args: normalizeArgs(s.args),
      status: st,
      elapsed_ms: ms,
      result_excerpt: str(s.result_excerpt),
      result_keys: keys,
      error_code: st === 'ok' ? '' : (trim(s.error_code) || 'ERROR'),
      citations: normalizeCitations(s.citations)
    };
  }

  function normalizePlan(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'autopilot_plan', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'autopilot_plan'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || 'Auto-Pilot 规划失败')
      };
    }
    var rawSteps = isArr(d.steps) ? d.steps : [];
    var steps = [];
    for (var i = 0; i < rawSteps.length && i < 8; i++) steps.push(normalizePlanStep(rawSteps[i], i));
    return {
      ok: true,
      tool: str(d.tool || 'autopilot_plan'),
      text: str(d.text),
      case_id: str(d.case_id),
      steps: steps,
      summary: str(d.summary),
      allowed_capabilities: normalizeStrList(d.allowed_capabilities, 20),
      warnings: normalizeStrList(d.warnings, 20),
      requires_human_review: d.requires_human_review !== false
    };
  }

  function normalizeRun(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'autopilot_run', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'autopilot_run'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || 'Auto-Pilot 执行失败')
      };
    }
    var rawSteps = isArr(d.steps) ? d.steps : [];
    var steps = [];
    for (var i = 0; i < rawSteps.length && i < 8; i++) steps.push(normalizeRunStep(rawSteps[i], i));
    var overall = trim(d.overall);
    if (overall !== 'ok' && overall !== 'partial' && overall !== 'error') overall = 'error';
    return {
      ok: true,
      tool: str(d.tool || 'autopilot_run'),
      text: str(d.text),
      case_id: str(d.case_id),
      steps: steps,
      overall: overall,
      report: str(d.report),
      highlights: normalizeStrList(d.highlights, MAX_LIST),
      next_actions: normalizeStrList(d.next_actions, MAX_LIST),
      ai_summary_used: d.ai_summary_used === true,
      ai_error: str(d.ai_error),
      audited: d.audited === true,
      warnings: normalizeStrList(d.warnings, 20),
      requires_human_review: d.requires_human_review !== false
    };
  }

  function buildPlanPayload(opts) {
    opts = opts || {};
    var cid = trim(opts.caseId != null ? opts.caseId : opts.case_id);
    var text = clip(trim(opts.text), 500);
    var payload = { text: text };
    if (cid) payload.case_id = cid;
    var o = opts.options || {};
    var ms = (typeof o.max_steps === 'number') ? o.max_steps : 3;
    if (ms < 1) ms = 1;
    if (ms > MAX_STEPS) ms = MAX_STEPS;
    payload.options = { max_steps: ms };
    return payload;
  }

  function buildRunPayload(opts) {
    opts = opts || {};
    var cid = trim(opts.caseId != null ? opts.caseId : opts.case_id);
    var payload = {};
    var text = clip(trim(opts.text), 500);
    if (text) payload.text = text;
    if (cid) payload.case_id = cid;
    if (isArr(opts.steps) && opts.steps.length > 0) {
      var steps = [];
      for (var i = 0; i < opts.steps.length && i < MAX_STEPS; i++) {
        var s = opts.steps[i];
        if (!s || typeof s !== 'object') continue;
        var cap = trim(s.capability);
        if (!cap) continue;
        var item = { capability: cap };
        if (s.args && typeof s.args === 'object' && !isArr(s.args)) item.args = s.args;
        if (trim(s.label)) item.label = trim(s.label);
        steps.push(item);
      }
      if (steps.length) payload.steps = steps;
    }
    var actor = trim(opts.actor);
    if (actor) payload.actor = clip(actor, 64);
    var o = opts.options || {};
    var ro = {};
    var ms = (typeof o.max_steps === 'number') ? o.max_steps : 3;
    if (ms < 1) ms = 1;
    if (ms > MAX_STEPS) ms = MAX_STEPS;
    ro.max_steps = ms;
    ro.use_llm_summary = (o.use_llm_summary === false) ? false : (opts.useLlmSummary === false ? false : true);
    payload.options = ro;
    return payload;
  }

  function argsSummary(args) {
    var s = '';
    try { s = JSON.stringify(args || {}); } catch (e) { s = '{}'; }
    return clip(s, 160);
  }

  function overallCls(ov) {
    if (ov === 'ok') return 'ok';
    if (ov === 'partial') return 'warn';
    return 'err';
  }
  function statusCls(st) { return st === 'ok' ? 'ok' : 'err'; }
  function overallLabel(ov) { return OVERALL_LABEL[ov] || str(ov || '未知'); }

  function buildMarkdown(data) {
    data = data || {};
    var isRun = !!data.overall || (isArr(data.steps) && data.steps.length && data.steps[0] && data.steps[0].status);
    var lines = [];
    var i, st;
    if (isRun) {
      lines.push('# Auto-Pilot 执行报告');
      lines.push('');
      lines.push('- 案件：' + (trim(data.case_id) || '（未指定）'));
      if (trim(data.text)) lines.push('- 用户需求：' + trim(data.text));
      lines.push('- 总状态：' + overallLabel(data.overall) + '（' + trim(data.overall) + '）');
      lines.push('- AI 综合总结：' + (data.ai_summary_used ? '已生成' : ('未生成' + (trim(data.ai_error) ? '（' + trim(data.ai_error) + '）' : ''))));
      lines.push('- 审计：' + (data.audited ? '已写入 audit_events（AUTOPILOT_RUN）' : '未确认写入'));
      lines.push('');
      lines.push('## 步骤结果');
      var steps = isArr(data.steps) ? data.steps : [];
      if (!steps.length) lines.push('- （无）');
      for (i = 0; i < steps.length; i++) {
        st = steps[i] || {};
        lines.push((i + 1) + '. [' + (st.status === 'ok' ? 'ok' : 'error') + '] ' + (trim(st.capability) || '?') +
          '（' + (trim(st.label) || '步骤') + '）— ' + (typeof st.elapsed_ms === 'number' ? st.elapsed_ms : 0) + 'ms');
        if (st.error_code) lines.push('   - 错误码：' + st.error_code);
        if (trim(st.result_excerpt)) lines.push('   - 摘要：' + trim(st.result_excerpt));
        if (isArr(st.citations) && st.citations.length) {
          var refs = [];
          for (var c = 0; c < st.citations.length; c++) refs.push(st.citations[c].ref_id);
          lines.push('   - 引用：' + refs.join('、'));
        }
      }
      lines.push('');
      lines.push('## 综合报告');
      lines.push(trim(data.report) || '（无）');
      lines.push('');
      lines.push('## 要点');
      var hl = isArr(data.highlights) ? data.highlights : [];
      if (!hl.length) lines.push('- （无）');
      for (i = 0; i < hl.length; i++) lines.push('- ' + hl[i]);
      lines.push('');
      lines.push('## 下一步建议');
      var na = isArr(data.next_actions) ? data.next_actions : [];
      if (!na.length) lines.push('- （无）');
      for (i = 0; i < na.length; i++) lines.push('- ' + na[i]);
      if (isArr(data.warnings) && data.warnings.length) {
        lines.push('');
        lines.push('## 警告');
        for (i = 0; i < data.warnings.length; i++) lines.push('- ' + data.warnings[i]);
      }
    } else {
      lines.push('# Auto-Pilot 规划');
      lines.push('');
      lines.push('- 案件：' + (trim(data.case_id) || '（未指定）'));
      if (trim(data.text)) lines.push('- 用户需求：' + trim(data.text));
      lines.push('- 计划说明：' + (trim(data.summary) || '（无）'));
      lines.push('');
      lines.push('## 规划步骤');
      var psteps = isArr(data.steps) ? data.steps : [];
      if (!psteps.length) lines.push('- （无）');
      for (i = 0; i < psteps.length; i++) {
        st = psteps[i] || {};
        lines.push((i + 1) + '. ' + (trim(st.capability) || '?') + '（' + (trim(st.label) || '步骤') + '） args: ' + argsSummary(st.args));
        if (trim(st.reason)) lines.push('   - 理由：' + trim(st.reason));
      }
      if (isArr(data.warnings) && data.warnings.length) {
        lines.push('');
        lines.push('## 警告');
        for (i = 0; i < data.warnings.length; i++) lines.push('- ' + data.warnings[i]);
      }
    }
    lines.push('');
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
    return 'AutoPilot_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) +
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
      '.ap-root{margin:6px 0 4px;border:1px solid rgba(99,102,241,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,248,255,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.ap-root *{box-sizing:border-box}',
      '.ap-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.ap-title{font-size:14px;font-weight:700}',
      '.ap-sub{font-size:10.5px;color:#7a879f}',
      '.ap-head .ap-btn{margin-left:auto}',
      '.ap-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.ap-input{flex:1 1 280px;min-width:180px;height:32px;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:12px;padding:0 9px;outline:none}',
      '.ap-input:focus{border-color:rgba(99,102,241,.7);box-shadow:0 0 0 2px rgba(99,102,241,.12)}',
      '.ap-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.ap-btn:hover{border-color:rgba(99,102,241,.6);color:#4338ca;background:rgba(99,102,241,.06)}',
      '.ap-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.ap-btn.primary{background:linear-gradient(120deg,#4f46e5,#6366f1);border-color:transparent;color:#fff;font-weight:700}',
      '.ap-btn.mini{height:26px;font-size:11px;padding:0 9px}',
      '.ap-examples{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.ap-example{font-size:11px;padding:2px 8px;border-radius:999px;border:1px dashed rgba(99,102,241,.45);background:rgba(99,102,241,.05);color:#4338ca;cursor:pointer;font-family:inherit}',
      '.ap-example:hover{background:rgba(99,102,241,.12)}',
      '.ap-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.ap-status.err{color:#a32857}.ap-status.ok{color:#1e7d4f}',
      '.ap-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.ap-hint{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px;word-break:break-word}',
      '.ap-review{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.ap-loading{font-size:11px;color:#4338ca}',
      '.ap-err{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
      '.ap-body{display:flex;flex-direction:column;gap:8px}',
      '.ap-sec{display:flex;flex-direction:column;gap:5px}',
      '.ap-sec-h{font-size:11px;font-weight:700;color:#44506a}',
      '.ap-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.ap-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.ap-badge.info{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.ap-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.ap-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.ap-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.ap-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.ap-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #6366f1;border-radius:8px;background:#fbfbff;padding:6px 8px;display:flex;flex-direction:column;gap:4px}',
      '.ap-card.ok{border-left-color:#22c55e}',
      '.ap-card.err{border-left-color:#ef4444;background:#fffafa}',
      '.ap-card-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.ap-card-idx{font-size:10px;font-weight:800;color:#4338ca;background:rgba(99,102,241,.1);border-radius:5px;padding:1px 5px}',
      '.ap-card-label{font-size:12px;font-weight:700;word-break:break-word}',
      '.ap-card-cap{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);border:1px solid rgba(23,38,74,.1);color:#44506a;word-break:break-all}',
      '.ap-card-ms{font-size:10px;color:#7a879f;margin-left:auto;white-space:nowrap}',
      '.ap-card-text{font-size:11.5px;color:#33405a;white-space:pre-wrap;word-break:break-word}',
      '.ap-card-args{font-family:Consolas,Menlo,monospace;font-size:10px;color:#4a5670;word-break:break-all}',
      '.ap-card-err{font-size:11px;color:#a32857;word-break:break-word}',
      '.ap-cits{display:flex;gap:4px;flex-wrap:wrap}',
      '.ap-cit{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(99,102,241,.08);border:1px solid rgba(99,102,241,.22);color:#4338ca;word-break:break-all}',
      '.ap-report{font-size:12px;color:#1b2436;background:#fff;border:1px solid rgba(23,38,74,.08);border-radius:8px;padding:7px 9px;white-space:pre-wrap;word-break:break-word}',
      '.ap-list{margin:0;padding-left:18px;display:flex;flex-direction:column;gap:3px;font-size:12px}',
      '.ap-list li{word-break:break-word}',
      '.ap-warn-list{font-size:10.5px;color:#8a6415}',
      '.ap-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.ap-tip{font-size:10.5px;color:#4a5670}',
      '.ap-md{border:1px solid rgba(23,38,74,.1);border-radius:9px;background:#fff;padding:8px 10px;max-height:320px;overflow-y:auto;display:flex;flex-direction:column;gap:2px}',
      '.ap-md-line{font-size:11px;color:#33405a;white-space:pre-wrap;word-break:break-word;font-family:inherit}',
      '.ap-md-line.h{font-weight:800;color:#1b2436;margin-top:4px}',
      '.ap-md-line.q{color:#8a6415;font-style:italic}',
      '@media(max-width:760px){.ap-root{padding:10px}}'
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

  function postJson(path, payload) {
    return new Promise(function (resolve) {
      var url = String(apiBase()).replace(/\/+$/, '') + path;
      var body;
      try { body = JSON.stringify(payload || {}); }
      catch (e0) {
        resolve({ okHttp: false, status: 0, text: '', error: '请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)) });
        return;
      }
      function finishHttp(status, okHttp, txt) {
        var o = null;
        try { o = txt ? JSON.parse(txt) : null; } catch (e1) { o = null; }
        if (!okHttp) {
          var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
          resolve({ okHttp: false, status: status, text: txt, error: 'HTTP ' + status + '：' + msg });
          return;
        }
        if (!o || typeof o !== 'object') {
          resolve({ okHttp: false, status: status, text: txt, error: '后端返回不是合法 JSON：' + clip(txt, 200) });
          return;
        }
        resolve({ okHttp: true, status: status, text: txt, json: o });
      }
      if (typeof fetch === 'function') {
        fetch(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: body })
          .then(function (res) {
            return res.text().then(function (txt) { finishHttp(res.status, res.ok, txt); });
          })
          .catch(function (err) {
            resolve({ okHttp: false, status: 0, text: '', error: '请求失败：' + (err && err.message ? err.message : String(err)) });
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
            resolve({ okHttp: false, status: 0, text: '', error: '网络错误：无法连接 ' + url });
          };
          xhr.send(body);
        } catch (e3) {
          resolve({ okHttp: false, status: 0, text: '', error: '请求失败：' + (e3 && e3.message ? e3.message : String(e3)) });
        }
      }
    });
  }

  function plan(payload) {
    var body = buildPlanPayload(payload || {});
    return postJson('/autopilot/plan', body).then(function (r) {
      if (!r.okHttp) {
        return { ok: false, tool: 'autopilot_plan', code: r.status ? ('HTTP_' + r.status) : 'NETWORK', message: r.error || '请求失败' };
      }
      return normalizePlan(r.json);
    });
  }

  function run(payload) {
    var body = buildRunPayload(payload || {});
    return postJson('/autopilot/run', body).then(function (r) {
      if (!r.okHttp) {
        return { ok: false, tool: 'autopilot_run', code: r.status ? ('HTTP_' + r.status) : 'NETWORK', message: r.error || '请求失败' };
      }
      return normalizeRun(r.json);
    });
  }

  /* ================= 渲染 ================= */
  function renderPlanSection(parent, planData) {
    var sec = el('div', 'ap-sec');
    var h = el('div', 'ap-sec-h', '规划步骤（' + planData.steps.length + ' 步）');
    sec.appendChild(h);
    if (planData.summary) sec.appendChild(el('div', 'ap-card-text', '计划说明：' + planData.summary));
    if (!planData.steps.length) {
      sec.appendChild(el('div', 'ap-empty', '规划结果为空：未命中白名单只读能力。'));
    } else {
      for (var i = 0; i < planData.steps.length; i++) {
        var s = planData.steps[i];
        var card = el('div', 'ap-card');
        var top = el('div', 'ap-card-top');
        top.appendChild(el('span', 'ap-card-idx', '步骤 ' + s.step));
        top.appendChild(el('span', 'ap-badge info', s.capability));
        top.appendChild(el('span', 'ap-card-label', s.label));
        card.appendChild(top);
        if (s.reason) card.appendChild(el('div', 'ap-card-text', '理由：' + s.reason));
        card.appendChild(el('div', 'ap-card-args', 'args: ' + argsSummary(s.args)));
        sec.appendChild(card);
      }
    }
    if (planData.warnings && planData.warnings.length) {
      var w = el('div', 'ap-warn-list', '警告：' + planData.warnings.join('；'));
      sec.appendChild(w);
    }
    parent.appendChild(sec);
  }

  function renderRunSection(parent, runData) {
    var sec = el('div', 'ap-sec');
    var hRow = el('div', 'ap-card-top');
    hRow.appendChild(el('div', 'ap-sec-h', '执行结果'));
    hRow.appendChild(el('span', 'ap-badge ' + overallCls(runData.overall), 'overall=' + runData.overall + '（' + overallLabel(runData.overall) + '）'));
    hRow.appendChild(el('span', 'ap-badge ' + (runData.ai_summary_used ? 'ok' : 'muted'),
      runData.ai_summary_used ? 'AI 汇总：已生成' : 'AI 汇总：未生成'));
    hRow.appendChild(el('span', 'ap-badge ' + (runData.audited ? 'ok' : 'err'),
      runData.audited ? '审计：已写入 AUTOPILOT_RUN' : '审计：未确认写入'));
    if (runData.requires_human_review) hRow.appendChild(el('span', 'ap-badge warn', '需人工复核'));
    sec.appendChild(hRow);

    for (var i = 0; i < runData.steps.length; i++) {
      var s = runData.steps[i];
      var card = el('div', 'ap-card ' + statusCls(s.status));
      var top = el('div', 'ap-card-top');
      top.appendChild(el('span', 'ap-card-idx', '步骤 ' + s.step));
      top.appendChild(el('span', 'ap-badge ' + statusCls(s.status), s.status));
      top.appendChild(el('span', 'ap-badge info', s.capability));
      top.appendChild(el('span', 'ap-card-label', s.label));
      top.appendChild(el('span', 'ap-card-ms', s.elapsed_ms + ' ms'));
      card.appendChild(top);
      if (s.status !== 'ok' && s.error_code) card.appendChild(el('div', 'ap-card-err', '错误码：' + s.error_code));
      if (s.result_excerpt) card.appendChild(el('div', 'ap-card-text', '摘要：' + s.result_excerpt));
      else if (s.status === 'ok') card.appendChild(el('div', 'ap-card-text', '（该结果无摘要字段，可查看 result_keys）'));
      if (s.result_keys && s.result_keys.length) {
        card.appendChild(el('div', 'ap-card-args', '字段：' + s.result_keys.join(', ')));
      }
      if (s.citations && s.citations.length) {
        var cwrap = el('div', 'ap-cits');
        for (var c = 0; c < s.citations.length; c++) {
          var ct = s.citations[c];
          cwrap.appendChild(el('span', 'ap-cit', ct.ref_id + (ct.title ? '（' + clip(ct.title, 30) + '）' : '')));
        }
        card.appendChild(cwrap);
      }
      sec.appendChild(card);
    }

    sec.appendChild(el('div', 'ap-sec-h', '综合报告'));
    sec.appendChild(el('div', 'ap-report', runData.report || '（无报告）'));
    if (runData.highlights && runData.highlights.length) {
      sec.appendChild(el('div', 'ap-sec-h', '要点（' + runData.highlights.length + ' 条）'));
      var ulh = el('ul', 'ap-list');
      for (var a = 0; a < runData.highlights.length; a++) ulh.appendChild(el('li', '', runData.highlights[a]));
      sec.appendChild(ulh);
    }
    if (runData.next_actions && runData.next_actions.length) {
      sec.appendChild(el('div', 'ap-sec-h', '下一步建议（' + runData.next_actions.length + ' 条）'));
      var uln = el('ul', 'ap-list');
      for (var b = 0; b < runData.next_actions.length; b++) uln.appendChild(el('li', '', runData.next_actions[b]));
      sec.appendChild(uln);
    }
    if (runData.ai_error) sec.appendChild(el('div', 'ap-card-err', 'AI 汇总未生成原因：' + runData.ai_error));
    if (runData.warnings && runData.warnings.length) {
      sec.appendChild(el('div', 'ap-warn-list', '警告：' + runData.warnings.join('；')));
    }
    parent.appendChild(sec);
  }

  function renderMarkdownPreview(parent, mdText) {
    var sec = el('div', 'ap-sec');
    sec.appendChild(el('div', 'ap-sec-h', 'Markdown 预览（纯文本安全渲染）'));
    var mdBox = el('div', 'ap-md');
    var lines = String(mdText == null ? '' : mdText).split(/\r\n|\r|\n/);
    if (!lines.length) lines = [''];
    for (var i = 0; i < lines.length; i++) {
      var line = lines[i];
      var t = trim(line);
      var cls = 'ap-md-line';
      if (t.charAt(0) === '#') cls += ' h';
      if (t.charAt(0) === '>') cls += ' q';
      mdBox.appendChild(el('div', cls, line === '' ? ' ' : line));
    }
    sec.appendChild(mdBox);
    parent.appendChild(sec);
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.ap-root') : null;
    if (existing && existing.__xzAP) {
      var old = existing.__xzAP;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        old.planData = null;
        old.planText = '';
        old.runData = null;
        clear(old.out);
        old.out.appendChild(el('div', 'ap-empty', '已切换到案件 ' + cid + '，请输入一句话需求后点击「规划」或「执行计划」。'));
        old.status.className = 'ap-status';
        old.status.textContent = '';
      }
      return existing;
    }

    var root = el('div', 'ap-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, disposed: false,
      planData: null, planText: '', runData: null,
      input: null, planBtn: null, runBtn: null, status: null, out: null
    };

    var head = el('div', 'ap-head');
    head.appendChild(el('b', 'ap-title', 'Auto-Pilot 跨模块编排'));
    head.appendChild(el('span', 'ap-sub', '一句话 → 大模型规划多步 → 真实调用只读能力 → 汇总报告 + 审计（AUTOPILOT_RUN）'));
    var btnClearTop = el('button', 'ap-btn', '清空');
    btnClearTop.type = 'button';
    head.appendChild(btnClearTop);
    root.appendChild(head);

    var row = el('div', 'ap-row');
    var input = document.createElement('input');
    input.type = 'text';
    input.className = 'ap-input';
    input.placeholder = '一句话需求，如：帮我做一次期限督办、重建质检和案件终检';
    input.maxLength = 500;
    var planBtn = el('button', 'ap-btn', '规划');
    planBtn.type = 'button';
    var runBtn = el('button', 'ap-btn primary', '执行计划');
    runBtn.type = 'button';
    row.appendChild(input);
    row.appendChild(planBtn);
    row.appendChild(runBtn);
    root.appendChild(row);

    var exRow = el('div', 'ap-examples');
    exRow.appendChild(el('span', 'ap-sub', '示例：'));
    for (var e = 0; e < EXAMPLES.length; e++) {
      (function (txt) {
        var b = el('button', 'ap-example', txt);
        b.type = 'button';
        b.onclick = function () { if (!st.busy) { input.value = txt; input.focus && input.focus(); } };
        exRow.appendChild(b);
      })(EXAMPLES[e]);
    }
    root.appendChild(exRow);

    var status = el('div', 'ap-status');
    root.appendChild(status);

    var out = el('div', 'ap-out');
    out.appendChild(el('div', 'ap-empty',
      '点击「规划」：真实调用大模型把一句话拆解为 1~4 个只读能力步骤（deadline_watch / recon_qa / proactive_scan / mem_search / clues_list / case_audit / case_file / evidence_gaps / case_brief / actions_suggest）。' +
      '点击「执行计划」：先规划再顺序真实调用并写入审计，随后生成综合报告（AI 不可用时为客观步骤摘要）。'));
    root.appendChild(out);

    var tools = el('div', 'ap-tools');
    var btnCopyJson = el('button', 'ap-btn mini', '复制 JSON');
    btnCopyJson.type = 'button';
    var btnCopyMd = el('button', 'ap-btn mini', '复制 Markdown');
    btnCopyMd.type = 'button';
    var btnExport = el('button', 'ap-btn mini', '导出 .md');
    btnExport.type = 'button';
    var tip = el('span', 'ap-tip', '');
    tools.appendChild(btnCopyJson);
    tools.appendChild(btnCopyMd);
    tools.appendChild(btnExport);
    tools.appendChild(tip);
    root.appendChild(tools);

    root.appendChild(el('div', 'ap-hint', REVIEW_LINE));

    st.input = input;
    st.planBtn = planBtn;
    st.runBtn = runBtn;
    st.status = status;
    st.out = out;
    st.tip = tip;

    function setBusy(b) {
      st.busy = !!b;
      planBtn.disabled = !!b;
      runBtn.disabled = !!b;
      btnClearTop.disabled = !!b;
      input.disabled = !!b;
    }

    function currentText() { return trim(input.value); }

    function showPlanAndData(pd, rd) {
      clear(out);
      var body = el('div', 'ap-body');
      body.appendChild(el('div', 'ap-review',
        '需人工复核：Auto-Pilot 仅编排只读能力，以下步骤均为真实调用返回；执行已写入审计（' +
        (rd && rd.audited ? 'AUTOPILOT_RUN 已记录' : '以 audited 字段为准') + '），结果仅作办案辅助，须办案人员逐条核对。'));
      if (pd && pd.ok) renderPlanSection(body, pd);
      if (rd && rd.ok) renderRunSection(body, rd);
      var md = (rd && rd.ok) ? buildMarkdown(rd) : buildMarkdown(pd || {});
      renderMarkdownPreview(body, md);
      out.appendChild(body);
    }

    function showError(prefix, r) {
      clear(out);
      var msg = (r && r.message) ? r.message : (prefix + '失败');
      var code = (r && r.code) ? '（' + r.code + '）' : '';
      out.appendChild(el('div', 'ap-err', prefix + '失败：' + msg + code));
      status.className = 'ap-status err';
      status.textContent = prefix + '失败：' + msg + code;
    }

    function doPlan() {
      if (st.busy) return;
      var text = currentText();
      if (!text) {
        status.className = 'ap-status err';
        status.textContent = '请输入一句话需求（例如：帮我做一次期限督办、重建质检和案件终检）。';
        return;
      }
      setBusy(true);
      clear(out);
      status.className = 'ap-status';
      status.textContent = '规划中…（真实调用大模型拆解步骤，稍候）';
      out.appendChild(el('div', 'ap-loading', '正在调用大模型规划只读能力步骤…'));
      plan({ text: text, caseId: st.caseId, options: { max_steps: 3 } }).then(function (pd) {
        if (st.disposed) return;
        setBusy(false);
        if (pd && pd.ok) {
          st.planData = pd;
          st.planText = text;
          st.runData = null;
          showPlanAndData(pd, null);
          status.className = 'ap-status ok';
          status.textContent = '规划完成：共 ' + pd.steps.length + ' 步（capability 命中白名单）；可点击「执行计划」真实调用并生成报告。';
        } else {
          st.planData = null;
          showError('规划', pd);
        }
      });
    }

    function doRun() {
      if (st.busy) return;
      var text = currentText();
      var cached = st.planData && st.planData.ok && st.planText === text && st.planData.steps && st.planData.steps.length;
      if (!text && !cached) {
        status.className = 'ap-status err';
        status.textContent = '请输入一句话需求（例如：帮我做一次期限督办、重建质检和案件终检）。';
        return;
      }
      setBusy(true);
      clear(out);
      status.className = 'ap-status';
      status.textContent = '执行中…（顺序真实调用只读能力并写入审计，随后生成综合报告，可能耗时数秒到十余秒）';
      out.appendChild(el('div', 'ap-loading', '正在规划并执行只读能力步骤…'));
      var pPromise = cached ? Promise.resolve(st.planData)
        : plan({ text: text, caseId: st.caseId, options: { max_steps: 3 } });
      pPromise.then(function (pd) {
        if (st.disposed) return;
        if (!pd || !pd.ok) {
          setBusy(false);
          st.planData = null;
          showError('规划', pd);
          return;
        }
        st.planData = pd;
        st.planText = text;
        status.textContent = '执行中…（规划完成 ' + pd.steps.length + ' 步，正在真实调用只读能力并写入审计）';
        run({
          text: text,
          caseId: st.caseId,
          steps: pd.steps,
          options: { max_steps: 3, use_llm_summary: true }
        }).then(function (rd) {
          if (st.disposed) return;
          setBusy(false);
          if (rd && rd.ok) {
            st.runData = rd;
            showPlanAndData(pd, rd);
            status.className = 'ap-status ok';
            status.textContent = '执行完成：overall=' + rd.overall + '，' + rd.steps.length + ' 步（成功 ' +
              (function () { var n = 0; for (var i = 0; i < rd.steps.length; i++) if (rd.steps[i].status === 'ok') n++; return n; })() +
              ' / 失败 ' + (function () { var n = 0; for (var i = 0; i < rd.steps.length; i++) if (rd.steps[i].status !== 'ok') n++; return n; })() +
              '），AI 汇总=' + (rd.ai_summary_used ? '已生成' : '未生成') + '，审计=' + (rd.audited ? '已写入' : '未确认') + '；须人工复核。';
          } else {
            st.runData = null;
            showError('执行', rd);
          }
        });
      });
    }

    planBtn.onclick = doPlan;
    runBtn.onclick = doRun;
    input.onkeydown = function (ev) {
      ev = ev || (typeof event !== 'undefined' ? event : null);
      if (ev && (ev.key === 'Enter' || ev.keyCode === 13)) {
        if (ev.preventDefault) ev.preventDefault();
        doPlan();
      }
    };

    function currentMdOrJson() {
      var d = st.runData || st.planData;
      if (!d) return { md: '', json: '' };
      var js = '';
      try { js = JSON.stringify(d, null, 2); } catch (e) { js = ''; }
      return { md: buildMarkdown(d), json: js };
    }
    function curCase() {
      return (st.runData && st.runData.case_id) || (st.planData && st.planData.case_id) || st.caseId || 'case';
    }
    btnCopyJson.onclick = function () {
      var v = currentMdOrJson();
      if (!v.json) { tip.textContent = '暂无可复制的 JSON：请先规划或执行。'; return; }
      copyText(v.json, function (ok) {
        tip.textContent = ok ? '已复制 JSON 到剪贴板。' : '复制失败：当前环境不支持剪贴板。';
      });
    };
    btnCopyMd.onclick = function () {
      var v = currentMdOrJson();
      if (!v.md) { tip.textContent = '暂无可复制的 Markdown：请先规划或执行。'; return; }
      copyText(v.md, function (ok) {
        tip.textContent = ok ? '已复制 Markdown 到剪贴板。' : '复制失败：当前环境不支持剪贴板。';
      });
    };
    btnExport.onclick = function () {
      var v = currentMdOrJson();
      if (!v.md) { tip.textContent = '暂无可导出的内容：请先规划或执行。'; return; }
      var ok = exportMd(safeFileName(curCase()), v.md);
      tip.textContent = ok ? '已开始导出 .md 文件。' : '导出失败：当前环境不支持文件下载。';
    };
    function doClear() {
      if (st.busy) return;
      st.planData = null;
      st.planText = '';
      st.runData = null;
      input.value = '';
      clear(out);
      out.appendChild(el('div', 'ap-empty', '已清空，请输入一句话需求后重新规划或执行。'));
      status.className = 'ap-status';
      status.textContent = '';
      tip.textContent = '';
    }
    btnClearTop.onclick = doClear;

    root.__xzAP = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    plan: plan,
    run: run,
    state: function () { return { stylesInjected: injected }; },
    _core: {
      EXAMPLES: EXAMPLES,
      buildPlanPayload: buildPlanPayload,
      buildRunPayload: buildRunPayload,
      normalizePlan: normalizePlan,
      normalizeRun: normalizeRun,
      normalizePlanStep: normalizePlanStep,
      normalizeRunStep: normalizeRunStep,
      normalizeCitations: normalizeCitations,
      normalizeStrList: normalizeStrList,
      argsSummary: argsSummary,
      buildMarkdown: buildMarkdown,
      safeFileName: safeFileName,
      overallCls: overallCls,
      overallLabel: overallLabel,
      statusCls: statusCls
    }
  };
  G.XzAutopilot = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
