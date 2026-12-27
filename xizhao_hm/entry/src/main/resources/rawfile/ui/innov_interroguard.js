/* innov_interroguard.js - 犀照「讯问合规实时护航（规则 + 大模型语义检查）」前端面板
 * 挂载：案件详情 → window.XzInterroGuard.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/interrog/guard'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /interrog/guard -> XzInterrogGuard（只读计算）
 *      请求/响应契约见 c_app/xz_interroguard.h
 * 展示：讯问文本输入、可选转写会话 ID、起止时间、侦查人员人数、权利告知/未成年人/在押/大模型开关；
 *      风险徽章、违规列表（类别/风险/原文引语/说明/依据/建议/来源）、checklist、summary、llm_summary；
 *      ai_enhanced=false 时如实显示 ai_error（绝不伪造大模型结果）；加载/错误/空态真实显示；
 *      须人工复核提示；复制 JSON / 复制 Markdown / 导出 .md。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：normalizeResult / buildPayload / toMarkdown / toJson 等挂载在 _core，供 Node 测试。
 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzInterroGuard && G.XzInterroGuard.attachCaseDetail) return;

  var STYLE_ID = 'xzInterroGuardStyle';
  var injected = false;

  var RISK_LABEL = { high: '高风险', medium: '中风险', low: '低风险' };
  var CAT_LABEL = {
    threat: '威胁恐吓', inducement: '引诱/承诺利益', trickery: '欺骗/指供诱供',
    coercion: '逼供/胁迫', fatigue: '疲劳审讯', other: '其他'
  };
  var SRC_LABEL = { rule: '规则命中', llm: '大模型语义' };
  var CHECK_LABEL = { t: '通过', f: '不通过', n: '待核实' };

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }

  function toNum(v) {
    if (typeof v === 'number' && isFinite(v)) return v;
    if (typeof v === 'string' && v !== '') {
      var n = parseFloat(v);
      if (!isNaN(n) && isFinite(n)) return n;
    }
    return null;
  }
  function intOrNull(v) {
    if (v === '' || v == null) return null;
    var n = typeof v === 'number' ? v : parseInt(v, 10);
    if (isNaN(n)) return null;
    if (n < 0) n = 0;
    if (n > 9999) n = 9999;
    return n;
  }
  function normRisk(r) {
    var t = trim(r).toLowerCase();
    if (t === 'high' || t === 'medium' || t === 'low') return t;
    return 'low';
  }
  function normCat(c) {
    var t = trim(c).toLowerCase();
    if (CAT_LABEL[t]) return t;
    return 'other';
  }
  function riskLabel(r) { return RISK_LABEL[normRisk(r)] || '低风险'; }
  function catLabel(c) { var k = normCat(c); return CAT_LABEL[k] || '其他'; }
  function srcLabel(s) { return SRC_LABEL[trim(s).toLowerCase()] || trim(s); }

  function formatDuration(mins) {
    if (mins == null || typeof mins !== 'number' || !isFinite(mins)) return '时长不可计算';
    if (mins < 60) return mins + ' 分钟';
    var h = Math.floor(mins / 60), m = Math.round(mins % 60);
    return h + ' 小时' + (m ? ' ' + m + ' 分钟' : '') + '（' + mins + ' 分钟）';
  }

  /* 构造请求体：只携带非空字段 */
  function buildPayload(o) {
    var opts = o || {};
    var p = {};
    var cid = trim(opts.caseId || opts.case_id || '');
    if (cid) p.case_id = cid;
    var text = str(opts.text != null ? opts.text : '');
    if (trim(text)) p.text = text;
    var tid = trim(opts.transcript_id || '');
    if (tid) p.transcript_id = tid;
    if (trim(opts.start_at)) p.start_at = trim(opts.start_at);
    if (trim(opts.end_at)) p.end_at = trim(opts.end_at);
    var parts = {}, hasParts = false;
    var it = intOrNull(opts.interrogators);
    if (it != null) { parts.interrogators = it; hasParts = true; }
    var rc = intOrNull(opts.recorders);
    if (rc != null) { parts.recorders = rc; hasParts = true; }
    if (hasParts) p.participants = parts;
    var sus = {}, hasSus = false;
    if (opts.minor === true || opts.minor === false) { sus.minor = !!opts.minor; hasSus = true; }
    if (opts.is_detained === true || opts.is_detained === false) { sus.is_detained = !!opts.is_detained; hasSus = true; }
    if (opts.guardian_present === true || opts.guardian_present === false) { sus.guardian_present = !!opts.guardian_present; hasSus = true; }
    if (hasSus) p.suspect = sus;
    if (opts.rights_notified === true || opts.rights_notified === false) p.rights_notified = !!opts.rights_notified;
    p.options = { use_ai: opts.use_ai !== false };
    return p;
  }

  /* 规范化后端响应（保持契约字段；不做任何伪造） */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, code: 'BAD_RESPONSE', message: '后端未返回有效结果。', error: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        tool: str(d.tool || 'interrog_guard'),
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '讯问合规检查失败'),
        error: str(d.error || d.message || '讯问合规检查失败')
      };
    }
    var out = {
      ok: true,
      tool: str(d.tool || 'interrog_guard'),
      case_id: str(d.case_id),
      duration_minutes: toNum(d.duration_minutes),
      risk_level: normRisk(d.risk_level),
      violations: [],
      checklist: [],
      summary: str(d.summary),
      ai_enhanced: d.ai_enhanced === true,
      ai_error: str(d.ai_error),
      llm_summary: str(d.llm_summary),
      requires_human_review: true
    };
    var vs = isArr(d.violations) ? d.violations : [];
    for (var i = 0; i < vs.length; i++) {
      var v = vs[i];
      if (!v || typeof v !== 'object') continue;
      out.violations.push({
        id: str(v.id) || ('v' + (out.violations.length + 1)),
        category: normCat(v.category),
        risk: normRisk(v.risk),
        quote: str(v.quote),
        explanation: str(v.explanation),
        basis: str(v.basis),
        suggestion: str(v.suggestion),
        source: str(v.source).toLowerCase() === 'llm' ? 'llm' : 'rule'
      });
    }
    var cs = isArr(d.checklist) ? d.checklist : [];
    for (var j = 0; j < cs.length; j++) {
      var c = cs[j];
      if (!c || typeof c !== 'object') continue;
      var okv = null;
      if (c.ok === true) okv = true;
      else if (c.ok === false) okv = false;
      out.checklist.push({ item: str(c.item), ok: okv, detail: str(c.detail) });
    }
    return out;
  }

  function toJson(raw) {
    var d = normalizeResult(raw);
    try { return JSON.stringify(d, null, 2); } catch (e) { return '{}'; }
  }

  function checkState(ok) {
    if (ok === true) return 't';
    if (ok === false) return 'f';
    return 'n';
  }

  function toMarkdown(raw) {
    var d = normalizeResult(raw);
    if (!d.ok) return '# 讯问合规检查结果\n\n检查失败（' + d.code + '）：' + d.message + '\n';
    var L = [];
    L.push('# 讯问合规检查结果');
    L.push('');
    if (d.case_id) L.push('- 案件：' + d.case_id);
    L.push('- 风险等级：' + riskLabel(d.risk_level) + '（' + d.risk_level + '）');
    L.push('- 讯问时长：' + formatDuration(d.duration_minutes));
    L.push('- 大模型语义检查：' + (d.ai_enhanced ? '已增强' : ('未增强' + (d.ai_error ? '（' + d.ai_error + '）' : ''))));
    L.push('- 确定性总述：' + (d.summary || '（无）'));
    if (d.llm_summary) L.push('- 大模型总述：' + d.llm_summary);
    L.push('');
    L.push('## 风险项（' + d.violations.length + ' 项）');
    L.push('');
    if (!d.violations.length) {
      L.push('（未发现违规项）');
    } else {
      for (var i = 0; i < d.violations.length; i++) {
        var v = d.violations[i];
        L.push((i + 1) + '. [' + riskLabel(v.risk) + ' / ' + catLabel(v.category) + ' / ' + srcLabel(v.source) + ']');
        if (v.quote) L.push('   - 原文引语：' + v.quote);
        if (v.explanation) L.push('   - 说明：' + v.explanation);
        if (v.basis) L.push('   - 依据：' + v.basis);
        if (v.suggestion) L.push('   - 建议：' + v.suggestion);
      }
    }
    L.push('');
    L.push('## 检查清单');
    L.push('');
    if (!d.checklist.length) {
      L.push('（无）');
    } else {
      for (var j = 0; j < d.checklist.length; j++) {
        var c = d.checklist[j];
        var st = checkState(c.ok);
        L.push('- [' + CHECK_LABEL[st] + '] ' + (c.item || '（未命名项）') + (c.detail ? '：' + c.detail : ''));
      }
    }
    L.push('');
    L.push('> 本结果为办案辅助提示，不替代法制审核/案件审核，须由办案人员人工复核；法律条文与适用请以现行规定及原始卷宗为准。');
    return L.join('\n') + '\n';
  }

  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.ig-root{margin:6px 0 4px;border:1px solid rgba(37,99,235,.28);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(246,249,255,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.ig-root *{box-sizing:border-box}',
      '.ig-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.ig-title{font-size:14px;font-weight:700}',
      '.ig-sub{font-size:10.5px;color:#7a879f}',
      '.ig-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.ig-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.ig-btn:hover{border-color:rgba(37,99,235,.5);color:#1d4ed8;background:rgba(37,99,235,.05)}',
      '.ig-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.ig-btn.primary{background:linear-gradient(120deg,#1d4ed8,#3b82f6);border-color:transparent;color:#fff;font-weight:700}',
      '.ig-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.ig-ta{width:100%;min-height:96px;resize:vertical;border:1px solid rgba(23,38,74,.14);border-radius:9px;background:#fff;color:#1b2436;padding:7px 9px;font-family:inherit;font-size:12px;line-height:1.5}',
      '.ig-in{height:27px;font-size:11px;border:1px solid rgba(23,38,74,.14);border-radius:8px;background:#fff;color:#1b2436;padding:0 7px;font-family:inherit;min-width:0}',
      '.ig-in.wide{width:150px}.ig-in.short{width:58px}.ig-in.time{width:158px}',
      '.ig-lbl{font-size:10.5px;color:#51607a;white-space:nowrap}',
      '.ig-chip{display:inline-flex;align-items:center;gap:4px;height:26px;padding:0 9px;border:1px solid rgba(23,38,74,.14);border-radius:8px;background:#fff;font-size:11px;color:#33405a;cursor:pointer;user-select:none}',
      '.ig-chip input{margin:0;width:12px;height:12px;cursor:pointer}',
      '.ig-chip.on{border-color:rgba(37,99,235,.55);background:rgba(37,99,235,.07);color:#1d4ed8;font-weight:700}',
      '.ig-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.ig-status.err{color:#a32857}.ig-status.ok{color:#1e7d4f}',
      '.ig-hint{font-size:10px;color:#8b96ab}',
      '.ig-review{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.15);border:1px solid rgba(255,196,102,.45);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '.ig-results{display:flex;flex-direction:column;gap:8px}',
      '.ig-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.ig-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.ig-sec-h b{font-size:12.5px}',
      '.ig-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.ig-badge.high{background:rgba(220,38,38,.14);border-color:rgba(220,38,38,.5);color:#a32857}',
      '.ig-badge.medium{background:rgba(245,158,11,.18);border-color:rgba(245,158,11,.55);color:#92400e}',
      '.ig-badge.low{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.ig-badge.dim{background:rgba(14,165,233,.10);border-color:rgba(14,165,233,.35);color:#0b6a8a}',
      '.ig-badge.t{background:rgba(74,222,128,.14);border-color:rgba(74,222,128,.4);color:#1e7d4f}',
      '.ig-badge.f{background:rgba(220,38,38,.14);border-color:rgba(220,38,38,.5);color:#a32857}',
      '.ig-badge.n{background:rgba(148,163,184,.2);border-color:rgba(148,163,184,.45);color:#4b5563}',
      '.ig-explain{font-size:11px;color:#3d4a63;white-space:pre-wrap;word-break:break-word}',
      '.ig-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #94a3b8;border-radius:9px;background:#fff;padding:8px 10px;display:flex;flex-direction:column;gap:4px}',
      '.ig-card.high{border-left-color:#dc2626}.ig-card.medium{border-left-color:#f59e0b}.ig-card.low{border-left-color:#4ade80}',
      '.ig-card-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.ig-quote{font-size:11px;color:#33405a;background:rgba(37,99,235,.05);border-left:2px solid rgba(37,99,235,.35);border-radius:0 6px 6px 0;padding:4px 8px;white-space:pre-wrap;word-break:break-word}',
      '.ig-meta{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.ig-notes{font-size:10.5px;color:#64748b;word-break:break-word}',
      '.ig-ck{display:flex;align-items:flex-start;gap:6px;flex-wrap:wrap;font-size:11px;padding:4px 0;border-bottom:1px dashed rgba(23,38,74,.08)}',
      '.ig-ck:last-child{border-bottom:none}',
      '.ig-ck-item{font-weight:700;color:#1b2436;white-space:nowrap}',
      '.ig-ck-detail{color:#4a5670;flex:1;min-width:150px;word-break:break-word}',
      '.ig-ai-sum{font-size:11px;color:#33405a;white-space:pre-wrap;word-break:break-word}',
      '.ig-ai-err{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.14);border-radius:7px;padding:5px 9px;word-break:break-word}',
      '.ig-empty{font-size:11px;color:#7a879f;padding:3px 2px}',
      '.ig-err{font-size:10.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.3);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '@media(max-width:760px){.ig-root{padding:10px}.ig-in.time{width:100%}}'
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
  function safeFileName(s) {
    return str(s).replace(/[^0-9A-Za-z_\-]+/g, '_').slice(0, 40) || 'interrog_guard';
  }

  /* 调用后端检查：POST /interrog/guard；payload 可为对象或已序列化字符串 */
  function run(payload) {
    return new Promise(function (resolve, reject) {
      var body;
      try {
        if (typeof payload === 'string') body = payload;
        else body = JSON.stringify(buildPayload(payload));
      } catch (e0) { reject(new Error('请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)))); return; }
      var url = String(apiBase()).replace(/\/+$/, '') + '/interrog/guard';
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

  function renderResult(container, raw) {
    clear(container);
    var d = normalizeResult(raw);
    if (!d.ok) {
      container.appendChild(el('div', 'ig-err', '检查失败：' + d.message + (d.code ? ('（' + d.code + '）') : '')));
      return;
    }
    container.appendChild(el('div', 'ig-review',
      '以下为讯问合规辅助提示（规则初筛 + 可选大模型语义检查），不替代法制审核/案件审核，须由办案人员人工复核；法律条文与适用请以现行规定及原始卷宗为准。'));

    /* 总览 */
    var secO = el('div', 'ig-sec');
    var oh = el('div', 'ig-sec-h');
    oh.appendChild(el('b', '', '检查总览'));
    oh.appendChild(el('span', 'ig-badge ' + d.risk_level, '风险等级：' + riskLabel(d.risk_level)));
    oh.appendChild(el('span', 'ig-badge dim', '违规项 ' + d.violations.length));
    oh.appendChild(el('span', 'ig-badge ' + (d.ai_enhanced ? 'low' : 'n'), d.ai_enhanced ? '大模型已增强' : '大模型未增强'));
    secO.appendChild(oh);
    var meta = [];
    if (d.case_id) meta.push('案件：' + d.case_id);
    meta.push('讯问时长：' + formatDuration(d.duration_minutes));
    secO.appendChild(el('div', 'ig-meta', meta.join('；')));
    if (d.summary) secO.appendChild(el('div', 'ig-explain', d.summary));
    container.appendChild(secO);

    /* 大模型总述 */
    var secA = el('div', 'ig-sec');
    var ah = el('div', 'ig-sec-h');
    ah.appendChild(el('b', '', '大模型语义检查'));
    if (d.ai_enhanced) ah.appendChild(el('span', 'ig-badge low', '已增强'));
    else ah.appendChild(el('span', 'ig-badge n', '未增强'));
    secA.appendChild(ah);
    if (d.ai_enhanced) {
      if (d.llm_summary) secA.appendChild(el('div', 'ig-ai-sum', d.llm_summary));
      else secA.appendChild(el('div', 'ig-empty', '模型未给出总述。'));
    } else if (d.ai_error) {
      secA.appendChild(el('div', 'ig-ai-err', '未获得大模型语义检查：' + d.ai_error + '（不伪造大模型结论，以下确定性规则结果仍可用）'));
    } else {
      secA.appendChild(el('div', 'ig-empty', '未启用大模型语义检查，仅显示确定性规则结果。'));
    }
    container.appendChild(secA);

    /* 风险项 */
    var secV = el('div', 'ig-sec');
    secV.appendChild(el('b', 'ig-sec-h', '风险项（' + d.violations.length + ' 项）'));
    if (!d.violations.length) {
      secV.appendChild(el('div', 'ig-empty', '未发现违规项（关键词初筛与已启用的大模型语义检查均未命中；仍须人工复核全文语境）。'));
    }
    for (var i = 0; i < d.violations.length; i++) {
      (function (v) {
        var card = el('div', 'ig-card ' + v.risk);
        var row = el('div', 'ig-row');
        row.appendChild(el('span', 'ig-badge ' + v.risk, riskLabel(v.risk)));
        row.appendChild(el('span', 'ig-badge dim', catLabel(v.category)));
        row.appendChild(el('span', 'ig-badge', srcLabel(v.source)));
        row.appendChild(el('span', 'ig-notes', v.id));
        card.appendChild(row);
        if (v.quote) card.appendChild(el('div', 'ig-quote', '“' + v.quote + '”'));
        if (v.explanation) card.appendChild(el('div', 'ig-meta', '说明：' + v.explanation));
        if (v.basis) card.appendChild(el('div', 'ig-notes', '依据：' + v.basis));
        if (v.suggestion) card.appendChild(el('div', 'ig-meta', '建议：' + v.suggestion));
        secV.appendChild(card);
      })(d.violations[i]);
    }
    container.appendChild(secV);

    /* 检查清单 */
    var secC = el('div', 'ig-sec');
    secC.appendChild(el('b', 'ig-sec-h', '检查清单'));
    if (!d.checklist.length) {
      secC.appendChild(el('div', 'ig-empty', '（无检查清单项）'));
    }
    for (var j = 0; j < d.checklist.length; j++) {
      var c = d.checklist[j];
      var st = checkState(c.ok);
      var line = el('div', 'ig-ck');
      line.appendChild(el('span', 'ig-badge ' + st, CHECK_LABEL[st]));
      line.appendChild(el('span', 'ig-ck-item', c.item || '（未命名项）'));
      line.appendChild(el('span', 'ig-ck-detail', c.detail || ''));
      secC.appendChild(line);
    }
    container.appendChild(secC);

    /* 导出按钮 */
    var erow = el('div', 'ig-row');
    var btnMd = el('button', 'ig-btn mini', '复制 Markdown');
    btnMd.type = 'button';
    btnMd.onclick = function () {
      copyText(toMarkdown(raw)).then(function (ok) {
        btnMd.textContent = ok ? '已复制 Markdown' : '复制失败，请手动选择';
        if (ok) setTimeout(function () { try { btnMd.textContent = '复制 Markdown'; } catch (e0) {} }, 1800);
      });
    };
    var btnExport = el('button', 'ig-btn mini', '导出 .md');
    btnExport.type = 'button';
    btnExport.onclick = function () {
      var ok = downloadText('interrog_guard_' + safeFileName(d.case_id || 'case') + '.md', toMarkdown(raw));
      if (!ok) {
        btnExport.textContent = '导出失败';
        setTimeout(function () { try { btnExport.textContent = '导出 .md'; } catch (e1) {} }, 1800);
      }
    };
    var btnJson = el('button', 'ig-btn mini', '复制 JSON');
    btnJson.type = 'button';
    btnJson.onclick = function () {
      copyText(toJson(raw)).then(function (ok) {
        btnJson.textContent = ok ? '已复制 JSON' : '复制失败，请手动选择';
        if (ok) setTimeout(function () { try { btnJson.textContent = '复制 JSON'; } catch (e2) {} }, 1800);
      });
    };
    erow.appendChild(btnMd);
    erow.appendChild(btnExport);
    erow.appendChild(btnJson);
    container.appendChild(erow);
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.ig-root') : null;
    if (existing && existing.__xzIG) {
      var old = existing.__xzIG;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
      }
      return existing;
    }

    var root = el('div', 'ig-root');
    root.setAttribute('data-case', cid);
    var st = { caseId: cid, root: root, busy: false, disposed: false };

    var head = el('div', 'ig-head');
    head.appendChild(el('b', 'ig-title', '讯问合规实时护航'));
    head.appendChild(el('span', 'ig-sub', '确定性规则（时长/人数/权利告知/未成年人/关键词初筛）+ 可选大模型语义检查；不伪造大模型结论'));
    root.appendChild(head);

    /* 文本域 */
    var ta = el('textarea', 'ig-ta');
    ta.setAttribute('placeholder', '粘贴或输入讯问/询问文本（可包含多段/说话人标记，如“侦查员：……嫌疑人：……”）');
    root.appendChild(ta);

    /* 转写会话 + 时间 */
    var r1 = el('div', 'ig-row');
    r1.appendChild(el('span', 'ig-lbl', '转写会话 ID：'));
    var inTid = el('input', 'ig-in wide');
    inTid.type = 'text';
    inTid.setAttribute('placeholder', '可选：文本为空时读取');
    r1.appendChild(inTid);
    r1.appendChild(el('span', 'ig-lbl', '开始：'));
    var inStart = el('input', 'ig-in time');
    inStart.type = 'text';
    inStart.setAttribute('placeholder', 'YYYY-MM-DD HH:MM');
    r1.appendChild(inStart);
    r1.appendChild(el('span', 'ig-lbl', '结束：'));
    var inEnd = el('input', 'ig-in time');
    inEnd.type = 'text';
    inEnd.setAttribute('placeholder', 'YYYY-MM-DD HH:MM');
    r1.appendChild(inEnd);
    root.appendChild(r1);

    /* 人数 + 复选框 */
    var r2 = el('div', 'ig-row');
    r2.appendChild(el('span', 'ig-lbl', '侦查人员：'));
    var inInt = el('input', 'ig-in short');
    inInt.type = 'number';
    inInt.min = '0';
    inInt.value = '2';
    r2.appendChild(inInt);
    r2.appendChild(el('span', 'ig-lbl', '记录人员：'));
    var inRec = el('input', 'ig-in short');
    inRec.type = 'number';
    inRec.min = '0';
    inRec.value = '1';
    r2.appendChild(inRec);

    function makeChip(label, checked, onChange) {
      var chip = el('label', 'ig-chip' + (checked ? ' on' : ''));
      var cb = document.createElement('input');
      cb.type = 'checkbox';
      cb.checked = !!checked;
      cb.onchange = function () {
        chip.className = cb.checked ? 'ig-chip on' : 'ig-chip';
        if (onChange) onChange(cb.checked);
      };
      chip.appendChild(cb);
      chip.appendChild(el('span', '', label));
      chip.__cb = cb;
      return chip;
    }
    var chipRights = makeChip('权利已告知', true);
    var chipMinor = makeChip('未成年人', false);
    var chipDetained = makeChip('在押', false);
    var chipAi = makeChip('大模型语义检查', true);
    r2.appendChild(chipRights);
    r2.appendChild(chipMinor);
    r2.appendChild(chipDetained);
    r2.appendChild(chipAi);
    root.appendChild(r2);

    /* 操作按钮 */
    var r3 = el('div', 'ig-row');
    var btnRun = el('button', 'ig-btn primary', '开始检查');
    btnRun.type = 'button';
    var btnClear = el('button', 'ig-btn', '清空');
    btnClear.type = 'button';
    r3.appendChild(btnRun);
    r3.appendChild(btnClear);
    root.appendChild(r3);

    var status = el('div', 'ig-status');
    root.appendChild(status);
    root.appendChild(el('div', 'ig-hint',
      '只读计算（不写库、不写文件）；关键词规则为初筛可能漏报/误报；大模型未配置或失败时如实提示并仅返回规则结果；结果须人工复核，不替代法制审核。'));

    var result = el('div', 'ig-results');
    root.appendChild(result);

    function collect() {
      return {
        caseId: st.caseId,
        text: ta.value,
        transcript_id: inTid.value,
        start_at: inStart.value,
        end_at: inEnd.value,
        interrogators: trim(inInt.value) === '' ? null : inInt.value,
        recorders: trim(inRec.value) === '' ? null : inRec.value,
        rights_notified: chipRights.__cb.checked,
        minor: chipMinor.__cb.checked,
        is_detained: chipDetained.__cb.checked,
        use_ai: chipAi.__cb.checked
      };
    }

    function doRun() {
      if (st.busy) return;
      var o = collect();
      var payload = buildPayload(o);
      st.busy = true;
      btnRun.disabled = true;
      btnRun.textContent = '检查中…';
      status.className = 'ig-status';
      status.textContent = chipAi.__cb.checked
        ? '正在执行确定性规则检查并调用大模型语义检查，请稍候…（可能需要数十秒）'
        : '正在执行确定性规则检查…';
      run(payload).then(function (d) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '开始检查';
        renderResult(result, d);
        if (d && d.ok !== false) {
          status.className = 'ig-status ok';
          status.textContent = '检查完成：风险等级 ' + riskLabel(d.risk_level) + '，违规项 ' +
            (d.violations && d.violations.length != null ? d.violations.length : 0) + ' 项' +
            (d.ai_enhanced ? '；大模型语义检查已增强' : '；大模型语义检查未增强') + '（须人工复核）。';
        } else {
          status.className = 'ig-status err';
          status.textContent = '检查失败：' + String((d && (d.message || d.error)) || '后端返回 ok=false');
        }
      }).catch(function (err) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '开始检查';
        status.className = 'ig-status err';
        status.textContent = '检查失败：' + (err && err.message ? err.message : String(err));
        clear(result);
        result.appendChild(el('div', 'ig-err', '后端不可用或返回异常：' + (err && err.message ? err.message : String(err))));
      });
    }

    btnRun.onclick = doRun;
    btnClear.onclick = function () {
      if (st.busy) return;
      ta.value = '';
      inTid.value = '';
      inStart.value = '';
      inEnd.value = '';
      inInt.value = '2';
      inRec.value = '1';
      chipRights.__cb.checked = true; chipRights.className = 'ig-chip on';
      chipMinor.__cb.checked = false; chipMinor.className = 'ig-chip';
      chipDetained.__cb.checked = false; chipDetained.className = 'ig-chip';
      chipAi.__cb.checked = true; chipAi.className = 'ig-chip on';
      clear(result);
      status.className = 'ig-status';
      status.textContent = '';
    };

    root.__xzIG = st;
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
      normalizeResult: normalizeResult,
      buildPayload: buildPayload,
      toMarkdown: toMarkdown,
      toJson: toJson,
      formatDuration: formatDuration,
      riskLabel: riskLabel,
      catLabel: catLabel,
      srcLabel: srcLabel,
      checkState: checkState,
      intOrNull: intOrNull,
      safeFileName: safeFileName,
      RISK_LABEL: RISK_LABEL,
      CAT_LABEL: CAT_LABEL
    }
  };
  G.XzInterroGuard = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
