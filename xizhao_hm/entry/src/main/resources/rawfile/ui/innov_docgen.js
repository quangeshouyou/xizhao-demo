/* innov_docgen.js - 犀照「大模型文书草稿生成」前端面板（ES5 / IIFE / 无外部依赖）
 * 挂载：案件详情 → window.XzDocGen.attachCaseDetail(box, caseId)
 * 建议后端接口：POST /docgen/draft（基址 window.__xzApiBase || 'http://127.0.0.1:8766'）
 * 说明：草稿由已配置大模型生成（需先在后端配置大模型）；本面板不读取数据库、不访问文件。
 *       所有生成内容均为 AI 草稿，须由办案人员核实事实并签名/盖章后才具效力。
 * 输入：文书类型（询问笔录/讯问笔录/案件小结/工作情况汇报/受案登记表/呈请报告/自定义）、
 *       标题（可选）、素材/事实/证言/线索文本（多行）、可选案件背景（粘贴文本或 JSON 对象）。
 * 输出：标题/类型、结构化要素、需补充/核对处（placeholders）、合规提醒（reminders）、
 *       醒目的免责声明（disclaimer）、逐行安全渲染的 Markdown 草稿正文；
 *       支持复制 Markdown 与导出 .md（纯前端生成）。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）。
 */
(function () {
  'use strict';
  if (window.XzDocGen && window.XzDocGen.attachCaseDetail) return;

  var STYLE_ID = 'xzDocGenStyle';
  var injected = false;
  var DOC_TYPES = ['询问笔录', '讯问笔录', '案件小结', '工作情况汇报', '受案登记表', '呈请报告', '自定义'];
  var DISCLAIMER_DEFAULT = '本文件为 AI 草稿，须由办案人员核实事实并签名/盖章后才具效力';

  function injectStyle() {
    if (injected) return;
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.dg-root{margin:6px 0 4px;border:1px solid rgba(139,92,246,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(249,247,255,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.dg-root *{box-sizing:border-box}',
      '.dg-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.dg-title{font-size:14px;font-weight:700}',
      '.dg-sub{font-size:10.5px;color:#7a879f}',
      '.dg-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.dg-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.dg-sec-h b{font-size:12.5px}',
      '.dg-field{display:flex;flex-direction:column;gap:3px;min-width:0}',
      '.dg-label{font-size:11px;font-weight:600;color:#44506a}',
      '.dg-input,.dg-select{width:100%;min-height:30px;resize:vertical;border:1px solid rgba(23,38,74,.14);border-radius:9px;padding:6px 9px;font-size:12px;font-family:inherit;color:#1b2436;background:#fff;outline:none}',
      '.dg-input:focus,.dg-select:focus{border-color:rgba(139,92,246,.7);box-shadow:0 0 0 2px rgba(139,92,246,.12)}',
      '.dg-row{display:flex;gap:8px;flex-wrap:wrap}',
      '.dg-row>.dg-field{flex:1;min-width:180px}',
      '.dg-actions{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.dg-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.dg-btn:hover{border-color:rgba(139,92,246,.6);color:#5b21b6;background:rgba(139,92,246,.06)}',
      '.dg-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.dg-btn.primary{background:linear-gradient(120deg,#7c3aed,#8b5cf6);border-color:transparent;color:#fff;font-weight:700}',
      '.dg-btn.mini{height:24px;font-size:10.5px;padding:0 8px;border-radius:6px}',
      '.dg-status{font-size:11px;color:#4a5670;white-space:pre-wrap}',
      '.dg-status.err{color:#a32857}.dg-status.ok{color:#1e7d4f}',
      '.dg-hint{font-size:10px;color:#7a879f;line-height:1.5;word-break:break-word}',
      '.dg-review{font-size:11.5px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:9px;padding:6px 10px;word-break:break-word}',
      '.dg-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.dg-loading{color:#5b21b6}',
      '.dg-errbox{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:9px;padding:7px 10px;word-break:break-word}',
      '.dg-dochead{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.dg-doctitle{font-size:13px;font-weight:700;word-break:break-word}',
      '.dg-badge{font-size:10px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(139,92,246,.35);background:rgba(139,92,246,.08);color:#5b21b6}',
      '.dg-list{margin:0;padding-left:18px;display:flex;flex-direction:column;gap:3px;font-size:11.5px}',
      '.dg-list li{word-break:break-word}',
      '.dg-chips{display:flex;gap:4px;flex-wrap:wrap}',
      '.dg-chip{font-size:10px;padding:0 6px;border-radius:6px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.04);color:#44506a;max-width:100%;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}',
      '.dg-md{border:1px solid rgba(23,38,74,.08);border-left:3px solid #8b5cf6;border-radius:9px;background:#fcfcff;padding:8px 10px;display:flex;flex-direction:column;gap:1px;max-height:420px;overflow:auto}',
      '.dg-md-line{font-family:Consolas,Menlo,"Microsoft YaHei",monospace;font-size:11.5px;line-height:1.65;white-space:pre-wrap;word-break:break-word;color:#1b2436;min-height:1.65em}',
      '.dg-md-line.h{font-weight:700;color:#3b2a6b}',
      '.dg-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '@media(max-width:760px){.dg-root{padding:10px}}'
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
  function apiBase() { return window.__xzApiBase || 'http://127.0.0.1:8766'; }
  function trimStr(s) { return String(s == null ? '' : s).replace(/^\s+|\s+$/g, ''); }
  function isPlainObject(o) { return !!o && typeof o === 'object' && !Array.isArray(o); }

  /* 解析文书类型：下拉为“自定义”时必须填写自定义类型 */
  function resolveDocType(docType, customType) {
    var dt = trimStr(docType);
    if (!dt) return { error: '请选择文书类型。' };
    if (dt === '自定义' || dt === '其他' || dt === '其他(自定义)') {
      var ct = trimStr(customType);
      if (!ct) return { error: '已选择“自定义”，请填写自定义文书类型。' };
      return { doc_type: clip(ct, 60) };
    }
    return { doc_type: dt };
  }

  /* 组装请求体：doc_type 必填；material/case_context/title 至少提供一项 */
  function buildPayload(caseId, fields) {
    fields = fields || {};
    var rdt = resolveDocType(fields.docType, fields.customType);
    if (rdt.error) return { error: rdt.error };
    var payload = { doc_type: rdt.doc_type };
    if (caseId) payload.case_id = String(caseId);
    var title = trimStr(fields.title);
    if (title) payload.title = title;
    var material = trimStr(fields.material);
    var raw = trimStr(fields.contextRaw);
    if (material) payload.material = material;
    var ctxSet = false;
    if (raw) {
      if (raw.charAt(0) === '{') {
        var ctx = null;
        try { ctx = JSON.parse(raw); } catch (e) {
          return { error: '案件背景看起来是 JSON，但解析失败：' + (e && e.message ? e.message : String(e)) };
        }
        if (!isPlainObject(ctx)) return { error: '案件背景 JSON 必须是对象（{...}）。' };
        var hasKey = false;
        for (var k in ctx) { if (Object.prototype.hasOwnProperty.call(ctx, k)) { hasKey = true; break; } }
        if (hasKey) { payload.case_context = ctx; ctxSet = true; }
      } else {
        payload.case_context = { summary: raw };
        ctxSet = true;
      }
    }
    if (!material && !ctxSet && !title) {
      return { error: '请填写素材/事实（或粘贴案件背景/填写标题），以便生成草稿。' };
    }
    return { payload: payload };
  }

  /* 根据规范化后的返回数据生成 Markdown 文本（用于复制/导出） */
  function buildMarkdown(data) {
    data = data || {};
    var lines = [];
    lines.push('# ' + (data.title ? String(data.title) : '文书草稿'));
    lines.push('');
    lines.push('- 文书类型：' + (data.doc_type ? String(data.doc_type) : '（未知）'));
    lines.push('- 生成方式：大模型辅助草稿（须人工核对）');
    lines.push('');
    lines.push('> ' + (data.disclaimer ? String(data.disclaimer) : DISCLAIMER_DEFAULT));
    lines.push('');
    var ph = Array.isArray(data.placeholders) ? data.placeholders : [];
    if (ph.length) {
      lines.push('## 需补充 / 核对处');
      for (var i = 0; i < ph.length; i++) lines.push('- ' + String(ph[i]));
      lines.push('');
    }
    var rm = Array.isArray(data.reminders) ? data.reminders : [];
    if (rm.length) {
      lines.push('## 合规 / 填写提醒');
      for (var j = 0; j < rm.length; j++) lines.push('- ' + String(rm[j]));
      lines.push('');
    }
    lines.push('## 草稿正文');
    lines.push('');
    lines.push(data.content_markdown ? String(data.content_markdown) : '（无正文）');
    lines.push('');
    lines.push('---');
    lines.push('');
    lines.push('> 本文件为 AI 草稿，须由办案人员核实事实并签名/盖章后才具效力；未提供的信息以（待补充）标注，请勿直接作为正式文书使用。');
    lines.push('');
    return lines.join('\n');
  }

  function explainError(res) {
    res = res || {};
    var msg = String(res.message || res.error || '未知错误');
    if (res.notFound) {
      return '接口 /docgen/draft 不可用（HTTP ' + (res.status || 404) + '）：后端可能尚未包含「文书草稿生成」模块或未重启。';
    }
    var code = (res.data && res.data.code) ? String(res.data.code) : '';
    return code ? ('[' + code + '] ' + msg) : msg;
  }

  /* 调用后端 POST /docgen/draft；返回 { ok:true, data } 或 { ok:false, message, status, notFound, data } */
  function callDraft(payload) {
    var resp;
    return fetch(apiBase() + '/docgen/draft', {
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

  function generate(payload) { return callDraft(payload || {}); }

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

  function safeFileName(caseId, docType) {
    var s = String(caseId || 'case').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'case';
    if (s.length > 40) s = s.slice(0, 40);
    var dt = String(docType || '文书').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (dt.length > 24) dt = dt.slice(0, 24);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '文书草稿_' + dt + '_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) + '_' + pad(d.getHours()) + pad(d.getMinutes()) + '.md';
  }

  /* ================= 结果渲染 ================= */

  function renderList(box, title, items, emptyText, cls) {
    var sec = el('div', 'dg-sec');
    var h = el('div', 'dg-sec-h');
    h.appendChild(el('b', '', title));
    sec.appendChild(h);
    var arr = Array.isArray(items) ? items : [];
    if (!arr.length) {
      sec.appendChild(el('div', 'dg-empty', emptyText || '无。'));
    } else {
      var ul = el('ul', cls || 'dg-list');
      for (var i = 0; i < arr.length; i++) ul.appendChild(el('li', '', arr[i]));
      sec.appendChild(ul);
    }
    box.appendChild(sec);
    return sec;
  }

  /* 逐行安全渲染 Markdown：每行作为独立 div 的 textContent，绝不使用 innerHTML */
  function renderMarkdownLines(container, mdText) {
    var lines = String(mdText == null ? '' : mdText).split(/\r\n|\r|\n/);
    if (!lines.length) lines = [''];
    for (var i = 0; i < lines.length; i++) {
      var line = lines[i];
      var cls = 'dg-md-line';
      var t = trimStr(line);
      if (t.charAt(0) === '#') cls += ' h';
      container.appendChild(el('div', cls, line === '' ? ' ' : line));
    }
  }

  function renderFields(box, fields) {
    if (!isPlainObject(fields)) return;
    var keys = [];
    for (var k in fields) { if (Object.prototype.hasOwnProperty.call(fields, k)) keys.push(k); }
    if (!keys.length) return;
    var sec = el('div', 'dg-sec');
    var h = el('div', 'dg-sec-h');
    h.appendChild(el('b', '', '结构化要素（fields）'));
    sec.appendChild(h);
    var chips = el('div', 'dg-chips');
    for (var i = 0; i < keys.length && i < 40; i++) {
      var v = fields[keys[i]];
      var sv = Object.prototype.toString.call(v) === '[object Array]' ? v.join(' / ') : (v == null ? '' : String(v));
      if (sv === '') sv = '（待补充）';
      var chip = el('span', 'dg-chip', keys[i] + '=' + clip(sv, 60));
      chip.title = keys[i] + '=' + sv;
      chips.appendChild(chip);
    }
    sec.appendChild(chips);
    box.appendChild(sec);
  }

  function renderResults(box, data, caseId) {
    clear(box);
    var d = isPlainObject(data) ? data : {};

    /* 醒目的免责声明 / 需人工核对提示 */
    box.appendChild(el('div', 'dg-review',
      (d.disclaimer ? String(d.disclaimer) : DISCLAIMER_DEFAULT) +
      '（本面板内容由大模型辅助生成，仅作草稿参考，须人工逐项核对事实、签名与程序手续。）'));

    /* 标题 / 类型 */
    var secHead = el('div', 'dg-sec');
    var dh = el('div', 'dg-dochead');
    dh.appendChild(el('span', 'dg-doctitle', (d.title && String(d.title)) ? String(d.title) : '（无标题）'));
    dh.appendChild(el('span', 'dg-badge', (d.doc_type && String(d.doc_type)) ? String(d.doc_type) : '文书'));
    secHead.appendChild(dh);
    secHead.appendChild(el('div', 'dg-hint', 'tool=' + String(d.tool || 'docgen_draft') + ' · requires_human_review=' + String(d.requires_human_review === true)));
    box.appendChild(secHead);

    renderFields(box, d.fields);
    renderList(box, '需补充 / 核对处（placeholders）', d.placeholders, '模型未列出占位项，请自行核对正文中的（待补充）处。');
    renderList(box, '合规 / 填写提醒（reminders）', d.reminders, '无。');

    /* 草稿正文：逐行安全渲染 */
    var secMd = el('div', 'dg-sec');
    var hm = el('div', 'dg-sec-h');
    hm.appendChild(el('b', '', '草稿正文（Markdown，纯文本安全渲染）'));
    secMd.appendChild(hm);
    var mdBox = el('div', 'dg-md');
    if (d.content_markdown && String(d.content_markdown)) {
      renderMarkdownLines(mdBox, d.content_markdown);
    } else {
      mdBox.appendChild(el('div', 'dg-empty', '（无正文）'));
    }
    secMd.appendChild(mdBox);
    box.appendChild(secMd);

    /* 复制 Markdown / 导出 .md */
    var md = buildMarkdown(d);
    var tools = el('div', 'dg-tools');
    var btnCopy = el('button', 'dg-btn mini', '复制 Markdown');
    btnCopy.type = 'button';
    var btnExport = el('button', 'dg-btn mini', '导出 .md');
    btnExport.type = 'button';
    var tip = el('span', 'dg-hint', '');
    btnCopy.onclick = function () {
      copyText(md, function (ok) {
        tip.textContent = ok ? '已复制 Markdown 到剪贴板。' : '复制失败：当前环境不支持剪贴板，请使用「导出 .md」。';
      });
    };
    btnExport.onclick = function () {
      var ok = exportMd(safeFileName(caseId, d.doc_type), md);
      tip.textContent = ok ? '已开始导出 .md 文件。' : '导出失败：当前环境不支持文件下载。';
    };
    tools.appendChild(btnCopy);
    tools.appendChild(btnExport);
    tools.appendChild(tip);
    box.appendChild(tools);
    return md;
  }

  /* ================= 面板挂载 ================= */

  function attachCaseDetail(box, caseId) {
    if (!box) return null;
    injectStyle();
    var cid = caseId ? String(caseId) : '';

    /* 幂等：已挂载则复用；切换案件时更新 caseId 并清空旧结果 */
    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.dg-root') : null;
    if (existing && existing.__xzDocGen) {
      var old = existing.__xzDocGen;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        old.resetForCase();
      }
      return existing;
    }

    var root = el('div', 'dg-root');
    root.setAttribute('data-case', cid);
    var st = { disposed: false, caseId: cid, busy: false, data: null, markdown: '' };

    /* 头部 */
    var head = el('div', 'dg-head');
    head.appendChild(el('b', 'dg-title', '文书草稿生成（大模型 · 须人工核对）'));
    head.appendChild(el('span', 'dg-sub', '依据案件背景与素材，由已配置大模型生成规范文书草稿；仅作辅助，须人工核实事实并签名/盖章'));
    root.appendChild(head);

    /* 输入区 */
    var secIn = el('div', 'dg-sec');
    var hIn = el('div', 'dg-sec-h');
    hIn.appendChild(el('b', '', '草稿输入'));
    secIn.appendChild(hIn);

    var row1 = el('div', 'dg-row');
    var fType = el('div', 'dg-field');
    fType.appendChild(el('div', 'dg-label', '文书类型'));
    var typeSel = document.createElement('select');
    typeSel.className = 'dg-select';
    for (var ti = 0; ti < DOC_TYPES.length; ti++) {
      var opt = document.createElement('option');
      opt.value = DOC_TYPES[ti];
      opt.textContent = DOC_TYPES[ti];
      typeSel.appendChild(opt);
    }
    fType.appendChild(typeSel);
    row1.appendChild(fType);

    var fCustom = el('div', 'dg-field');
    fCustom.appendChild(el('div', 'dg-label', '自定义文书类型（选择“自定义”时填写）'));
    var customInput = document.createElement('input');
    customInput.type = 'text';
    customInput.className = 'dg-input';
    customInput.placeholder = '例如：呈请拘留报告书、案件情况说明';
    fCustom.appendChild(customInput);
    row1.appendChild(fCustom);
    secIn.appendChild(row1);

    var fTitle = el('div', 'dg-field');
    fTitle.appendChild(el('div', 'dg-label', '文书标题（可选，留空由大模型拟定）'));
    var titleInput = document.createElement('input');
    titleInput.type = 'text';
    titleInput.className = 'dg-input';
    titleInput.placeholder = '例如：询问笔录 / 关于××案的案件小结';
    fTitle.appendChild(titleInput);
    secIn.appendChild(fTitle);

    var fMat = el('div', 'dg-field');
    fMat.appendChild(el('div', 'dg-label', '素材 / 事实 / 证言 / 线索（可多行）'));
    var matArea = document.createElement('textarea');
    matArea.className = 'dg-input';
    matArea.rows = 5;
    matArea.spellcheck = false;
    matArea.placeholder = '可粘贴案情事实、证言摘要、时间线、物证清单、线索等素材；例如：\n据报案人陈述，某仓库门锁被撬，存放的冷冻设备丢失；证人李某称当晚在东门看到一名陌生男子。\n未提供的日期、人名、证据编号等请留待补充，大模型不会编造。';
    fMat.appendChild(matArea);
    fMat.appendChild(el('div', 'dg-hint', '只填写已知素材；未提供的信息会以（待补充）标注并列入 placeholders，须人工补全核对。'));
    secIn.appendChild(fMat);

    var fCtx = el('div', 'dg-field');
    fCtx.appendChild(el('div', 'dg-label', '案件背景（可选，可粘贴；将自动携带当前案件 case_id）'));
    var ctxArea = document.createElement('textarea');
    ctxArea.className = 'dg-input';
    ctxArea.rows = 3;
    ctxArea.spellcheck = false;
    ctxArea.placeholder = '可直接粘贴案件背景/摘要；若为 JSON 对象（{"case_no":"...","title":"...","summary":"...","facts":[...],"evidence":[...],"persons":[...],"clues":[...],"conflicts":[...]}）将作为 case_context 提交，否则作为 case_context.summary 提交。';
    fCtx.appendChild(ctxArea);
    secIn.appendChild(fCtx);

    var actions = el('div', 'dg-actions');
    var btnRun = el('button', 'dg-btn primary', '生成草稿');
    btnRun.type = 'button';
    var btnClear = el('button', 'dg-btn', '清空');
    btnClear.type = 'button';
    actions.appendChild(btnRun);
    actions.appendChild(btnClear);
    secIn.appendChild(actions);

    var statusLine = el('div', 'dg-status', '就绪：选择文书类型并填写素材后点击「生成草稿」。');
    secIn.appendChild(statusLine);
    secIn.appendChild(el('div', 'dg-hint', '护栏：不得编造事实、日期、人名、证据编号、签名、印章；不得生成有罪推定、量刑建议、鉴定结论或承诺性表述；询问/讯问类草稿仅提纲式辅助，应依法告知权利义务、如实记录，严禁刑讯逼供/诱供/威胁/欺骗，同步录音录像等按当地规范执行（待核实）；生成结果须人工核对签字。'));
    root.appendChild(secIn);

    /* 结果区 */
    var resultsBox = el('div', 'dg-results');
    resultsBox.appendChild(el('div', 'dg-empty', '尚未生成。'));
    root.appendChild(resultsBox);

    function setStatus(m, c) { statusLine.textContent = m || ''; statusLine.className = 'dg-status' + (c ? ' ' + c : ''); }

    function resetForCase() {
      st.busy = false;
      st.data = null;
      st.markdown = '';
      btnRun.disabled = false;
      btnRun.textContent = '生成草稿';
      typeSel.value = DOC_TYPES[0];
      customInput.value = '';
      titleInput.value = '';
      matArea.value = '';
      ctxArea.value = '';
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'dg-empty', '已切换案件，请填写素材后点击「生成草稿」。'));
      setStatus('已切换案件（' + clip(st.caseId, 24) + '），就绪。', '');
    }
    st.resetForCase = resetForCase;

    function runGenerate() {
      if (st.busy || st.disposed) return;
      var built = buildPayload(st.caseId, {
        docType: typeSel.value,
        customType: customInput.value,
        title: titleInput.value,
        material: matArea.value,
        contextRaw: ctxArea.value
      });
      if (built.error) {
        clear(resultsBox);
        resultsBox.appendChild(el('div', 'dg-errbox', built.error));
        setStatus(built.error, 'err');
        try { if (matArea.focus) matArea.focus(); } catch (e1) {}
        return;
      }
      var reqCase = String(st.caseId);
      st.busy = true;
      btnRun.disabled = true;
      btnRun.textContent = '生成中…';
      setStatus('正在调用大模型生成文书草稿（可能需要十余秒）…', '');
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'dg-empty dg-loading', '正在调用 /docgen/draft …'));

      callDraft(built.payload).then(function (res) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '生成草稿';
        if (String(st.caseId) !== reqCase) return; /* 请求期间切换案件：丢弃旧响应 */
        if (!res || !res.ok) {
          st.data = null;
          st.markdown = '';
          clear(resultsBox);
          var msg = explainError(res);
          resultsBox.appendChild(el('div', 'dg-errbox', '生成失败：' + msg));
          setStatus('生成失败：' + msg, 'err');
          return;
        }
        var data = (res.data && typeof res.data === 'object') ? res.data : {};
        st.data = data;
        st.markdown = renderResults(resultsBox, data, st.caseId);
        var np = Array.isArray(data.placeholders) ? data.placeholders.length : 0;
        var nr = Array.isArray(data.reminders) ? data.reminders.length : 0;
        setStatus('生成完成：' + np + ' 项待补充/核对，' + nr + ' 条合规提醒。请人工核对事实并签名/盖章后使用。', 'ok');
      });
    }

    btnRun.onclick = runGenerate;
    btnClear.onclick = function () {
      if (st.busy) return;
      typeSel.value = DOC_TYPES[0];
      customInput.value = '';
      titleInput.value = '';
      matArea.value = '';
      ctxArea.value = '';
      st.data = null;
      st.markdown = '';
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'dg-empty', '已清空，请填写素材后重新生成。'));
      setStatus('已清空输入。', '');
    };

    root.__xzDocGen = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') xregisterDetailCleanup(function () { st.disposed = true; });
    return root;
  }

  window.XzDocGen = {
    attachCaseDetail: attachCaseDetail,
    generate: generate,
    state: function () { return { stylesInjected: injected }; },
    /* 纯逻辑（供 Node 自测与其它脚本复用） */
    _core: {
      DOC_TYPES: DOC_TYPES,
      resolveDocType: resolveDocType,
      buildPayload: buildPayload,
      buildMarkdown: buildMarkdown,
      explainError: explainError,
      safeFileName: safeFileName
    }
  };
  if (typeof module !== 'undefined' && module.exports) module.exports = window.XzDocGen;
})();
