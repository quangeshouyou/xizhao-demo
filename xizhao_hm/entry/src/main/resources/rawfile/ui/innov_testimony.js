/* innov_testimony.js - 犀照「言景核验」证言 × 3D 现场物理一致性引擎 前端面板（双端同源）
 * 挂载：案件详情「智能研判」Tab → window.XzTestimony.attachCaseDetail(box, caseId)
 * 后端接口：POST /testimony/verify（JSON 请求 / JSON 响应；基址 (window.__xzApiBase || 'http://127.0.0.1:8766')）
 * 功能：输入一条/多条证人陈述（每行一条，可选「说话人：内容」），
 *       由后端按 case_id 读取当前案件最新 3D 现场与锚点，核查陈述中的可见性 / 位置 / 距离断言，
 *       展示总体一致性评分（0-100）、逐条结果与 claim 明细、跨证言冲突与待澄清项。
 * 安全：所有用户输入与后端文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）。
 */
(function () {
  'use strict';
  if (window.XzTestimony && window.XzTestimony.attachCaseDetail) return;

  var STYLE_ID = 'xzTestimonyStyle';
  var injected = false;

  /* 结果状态 → 中文标签（consistent/questionable/contradicted/unverifiable） */
  var ST_LABEL = { consistent: '一致', questionable: '存疑', contradicted: '矛盾', unverifiable: '待核实' };
  /* claim 类型 → 中文（visibility/location/distance） */
  var CLAIM_TYPE = { visibility: '可见性', location: '位置', distance: '距离' };
  /* claim 类型 → 纯文本符号图标（避免 emoji 字体差异） */
  var CLAIM_ICON = { visibility: '◉', location: '⌖', distance: '↔' };
  /* claim 极性 → 中文（sees/not_sees/is_at/distance） */
  var POLARITY_LABEL = { sees: '看到', not_sees: '未看到', is_at: '位于', distance: '距离' };
  /* 判定顺序：一致 / 存疑 / 矛盾 / 待核实 */
  var ST_ORDER = ['consistent', 'questionable', 'contradicted', 'unverifiable'];

  function injectStyle() {
    if (injected) return;
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.at-root{margin:6px 0 4px;border:1px solid rgba(245,158,11,.38);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(253,251,246,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.at-root *{box-sizing:border-box}',
      '.at-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.at-title{font-size:14px;font-weight:700}',
      '.at-sub{font-size:10.5px;color:#7a879f}',
      '.at-tools{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}',
      '.at-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.at-btn:hover{border-color:rgba(245,158,11,.6);color:#92400e;background:rgba(245,158,11,.07)}',
      '.at-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.at-btn.primary{background:linear-gradient(120deg,#d97706,#f59e0b);border-color:transparent;color:#fff;font-weight:700}',
      '.at-intro{display:flex;flex-direction:column;gap:6px}',
      '.at-label{font-size:11px;font-weight:600;color:#44506a}',
      '.at-input{width:100%;min-height:78px;resize:vertical;border:1px solid rgba(23,38,74,.16);border-radius:9px;background:#fff;color:#1b2436;font-family:inherit;font-size:12px;line-height:1.6;padding:7px 9px;outline:none}',
      '.at-input:focus{border-color:rgba(245,158,11,.7);box-shadow:0 0 0 2px rgba(245,158,11,.12)}',
      '.at-actions{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.at-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.at-status.err{color:#a32857}.at-status.ok{color:#1e7d4f}',
      '.at-hint{font-size:10px;color:#8b96ab}',
      '.at-help{border:1px dashed rgba(245,158,11,.5);border-radius:9px;background:rgba(245,158,11,.06);padding:7px 9px;display:flex;flex-direction:column;gap:3px;font-size:10.5px;color:#6b4a12}',
      '.at-help-line{word-break:break-word}',
      '.at-results{display:flex;flex-direction:column;gap:9px}',
      '.at-overview{border:1px solid rgba(23,38,74,.08);border-radius:12px;background:#fff;padding:10px 12px;display:grid;grid-template-columns:minmax(150px,190px) minmax(0,1fr);gap:12px;align-items:center}',
      '.at-scorebox{display:flex;flex-direction:column;align-items:center;gap:4px}',
      '.at-score{font-size:34px;font-weight:800;letter-spacing:.5px;line-height:1.1}',
      '.at-score.a{color:#1e7d4f}.at-score.b{color:#0b6a8a}.at-score.c{color:#8a6415}.at-score.d{color:#a32857}',
      '.at-score-label{font-size:10px;color:#7a879f}',
      '.at-counts{display:flex;gap:4px;flex-wrap:wrap;justify-content:center}',
      '.at-ovinfo{display:flex;flex-direction:column;gap:5px;min-width:0}',
      '.at-summary-text{font-size:12px;color:#1b2436;word-break:break-word}',
      '.at-scene-meta{font-size:10.5px;color:#51607a;word-break:break-word}',
      '.at-chip{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.at-chip.consistent{background:rgba(74,222,128,.16);border-color:rgba(74,222,128,.45);color:#166534}',
      '.at-chip.questionable{background:rgba(255,196,102,.24);border-color:rgba(234,179,8,.5);color:#854d0e}',
      '.at-chip.contradicted{background:rgba(248,113,113,.16);border-color:rgba(248,113,113,.48);color:#b91c1c}',
      '.at-chip.unverifiable{background:rgba(148,163,184,.18);border-color:rgba(148,163,184,.42);color:#4b5563}',
      '.at-note{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.16);border:1px solid rgba(234,179,8,.3);border-radius:7px;padding:4px 8px;word-break:break-word}',
      '.at-clar{display:flex;flex-direction:column;gap:4px}',
      '.at-xsec{border:1px solid rgba(248,113,113,.35);border-radius:11px;background:rgba(254,242,242,.55);padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.at-xsec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap;font-size:12px}',
      '.at-xitem{border:1px solid rgba(248,113,113,.28);border-left:3px solid #ef4444;border-radius:9px;background:#fff;padding:7px 9px;display:flex;flex-direction:column;gap:3px}',
      '.at-xconf{font-size:11px;color:#991b1b;word-break:break-word}',
      '.at-list{display:flex;flex-direction:column;gap:8px}',
      '.at-card{border:1px solid rgba(23,38,74,.09);border-left:3px solid #94a3b8;border-radius:10px;background:#fff;padding:9px 10px;display:flex;flex-direction:column;gap:6px}',
      '.at-card.consistent{border-left-color:#22c55e;background:rgba(74,222,128,.025)}',
      '.at-card.questionable{border-left-color:#f59e0b;background:rgba(255,196,102,.05)}',
      '.at-card.contradicted{border-left-color:#ef4444;background:rgba(248,113,113,.035)}',
      '.at-card.unverifiable{border-left-color:#94a3b8}',
      '.at-card-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.at-speaker{font-size:12px;font-weight:700}',
      '.at-id{font-size:9.5px;color:#8b96ab}',
      '.at-conf{margin-left:auto;font-size:10.5px;color:#51607a;font-weight:600}',
      '.at-text{font-size:11.5px;color:#1b2436;background:rgba(247,249,253,.9);border-radius:7px;padding:5px 8px;white-space:pre-wrap;word-break:break-word}',
      '.at-claims{display:flex;flex-direction:column;gap:4px}',
      '.at-claim{display:flex;align-items:center;gap:5px;flex-wrap:wrap;font-size:11px;border:1px solid rgba(23,38,74,.07);border-radius:8px;background:rgba(250,251,254,.9);padding:4px 7px}',
      '.at-claim-icon{font-size:12px;color:#0b6a8a;line-height:1}',
      '.at-claim-type{font-size:9.5px;font-weight:700;padding:1px 6px;border-radius:6px;background:rgba(56,189,248,.12);border:1px solid rgba(56,189,248,.3);color:#0b6a8a;white-space:nowrap}',
      '.at-claim-exp{font-size:11px;color:#334155;word-break:break-word;flex:1;min-width:120px}',
      '.at-tags{display:flex;gap:4px;flex-wrap:wrap}',
      '.at-tag{font-size:9.5px;padding:1px 6px;border-radius:6px;background:rgba(23,38,74,.045);border:1px solid rgba(23,38,74,.09);color:#51607a;white-space:nowrap}',
      '.at-sugs{display:flex;flex-direction:column;gap:3px}',
      '.at-sugs-h{font-size:10.5px;font-weight:700;color:#0b6a8a}',
      '.at-sug{font-size:10.5px;color:#0b6a8a;background:rgba(56,189,248,.06);border-radius:7px;padding:3px 7px;word-break:break-word}',
      '.at-empty{font-size:11px;color:#8b96ab;padding:4px 2px}',
      '.at-errbox{border:1px solid rgba(248,113,113,.4);border-radius:10px;background:rgba(254,242,242,.7);color:#991b1b;font-size:11.5px;padding:8px 10px;word-break:break-word}',
      '@media(max-width:760px){.at-overview{grid-template-columns:1fr}}'
    ].join('\n');
    (document.head || document.documentElement).appendChild(s);
    injected = true;
  }

  function el(tag, cls, text) { var e = document.createElement(tag); if (cls) e.className = cls; if (text != null) e.textContent = String(text); return e; }
  function clear(n) { while (n && n.firstChild) n.removeChild(n.firstChild); }
  function clip(s, n) { s = String(s == null ? '' : s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function num(v) { if (v == null || v === '') return null; var n = Number(v); return isFinite(n) ? n : null; }
  function fix(v, d) { var n = num(v); return n == null ? null : n.toFixed(d); }

  /* 状态归一：未知值一律按 unverifiable 归类（展示原值） */
  function statusOf(s) {
    var k = String(s == null ? '' : s).toLowerCase();
    return Object.prototype.hasOwnProperty.call(ST_LABEL, k) ? k : 'unverifiable';
  }
  function makeBadge(status, textOverride) {
    var raw = status == null ? '' : String(status);
    var k = String(raw).toLowerCase();
    var known = Object.prototype.hasOwnProperty.call(ST_LABEL, k);
    var text = textOverride != null ? textOverride : (known ? ST_LABEL[k] : (raw || '未知'));
    return el('span', 'at-chip ' + (known ? k : 'unverifiable'), text);
  }
  function scoreClass(n) {
    if (n == null) return '';
    if (n >= 80) return 'a';
    if (n >= 60) return 'b';
    if (n >= 40) return 'c';
    return 'd';
  }

  /* 解析用户输入：每行一条；可选「说话人：内容」格式（冒号前 1-12 个非空白字符，且不以「我/他/她/它/大家」开头） */
  function parseTestimonies(raw) {
    var out = [];
    var lines = String(raw == null ? '' : raw).split(/\r?\n/);
    for (var i = 0; i < lines.length; i++) {
      var line = lines[i].replace(/^\s+|\s+$/g, '');
      if (!line) continue;
      var speaker = '';
      var text = line;
      var m = line.match(/^([^\s：:，。！？；,\.!?;]{1,12})[：:]\s*(.+)$/);
      if (m && !/^(我|他|她|它|我们|他们|她们|大家|自己)/.test(m[1])) {
        speaker = m[1];
        text = m[2];
      }
      out.push({ speaker: speaker, text: text });
    }
    return out;
  }

  /* 构造 /testimony/verify 请求体：
   * - 单条且无说话人 → { case_id, testimony }
   * - 其余（多条，或单条带说话人） → { case_id, testimonies:[{id, speaker, text}] } */
  function buildPayload(caseId, rawText) {
    var items = parseTestimonies(rawText);
    var payload = { case_id: String(caseId == null ? '' : caseId) };
    if (!items.length) return payload;
    if (items.length === 1 && !items[0].speaker) {
      payload.testimony = items[0].text;
      return payload;
    }
    var arr = [];
    for (var i = 0; i < items.length; i++) {
      arr.push({
        id: 's' + (i + 1),
        speaker: items[i].speaker || ('证人' + (i + 1)),
        text: items[i].text
      });
    }
    payload.testimonies = arr;
    return payload;
  }

  function apiBase() { return window.__xzApiBase || 'http://127.0.0.1:8766'; }

  /* 调用后端核验接口；返回 { ok:true, data } 或 { ok:false, message, status, notFound } */
  async function callVerify(payload) {
    var resp;
    try {
      resp = await fetch(apiBase() + '/testimony/verify', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload || {})
      });
    } catch (e) {
      return { ok: false, message: '网络请求失败：' + (e && e.message ? e.message : String(e)) };
    }
    var text = '';
    try { text = await resp.text(); } catch (e2) { text = ''; }
    var data = null;
    if (text) { try { data = JSON.parse(text); } catch (e3) { data = null; } }
    if (!resp.ok) {
      var m1 = (data && (data.message || data.error || data.msg)) || '';
      return {
        ok: false, status: resp.status,
        notFound: resp.status === 404 || resp.status === 405,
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
  }

  /* 真实错误提示：404 提示后端版本；含「现场/scene」的错误追加 3D 现场指引 */
  function explainError(res) {
    res = res || {};
    var msg = String(res.message || res.error || '未知错误');
    if (res.notFound) return '接口 /testimony/verify 不可用（HTTP ' + (res.status || 404) + '）：后端可能尚未包含「言景核验」模块，请确认后端已更新并重启。';
    if (/现场|scene|floorplan|三维|3d|模型|model/i.test(msg)) return msg + '（请先在「证据与现场」的 3D 场景中创建或标注现场与锚点后再核验）';
    return msg;
  }

  function fmtDims(dims) {
    if (!dims || typeof dims !== 'object') return '';
    function trim2(v) {
      var s = fix(v, 2);
      if (s == null) return null;
      if (s.indexOf('.') >= 0) s = s.replace(/0+$/, '').replace(/\.$/, '');
      return s;
    }
    var x = trim2(dims.x), y = trim2(dims.y), z = trim2(dims.z);
    if (x == null && y == null && z == null) return '';
    return String(x == null ? '?' : x) + '×' + String(y == null ? '?' : y) + '×' + String(z == null ? '?' : z) + 'm';
  }

  function fmtConf(conf) {
    var n = num(conf);
    if (n == null) return '';
    var pct = n <= 1 ? n * 100 : n; /* 容错：0-1 比例或 0-100 百分数 */
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return '置信度 ' + Math.round(pct) + '%';
  }

  function claimDesc(c) {
    var parts = [];
    var pol = c.polarity != null ? (POLARITY_LABEL[String(c.polarity).toLowerCase()] || String(c.polarity)) : '';
    if (pol) parts.push(pol);
    if (c.subject) parts.push(String(c.subject));
    if (c.target) parts.push(String(c.target));
    if (c.place) parts.push('@ ' + String(c.place));
    if (!parts.length) return '';
    return parts.join(' ').replace(/ @ /g, '（') + (c.place ? '）' : '');
  }

  /* 单条 claim 行：icon + 类型 + 中文 explanation + 小标签 */
  function renderClaim(c) {
    c = (c && typeof c === 'object') ? c : {};
    var row = el('div', 'at-claim');
    var tp = String(c.type == null ? '' : c.type).toLowerCase();
    row.appendChild(el('span', 'at-claim-icon', CLAIM_ICON[tp] || '•'));
    row.appendChild(el('span', 'at-claim-type ' + tp, CLAIM_TYPE[tp] || (c.type ? String(c.type) : '断言')));
    if (c.status != null && c.status !== '') row.appendChild(makeBadge(c.status));
    row.appendChild(el('span', 'at-claim-exp', c.explanation ? String(c.explanation) : claimDesc(c)));

    var tags = [];
    var vr = fix(c.visible_ratio, 2);
    if (vr != null) tags.push('可见比例 ' + vr);
    var blockers = c.blockers;
    if (Array.isArray(blockers) && blockers.length) {
      tags.push('遮挡：' + blockers.map(function (b) { return String(b); }).join('、'));
    } else if (typeof blockers === 'string' && blockers) {
      tags.push('遮挡：' + blockers);
    }
    var dm = fix(c.distance_m, 1);
    var cm = fix(c.claimed_m, 1);
    if (dm != null) tags.push('距离 ' + dm + 'm' + (cm != null ? '（陈述 ' + cm + 'm）' : ''));
    else if (cm != null) tags.push('陈述距离 ' + cm + 'm');
    var ent = [];
    if (c.subject) ent.push(String(c.subject));
    if (c.target) ent.push('→ ' + String(c.target));
    if (c.place) ent.push('@ ' + String(c.place));
    if (ent.length) tags.push(ent.join(' '));
    if (tags.length) {
      var tw = el('span', 'at-tags');
      for (var i = 0; i < tags.length; i++) tw.appendChild(el('span', 'at-tag', tags[i]));
      row.appendChild(tw);
    }
    return row;
  }

  function renderResultCard(r, idx) {
    r = (r && typeof r === 'object') ? r : {};
    var st = statusOf(r.status);
    var card = el('div', 'at-card ' + st);

    var head = el('div', 'at-card-h');
    head.appendChild(makeBadge(r.status));
    head.appendChild(el('b', 'at-speaker', r.speaker ? String(r.speaker) : ('证人' + (idx + 1))));
    if (r.id) head.appendChild(el('span', 'at-id', '#' + String(r.id)));
    var confTxt = fmtConf(r.confidence);
    if (confTxt) head.appendChild(el('span', 'at-conf', confTxt));
    card.appendChild(head);

    if (r.text) card.appendChild(el('div', 'at-text', r.text));

    var claims = Array.isArray(r.claims) ? r.claims : [];
    if (claims.length) {
      var cw = el('div', 'at-claims');
      for (var i = 0; i < claims.length; i++) cw.appendChild(renderClaim(claims[i]));
      card.appendChild(cw);
    } else {
      card.appendChild(el('div', 'at-empty', '未解析出空间断言（可见性 / 位置 / 距离）。'));
    }

    var sugs = Array.isArray(r.suggestions) ? r.suggestions : [];
    if (sugs.length) {
      var sw = el('div', 'at-sugs');
      sw.appendChild(el('div', 'at-sugs-h', '建议'));
      for (var j = 0; j < sugs.length; j++) {
        if (sugs[j] == null || sugs[j] === '') continue;
        sw.appendChild(el('div', 'at-sug', String(sugs[j])));
      }
      card.appendChild(sw);
    }
    return card;
  }

  function renderCrossExam(container, xs) {
    var sec = el('div', 'at-xsec');
    var h = el('div', 'at-xsec-h');
    h.appendChild(el('b', '', '跨证言冲突'));
    h.appendChild(makeBadge('contradicted', String(xs.length) + ' 条'));
    sec.appendChild(h);
    for (var i = 0; i < xs.length; i++) {
      var x = (xs[i] && typeof xs[i] === 'object') ? xs[i] : {};
      var card = el('div', 'at-xitem');
      var row = el('div', 'at-card-h');
      row.appendChild(makeBadge(x.status || 'contradicted'));
      row.appendChild(el('b', 'at-speaker', String(x.a == null ? '?' : x.a) + ' ↔ ' + String(x.b == null ? '?' : x.b)));
      if (x.target) row.appendChild(el('span', 'at-id', '对象：' + String(x.target)));
      card.appendChild(row);
      if (x.conflict) card.appendChild(el('div', 'at-xconf', '冲突：' + String(x.conflict)));
      if (x.explanation) card.appendChild(el('div', 'at-claim-exp', String(x.explanation)));
      sec.appendChild(card);
    }
    container.appendChild(sec);
  }

  /* 渲染整份核验响应（所有文本 textContent，不拼 HTML） */
  function renderResults(container, d) {
    clear(container);
    d = (d && typeof d === 'object') ? d : {};
    var results = Array.isArray(d.results) ? d.results : [];
    var summary = (d.summary && typeof d.summary === 'object') ? d.summary : {};

    /* 计数：优先 summary，缺失时由 results 统计 */
    var counted = { consistent: 0, questionable: 0, contradicted: 0, unverifiable: 0 };
    for (var i = 0; i < results.length; i++) counted[statusOf(results[i] && results[i].status)]++;
    var cnt = {};
    for (var k = 0; k < ST_ORDER.length; k++) {
      var key = ST_ORDER[k];
      var sv = num(summary[key]);
      cnt[key] = sv != null ? sv : counted[key];
    }

    /* 总览卡 */
    var ov = el('div', 'at-overview');
    var sb = el('div', 'at-scorebox');
    var scoreVal = num(summary.score);
    sb.appendChild(el('div', 'at-score ' + scoreClass(scoreVal), scoreVal == null ? '—' : String(Math.round(scoreVal))));
    sb.appendChild(el('div', 'at-score-label', '一致性评分（0-100）'));
    var counts = el('div', 'at-counts');
    for (var c1 = 0; c1 < ST_ORDER.length; c1++) {
      counts.appendChild(el('span', 'at-chip ' + ST_ORDER[c1], ST_LABEL[ST_ORDER[c1]] + ' ' + cnt[ST_ORDER[c1]]));
    }
    sb.appendChild(counts);
    ov.appendChild(sb);

    var info = el('div', 'at-ovinfo');
    if (summary.text) {
      info.appendChild(el('div', 'at-summary-text', summary.text));
    } else {
      info.appendChild(el('div', 'at-summary-text', '共 ' + results.length + ' 条证言：一致 ' + cnt.consistent + ' · 存疑 ' + cnt.questionable + ' · 矛盾 ' + cnt.contradicted + ' · 待核实 ' + cnt.unverifiable));
    }
    var scn = (d.scene && typeof d.scene === 'object') ? d.scene : null;
    if (scn) {
      var meta = '现场：' + (scn.name ? String(scn.name) : '未命名现场');
      var dimsTxt = fmtDims(scn.dims);
      if (dimsTxt) meta += ' · 尺寸 ' + dimsTxt;
      var oc = num(scn.object_count), ac = num(scn.anchor_count);
      meta += ' · 对象 ' + (oc == null ? '—' : oc) + ' · 锚点 ' + (ac == null ? '—' : ac);
      info.appendChild(el('div', 'at-scene-meta', meta));
      if (!(oc > 0) && !(ac > 0)) {
        info.appendChild(el('div', 'at-note', '当前现场未检测到对象或锚点，部分断言可能无法核验：请先在「证据与现场」的 3D 场景中完成现场创建与标注。'));
      }
    } else {
      info.appendChild(el('div', 'at-note', '响应未包含现场信息：请确认当前案件已在现场 3D 中创建并标注现场与锚点。'));
    }
    ov.appendChild(info);
    container.appendChild(ov);

    /* 待澄清项（黄条） */
    var clar = Array.isArray(d.clarifications) ? d.clarifications : [];
    if (clar.length) {
      var cw = el('div', 'at-clar');
      for (var q = 0; q < clar.length; q++) {
        if (clar[q] == null || clar[q] === '') continue;
        cw.appendChild(el('div', 'at-note', String(clar[q])));
      }
      if (cw.childNodes.length) container.appendChild(cw);
    }

    /* 跨证言冲突（红卡） */
    var xs = Array.isArray(d.cross_exam) ? d.cross_exam : [];
    if (xs.length) renderCrossExam(container, xs);

    /* 逐条结果 */
    if (!results.length) {
      container.appendChild(el('div', 'at-empty', '未返回逐条核验结果（results 为空）。'));
      return;
    }
    var list = el('div', 'at-list');
    for (var r = 0; r < results.length; r++) list.appendChild(renderResultCard(results[r], r));
    container.appendChild(list);
  }

  function attachCaseDetail(box, caseId) {
    if (!box || !caseId) return null;
    injectStyle();
    var cid = String(caseId);

    /* 幂等：已挂载则复用；切换案件时更新 caseId 并重置结果 */
    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.at-root') : null;
    if (existing && existing.__xzTestimony) {
      var old = existing.__xzTestimony;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        old.resetForCase();
      }
      return existing;
    }

    var root = el('div', 'at-root');
    root.setAttribute('data-case', cid);
    var st = { disposed: false, caseId: cid, busy: false, data: null };

    /* 头部：标题 + 副标题 + 帮助/刷新 */
    var head = el('div', 'at-head');
    head.appendChild(el('b', 'at-title', '言景核验 · 证言 × 3D 现场'));
    head.appendChild(el('span', 'at-sub', '陈述空间语义 × 视线遮挡/距离/位置物理核查'));
    var tools = el('div', 'at-tools');
    var btnHelp = el('button', 'at-btn', '帮助');
    btnHelp.type = 'button'; btnHelp.title = '查看输入格式与结果含义说明';
    var btnRefresh = el('button', 'at-btn', '刷新');
    btnRefresh.type = 'button'; btnRefresh.title = '用当前输入重新核验';
    tools.appendChild(btnHelp); tools.appendChild(btnRefresh);
    head.appendChild(tools);
    root.appendChild(head);

    /* 帮助说明（默认隐藏） */
    var helpBox = el('div', 'at-help');
    helpBox.hidden = true;
    [
      '1）每行输入一条证言；可用「说话人：内容」标注说话人，例如：证人A：我看到张三蹲在冰箱旁边，离我大约3米。',
      '2）后端按当前案件（case_id）自动读取最新 3D 现场与锚点，逐条核查「可见性 / 位置 / 距离」三类空间断言。',
      '3）结果分为 一致 / 存疑 / 矛盾 / 待核实；多条证言互相冲突会单独列出，待澄清项以黄条提示。',
      '4）若当前案件尚无 3D 现场，请先在「证据与现场」→ 3D 场景中创建并标注现场/锚点后再核验。'
    ].forEach(function (line) { helpBox.appendChild(el('div', 'at-help-line', line)); });
    root.appendChild(helpBox);

    /* 输入区 */
    var intro = el('div', 'at-intro');
    intro.appendChild(el('div', 'at-label', '证人陈述（每行一条，可选「说话人：内容」）'));
    var textarea = document.createElement('textarea');
    textarea.className = 'at-input';
    textarea.rows = 4;
    textarea.placeholder = '我站在门口，看到张三蹲在冰箱旁边，离我大约3米。';
    textarea.spellcheck = false;
    intro.appendChild(textarea);
    root.appendChild(intro);

    var actions = el('div', 'at-actions');
    var btnRun = el('button', 'at-btn primary', '开始核验');
    btnRun.type = 'button';
    var btnClear = el('button', 'at-btn', '清空');
    btnClear.type = 'button';
    actions.appendChild(btnRun); actions.appendChild(btnClear);
    root.appendChild(actions);

    var statusLine = el('div', 'at-status', '就绪：输入证言后点击「开始核验」。');
    root.appendChild(statusLine);

    var hint = el('div', 'at-hint', '自动使用当前案件最新 3D 现场与锚点（后端按 case_id 读取）；若当前案件无现场，请先在现场 3D 中创建/标注。');
    root.appendChild(hint);

    /* 结果区 */
    var resultsBox = el('div', 'at-results');
    resultsBox.appendChild(el('div', 'at-empty', '尚未核验。'));
    root.appendChild(resultsBox);

    function setStatus(m, c) { statusLine.textContent = m || ''; statusLine.className = 'at-status' + (c ? ' ' + c : ''); }

    function resetForCase() {
      st.busy = false;
      btnRun.disabled = false;
      btnRun.textContent = '开始核验';
      textarea.value = '';
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'at-empty', '已切换案件，请输入证言后点击「开始核验」。'));
      setStatus('已切换案件（' + clip(st.caseId, 24) + '），就绪。', '');
    }
    st.resetForCase = resetForCase;

    async function runVerify() {
      if (st.busy || st.disposed) return;
      var raw = textarea.value || '';
      var items = parseTestimonies(raw);
      if (!items.length) {
        setStatus('请先输入证言文本（每行一条，可选「说话人：内容」）。', 'err');
        try { if (textarea.focus) textarea.focus(); } catch (e1) {}
        return;
      }
      var payload = buildPayload(st.caseId, raw);
      var reqCase = String(payload.case_id);
      st.busy = true;
      btnRun.disabled = true;
      btnRun.textContent = '核验中…';
      setStatus('正在核验证言与 3D 现场的一致性（' + items.length + ' 条证言）…', '');
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'at-empty at-loading', '正在按当前案件最新 3D 现场与锚点逐条核查，请稍候…'));

      var res = await callVerify(payload);
      if (st.disposed) return;
      st.busy = false;
      btnRun.disabled = false;
      btnRun.textContent = '开始核验';
      if (String(st.caseId) !== reqCase) return; /* 请求期间案件已切换：丢弃旧响应 */

      if (!res || !res.ok) {
        st.data = null;
        clear(resultsBox);
        var errBox = el('div', 'at-errbox', '核验失败：' + explainError(res));
        resultsBox.appendChild(errBox);
        setStatus('核验失败：' + explainError(res), 'err');
        return;
      }
      var data = (res.data && typeof res.data === 'object') ? res.data : {};
      st.data = data;
      renderResults(resultsBox, data);
      var sm = data.summary || {};
      var n = Array.isArray(data.results) ? data.results.length : 0;
      var scoreTxt = num(sm.score) != null ? ('评分 ' + Math.round(num(sm.score))) : '已完成';
      setStatus('核验完成：' + n + ' 条证言 · ' + scoreTxt + '。', 'ok');
    }

    btnRun.onclick = function () { runVerify(); };
    btnRefresh.onclick = function () { if (!st.busy) runVerify(); };
    btnHelp.onclick = function () { helpBox.hidden = !helpBox.hidden; };
    btnClear.onclick = function () {
      if (st.busy) return;
      textarea.value = '';
      clear(resultsBox);
      resultsBox.appendChild(el('div', 'at-empty', '已清空，请输入证言后重新核验。'));
      setStatus('已清空输入。', '');
    };

    root.__xzTestimony = st;
    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') xregisterDetailCleanup(function () { st.disposed = true; });
    return root;
  }

  window.XzTestimony = {
    attachCaseDetail: attachCaseDetail,
    state: function () { return { stylesInjected: injected }; },
    /* 以下为纯函数（供 Node 自测与其它脚本复用） */
    _parseTestimonies: parseTestimonies,
    _buildPayload: buildPayload,
    _statusKey: statusOf,
    _explainError: explainError
  };
})();
