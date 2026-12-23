/* innov_reconqa.js - 犀照「现场重建质检 / 补拍建议」前端面板
 * 挂载：案件详情 → window.XzReconQa.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/recon/qa'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /recon/qa -> XzReconQa（只读计算）
 *      请求 { case_id, options:{ use_ai, include_fragments } }；响应见 c_app/xz_reconqa.h
 * 展示：总体状态/统计徽章、检查清单、各目标卡片（状态徽章、checks、issues 严重度、补拍建议）、
 *       整体补拍/补录建议、summary、warnings、AI 补充建议（若有）、须人工复核提示；
 *       提供「开始质检 / 清空 / 复制 JSON / 复制 Markdown / 导出 .md」；错误如实展示后端 message；
 *       空/无重建数据如实显示。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：buildPayload / normalizeResult / buildMarkdown / safeFileName 挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzReconQa && G.XzReconQa.attachCaseDetail) return;

  var STYLE_ID = 'xzReconQaStyle';
  var injected = false;
  var TYPE_LABEL = { recon_job: '重建任务', scene_model: '场景模型', scan_session: '扫描会话', photo_recon: '照片重建' };
  var TYPE_CLS = { recon_job: 'info', scene_model: 'ok', scan_session: 'warn', photo_recon: 'muted' };
  var REVIEW_LINE = '本结果为规则式辅助质检（AI 仅作补充），须在三维查看器及现场人工复核，不作为证据效力或法律结论。';

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }

  function typeLabel(t) { var k = str(t); return TYPE_LABEL[k] ? TYPE_LABEL[k] : (k || '目标'); }
  function typeCls(t) { var k = str(t); return TYPE_CLS[k] || 'muted'; }
  function stLabel(s) {
    if (s === 'ok') return '通过';
    if (s === 'warn') return '警告';
    if (s === 'fail') return '失败';
    if (s === 'unknown') return '未知';
    return str(s) || '未知';
  }
  function stCls(s) {
    if (s === 'ok') return 'rq-badge ok';
    if (s === 'warn') return 'rq-badge warn';
    if (s === 'fail') return 'rq-badge err';
    return 'rq-badge muted';
  }
  function overallLabel(s) {
    if (s === 'ok') return '总体：通过';
    if (s === 'warn') return '总体：存在警告';
    if (s === 'fail') return '总体：存在失败项';
    return '总体：未知/无数据';
  }
  function overallCls(s) {
    if (s === 'ok') return 'rq-badge ok big';
    if (s === 'warn') return 'rq-badge warn big';
    if (s === 'fail') return 'rq-badge err big';
    return 'rq-badge muted big';
  }
  function sevLabel(s) {
    if (s === 'high') return '高';
    if (s === 'medium') return '中';
    if (s === 'low') return '低';
    return str(s) || '低';
  }
  function sevCls(s) {
    if (s === 'high') return 'rq-badge err';
    if (s === 'medium') return 'rq-badge warn';
    return 'rq-badge info';
  }

  function buildPayload(opts) {
    opts = opts || {};
    var cid = trim(opts.caseId != null ? opts.caseId : opts.case_id);
    var useAi = (opts.useAi != null) ? !!opts.useAi : (opts.use_ai != null ? !!opts.use_ai : false);
    var inc = (opts.includeFragments != null) ? !!opts.includeFragments :
      (opts.include_fragments != null ? !!opts.include_fragments : true);
    return { case_id: cid, options: { use_ai: useAi, include_fragments: inc } };
  }

  function normChecks(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var c = arr[i] || {};
      out.push({
        key: str(c.key), item: str(c.item), status: str(c.status) || 'unknown',
        detail: str(c.detail), ref: str(c.ref)
      });
    }
    return out;
  }
  function normIssues(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var o = arr[i] || {};
      out.push({ severity: str(o.severity) || 'low', detail: str(o.detail), suggestion: str(o.suggestion) });
    }
    return out;
  }
  function normStrArr(raw, maxN) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    var seen = {};
    for (var i = 0; i < arr.length; i++) {
      var s = trim(arr[i]);
      if (!s || seen[s]) continue;
      seen[s] = 1;
      out.push(s);
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }
  function normTargets(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var t = arr[i] || {};
      out.push({
        type: str(t.type), id: str(t.id), name: str(t.name), status: str(t.status) || 'unknown',
        case_id: str(t.case_id), ref: str(t.ref),
        score: (typeof t.score === 'number') ? t.score : null,
        checks: normChecks(t.checks), issues: normIssues(t.issues),
        suggestions: normStrArr(t.suggestions, 30)
      });
    }
    return out;
  }
  function normChecklist(raw) {
    var arr = isArr(raw) ? raw : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var c = arr[i] || {};
      var ok = null;
      if (c.ok === true) ok = true;
      else if (c.ok === false) ok = false;
      out.push({ item: str(c.item), ok: ok, detail: str(c.detail) });
    }
    return out;
  }

  function normalizeResult(d) {
    d = d || {};
    if (d.ok !== true) {
      return {
        ok: false, tool: str(d.tool) || 'recon_qa', code: str(d.code), message: str(d.message) || '现场重建质检失败',
        case_id: '', case_no: '', case_title: '', target_count: 0, targets: [],
        overall_status: '', stats: { ok: 0, warn: 0, fail: 0, unknown: 0 }, checklist: [],
        suggestions: [], summary: '', warnings: [], missing_tables: [],
        ai_enhanced: false, ai_error: '', ai_error_code: '', ai_summary: '', ai_suggestions: [], ai_notes: [],
        generated_at: '', requires_human_review: true
      };
    }
    var st = d.stats || {};
    return {
      ok: true, tool: str(d.tool) || 'recon_qa', code: '', message: '',
      case_id: str(d.case_id), case_no: str(d.case_no), case_title: str(d.case_title),
      target_count: (typeof d.target_count === 'number') ? d.target_count : normTargets(d.targets).length,
      targets: normTargets(d.targets),
      overall_status: str(d.overall_status) || 'unknown',
      stats: {
        ok: (typeof st.ok === 'number') ? st.ok : 0,
        warn: (typeof st.warn === 'number') ? st.warn : 0,
        fail: (typeof st.fail === 'number') ? st.fail : 0,
        unknown: (typeof st.unknown === 'number') ? st.unknown : 0
      },
      checklist: normChecklist(d.checklist),
      suggestions: normStrArr(d.suggestions, 80),
      summary: str(d.summary),
      warnings: normStrArr(d.warnings, 50),
      missing_tables: normStrArr(d.missing_tables, 30),
      ai_enhanced: d.ai_enhanced === true,
      ai_error: str(d.ai_error), ai_error_code: str(d.ai_error_code),
      ai_summary: str(d.ai_summary),
      ai_suggestions: normStrArr(d.ai_suggestions, 20),
      ai_notes: normStrArr(d.ai_notes, 20),
      generated_at: str(d.generated_at),
      requires_human_review: d.requires_human_review !== false
    };
  }

  function clOkLabel(ok) { return ok === true ? '通过' : (ok === false ? '未通过' : '未知'); }
  function mdCell(s) { return str(s).replace(/\|/g, '\\|').replace(/\r?\n/g, ' '); }

  function buildMarkdown(data) {
    var d = normalizeResult(data);
    var L = [];
    if (!d.ok) {
      L.push('# 现场重建质检报告（生成失败）');
      L.push('');
      L.push('- 错误码：' + (d.code || 'UNKNOWN'));
      L.push('- 错误信息：' + d.message);
      return L.join('\n');
    }
    L.push('# 现场重建质检报告');
    L.push('');
    L.push('- 案件：' + (d.case_title || '(无标题)') + '（案号 ' + (d.case_no || '(无)') + '，case_id ' + d.case_id + '）');
    L.push('- 生成时间：' + (d.generated_at || '(未知)'));
    L.push('- 总体状态：' + stLabel(d.overall_status) + '（' + d.overall_status + '）');
    L.push('- 检查统计：通过 ' + d.stats.ok + ' / 警告 ' + d.stats.warn + ' / 失败 ' + d.stats.fail + ' / 未知 ' + d.stats.unknown);
    L.push('- 目标数量：' + d.target_count);
    L.push('- AI 补充：' + (d.ai_enhanced ? '已增强' : ('未启用' + (d.ai_error ? '（' + (d.ai_error_code || 'LLM_ERROR') + '：' + d.ai_error + '）' : ''))));
    L.push('- 需人工复核：' + (d.requires_human_review ? '是' : '否'));
    L.push('');
    L.push('## 综述');
    L.push('');
    L.push(d.summary || '(无)');
    L.push('');
    if (d.checklist.length) {
      L.push('## 检查清单');
      L.push('');
      for (var i = 0; i < d.checklist.length; i++) {
        var c = d.checklist[i];
        L.push('- [' + clOkLabel(c.ok) + '] ' + c.item + '：' + (c.detail || ''));
      }
      L.push('');
    }
    if (d.targets.length) {
      L.push('## 各目标质检明细');
      L.push('');
      for (var k = 0; k < d.targets.length; k++) {
        var t = d.targets[k];
        L.push('### [' + typeLabel(t.type) + '] ' + (t.name || t.id) + '（' + stLabel(t.status) + '）');
        L.push('');
        L.push('- id：' + t.id + '；ref：' + (t.ref || '') + (t.score != null ? '；评分：' + t.score : ''));
        if (t.checks.length) {
          L.push('');
          L.push('| 检查项 | 状态 | 说明 |');
          L.push('| --- | --- | --- |');
          for (var j = 0; j < t.checks.length; j++) {
            var ck = t.checks[j];
            L.push('| ' + mdCell(ck.item || ck.key) + ' | ' + stLabel(ck.status) + ' | ' + mdCell(ck.detail) + ' |');
          }
        }
        if (t.issues.length) {
          L.push('');
          L.push('**问题**');
          L.push('');
          for (var m = 0; m < t.issues.length; m++) {
            var is = t.issues[m];
            L.push('- [' + sevLabel(is.severity) + '] ' + is.detail + (is.suggestion ? ' → ' + is.suggestion : ''));
          }
        }
        if (t.suggestions.length) {
          L.push('');
          L.push('**补拍/补录建议**');
          L.push('');
          for (var q = 0; q < t.suggestions.length; q++) L.push('- ' + t.suggestions[q]);
        }
        L.push('');
      }
    } else {
      L.push('## 各目标质检明细');
      L.push('');
      L.push('本案暂无重建任务/场景模型/扫描会话/照片重建记录。');
      L.push('');
    }
    if (d.suggestions.length) {
      L.push('## 整体补拍/补录建议');
      L.push('');
      for (var s1 = 0; s1 < d.suggestions.length; s1++) L.push('- ' + d.suggestions[s1]);
      L.push('');
    }
    if (d.warnings.length || d.missing_tables.length) {
      L.push('## 警告与缺失表');
      L.push('');
      for (var w = 0; w < d.warnings.length; w++) L.push('- ' + d.warnings[w]);
      if (d.missing_tables.length) L.push('- 缺失数据表：' + d.missing_tables.join('、'));
      L.push('');
    }
    if (d.ai_enhanced || d.ai_error) {
      L.push('## AI 补充建议');
      L.push('');
      if (d.ai_enhanced) {
        if (d.ai_summary) { L.push('**AI 总结**：' + d.ai_summary); L.push(''); }
        for (var a = 0; a < d.ai_suggestions.length; a++) L.push('- ' + d.ai_suggestions[a]);
        if (d.ai_notes.length) {
          L.push('');
          L.push('**AI 提示（需人工核对）**');
          L.push('');
          for (var b = 0; b < d.ai_notes.length; b++) L.push('- ' + d.ai_notes[b]);
        }
      } else {
        L.push('AI 补充未启用或调用失败：' + (d.ai_error || ''));
      }
      L.push('');
    }
    L.push('> ' + REVIEW_LINE);
    return L.join('\n');
  }

  function safeFileName(caseId) {
    var s = String(caseId || 'case').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'case';
    if (s.length > 40) s = s.slice(0, 40);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '现场重建质检_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) +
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
      '.rq-root{margin:6px 0 4px;border:1px solid rgba(16,185,129,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(246,255,251,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.rq-root *{box-sizing:border-box}',
      '.rq-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.rq-title{font-size:14px;font-weight:700}',
      '.rq-sub{font-size:10.5px;color:#7a879f}',
      '.rq-head .rq-btn{margin-left:auto}',
      '.rq-toolbar{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.rq-opt{display:inline-flex;align-items:center;gap:4px;font-size:11px;color:#4a5670;white-space:nowrap}',
      '.rq-opt input{margin:0}',
      '.rq-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.rq-btn:hover{border-color:rgba(16,185,129,.6);color:#047857;background:rgba(16,185,129,.06)}',
      '.rq-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.rq-btn.primary{background:linear-gradient(120deg,#059669,#10b981);border-color:transparent;color:#fff;font-weight:700}',
      '.rq-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.rq-status.err{color:#a32857}.rq-status.ok{color:#1e7d4f}',
      '.rq-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.rq-loading{font-size:11px;color:#047857}',
      '.rq-err{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
      '.rq-review{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.rq-body{display:flex;flex-direction:column;gap:9px}',
      '.rq-top{display:flex;flex-wrap:wrap;gap:6px;align-items:center}',
      '.rq-meta{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.rq-section{display:flex;flex-direction:column;gap:5px}',
      '.rq-sec-h{font-size:11px;font-weight:800;color:#33405a}',
      '.rq-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.rq-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.rq-badge.big{font-size:11.5px;padding:3px 10px;border-radius:9px}',
      '.rq-badge.info{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.rq-badge.ok{background:rgba(74,222,128,.16);border-color:rgba(74,222,128,.45);color:#1e7d4f}',
      '.rq-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.rq-badge.err{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.rq-badge.muted{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.rq-summary{font-size:12px;color:#2f3a52;background:rgba(16,185,129,.07);border:1px solid rgba(16,185,129,.22);border-radius:8px;padding:6px 9px;word-break:break-word}',
      '.rq-list{margin:0;padding-left:18px;display:flex;flex-direction:column;gap:3px;font-size:12px}',
      '.rq-list li{word-break:break-word}',
      '.rq-cl{display:flex;flex-direction:column;gap:3px}',
      '.rq-cl-row{display:flex;gap:6px;align-items:flex-start;border:1px solid rgba(23,38,74,.07);border-radius:8px;background:#fbfdff;padding:5px 8px;flex-wrap:wrap}',
      '.rq-cl-text{font-size:11.5px;word-break:break-word;flex:1 1 220px}',
      '.rq-card{border:1px solid rgba(23,38,74,.1);border-left:4px solid #94a3b8;border-radius:10px;background:#fff;padding:8px 10px;display:flex;flex-direction:column;gap:6px}',
      '.rq-card.ok{border-left-color:#10b981}',
      '.rq-card.warn{border-left-color:#f59e0b;background:#fffdf8}',
      '.rq-card.fail{border-left-color:#ef4444;background:#fffafa}',
      '.rq-card.unknown{border-left-color:#94a3b8}',
      '.rq-card-head{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.rq-card-name{font-size:12.5px;font-weight:800;word-break:break-word}',
      '.rq-card-id{font-family:Consolas,Menlo,monospace;font-size:9.5px;color:#6b7690;word-break:break-all}',
      '.rq-checks{display:flex;flex-direction:column;gap:3px}',
      '.rq-check{display:flex;gap:6px;align-items:flex-start;border-top:1px dashed rgba(23,38,74,.08);padding-top:3px;flex-wrap:wrap}',
      '.rq-check-item{font-size:11.5px;font-weight:700;color:#33405a;min-width:120px;word-break:break-word}',
      '.rq-check-detail{font-size:11px;color:#4a5670;flex:1 1 240px;word-break:break-word}',
      '.rq-check-key{font-family:Consolas,Menlo,monospace;font-size:9px;color:#8b96ab;white-space:nowrap}',
      '.rq-issues{display:flex;flex-direction:column;gap:4px}',
      '.rq-issue{border:1px solid rgba(23,38,74,.08);border-radius:8px;background:#fffdf9;padding:5px 8px;display:flex;flex-direction:column;gap:2px}',
      '.rq-issue-detail{font-size:11.5px;word-break:break-word}',
      '.rq-issue-sugg{font-size:11px;color:#047857;word-break:break-word}',
      '.rq-ai{border:1px dashed rgba(99,102,241,.45);border-radius:9px;background:rgba(99,102,241,.05);padding:6px 9px;display:flex;flex-direction:column;gap:4px}',
      '.rq-ai-h{font-size:11px;font-weight:800;color:#4338ca}',
      '.rq-ai-txt{font-size:11.5px;color:#33405a;word-break:break-word}',
      '.rq-hint{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px}',
      '@media(max-width:760px){.rq-root{padding:10px}}'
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

  /* 调用后端质检接口：POST /recon/qa；返回 Promise<规范化结果对象>（不 reject，错误转 ok:false） */
  function run(payload) {
    return new Promise(function (resolve) {
      var pl;
      if (payload && payload.case_id != null) pl = payload;
      else pl = buildPayload(payload || {});
      var cid = trim(pl.case_id);
      if (!cid) {
        resolve(normalizeResult({ ok: false, tool: 'recon_qa', code: 'BAD_REQUEST', message: '尚未绑定案件：请先 attachCaseDetail(box, caseId) 或传入 case_id' }));
        return;
      }
      var url = String(apiBase()).replace(/\/+$/, '') + '/recon/qa';
      var body;
      try { body = JSON.stringify(pl); }
      catch (e0) {
        resolve(normalizeResult({ ok: false, tool: 'recon_qa', code: 'BAD_REQUEST', message: '请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)) }));
        return;
      }
      function finishHttp(status, okHttp, txt) {
        var o = null;
        try { o = txt ? JSON.parse(txt) : null; } catch (e1) { o = null; }
        if (!okHttp) {
          var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
          resolve(normalizeResult({ ok: false, tool: 'recon_qa', code: (o && o.code) ? o.code : ('HTTP_' + status), message: 'HTTP ' + status + '：' + msg }));
          return;
        }
        if (!o || typeof o !== 'object') {
          resolve(normalizeResult({ ok: false, tool: 'recon_qa', code: 'BAD_RESPONSE', message: '后端返回不是合法 JSON：' + clip(txt, 200) }));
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
            resolve(normalizeResult({ ok: false, tool: 'recon_qa', code: 'NETWORK', message: '请求失败：' + (err && err.message ? err.message : String(err)) }));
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
            resolve(normalizeResult({ ok: false, tool: 'recon_qa', code: 'NETWORK', message: '网络错误：无法连接 ' + url }));
          };
          xhr.send(body);
        } catch (e3) {
          resolve(normalizeResult({ ok: false, tool: 'recon_qa', code: 'NETWORK', message: '请求失败：' + (e3 && e3.message ? e3.message : String(e3)) }));
        }
      }
    });
  }

  /* ================= 面板渲染 ================= */
  function renderChecklist(body, items) {
    if (!items.length) return;
    var sec = el('div', 'rq-section');
    sec.appendChild(el('div', 'rq-sec-h', '案件检查清单（' + items.length + ' 项）'));
    var wrap = el('div', 'rq-cl');
    for (var i = 0; i < items.length; i++) {
      var c = items[i];
      var row = el('div', 'rq-cl-row');
      var cls = c.ok === true ? 'rq-badge ok' : (c.ok === false ? 'rq-badge err' : 'rq-badge muted');
      row.appendChild(el('span', cls, clOkLabel(c.ok)));
      var txt = el('div', 'rq-cl-text');
      txt.appendChild(el('b', null, c.item));
      if (c.detail) txt.appendChild(el('div', null, c.detail));
      row.appendChild(txt);
      wrap.appendChild(row);
    }
    sec.appendChild(wrap);
    body.appendChild(sec);
  }

  function renderTarget(t) {
    var card = el('div', 'rq-card ' + (t.status === 'ok' || t.status === 'warn' || t.status === 'fail' ? t.status : 'unknown'));
    var head = el('div', 'rq-card-head');
    head.appendChild(el('span', 'rq-badge ' + typeCls(t.type), typeLabel(t.type)));
    head.appendChild(el('span', 'rq-card-name', t.name || t.id));
    head.appendChild(el('span', stCls(t.status), stLabel(t.status)));
    if (t.score != null) head.appendChild(el('span', 'rq-badge muted', '评分 ' + t.score));
    card.appendChild(head);
    var meta = 'id: ' + t.id + (t.ref ? '　ref: ' + t.ref : '') + '　检查项: ' + t.checks.length + '　问题: ' + t.issues.length;
    card.appendChild(el('div', 'rq-card-id', meta));

    if (t.checks.length) {
      var cw = el('div', 'rq-checks');
      for (var i = 0; i < t.checks.length; i++) {
        var c = t.checks[i];
        var row = el('div', 'rq-check');
        row.appendChild(el('span', stCls(c.status), stLabel(c.status)));
        row.appendChild(el('span', 'rq-check-item', c.item || c.key));
        row.appendChild(el('span', 'rq-check-detail', c.detail));
        row.appendChild(el('span', 'rq-check-key', c.key));
        cw.appendChild(row);
      }
      card.appendChild(cw);
    }
    if (t.issues.length) {
      var iw = el('div', 'rq-issues');
      iw.appendChild(el('div', 'rq-sec-h', '问题与建议（' + t.issues.length + '）'));
      for (var j = 0; j < t.issues.length; j++) {
        var is = t.issues[j];
        var ib = el('div', 'rq-issue');
        var top = el('div', 'rq-badges');
        top.appendChild(el('span', sevCls(is.severity), '严重度 ' + sevLabel(is.severity)));
        ib.appendChild(top);
        ib.appendChild(el('div', 'rq-issue-detail', is.detail));
        if (is.suggestion) ib.appendChild(el('div', 'rq-issue-sugg', '建议：' + is.suggestion));
        iw.appendChild(ib);
      }
      card.appendChild(iw);
    } else if (t.suggestions.length) {
      var sw0 = el('div', 'rq-issues');
      sw0.appendChild(el('div', 'rq-sec-h', '补拍/补录建议'));
      var ul0 = el('ul', 'rq-list');
      for (var s0 = 0; s0 < t.suggestions.length; s0++) ul0.appendChild(el('li', null, t.suggestions[s0]));
      sw0.appendChild(ul0);
      card.appendChild(sw0);
    }
    return card;
  }

  function renderResult(box, data, caseId) {
    var d = normalizeResult(data);
    clear(box);
    if (!d.ok) {
      var e = el('div', 'rq-err', (d.message || '现场重建质检失败') + (d.code ? '（' + d.code + '）' : ''));
      box.appendChild(e);
      return;
    }

    var body = el('div', 'rq-body');

    var top = el('div', 'rq-top');
    top.appendChild(el('span', overallCls(d.overall_status), overallLabel(d.overall_status)));
    top.appendChild(el('span', 'rq-badge ok', '通过 ' + d.stats.ok));
    top.appendChild(el('span', 'rq-badge warn', '警告 ' + d.stats.warn));
    top.appendChild(el('span', 'rq-badge err', '失败 ' + d.stats.fail));
    top.appendChild(el('span', 'rq-badge muted', '未知 ' + d.stats.unknown));
    top.appendChild(el('span', 'rq-badge info', '目标 ' + d.target_count));
    top.appendChild(el('span', 'rq-badge ' + (d.ai_enhanced ? 'info' : 'muted'), d.ai_enhanced ? 'AI 已增强' : '规则式确定性'));
    body.appendChild(top);

    var meta = '案件：' + (d.case_title || '(无标题)') + '（案号 ' + (d.case_no || '无') + '，' + d.case_id + '）';
    if (d.generated_at) meta += '　生成时间：' + d.generated_at;
    if (d.ai_error) meta += '　AI 状态：' + (d.ai_error_code || 'LLM_ERROR') + '（不影响确定性结果）';
    body.appendChild(el('div', 'rq-meta', meta));
    body.appendChild(el('div', 'rq-review', '须人工复核：' + REVIEW_LINE));

    if (d.summary) body.appendChild(el('div', 'rq-summary', d.summary));

    if (d.warnings.length || d.missing_tables.length) {
      var ws = el('div', 'rq-section');
      ws.appendChild(el('div', 'rq-sec-h', '警告与缺失表'));
      var wl = el('ul', 'rq-list');
      for (var w = 0; w < d.warnings.length; w++) wl.appendChild(el('li', null, d.warnings[w]));
      if (d.missing_tables.length) wl.appendChild(el('li', null, '缺失数据表：' + d.missing_tables.join('、')));
      ws.appendChild(wl);
      body.appendChild(ws);
    }

    renderChecklist(body, d.checklist);

    var ts = el('div', 'rq-section');
    ts.appendChild(el('div', 'rq-sec-h', '各目标质检明细（' + d.targets.length + '）'));
    if (!d.targets.length) {
      ts.appendChild(el('div', 'rq-empty', '本案暂无重建任务 / 场景模型 / 扫描会话 / 照片重建记录，无法生成逐项质检明细；请确认现场重建数据是否已入库。'));
    } else {
      for (var i = 0; i < d.targets.length; i++) ts.appendChild(renderTarget(d.targets[i]));
    }
    body.appendChild(ts);

    if (d.suggestions.length) {
      var gs = el('div', 'rq-section');
      gs.appendChild(el('div', 'rq-sec-h', '整体补拍 / 补录建议（' + d.suggestions.length + ' 条）'));
      var gl = el('ul', 'rq-list');
      for (var g = 0; g < d.suggestions.length; g++) gl.appendChild(el('li', null, d.suggestions[g]));
      gs.appendChild(gl);
      body.appendChild(gs);
    }

    if (d.ai_enhanced) {
      var ai = el('div', 'rq-ai');
      ai.appendChild(el('div', 'rq-ai-h', 'AI 补充建议（仅补充，不改变确定性检查结果；须人工复核）'));
      if (d.ai_summary) ai.appendChild(el('div', 'rq-ai-txt', d.ai_summary));
      if (d.ai_suggestions.length) {
        var al = el('ul', 'rq-list');
        for (var a = 0; a < d.ai_suggestions.length; a++) al.appendChild(el('li', null, d.ai_suggestions[a]));
        ai.appendChild(al);
      }
      if (d.ai_notes.length) {
        ai.appendChild(el('div', 'rq-ai-h', 'AI 提示（需人工核对）'));
        var nl = el('ul', 'rq-list');
        for (var n = 0; n < d.ai_notes.length; n++) nl.appendChild(el('li', null, d.ai_notes[n]));
        ai.appendChild(nl);
      }
      body.appendChild(ai);
    } else if (d.ai_error) {
      var aie = el('div', 'rq-ai');
      aie.appendChild(el('div', 'rq-ai-h', 'AI 补充未生效（' + (d.ai_error_code || 'LLM_ERROR') + '）'));
      aie.appendChild(el('div', 'rq-ai-txt', d.ai_error));
      body.appendChild(aie);
    }

    var tools = el('div', 'rq-toolbar');
    var md = buildMarkdown(d);
    var btnCopyMd = el('button', 'rq-btn', '复制 Markdown');
    btnCopyMd.type = 'button';
    var btnExport = el('button', 'rq-btn', '导出 .md');
    btnExport.type = 'button';
    var btnCopyJson = el('button', 'rq-btn', '复制 JSON');
    btnCopyJson.type = 'button';
    var tip = el('span', 'rq-meta', '导出内容与上方结果一致');
    btnCopyMd.onclick = function () {
      copyText(md, function (ok) { tip.textContent = ok ? '已复制 Markdown' : '复制失败：请手动选择文本'; });
    };
    btnExport.onclick = function () {
      var ok = exportMd(safeFileName(d.case_id || caseId), md);
      tip.textContent = ok ? '已导出 ' + safeFileName(d.case_id || caseId) : '导出失败';
    };
    btnCopyJson.onclick = function () {
      var js = '';
      try { js = JSON.stringify(d, null, 2); } catch (e2) { js = ''; }
      copyText(js, function (ok) { tip.textContent = ok ? '已复制 JSON' : '复制失败：请手动选择文本'; });
    };
    tools.appendChild(btnCopyMd);
    tools.appendChild(btnExport);
    tools.appendChild(btnCopyJson);
    tools.appendChild(tip);
    body.appendChild(tools);

    box.appendChild(body);
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.rq-root') : null;
    if (existing && existing.__xzRQ) {
      var old = existing.__xzRQ;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.result.appendChild(el('div', 'rq-empty', '已切换到案件 ' + cid + '，请重新开始质检。'));
        old.status.className = 'rq-status';
        old.status.textContent = '';
        old.lastData = null;
      }
      return existing;
    }

    var root = el('div', 'rq-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, disposed: false, lastData: null,
      useAi: null, incFrag: null, runBtn: null, status: null, result: null
    };

    var head = el('div', 'rq-head');
    head.appendChild(el('b', 'rq-title', '现场重建质检 / 补拍建议'));
    head.appendChild(el('span', 'rq-sub', '只读检查本案重建任务/模型/扫描会话/片段/照片重建的真实库内数据，输出缺口与补拍补录清单'));
    root.appendChild(head);

    var bar = el('div', 'rq-toolbar');
    var runBtn = el('button', 'rq-btn primary', '开始质检');
    runBtn.type = 'button';
    var btnClear = el('button', 'rq-btn', '清空');
    btnClear.type = 'button';
    var lblAi = el('label', 'rq-opt');
    var useAi = document.createElement('input');
    useAi.type = 'checkbox';
    useAi.checked = false;
    lblAi.appendChild(useAi);
    lblAi.appendChild(document.createTextNode('启用 AI 补充建议（可选）'));
    var lblFrag = el('label', 'rq-opt');
    var incFrag = document.createElement('input');
    incFrag.type = 'checkbox';
    incFrag.checked = true;
    lblFrag.appendChild(incFrag);
    lblFrag.appendChild(document.createTextNode('检查扫描碎片'));
    bar.appendChild(runBtn);
    bar.appendChild(btnClear);
    bar.appendChild(lblAi);
    bar.appendChild(lblFrag);
    root.appendChild(bar);

    var status = el('div', 'rq-status');
    root.appendChild(status);

    var result = el('div', 'rq-result');
    result.appendChild(el('div', 'rq-empty', '点击「开始质检」：后端只读检查本案真实重建数据（任务状态/模型路径与比例尺/扫描世界坐标系与锚点/碎片/质量指标），给出逐项 checks 与补拍补录建议；默认纯确定性，勾选后可追加 AI 补充建议。'));
    root.appendChild(result);
    root.appendChild(el('div', 'rq-hint', '本功能为辅助质检：不校验模型文件可读性，实际重建效果、比例尺与尺寸精度须在三维查看器及现场人工复核。'));

    st.useAi = useAi;
    st.incFrag = incFrag;
    st.runBtn = runBtn;
    st.status = status;
    st.result = result;

    function setBusy(b) {
      st.busy = b;
      runBtn.disabled = !!b;
      useAi.disabled = !!b;
      incFrag.disabled = !!b;
    }

    function doRun() {
      if (st.busy) return;
      if (!st.caseId) {
        status.className = 'rq-status err';
        status.textContent = '尚未绑定案件：请先 attachCaseDetail(box, caseId)。';
        return;
      }
      setBusy(true);
      clear(result);
      status.className = 'rq-status';
      status.textContent = '质检中…（只读检查本案真实重建数据，稍候）';
      result.appendChild(el('div', 'rq-loading', '正在只读检查重建任务 / 场景模型 / 扫描会话 / 片段 / 照片重建记录…'));
      run({ caseId: st.caseId, useAi: !!useAi.checked, includeFragments: !!incFrag.checked }).then(function (d) {
        if (st.disposed) return;
        setBusy(false);
        if (d && d.ok) {
          st.lastData = d;
          renderResult(result, d, st.caseId);
          status.className = 'rq-status ok';
          status.textContent = '质检完成：目标 ' + d.target_count + ' 个（通过 ' + d.stats.ok + ' / 警告 ' + d.stats.warn +
            ' / 失败 ' + d.stats.fail + ' / 未知 ' + d.stats.unknown + '），总体 ' + stLabel(d.overall_status) +
            '；' + (d.ai_enhanced ? '已含 AI 补充建议' : '确定性结果') + '；须人工复核。';
        } else {
          st.lastData = null;
          clear(result);
          result.appendChild(el('div', 'rq-err', ((d && d.message) ? d.message : '现场重建质检失败') +
            (d && d.code ? '（' + d.code + '）' : '')));
          status.className = 'rq-status err';
          status.textContent = '质检失败：' + ((d && d.message) ? d.message : '未知错误');
        }
      });
    }

    runBtn.onclick = doRun;
    btnClear.onclick = function () {
      if (st.busy) return;
      st.lastData = null;
      clear(result);
      result.appendChild(el('div', 'rq-empty', '已清空，请重新开始质检。'));
      status.className = 'rq-status';
      status.textContent = '';
    };

    root.__xzRQ = st;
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
      buildPayload: buildPayload,
      normalizeResult: normalizeResult,
      buildMarkdown: buildMarkdown,
      safeFileName: safeFileName,
      typeLabel: typeLabel,
      stLabel: stLabel,
      sevLabel: sevLabel
    }
  };
  G.XzReconQa = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
