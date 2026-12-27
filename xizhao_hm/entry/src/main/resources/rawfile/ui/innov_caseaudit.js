/* innov_caseaudit.js - 犀照「案件终检报告」前端面板
 * 挂载：案件详情 -> window.XzCaseAudit.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/casefile/audit'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /casefile/audit -> XzCaseAudit（只读计算）
 *      请求 { case_id, options:{ use_ai:true|false } }；响应见 c_app/xz_caseaudit.h
 * 展示：统计徽章（ok/warn/fail/unknown/score）、各维度分区与 checks（项状态/detail/refs）、
 *       缺失表/警告、AI summary/top_risks/recommendations/notes、citations、生成时间；
 *       须人工复核提示；提供 开始终检 / AI 总结复选框 / 清空 / 复制 Markdown / 复制 JSON / 导出 .md。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：buildPayload / normalizeResult / normalizeSections / normalizeStats / buildMarkdown /
 *         safeFileName / normalizeRefs / normalizeCitations 挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzCaseAudit && G.XzCaseAudit.attachCaseDetail) return;

  var STYLE_ID = 'xzCaseAuditStyle';
  var injected = false;
  var STATUS_LABEL = { ok: '正常', warn: '提示', fail: '失败', unknown: '未核查' };
  var STATUS_CLS = { ok: 'ok', warn: 'warn', fail: 'fail', unknown: 'unknown' };
  var LEVEL_LABEL = { high: '高', medium: '中', low: '低' };
  var TYPE_LABEL = {
    case: '案件', evidence: '证据', custody: '保管记录', document: '文书', deadline: '期限',
    conflict: '事实矛盾', kg_conflict: '图谱冲突', event: '事件', alert: '质检告警',
    report: '讯问报告', clue: '线索', todo: '待办', recon: '重建任务', scene_model: '现场模型',
    issue: '健康问题', item: '条目'
  };
  var MAX_CHECK_REFS = 12;
  var MAX_RISKS = 6;
  var MAX_RECS = 8;
  var MAX_NOTES = 6;
  var MAX_CITS = 200;
  var REVIEW_LINE = '本报告为确定性规则 + 大模型辅助生成的案件终检清单，须人工逐项复核';

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }
  function num(v, def) { var n = Number(v); return (isFinite(n) && n >= 0) ? Math.round(n) : def; }
  function arrStr(raw) {
    var arr = isArr(raw) ? raw : [], out = [], i, v;
    for (i = 0; i < arr.length; i++) {
      v = trim(arr[i]);
      if (v) out.push(v);
    }
    return out;
  }

  function statusLabel(s) {
    var k = str(s);
    return STATUS_LABEL[k] ? STATUS_LABEL[k] : '未核查';
  }
  function statusCls(s) {
    var k = str(s);
    return STATUS_CLS[k] || 'unknown';
  }
  function levelNorm(v) {
    var k = trim(v).toLowerCase();
    if (k === 'high' || k === 'critical' || k === '高') return 'high';
    if (k === 'low' || k === '低') return 'low';
    return 'medium';
  }
  function levelLabel(v) { return LEVEL_LABEL[levelNorm(v)] || '中'; }
  function typeLabel(t) {
    var k = str(t);
    return TYPE_LABEL[k] ? TYPE_LABEL[k] : (k || '条目');
  }
  function severityRank(s) { return s === 'fail' ? 3 : (s === 'warn' ? 2 : (s === 'unknown' ? 1 : 0)); }
  function worstStatus(list) {
    var worst = 0, i;
    for (i = 0; i < list.length; i++) worst = Math.max(worst, severityRank(list[i]));
    return worst >= 3 ? 'fail' : (worst === 2 ? 'warn' : (worst === 1 ? 'unknown' : 'ok'));
  }

  /* refs 规范化：只保留非空字符串、去重、最多 maxRefs 个 */
  function normalizeRefs(raw, maxRefs) {
    var arr = isArr(raw) ? raw : [];
    var out = [], seen = {}, i, r;
    for (i = 0; i < arr.length; i++) {
      r = typeof arr[i] === 'string' ? trim(arr[i]) : '';
      if (!r || seen[r]) continue;
      seen[r] = true;
      out.push(r);
      if (maxRefs && out.length >= maxRefs) break;
    }
    return out;
  }

  function normalizeChecks(raw) {
    var arr = isArr(raw) ? raw : [], out = [], i, it, st;
    for (i = 0; i < arr.length; i++) {
      it = arr[i];
      if (!it || typeof it !== 'object') continue;
      st = str(it.status);
      if (!STATUS_LABEL[st]) st = 'unknown';
      out.push({
        item: trim(it.item) || '（未命名检查项）',
        status: st,
        detail: str(it.detail),
        refs: normalizeRefs(it.refs, MAX_CHECK_REFS)
      });
    }
    return out;
  }

  function normalizeSections(raw) {
    var arr = isArr(raw) ? raw : [], out = [], i, it, checks, st, derived;
    for (i = 0; i < arr.length; i++) {
      it = arr[i];
      if (!it || typeof it !== 'object') continue;
      checks = normalizeChecks(it.checks);
      st = str(it.status);
      if (!STATUS_LABEL[st]) {
        derived = [];
        for (var j = 0; j < checks.length; j++) derived.push(checks[j].status);
        st = checks.length ? worstStatus(derived) : 'unknown';
      }
      out.push({
        dimension: trim(it.dimension) || '其他',
        status: st,
        summary: str(it.summary),
        checks: checks
      });
    }
    return out;
  }

  function computeStats(sections) {
    var s = { ok: 0, warn: 0, fail: 0, unknown: 0, total: 0, score: 0 };
    var i, j, checks, st;
    for (i = 0; i < sections.length; i++) {
      checks = sections[i].checks || [];
      for (j = 0; j < checks.length; j++) {
        st = checks[j].status;
        s.total++;
        if (st === 'ok') s.ok++;
        else if (st === 'warn') s.warn++;
        else if (st === 'fail') s.fail++;
        else s.unknown++;
      }
    }
    s.score = s.total > 0 ? Math.round(100 * s.ok / s.total) : 0;
    return s;
  }

  function normalizeStats(raw, sections) {
    var c = computeStats(sections), out, r;
    if (!raw || typeof raw !== 'object') return c;
    out = {
      ok: num(raw.ok, c.ok), warn: num(raw.warn, c.warn), fail: num(raw.fail, c.fail),
      unknown: num(raw.unknown, c.unknown), total: num(raw.total, c.total), score: num(raw.score, c.score)
    };
    if (raw.total == null) out.total = out.ok + out.warn + out.fail + out.unknown;
    if (raw.score == null) out.score = out.total > 0 ? Math.round(100 * out.ok / out.total) : 0;
    return out;
  }

  function normalizeAiItems(raw, isRisk, maxN) {
    var arr = isArr(raw) ? raw : [], out = [], i, it, text, refs;
    for (i = 0; i < arr.length; i++) {
      it = arr[i];
      if (!it || typeof it !== 'object') continue;
      text = trim(isRisk ? (it.risk || it.text || it.content) : (it.action || it.text || it.content || it.suggestion));
      if (!text) continue;
      refs = normalizeRefs(it.refs, 6);
      out.push(isRisk ? {
        risk: text, severity: levelNorm(it.severity), refs: refs
      } : {
        action: text, priority: levelNorm(it.priority), refs: refs
      });
      if (maxN && out.length >= maxN) break;
    }
    return out;
  }

  function normalizeNotes(raw) {
    var arr = isArr(raw) ? raw : [], out = [], i, v;
    for (i = 0; i < arr.length; i++) {
      v = trim(arr[i]);
      if (!v) continue;
      out.push(v);
      if (out.length >= MAX_NOTES) break;
    }
    return out;
  }

  /* citations 规范化：按 ref_id 去重；type/title/snippet 来自后端真实候选回填 */
  function normalizeCitations(raw) {
    var arr = isArr(raw) ? raw : [], out = [], seen = {}, i, c, ref;
    for (i = 0; i < arr.length; i++) {
      c = arr[i];
      if (!c || typeof c !== 'object') continue;
      ref = trim(c.ref_id);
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

  /* 构造请求体：{case_id, options:{use_ai}} */
  function buildPayload(payload) {
    var cid = '', opts = null, v, useAi = true;
    if (typeof payload === 'string') {
      cid = trim(payload);
    } else if (payload && typeof payload === 'object') {
      cid = trim(payload.case_id != null ? payload.case_id : payload.caseId);
      opts = (payload.options && typeof payload.options === 'object') ? payload.options : null;
      v = (opts && opts.use_ai !== undefined) ? opts.use_ai : payload.use_ai;
      if (v === false || v === 0 || v === 'false' || v === '0' || v === 'no') useAi = false;
      else if (v === true || v === 1 || v === 'true' || v === '1' || v === 'yes') useAi = true;
    }
    if (cid.length > 128) cid = cid.slice(0, 128);
    return { case_id: cid, options: { use_ai: useAi } };
  }

  /* 规范化后端响应（缺省字段补安全默认值，不做伪造） */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, tool: 'case_audit', code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'case_audit'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '案件终检失败')
      };
    }
    var sections = normalizeSections(d.sections);
    var stats = normalizeStats(d.stats, sections);
    return {
      ok: true,
      tool: str(d.tool || 'case_audit'),
      case_id: str(d.case_id),
      case_no: str(d.case_no),
      case_title: str(d.case_title),
      generated_at: str(d.generated_at),
      stats: stats,
      sections: sections,
      missing_tables: arrStr(d.missing_tables),
      warnings: arrStr(d.warnings),
      ai_summary: str(d.ai_summary),
      top_risks: normalizeAiItems(d.top_risks, true, MAX_RISKS),
      recommendations: normalizeAiItems(d.recommendations, false, MAX_RECS),
      notes: normalizeNotes(d.notes),
      citations: normalizeCitations(d.citations),
      candidate_count: num(d.candidate_count, 0),
      ai_enhanced: d.ai_enhanced === true,
      ai_error: str(d.ai_error),
      ai_error_code: str(d.ai_error_code),
      markdown: str(d.markdown),
      requires_human_review: d.requires_human_review !== false
    };
  }

  /* 由结构化字段拼 Markdown（与后端 C 侧同构；后端已给 markdown 时仅作导出兜底） */
  function buildMarkdown(data) {
    data = data || {};
    var sections = normalizeSections(data.sections);
    var stats = normalizeStats(data.stats, sections);
    var risks = normalizeAiItems(data.top_risks, true, MAX_RISKS);
    var recs = normalizeAiItems(data.recommendations, false, MAX_RECS);
    var notes = normalizeNotes(data.notes);
    var cits = normalizeCitations(data.citations);
    var missing = arrStr(data.missing_tables);
    var warnings = arrStr(data.warnings);
    var lines = [], i, j, sec, checks, refsTxt, x;
    lines.push('# 案件终检报告');
    lines.push('');
    lines.push('- 案件：' + (trim(data.case_title) || trim(data.case_id) || '（未知案件）'));
    lines.push('- 案号 / 案件ID：' + (trim(data.case_no) || '（无）') + ' / ' + (trim(data.case_id) || '（无）'));
    lines.push('- 生成时间：' + (trim(data.generated_at) || '（未知）'));
    lines.push('- 确定性检查：共 ' + stats.total + ' 项（正常 ' + stats.ok + ' / 提示 ' + stats.warn +
      ' / 失败 ' + stats.fail + ' / 未核查 ' + stats.unknown + '），检查项通过率 ' + stats.score + '%');
    lines.push('- 口径：score 仅为 status=ok 的检查项占比，不是案件质量、法律评价或定罪量刑依据。');
    lines.push('');
    lines.push('## 确定性终检');
    lines.push('');
    if (!sections.length) lines.push('- （无）');
    for (i = 0; i < sections.length; i++) {
      sec = sections[i];
      lines.push('### ' + sec.dimension + ' [' + sec.status + ']');
      lines.push(sec.summary || '（无摘要）');
      checks = sec.checks || [];
      if (!checks.length) lines.push('- （无检查项）');
      for (j = 0; j < checks.length; j++) {
        refsTxt = '';
        if (checks[j].refs.length) {
          refsTxt = '（refs: ';
          for (x = 0; x < checks[j].refs.length; x++) {
            if (x) refsTxt += ', ';
            refsTxt += checks[j].refs[x];
          }
          refsTxt += '）';
        }
        lines.push('- [' + checks[j].status + '] ' + checks[j].item + '：' + checks[j].detail + refsTxt);
      }
      lines.push('');
    }
    lines.push('## AI 总结与整改建议');
    lines.push('');
    if (data.ai_enhanced === true) {
      lines.push('### 总体结论');
      lines.push(trim(data.ai_summary) || '（无）');
      lines.push('');
      lines.push('### 主要风险（' + risks.length + ' 条）');
      if (!risks.length) lines.push('- （无）');
      for (i = 0; i < risks.length; i++) {
        refsTxt = risks[i].refs.length ? '（refs: ' + risks[i].refs.join(', ') + '）' : '';
        lines.push('- [' + risks[i].severity + '] ' + risks[i].risk + refsTxt);
      }
      lines.push('');
      lines.push('### 整改建议（' + recs.length + ' 条）');
      if (!recs.length) lines.push('- （无）');
      for (i = 0; i < recs.length; i++) {
        refsTxt = recs[i].refs.length ? '（refs: ' + recs[i].refs.join(', ') + '）' : '';
        lines.push('- [' + recs[i].priority + '] ' + recs[i].action + refsTxt);
      }
      lines.push('');
      lines.push('### 说明（' + notes.length + ' 条）');
      if (!notes.length) lines.push('- （无）');
      for (i = 0; i < notes.length; i++) lines.push('- ' + notes[i]);
      lines.push('');
      lines.push('### 引用（' + cits.length + ' 条）');
      if (!cits.length) lines.push('- （无）');
      for (i = 0; i < cits.length; i++) {
        lines.push('- [' + cits[i].type + '] ' + cits[i].title + '（' + cits[i].ref_id + '）' +
          (cits[i].snippet ? '：' + cits[i].snippet : ''));
      }
      lines.push('');
    } else {
      lines.push('未生成 AI 增强总结：' + (trim(data.ai_error) || '未启用（options.use_ai=false）。'));
      lines.push('');
    }
    lines.push('## 缺失数据表');
    if (!missing.length) lines.push('- （无）');
    for (i = 0; i < missing.length; i++) lines.push('- ' + missing[i]);
    lines.push('');
    lines.push('## 警告');
    if (!warnings.length) lines.push('- （无）');
    for (i = 0; i < warnings.length; i++) lines.push('- ' + warnings[i]);
    lines.push('');
    lines.push('> ' + REVIEW_LINE + '；不构成法律结论或专业评定。');
    lines.push('');
    return lines.join('\n');
  }

  function safeFileName(caseId) {
    var s = String(caseId || 'case').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'case';
    if (s.length > 48) s = s.slice(0, 48);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '案件终检报告_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) +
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
      '.ca-root{margin:6px 0 4px;border:1px solid rgba(13,148,136,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(240,253,250,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.ca-root *{box-sizing:border-box}',
      '.ca-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.ca-title{font-size:14px;font-weight:700}',
      '.ca-sub{font-size:10.5px;color:#64748b}',
      '.ca-row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.ca-check{display:inline-flex;align-items:center;gap:4px;font-size:11.5px;color:#334155;height:30px;padding:0 7px;border:1px solid rgba(13,148,136,.2);border-radius:8px;background:#fff;cursor:pointer;user-select:none}',
      '.ca-check input{margin:0;accent-color:#0d9488}',
      '.ca-btn{height:30px;font-size:11.5px;padding:0 11px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.ca-btn:hover{border-color:rgba(13,148,136,.6);color:#0f766e;background:rgba(13,148,136,.06)}',
      '.ca-btn:disabled{opacity:.5;cursor:not-allowed}',
      '.ca-btn.primary{background:linear-gradient(120deg,#0f766e,#14b8a6);border-color:transparent;color:#fff;font-weight:700}',
      '.ca-btn.mini{height:27px;font-size:11px;padding:0 9px}',
      '.ca-status{font-size:10.5px;color:#475569;white-space:pre-wrap}',
      '.ca-status.err{color:#a32857}.ca-status.ok{color:#0f766e}',
      '.ca-empty{font-size:11px;color:#7c8aa0;padding:4px 2px}',
      '.ca-review{font-size:11px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.ca-body{display:flex;flex-direction:column;gap:9px}',
      '.ca-meta{font-size:10.5px;color:#475569;display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.ca-badges{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.ca-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.ca-badge.info{background:rgba(13,148,136,.1);border-color:rgba(13,148,136,.4);color:#0f766e}',
      '.ca-badge.ok{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.ca-badge.warn{background:rgba(255,196,102,.2);border-color:rgba(255,196,102,.5);color:#8a6415}',
      '.ca-badge.fail{background:rgba(255,93,162,.14);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.ca-badge.unknown{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.4);color:#4b5563}',
      '.ca-badge.muted{background:rgba(148,163,184,.14);border-color:rgba(148,163,184,.32);color:#64748b}',
      '.ca-sec{border:1px solid rgba(23,38,74,.08);border-left:3px solid #14b8a6;border-radius:9px;background:#fbfefd;padding:8px 10px;display:flex;flex-direction:column;gap:5px}',
      '.ca-sec.warn{border-left-color:#f59e0b;background:#fffdf7}',
      '.ca-sec.fail{border-left-color:#ef4444;background:#fffafa}',
      '.ca-sec.unknown{border-left-color:#94a3b8;background:#f8fafc}',
      '.ca-sec-head{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.ca-dim{font-size:12.5px;font-weight:800}',
      '.ca-sec-sum{font-size:11px;color:#44506a;word-break:break-word}',
      '.ca-checks{display:flex;flex-direction:column;gap:4px}',
      '.ca-checkrow{border:1px solid rgba(23,38,74,.07);border-radius:8px;background:#fff;padding:5px 7px;display:flex;flex-direction:column;gap:2px}',
      '.ca-checktop{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.ca-checkitem{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.ca-checkdetail{font-size:11px;color:#3f4c63;word-break:break-word;white-space:pre-wrap}',
      '.ca-refs{display:flex;gap:4px;flex-wrap:wrap}',
      '.ca-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(13,148,136,.08);border:1px solid rgba(13,148,136,.22);color:#0f766e;word-break:break-all}',
      '.ca-warnbox{border:1px solid rgba(255,196,102,.5);border-radius:9px;background:rgba(255,196,102,.12);padding:6px 9px;display:flex;flex-direction:column;gap:4px}',
      '.ca-warnbox.err{border-color:rgba(255,93,162,.35);background:rgba(255,93,162,.07)}',
      '.ca-boxh{font-size:11px;font-weight:700;color:#8a6415}',
      '.ca-warnbox.err .ca-boxh{color:#a32857}',
      '.ca-boxlist{margin:0;padding-left:17px;display:flex;flex-direction:column;gap:2px;font-size:11px;color:#3f4c63}',
      '.ca-boxlist li{word-break:break-word}',
      '.ca-ai{border:1px solid rgba(13,148,136,.22);border-radius:9px;background:#fff;padding:8px 10px;display:flex;flex-direction:column;gap:6px}',
      '.ca-ai-h{font-size:12.5px;font-weight:800;color:#0f766e}',
      '.ca-ai-sum{font-size:12px;color:#33405a;background:rgba(13,148,136,.06);border:1px solid rgba(13,148,136,.18);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
      '.ca-subh{font-size:11px;font-weight:700;color:#44506a}',
      '.ca-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #14b8a6;border-radius:8px;background:#fbfefd;padding:6px 8px;display:flex;flex-direction:column;gap:4px}',
      '.ca-card.high{border-left-color:#ef4444;background:#fffafa}',
      '.ca-card.medium{border-left-color:#f59e0b;background:#fffdf7}',
      '.ca-card.low{border-left-color:#14b8a6;background:#f7fdfc}',
      '.ca-card-top{display:flex;gap:5px;align-items:center;flex-wrap:wrap}',
      '.ca-card-text{font-size:11.5px;word-break:break-word}',
      '.ca-list{margin:0;padding-left:17px;display:flex;flex-direction:column;gap:2px;font-size:11.5px;color:#33405a}',
      '.ca-list li{word-break:break-word}',
      '.ca-cits{display:flex;flex-direction:column;gap:5px}',
      '.ca-cit{border:1px solid rgba(23,38,74,.08);border-left:3px solid #14b8a6;border-radius:8px;background:#fbfefd;padding:6px 8px;display:flex;flex-direction:column;gap:3px}',
      '.ca-cit-top{display:flex;gap:5px;align-items:center;flex-wrap:wrap}',
      '.ca-cit-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.ca-cit-ref{font-family:Consolas,Menlo,monospace;font-size:9.5px;padding:1px 5px;border-radius:5px;background:rgba(23,38,74,.05);color:#44506a;word-break:break-all}',
      '.ca-cit-snip{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.ca-md{border:1px solid rgba(23,38,74,.1);border-radius:9px;background:#fff;padding:8px 10px;max-height:320px;overflow-y:auto;display:flex;flex-direction:column;gap:2px}',
      '.ca-md-line{font-size:11px;color:#33405a;white-space:pre-wrap;word-break:break-word;font-family:inherit}',
      '.ca-md-line.h{font-weight:800;color:#1b2436;margin-top:4px}',
      '.ca-md-line.q{color:#8a6415;font-style:italic}',
      '.ca-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.ca-tip{font-size:10.5px;color:#475569}',
      '.ca-hint{font-size:10px;color:#8a6415;background:rgba(255,196,102,.14);border:1px solid rgba(255,196,102,.4);border-radius:8px;padding:4px 8px}',
      '.ca-loading{font-size:11px;color:#0f766e}',
      '.ca-err{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:6px 8px;word-break:break-word;white-space:pre-wrap}',
      '@media(max-width:760px){.ca-root{padding:10px}}'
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

  /* 调用后端终检接口：POST /casefile/audit；返回 Promise<规范化结果对象>（不 reject，错误转 ok:false） */
  function run(payload) {
    return new Promise(function (resolve) {
      var p = buildPayload(payload);
      if (!p.case_id) {
        resolve({ ok: false, tool: 'case_audit', code: 'BAD_REQUEST', message: '尚未绑定案件：请先 attachCaseDetail(box, caseId) 或传入 case_id' });
        return;
      }
      var url = String(apiBase()).replace(/\/+$/, '') + '/casefile/audit';
      var body;
      try { body = JSON.stringify(p); }
      catch (e0) {
        resolve({ ok: false, tool: 'case_audit', code: 'BAD_REQUEST', message: '请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)) });
        return;
      }
      function finishHttp(status, okHttp, txt) {
        var o = null;
        try { o = txt ? JSON.parse(txt) : null; } catch (e1) { o = null; }
        if (!okHttp) {
          var msg = (o && (o.message || o.error)) ? (o.message || o.error) : clip(txt, 200);
          resolve({ ok: false, tool: 'case_audit', code: 'HTTP_' + status, message: 'HTTP ' + status + '：' + msg });
          return;
        }
        if (!o || typeof o !== 'object') {
          resolve({ ok: false, tool: 'case_audit', code: 'BAD_RESPONSE', message: '后端返回不是合法 JSON：' + clip(txt, 200) });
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
            resolve({ ok: false, tool: 'case_audit', code: 'NETWORK', message: '请求失败：' + (err && err.message ? err.message : String(err)) });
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
            resolve({ ok: false, tool: 'case_audit', code: 'NETWORK', message: '网络错误：无法连接 ' + url });
          };
          xhr.send(body);
        } catch (e3) {
          resolve({ ok: false, tool: 'case_audit', code: 'NETWORK', message: '请求失败：' + (e3 && e3.message ? e3.message : String(e3)) });
        }
      }
    });
  }

  /* ================= 面板渲染 ================= */
  function renderRefTags(parent, refs) {
    if (!refs || !refs.length) return;
    var box = el('div', 'ca-refs'), i;
    for (i = 0; i < refs.length; i++) box.appendChild(el('span', 'ca-ref', refs[i]));
    parent.appendChild(box);
  }

  function statusBadge(s) {
    return el('span', 'ca-badge ' + statusCls(s), statusLabel(s));
  }

  function renderSections(parent, sections) {
    var i, j, sec, wrap, head, checks, cr, top;
    for (i = 0; i < sections.length; i++) {
      sec = sections[i];
      wrap = el('div', 'ca-sec ' + statusCls(sec.status));
      head = el('div', 'ca-sec-head');
      head.appendChild(el('span', 'ca-dim', sec.dimension));
      head.appendChild(statusBadge(sec.status));
      wrap.appendChild(head);
      wrap.appendChild(el('div', 'ca-sec-sum', sec.summary || '（无摘要）'));
      checks = sec.checks || [];
      var list = el('div', 'ca-checks');
      for (j = 0; j < checks.length; j++) {
        cr = el('div', 'ca-checkrow');
        top = el('div', 'ca-checktop');
        top.appendChild(statusBadge(checks[j].status));
        top.appendChild(el('span', 'ca-checkitem', checks[j].item));
        cr.appendChild(top);
        cr.appendChild(el('div', 'ca-checkdetail', checks[j].detail || '（无详情）'));
        renderRefTags(cr, checks[j].refs);
        list.appendChild(cr);
      }
      if (!checks.length) list.appendChild(el('div', 'ca-empty', '该分区无检查项。'));
      wrap.appendChild(list);
      parent.appendChild(wrap);
    }
  }

  function renderWarnList(parent, title, items, cls) {
    if (!items || !items.length) return;
    var box = el('div', 'ca-warnbox ' + (cls || ''));
    box.appendChild(el('div', 'ca-boxh', title + '（' + items.length + ' 项）'));
    var ul = el('ul', 'ca-boxlist'), i;
    for (i = 0; i < items.length; i++) ul.appendChild(el('li', '', items[i]));
    box.appendChild(ul);
    parent.appendChild(box);
  }

  function renderAi(parent, d) {
    var i, it, card, top;
    if (!d.ai_enhanced) {
      var off = el('div', 'ca-warnbox');
      off.appendChild(el('div', 'ca-boxh', 'AI 总结未生成（确定性终检结果仍完整返回）'));
      off.appendChild(el('div', 'ca-checkdetail', d.ai_error ? ('原因：' + d.ai_error + (d.ai_error_code ? '（' + d.ai_error_code + '）' : '')) : '未启用 AI 总结（仅确定性终检结果）。'));
      parent.appendChild(off);
      return;
    }
    var box = el('div', 'ca-ai');
    box.appendChild(el('div', 'ca-ai-h', 'AI 总结（大模型基于真实检查与候选数据生成，须人工复核）'));
    box.appendChild(el('div', 'ca-ai-sum', d.ai_summary || '（模型未返回总体结论）'));

    box.appendChild(el('div', 'ca-subh', '主要风险（' + d.top_risks.length + ' 条）'));
    if (!d.top_risks.length) {
      box.appendChild(el('div', 'ca-empty', '模型未给出带有效引用的主要风险。'));
    } else {
      for (i = 0; i < d.top_risks.length; i++) {
        it = d.top_risks[i];
        card = el('div', 'ca-card ' + it.severity);
        top = el('div', 'ca-card-top');
        top.appendChild(el('span', 'ca-badge ' + (it.severity === 'high' ? 'fail' : (it.severity === 'low' ? 'ok' : 'warn')), '严重度 ' + levelLabel(it.severity)));
        top.appendChild(el('div', 'ca-card-text', it.risk));
        card.appendChild(top);
        renderRefTags(card, it.refs);
        box.appendChild(card);
      }
    }

    box.appendChild(el('div', 'ca-subh', '整改建议（' + d.recommendations.length + ' 条）'));
    if (!d.recommendations.length) {
      box.appendChild(el('div', 'ca-empty', '模型未给出带有效引用的整改建议。'));
    } else {
      for (i = 0; i < d.recommendations.length; i++) {
        it = d.recommendations[i];
        card = el('div', 'ca-card ' + it.priority);
        top = el('div', 'ca-card-top');
        top.appendChild(el('span', 'ca-badge ' + (it.priority === 'high' ? 'fail' : (it.priority === 'low' ? 'ok' : 'warn')), '优先级 ' + levelLabel(it.priority)));
        top.appendChild(el('div', 'ca-card-text', it.action));
        card.appendChild(top);
        renderRefTags(card, it.refs);
        box.appendChild(card);
      }
    }

    box.appendChild(el('div', 'ca-subh', '说明（' + d.notes.length + ' 条）'));
    if (!d.notes.length) {
      box.appendChild(el('div', 'ca-empty', '模型未给出说明。'));
    } else {
      var ul = el('ul', 'ca-list');
      for (i = 0; i < d.notes.length; i++) ul.appendChild(el('li', '', d.notes[i]));
      box.appendChild(ul);
    }
    parent.appendChild(box);
  }

  function renderCitations(parent, cits) {
    var wrap = el('div', 'ca-sec');
    var head = el('div', 'ca-sec-head');
    head.appendChild(el('span', 'ca-dim', '引用'));
    head.appendChild(el('span', 'ca-badge info', cits.length + ' 条'));
    wrap.appendChild(head);
    if (!cits.length) {
      wrap.appendChild(el('div', 'ca-empty', '无引用：模型未给出可追溯到候选池的条目（或未启用 AI 总结）。'));
      parent.appendChild(wrap);
      return;
    }
    var list = el('div', 'ca-cits'), i, c, card, top;
    for (i = 0; i < cits.length; i++) {
      c = cits[i];
      card = el('div', 'ca-cit');
      top = el('div', 'ca-cit-top');
      top.appendChild(el('span', 'ca-badge info', typeLabel(c.type)));
      top.appendChild(el('span', 'ca-cit-title', c.title));
      card.appendChild(top);
      card.appendChild(el('div', 'ca-cit-ref', c.ref_id));
      if (c.snippet) card.appendChild(el('div', 'ca-cit-snip', c.snippet));
      list.appendChild(card);
    }
    wrap.appendChild(list);
    parent.appendChild(wrap);
  }

  function renderMarkdownLines(container, mdText) {
    var lines = String(mdText == null ? '' : mdText).split(/\r\n|\r|\n/);
    if (!lines.length) lines = [''];
    var i, line, t, cls;
    for (i = 0; i < lines.length; i++) {
      line = lines[i];
      t = trim(line);
      cls = 'ca-md-line';
      if (t.charAt(0) === '#') cls += ' h';
      if (t.charAt(0) === '>') cls += ' q';
      container.appendChild(el('div', cls, line === '' ? ' ' : line));
    }
  }

  function renderResult(box, d) {
    clear(box);
    var md = d.markdown && d.markdown ? d.markdown : buildMarkdown(d);
    var body = el('div', 'ca-body');

    body.appendChild(el('div', 'ca-review',
      '需人工复核：本报告由确定性规则 + 大模型辅助生成（候选 ' + (d.candidate_count || 0) + ' 条，引用 ' +
      d.citations.length + ' 条）；仅作办案辅助，须办案人员逐项复核，不得直接作为法律结论。'));

    var meta = el('div', 'ca-meta');
    meta.appendChild(el('span', 'ca-badge info', '案件 ' + (d.case_no || d.case_id || '（未知）')));
    meta.appendChild(el('span', '', '案件：' + (d.case_title || '（无标题）')));
    meta.appendChild(el('span', '', '生成时间：' + (d.generated_at || '（未知）')));
    body.appendChild(meta);

    var badges = el('div', 'ca-badges');
    badges.appendChild(el('span', 'ca-badge ok', '正常 ' + d.stats.ok));
    badges.appendChild(el('span', 'ca-badge warn', '提示 ' + d.stats.warn));
    badges.appendChild(el('span', 'ca-badge fail', '失败 ' + d.stats.fail));
    badges.appendChild(el('span', 'ca-badge unknown', '未核查 ' + d.stats.unknown));
    badges.appendChild(el('span', 'ca-badge info', '共 ' + d.stats.total + ' 项'));
    badges.appendChild(el('span', 'ca-badge info', '检查项通过率 ' + d.stats.score + '%'));
    badges.appendChild(el('span', 'ca-badge ' + (d.ai_enhanced ? 'ok' : 'muted'), d.ai_enhanced ? 'AI 已增强' : '仅确定性'));
    badges.appendChild(el('span', 'ca-badge muted', '候选 ' + (d.candidate_count || 0) + ' 条'));
    body.appendChild(badges);

    if (d.missing_tables.length) {
      var mb = el('div', 'ca-warnbox');
      mb.appendChild(el('div', 'ca-boxh', '缺失数据表（相关检查按未核查处理）'));
      var mt = el('div', 'ca-refs'), mi;
      for (mi = 0; mi < d.missing_tables.length; mi++) mt.appendChild(el('span', 'ca-badge unknown', d.missing_tables[mi]));
      mb.appendChild(mt);
      body.appendChild(mb);
    }
    renderWarnList(body, '警告', d.warnings, '');

    var secWrap = el('div', 'ca-body');
    secWrap.appendChild(el('div', 'ca-ai-h', '确定性终检（' + d.sections.length + ' 个维度）'));
    renderSections(secWrap, d.sections);
    body.appendChild(secWrap);

    var aiWrap = el('div', 'ca-body');
    aiWrap.appendChild(el('div', 'ca-ai-h', 'AI 总结与整改建议'));
    renderAi(aiWrap, d);
    body.appendChild(aiWrap);

    renderCitations(body, d.citations);

    var secMd = el('div', 'ca-sec');
    var mdHead = el('div', 'ca-sec-head');
    mdHead.appendChild(el('span', 'ca-dim', 'Markdown 报告预览（纯文本安全渲染）'));
    secMd.appendChild(mdHead);
    var mdBox = el('div', 'ca-md');
    renderMarkdownLines(mdBox, md);
    secMd.appendChild(mdBox);
    body.appendChild(secMd);

    box.appendChild(body);
    return md;
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.ca-root') : null;
    if (existing && existing.__xzCA) {
      var old = existing.__xzCA;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        clear(old.result);
        old.result.appendChild(el('div', 'ca-empty', '已切换到案件 ' + cid + '，请重新开始终检。'));
        old.status.className = 'ca-status';
        old.status.textContent = '';
        old.lastData = null;
        setToolsDisabled(old, true);
      }
      return existing;
    }

    var root = el('div', 'ca-root');
    root.setAttribute('data-case', cid);
    var st = {
      caseId: cid, root: root, busy: false, disposed: false, lastData: null,
      aiChk: null, runBtn: null, status: null, result: null, tip: null,
      btnCopy: null, btnExport: null, btnCopyJson: null
    };

    var head = el('div', 'ca-head');
    head.appendChild(el('b', 'ca-title', '案件终检报告（确定性清单 + 大模型总结）'));
    head.appendChild(el('span', 'ca-sub', '只读核查本案真实数据；引用 ref_id 可回库核对，缺表如实标注'));
    root.appendChild(head);

    var row = el('div', 'ca-row');
    var chkWrap = el('label', 'ca-check');
    var aiChk = document.createElement('input');
    aiChk.type = 'checkbox';
    aiChk.checked = true;
    chkWrap.appendChild(aiChk);
    chkWrap.appendChild(document.createTextNode('AI 总结'));
    var runBtn = el('button', 'ca-btn primary', '开始终检');
    runBtn.type = 'button';
    var btnClear = el('button', 'ca-btn', '清空');
    btnClear.type = 'button';
    row.appendChild(chkWrap);
    row.appendChild(runBtn);
    row.appendChild(btnClear);
    root.appendChild(row);

    var tools = el('div', 'ca-tools');
    var btnCopy = el('button', 'ca-btn mini', '复制 Markdown');
    btnCopy.type = 'button';
    var btnCopyJson = el('button', 'ca-btn mini', '复制 JSON');
    btnCopyJson.type = 'button';
    var btnExport = el('button', 'ca-btn mini', '导出 .md');
    btnExport.type = 'button';
    var tip = el('span', 'ca-tip', '');
    tools.appendChild(btnCopy);
    tools.appendChild(btnCopyJson);
    tools.appendChild(btnExport);
    tools.appendChild(tip);
    root.appendChild(tools);

    var status = el('div', 'ca-status');
    root.appendChild(status);

    var result = el('div', 'ca-result');
    result.appendChild(el('div', 'ca-empty',
      '点击「开始终检」：后端只读核查本案真实数据（证据/保管链/期限/矛盾/文书/时间线/讯问质量/线索待办/现场重建等），生成确定性终检清单；勾选「AI 总结」时另调用已配置大模型给出总体结论与整改建议（反幻觉引用）。'));
    root.appendChild(result);
    root.appendChild(el('div', 'ca-hint',
      '终检报告仅作办案辅助，须人工逐项复核；score 仅为 status=ok 的检查项占比，不是案件质量或法律结论；不编造法条/证据/日期。'));

    st.aiChk = aiChk;
    st.runBtn = runBtn;
    st.status = status;
    st.result = result;
    st.tip = tip;
    st.btnCopy = btnCopy;
    st.btnExport = btnExport;
    st.btnCopyJson = btnCopyJson;

    function setBusy(b) {
      st.busy = b;
      runBtn.disabled = !!b;
      aiChk.disabled = !!b;
      btnClear.disabled = !!b;
      setToolsDisabled(st, !!b || !st.lastData);
    }

    function doRun() {
      if (st.busy) return;
      if (!st.caseId) {
        status.className = 'ca-status err';
        status.textContent = '尚未绑定案件：请先 attachCaseDetail(box, caseId)。';
        return;
      }
      var useAi = aiChk.checked !== false;
      setBusy(true);
      clear(result);
      tip.textContent = '';
      status.className = 'ca-status';
      status.textContent = useAi ? '终检中…（只读核查本案真实数据并调用大模型，稍候）' : '终检中…（只读核查本案真实数据，未启用 AI 总结）';
      result.appendChild(el('div', 'ca-loading', useAi ? '正在只读核查本案真实数据并生成 AI 总结…' : '正在只读核查本案真实数据，生成确定性终检清单…'));
      run({ case_id: st.caseId, options: { use_ai: useAi } }).then(function (d) {
        if (st.disposed) return;
        setBusy(false);
        if (d && d.ok) {
          st.lastData = d;
          renderResult(result, d);
          setToolsDisabled(st, false);
          status.className = 'ca-status ok';
          status.textContent = '终检完成：共 ' + d.stats.total + ' 项检查（正常 ' + d.stats.ok + ' / 提示 ' +
            d.stats.warn + ' / 失败 ' + d.stats.fail + ' / 未核查 ' + d.stats.unknown + '），检查项通过率 ' +
            d.stats.score + '%；' + (d.ai_enhanced ? 'AI 总结已生成' : (d.ai_error ? 'AI 总结未生成（确定性结果已返回）' : '未启用 AI 总结')) + '；须人工复核。';
        } else {
          st.lastData = null;
          setToolsDisabled(st, true);
          clear(result);
          var msg = (d && d.message) ? d.message : '案件终检失败';
          result.appendChild(el('div', 'ca-err', msg + (d && d.code ? '（' + d.code + '）' : '')));
          status.className = 'ca-status err';
          status.textContent = '终检失败：' + msg;
        }
      });
    }

    runBtn.onclick = doRun;
    btnClear.onclick = function () {
      if (st.busy) return;
      st.lastData = null;
      setToolsDisabled(st, true);
      clear(result);
      result.appendChild(el('div', 'ca-empty', '已清空，请重新开始终检。'));
      status.className = 'ca-status';
      status.textContent = '';
      tip.textContent = '';
    };
    btnCopy.onclick = function () {
      if (!st.lastData) return;
      var md = st.lastData.markdown && st.lastData.markdown ? st.lastData.markdown : buildMarkdown(st.lastData);
      copyText(md, function (ok) {
        tip.textContent = ok ? '已复制 Markdown 到剪贴板。' : '复制失败：当前环境不支持剪贴板，请使用「导出 .md」。';
      });
    };
    btnCopyJson.onclick = function () {
      if (!st.lastData) return;
      var js = '';
      try { js = JSON.stringify(st.lastData, null, 2); } catch (e) { js = ''; }
      copyText(js, function (ok) {
        tip.textContent = ok ? '已复制 JSON 到剪贴板。' : '复制失败：当前环境不支持剪贴板。';
      });
    };
    btnExport.onclick = function () {
      if (!st.lastData) return;
      var md = st.lastData.markdown && st.lastData.markdown ? st.lastData.markdown : buildMarkdown(st.lastData);
      var ok = exportMd(safeFileName(st.caseId || st.lastData.case_id), md);
      tip.textContent = ok ? '已开始导出 .md 文件。' : '导出失败：当前环境不支持文件下载。';
    };
    setToolsDisabled(st, true);

    root.__xzCA = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    return root;
  }

  function setToolsDisabled(st, b) {
    if (!st) return;
    if (st.btnCopy) st.btnCopy.disabled = !!b;
    if (st.btnExport) st.btnExport.disabled = !!b;
    if (st.btnCopyJson) st.btnCopyJson.disabled = !!b;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    run: run,
    state: function () { return { stylesInjected: injected }; },
    _core: {
      buildPayload: buildPayload,
      normalizeResult: normalizeResult,
      normalizeSections: normalizeSections,
      normalizeChecks: normalizeChecks,
      normalizeStats: normalizeStats,
      computeStats: computeStats,
      normalizeRefs: normalizeRefs,
      normalizeCitations: normalizeCitations,
      normalizeAiItems: normalizeAiItems,
      normalizeNotes: normalizeNotes,
      buildMarkdown: buildMarkdown,
      safeFileName: safeFileName,
      statusLabel: statusLabel,
      statusCls: statusCls,
      levelNorm: levelNorm,
      typeLabel: typeLabel
    }
  };
  G.XzCaseAudit = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
