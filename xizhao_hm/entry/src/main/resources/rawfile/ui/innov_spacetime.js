/* innov_spacetime.js - 犀照「时空轨迹可达性核验（速度约束 · 同现检测）」前端面板
 * 挂载：案件详情 → window.XzSpacetime.attachCaseDetail(box, caseId)
 * 接口：POST (window.__xzApiBase || 'http://127.0.0.1:8766') + '/spacetime/check'
 *      建议后端路由（主线程 agent_api.c 挂载）：POST /spacetime/check -> XzSpacetimeCheck
 *      请求 { events:[{id,subject,time,place?,pos?,source?,end?}], scene?:{dims,objects,anchors,rooms}, options? }
 *      响应见 c_app/xz_spacetime.h
 * 输入：
 *   - 事件多行文本：每行「主体|时间|地点或 x,y,z|来源」，自动生成事件 ID（e1、e2…）；
 *   - 可选场景对象 JSON（dims/objects/anchors/rooms）；不填时使用事件自带的 x,y,z 坐标。
 * 展示：summary 徽章（feasible/tight/impossible/unknown/同现）、pairs 卡片（状态颜色：
 *      feasible 绿 / tight 黄 / impossible 红 / unknown 灰；主体、t1→t2、时间差、距离、所需速度、
 *      交通方式、解释、来源）、coincidences 卡片、suggestions、clarifications；
 *      复制 Markdown / 导出 .md / 复制 JSON；错误如实显示后端 message；空输入提示。
 * 安全：所有后端与用户文本一律通过 textContent 渲染，不拼接 HTML（防 XSS）；ES5 / IIFE。
 * 纯逻辑：parseEventLines / EXAMPLE_SCENE / EXAMPLE_EVENTS / buildPayload / normalizeResult /
 *      buildMarkdown 等挂载在 _core，供 Node 测试。 */
(function () {
  'use strict';
  var G = (typeof window !== 'undefined') ? window : (typeof globalThis !== 'undefined' ? globalThis : {});
  if (G.XzSpacetime && G.XzSpacetime.attachCaseDetail) return;

  var STYLE_ID = 'xzSpacetimeStyle';
  var injected = false;
  var MAX_PAIRS_RENDER = 200;

  var STATUS_META = {
    feasible: { label: '物理可达', cls: 'feasible' },
    tight: { label: '时间紧张', cls: 'tight' },
    impossible: { label: '物理不可达', cls: 'impossible' },
    unknown: { label: '无法判断', cls: 'unknown' }
  };

  /* 示例场景：dims 30×3×20 米；对象/房间用 AABB(min/max) 表示；锚点坐标为归一化值(×dims) */
  var EXAMPLE_SCENE_OBJ = {
    dims: { x: 30, y: 3, z: 20 },
    objects: [
      { id: 'o1', name: '东门', type: 'gate', min: [0, 0, 0], max: [2, 3, 4] },
      { id: 'o2', name: '仓库后门', type: 'door', min: [26, 0, 16], max: [28, 3, 20] },
      { id: 'o3', name: '冰箱', type: 'appliance', min: [12, 0, 2], max: [13.2, 2, 3.2] },
      { id: 'r1', name: '值班室', type: 'room', min: [6, 0, 14], max: [10, 3, 18] }
    ],
    anchors: [
      { id: 'a1', label: '血迹', x: 0.1, y: 0.03, z: 0.25 }
    ]
  };
  /* 示例事件：每行「主体|时间|地点或 x,y,z|来源」；可演示 feasible / tight(奔跑) / tight(慢跑) /
   * impossible / unknown 与 2 组多主体同现，以及「值班室门口」别名/「血迹」锚点解析。 */
  var EXAMPLE_EVENTS_LINES = [
    '张三|2026-12-20 13:50:00|血迹|勘验',
    '张三|2026-12-20 14:00:00|东门|监控',
    '张三|2026-12-20 14:00:10|仓库后门|监控',
    '张三|2026-12-20 14:04:00|值班室|证人',
    '张三|2026-12-20 14:04:10|东门|监控',
    '张三|2026-12-20 14:04:12|仓库后门|监控',
    '李四|2026-12-20 14:04:05|值班室门口|证人',
    '李四|2026-12-20 14:04:20|东门|监控',
    '王五|2026-12-20 14:20:00|东门|监控',
    '王五|2026-12-20 14:22:00|地下室|证人'
  ];
  var EXAMPLE_SCENE = JSON.stringify(EXAMPLE_SCENE_OBJ, null, 2);
  var EXAMPLE_EVENTS = EXAMPLE_EVENTS_LINES.join('\n');

  function isArr(v) { return Object.prototype.toString.call(v) === '[object Array]'; }
  function str(v) { return v == null ? '' : String(v); }
  function clip(s, n) { s = str(s); return s.length > n ? s.slice(0, n) + '…' : s; }
  function trim(s) { return str(s).replace(/^\s+|\s+$/g, ''); }
  function apiBase() { return G.__xzApiBase || 'http://127.0.0.1:8766'; }

  function strArr(v) {
    var out = [];
    if (!isArr(v)) return out;
    for (var i = 0; i < v.length; i++) {
      if (typeof v[i] === 'string' && v[i]) out.push(v[i]);
    }
    return out;
  }

  function numOrNull(v) {
    if (typeof v === 'number' && !isNaN(v) && isFinite(v)) return v;
    return null;
  }

  /* 数值展示：null -> 未知；数字保留至多 3 位小数（去尾零） */
  function numText(v) {
    if (v == null || typeof v !== 'number' || isNaN(v)) return '未知';
    var r = Math.round(v * 1000) / 1000;
    return String(r);
  }

  function normStatus(s) {
    var t = trim(s).toLowerCase();
    if (STATUS_META[t]) return t;
    return 'unknown';
  }
  function statusLabel(s) { return STATUS_META[normStatus(s)].label; }

  /* 判断字符串是否为 x,y,z（支持空格/中文逗号分隔）并返回 [x,y,z] 或 null */
  function parseCoordText(s) {
    var t = trim(s);
    if (!t) return null;
    var parts = t.split(/[\s,，]+/);
    if (parts.length !== 3) return null;
    var out = [];
    for (var i = 0; i < 3; i++) {
      var p = parts[i];
      if (!/^[-+]?(\d+(\.\d+)?|\.\d+)$/.test(p)) return null;
      var n = parseFloat(p);
      if (isNaN(n)) return null;
      out.push(n);
    }
    return out;
  }

  /* 解析事件多行文本 -> { events:[...], errors:[...] }
   * 每行：主体|时间|地点或 x,y,z|来源（来源可省略）；空行忽略；事件 ID 自动生成 e1、e2… */
  function parseEventLines(text) {
    var events = [];
    var errors = [];
    var raw = str(text).replace(/｜/g, '|');
    var lines = raw.split(/\r?\n/);
    for (var i = 0; i < lines.length; i++) {
      var line = trim(lines[i]);
      if (!line) continue;
      if (line.charAt(0) === '#') continue; /* 注释行 */
      var cols = line.split('|');
      var subject = trim(cols[0]);
      var time = trim(cols[1]);
      var placeOrPos = trim(cols[2]);
      var source = trim(cols[3] || '');
      var lineNo = i + 1;
      if (cols.length < 3) {
        errors.push('第 ' + lineNo + ' 行格式不完整（需 主体|时间|地点或 x,y,z|来源）：' + clip(line, 60));
        continue;
      }
      if (!subject) {
        errors.push('第 ' + lineNo + ' 行缺少主体：' + clip(line, 60));
        continue;
      }
      if (!time) {
        errors.push('第 ' + lineNo + ' 行缺少时间：' + clip(line, 60));
        continue;
      }
      if (!placeOrPos) {
        errors.push('第 ' + lineNo + ' 行缺少地点或坐标：' + clip(line, 60));
        continue;
      }
      var ev = {
        id: 'e' + (events.length + 1),
        subject: subject,
        time: time,
        source: source
      };
      var coord = parseCoordText(placeOrPos);
      if (coord) {
        ev.pos = coord;
        ev.place = '';
      } else {
        ev.place = placeOrPos;
      }
      events.push(ev);
    }
    return { events: events, errors: errors };
  }

  /* 解析场景 JSON 文本：空文本 -> null；非法 JSON 或非对象 -> 抛错（中文原因） */
  function parseSceneText(text) {
    var t = trim(text);
    if (!t) return null;
    var o;
    try { o = JSON.parse(t); }
    catch (e) { throw new Error('场景 JSON 解析失败：' + (e && e.message ? e.message : String(e))); }
    if (!o || typeof o !== 'object' || isArr(o)) throw new Error('场景 JSON 必须是一个对象（含 dims/objects/anchors/rooms）。');
    return o;
  }

  /* 构造请求体：{ events, scene? } */
  function buildPayload(eventsText, sceneText) {
    var parsed = parseEventLines(eventsText);
    var payload = { events: parsed.events };
    var scene = parseSceneText(sceneText);
    if (scene) payload.scene = scene;
    return { payload: payload, errors: parsed.errors, eventCount: parsed.events.length, hasScene: !!scene };
  }

  /* 规范化后端响应（保持契约字段；缺省补安全默认值，不做伪造） */
  function normalizeResult(d) {
    if (!d || typeof d !== 'object') {
      return { ok: false, code: 'BAD_RESPONSE', message: '后端未返回有效结果。' };
    }
    if (d.ok === false) {
      return {
        ok: false,
        code: str(d.code || 'ERROR'),
        message: str(d.message || d.error || '时空轨迹核验失败')
      };
    }
    var out = {
      ok: true,
      tool: str(d.tool || 'spacetime_check'),
      event_count: typeof d.event_count === 'number' ? d.event_count : 0,
      pairs: [],
      coincidences: [],
      summary: {
        total_pairs: 0, feasible: 0, tight: 0, impossible: 0, unknown: 0,
        coincidence_count: 0, text: ''
      },
      suggestions: strArr(d.suggestions),
      clarifications: strArr(d.clarifications)
    };
    var pa = isArr(d.pairs) ? d.pairs : [];
    for (var i = 0; i < pa.length; i++) {
      var p = pa[i];
      if (!p || typeof p !== 'object') continue;
      out.pairs.push({
        a: str(p.a), b: str(p.b), subject: str(p.subject),
        t1: str(p.t1), t2: str(p.t2),
        place1: str(p.place1), place2: str(p.place2),
        time_gap_s: numOrNull(p.time_gap_s),
        distance_m: numOrNull(p.distance_m),
        required_mps: numOrNull(p.required_mps),
        status: normStatus(p.status),
        transport: str(p.transport),
        explanation: str(p.explanation),
        a_source: str(p.a_source), b_source: str(p.b_source)
      });
    }
    var ca = isArr(d.coincidences) ? d.coincidences : [];
    for (var j = 0; j < ca.length; j++) {
      var c = ca[j];
      if (!c || typeof c !== 'object') continue;
      var ov = numOrNull(c.overlap_s);
      out.coincidences.push({
        place: str(c.place), object_id: str(c.object_id),
        events: strArr(c.events), subjects: strArr(c.subjects),
        overlap_s: ov,
        has_overlap: ov != null,
        explanation: str(c.explanation)
      });
    }
    if (d.summary && typeof d.summary === 'object') {
      out.summary.total_pairs = typeof d.summary.total_pairs === 'number' ? d.summary.total_pairs : out.pairs.length;
      out.summary.feasible = typeof d.summary.feasible === 'number' ? d.summary.feasible : 0;
      out.summary.tight = typeof d.summary.tight === 'number' ? d.summary.tight : 0;
      out.summary.impossible = typeof d.summary.impossible === 'number' ? d.summary.impossible : 0;
      out.summary.unknown = typeof d.summary.unknown === 'number' ? d.summary.unknown : 0;
      out.summary.coincidence_count = typeof d.summary.coincidence_count === 'number' ? d.summary.coincidence_count : out.coincidences.length;
      out.summary.text = str(d.summary.text);
    } else {
      out.summary.total_pairs = out.pairs.length;
      out.summary.coincidence_count = out.coincidences.length;
    }
    return out;
  }

  /* 生成可复制/导出的 Markdown 文本 */
  function buildMarkdown(raw) {
    var d = normalizeResult(raw);
    var lines = [];
    if (!d.ok) {
      lines.push('# 时空轨迹可达性核验结果');
      lines.push('');
      lines.push('**核验失败**（' + d.code + '）：' + d.message);
      return lines.join('\n');
    }
    lines.push('# 时空轨迹可达性核验（速度约束 · 同现检测）');
    lines.push('');
    lines.push('- 事件数：' + d.event_count);
    lines.push('- 摘要：' + (d.summary.text || '（无）'));
    lines.push('- 统计：可达 ' + d.summary.feasible + ' · 时间紧张 ' + d.summary.tight +
      ' · 不可达 ' + d.summary.impossible + ' · 无法判断 ' + d.summary.unknown +
      ' · 多主体同现 ' + d.summary.coincidence_count + ' 组');
    lines.push('');
    lines.push('## 相邻事件可达性判定（' + d.pairs.length + ' 对）');
    lines.push('');
    if (!d.pairs.length) {
      lines.push('（无同一主体相邻事件对）');
    } else {
      lines.push('| # | 主体 | 事件 | 时间 | 地点 | 时间差(s) | 距离(m) | 所需速度(m/s) | 判定 | 交通方式 |');
      lines.push('|---|---|---|---|---|---|---|---|---|---|');
      for (var i = 0; i < d.pairs.length; i++) {
        var p = d.pairs[i];
        lines.push('| ' + (i + 1) + ' | ' + p.subject + ' | ' + p.a + '→' + p.b + ' | ' +
          p.t1 + ' → ' + p.t2 + ' | ' + (p.place1 || '—') + ' → ' + (p.place2 || '—') + ' | ' +
          numText(p.time_gap_s) + ' | ' + numText(p.distance_m) + ' | ' + numText(p.required_mps) + ' | ' +
          statusLabel(p.status) + ' | ' + (p.transport || '—') + ' |');
      }
      lines.push('');
      for (var k = 0; k < d.pairs.length; k++) {
        var q = d.pairs[k];
        lines.push('- **' + q.subject + '** ' + q.a + '→' + q.b + '（' + statusLabel(q.status) + '）：' + q.explanation +
          '（来源：' + (q.a_source || '—') + ' → ' + (q.b_source || '—') + '）');
      }
    }
    lines.push('');
    lines.push('## 多主体同现（' + d.coincidences.length + ' 组）');
    lines.push('');
    if (!d.coincidences.length) {
      lines.push('（未发现多主体同现）');
    } else {
      for (var m = 0; m < d.coincidences.length; m++) {
        var c = d.coincidences[m];
        lines.push('- **' + (c.place || '未知地点') + '**' + (c.object_id ? '（对象 ' + c.object_id + '）' : '') +
          '：主体 ' + c.subjects.join('、') + '，事件 ' + c.events.join('、') +
          (c.has_overlap ? '，区间重叠 ' + numText(c.overlap_s) + ' 秒' : '') + '。' + c.explanation);
      }
    }
    lines.push('');
    lines.push('## 建议');
    lines.push('');
    if (!d.suggestions.length) lines.push('（无）');
    for (var s = 0; s < d.suggestions.length; s++) lines.push('- ' + d.suggestions[s]);
    lines.push('');
    lines.push('## 说明与待补充项');
    lines.push('');
    if (!d.clarifications.length) lines.push('（无）');
    for (var t = 0; t < d.clarifications.length; t++) lines.push('- ' + d.clarifications[t]);
    lines.push('');
    lines.push('> 以上判定基于直线距离与匀速假设，仅供办案参考，须结合现场情况人工复核。');
    return lines.join('\n');
  }

  function injectStyle() {
    if (injected) return;
    if (typeof document === 'undefined') { injected = true; return; }
    if (document.getElementById(STYLE_ID)) { injected = true; return; }
    var s = document.createElement('style');
    s.id = STYLE_ID;
    s.textContent = [
      '.sp-root{margin:6px 0 4px;border:1px solid rgba(14,165,233,.35);border-radius:14px;background:linear-gradient(180deg,rgba(255,255,255,.98),rgba(247,250,253,.97));padding:12px 14px;display:flex;flex-direction:column;gap:9px;color:#1b2436;font-size:12px;line-height:1.55;box-sizing:border-box}',
      '.sp-root *{box-sizing:border-box}',
      '.sp-head{display:flex;align-items:center;gap:8px;flex-wrap:wrap}',
      '.sp-title{font-size:14px;font-weight:700}',
      '.sp-sub{font-size:10.5px;color:#7a879f}',
      '.sp-tools{margin-left:auto;display:flex;gap:6px;flex-wrap:wrap}',
      '.sp-btn{height:28px;font-size:11px;padding:0 10px;border-radius:8px;border:1px solid rgba(23,38,74,.12);background:#fff;color:#1b2436;cursor:pointer;font-family:inherit;white-space:nowrap}',
      '.sp-btn:hover{border-color:rgba(14,165,233,.6);color:#0b6a8a;background:rgba(14,165,233,.06)}',
      '.sp-btn:disabled{opacity:.55;cursor:not-allowed}',
      '.sp-btn.primary{background:linear-gradient(120deg,#0284c7,#38bdf8);border-color:transparent;color:#fff;font-weight:700}',
      '.sp-btn.mini{height:23px;font-size:10px;padding:0 7px;border-radius:6px}',
      '.sp-row{display:flex;align-items:center;gap:5px;flex-wrap:wrap}',
      '.sp-label{font-size:11px;font-weight:700;color:#33405a}',
      '.sp-hint{font-size:10px;color:#8b96ab}',
      '.sp-ta{width:100%;min-height:92px;font-family:Consolas,Menlo,monospace;font-size:11px;line-height:1.5;padding:6px 8px;border-radius:8px;border:1px solid rgba(23,38,74,.16);background:#fff;color:#1b2436;resize:vertical;outline:none}',
      '.sp-ta:focus{border-color:rgba(14,165,233,.65);box-shadow:0 0 0 2px rgba(14,165,233,.12)}',
      '.sp-status{font-size:10.5px;color:#4a5670;white-space:pre-wrap}',
      '.sp-status.err{color:#a32857}.sp-status.ok{color:#1e7d4f}',
      '.sp-results{display:flex;flex-direction:column;gap:8px}',
      '.sp-sec{border:1px solid rgba(23,38,74,.08);border-radius:11px;background:#fff;padding:9px 11px;display:flex;flex-direction:column;gap:6px}',
      '.sp-sec-h{display:flex;align-items:center;gap:6px;flex-wrap:wrap}',
      '.sp-sec-h b{font-size:12.5px}',
      '.sp-badge{font-size:9.5px;font-weight:700;padding:1px 7px;border-radius:7px;border:1px solid rgba(23,38,74,.12);background:rgba(23,38,74,.05);color:#44506a;white-space:nowrap}',
      '.sp-badge.feasible{background:rgba(74,222,128,.16);border-color:rgba(74,222,128,.5);color:#1e7d4f}',
      '.sp-badge.tight{background:rgba(255,196,102,.22);border-color:rgba(255,196,102,.55);color:#8a6415}',
      '.sp-badge.impossible{background:rgba(248,113,113,.16);border-color:rgba(248,113,113,.55);color:#b42318}',
      '.sp-badge.unknown{background:rgba(148,163,184,.2);border-color:rgba(148,163,184,.45);color:#4b5563}',
      '.sp-badge.coinc{background:rgba(99,102,241,.12);border-color:rgba(99,102,241,.4);color:#4338ca}',
      '.sp-badge.dim{background:rgba(14,165,233,.10);border-color:rgba(14,165,233,.35);color:#0b6a8a}',
      '.sp-card{border:1px solid rgba(23,38,74,.08);border-left:3px solid #94a3b8;border-radius:9px;background:#fff;padding:8px 10px;display:flex;flex-direction:column;gap:4px}',
      '.sp-card.feasible{border-left-color:#22c55e}',
      '.sp-card.tight{border-left-color:#f5b64b}',
      '.sp-card.impossible{border-left-color:#ef4444}',
      '.sp-card.unknown{border-left-color:#94a3b8}',
      '.sp-card.coinc{border-left-color:#6366f1}',
      '.sp-card-title{font-size:11.5px;font-weight:700;word-break:break-word}',
      '.sp-metrics{font-size:10.5px;color:#33405a;word-break:break-word}',
      '.sp-explain{font-size:11px;color:#3d4a63;white-space:pre-wrap;word-break:break-word}',
      '.sp-src{font-size:10px;color:#7a879f;word-break:break-word}',
      '.sp-tag{font-size:9.5px;padding:1px 6px;border-radius:6px;border:1px solid rgba(14,165,233,.3);background:rgba(14,165,233,.06);color:#0b6a8a;word-break:break-all}',
      '.sp-sug{font-size:10.5px;color:#0b6a8a;background:rgba(14,165,233,.06);border-radius:7px;padding:4px 8px;word-break:break-word}',
      '.sp-clar{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.14);border-radius:7px;padding:4px 8px;word-break:break-word}',
      '.sp-empty{font-size:11px;color:#7a879f;padding:3px 2px}',
      '.sp-err{font-size:10.5px;color:#a32857;background:rgba(255,93,162,.08);border:1px solid rgba(255,93,162,.3);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '.sp-review{font-size:10.5px;color:#8a6415;background:rgba(255,196,102,.15);border:1px solid rgba(255,196,102,.45);border-radius:8px;padding:5px 9px;word-break:break-word}',
      '@media(max-width:760px){.sp-root{padding:10px}}'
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

  /* 复制文本：优先 Clipboard API，降级 textarea + execCommand */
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

  /* 下载 .md 文本（前端本地 Blob，不写后端文件） */
  function downloadText(filename, text, mime) {
    try {
      var blob = new Blob([str(text)], { type: mime || 'text/markdown;charset=utf-8' });
      var url = (typeof URL !== 'undefined' && URL.createObjectURL) ? URL.createObjectURL(blob) : '';
      if (!url) return false;
      var a = document.createElement('a');
      a.href = url;
      a.download = filename;
      a.style.display = 'none';
      (document.body || document.documentElement).appendChild(a);
      a.click();
      if (a.parentNode) a.parentNode.removeChild(a);
      setTimeout(function () { try { URL.revokeObjectURL(url); } catch (e0) {} }, 1500);
      return true;
    } catch (e1) { return false; }
  }

  function stamp() {
    var d = new Date();
    function p(n) { return n < 10 ? '0' + n : String(n); }
    return d.getFullYear() + p(d.getMonth() + 1) + p(d.getDate()) + '_' + p(d.getHours()) + p(d.getMinutes()) + p(d.getSeconds());
  }

  /* 调用后端核验：POST /spacetime/check；返回 Promise<响应对象> */
  function check(payload) {
    return new Promise(function (resolve, reject) {
      if (!payload || typeof payload !== 'object') { reject(new Error('请求体无效。')); return; }
      var url = String(apiBase()).replace(/\/+$/, '') + '/spacetime/check';
      var body;
      try { body = JSON.stringify(payload); }
      catch (e0) { reject(new Error('请求序列化失败：' + (e0 && e0.message ? e0.message : String(e0)))); return; }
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

  function renderResult(container, raw, state) {
    clear(container);
    var d = normalizeResult(raw);
    if (!d.ok) {
      container.appendChild(el('div', 'sp-err', '时空核验失败：' + d.message + (d.code ? ('（' + d.code + '）') : '')));
      return;
    }

    /* 操作按钮：复制 Markdown / 导出 .md / 复制 JSON */
    var tools = el('div', 'sp-row');
    var btnMd = el('button', 'sp-btn mini', '复制 Markdown');
    var btnExport = el('button', 'sp-btn mini', '导出 .md');
    var btnJson = el('button', 'sp-btn mini', '复制 JSON');
    btnMd.type = 'button'; btnExport.type = 'button'; btnJson.type = 'button';
    btnMd.onclick = function () {
      copyText(buildMarkdown(d)).then(function (ok) {
        btnMd.textContent = ok ? '已复制 Markdown' : '复制失败，请手动选择';
        setTimeout(function () { try { btnMd.textContent = '复制 Markdown'; } catch (e0) {} }, 1800);
      });
    };
    btnExport.onclick = function () {
      var ok = downloadText('spacetime_' + stamp() + '.md', buildMarkdown(d), 'text/markdown;charset=utf-8');
      if (!ok) {
        btnExport.textContent = '导出失败';
        setTimeout(function () { try { btnExport.textContent = '导出 .md'; } catch (e1) {} }, 1800);
      }
    };
    btnJson.onclick = function () {
      copyText(JSON.stringify(raw, null, 2)).then(function (ok) {
        btnJson.textContent = ok ? '已复制 JSON' : '复制失败，请手动选择';
        setTimeout(function () { try { btnJson.textContent = '复制 JSON'; } catch (e2) {} }, 1800);
      });
    };
    tools.appendChild(btnMd); tools.appendChild(btnExport); tools.appendChild(btnJson);
    container.appendChild(tools);

    /* 摘要徽章 */
    var secS = el('div', 'sp-sec');
    var sh = el('div', 'sp-sec-h');
    sh.appendChild(el('b', '', '核验摘要'));
    sh.appendChild(el('span', 'sp-badge dim', '事件 ' + d.event_count + ' 条'));
    sh.appendChild(el('span', 'sp-badge feasible', '可达 ' + d.summary.feasible));
    sh.appendChild(el('span', 'sp-badge tight', '时间紧张 ' + d.summary.tight));
    sh.appendChild(el('span', 'sp-badge impossible', '不可达 ' + d.summary.impossible));
    sh.appendChild(el('span', 'sp-badge unknown', '无法判断 ' + d.summary.unknown));
    sh.appendChild(el('span', 'sp-badge coinc', '同现 ' + d.summary.coincidence_count + ' 组'));
    secS.appendChild(sh);
    secS.appendChild(el('div', 'sp-explain', d.summary.text || '（无摘要）'));
    container.appendChild(secS);

    /* pairs 卡片 */
    var secP = el('div', 'sp-sec');
    secP.appendChild(el('b', 'sp-sec-h', '相邻事件可达性判定（' + d.pairs.length + ' 对）'));
    if (!d.pairs.length) {
      secP.appendChild(el('div', 'sp-empty', '没有同一主体的相邻事件对（同一主体至少需要 2 条带时间与地点的事件）。'));
    }
    var maxP = Math.min(d.pairs.length, MAX_PAIRS_RENDER);
    for (var i = 0; i < maxP; i++) {
      (function (p) {
        var st = normStatus(p.status);
        var card = el('div', 'sp-card ' + st);
        var r1 = el('div', 'sp-row');
        r1.appendChild(el('span', 'sp-badge ' + st, statusLabel(st)));
        if (p.transport) r1.appendChild(el('span', 'sp-badge dim', '交通方式：' + p.transport));
        r1.appendChild(el('span', 'sp-badge', '主体：' + (p.subject || '未知')));
        card.appendChild(r1);
        card.appendChild(el('div', 'sp-card-title',
          (p.place1 || '（位置未知）') + ' → ' + (p.place2 || '（位置未知）') + '（' + p.a + ' → ' + p.b + '）'));
        card.appendChild(el('div', 'sp-metrics',
          '时间：' + (p.t1 || '未知') + ' → ' + (p.t2 || '未知') +
          ' ｜ 时间差：' + numText(p.time_gap_s) + ' 秒' +
          ' ｜ 距离：' + numText(p.distance_m) + ' 米' +
          ' ｜ 所需速度：' + numText(p.required_mps) + ' m/s'));
        if (p.explanation) card.appendChild(el('div', 'sp-explain', p.explanation));
        var srcRow = el('div', 'sp-src', '来源：' + (p.a_source || '—') + ' → ' + (p.b_source || '—'));
        card.appendChild(srcRow);
        secP.appendChild(card);
      })(d.pairs[i]);
    }
    if (d.pairs.length > maxP) secP.appendChild(el('div', 'sp-empty', '其余 ' + (d.pairs.length - maxP) + ' 对未展开显示，可导出 Markdown 查看完整结果。'));
    container.appendChild(secP);

    /* coincidences 卡片 */
    var secC = el('div', 'sp-sec');
    secC.appendChild(el('b', 'sp-sec-h', '多主体同现检测（' + d.coincidences.length + ' 组）'));
    if (!d.coincidences.length) secC.appendChild(el('div', 'sp-empty', '未发现不同主体在相近时间与地点同现。'));
    for (var j = 0; j < d.coincidences.length; j++) {
      (function (c) {
        var card = el('div', 'sp-card coinc');
        var r1 = el('div', 'sp-row');
        r1.appendChild(el('span', 'sp-badge coinc', '同现'));
        if (c.object_id) r1.appendChild(el('span', 'sp-badge dim', '对象：' + c.object_id));
        if (c.has_overlap) r1.appendChild(el('span', 'sp-badge dim', '区间重叠 ' + numText(c.overlap_s) + ' 秒'));
        card.appendChild(r1);
        card.appendChild(el('div', 'sp-card-title', (c.place || '未知地点') + '：' + c.subjects.join('、')));
        var tags = el('div', 'sp-row');
        tags.appendChild(el('span', 'sp-empty', '事件：'));
        for (var t = 0; t < c.events.length; t++) tags.appendChild(el('span', 'sp-tag', c.events[t]));
        card.appendChild(tags);
        card.appendChild(el('div', 'sp-explain', c.explanation || ''));
        secC.appendChild(card);
      })(d.coincidences[j]);
    }
    container.appendChild(secC);

    /* suggestions */
    var secG = el('div', 'sp-sec');
    secG.appendChild(el('b', 'sp-sec-h', '建议（' + d.suggestions.length + ' 条）'));
    if (!d.suggestions.length) secG.appendChild(el('div', 'sp-empty', '（无）'));
    for (var s = 0; s < d.suggestions.length; s++) secG.appendChild(el('div', 'sp-sug', '· ' + d.suggestions[s]));
    container.appendChild(secG);

    /* clarifications */
    var secL = el('div', 'sp-sec');
    secL.appendChild(el('b', 'sp-sec-h', '说明与待补充项（' + d.clarifications.length + ' 条）'));
    if (!d.clarifications.length) secL.appendChild(el('div', 'sp-empty', '（无）'));
    for (var l = 0; l < d.clarifications.length; l++) secL.appendChild(el('div', 'sp-clar', '· ' + d.clarifications[l]));
    container.appendChild(secL);

    container.appendChild(el('div', 'sp-review', '以上判定基于直线距离与匀速假设，未考虑道路阻隔、楼层垂直交通与停留时间；结果仅供办案参考，须结合现场情况人工复核。'));
  }

  function attachCaseDetail(box, caseId) {
    if (!box || typeof box.appendChild !== 'function') return null;
    injectStyle();
    var cid = caseId == null ? '' : String(caseId);

    var existing = (typeof box.querySelector === 'function') ? box.querySelector('.sp-root') : null;
    if (existing && existing.__xzSP) {
      var old = existing.__xzSP;
      if (String(old.caseId) !== cid) {
        old.caseId = cid;
        try { existing.setAttribute('data-case', cid); } catch (e0) {}
      }
      return existing;
    }

    var root = el('div', 'sp-root');
    root.setAttribute('data-case', cid);
    var st = { caseId: cid, busy: false, disposed: false, result: null, status: null };
    root.__xzSP = st;

    var head = el('div', 'sp-head');
    head.appendChild(el('b', 'sp-title', '时空轨迹可达性核验（速度约束 · 同现检测）'));
    head.appendChild(el('span', 'sp-sub', '根据现场位置、事件时间与合理移动速度，判断同一主体跨事件移动是否物理可达，并检测多主体同一时空巧合；不编造数据'));
    root.appendChild(head);

    /* 事件多行输入 */
    var rowE = el('div', 'sp-row');
    rowE.appendChild(el('span', 'sp-label', '事件（每行：主体|时间|地点或 x,y,z|来源）：'));
    root.appendChild(rowE);
    var taEvents = el('textarea', 'sp-ta');
    taEvents.rows = 7;
    taEvents.spellcheck = false;
    taEvents.placeholder = '张三|2026-12-20 14:00:00|东门|监控\n张三|2026-12-20 14:02:00|仓库后门|监控\n李四|2026-12-20 14:02:10|1.5,0,2.0|证人';
    root.appendChild(taEvents);

    /* 场景 JSON */
    var rowS = el('div', 'sp-row');
    rowS.appendChild(el('span', 'sp-label', '场景对象 JSON（可选；不填则使用事件自带 x,y,z 坐标）：'));
    root.appendChild(rowS);
    var taScene = el('textarea', 'sp-ta');
    taScene.rows = 5;
    taScene.spellcheck = false;
    taScene.placeholder = '{"dims":{"x":30,"y":3,"z":20},"objects":[{"id":"o1","name":"东门","min":[0,0,0],"max":[2,3,4]}],"anchors":[{"id":"a1","label":"血迹","x":0.1,"y":0.03,"z":0.25}],"rooms":[]}';
    root.appendChild(taScene);

    /* 工具按钮行 */
    var trow = el('div', 'sp-row');
    var btnRun = el('button', 'sp-btn primary', '开始时空核验');
    btnRun.type = 'button';
    var btnExample = el('button', 'sp-btn', '填入示例场景/事件');
    btnExample.type = 'button';
    var btnClear = el('button', 'sp-btn', '清空');
    btnClear.type = 'button';
    trow.appendChild(btnRun);
    trow.appendChild(btnExample);
    trow.appendChild(btnClear);
    root.appendChild(trow);

    var status = el('div', 'sp-status');
    root.appendChild(status);
    root.appendChild(el('div', 'sp-hint',
      '时间支持 YYYY-MM-DD HH:MM:SS、YYYY-MM-DDTHH:MM:SS、YYYY/MM/DD HH:MM:SS、HH:MM:SS（同日起算）；地点支持场景对象/房间名称（含“门口/入口/窗边”等别名）与锚点（归一化×dims）。'));

    var result = el('div', 'sp-results');
    root.appendChild(result);
    st.result = result;
    st.status = status;

    function doRun() {
      if (st.busy) return;
      var parsed = parseEventLines(taEvents.value);
      if (parsed.errors.length) {
        status.className = 'sp-status err';
        status.textContent = '事件输入有误：' + parsed.errors.join('；');
        return;
      }
      if (!parsed.events.length) {
        status.className = 'sp-status err';
        status.textContent = '请先输入至少一行事件（格式：主体|时间|地点或 x,y,z|来源），或点击“填入示例场景/事件”。';
        return;
      }
      var scene = null;
      try { scene = parseSceneText(taScene.value); }
      catch (eS) {
        status.className = 'sp-status err';
        status.textContent = (eS && eS.message) ? eS.message : '场景 JSON 解析失败。';
        return;
      }
      var payload = { events: parsed.events };
      if (scene) payload.scene = scene;

      st.busy = true;
      btnRun.disabled = true;
      btnRun.textContent = '核验中…';
      status.className = 'sp-status';
      status.textContent = '正在提交 ' + parsed.events.length + ' 条事件进行时空可达性核验…';
      check(payload).then(function (d) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '开始时空核验';
        renderResult(result, d, st);
        if (d && d.ok !== false) {
          status.className = 'sp-status ok';
          status.textContent = '核验完成：' + (d.summary && d.summary.text ? String(d.summary.text) : '已返回结果。');
        } else {
          status.className = 'sp-status err';
          status.textContent = '核验失败：' + String((d && (d.message || d.error)) || '后端返回 ok=false');
        }
      }).catch(function (eR) {
        if (st.disposed) return;
        st.busy = false;
        btnRun.disabled = false;
        btnRun.textContent = '开始时空核验';
        status.className = 'sp-status err';
        status.textContent = '核验失败：' + (eR && eR.message ? eR.message : String(eR));
        clear(result);
        result.appendChild(el('div', 'sp-err', '后端不可用或返回异常：' + (eR && eR.message ? eR.message : String(eR))));
      });
    }

    btnRun.onclick = doRun;
    btnExample.onclick = function () {
      taScene.value = EXAMPLE_SCENE;
      taEvents.value = EXAMPLE_EVENTS;
      status.className = 'sp-status';
      status.textContent = '已填入示例场景与事件（可演示 可达 / 时间紧张 / 不可达 / 无法判断 与 2 组多主体同现），点击“开始时空核验”。';
    };
    btnClear.onclick = function () {
      if (st.busy) return;
      taEvents.value = '';
      taScene.value = '';
      clear(result);
      status.className = 'sp-status';
      status.textContent = '';
    };

    box.appendChild(root);
    if (typeof xregisterDetailCleanup === 'function') {
      xregisterDetailCleanup(function () { st.disposed = true; });
    }
    return root;
  }

  var api = {
    attachCaseDetail: attachCaseDetail,
    check: check,
    state: function () { return { stylesInjected: injected }; },
    _core: {
      parseEventLines: parseEventLines,
      parseSceneText: parseSceneText,
      parseCoordText: parseCoordText,
      buildPayload: buildPayload,
      normalizeResult: normalizeResult,
      buildMarkdown: buildMarkdown,
      numText: numText,
      statusLabel: statusLabel,
      normStatus: normStatus,
      EXAMPLE_SCENE_OBJ: EXAMPLE_SCENE_OBJ,
      EXAMPLE_SCENE: EXAMPLE_SCENE,
      EXAMPLE_EVENTS_LINES: EXAMPLE_EVENTS_LINES,
      EXAMPLE_EVENTS: EXAMPLE_EVENTS,
      STATUS_META: STATUS_META
    }
  };
  G.XzSpacetime = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})();
