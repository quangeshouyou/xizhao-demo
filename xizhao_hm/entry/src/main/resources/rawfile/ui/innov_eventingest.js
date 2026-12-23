/* innov_eventingest.js - 犀照「事件归集入库（监控/多模态 → 案件时间线事件）」前端面板（双端同源）
 * 挂载：案件详情 → window.XzEventIngest.attachCaseDetail(box, caseId)
 * 后端接口（基址 window.__xzApiBase || 'http://127.0.0.1:8766'）：
 *   POST /events/ingest   写操作（主线程不应给 viewer 放行）：
 *     {case_id, source?, actor?, events:[{ts, type, title, description?, place?, confidence?, dedup_key?}]}
 *     响应：{ok:true, tool:"event_ingest", case_id, received, inserted, deduped, skipped,
 *            items:[{id, ts, type, title, status:"inserted|deduped|skipped", reason?}],
 *            audited, warnings:[], requires_human_review:true, message}
 *     失败：{ok:false, code:"BAD_REQUEST|NO_INPUT|CASE_NOT_FOUND|DB_UNAVAILABLE|DB_ERROR", message, error}
 * 功能：把监控分析/多模态等外部事件粘贴为多行文本（每行 时间|类型|标题|描述|来源|置信度）或高级 JSON
 *       （支持数组 / 含 events 的对象 / 单事件对象；对 surveil 常见结构 events:[{t/time,type/event,
 *       title/desc/label,confidence}] 做宽松字段映射，不编造缺失字段）；本地解析预览（将写入条数、去重键），
 *       二次确认后真实 POST 写库，展示 received/inserted/deduped/skipped 徽章、items 状态与原因、
 *       audited/warnings/message；写入成功后事件可被案件时间线（xz_timeline）自动汇总展示。
 * 安全：所有动态文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）。
 *       解析纯逻辑导出到 window.XzEventIngest._core，供 Node 自测与其它脚本复用。
 */
(function () {
  'use strict';
  if (typeof window !== 'undefined' && window.XzEventIngest && window.XzEventIngest.attachCaseDetail) return;

  var STYLE_ID = 'xzEventIngestStyle';
  var injected = false;

  var TYPES = ['surveil', 'monitor', 'manual', 'scene', 'clue', 'other'];
  var TYPE_LABEL = {
    surveil: '监控分析', monitor: '监测', manual: '手动',
    scene: '现场', clue: '线索', other: '其他'
  };

  function injectStyle() {
    if (injected) return;
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.ae-root{margin:6px 0 4px;border:1px solid rgba(139,92,246,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(248,247,254,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.ae-root *{box-sizing:border-box}',
      '.ae-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.ae-title{font-size:14px;font-weight:700}',
      '.ae-sub{font-size:10.5px;color:#7a879f}',
      '.ae-tools{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}',
      '.ae-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.ae-btn:hover{border-color:rgba(139,92,246,.6);color:#5b21b6;background:rgba(139,92,246,.06)}',
      '.ae-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.ae-btn.primary{background:linear-gradient(120deg,#7c3aed,#a78bfa);border-color:transparent;color:#fff;font-weight:700}',
      '.ae-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.ae-hint{font-size:10px;color:#7a879f;line-height:1.5;border:1px dashed rgba(139,92,246,.35);border-radius:8px;padding:4px 8px;background:rgba(139,92,246,.04)}',
      '.ae-card{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:7px}',
      '.ae-card-h{display:flex;align-items:center;gap:6px;font-size:11.5px;font-weight:700;flex-wrap:wrap}',
      '.ae-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.ae-input{border:1px solid rgba(23,38,74,.14);border-radius:8px;padding:4px 8px;font-size:11px;font-family:inherit;color:#1b2436;background:#fff;outline:none;height:28px}',
      '.ae-input:focus{border-color:rgba(139,92,246,.7);box-shadow:0 0 0 2px rgba(139,92,246,.12)}',
      '.ae-input.grow{flex:1;min-width:180px}',
      '.ae-textarea{width:100%;min-height:76px;resize:vertical;border:1px solid rgba(23,38,74,.14);border-radius:8px;padding:6px 8px;font-size:11px;font-family:Consolas,monospace;color:#1b2436;background:#fff;outline:none;line-height:1.5}',
      '.ae-textarea:focus{border-color:rgba(139,92,246,.7);box-shadow:0 0 0 2px rgba(139,92,246,.12)}',
      '.ae-status{font-size:11px;color:#4a5670;white-space:pre-wrap;word-break:break-word}',
      '.ae-status.err{color:#a32857}.ae-status.ok{color:#1e7d4f}',
      '.ae-errbox{font-size:11px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.35);border-radius:8px;padding:5px 8px;word-break:break-word;white-space:pre-wrap}',
      '.ae-okbox{font-size:11px;color:#1e7d4f;background:rgba(34,197,94,.08);border:1px solid rgba(34,197,94,.35);border-radius:8px;padding:5px 8px;word-break:break-word;white-space:pre-wrap}',
      '.ae-warnbox{font-size:10.5px;color:#8a6415;background:rgba(245,158,11,.08);border:1px solid rgba(245,158,11,.35);border-radius:8px;padding:5px 8px;word-break:break-word}',
      '.ae-badges{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.ae-badge{font-size:10px;padding:1px 8px;border-radius:8px;border:1px solid rgba(23,38,74,.1);background:#fff;color:#44506a}',
      '.ae-badge b{font-weight:700;margin-left:3px}',
      '.ae-badge.recv{background:rgba(23,38,74,.04)}',
      '.ae-badge.ins{background:rgba(34,197,94,.12);border-color:rgba(34,197,94,.4);color:#1e7d4f}',
      '.ae-badge.dedup{background:rgba(59,130,246,.1);border-color:rgba(59,130,246,.4);color:#1d4ed8}',
      '.ae-badge.skip{background:rgba(255,93,162,.1);border-color:rgba(255,93,162,.4);color:#a32857}',
      '.ae-badge.aud{background:rgba(139,92,246,.1);border-color:rgba(139,92,246,.4);color:#5b21b6}',
      '.ae-list{display:flex;flex-direction:column;gap:5px}',
      '.ae-item{border:1px solid rgba(23,38,74,.08);border-left:3px solid #94a3b8;border-radius:9px;background:#fff;padding:6px 9px;display:flex;flex-direction:column;gap:2px}',
      '.ae-item.st-inserted{border-left-color:#22c55e}',
      '.ae-item.st-deduped{border-left-color:#3b82f6}',
      '.ae-item.st-skipped{border-left-color:#ec4899}',
      '.ae-item.pv-invalid{border-left-color:#f59e0b}',
      '.ae-item-top{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.ae-time{font-size:10px;color:#5c6880;font-family:Consolas,monospace}',
      '.ae-st{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a}',
      '.ae-st.inserted{background:rgba(34,197,94,.14);border-color:rgba(34,197,94,.4);color:#1e7d4f}',
      '.ae-st.deduped{background:rgba(59,130,246,.12);border-color:rgba(59,130,246,.4);color:#1d4ed8}',
      '.ae-st.skipped{background:rgba(236,72,153,.12);border-color:rgba(236,72,153,.4);color:#a32857}',
      '.ae-st.will{background:rgba(139,92,246,.12);border-color:rgba(139,92,246,.4);color:#5b21b6}',
      '.ae-type{font-size:9.5px;color:#5c6880;font-family:Consolas,monospace}',
      '.ae-id{font-size:10px;color:#7a879f;font-family:Consolas,monospace}',
      '.ae-label{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.ae-meta{font-size:10px;color:#7a879f;word-break:break-word}',
      '.ae-reason{font-size:10.5px;color:#a32857;word-break:break-word}',
      '.ae-key{font-size:10px;color:#5c6880;font-family:Consolas,monospace;word-break:break-all}',
      '.ae-empty{font-size:11px;color:#8b96ab;padding:2px}'
    ].join('\n');
    (document.head || document.documentElement).appendChild(s);
    injected = true;
  }

  /* ================= 通用小工具 ================= */

  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text != null) e.textContent = String(text);
    return e;
  }
  function clear(n) { while (n && n.firstChild) n.removeChild(n.firstChild); }
  function str(v) { return v == null ? '' : String(v); }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function pad2(n) { return n < 10 ? '0' + n : '' + n; }

  /* ================= 纯逻辑（供 Node 自测与其他脚本复用） ================= */

  function normType(t) {
    var k = trim(t).toLowerCase();
    for (var i = 0; i < TYPES.length; i++) { if (TYPES[i] === k) return k; }
    return 'other';
  }
  function typeLabel(t) {
    var k = normType(t);
    return TYPE_LABEL[k] || k;
  }

  /* 按 UTF-8 字节截断，避免切坏多字节汉字（与后端 EiTrimClip 语义一致） */
  function clipUtf8(s, maxBytes) {
    s = str(s);
    var out = '', bytes = 0, i = 0;
    while (i < s.length) {
      var c = s.charCodeAt(i);
      var len = c < 0x80 ? 1 : (c < 0x800 ? 2 : 3);
      var segLen = 1;
      if (c >= 0xD800 && c <= 0xDBFF) { len = 4; segLen = 2; }
      if (bytes + len > maxBytes) break;
      out += s.substr(i, segLen);
      i += segLen;
      bytes += len;
    }
    return out;
  }

  function fmtLocal(d) {
    return d.getFullYear() + '-' + pad2(d.getMonth() + 1) + '-' + pad2(d.getDate()) + ' ' +
      pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ':' + pad2(d.getSeconds());
  }

  /* 时间归一化（与后端 EiNormalizeTs 语义对齐）：输出本地 "YYYY-MM-DD HH:MM:SS"，无法解析返回 '' */
  function normTs(raw) {
    var s = trim(raw);
    if (!s) return '';
    if (/^\d{9,13}(\.\d+)?$/.test(s)) {
      var n = parseFloat(s);
      var intLen = s.replace(/\.\d+$/, '').length;
      if (intLen >= 12) n = Math.floor(n / 1000);
      if (n < 946684800 || n > 4102444800) return '';
      return fmtLocal(new Date(n * 1000));
    }
    var m = /^(\d{4})[-\/](\d{2})[-\/](\d{2})[Tt ](\d{2}):(\d{2})(?::(\d{2}))?(?:\.\d+)?\s*(Z|z|[+-]\d{2}:?\d{2})?$/.exec(s);
    if (!m) return '';
    var y = +m[1], mo = +m[2], d = +m[3], hh = +m[4], mi = +m[5], ss = m[6] ? +m[6] : 0;
    if (y < 1970 || y > 2100 || mo < 1 || mo > 12 || d < 1 || d > 31 || hh > 23 || mi > 59 || ss > 59) return '';
    var tz = m[7];
    if (tz) {
      var off = 0;
      if (tz !== 'Z' && tz !== 'z') {
        var sign = tz.charAt(0) === '+' ? 1 : -1;
        var t = tz.slice(1).replace(':', '');
        off = sign * (parseInt(t.slice(0, 2), 10) * 3600 + parseInt(t.slice(2, 4), 10) * 60);
      }
      var utc = Date.UTC(y, mo - 1, d, hh, mi, ss) / 1000 - off;
      return fmtLocal(new Date(utc * 1000));
    }
    return m[1] + '-' + m[2] + '-' + m[3] + ' ' + pad2(hh) + ':' + pad2(mi) + ':' + pad2(ss);
  }

  /* FNV-1a 32 位（UTF-8 字节，与后端 EiFnv1a 一致），输出 8 位十六进制 */
  function fnv1aHex(s) {
    s = str(s);
    var h = 2166136261, i = 0;
    while (i < s.length) {
      var c = s.charCodeAt(i), len, b0, b1, b2, b3;
      if (c < 0x80) { len = 1; b0 = c; }
      else if (c < 0x800) { len = 2; b0 = 0xC0 | (c >> 6); b1 = 0x80 | (c & 0x3F); }
      else if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.length) {
        var c2 = s.charCodeAt(i + 1);
        var cp = 0x10000 + ((c - 0xD800) << 10) + (c2 - 0xDC00);
        len = 4;
        b0 = 0xF0 | (cp >> 18); b1 = 0x80 | ((cp >> 12) & 0x3F);
        b2 = 0x80 | ((cp >> 6) & 0x3F); b3 = 0x80 | (cp & 0x3F);
      } else { len = 3; b0 = 0xE0 | (c >> 12); b1 = 0x80 | ((c >> 6) & 0x3F); b2 = 0x80 | (c & 0x3F); }
      h = Math.imul(h ^ b0, 16777619) >>> 0;
      if (len >= 2) h = Math.imul(h ^ b1, 16777619) >>> 0;
      if (len >= 3) h = Math.imul(h ^ b2, 16777619) >>> 0;
      if (len >= 4) h = Math.imul(h ^ b3, 16777619) >>> 0;
      i += (len === 4 ? 2 : 1);
    }
    var hex = (h >>> 0).toString(16);
    while (hex.length < 8) hex = '0' + hex;
    return hex;
  }

  /* dedup_key：显式提供优先；否则 auto-<fnv1a(ts|title)>（与后端一致） */
  function dedupKeyOf(ev) {
    ev = (ev && typeof ev === 'object') ? ev : {};
    var k = trim(ev.dedup_key);
    if (k) return clipUtf8(k, 80);
    var ts = normTs(ev.ts);
    var title = clipUtf8(trim(ev.title), 240);
    return 'auto-' + fnv1aHex(ts + '|' + title);
  }

  /* 文本多行解析：每行 时间|类型|标题|描述|来源|置信度（至少 时间|类型|标题） */
  function parseTextLines(text) {
    var lines = str(text).replace(/\r\n?/g, '\n').split('\n');
    var events = [], notes = [], source = '';
    for (var i = 0; i < lines.length; i++) {
      var line = trim(lines[i]);
      if (!line || line.charAt(0) === '#') continue;
      var parts = line.split('|');
      if (parts.length < 3) {
        notes.push('第 ' + (i + 1) + ' 行字段不足（至少需要 时间|类型|标题），已忽略');
        continue;
      }
      var ts = trim(parts[0]);
      var type = trim(parts[1]) || 'other';
      var title = trim(parts[2]);
      var desc = trim(parts[3]);
      var src = trim(parts[4]);
      var confRaw = trim(parts[5]);
      if (src) {
        if (!source) source = src;
        else if (src !== source) desc = desc ? (desc + '（来源：' + src + '）') : ('（来源：' + src + '）');
      }
      var ev = { ts: ts, type: type, title: title, description: desc, place: '', dedup_key: '' };
      if (confRaw !== '') ev.confidence = confRaw;
      events.push(ev);
    }
    return { events: events, notes: notes, source: source };
  }

  function firstStr(o, keys) {
    for (var i = 0; i < keys.length; i++) {
      var v = o[keys[i]];
      if (v == null || typeof v === 'object') continue;
      var s = trim(v);
      if (s) return s;
    }
    return '';
  }

  /* surveil / 多模态事件的宽松字段映射（只使用真实存在的字段，不编造） */
  function mapLooseEvent(o) {
    if (o == null) return { ts: '', type: 'other', title: '', description: '', place: '', dedup_key: '' };
    if (typeof o !== 'object') {
      return { ts: '', type: 'other', title: trim(o), description: '', place: '', dedup_key: '' };
    }
    var ts = firstStr(o, ['ts', 't', 'time', 'occurred_at', 'at', 'start_time', 'timestamp', 'datetime', 'date']);
    var typeRaw = firstStr(o, ['type', 'event', 'kind', 'event_type', 'category']);
    var type = normType(typeRaw || 'other');
    var desc = firstStr(o, ['description', 'desc', 'summary', 'text', 'detail', 'content']);
    var title = firstStr(o, ['title', 'label', 'name', 'event_title', 'anomaly', 'actions']);
    if (!title && desc) title = clipUtf8(desc, 60);
    var place = firstStr(o, ['place', 'location', 'position', 'address', 'camera']);
    var conf = null;
    if (o.confidence != null && o.confidence !== '' && typeof o.confidence !== 'object') conf = o.confidence;
    else if (o.score != null && o.score !== '' && typeof o.score !== 'object') conf = o.score;
    else if (o.prob != null && o.prob !== '' && typeof o.prob !== 'object') conf = o.prob;
    var key = firstStr(o, ['dedup_key', 'dedupKey', 'event_uid', 'uid', 'id']);
    /* 附加真实字段（风险等级 / 标签 / 视频内时刻），仅拼接原文，不推断 */
    var extra = [];
    if (o.risk_level != null && typeof o.risk_level !== 'object' && trim(o.risk_level)) extra.push('风险等级：' + trim(o.risk_level));
    if (o.tags != null) {
      var tg = Array.isArray(o.tags) ? o.tags.join('、') : trim(o.tags);
      if (tg) extra.push('标签：' + tg);
    }
    if (typeof o.start_sec === 'number' || typeof o.end_sec === 'number') {
      var s0 = typeof o.start_sec === 'number' ? String(o.start_sec) : '?';
      var s1 = typeof o.end_sec === 'number' ? String(o.end_sec) : '';
      extra.push('视频内时刻：' + s0 + 's' + (s1 ? ('~' + s1 + 's') : ''));
    }
    if (extra.length) desc = desc ? (desc + '（' + extra.join('；') + '）') : extra.join('；');
    var ev = { ts: ts, type: type, title: title, description: desc, place: place, dedup_key: key };
    if (conf != null && conf !== '') ev.confidence = conf;
    return ev;
  }

  /* 高级 JSON 解析：支持数组 / 含 events（或 items）的对象 / 单事件对象 */
  function parseJsonInput(text) {
    var t = trim(text);
    if (!t) return { events: [], notes: [], source: '', error: '' };
    var data;
    try { data = JSON.parse(t); } catch (e) {
      return { events: [], notes: [], source: '', error: 'JSON 解析失败：' + (e && e.message ? e.message : String(e)) };
    }
    var list = [], source = '', notes = [];
    if (Array.isArray(data)) {
      list = data;
    } else if (data && typeof data === 'object') {
      if (Array.isArray(data.events)) list = data.events;
      else if (Array.isArray(data.items)) list = data.items;
      else if (data.events && typeof data.events === 'object') list = [data.events];
      else if (data.title || data.ts || data.description || data.label || data.time || data.anomaly) list = [data];
      else return { events: [], notes: notes, source: '', error: '未识别的 JSON 结构：未找到 events 数组或单个事件对象' };
      if (typeof data.source === 'string' && trim(data.source)) source = trim(data.source);
      else if (typeof data.camera === 'string' && trim(data.camera)) source = trim(data.camera);
    } else {
      return { events: [], notes: notes, source: '', error: '未识别的 JSON 结构（顶层不是对象或数组）' };
    }
    var events = [];
    for (var i = 0; i < list.length; i++) {
      var o = list[i];
      if (typeof o === 'string') { events.push({ ts: '', type: 'other', title: trim(o), description: '', place: '', dedup_key: '' }); continue; }
      if (!o || typeof o !== 'object') { notes.push('第 ' + (i + 1) + ' 项不是对象，已忽略'); continue; }
      events.push(mapLooseEvent(o));
    }
    if (!events.length && !notes.length) notes.push('events 为空');
    return { events: events, notes: notes, source: source, error: '' };
  }

  /* 本地预览归一化：与后端逐项校验规则对齐（后端仍会再次校验） */
  function previewEvent(ev, idx) {
    ev = (ev && typeof ev === 'object') ? ev : {};
    var title = clipUtf8(trim(ev.title), 240);
    var type = normType(ev.type);
    var rawTs = trim(ev.ts);
    var ts = normTs(rawTs);
    var reason = '';
    if (!title) reason = 'title 为空（后端将跳过）';
    else if (rawTs && !ts) reason = '时间格式无法解析：' + clip(rawTs, 40);
    var conf = Number(ev.confidence);
    if (ev.confidence == null || ev.confidence === '' || !isFinite(conf)) conf = 0.5;
    if (conf < 0) conf = 0;
    if (conf > 1) conf = 1;
    var validKey = !rawTs || ts;
    return {
      index: idx + 1,
      ts: ts || (rawTs ? rawTs : '(缺省当前时刻)'),
      tsPending: !rawTs,
      tsNorm: ts,
      type: type,
      title: title,
      place: clipUtf8(trim(ev.place), 240),
      confidence: conf,
      dedup_key: trim(ev.dedup_key),
      key: validKey ? dedupKeyOf({ ts: rawTs, title: title, dedup_key: ev.dedup_key }) : '',
      keyPending: !rawTs,
      valid: !reason,
      reason: reason
    };
  }

  function previewBatch(events) {
    var out = [];
    for (var i = 0; i < (events ? events.length : 0); i++) out.push(previewEvent(events[i], i));
    return out;
  }

  /* 组装 POST /events/ingest 请求体 */
  function buildRequest(events, caseId, source) {
    var out = { case_id: str(caseId), source: trim(source) || '手动/外部事件', events: [] };
    for (var i = 0; i < (events ? events.length : 0); i++) {
      var e = events[i] || {};
      var item = { ts: trim(e.ts), type: normType(e.type), title: trim(e.title) };
      if (trim(e.description)) item.description = trim(e.description);
      if (trim(e.place)) item.place = trim(e.place);
      if (e.confidence != null && e.confidence !== '') {
        var c = Number(e.confidence);
        item.confidence = isFinite(c) ? c : trim(e.confidence);
      }
      if (trim(e.dedup_key)) item.dedup_key = trim(e.dedup_key);
      out.events.push(item);
    }
    return out;
  }

  function exampleText() {
    return [
      '2026-12-23 09:15:00|surveil|监控发现可疑人员翻越围栏|1号仓库北侧围栏处，一名男子翻越进入院内|监控分析|0.86',
      '2026-12-23 09:16:30|monitor|仓库门口出现停留车辆|一辆白色面包车在门口停留约3分钟|监控分析|0.78',
      '2026-12-23 09:20:00|manual|现场勘查补充记录|北侧围栏发现新鲜攀爬痕迹|人工录入|'
    ].join('\n');
  }

  function exampleJson() {
    var sample = {
      source: '监控分析',
      events: [
        { occurred_at: '2026-12-23 09:15:00', anomaly: '可疑人员翻越围栏', description: '1号仓库北侧围栏处，一名男子翻越进入院内', location: '北侧围栏', confidence: 0.86, risk_level: 'high', id: 'sev-001' },
        { occurred_at: '2026-12-23 09:16:30', actions: '白色面包车门口停留', description: '一辆白色面包车在门口停留约3分钟', location: '仓库大门', confidence: 0.78, id: 'sev-002' }
      ]
    };
    try { return JSON.stringify(sample, null, 2); } catch (e) { return '{}'; }
  }

  /* ================= API 调用 ================= */

  var panels = [];
  var lastCaseId = '';

  function apiBase() {
    return (typeof window !== 'undefined' && window.__xzApiBase) || 'http://127.0.0.1:8766';
  }

  async function postJson(path, payload) {
    var resp;
    try {
      resp = await fetch(apiBase() + path, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload || {})
      });
    } catch (e) {
      return { ok: false, network: true, message: '网络请求失败：' + (e && e.message ? e.message : String(e)) };
    }
    var text = '';
    try { text = await resp.text(); } catch (e2) { text = ''; }
    var data = null;
    if (text) { try { data = JSON.parse(text); } catch (e3) { data = null; } }
    if (!resp.ok) {
      var m1 = (data && (data.message || data.error || data.msg)) || '';
      return { ok: false, status: resp.status, message: m1 || ('HTTP ' + resp.status) };
    }
    if (!data || typeof data !== 'object') {
      return { ok: false, status: resp.status, message: '后端返回内容不是有效 JSON：' + clip(text, 120) };
    }
    if (data.ok === false) {
      data.__httpStatus = resp.status;
      return data;
    }
    data.__httpStatus = resp.status;
    return data;
  }

  /* 写库：POST /events/ingest。payload 为请求体或事件数组（数组时自动包成请求体） */
  async function ingest(payload) {
    var req;
    if (Array.isArray(payload)) {
      req = buildRequest(payload, lastCaseId, '手动/外部事件');
    } else if (payload && typeof payload === 'object') {
      req = payload;
    } else {
      return { ok: false, message: '缺少请求体' };
    }
    if (!req.case_id && lastCaseId) req.case_id = lastCaseId;
    if (!req.case_id) return { ok: false, code: 'BAD_REQUEST', message: '缺少 case_id（请先 attachCaseDetail 或传入 case_id）' };
    if (!Array.isArray(req.events)) return { ok: false, code: 'NO_INPUT', message: 'events 必须为数组' };
    return await postJson('/events/ingest', req);
  }

  /* ================= UI 面板 ================= */

  function attachCaseDetail(box, caseId) {
    if (!box || !caseId) return null;
    injectStyle();
    var cid = String(caseId);
    lastCaseId = cid;

    /* 幂等：已挂载则复用；切换案件时更新 caseId 并清空旧结果 */
    var existing = (box.querySelector ? box.querySelector('.ae-root') : null);
    if (existing && existing.__xzEventIngest) {
      var oldSt = existing.__xzEventIngest.st;
      if (String(oldSt.caseId) !== cid) {
        oldSt.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
        if (oldSt.resetForCase) oldSt.resetForCase();
      }
      return existing;
    }

    var root = el('div', 'ae-root');
    root.setAttribute('data-case', cid);
    var st = { disposed: false, caseId: cid, busy: false, lastResult: null };
    var panelEntry = { caseId: cid, disposed: false };
    panels.push(panelEntry);

    /* 头部 */
    var head = el('div', 'ae-head');
    head.appendChild(el('b', 'ae-title', '事件归集入库（监控/多模态 → 案件时间线事件）'));
    head.appendChild(el('span', 'ae-sub', '校验 · 归一化 · 去重 · 审计 → case_events，写入后可被案件时间线自动汇总'));
    root.appendChild(head);
    root.appendChild(el('div', 'ae-hint',
      '文本行格式：时间|类型|标题|描述|来源|置信度（至少 时间|类型|标题；类型 surveil|monitor|manual|scene|clue|other）；' +
      '高级 JSON 支持数组或含 events 的对象（监控分析结果可直接粘贴，宽松识别 t/time、type/event、title/desc/label、confidence 等字段）。' +
      '去重规则：同案件下相同 dedup_key 或相同「时间+标题」视为重复，不重复写入。'));

    /* 来源 */
    var rowSrc = el('div', 'ae-row');
    rowSrc.appendChild(el('span', 'ae-sub', '来源'));
    var srcInput = document.createElement('input');
    srcInput.className = 'ae-input grow';
    srcInput.type = 'text';
    srcInput.placeholder = '可选，默认 手动/外部事件（如 监控分析 / 多模态分析）';
    rowSrc.appendChild(srcInput);
    root.appendChild(rowSrc);

    /* 文本输入卡片 */
    var cardText = el('div', 'ae-card');
    var hText = el('div', 'ae-card-h');
    hText.appendChild(el('span', null, '多行文本输入'));
    var btnExText = el('button', 'ae-btn mini', '填入示例（文本）');
    btnExText.type = 'button';
    btnExText.style.marginLeft = 'auto';
    var btnExJson = el('button', 'ae-btn mini', '填入示例（监控JSON）');
    btnExJson.type = 'button';
    hText.appendChild(btnExJson);
    hText.appendChild(btnExText);
    cardText.appendChild(hText);
    var taText = document.createElement('textarea');
    taText.className = 'ae-textarea';
    taText.placeholder = '每行一条：时间|类型|标题|描述|来源|置信度\n例：2026-12-23 09:15:00|surveil|监控发现可疑人员翻越围栏|1号仓库北侧围栏处…|监控分析|0.86';
    cardText.appendChild(taText);
    root.appendChild(cardText);

    /* 高级 JSON 卡片 */
    var cardJson = el('div', 'ae-card');
    var hJson = el('div', 'ae-card-h');
    hJson.appendChild(el('span', null, '高级 JSON 输入（监控分析结果 / 多模态事件）'));
    cardJson.appendChild(hJson);
    var taJson = document.createElement('textarea');
    taJson.className = 'ae-textarea';
    taJson.style.minHeight = '90px';
    taJson.placeholder = '支持：数组 / {"events":[...]} / 单事件对象\n例：{"source":"监控分析","events":[{"occurred_at":"2026-12-23 09:15:00","anomaly":"可疑人员翻越围栏","description":"…","location":"北侧围栏","confidence":0.86,"id":"sev-001"}]}';
    cardJson.appendChild(taJson);
    root.appendChild(cardJson);

    /* 操作按钮 */
    var actions = el('div', 'ae-row');
    var btnPreview = el('button', 'ae-btn', '解析预览');
    btnPreview.type = 'button';
    var btnWrite = el('button', 'ae-btn primary', '写入案件事件');
    btnWrite.type = 'button';
    var btnClear = el('button', 'ae-btn', '清空');
    btnClear.type = 'button';
    actions.appendChild(btnPreview);
    actions.appendChild(btnWrite);
    actions.appendChild(btnClear);
    root.appendChild(actions);

    var statusLine = el('div', 'ae-status', '');
    root.appendChild(statusLine);
    var previewBox = el('div', 'ae-list', '');
    root.appendChild(previewBox);
    var resultBox = el('div', 'ae-list', '');
    root.appendChild(resultBox);

    function setStatus(text, cls) {
      statusLine.className = 'ae-status' + (cls ? (' ' + cls) : '');
      statusLine.textContent = text || '';
    }
    function setBusy(b) {
      st.busy = !!b;
      btnPreview.disabled = st.busy;
      btnWrite.disabled = st.busy;
      btnClear.disabled = st.busy;
      btnExText.disabled = st.busy;
      btnExJson.disabled = st.busy;
    }

    /* 收集输入：合并 JSON 区与文本区事件 */
    function collect() {
      var out = { events: [], source: '', notes: [], error: '' };
      var jt = trim(taJson.value);
      var tt = trim(taText.value);
      if (!jt && !tt) { out.error = '请输入事件文本或粘贴 JSON'; return out; }
      if (jt) {
        var jr = parseJsonInput(jt);
        if (jr.error) { out.error = jr.error; return out; }
        out.events = out.events.concat(jr.events);
        out.notes = out.notes.concat(jr.notes);
        if (jr.source) out.source = jr.source;
      }
      if (tt) {
        var tr = parseTextLines(tt);
        out.events = out.events.concat(tr.events);
        out.notes = out.notes.concat(tr.notes);
        if (!out.source && tr.source) out.source = tr.source;
      }
      out.source = trim(srcInput.value) || out.source || '手动/外部事件';
      if (!out.events.length) out.error = '未解析到任何事件' + (out.notes.length ? ('（' + out.notes.join('；') + '）') : '');
      return out;
    }

    function renderPreview(list, notes) {
      clear(previewBox);
      var validCnt = 0;
      for (var i = 0; i < list.length; i++) { if (list[i].valid) validCnt++; }
      var pvSum = el('div', 'ae-warnbox',
        '本地预览：共 ' + list.length + ' 条事件，本地预检可写入 ' + validCnt + ' 条，预检跳过 ' + (list.length - validCnt) +
        ' 条（后端仍会再次校验/去重，单批上限 50 条）。');
      previewBox.appendChild(pvSum);
      for (var k = 0; k < notes.length; k++) {
        previewBox.appendChild(el('div', 'ae-warnbox', notes[k]));
      }
      for (var j = 0; j < list.length; j++) {
        var p = list[j];
        var item = el('div', 'ae-item ' + (p.valid ? 'st-inserted' : 'pv-invalid'));
        var top = el('div', 'ae-item-top');
        top.appendChild(el('span', 'ae-st ' + (p.valid ? 'will' : 'skipped'), p.valid ? '将写入' : '将跳过'));
        top.appendChild(el('span', 'ae-time', p.ts));
        top.appendChild(el('span', 'ae-type', p.type));
        top.appendChild(el('span', 'ae-label', clip(p.title || '(无标题)', 80)));
        item.appendChild(top);
        var keyTxt = p.key ? p.key : '（时间非法，不生成）';
        if (p.keyPending) keyTxt += '（缺省时间：写入时按当前时刻生成去重键，预览仅供参考）';
        item.appendChild(el('div', 'ae-key', '去重键：' + keyTxt + ' · 置信度 ' + p.confidence.toFixed(2)));
        if (!p.valid) item.appendChild(el('div', 'ae-reason', '原因：' + p.reason));
        previewBox.appendChild(item);
      }
    }

    function doPreview() {
      var c = collect();
      clear(resultBox);
      if (c.error) {
        clear(previewBox);
        setStatus(c.error, 'err');
        return;
      }
      setStatus('已本地解析 ' + c.events.length + ' 条事件，来源：' + c.source, 'ok');
      renderPreview(previewBatch(c.events), c.notes);
    }

    function renderResult(res) {
      clear(resultBox);
      if (!res) { resultBox.appendChild(el('div', 'ae-errbox', '写入失败：无响应')); return; }
      if (res.ok === false) {
        var emsg = res.message || res.error || '写入失败';
        resultBox.appendChild(el('div', 'ae-errbox', '写入失败' + (res.code ? ('（' + res.code + '）') : '') + '：' + emsg));
        if (res.warnings && res.warnings.length) {
          for (var w0 = 0; w0 < res.warnings.length; w0++) {
            resultBox.appendChild(el('div', 'ae-warnbox', '提示：' + str(res.warnings[w0])));
          }
        }
        return;
      }
      /* 徽章：received / inserted / deduped / skipped / audited */
      var badges = el('div', 'ae-badges');
      var bRecv = el('span', 'ae-badge recv'); bRecv.appendChild(el('span', null, '收到')); bRecv.appendChild(el('b', null, str(res.received))); badges.appendChild(bRecv);
      var bIns = el('span', 'ae-badge ins'); bIns.appendChild(el('span', null, '写入')); bIns.appendChild(el('b', null, str(res.inserted))); badges.appendChild(bIns);
      var bDed = el('span', 'ae-badge dedup'); bDed.appendChild(el('span', null, '去重')); bDed.appendChild(el('b', null, str(res.deduped))); badges.appendChild(bDed);
      var bSki = el('span', 'ae-badge skip'); bSki.appendChild(el('span', null, '跳过')); bSki.appendChild(el('b', null, str(res.skipped))); badges.appendChild(bSki);
      var bAud = el('span', 'ae-badge aud'); bAud.appendChild(el('span', null, '审计')); bAud.appendChild(el('b', null, res.audited ? '已写入哈希链' : '未完成')); badges.appendChild(bAud);
      resultBox.appendChild(badges);

      if (res.inserted > 0 && res.audited) {
        resultBox.appendChild(el('div', 'ae-okbox',
          '已真实写入 case_events 并续接案件哈希链；写入的事件已被案件时间线（xz_timeline）自动汇总，可在时间线中查看。'));
      }
      if (res.message) resultBox.appendChild(el('div', 'ae-status', '后端消息：' + str(res.message)));
      if (res.warnings && res.warnings.length) {
        var wb = el('div', 'ae-warnbox');
        wb.appendChild(el('div', null, '警告（' + res.warnings.length + '）：'));
        for (var w = 0; w < res.warnings.length; w++) {
          wb.appendChild(el('div', null, '· ' + str(res.warnings[w])));
        }
        resultBox.appendChild(wb);
      }
      var items = Array.isArray(res.items) ? res.items : [];
      if (items.length) {
        for (var i = 0; i < items.length; i++) {
          var it = items[i] || {};
          var status = str(it.status) || 'skipped';
          var node = el('div', 'ae-item st-' + status);
          var top = el('div', 'ae-item-top');
          var stLabel = status === 'inserted' ? '已写入' : (status === 'deduped' ? '已去重' : '已跳过');
          top.appendChild(el('span', 'ae-st ' + status, stLabel));
          if (it.id) top.appendChild(el('span', 'ae-id', '#' + str(it.id)));
          top.appendChild(el('span', 'ae-time', str(it.ts)));
          top.appendChild(el('span', 'ae-type', str(it.type)));
          top.appendChild(el('span', 'ae-label', clip(str(it.title) || '(无标题)', 80)));
          node.appendChild(top);
          if (it.reason) node.appendChild(el('div', 'ae-reason', '原因：' + str(it.reason)));
          resultBox.appendChild(node);
        }
      } else {
        resultBox.appendChild(el('div', 'ae-empty', '无逐条结果'));
      }
    }

    async function doWrite() {
      if (st.busy) return;
      var c = collect();
      if (c.error) { setStatus(c.error, 'err'); return; }
      if (!st.caseId) { setStatus('尚未绑定案件：请先 attachCaseDetail(box, caseId)', 'err'); return; }
      if (c.events.length > 50) {
        setStatus('事件共 ' + c.events.length + ' 条，超过单批上限 50 条：后端仅处理前 50 条，请拆分后提交', 'err');
        return;
      }
      var okGo = true;
      if (typeof window !== 'undefined' && window.confirm) {
        okGo = window.confirm('确认将 ' + c.events.length + ' 条事件写入案件「' + st.caseId + '」的事件时间线？\n' +
          '来源：' + c.source + '\n后端会逐条校验/去重、写入 case_events 并续接哈希链与审计。');
      }
      if (!okGo) return;
      setBusy(true);
      setStatus('正在写入案件事件（' + c.events.length + ' 条）…', '');
      try {
        var req = buildRequest(c.events, st.caseId, c.source);
        var res = await postJson('/events/ingest', req);
        st.lastResult = res;
        renderResult(res);
        if (res && res.ok) setStatus('写入完成：写入 ' + str(res.inserted) + ' 条，去重 ' + str(res.deduped) + ' 条，跳过 ' + str(res.skipped) + ' 条', 'ok');
        else setStatus('写入失败：' + str((res && (res.message || res.error)) || '未知错误'), 'err');
      } catch (e) {
        setStatus('写入异常：' + (e && e.message ? e.message : String(e)), 'err');
      } finally {
        setBusy(false);
      }
    }

    function doClear() {
      taText.value = '';
      taJson.value = '';
      srcInput.value = '';
      clear(previewBox);
      clear(resultBox);
      setStatus('已清空输入与结果', '');
    }

    /* 案件切换时清空旧结果与预览（保留输入便于修正后重试？统一清空避免误导） */
    st.resetForCase = function () {
      clear(previewBox);
      clear(resultBox);
      clear(statusLine);
    };

    btnExText.onclick = function () { taText.value = exampleText(); setStatus('已填入文本示例（3 条：surveil / monitor / manual）', ''); };
    btnExJson.onclick = function () { taJson.value = exampleJson(); setStatus('已填入监控分析 JSON 示例（events 数组，2 条）', ''); };
    btnPreview.onclick = doPreview;
    btnWrite.onclick = doWrite;
    btnClear.onclick = doClear;

    root.__xzEventIngest = { st: st, collect: collect };
    box.appendChild(root);
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    ingest: ingest,
    state: function () { return { stylesInjected: injected, panels: panels.length, lastCaseId: lastCaseId }; },
    /* 纯逻辑（供 Node 自测与其他脚本复用） */
    _core: {
      TYPES: TYPES,
      TYPE_LABEL: TYPE_LABEL,
      normType: normType,
      typeLabel: typeLabel,
      clipUtf8: clipUtf8,
      normTs: normTs,
      fnv1aHex: fnv1aHex,
      dedupKeyOf: dedupKeyOf,
      parseTextLines: parseTextLines,
      mapLooseEvent: mapLooseEvent,
      parseJsonInput: parseJsonInput,
      previewEvent: previewEvent,
      previewBatch: previewBatch,
      buildRequest: buildRequest,
      exampleText: exampleText,
      exampleJson: exampleJson,
      _setLastCaseForTest: function (cid) { lastCaseId = str(cid); }
    }
  };
  if (typeof window !== 'undefined') window.XzEventIngest = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
