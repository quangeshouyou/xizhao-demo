/* innov_fileroute.js - 犀照「证据文件智能分拣与规范命名」前端面板（ES5 / IIFE / 无外部依赖）
 * 挂载：案件详情 → window.XzFileRoute.attachCaseDetail(box, caseId)
 * 建议后端接口：POST /files/route（基址 window.__xzApiBase || 'http://127.0.0.1:8766'）
 * 说明：分拣建议由已配置大模型生成（需先在后端配置大模型）；本面板不读取数据库、不访问文件内容，
 *       「选择本地文件」只读取浏览器给定的文件名/大小/类型填入清单，不上传内容。
 *       所有结果均为建议，需人工确认，不自动修改任何磁盘文件。
 * 输入：案件标识（可选）、归档偏好（可选）、文件清单多行文本
 *       （每行：文件名 | 描述/OCR摘要或空 | 标签（逗号分隔）或空）。
 * 输出：分类统计徽章、逐文件建议卡片（原文件名 → 分类徽章、可编辑建议文件名、证据类型、标签、置信度、理由）、
 *       未匹配提示、整体说明；支持复制改名计划 JSON / CSV 与导出 .csv / .md（纯前端生成）。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）。
 */
(function () {
  'use strict';
  if (window.XzFileRoute && window.XzFileRoute.attachCaseDetail) return;

  var STYLE_ID = 'xzFileRouteStyle';
  var injected = false;
  var MAX_FILES = 80;
  var CATEGORIES = ['现场照片', '现场音视频', '监控视频', '笔录文书', '鉴定检验材料',
    '书证票证', '财物清单', '电子数据', '痕迹物证', '其他'];
  var REVIEW_TIP = '需人工确认，不自动修改文件：以下均为大模型建议，归档分类与改名请人工核对后手动执行。';

  function injectStyle() {
    if (injected) return;
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.fr-root{margin:6px 0 4px;border:1px solid rgba(14,116,144,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(244,251,253,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.fr-root *{box-sizing:border-box}',
      '.fr-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.fr-title{font-size:14px;font-weight:700}',
      '.fr-sub{font-size:10.5px;color:#7a879f}',
      '.fr-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.fr-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.fr-sec-h b{font-size:12.5px}',
      '.fr-field{display:flex;flex-direction:column;gap:3px;min-width:0}',
      '.fr-label{font-size:11px;font-weight:600;color:#44506a}',
      '.fr-input{width:100%;min-height:30px;resize:vertical;border:1px solid rgba(23,38,74,.14);border-radius:9px;padding:6px 9px;font-size:12px;font-family:inherit;color:#1b2436;background:#fff;outline:none}',
      '.fr-input:focus{border-color:rgba(14,116,144,.7);box-shadow:0 0 0 2px rgba(14,116,144,.12)}',
      '.fr-row{display:flex;gap:8px;flex-wrap:wrap}',
      '.fr-row>.fr-field{flex:1;min-width:180px}',
      '.fr-actions{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.fr-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.fr-btn:hover{border-color:rgba(14,116,144,.6);color:#0e7490;background:rgba(14,116,144,.06)}',
      '.fr-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.fr-btn.primary{background:linear-gradient(120deg,#0e7490,#0891b2);border-color:transparent;color:#fff;font-weight:700}',
      '.fr-btn.mini{height:24px;font-size:10.5px;padding:0 8px;border-radius:6px}',
      '.fr-status{font-size:11px;color:#4a5670;white-space:pre-wrap}',
      '.fr-status.err{color:#a32857}.fr-status.ok{color:#1e7d4f}',
      '.fr-hint{font-size:10px;color:#7a879f;line-height:1.5;word-break:break-word}',
      '.fr-review{font-size:11.5px;font-weight:700;color:#8a6415;background:rgba(255,196,102,.18);border:1px solid rgba(255,196,102,.5);border-radius:9px;padding:6px 10px;word-break:break-word}',
      '.fr-warn{font-size:11px;color:#8a6415;background:rgba(255,196,102,.12);border:1px solid rgba(255,196,102,.4);border-radius:9px;padding:5px 9px;word-break:break-word}',
      '.fr-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.fr-loading{color:#0e7490}',
      '.fr-errbox{font-size:11.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:9px;padding:7px 10px;word-break:break-word}',
      '.fr-stats{display:flex;gap:5px;flex-wrap:wrap}',
      '.fr-stat{font-size:10.5px;font-weight:700;padding:2px 8px;border-radius:8px;border:1px solid rgba(14,116,144,.3);background:rgba(14,116,144,.07);color:#0e7490}',
      '.fr-cards{display:flex;flex-direction:column;gap:7px}',
      '.fr-card{border:1px solid rgba(23,38,74,.1);border-left:3px solid #0891b2;border-radius:9px;background:#fff;padding:7px 9px;display:flex;flex-direction:column;gap:5px}',
      '.fr-card.miss{border-left-color:#d97706;background:rgba(255,196,102,.06)}',
      '.fr-card-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.fr-orig{font-size:12px;font-weight:700;word-break:break-all}',
      '.fr-arrow{color:#7a879f}',
      '.fr-cat{font-size:10px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(14,116,144,.35);background:rgba(14,116,144,.08);color:#0e7490;white-space:nowrap}',
      '.fr-conf{font-size:10px;font-weight:700;padding:1px 6px;border-radius:6px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.04);color:#44506a}',
      '.fr-conf.low{color:#a32857;border-color:rgba(255,93,162,.4);background:rgba(255,93,162,.07)}',
      '.fr-name-row{display:flex;gap:6px;align-items:center;flex-wrap:wrap}',
      '.fr-name-row .fr-input{flex:1;min-width:200px}',
      '.fr-meta{display:flex;gap:5px;flex-wrap:wrap;align-items:center}',
      '.fr-type{font-size:10px;padding:0 6px;border-radius:6px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.04);color:#44506a}',
      '.fr-chip{font-size:10px;padding:0 6px;border-radius:6px;border:1px solid rgba(14,116,144,.25);background:rgba(14,116,144,.05);color:#0e7490;max-width:100%;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}',
      '.fr-reason{font-size:11px;color:#4a5670;word-break:break-word}',
      '.fr-fix{font-size:10.5px;color:#a32857;word-break:break-word}',
      '.fr-tools{display:flex;gap:6px;flex-wrap:wrap;align-items:center}',
      '.fr-list{margin:0;padding-left:18px;display:flex;flex-direction:column;gap:2px;font-size:11px}',
      '.fr-list li{word-break:break-word}',
      '@media(max-width:760px){.fr-root{padding:10px}}'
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

  /* ================= 纯逻辑（可 Node 自测） ================= */

  /* 拆分标签串：支持中英文逗号/分号分隔，去空去重，最多 6 个 */
  function splitTags(s) {
    var parts = String(s == null ? '' : s).split(/[,，;；]/);
    var out = [];
    for (var i = 0; i < parts.length; i++) {
      var t = trimStr(parts[i]);
      if (!t) continue;
      if (t.length > 24) t = t.slice(0, 24);
      var dup = false;
      for (var k = 0; k < out.length; k++) { if (out[k] === t) { dup = true; break; } }
      if (dup) continue;
      if (out.length >= 6) break;
      out.push(t);
    }
    return out;
  }

  /* 解析文件清单多行文本：每行 “文件名 | 描述/OCR摘要或空 | 标签（逗号）或空”
   * 返回 { files:[{name,text?,tags?}], issues:[...], total, truncated } */
  function parseFileLines(text) {
    var raw = String(text == null ? '' : text).split(/\r\n|\r|\n/);
    var files = [];
    var issues = [];
    var total = 0;
    for (var i = 0; i < raw.length; i++) {
      var line = trimStr(raw[i]);
      if (!line) continue;
      var p1 = line.indexOf('|');
      var name;
      var rest;
      if (p1 < 0) { name = line; rest = ''; }
      else { name = trimStr(line.slice(0, p1)); rest = line.slice(p1 + 1); }
      if (!name) {
        issues.push('第 ' + (i + 1) + ' 行缺少文件名，已跳过');
        continue;
      }
      total++;
      if (files.length >= MAX_FILES) continue;
      var p2 = rest.indexOf('|');
      var desc;
      var tagStr;
      if (p2 < 0) { desc = trimStr(rest); tagStr = ''; }
      else { desc = trimStr(rest.slice(0, p2)); tagStr = rest.slice(p2 + 1); }
      var item = { name: name };
      if (desc) item.text = desc;
      var tags = splitTags(tagStr);
      if (tags.length) item.tags = tags;
      files.push(item);
    }
    var truncated = total > MAX_FILES ? total - MAX_FILES : 0;
    if (truncated > 0) {
      issues.push('清单共 ' + total + ' 行，超过上限 ' + MAX_FILES + ' 条，已截取前 ' + MAX_FILES + ' 条');
    }
    return { files: files, issues: issues, total: total, truncated: truncated };
  }

  /* 组装请求体：files 必填（至少一行）；case_no/policy 可选 */
  function buildPayload(caseId, fields) {
    fields = fields || {};
    var parsed = parseFileLines(fields.filesText);
    if (!parsed.files.length) {
      return { error: '请填写文件清单：每行至少包含“文件名”（格式：文件名 | 描述/OCR摘要或空 | 标签（逗号）或空）。', parse: parsed };
    }
    var payload = { files: parsed.files };
    if (caseId) payload.case_id = String(caseId);
    var cno = trimStr(fields.caseNo);
    if (cno) payload.case_no = clip(cno, 120);
    var pol = trimStr(fields.policy);
    if (pol) payload.policy = clip(pol, 300);
    return { payload: payload, parse: parsed };
  }

  /* 本地文件元信息转清单行（只读取 name/size/type，不读取内容、不上传） */
  function localFileLine(f) {
    f = f || {};
    var name = trimStr(f.name);
    if (!name) return '';
    var bits = [];
    if (f.type) bits.push(String(f.type));
    if (typeof f.size === 'number' && f.size >= 0) bits.push('大小 ' + String(f.size) + ' 字节');
    return name + ' | ' + bits.join('，') + ' | ';
  }

  /* 合并用户编辑后的建议文件名：edits 为按项索引的字符串数组（undefined/null 表示未编辑） */
  function resolveItems(data, edits) {
    var arr = (data && Array.isArray(data.items)) ? data.items : [];
    var out = [];
    for (var i = 0; i < arr.length; i++) {
      var it = isPlainObject(arr[i]) ? arr[i] : {};
      var sn = it.suggested_name == null ? '' : String(it.suggested_name);
      if (edits && i < edits.length && edits[i] != null) sn = String(edits[i]);
      out.push({
        file_id: it.file_id == null ? String(i + 1) : String(it.file_id),
        original_name: it.original_name == null ? '' : String(it.original_name),
        category: it.category == null ? '其他' : String(it.category),
        suggested_name: sn,
        evidence_type: it.evidence_type == null ? 'other' : String(it.evidence_type),
        tags: Array.isArray(it.tags) ? it.tags : [],
        confidence: (typeof it.confidence === 'number' && isFinite(it.confidence)) ? it.confidence : 0,
        reason: it.reason == null ? '' : String(it.reason),
        missing: String(it.reason || '').indexOf('模型未返回该项') >= 0
      });
    }
    return out;
  }

  /* 分类统计：固定分类顺序优先，其余未知分类追加在后 */
  function categoryStats(data) {
    var items = (data && Array.isArray(data.items)) ? data.items : [];
    var map = {};
    var order = [];
    var i;
    for (i = 0; i < CATEGORIES.length; i++) { map[CATEGORIES[i]] = 0; }
    for (i = 0; i < items.length; i++) {
      var c = isPlainObject(items[i]) && items[i].category ? String(items[i].category) : '其他';
      if (!Object.prototype.hasOwnProperty.call(map, c)) { map[c] = 0; order.push(c); }
      map[c]++;
    }
    var out = [];
    for (i = 0; i < CATEGORIES.length; i++) {
      if (map[CATEGORIES[i]] > 0) out.push({ category: CATEGORIES[i], count: map[CATEGORIES[i]] });
    }
    for (i = 0; i < order.length; i++) out.push({ category: order[i], count: map[order[i]] });
    return out;
  }

  /* 建议文件名本地校验（与后端清洗规则一致的提示，不修改内容）：
   * 返回警告文本数组（空数组表示通过） */
  function checkSuggestedName(name, originalName) {
    var warns = [];
    var s = String(name == null ? '' : name);
    if (!s) { warns.push('建议文件名为空'); return warns; }
    if (/[\\/:*?"<>|]/.test(s)) warns.push('包含非法字符（\\ / : * ? " < > |）');
    if (/[\x00-\x1f\x7f]/.test(s)) warns.push('包含控制字符');
    if (s.length > 80) warns.push('长度超过 80 字符（当前 ' + s.length + '）');
    if (/[ .]$/.test(s)) warns.push('以空格或点结尾');
    var om = String(originalName || '').match(/\.([A-Za-z0-9]{1,10})$/);
    if (om) {
      var ext = om[0].toLowerCase();
      var tail = s.slice(-ext.length).toLowerCase();
      if (tail !== ext) warns.push('未保留原扩展名 ' + om[0]);
    }
    return warns;
  }

  /* 改名计划 JSON（纯建议，不是执行指令） */
  function buildPlanJson(data, edits, meta) {
    meta = meta || {};
    var rows = resolveItems(data, edits);
    var plan = [];
    for (var i = 0; i < rows.length; i++) {
      plan.push({
        file_id: rows[i].file_id,
        original_name: rows[i].original_name,
        suggested_name: rows[i].suggested_name,
        category: rows[i].category,
        evidence_type: rows[i].evidence_type
      });
    }
    var obj = {
      tool: 'file_route',
      requires_human_review: true,
      note: '仅为归档与改名建议，不自动修改任何文件，须人工确认后执行',
      plan: plan
    };
    if (meta.case_id) obj.case_id = String(meta.case_id);
    if (meta.case_no) obj.case_no = String(meta.case_no);
    if (meta.policy) obj.policy = String(meta.policy);
    return JSON.stringify(obj, null, 2);
  }

  function csvEscape(v) {
    var s = String(v == null ? '' : v);
    if (/[",\r\n]/.test(s)) s = '"' + s.replace(/"/g, '""') + '"';
    return s;
  }

  function confText(c) {
    var n = (typeof c === 'number' && isFinite(c)) ? c : 0;
    return String(Math.round(n * 100) / 100);
  }

  /* 改名计划 CSV 文本（CRLF，无 BOM；导出时再按需补 BOM） */
  function buildCsv(data, edits) {
    var rows = resolveItems(data, edits);
    var lines = [];
    lines.push(['file_id', 'original_name', 'suggested_name', 'category', 'evidence_type', 'tags', 'confidence', 'reason'].join(','));
    for (var i = 0; i < rows.length; i++) {
      var r = rows[i];
      lines.push([
        csvEscape(r.file_id), csvEscape(r.original_name), csvEscape(r.suggested_name),
        csvEscape(r.category), csvEscape(r.evidence_type), csvEscape(r.tags.join(';')),
        csvEscape(confText(r.confidence)), csvEscape(r.reason)
      ].join(','));
    }
    return lines.join('\r\n') + '\r\n';
  }

  function mdCell(v) {
    return String(v == null ? '' : v).replace(/\|/g, '\\|').replace(/\r\n|\r|\n/g, ' ');
  }

  /* 建议 Markdown 报告 */
  function buildMarkdown(data, edits, meta) {
    meta = meta || {};
    data = data || {};
    var rows = resolveItems(data, edits);
    var lines = [];
    lines.push('# 证据文件智能分拣与规范命名建议');
    lines.push('');
    if (meta.case_no) lines.push('- 案件标识：' + String(meta.case_no));
    if (meta.policy) lines.push('- 归档偏好：' + String(meta.policy));
    lines.push('- 文件数量：' + rows.length);
    lines.push('- 生成方式：大模型建议（须人工确认）');
    lines.push('');
    lines.push('> ' + REVIEW_TIP);
    lines.push('');
    lines.push('| 序号 | 原文件名 | 归档分类 | 建议文件名 | 证据类型 | 标签 | 置信度 | 理由 |');
    lines.push('| --- | --- | --- | --- | --- | --- | --- | --- |');
    for (var i = 0; i < rows.length; i++) {
      var r = rows[i];
      lines.push('| ' + (i + 1) + ' | ' + mdCell(r.original_name) + ' | ' + mdCell(r.category) + ' | ' +
        mdCell(r.suggested_name) + ' | ' + mdCell(r.evidence_type) + ' | ' + mdCell(r.tags.join('、')) + ' | ' +
        mdCell(confText(r.confidence)) + ' | ' + mdCell(r.reason) + ' |');
    }
    lines.push('');
    var notes = Array.isArray(data.notes) ? data.notes : [];
    if (notes.length) {
      lines.push('## 整体说明');
      for (var j = 0; j < notes.length; j++) lines.push('- ' + String(notes[j]));
      lines.push('');
    }
    var miss = 0;
    for (var k = 0; k < rows.length; k++) { if (rows[k].missing) miss++; }
    if (miss > 0) {
      lines.push('> 未匹配提示：有 ' + miss + ' 项模型未返回建议，已填默认值（分类“其他”、原文件名安全化、置信度 0.2），请人工确认。');
      lines.push('');
    }
    lines.push('---');
    lines.push('');
    lines.push('> 本报告仅为归档分类与规范命名建议，不自动修改任何磁盘文件；未提供的信息以“待补充”占位，请人工核对后执行。');
    lines.push('');
    return lines.join('\n');
  }

  function explainError(res) {
    res = res || {};
    var msg = String(res.message || res.error || '未知错误');
    if (res.notFound) {
      return '接口 /files/route 不可用（HTTP ' + (res.status || 404) + '）：后端可能尚未包含「证据文件智能分拣」模块或未重启。';
    }
    var code = (res.data && res.data.code) ? String(res.data.code) : '';
    return code ? ('[' + code + '] ' + msg) : msg;
  }

  /* 调用后端 POST /files/route；返回 { ok:true, data } 或 { ok:false, message, status, notFound, data } */
  function callRoute(payload) {
    var resp;
    return fetch(apiBase() + '/files/route', {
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

  function route(payload) { return callRoute(payload || {}); }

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

  function exportFile(filename, text, mime) {
    try {
      var blob = new Blob([text], { type: mime || 'text/plain;charset=utf-8' });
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

  function safeFileName(caseNo) {
    var s = String(caseNo || 'case').replace(/[\\/:*?"<>|\s]+/g, '_');
    if (!s) s = 'case';
    if (s.length > 40) s = s.slice(0, 40);
    var d = new Date();
    function pad(n) { return n < 10 ? '0' + n : '' + n; }
    return '证据文件分拣_' + s + '_' + d.getFullYear() + pad(d.getMonth() + 1) + pad(d.getDate()) + '_' + pad(d.getHours()) + pad(d.getMinutes());
  }

  /* ================= 结果渲染 ================= */

  function renderResults(box, data, meta, st) {
    clear(box);
    var d = isPlainObject(data) ? data : {};
    var items = resolveItems(d, st.edits);

    /* 醒目提示：需人工确认，不自动修改文件 */
    box.appendChild(el('div', 'fr-review', REVIEW_TIP));

    /* 整体说明 */
    var notes = Array.isArray(d.notes) ? d.notes : [];
    if (notes.length) {
      var secN = el('div', 'fr-sec');
      var hN = el('div', 'fr-sec-h');
      hN.appendChild(el('b', '', '整体说明（notes）'));
      secN.appendChild(hN);
      var ul = el('ul', 'fr-list');
      for (var ni = 0; ni < notes.length; ni++) ul.appendChild(el('li', '', notes[ni]));
      secN.appendChild(ul);
      box.appendChild(secN);
    }

    /* 未匹配提示 */
    var missCount = 0;
    for (var mi = 0; mi < items.length; mi++) { if (items[mi].missing) missCount++; }
    if (missCount > 0) {
      box.appendChild(el('div', 'fr-warn', '未匹配提示：有 ' + missCount + ' 项模型未返回建议，已填默认值（归档分类“其他”、建议文件名=原文件名安全化、置信度 0.2），请人工确认。'));
    }

    /* 分类统计徽章 */
    var stats = categoryStats(d);
    if (stats.length) {
      var secS = el('div', 'fr-sec');
      var hS = el('div', 'fr-sec-h');
      hS.appendChild(el('b', '', '分类统计'));
      secS.appendChild(hS);
      var stBox = el('div', 'fr-stats');
      for (var si = 0; si < stats.length; si++) {
        stBox.appendChild(el('span', 'fr-stat', stats[si].category + ' × ' + stats[si].count));
      }
      secS.appendChild(stBox);
      box.appendChild(secS);
    }

    /* 逐文件卡片 */
    var secC = el('div', 'fr-sec');
    var hC = el('div', 'fr-sec-h');
    hC.appendChild(el('b', '', '分拣建议（' + items.length + ' 项 · 建议文件名可编辑）'));
    secC.appendChild(hC);
    var cards = el('div', 'fr-cards');
    var fixNotes = [];
    for (var i = 0; i < items.length; i++) {
      (function (idx, it) {
        var card = el('div', 'fr-card' + (it.missing ? ' miss' : ''));
        var h = el('div', 'fr-card-h');
        h.appendChild(el('span', 'fr-orig', '#' + (idx + 1) + ' ' + it.original_name));
        h.appendChild(el('span', 'fr-arrow', '→'));
        h.appendChild(el('span', 'fr-cat', it.category));
        h.appendChild(el('span', 'fr-conf' + (it.confidence < 0.5 ? ' low' : ''), '置信度 ' + confText(it.confidence)));
        if (it.missing) h.appendChild(el('span', 'fr-warn', '模型未返回，已补默认'));
        card.appendChild(h);

        var nrow = el('div', 'fr-name-row');
        nrow.appendChild(el('span', 'fr-label', '建议文件名'));
        var inp = document.createElement('input');
        inp.type = 'text';
        inp.className = 'fr-input';
        inp.value = it.suggested_name;
        inp.spellcheck = false;
        nrow.appendChild(inp);
        var btnCopyOne = el('button', 'fr-btn mini', '复制单条');
        btnCopyOne.type = 'button';
        var tipOne = el('span', 'fr-hint', '');
        btnCopyOne.onclick = function () {
          copyText(inp.value, function (ok) {
            tipOne.textContent = ok ? '已复制。' : '复制失败。';
          });
        };
        nrow.appendChild(btnCopyOne);
        nrow.appendChild(tipOne);
        card.appendChild(nrow);

        var fixLine = el('div', 'fr-fix', '');
        function refreshWarn() {
          st.edits[idx] = inp.value;
          var warns = checkSuggestedName(inp.value, it.original_name);
          fixLine.textContent = warns.length ? ('提醒：' + warns.join('；')) : '';
          fixNotes[idx] = warns.length > 0;
        }
        inp.oninput = refreshWarn;
        inp.onchange = refreshWarn;
        card.appendChild(fixLine);

        var meta2 = el('div', 'fr-meta');
        meta2.appendChild(el('span', 'fr-type', '证据类型：' + it.evidence_type));
        for (var t = 0; t < it.tags.length; t++) meta2.appendChild(el('span', 'fr-chip', it.tags[t]));
        card.appendChild(meta2);
        card.appendChild(el('div', 'fr-reason', '理由：' + it.reason));
        cards.appendChild(card);
      })(i, items[i]);
    }
    secC.appendChild(cards);
    box.appendChild(secC);

    /* 复制 / 导出工具 */
    var tools = el('div', 'fr-tools');
    var tip = el('span', 'fr-hint', '');
    function currentEdits() {
      var arr = [];
      for (var k = 0; k < items.length; k++) arr.push(st.edits[k] != null ? st.edits[k] : items[k].suggested_name);
      return arr;
    }
    var btnCopyJson = el('button', 'fr-btn mini', '复制改名计划 JSON');
    btnCopyJson.type = 'button';
    btnCopyJson.onclick = function () {
      copyText(buildPlanJson(d, currentEdits(), meta), function (ok) {
        tip.textContent = ok ? '已复制改名计划 JSON（仅为建议，不自动改文件）。' : '复制失败：当前环境不支持剪贴板，请使用导出。';
      });
    };
    var btnCopyCsv = el('button', 'fr-btn mini', '复制改名计划 CSV');
    btnCopyCsv.type = 'button';
    btnCopyCsv.onclick = function () {
      copyText(buildCsv(d, currentEdits()), function (ok) {
        tip.textContent = ok ? '已复制改名计划 CSV。' : '复制失败：当前环境不支持剪贴板，请使用导出。';
      });
    };
    var btnCsv = el('button', 'fr-btn mini', '导出 .csv');
    btnCsv.type = 'button';
    btnCsv.onclick = function () {
      var base = safeFileName(meta && meta.case_no);
      var ok = exportFile(base + '.csv', '﻿' + buildCsv(d, currentEdits()), 'text/csv;charset=utf-8');
      tip.textContent = ok ? '已开始导出 .csv 文件。' : '导出失败：当前环境不支持文件下载。';
    };
    var btnMd = el('button', 'fr-btn mini', '导出 .md');
    btnMd.type = 'button';
    btnMd.onclick = function () {
      var base = safeFileName(meta && meta.case_no);
      var ok = exportFile(base + '.md', buildMarkdown(d, currentEdits(), meta), 'text/markdown;charset=utf-8');
      tip.textContent = ok ? '已开始导出 .md 文件。' : '导出失败：当前环境不支持文件下载。';
    };
    tools.appendChild(btnCopyJson);
    tools.appendChild(btnCopyCsv);
    tools.appendChild(btnCsv);
    tools.appendChild(btnMd);
    tools.appendChild(tip);
    box.appendChild(tools);
  }

  /* ================= 面板挂载 ================= */

  function attachCaseDetail(box, caseId) {
    if (!box) return null;
    injectStyle();
    var cid = caseId ? String(caseId) : '';

    /* 幂等：已挂载则复用；切换案件时更新 caseId 并清空旧结果 */
    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.fr-root') : null;
    if (existing && existing.__xzFileRoute) {
      var old = existing.__xzFileRoute;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        old.resetForCase();
      }
      return existing;
    }

    var root = el('div', 'fr-root');
    root.setAttribute('data-case', cid);
    var st = { disposed: false, caseId: cid, busy: false, data: null, edits: [], meta: {} };

    /* 头部 */
    var head = el('div', 'fr-head');
    head.appendChild(el('b', 'fr-title', '证据文件智能分拣与规范命名（大模型 · 仅建议）'));
    head.appendChild(el('span', 'fr-sub', '根据文件名/类型/摘要/标签建议归档分类、规范文件名、标签、证据类型与理由；不修改任何磁盘文件'));
    root.appendChild(head);

    /* 输入区 */
    var secIn = el('div', 'fr-sec');
    var hIn = el('div', 'fr-sec-h');
    hIn.appendChild(el('b', '', '待归档文件清单'));
    secIn.appendChild(hIn);

    var row1 = el('div', 'fr-row');
    var fNo = el('div', 'fr-field');
    fNo.appendChild(el('div', 'fr-label', '案件标识（可选，如 A2026-00001；未填时建议文件名写“待补充”）'));
    var noInput = document.createElement('input');
    noInput.type = 'text';
    noInput.className = 'fr-input';
    noInput.placeholder = '例如：A2026-00001';
    fNo.appendChild(noInput);
    row1.appendChild(fNo);

    var fPol = el('div', 'fr-field');
    fPol.appendChild(el('div', 'fr-label', '归档偏好（可选）'));
    var polInput = document.createElement('input');
    polInput.type = 'text';
    polInput.className = 'fr-input';
    polInput.placeholder = '例如：现场材料优先、日期尽量取自文件名';
    fPol.appendChild(polInput);
    row1.appendChild(fPol);
    secIn.appendChild(row1);

    var fFiles = el('div', 'fr-field');
    fFiles.appendChild(el('div', 'fr-label', '文件清单（每行一条：文件名 | 描述/OCR摘要或空 | 标签（逗号分隔）或空）'));
    var filesArea = document.createElement('textarea');
    filesArea.className = 'fr-input';
    filesArea.rows = 6;
    filesArea.spellcheck = false;
    filesArea.placeholder = '示例：\nIMG_20261222_001.jpg | 现场客厅地面散落玻璃碎片 | 现场\n巡逻监控_20261220.mp4 | 小区东门巡逻录像 2026-12-20 21:00 | 监控\n讯问笔录_张某.docx | 对张某的讯问笔录 | 笔录\n手机备份_张三.zip | 。。。\n现场照片_02.jpg';
    fFiles.appendChild(filesArea);
    fFiles.appendChild(el('div', 'fr-hint', '最多 80 条；每行只需文件名也可。未提供的日期/案号/编号由大模型写“待补充”，不得编造；只依据所填信息判断。'));
    secIn.appendChild(fFiles);

    /* 选择本地文件：只读取文件名/大小/类型填入清单，不上传内容 */
    var fileRow = el('div', 'fr-actions');
    var fileInput = document.createElement('input');
    fileInput.type = 'file';
    fileInput.multiple = true;
    fileInput.style.display = 'none';
    var btnPick = el('button', 'fr-btn', '选择本地文件（仅填文件名/大小/类型，不上传内容）');
    btnPick.type = 'button';
    var pickTip = el('span', 'fr-hint', '');
    btnPick.onclick = function () { try { fileInput.click(); } catch (e) {} };
    fileInput.onchange = function () {
      var list = fileInput.files || [];
      var lines = [];
      for (var fi = 0; fi < list.length && fi < MAX_FILES; fi++) {
        var ln = localFileLine(list[fi]);
        if (ln) lines.push(ln);
      }
      if (!lines.length) { pickTip.textContent = '未选择文件。'; return; }
      var cur = trimStr(filesArea.value);
      filesArea.value = (cur ? cur + '\n' : '') + lines.join('\n');
      pickTip.textContent = '已填入 ' + lines.length + ' 个文件名/大小/类型（仅元信息，未读取或上传文件内容）。';
      try { fileInput.value = ''; } catch (e2) {}
    };
    fileRow.appendChild(btnPick);
    fileRow.appendChild(fileInput);
    fileRow.appendChild(pickTip);
    secIn.appendChild(fileRow);

    var actions = el('div', 'fr-actions');
    var btnRun = el('button', 'fr-btn primary', '开始智能分拣');
    btnRun.type = 'button';
    var btnClear = el('button', 'fr-btn', '清空');
    btnClear.type = 'button';
    actions.appendChild(btnRun);
    actions.appendChild(btnClear);
    secIn.appendChild(actions);

    var statusLine = el('div', 'fr-status', '就绪：粘贴或填写文件清单后点击「开始智能分拣」。');
    secIn.appendChild(statusLine);
    secIn.appendChild(el('div', 'fr-hint', '护栏：仅为归档分类与规范命名建议，不自动修改/重命名/移动任何磁盘文件；未提供的日期、案号、编号一律写“待补充”；不确定时降低置信度并说明；所有结果须人工确认。'));
    root.appendChild(secIn);

    /* 结果区 */
    var resultsBox = el('div', 'fr-results');
    resultsBox.appendChild(el('div', 'fr-empty', '尚未分拣。'));
    root.appendChild(resultsBox);

    function setStatus(m, c) { statusLine.textContent = m || ''; statusLine.className = 'fr-status' + (c ? ' ' + c : ''); }

    function resetForCase() {
      st.busy = false;
      st.data = null;
      st.edits = [];
      st.meta = {};
      btnRun.disabled = false;
      btnRun.textContent = '开始智能分拣';
      noInput.value = '';
      polInput.value = '';
      filesArea.value = '';
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'fr-empty', '已切换案件，请填写文件清单后点击「开始智能分拣」。'));
      setStatus('已切换案件（' + clip(st.caseId, 24) + '），就绪。', '');
    }
    st.resetForCase = resetForCase;

    function runRoute() {
      if (st.busy || st.disposed) return;
      var built = buildPayload(st.caseId, {
        caseNo: noInput.value,
        policy: polInput.value,
        filesText: filesArea.value
      });
      if (built.error) {
        clear(resultsBox);
        resultsBox.appendChild(el('div', 'fr-errbox', built.error));
        setStatus(built.error, 'err');
        try { if (filesArea.focus) filesArea.focus(); } catch (e1) {}
        return;
      }
      var reqCase = String(st.caseId);
      st.busy = true;
      btnRun.disabled = true;
      btnRun.textContent = '分拣中…';
      var parse = built.parse;
      setStatus('正在调用大模型给出分拣建议（共 ' + parse.files.length + ' 个文件，可能需要十余秒）…' + (parse.issues.length ? ' 提示：' + parse.issues.join('；') : ''), '');
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'fr-empty fr-loading', '正在调用 /files/route …'));

      callRoute(built.payload).then(function (res) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '开始智能分拣';
        if (String(st.caseId) !== reqCase) return; /* 请求期间切换案件：丢弃旧响应 */
        if (!res || !res.ok) {
          st.data = null;
          st.edits = [];
          clear(resultsBox);
          var msg = explainError(res);
          resultsBox.appendChild(el('div', 'fr-errbox', '分拣失败：' + msg));
          setStatus('分拣失败：' + msg, 'err');
          return;
        }
        var data = (res.data && typeof res.data === 'object') ? res.data : {};
        var meta = {};
        if (st.caseId) meta.case_id = String(st.caseId);
        var cno = trimStr(noInput.value);
        if (cno) meta.case_no = clip(cno, 120);
        var pol = trimStr(polInput.value);
        if (pol) meta.policy = clip(pol, 300);
        st.data = data;
        st.edits = [];
        st.meta = meta;
        renderResults(resultsBox, data, meta, st);
        var its = Array.isArray(data.items) ? data.items : [];
        var miss = 0;
        for (var q = 0; q < its.length; q++) { if (String((its[q] || {}).reason || '').indexOf('模型未返回该项') >= 0) miss++; }
        setStatus('分拣完成：共 ' + its.length + ' 个文件' + (miss ? '（其中 ' + miss + ' 项模型未返回，已补默认，请人工确认）' : '') + '。结果仅作建议，需人工确认，不自动修改文件。', 'ok');
      });
    }

    btnRun.onclick = runRoute;
    btnClear.onclick = function () {
      if (st.busy) return;
      noInput.value = '';
      polInput.value = '';
      filesArea.value = '';
      st.data = null;
      st.edits = [];
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'fr-empty', '已清空，请填写文件清单后重新分拣。'));
      setStatus('已清空输入。', '');
    };

    root.__xzFileRoute = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') xregisterDetailCleanup(function () { st.disposed = true; });
    return root;
  }

  window.XzFileRoute = {
    attachCaseDetail: attachCaseDetail,
    route: route,
    state: function () { return { stylesInjected: injected }; },
    /* 纯逻辑（供 Node 自测与其它脚本复用） */
    _core: {
      CATEGORIES: CATEGORIES,
      MAX_FILES: MAX_FILES,
      splitTags: splitTags,
      parseFileLines: parseFileLines,
      buildPayload: buildPayload,
      localFileLine: localFileLine,
      resolveItems: resolveItems,
      categoryStats: categoryStats,
      checkSuggestedName: checkSuggestedName,
      buildPlanJson: buildPlanJson,
      buildCsv: buildCsv,
      buildMarkdown: buildMarkdown,
      explainError: explainError
    }
  };
  if (typeof module !== 'undefined' && module.exports) module.exports = window.XzFileRoute;
})();
